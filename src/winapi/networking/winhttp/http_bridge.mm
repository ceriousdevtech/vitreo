// SPDX-License-Identifier: LGPL-2.1-only
/// @file http_bridge.mm
/// @brief HTTP transports.
///
/// Provides:
///  1. `HttpStream`   -- the WinHTTP/WinINet request transport: an own
///     HTTP/1.1 client over Network.framework, so the guest sees the status
///     line and every header line as the server sent them, and the request
///     carries exactly the headers the API layer built.
///  2. `WebSocketStream` -- NSURLSessionWebSocketTask.

#include "http_bridge.hpp"
#include "platform/macos/http_client.hpp"
#include "winapi/networking/net_recorder.hpp"
#include "winapi/networking/networking_switches.hpp"

#include <vitreo/common.hpp>

#ifdef __APPLE__
#import <Foundation/Foundation.h>
#import <CFNetwork/CFNetwork.h>
#import <Network/Network.h>
#import <Security/SecProtocolOptions.h>
#import <JavaScriptCore/JavaScriptCore.h>
#import <SystemConfiguration/SystemConfiguration.h>
#import <SystemConfiguration/SCDynamicStoreCopyDHCPInfo.h>
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>

#include <condition_variable>
#include <deque>
#include <mutex>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <map>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

namespace vitreo::winapi::inline winhttp {

// =============================================================================
// Per-request transport log. touch /tmp/vitreo-http-log to enable; each
// process appends one line per HttpStream request to
// /tmp/vitreo-http-log.d/<pid>.txt (a marker file, because env vars do not
// reliably reach store-launched guests): connection reuse, connect time,
// time to the response head, wall time, and body bytes.
// =============================================================================

namespace {

bool http_log_enabled() {
    return switches::networking::http_log_marker.present();
}

std::FILE* http_log_file() {
    static std::FILE* file = [] {
        ::mkdir("/tmp/vitreo-http-log.d", 0755);
        char path[96];
        std::snprintf(path, sizeof(path), "/tmp/vitreo-http-log.d/%d.txt", static_cast<int>(::getpid()));
        std::FILE* f = std::fopen(path, "a");
        if (f) std::setvbuf(f, nullptr, _IOLBF, 0);
        return f;
    }();
    return file;
}

} // namespace

} // namespace vitreo::winapi::winhttp

// =============================================================================
// Streaming HttpStream: HTTP/1.1 over Network.framework
// =============================================================================
//
// One request is one HTTP/1.1 exchange (RFC 9112) on a TCP or TLS
// connection. The request head is the caller's header list, verbatim and in
// order; nothing is added. The response head is kept as received (status
// line and field lines in order) so WinHTTP and WinINet can answer every
// header query, raw blocks included. Connections are kept alive per
// scheme/host/port and reused; a request whose reused connection turns out
// to have been closed by the server before any response byte is retried once
// on a new connection (only when its body is replayable).
//
// TLS uses the system trust store with the host name as the reference
// identity. Network.framework applies the system proxy configuration (as
// NSURLSession did before). Each request runs on its own worker thread,
// which feeds the body queue the guest drains with read().

namespace vitreo::winapi::inline winhttp {
namespace {

using Clock = std::chrono::steady_clock;

// NSURLErrorDomain codes (Foundation NSURLError.h): the code space the
// WinHTTP and WinINet error maps read from error_code().
constexpr int kErrCancelled = -999;
constexpr int kErrBadURL = -1000;
constexpr int kErrTimedOut = -1001;
constexpr int kErrCannotFindHost = -1003;
constexpr int kErrCannotConnect = -1004;
constexpr int kErrConnectionLost = -1005;
constexpr int kErrBadServerResponse = -1011;
constexpr int kErrSecureConnectionFailed = -1200;

constexpr int kDefaultTimeoutMs = 60'000;       // connect and idle-read (as before)
constexpr std::size_t kReceiveChunk = 256 * 1024;
constexpr std::size_t kQueueHighWater = 16u * 1024 * 1024;
constexpr auto kIdleLifetime = std::chrono::seconds(60);
constexpr std::size_t kIdlePerOrigin = 6;

int map_nw_error(nw_error_t error, int fallback) {
    if (!error) return fallback;
    const int code = nw_error_get_error_code(error);
    switch (nw_error_get_error_domain(error)) {
    case nw_error_domain_dns:
        return kErrCannotFindHost;
    case nw_error_domain_tls:
        return kErrSecureConnectionFailed;
    case nw_error_domain_posix:
        switch (code) {
        case ECONNREFUSED: case EHOSTUNREACH: case ENETUNREACH: case EHOSTDOWN: case ENETDOWN:
        case EADDRNOTAVAIL:
            return kErrCannotConnect;
        case ETIMEDOUT:
            return kErrTimedOut;
        case ECONNRESET: case EPIPE: case ECONNABORTED: case ENOTCONN: case ESHUTDOWN:
            return kErrConnectionLost;
        case ECANCELED:
            return kErrCancelled;
        default:
            return fallback;
        }
    default:
        return fallback;
    }
}

// Deadline helper: timeout_ms < 0 waits forever.
template <class Pred>
bool wait_until(std::condition_variable& cv, std::unique_lock<std::mutex>& lk, int64_t timeout_ms, Pred pred) {
    if (timeout_ms < 0) { cv.wait(lk, pred); return true; }
    return cv.wait_for(lk, std::chrono::milliseconds(timeout_ms), pred);
}

/// One TCP (optionally TLS) connection. Input is pulled on demand: at most
/// one nw_connection_receive is outstanding, and its bytes collect in an
/// input buffer the owning request takes. A parked (idle) connection keeps
/// one receive armed so a server close or unexpected bytes mark it unusable.
class Connection : public std::enable_shared_from_this<Connection> {
public:
    explicit Connection(std::string origin) : m_origin(std::move(origin)) {}

    ~Connection() {
        if (m_conn) {
            nw_connection_cancel(m_conn);
            nw_release(m_conn);
        }
        if (m_queue) dispatch_release(m_queue);
    }

    const std::string& origin() const { return m_origin; }

    /// Connect (and handshake). False with @p error on failure or timeout.
    bool open(const http_wire::Url& url, const sockaddr* address,
              const HttpTransportTimeouts& timeouts, int& error) {
        const std::string port = std::to_string(url.port);
        nw_endpoint_t endpoint = address
            ? nw_endpoint_create_address(address)
            : nw_endpoint_create_host(url.host.c_str(), port.c_str());
        const char* server_name = url.host.c_str();
        nw_parameters_t params = url.tls
            ? nw_parameters_create_secure_tcp(^(nw_protocol_options_t tls) {
                  if (address) {
                      // Keep the original TLS peer identity when DNS and TCP
                      // run separately and the transport endpoint is numeric.
                      sec_protocol_options_t security = nw_tls_copy_sec_protocol_options(tls);
                      sec_protocol_options_set_tls_server_name(security, server_name);
                      sec_release(security);
                  }
              }, ^(nw_protocol_options_t tcp) {
                  if (address && timeouts.connect_ms >= 0) {
                      const auto seconds = (timeouts.connect_ms + 999) / 1000;
                      nw_tcp_options_set_connection_timeout(tcp, static_cast<uint32_t>(seconds));
                  }
              })
            : nw_parameters_create_secure_tcp(NW_PARAMETERS_DISABLE_PROTOCOL,
                                              NW_PARAMETERS_DEFAULT_CONFIGURATION);
        if (!endpoint || !params) {
            if (endpoint) nw_release(endpoint);
            if (params) nw_release(params);
            error = kErrBadURL;
            return false;
        }
        m_queue = dispatch_queue_create("vitreo.http.connection", DISPATCH_QUEUE_SERIAL);
        nw_connection_t connection = nw_connection_create(endpoint, params);
        nw_release(endpoint);
        nw_release(params);
        if (!connection) {
            error = kErrCannotConnect;
            return false;
        }
        std::weak_ptr<Connection> weak = weak_from_this();
        nw_connection_set_state_changed_handler(connection, ^(nw_connection_state_t state, nw_error_t err) {
            if (auto me = weak.lock()) me->on_state(state, err);
        });
        nw_connection_set_queue(connection, m_queue);

        std::unique_lock<std::mutex> lk(m_mu);
        if (m_state == State::Cancelled) {
            nw_release(connection);
            error = kErrCancelled;
            return false;
        }
        m_conn = connection;
        nw_connection_start(m_conn);
        // On secure address endpoints TCP applies its own establishment
        // deadline. The readiness wait also includes TLS, whose independent
        // start time is unavailable from Network.framework.
        int64_t readiness_ms = timeouts.connect_ms;
        if (address && url.tls) {
            readiness_ms = timeouts.connect_ms < 0 || timeouts.send_ms < 0
                ? -1 : ((timeouts.connect_ms + 999) / 1000) * 1000 + timeouts.send_ms;
        }
        const bool settled = wait_until(m_cv, lk, readiness_ms, [&] { return m_state != State::Preparing; });
        if (m_state == State::Ready) return true;
        error = !settled ? kErrTimedOut : (m_error != 0 ? m_error : kErrCannotConnect);
        lk.unlock();
        cancel();
        return false;
    }

    /// Queue @p size bytes and wait until the stack has taken them.
    bool send(const void* data, std::size_t size, int64_t timeout_ms, int& error) {
        if (size == 0) return true;
        dispatch_data_t content = dispatch_data_create(data, size, m_queue, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
        std::uint64_t ticket = 0;
        {
            std::lock_guard<std::mutex> lk(m_mu);
            if (m_state != State::Ready) {
                dispatch_release(content);
                error = m_error != 0 ? m_error : kErrConnectionLost;
                return false;
            }
            ticket = ++m_sends_issued;
        }
        auto me = shared_from_this();
        nw_connection_send(m_conn, content, NW_CONNECTION_DEFAULT_STREAM_CONTEXT, false, ^(nw_error_t err) {
            std::lock_guard<std::mutex> lk(me->m_mu);
            if (err && me->m_error == 0) me->m_error = map_nw_error(err, kErrConnectionLost);
            ++me->m_sends_done;
            me->m_cv.notify_all();
        });
        dispatch_release(content);
        std::unique_lock<std::mutex> lk(m_mu);
        const bool done = wait_until(m_cv, lk, timeout_ms, [&] {
            return m_sends_done >= ticket || m_state == State::Failed || m_state == State::Cancelled;
        });
        if (!done) { error = kErrTimedOut; return false; }
        if (m_error != 0 || m_sends_done < ticket) {
            error = m_error != 0 ? m_error : kErrConnectionLost;
            return false;
        }
        return true;
    }

    /// Append buffered input to @p out, waiting up to @p timeout_ms when none
    /// is buffered. Returns 1 when bytes were appended, 0 at end of stream,
    /// -1 on error (@p error set).
    int receive(std::vector<std::uint8_t>& out, int64_t timeout_ms, int& error) {
        std::unique_lock<std::mutex> lk(m_mu);
        if (m_in.empty() && !m_eof && m_error == 0) arm_receive_locked();
        const bool ready = wait_until(m_cv, lk, timeout_ms, [&] {
            return !m_in.empty() || m_eof || m_error != 0 || m_state == State::Cancelled;
        });
        if (!m_in.empty()) {
            out.insert(out.end(), m_in.begin(), m_in.end());
            m_in.clear();
            return 1;
        }
        if (m_error != 0) { error = m_error; return -1; }
        if (m_state == State::Cancelled) { error = kErrCancelled; return -1; }
        if (m_eof) return 0;
        error = ready ? kErrConnectionLost : kErrTimedOut;
        return -1;
    }

    /// Mark idle (and watch for the server closing it).
    void park() {
        std::lock_guard<std::mutex> lk(m_mu);
        m_idle_since = Clock::now();
        arm_receive_locked();
    }

    /// True when a parked connection may carry another request.
    bool reusable(Clock::time_point now) {
        std::lock_guard<std::mutex> lk(m_mu);
        return m_state == State::Ready && !m_eof && m_error == 0 && m_in.empty() &&
               now - m_idle_since < kIdleLifetime;
    }

    void cancel() {
        nw_connection_t connection = nullptr;
        {
            std::lock_guard<std::mutex> lk(m_mu);
            if (m_state == State::Cancelled) return;
            m_state = State::Cancelled;
            connection = m_conn;
            m_cv.notify_all();
        }
        if (connection) nw_connection_cancel(connection);
    }

    /// Connect/handshake time of this connection (log only).
    double connect_ms() const { return m_connect_ms; }

private:
    enum class State { Preparing, Ready, Failed, Cancelled };

    void on_state(nw_connection_state_t state, nw_error_t err) {
        std::lock_guard<std::mutex> lk(m_mu);
        switch (state) {
        case nw_connection_state_ready:
            if (m_state == State::Preparing) {
                m_state = State::Ready;
                m_connect_ms = std::chrono::duration<double, std::milli>(Clock::now() - m_created).count();
            }
            break;
        case nw_connection_state_waiting:
            // Waiting = the path or the peer refused (connection refused,
            // no route, DNS failure); WinHTTP and WinINet fail the request.
            if (m_state == State::Preparing) {
                m_state = State::Failed;
                m_error = map_nw_error(err, kErrCannotConnect);
            }
            break;
        case nw_connection_state_failed:
            if (m_state != State::Cancelled) m_state = State::Failed;
            if (m_error == 0) m_error = map_nw_error(err, kErrConnectionLost);
            break;
        case nw_connection_state_cancelled:
            m_state = State::Cancelled;
            break;
        default:
            break;
        }
        m_cv.notify_all();
    }

    void arm_receive_locked() {
        if (m_receive_pending || m_eof || m_error != 0 || m_state != State::Ready) return;
        m_receive_pending = true;
        auto me = shared_from_this();
        nw_connection_receive(m_conn, 1, kReceiveChunk,
                              ^(dispatch_data_t content, nw_content_context_t, bool is_complete, nw_error_t err) {
            std::lock_guard<std::mutex> lk(me->m_mu);
            me->m_receive_pending = false;
            if (content) {
                dispatch_data_apply(content, ^bool(dispatch_data_t, size_t, const void* bytes, size_t size) {
                    const auto* p = static_cast<const std::uint8_t*>(bytes);
                    me->m_in.insert(me->m_in.end(), p, p + size);
                    return true;
                });
            }
            // Network.framework may report completion alongside an error.
            // An orderly FIN is the completion with no transport error.
            if (err && me->m_error == 0)
                me->m_error = map_nw_error(err, kErrConnectionLost);
            if (is_complete && !err) me->m_eof = true;
            me->m_cv.notify_all();
        });
    }

    const std::string m_origin;
    nw_connection_t m_conn = nullptr;
    dispatch_queue_t m_queue = nullptr;
    std::mutex m_mu;
    std::condition_variable m_cv;
    State m_state = State::Preparing;
    int m_error = 0;
    bool m_receive_pending = false;
    bool m_eof = false;
    std::vector<std::uint8_t> m_in;
    std::uint64_t m_sends_issued = 0;
    std::uint64_t m_sends_done = 0;
    Clock::time_point m_created = Clock::now();
    Clock::time_point m_idle_since{};
    double m_connect_ms = 0;
};

/// Idle keep-alive connections per origin ("https://host:port").
class ConnectionPool {
public:
    std::shared_ptr<Connection> acquire(const std::string& origin) {
        const auto now = Clock::now();
        std::vector<std::shared_ptr<Connection>> stale;
        std::shared_ptr<Connection> found;
        {
            std::lock_guard<std::mutex> lk(m_mu);
            auto it = m_idle.find(origin);
            if (it != m_idle.end()) {
                auto& list = it->second;
                while (!list.empty()) {
                    auto c = std::move(list.back());
                    list.pop_back();
                    if (c->reusable(now)) { found = std::move(c); break; }
                    stale.push_back(std::move(c));
                }
                if (list.empty()) m_idle.erase(it);
            }
        }
        for (auto& c : stale) c->cancel();
        return found;
    }

    void release(std::shared_ptr<Connection> c) {
        c->park();
        std::vector<std::shared_ptr<Connection>> evicted;
        {
            std::lock_guard<std::mutex> lk(m_mu);
            const auto now = Clock::now();
            for (auto it = m_idle.begin(); it != m_idle.end();) {
                auto& list = it->second;
                for (auto c2 = list.begin(); c2 != list.end();) {
                    if ((*c2)->reusable(now)) { ++c2; continue; }
                    evicted.push_back(std::move(*c2));
                    c2 = list.erase(c2);
                }
                it = list.empty() ? m_idle.erase(it) : std::next(it);
            }
            auto& list = m_idle[c->origin()];
            list.push_back(std::move(c));
            while (list.size() > kIdlePerOrigin) {
                evicted.push_back(std::move(list.front()));
                list.erase(list.begin());
            }
        }
        for (auto& e : evicted) e->cancel();
    }

private:
    std::mutex m_mu;
    std::unordered_map<std::string, std::vector<std::shared_ptr<Connection>>> m_idle;
};

ConnectionPool& connection_pool() {
    static ConnectionPool* pool = new ConnectionPool();  // outlives exit-time workers
    return *pool;
}

} // namespace

struct HttpStream::Impl {
    // Request (immutable once the worker runs).
    std::string method;
    http_wire::Url url;
    std::string origin;
    std::string head_bytes;
    std::vector<uint8_t> body;
    bool streamed = false;
    uint64_t streamed_total = 0;
    HttpTransportTimeouts timeouts;
    HttpStream::ShortBody short_body = HttpStream::ShortBody::Error;

    mutable std::mutex mu;
    std::condition_variable cv;

    // Streamed request body handoff (guarded by mu).
    bool head_sent = false;
    uint64_t body_sent = 0;
    bool body_finished = false;
    std::shared_ptr<Connection> conn;  // active connection while the exchange runs

    // Response.
    bool headers_ready = false;
    int status_code = 0;
    http_wire::ResponseHead head;
    long long content_length = -1;

    std::deque<std::vector<uint8_t>> chunks;
    std::size_t queued_bytes = 0;
    std::size_t bytes_read = 0;

    bool finished = false;
    bool cancelled = false;
    std::string error;
    int error_code = 0;

    // Transport log (/tmp/vitreo-http-log).
    Clock::time_point log_start{};
    double log_ttfb_ms = -1;
    double log_connect_ms = -1;
    int log_reused = -1;
    int log_attempts = 0;
    std::size_t log_bytes = 0;

    void fail(int code, std::string text) {
        std::lock_guard<std::mutex> lk(mu);
        if (error.empty()) error = std::move(text);
        if (error_code == 0) error_code = code;
        finished = true;
        headers_ready = true;  // wait_headers unblocks on failure
        cv.notify_all();
    }

    void push_headers(http_wire::ResponseHead h) {
        std::lock_guard<std::mutex> lk(mu);
        status_code = h.status;
        content_length = -1;
        if (!h.find("Transfer-Encoding")) {
            if (const auto* cl = h.find("Content-Length")) {
                long long v = 0;
                bool ok = !cl->value.empty();
                for (char c : cl->value) {
                    if (c < '0' || c > '9') { ok = false; break; }
                    v = v * 10 + (c - '0');
                }
                if (ok) content_length = v;
            }
        }
        head = std::move(h);
        headers_ready = true;
        log_ttfb_ms = std::chrono::duration<double, std::milli>(Clock::now() - log_start).count();
        cv.notify_all();
    }

    // False when the request was cancelled while waiting for queue space.
    bool push_body(const uint8_t* data, std::size_t n) {
        if (n == 0) return true;
        std::unique_lock<std::mutex> lk(mu);
        cv.wait(lk, [&] { return cancelled || queued_bytes < kQueueHighWater; });
        if (cancelled) return false;
        chunks.emplace_back(data, data + n);
        queued_bytes += n;
        log_bytes += n;
        cv.notify_all();
        return true;
    }

    void push_finished() {
        std::lock_guard<std::mutex> lk(mu);
        finished = true;
        headers_ready = true;
        cv.notify_all();
    }

    bool is_cancelled() const {
        std::lock_guard<std::mutex> lk(mu);
        return cancelled;
    }

    void write_log() {
        if (networking::net_recorder() != nullptr) {
            std::unique_lock<std::mutex> lk(mu);
            const std::string detail = "status=" + std::to_string(status_code) + " port=" + std::to_string(url.port) +
                                       " bytes=" + std::to_string(log_bytes);
            const int code = error_code;
            lk.unlock();
            // NSURLErrorDomain codes are negative; the record keeps the digits.
            networking::record_result("http exchange", static_cast<u32>(code < 0 ? -code : code),
                                      std::chrono::duration<double, std::milli>(Clock::now() - log_start).count(),
                                      detail);
        }
        if (!http_log_enabled()) return;
        std::FILE* f = http_log_file();
        if (!f) return;
        const double wall = std::chrono::duration<double, std::milli>(Clock::now() - log_start).count();
        std::lock_guard<std::mutex> lk(mu);
        std::fprintf(f,
                     "pid=%d %s %s status=%d proto=http/1.1 reused=%d attempts=%d connect_ms=%.1f "
                     "ttfb_ms=%.1f wall_ms=%.1f bytes=%zu error=%d\n",
                     static_cast<int>(::getpid()), method.c_str(), origin.c_str(), status_code, log_reused,
                     log_attempts, log_connect_ms, log_ttfb_ms, wall, log_bytes, error_code);
    }
};

namespace {

enum class Exchange { Done, Failed, Retry };

struct HostResolution {
    bool finished = false;
    CFIndex error = 0;
};

std::vector<sockaddr_storage> resolve_addresses(const HttpStream::Impl& request,
                                                int& error) {
    std::vector<sockaddr_storage> addresses;
    const auto name = CFStringCreateWithCString(kCFAllocatorDefault, request.url.host.c_str(),
                                               kCFStringEncodingUTF8);
    if (!name) {
        error = kErrCannotFindHost;
        return addresses;
    }
    CFHostRef host = CFHostCreateWithName(kCFAllocatorDefault, name);
    CFRelease(name);
    if (!host) {
        error = kErrCannotFindHost;
        return addresses;
    }

    // CFHost supplies the system's complete address list on a private run
    // loop mode. A bounded loop iteration keeps request cancellation
    // responsive even when its DNS deadline is infinite.
    HostResolution resolution;
    CFHostClientContext context{0, &resolution, nullptr, nullptr, nullptr};
    const auto mode = CFSTR("VitreoHttpResolve");
    auto loop = CFRunLoopGetCurrent();
    if (!CFHostSetClient(host, [](CFHostRef, CFHostInfoType,
                                  const CFStreamError* status, void* info) {
            auto& result = *static_cast<HostResolution*>(info);
            result.error = status ? status->error : 0;
            result.finished = true;
        }, &context)) {
        CFRelease(host);
        error = kErrCannotFindHost;
        return addresses;
    }
    CFHostScheduleWithRunLoop(host, loop, mode);
    CFStreamError start_error{};
    const int64_t timeout_ms = request.timeouts.resolve_ms;
    const auto deadline = timeout_ms < 0 ? Clock::time_point::max()
        : Clock::now() + std::chrono::milliseconds(timeout_ms);
    if (CFHostStartInfoResolution(host, kCFHostAddresses, &start_error)) {
        while (!resolution.finished && !request.is_cancelled()) {
            const auto now = Clock::now();
            if (now >= deadline) {
                error = kErrTimedOut;
                break;
            }
            const double remaining = timeout_ms < 0 ? 0.05
                : std::chrono::duration<double>(deadline - now).count();
            CFRunLoopRunInMode(mode, std::min(remaining, 0.05), true);
        }
        if (request.is_cancelled()) error = kErrCancelled;
        if (resolution.finished && resolution.error == 0 && error == 0) {
            Boolean resolved = false;
            const auto results = CFHostGetAddressing(host, &resolved);
            if (resolved && results) {
                for (CFIndex i = 0; i < CFArrayGetCount(results); ++i) {
                    const auto data = static_cast<CFDataRef>(CFArrayGetValueAtIndex(results, i));
                    const auto size = CFDataGetLength(data);
                    if (size < static_cast<CFIndex>(sizeof(sockaddr)) ||
                        size > static_cast<CFIndex>(sizeof(sockaddr_storage))) continue;
                    sockaddr_storage address{};
                    std::memcpy(&address, CFDataGetBytePtr(data), static_cast<size_t>(size));
                    if (address.ss_family == AF_INET)
                        reinterpret_cast<sockaddr_in&>(address).sin_port = htons(request.url.port);
                    else if (address.ss_family == AF_INET6)
                        reinterpret_cast<sockaddr_in6&>(address).sin6_port = htons(request.url.port);
                    else
                        continue;
                    addresses.push_back(address);
                }
            }
        }
    }
    CFHostCancelInfoResolution(host, kCFHostAddresses);
    CFHostUnscheduleFromRunLoop(host, loop, mode);
    CFHostSetClient(host, nullptr, nullptr);
    CFRelease(host);
    if (addresses.empty() && error == 0) error = kErrCannotFindHost;
    return addresses;
}

// Runs one request/response on @p conn. Retry: the reused connection was
// already closed and nothing of the response arrived.
Exchange run_exchange(const std::shared_ptr<HttpStream::Impl>& s, const std::shared_ptr<Connection>& conn,
                      bool reused, bool may_retry) {
    int err = 0;
    const int64_t timeout = s->timeouts.receive_ms;
    // Request head (and an in-memory body) in one write.
    std::string first = s->head_bytes;
    const std::size_t initial_body = s->body.size();
    if (initial_body) first.append(reinterpret_cast<const char*>(s->body.data()), initial_body);
    if (!conn->send(first.data(), first.size(), s->timeouts.send_ms, err)) {
        if (reused && may_retry && err != kErrCancelled && !s->is_cancelled()) return Exchange::Retry;
        s->fail(err, "cannot send the request");
        return Exchange::Failed;
    }
    {
        std::lock_guard<std::mutex> lk(s->mu);
        s->body_sent = initial_body;
        s->head_sent = true;
        s->cv.notify_all();
    }
    if (s->streamed) {
        std::unique_lock<std::mutex> lk(s->mu);
        // The rest of the body arrives through write_body(); the response is
        // read once it is complete (or the caller ends it short).
        s->cv.wait(lk, [&] { return s->cancelled || s->finished || s->body_finished; });
        if (s->cancelled || s->finished) return Exchange::Failed;
    }

    // Response head; interim 1xx responses (other than 101) are skipped.
    std::vector<uint8_t> buf;
    http_wire::ResponseHead head;
    for (;;) {
        std::size_t consumed = 0;
        const auto parsed = buf.empty() ? http_wire::ParseResult::NeedMore
                                        : http_wire::parse_response_head(buf.data(), buf.size(), head, consumed);
        if (parsed == http_wire::ParseResult::Error) {
            s->fail(kErrBadServerResponse, "malformed response head");
            return Exchange::Failed;
        }
        if (parsed == http_wire::ParseResult::Done) {
            buf.erase(buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(consumed));
            if (head.status >= 100 && head.status < 200 && head.status != 101) continue;
            break;
        }
        const std::size_t before = buf.size();
        const int got = conn->receive(buf, timeout, err);
        if (got > 0) continue;
        const bool nothing = before == 0;
        if (reused && may_retry && nothing && !s->is_cancelled() && (got == 0 || err == kErrConnectionLost))
            return Exchange::Retry;
        s->fail(got == 0 ? kErrConnectionLost : err,
                got == 0 ? "connection closed before the response" : "receive failed");
        return Exchange::Failed;
    }
    const auto framing = http_wire::response_framing(s->method, head);
    if (!framing) {
        s->fail(kErrBadServerResponse, "invalid Content-Length");
        return Exchange::Failed;
    }
    s->push_headers(std::move(head));

    bool clean = true;
    switch (framing->kind) {
    case http_wire::BodyKind::None:
        break;
    case http_wire::BodyKind::Length: {
        std::uint64_t remaining = framing->length;
        for (;;) {
            const std::size_t take = static_cast<std::size_t>(std::min<std::uint64_t>(remaining, buf.size()));
            if (!s->push_body(buf.data(), take)) return Exchange::Failed;
            buf.erase(buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(take));
            remaining -= take;
            if (remaining == 0) break;
            const int got = conn->receive(buf, timeout, err);
            if (got > 0) continue;
            if (got == 0 && s->short_body == HttpStream::ShortBody::Eof) {
                clean = false;
                break;
            }
            s->fail(got == 0 ? kErrConnectionLost : err, "response body truncated");
            return Exchange::Failed;
        }
        break;
    }
    case http_wire::BodyKind::Chunked: {
        http_wire::ChunkedDecoder decoder;
        std::vector<uint8_t> payload;
        for (;;) {
            std::size_t used = 0;
            payload.clear();
            const auto r = decoder.feed(buf.data(), buf.size(), used, payload);
            buf.erase(buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(used));
            if (!s->push_body(payload.data(), payload.size())) return Exchange::Failed;
            if (r == http_wire::ChunkedDecoder::Result::Error) {
                s->fail(kErrBadServerResponse, "malformed chunked body");
                return Exchange::Failed;
            }
            if (r == http_wire::ChunkedDecoder::Result::Done) break;
            const int got = conn->receive(buf, timeout, err);
            if (got > 0) continue;
            s->fail(got == 0 ? kErrConnectionLost : err, "chunked body truncated");
            return Exchange::Failed;
        }
        break;
    }
    case http_wire::BodyKind::UntilClose:
        clean = false;
        for (;;) {
            if (!s->push_body(buf.data(), buf.size())) return Exchange::Failed;
            buf.clear();
            const int got = conn->receive(buf, timeout, err);
            if (got > 0) continue;
            if (got == 0) break;
            s->fail(err, "receive failed");
            return Exchange::Failed;
        }
        break;
    }
    {
        std::lock_guard<std::mutex> lk(s->mu);
        s->conn.reset();
    }
    // Bytes beyond the response (no pipelining) make the connection unusable.
    if (clean && framing->keep_alive && buf.empty() && !s->is_cancelled())
        connection_pool().release(conn);
    else
        conn->cancel();
    s->push_finished();
    return Exchange::Done;
}

void run_request(std::shared_ptr<HttpStream::Impl> s) {
    @autoreleasepool {
        // A streamed body cannot be replayed on a second connection.
        for (int attempt = 0; attempt < 2; ++attempt) {
            if (s->is_cancelled()) break;
            ++s->log_attempts;
            std::shared_ptr<Connection> conn = attempt == 0 ? connection_pool().acquire(s->origin) : nullptr;
            const bool reused = conn != nullptr;
            if (!conn) {
                int err = 0;
                std::vector<sockaddr_storage> addresses;
                if (s->timeouts.resolve_separately) {
                    addresses = resolve_addresses(*s, err);
                    if (addresses.empty()) {
                        s->fail(err, "cannot resolve the host");
                        break;
                    }
                }
                const auto connect = [&](const sockaddr* address) {
                    conn = std::make_shared<Connection>(s->origin);
                    {
                        std::lock_guard<std::mutex> lk(s->mu);
                        if (s->cancelled) return false;
                        s->conn = conn;
                    }
                    return conn->open(s->url, address, s->timeouts, err);
                };
                bool connected = false;
                if (s->timeouts.resolve_separately) {
                    for (const auto& address : addresses) {
                        if (s->is_cancelled()) break;
                        if ((connected = connect(reinterpret_cast<const sockaddr*>(&address)))) break;
                    }
                } else {
                    connected = connect(nullptr);
                }
                if (!connected) {
                    s->fail(s->is_cancelled() ? kErrCancelled : err, "cannot connect");
                    break;
                }
                s->log_connect_ms = conn->connect_ms();
            } else {
                std::lock_guard<std::mutex> lk(s->mu);
                if (s->cancelled) { conn->cancel(); break; }
                s->conn = conn;
            }
            s->log_reused = reused ? 1 : 0;
            const Exchange e = run_exchange(s, conn, reused, attempt == 0 && !s->streamed);
            if (e == Exchange::Retry) {
                conn->cancel();
                continue;
            }
            if (e == Exchange::Failed) conn->cancel();
            break;
        }
        {
            std::lock_guard<std::mutex> lk(s->mu);
            s->conn.reset();
            if (!s->finished) {
                if (s->error.empty()) s->error = "cancelled";
                if (s->error_code == 0) s->error_code = kErrCancelled;
                s->finished = true;
                s->headers_ready = true;
                s->cv.notify_all();
            }
        }
        s->write_log();
    }
}

} // namespace

HttpStream::HttpStream() : m_impl(std::make_shared<Impl>()) {}

HttpStream::~HttpStream() { cancel(); }

bool HttpStream::start(const std::string& method,
                       const std::string& url,
                       const std::vector<std::pair<std::string, std::string>>& hdrs,
                       const std::vector<uint8_t>& body,
                       bool unbounded_transport,
                       uint64_t streamed_total)
{
    const int64_t timeout = unbounded_transport ? -1 : kDefaultTimeoutMs;
    return start(method, url, hdrs, body,
                 {-1, timeout, timeout, timeout, false}, streamed_total);
}

bool HttpStream::start(const std::string& method,
                       const std::string& url,
                       const std::vector<std::pair<std::string, std::string>>& hdrs,
                       const std::vector<uint8_t>& body,
                       const HttpTransportTimeouts& timeouts,
                       uint64_t streamed_total,
                       ShortBody short_body)
{
    auto s = m_impl;
    const auto parsed = http_wire::parse_url(url);
    if (!parsed) {
        s->fail(kErrBadURL, "invalid URL");
        return false;
    }
    s->method = method;
    s->url = *parsed;
    s->origin = std::string(parsed->tls ? "https://" : "http://") + parsed->host + ":" +
                std::to_string(parsed->port);
    s->head_bytes = http_wire::serialize_request_head(method, parsed->target, hdrs);
    s->body = body;
    s->streamed = streamed_total > body.size();
    s->streamed_total = streamed_total;
    s->timeouts = timeouts;
    s->short_body = short_body;
    s->log_start = Clock::now();
    std::thread(run_request, s).detach();
    return true;
}

bool HttpStream::wait_sent()
{
    std::unique_lock<std::mutex> lk(m_impl->mu);
    m_impl->cv.wait(lk, [&] {
        return m_impl->head_sent || m_impl->finished || m_impl->cancelled;
    });
    return m_impl->head_sent && !m_impl->cancelled;
}

bool HttpStream::write_body(const void* data, std::size_t size)
{
    auto s = m_impl;
    if (!s->streamed) return false;
    std::shared_ptr<Connection> conn;
    {
        std::unique_lock<std::mutex> lk(s->mu);
        s->cv.wait(lk, [&] { return s->head_sent || s->finished || s->cancelled; });
        if (s->cancelled || s->finished || !s->conn) return false;
        conn = s->conn;
    }
    int err = 0;
    if (!conn->send(data, size, s->timeouts.send_ms, err)) {
        s->fail(err, "cannot send the request body");
        return false;
    }
    std::lock_guard<std::mutex> lk(s->mu);
    s->body_sent += size;
    if (s->body_sent >= s->streamed_total) {
        s->body_finished = true;
        s->cv.notify_all();
    }
    return true;
}

void HttpStream::finish_body()
{
    std::lock_guard<std::mutex> lk(m_impl->mu);
    m_impl->body_finished = true;
    m_impl->cv.notify_all();
}

int HttpStream::error_code() const noexcept
{
    std::lock_guard<std::mutex> lk(m_impl->mu);
    return m_impl->error_code;
}

bool HttpStream::wait_headers(int64_t timeout_ms)
{
    std::unique_lock<std::mutex> lk(m_impl->mu);
    wait_until(m_impl->cv, lk, timeout_ms, [&] { return m_impl->headers_ready; });
    return m_impl->status_code > 0;
}

bool HttpStream::headers_ready() const noexcept
{
    std::lock_guard<std::mutex> lk(m_impl->mu);
    return m_impl->headers_ready;
}

bool HttpStream::finished() const noexcept
{
    std::lock_guard<std::mutex> lk(m_impl->mu);
    return m_impl->finished && m_impl->queued_bytes == 0;
}

int HttpStream::status_code() const noexcept
{
    std::lock_guard<std::mutex> lk(m_impl->mu);
    return m_impl->status_code;
}

const http_wire::ResponseHead& HttpStream::response_head() const noexcept
{
    // Written once before headers_ready is set; stable afterwards.
    return m_impl->head;
}

long long HttpStream::content_length() const noexcept
{
    std::lock_guard<std::mutex> lk(m_impl->mu);
    return m_impl->content_length;
}

std::size_t HttpStream::available() const noexcept
{
    std::lock_guard<std::mutex> lk(m_impl->mu);
    return m_impl->queued_bytes;
}

std::size_t HttpStream::bytes_read() const noexcept
{
    std::lock_guard<std::mutex> lk(m_impl->mu);
    return m_impl->bytes_read;
}

bool HttpStream::wait_available(int64_t timeout_ms, std::size_t& available)
{
    available = 0;
    auto* s = m_impl.get();
    std::unique_lock<std::mutex> lk(s->mu);
    wait_until(s->cv, lk, timeout_ms, [&] { return s->queued_bytes > 0 || s->finished || s->cancelled; });
    if (s->queued_bytes > 0) { available = s->queued_bytes; return true; }
    if (s->cancelled) return false;
    if (s->finished) return s->error.empty();
    return false;
}

int HttpStream::read(void* dst, std::size_t cap, int64_t timeout_ms)
{
    if (!dst || cap == 0) return -1;
    auto* s = m_impl.get();
    std::unique_lock<std::mutex> lk(s->mu);
    wait_until(s->cv, lk, timeout_ms, [&] { return s->queued_bytes > 0 || s->finished || s->cancelled; });
    if (s->queued_bytes == 0) {
        if (s->cancelled) return -1;
        // A transfer that ended with an error is a failure, not end-of-data.
        if (s->finished) return s->error.empty() ? 0 : -1;
        return -1;  // timed out
    }
    std::size_t copied = 0;
    auto* out = static_cast<uint8_t*>(dst);
    while (copied < cap && !s->chunks.empty()) {
        auto& front = s->chunks.front();
        const std::size_t want = std::min(cap - copied, front.size());
        std::memcpy(out + copied, front.data(), want);
        copied += want;
        s->queued_bytes -= want;
        if (want == front.size()) s->chunks.pop_front();
        else front.erase(front.begin(), front.begin() + static_cast<std::ptrdiff_t>(want));
    }
    s->bytes_read += copied;
    s->cv.notify_all();  // queue space for the worker
    return static_cast<int>(copied);
}

void HttpStream::cancel()
{
    std::shared_ptr<Connection> conn;
    {
        std::lock_guard<std::mutex> lk(m_impl->mu);
        if (m_impl->cancelled) return;
        if (m_impl->finished && !m_impl->conn) {
            // Complete (or failed) exchange: nothing on the wire to abort.
            m_impl->cancelled = true;
            m_impl->cv.notify_all();
            return;
        }
        m_impl->cancelled = true;
        if (m_impl->error.empty()) m_impl->error = "cancelled";
        if (m_impl->error_code == 0) m_impl->error_code = kErrCancelled;
        m_impl->finished = true;
        m_impl->headers_ready = true;
        conn = m_impl->conn;
        m_impl->cv.notify_all();
    }
    if (conn) conn->cancel();
}

const std::string& HttpStream::error() const noexcept
{
    std::lock_guard<std::mutex> lk(m_impl->mu);
    return m_impl->error;
}

} // namespace vitreo::winapi::winhttp

// =============================================================================
// WinHTTP WebSocket transport
// =============================================================================

@class VitreoWebSocketDelegate;

namespace vitreo::winapi::inline winhttp {

struct WebSocketStream::Impl {
    // Owned (+1), as in HttpStream::Impl: this file is built without ARC.
    NSURLSession* session = nil;
    NSURLSessionWebSocketTask* task = nil;
    VitreoWebSocketDelegate* delegate = nil;

    mutable std::mutex mu;
    std::condition_variable cv;
    bool opened = false;
    bool closed = false;
    bool cancelled = false;
    bool receive_pending = false;
    bool message_ready = false;
    bool message_utf8 = false;
    std::vector<uint8_t> message;
    std::size_t message_offset = 0;
    std::string error;
    bool peer_closed = false;          ///< the peer's close frame arrived
    bool failed = false;               ///< the connection ended with an error
    uint16_t peer_code = 0;
    std::vector<uint8_t> peer_reason;

    void mark_open() {
        std::lock_guard<std::mutex> lock(mu);
        opened = true;
        cv.notify_all();
    }

    void mark_closed(std::string detail = {}) {
        std::lock_guard<std::mutex> lock(mu);
        if (!detail.empty() && error.empty()) error = std::move(detail);
        closed = true;
        receive_pending = false;
        cv.notify_all();
    }

    void push_message(std::vector<uint8_t> bytes, bool utf8) {
        std::lock_guard<std::mutex> lock(mu);
        message = std::move(bytes);
        message_offset = 0;
        message_utf8 = utf8;
        message_ready = true;
        receive_pending = false;
        cv.notify_all();
    }
};

} // namespace vitreo::winapi::winhttp

@interface VitreoWebSocketDelegate : NSObject <NSURLSessionWebSocketDelegate>
@property (nonatomic, assign) vitreo::winapi::WebSocketStream::Impl* impl;
@end

@implementation VitreoWebSocketDelegate

- (void)URLSession:(NSURLSession*)session
     webSocketTask:(NSURLSessionWebSocketTask*)webSocketTask
didOpenWithProtocol:(NSString*)protocol
{
    (void)session; (void)webSocketTask; (void)protocol;
    if (self.impl) self.impl->mark_open();
}

- (void)URLSession:(NSURLSession*)session
     webSocketTask:(NSURLSessionWebSocketTask*)webSocketTask
  didCloseWithCode:(NSURLSessionWebSocketCloseCode)closeCode
             reason:(NSData*)reason
{
    (void)session; (void)webSocketTask;
    if (!self.impl) return;
    {
        std::lock_guard<std::mutex> lock(self.impl->mu);
        self.impl->peer_closed = true;
        self.impl->peer_code = static_cast<uint16_t>(closeCode);
        const auto* begin = static_cast<const uint8_t*>(reason.bytes);
        self.impl->peer_reason.assign(begin, begin + reason.length);
    }
    self.impl->mark_closed();
}

- (void)URLSession:(NSURLSession*)session
              task:(NSURLSessionTask*)task
didCompleteWithError:(NSError*)error
{
    (void)session; (void)task;
    if (!self.impl || !error) return;
    {
        std::lock_guard<std::mutex> lock(self.impl->mu);
        if (!self.impl->peer_closed) self.impl->failed = true;
    }
    self.impl->mark_closed(std::string([[error localizedDescription] UTF8String]));
}

@end

namespace vitreo::winapi::inline winhttp {

WebSocketStream::WebSocketStream() : m_impl(std::make_unique<Impl>()) {}

WebSocketStream::~WebSocketStream() {
    cancel();
    if (!m_impl) return;
    @autoreleasepool {
        if (m_impl->delegate) m_impl->delegate.impl = nullptr;
        [m_impl->session finishTasksAndInvalidate];
        [m_impl->task release];
        [m_impl->session release];
        [m_impl->delegate release];
        m_impl->task = nil;
        m_impl->session = nil;
        m_impl->delegate = nil;
    }
}

bool WebSocketStream::start(
    const std::string& url,
    const std::unordered_map<std::string, std::string>& headers) {
    if (!m_impl) return false;
    @autoreleasepool {
        NSString* text = [[NSString alloc] initWithUTF8String:url.c_str()];
        NSURL* endpoint = [NSURL URLWithString:text];
        if (!endpoint) {
            m_impl->mark_closed("invalid WebSocket URL");
            return false;
        }

        NSMutableURLRequest* request =
            [NSMutableURLRequest requestWithURL:endpoint];
        request.timeoutInterval = 60.0;
        for (const auto& [key, value] : headers) {
            std::string lower = key;
            std::transform(lower.begin(), lower.end(), lower.begin(),
                           [](unsigned char c) {
                               return static_cast<char>(std::tolower(c));
                           });
            if (lower == "connection" || lower == "upgrade" ||
                lower == "host" || lower.starts_with("sec-websocket-")) {
                continue;
            }
            NSString* native_key =
                [[NSString alloc] initWithUTF8String:key.c_str()];
            NSString* native_value =
                [[NSString alloc] initWithUTF8String:value.c_str()];
            [request setValue:native_value forHTTPHeaderField:native_key];
        }

        VitreoWebSocketDelegate* delegate =
            [[VitreoWebSocketDelegate alloc] init];
        delegate.impl = m_impl.get();
        m_impl->delegate = delegate;

        NSURLSessionConfiguration* config =
            [NSURLSessionConfiguration ephemeralSessionConfiguration];
        config.timeoutIntervalForRequest = 60.0;
        config.timeoutIntervalForResource = 3600.0;
        m_impl->session =
            [[NSURLSession sessionWithConfiguration:config
                                           delegate:delegate
                                      delegateQueue:nil] retain];
        m_impl->task = [[m_impl->session webSocketTaskWithRequest:request] retain];
        [m_impl->task resume];
    }
    return true;
}

bool WebSocketStream::wait_open(int timeout_ms) {
    if (!m_impl) return false;
    std::unique_lock<std::mutex> lock(m_impl->mu);
    const auto ready = [&] { return m_impl->opened || m_impl->closed; };
    if (timeout_ms < 0) {
        m_impl->cv.wait(lock, ready);
    } else {
        (void)m_impl->cv.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                                 ready);
    }
    return m_impl->opened && !m_impl->closed;
}

int WebSocketStream::send(const void* data, std::size_t size, bool utf8,
                          int timeout_ms) {
    if (!m_impl || (data == nullptr && size != 0)) return -1;
    @autoreleasepool {
        NSURLSessionWebSocketMessage* message = nil;
        if (utf8) {
            NSString* string = [[NSString alloc]
                initWithBytes:data length:size encoding:NSUTF8StringEncoding];
            if (!string) return -1;
            message = [[NSURLSessionWebSocketMessage alloc]
                initWithString:string];
        } else {
            NSData* bytes = [NSData dataWithBytes:data length:size];
            message = [[NSURLSessionWebSocketMessage alloc]
                initWithData:bytes];
        }

        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        __block NSError* result_error = nil;
        [m_impl->task sendMessage:message completionHandler:^(NSError* error) {
            result_error = error;
            dispatch_semaphore_signal(done);
        }];
        const dispatch_time_t deadline = timeout_ms < 0
            ? DISPATCH_TIME_FOREVER
            : dispatch_time(DISPATCH_TIME_NOW,
                            static_cast<int64_t>(timeout_ms) * NSEC_PER_MSEC);
        // Built without ARC: release the +1 from dispatch_semaphore_create on
        // both exits. The completion block holds its own reference.
        const bool timed_out = dispatch_semaphore_wait(done, deadline) != 0;
        dispatch_release(done);
        if (timed_out) return -1;
        return result_error == nil ? 0 : -1;
    }
}

int WebSocketStream::receive(void* data, std::size_t capacity,
                             std::size_t& bytes_read, bool& utf8, bool& final,
                             bool& closed, int timeout_ms) {
    bytes_read = 0;
    utf8 = false;
    final = true;
    closed = false;
    if (!m_impl || data == nullptr || capacity == 0) return -1;

    std::unique_lock<std::mutex> lock(m_impl->mu);
    if (!m_impl->message_ready && !m_impl->closed &&
        !m_impl->receive_pending) {
        m_impl->receive_pending = true;
        VitreoWebSocketDelegate* delegate = m_impl->delegate;
        [m_impl->task receiveMessageWithCompletionHandler:
            ^(NSURLSessionWebSocketMessage* message, NSError* error) {
                auto* impl = delegate.impl;
                if (!impl) return;
                if (error || !message) {
                    impl->mark_closed(error
                        ? std::string([[error localizedDescription] UTF8String])
                        : std::string{});
                    return;
                }
                if (message.type == NSURLSessionWebSocketMessageTypeString) {
                    NSData* encoded =
                        [message.string dataUsingEncoding:NSUTF8StringEncoding];
                    const auto* begin =
                        static_cast<const uint8_t*>(encoded.bytes);
                    impl->push_message(
                        std::vector<uint8_t>(begin, begin + encoded.length),
                        true);
                } else {
                    const auto* begin =
                        static_cast<const uint8_t*>(message.data.bytes);
                    impl->push_message(std::vector<uint8_t>(
                        begin, begin + message.data.length), false);
                }
            }];
    }

    const auto ready = [&] {
        return m_impl->message_ready || m_impl->closed || m_impl->cancelled;
    };
    if (!ready()) {
        if (timeout_ms < 0) {
            m_impl->cv.wait(lock, ready);
        } else {
            (void)m_impl->cv.wait_for(
                lock, std::chrono::milliseconds(timeout_ms), ready);
        }
    }
    if (!m_impl->message_ready) {
        closed = m_impl->closed;
        return closed ? 0 : -1;
    }

    const std::size_t remaining =
        m_impl->message.size() - m_impl->message_offset;
    bytes_read = std::min(capacity, remaining);
    std::memcpy(data, m_impl->message.data() + m_impl->message_offset,
                bytes_read);
    m_impl->message_offset += bytes_read;
    utf8 = m_impl->message_utf8;
    final = m_impl->message_offset == m_impl->message.size();
    if (final) {
        m_impl->message.clear();
        m_impl->message_offset = 0;
        m_impl->message_ready = false;
    }
    return 0;
}

int WebSocketStream::shutdown(std::uint16_t status, const void* reason,
                              std::size_t reason_size) {
    if (!m_impl || (reason == nullptr && reason_size != 0) ||
        reason_size > 123) {
        return -1;
    }
    @autoreleasepool {
        NSData* native_reason = reason_size == 0
            ? nil : [NSData dataWithBytes:reason length:reason_size];
        [m_impl->task cancelWithCloseCode:
            static_cast<NSURLSessionWebSocketCloseCode>(status)
                                      reason:native_reason];
    }
    return 0;
}

int WebSocketStream::close(std::uint16_t status, const void* reason,
                           std::size_t reason_size, int timeout_ms,
                           std::uint16_t& peer_status,
                           std::vector<std::uint8_t>& peer_reason) {
    if (!m_impl || (reason == nullptr && reason_size != 0) || reason_size > 123) {
        return -1;
    }
    {
        std::lock_guard<std::mutex> lock(m_impl->mu);
        if (m_impl->failed || (m_impl->closed && !m_impl->peer_closed)) return -1;
    }
    @autoreleasepool {
        NSData* native_reason = reason_size == 0
            ? nil : [NSData dataWithBytes:reason length:reason_size];
        [m_impl->task cancelWithCloseCode:
            static_cast<NSURLSessionWebSocketCloseCode>(status)
                                      reason:native_reason];
    }
    std::unique_lock<std::mutex> lock(m_impl->mu);
    const auto done = [&] { return m_impl->closed || m_impl->cancelled; };
    if (timeout_ms < 0) m_impl->cv.wait(lock, done);
    else if (!m_impl->cv.wait_for(lock, std::chrono::milliseconds(timeout_ms), done)) return -2;
    if (m_impl->failed && !m_impl->peer_closed) return -1;
    peer_status = m_impl->peer_closed ? m_impl->peer_code : 0;
    if (m_impl->peer_closed) {
        peer_reason = m_impl->peer_reason;
    } else {
        // The task completed after our close frame without reporting the
        // peer's: the close handshake ended with the connection, cleanly.
        peer_status = static_cast<std::uint16_t>(
            m_impl->task.closeCode != NSURLSessionWebSocketCloseCodeInvalid
                ? m_impl->task.closeCode : 1005);
        const auto* begin = static_cast<const uint8_t*>(m_impl->task.closeReason.bytes);
        peer_reason.assign(begin, begin + m_impl->task.closeReason.length);
    }
    return 0;
}

bool WebSocketStream::peer_close(std::uint16_t& status,
                                 std::vector<std::uint8_t>& reason) const {
    std::lock_guard<std::mutex> lock(m_impl->mu);
    if (!m_impl->peer_closed) return false;
    status = m_impl->peer_code;
    reason = m_impl->peer_reason;
    return true;
}

void WebSocketStream::cancel() {
    if (!m_impl) return;
    @autoreleasepool {
        {
            std::lock_guard<std::mutex> lock(m_impl->mu);
            if (m_impl->cancelled) return;
            m_impl->cancelled = true;
            m_impl->closed = true;
            m_impl->cv.notify_all();
        }
        [m_impl->task cancel];
    }
}

const std::string& WebSocketStream::error() const noexcept {
    if (!m_impl) {
        static const std::string empty;
        return empty;
    }
    std::lock_guard<std::mutex> lock(m_impl->mu);
    return m_impl->error;
}

} // namespace vitreo::winapi::winhttp

// =============================================================================
// System proxy settings and PAC evaluation (WinHTTP autoproxy)
// =============================================================================

namespace vitreo::winapi::inline winhttp {
namespace {

std::string cf_string(CFTypeRef value) {
    if (!value || CFGetTypeID(value) != CFStringGetTypeID()) return {};
    CFStringRef s = static_cast<CFStringRef>(value);
    const CFIndex max = CFStringGetMaximumSizeForEncoding(CFStringGetLength(s), kCFStringEncodingUTF8) + 1;
    std::string out(static_cast<size_t>(max), '\0');
    if (!CFStringGetCString(s, out.data(), max, kCFStringEncodingUTF8)) return {};
    out.resize(std::strlen(out.c_str()));
    return out;
}

int cf_int(CFDictionaryRef d, CFStringRef key) {
    CFTypeRef v = CFDictionaryGetValue(d, key);
    int out = 0;
    if (v && CFGetTypeID(v) == CFNumberGetTypeID())
        CFNumberGetValue(static_cast<CFNumberRef>(v), kCFNumberIntType, &out);
    return out;
}

// First IPv4 address of @p host, or empty.
std::string resolve_ipv4(const std::string& host) {
    addrinfo hints{};
    hints.ai_family = AF_INET;
    addrinfo* list = nullptr;
    if (getaddrinfo(host.c_str(), nullptr, &hints, &list) != 0 || !list) return {};
    char text[INET_ADDRSTRLEN] = {};
    inet_ntop(AF_INET, &reinterpret_cast<sockaddr_in*>(list->ai_addr)->sin_addr, text, sizeof(text));
    freeaddrinfo(list);
    return text;
}

// Every address of @p host (IPv6 and IPv4), ';'-separated.
std::string resolve_all(const std::string& host) {
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* list = nullptr;
    if (getaddrinfo(host.c_str(), nullptr, &hints, &list) != 0 || !list) return {};
    std::string out;
    for (addrinfo* a = list; a; a = a->ai_next) {
        char text[INET6_ADDRSTRLEN] = {};
        if (a->ai_family == AF_INET)
            inet_ntop(AF_INET, &reinterpret_cast<sockaddr_in*>(a->ai_addr)->sin_addr, text, sizeof(text));
        else if (a->ai_family == AF_INET6)
            inet_ntop(AF_INET6, &reinterpret_cast<sockaddr_in6*>(a->ai_addr)->sin6_addr, text, sizeof(text));
        else
            continue;
        if (out.find(text) != std::string::npos) continue;
        if (!out.empty()) out += ';';
        out += text;
    }
    freeaddrinfo(list);
    return out;
}

// Addresses of the up, non-loopback interfaces (IPv4 first when @p v4_only).
std::string local_addresses(bool v4_only) {
    ifaddrs* list = nullptr;
    if (getifaddrs(&list) != 0) return v4_only ? "127.0.0.1" : "";
    std::string out;
    for (ifaddrs* i = list; i; i = i->ifa_next) {
        if (!i->ifa_addr || !(i->ifa_flags & IFF_UP) || (i->ifa_flags & IFF_LOOPBACK)) continue;
        char text[INET6_ADDRSTRLEN] = {};
        if (i->ifa_addr->sa_family == AF_INET)
            inet_ntop(AF_INET, &reinterpret_cast<sockaddr_in*>(i->ifa_addr)->sin_addr, text, sizeof(text));
        else if (!v4_only && i->ifa_addr->sa_family == AF_INET6)
            inet_ntop(AF_INET6, &reinterpret_cast<sockaddr_in6*>(i->ifa_addr)->sin6_addr, text, sizeof(text));
        else
            continue;
        if (v4_only) { out = text; break; }
        if (!out.empty()) out += ';';
        out += text;
    }
    freeifaddrs(list);
    if (v4_only && out.empty()) out = "127.0.0.1";
    return out;
}

std::string js_string(JSContextRef ctx, JSValueRef value) {
    JSStringRef s = JSValueToStringCopy(ctx, value, nullptr);
    if (!s) return {};
    const size_t max = JSStringGetMaximumUTF8CStringSize(s);
    std::string out(max, '\0');
    const size_t n = JSStringGetUTF8CString(s, out.data(), max);
    JSStringRelease(s);
    out.resize(n > 0 ? n - 1 : 0);
    return out;
}

JSValueRef js_make_string(JSContextRef ctx, const std::string& text) {
    JSStringRef s = JSStringCreateWithUTF8CString(text.c_str());
    JSValueRef v = JSValueMakeString(ctx, s);
    JSStringRelease(s);
    return v;
}

JSValueRef native_resolve(JSContextRef ctx, JSObjectRef, JSObjectRef, size_t argc,
                          const JSValueRef argv[], JSValueRef*) {
    if (argc < 1) return JSValueMakeNull(ctx);
    const std::string ip = resolve_ipv4(js_string(ctx, argv[0]));
    return ip.empty() ? JSValueMakeNull(ctx) : js_make_string(ctx, ip);
}
JSValueRef native_resolve_all(JSContextRef ctx, JSObjectRef, JSObjectRef, size_t argc,
                              const JSValueRef argv[], JSValueRef*) {
    return js_make_string(ctx, argc < 1 ? std::string() : resolve_all(js_string(ctx, argv[0])));
}
JSValueRef native_my_ip(JSContextRef ctx, JSObjectRef, JSObjectRef, size_t,
                        const JSValueRef[], JSValueRef*) {
    return js_make_string(ctx, local_addresses(true));
}
JSValueRef native_my_ip_all(JSContextRef ctx, JSObjectRef, JSObjectRef, size_t,
                            const JSValueRef[], JSValueRef*) {
    return js_make_string(ctx, local_addresses(false));
}

// The PAC helper library (Netscape proxy auto-config specification plus the
// Microsoft IPv6 extensions). Semantics checked against Windows' own library
// by http_winhttp_handles_probe (helpers.pac): dnsDomainIs and shExpMatch are
// case-sensitive, shExpMatch matches the whole string with only * and ?.
constexpr const char* kPacPrelude = R"JS(
function isPlainHostName(host) { return host.indexOf('.') < 0; }
function dnsDomainIs(host, domain) {
  return host.length >= domain.length && host.substring(host.length - domain.length) == domain;
}
function localHostOrDomainIs(host, hostdom) {
  return host == hostdom || (host.indexOf('.') < 0 && hostdom.lastIndexOf(host + '.', 0) == 0);
}
function dnsResolve(host) { return __vitreoResolve(String(host)); }
function dnsResolveEx(host) { return __vitreoResolveAll(String(host)); }
function isResolvable(host) { return __vitreoResolve(String(host)) !== null; }
function isResolvableEx(host) { return __vitreoResolveAll(String(host)) !== ""; }
function myIpAddress() { return __vitreoMyIp(); }
function myIpAddressEx() { return __vitreoMyIpAll(); }
function dnsDomainLevels(host) { return host.split('.').length - 1; }
function __ipv4(text) {
  var parts = String(text).split('.');
  if (parts.length != 4) return null;
  var value = 0;
  for (var i = 0; i < 4; ++i) {
    if (!/^[0-9]+$/.test(parts[i])) return null;
    var n = parseInt(parts[i], 10);
    if (n > 255) return null;
    value = value * 256 + n;
  }
  return value;
}
function isInNet(host, pattern, mask) {
  var a = __ipv4(host);
  if (a === null) { var r = __vitreoResolve(String(host)); if (r === null) return false; a = __ipv4(r); }
  var p = __ipv4(pattern), m = __ipv4(mask);
  if (a === null || p === null || m === null) return false;
  return ((a & m) >>> 0) == ((p & m) >>> 0);
}
function __ipv6(text) {
  var s = String(text); var halves = s.split('::');
  if (halves.length > 2) return null;
  function groups(t) { return t === '' ? [] : t.split(':'); }
  var head = groups(halves[0]), tail = halves.length == 2 ? groups(halves[1]) : [];
  var missing = 8 - head.length - tail.length;
  if (halves.length == 1 && missing != 0) return null;
  if (missing < 0) return null;
  var all = head.concat(new Array(halves.length == 2 ? missing : 0).fill('0'), tail);
  var bytes = [];
  for (var i = 0; i < 8; ++i) {
    if (!/^[0-9a-fA-F]{1,4}$/.test(all[i])) return null;
    var v = parseInt(all[i], 16); bytes.push(v >> 8, v & 255);
  }
  return bytes;
}
function isInNetEx(ip, prefix) {
  var slash = String(prefix).indexOf('/');
  if (slash < 0) return false;
  var bits = parseInt(String(prefix).substring(slash + 1), 10), net = String(prefix).substring(0, slash);
  var a4 = __ipv4(ip), n4 = __ipv4(net);
  if (a4 !== null && n4 !== null) {
    if (bits < 0 || bits > 32) return false;
    var mask = bits == 0 ? 0 : (0xFFFFFFFF << (32 - bits)) >>> 0;
    return ((a4 & mask) >>> 0) == ((n4 & mask) >>> 0);
  }
  var a6 = __ipv6(ip), n6 = __ipv6(net);
  if (a6 === null || n6 === null || bits < 0 || bits > 128) return false;
  for (var i = 0; i < 16 && bits > 0; ++i, bits -= 8) {
    var m = bits >= 8 ? 255 : (255 << (8 - bits)) & 255;
    if ((a6[i] & m) != (n6[i] & m)) return false;
  }
  return true;
}
function sortIpAddressList(list) {
  var items = String(list).split(';');
  var v6 = [], v4 = [];
  for (var i = 0; i < items.length; ++i) {
    if (__ipv4(items[i]) !== null) v4.push(items[i]);
    else if (__ipv6(items[i]) !== null) v6.push(items[i]);
    else return false;
  }
  function cmp6(x, y) { var a = __ipv6(x), b = __ipv6(y); for (var i = 0; i < 16; ++i) if (a[i] != b[i]) return a[i] - b[i]; return 0; }
  v6.sort(cmp6); v4.sort(function (x, y) { return __ipv4(x) - __ipv4(y); });
  return v6.concat(v4).join(';');
}
function getClientVersion() { return "1.0"; }
function shExpMatch(str, shexp) {
  var re = '';
  for (var i = 0; i < shexp.length; ++i) {
    var c = shexp.charAt(i);
    if (c == '*') re += '.*';
    else if (c == '?') re += '.';
    else re += c.replace(/[\\^$.|+()\[\]{}\/]/g, '\\$&');
  }
  return new RegExp('^' + re + '$').test(String(str));
}
var __days = ["SUN", "MON", "TUE", "WED", "THU", "FRI", "SAT"];
var __months = ["JAN", "FEB", "MAR", "APR", "MAY", "JUN", "JUL", "AUG", "SEP", "OCT", "NOV", "DEC"];
function __args(a) {
  var list = Array.prototype.slice.call(a), gmt = false;
  if (list.length && list[list.length - 1] === "GMT") { gmt = true; list.pop(); }
  return { list: list, now: new Date(), gmt: gmt };
}
function weekdayRange() {
  var x = __args(arguments), day = x.gmt ? x.now.getUTCDay() : x.now.getDay();
  var a = __days.indexOf(x.list[0]), b = x.list.length > 1 ? __days.indexOf(x.list[1]) : a;
  if (a < 0 || b < 0) return false;
  return a <= b ? (day >= a && day <= b) : (day >= a || day <= b);
}
function dateRange() {
  var x = __args(arguments), n = x.now;
  var cur = { d: x.gmt ? n.getUTCDate() : n.getDate(), m: x.gmt ? n.getUTCMonth() : n.getMonth(),
              y: x.gmt ? n.getUTCFullYear() : n.getFullYear() };
  function field(v) { return typeof v === "string" ? ["m", __months.indexOf(v)] : v > 31 ? ["y", v] : ["d", v]; }
  var list = x.list;
  if (list.length == 1) { var f = field(list[0]); return cur[f[0]] == f[1]; }
  if (list.length % 2) return false;
  var half = list.length / 2, lo = {}, hi = {}, keys = [];
  for (var i = 0; i < half; ++i) { var p = field(list[i]), q = field(list[half + i]); lo[p[0]] = p[1]; hi[q[0]] = q[1]; if (keys.indexOf(p[0]) < 0) keys.push(p[0]); }
  function key(o) { return (keys.indexOf("y") >= 0 ? o.y : 0) * 10000 + (keys.indexOf("m") >= 0 ? o.m : 0) * 100 + (keys.indexOf("d") >= 0 ? o.d : 0); }
  var l = key(lo), h = key(hi), c = key(cur);
  return l <= h ? (c >= l && c <= h) : (c >= l || c <= h);
}
function timeRange() {
  var x = __args(arguments), n = x.now, list = x.list;
  var hh = x.gmt ? n.getUTCHours() : n.getHours(), mm = x.gmt ? n.getUTCMinutes() : n.getMinutes(),
      ss = x.gmt ? n.getUTCSeconds() : n.getSeconds();
  if (list.length == 1) return hh == list[0];
  var c = hh * 3600 + mm * 60 + ss, l, h;
  if (list.length == 2) { l = list[0] * 3600; h = list[1] * 3600; }
  else if (list.length == 4) { l = list[0] * 3600 + list[1] * 60; h = list[2] * 3600 + list[3] * 60; }
  else if (list.length == 6) { l = list[0] * 3600 + list[1] * 60 + list[2]; h = list[3] * 3600 + list[4] * 60 + list[5]; }
  else return false;
  return l <= h ? (c >= l && c < h) : (c >= l || c < h);
}
function alert(message) {}
)JS";

bool evaluate_pac(const std::string& script, const ProxyQuery& query, std::string& result,
                  bool& has_result) {
    has_result = false;
    JSGlobalContextRef ctx = JSGlobalContextCreate(nullptr);
    if (!ctx) return false;
    JSObjectRef global = JSContextGetGlobalObject(ctx);
    struct Native { const char* name; JSObjectCallAsFunctionCallback fn; };
    const Native natives[] = {
        {"__vitreoResolve", native_resolve}, {"__vitreoResolveAll", native_resolve_all},
        {"__vitreoMyIp", native_my_ip}, {"__vitreoMyIpAll", native_my_ip_all},
    };
    for (const auto& n : natives) {
        JSStringRef name = JSStringCreateWithUTF8CString(n.name);
        JSObjectSetProperty(ctx, global, name, JSObjectMakeFunctionWithCallback(ctx, name, n.fn),
                            kJSPropertyAttributeNone, nullptr);
        JSStringRelease(name);
    }
    bool ok = true;
    const char* const sources[2] = {kPacPrelude, script.c_str()};
    for (const char* source : sources) {
        JSStringRef text = JSStringCreateWithUTF8CString(source);
        JSValueRef exception = nullptr;
        JSEvaluateScript(ctx, text, nullptr, nullptr, 1, &exception);
        JSStringRelease(text);
        if (exception) { ok = false; break; }
    }
    if (ok) {
        JSStringRef name = JSStringCreateWithUTF8CString("FindProxyForURL");
        JSValueRef fn = JSObjectGetProperty(ctx, global, name, nullptr);
        JSStringRelease(name);
        if (!fn || !JSValueIsObject(ctx, fn) ||
            !JSObjectIsFunction(ctx, JSValueToObject(ctx, fn, nullptr))) {
            ok = false;
        } else {
            JSValueRef args[2] = {js_make_string(ctx, query.script_url),
                                  js_make_string(ctx, query.script_host)};
            JSValueRef exception = nullptr;
            JSValueRef value = JSObjectCallAsFunction(ctx, JSValueToObject(ctx, fn, nullptr),
                                                      nullptr, 2, args, &exception);
            if (exception || !value) {
                ok = false;
            } else if (JSValueIsString(ctx, value)) {
                result = js_string(ctx, value);
                has_result = true;
            }
        }
    }
    JSGlobalContextRelease(ctx);
    return ok;
}

bool is_http_url(const std::string& url) {
    auto lower = url.substr(0, 8);
    for (auto& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return lower.rfind("http://", 0) == 0 || lower.rfind("https://", 0) == 0;
}

// WPAD discovery: DHCP option 252, then the DNS name "wpad".
std::vector<std::string> discover_wpad(bool dhcp, bool dns) {
    std::vector<std::string> urls;
    if (dhcp) {
        if (CFDictionaryRef info = SCDynamicStoreCopyDHCPInfo(nullptr, nullptr)) {
            if (CFDataRef option = DHCPInfoGetOptionData(info, 252)) {
                std::string url(reinterpret_cast<const char*>(CFDataGetBytePtr(option)),
                                static_cast<size_t>(CFDataGetLength(option)));
                while (!url.empty() && (url.back() == '\0' || std::isspace(static_cast<unsigned char>(url.back()))))
                    url.pop_back();
                if (!url.empty()) urls.push_back(url);
            }
            CFRelease(info);
        }
    }
    if (dns && !resolve_all("wpad").empty()) urls.push_back("http://wpad/wpad.dat");
    return urls;
}

ProxyResolution run_script_url(const std::string& url, const ProxyQuery& query) {
    ProxyResolution out;
    if (!is_http_url(url)) { out.status = ProxyStatus::UnrecognizedPacScheme; return out; }
    const auto response = platform::macos::http_request("GET", url);
    if (!response.success || response.status_code != 200) {
        out.status = ProxyStatus::DownloadFailed;
        return out;
    }
    std::string script(response.body.begin(), response.body.end());
    std::string result;
    bool has_result = false;
    if (!evaluate_pac(script, query, result, has_result)) {
        out.status = ProxyStatus::ScriptError;
        return out;
    }
    if (has_result) out.entries = parse_pac_result(result);
    return out;
}

} // namespace

SystemProxyConfig system_proxy_config() {
    SystemProxyConfig config;
    CFDictionaryRef d = CFNetworkCopySystemProxySettings();
    if (!d) return config;
    config.auto_detect = cf_int(d, kCFNetworkProxiesProxyAutoDiscoveryEnable) != 0;
    if (cf_int(d, kCFNetworkProxiesProxyAutoConfigEnable) != 0)
        config.auto_config_url = cf_string(CFDictionaryGetValue(d, kCFNetworkProxiesProxyAutoConfigURLString));
    struct Kind { const char* name; CFStringRef enable; CFStringRef host; CFStringRef port; };
    const Kind kinds[] = {
        {"http", kCFNetworkProxiesHTTPEnable, kCFNetworkProxiesHTTPProxy, kCFNetworkProxiesHTTPPort},
        {"https", kCFNetworkProxiesHTTPSEnable, kCFNetworkProxiesHTTPSProxy, kCFNetworkProxiesHTTPSPort},
        {"ftp", kCFNetworkProxiesFTPEnable, kCFNetworkProxiesFTPProxy, kCFNetworkProxiesFTPPort},
        {"socks", kCFNetworkProxiesSOCKSEnable, kCFNetworkProxiesSOCKSProxy, kCFNetworkProxiesSOCKSPort},
    };
    for (const auto& k : kinds) {
        if (cf_int(d, k.enable) == 0) continue;
        const std::string host = cf_string(CFDictionaryGetValue(d, k.host));
        if (host.empty()) continue;
        if (!config.proxy.empty()) config.proxy += ';';
        config.proxy += std::string(k.name) + "=" + host;
        if (const int port = cf_int(d, k.port); port != 0) config.proxy += ":" + std::to_string(port);
    }
    if (CFTypeRef list = CFDictionaryGetValue(d, kCFNetworkProxiesExceptionsList);
        list && CFGetTypeID(list) == CFArrayGetTypeID()) {
        CFArrayRef array = static_cast<CFArrayRef>(list);
        for (CFIndex i = 0; i < CFArrayGetCount(array); ++i) {
            const std::string item = cf_string(CFArrayGetValueAtIndex(array, i));
            if (item.empty()) continue;
            if (!config.bypass.empty()) config.bypass += ';';
            config.bypass += item;
        }
    }
    if (cf_int(d, kCFNetworkProxiesExcludeSimpleHostnames) != 0) {
        if (!config.bypass.empty()) config.bypass += ';';
        config.bypass += "<local>";
    }
    CFRelease(d);
    return config;
}

std::vector<std::string> discover_wpad_urls(bool dhcp, bool dns) {
    return discover_wpad(dhcp, dns);
}

ProxyResolution resolve_proxy(const ProxyQuery& query) {
    @autoreleasepool {
        if (query.auto_detect) {
            for (const std::string& url : discover_wpad(query.detect_dhcp, query.detect_dns)) {
                ProxyResolution r = run_script_url(url, query);
                if (r.status == ProxyStatus::Ok) return r;
            }
            if (query.config_url.empty()) {
                ProxyResolution failed;
                failed.status = ProxyStatus::AutoDetectFailed;
                return failed;
            }
        }
        return run_script_url(query.config_url, query);
    }
}

} // namespace vitreo::winapi::winhttp


#else
// Non-Apple: no HTTP support
namespace vitreo::winapi::inline winhttp {

struct HttpStream::Impl {};

HttpStream::HttpStream()  : m_impl(std::make_shared<Impl>()) {}
HttpStream::~HttpStream() = default;

bool HttpStream::start(const std::string&, const std::string&,
                       const std::vector<std::pair<std::string, std::string>>&,
                       const std::vector<uint8_t>&, bool, uint64_t) { return false; }
bool HttpStream::start(const std::string&, const std::string&,
                       const std::vector<std::pair<std::string, std::string>>&,
                       const std::vector<uint8_t>&, const HttpTransportTimeouts&, uint64_t, ShortBody) { return false; }
bool HttpStream::wait_sent() { return false; }
bool HttpStream::write_body(const void*, std::size_t) { return false; }
void HttpStream::finish_body() {}
int HttpStream::error_code() const noexcept { return 0; }
bool HttpStream::wait_headers(int64_t)           { return false; }
bool HttpStream::headers_ready() const noexcept { return false; }
bool HttpStream::finished() const noexcept   { return true; }
int  HttpStream::status_code() const noexcept { return 0; }
const http_wire::ResponseHead& HttpStream::response_head() const noexcept {
    static const http_wire::ResponseHead k_empty;
    return k_empty;
}
long long   HttpStream::content_length() const noexcept { return -1; }
std::size_t HttpStream::available()      const noexcept { return 0; }
std::size_t HttpStream::bytes_read()     const noexcept { return 0; }
int  HttpStream::read(void*, std::size_t, int64_t) { return -1; }
bool HttpStream::wait_available(int64_t, std::size_t& available) { available = 0; return false; }
void HttpStream::cancel() {}
const std::string& HttpStream::error() const noexcept {
    static const std::string k_empty;
    return k_empty;
}

struct WebSocketStream::Impl {};
WebSocketStream::WebSocketStream() : m_impl(std::make_unique<Impl>()) {}
WebSocketStream::~WebSocketStream() = default;
bool WebSocketStream::start(
    const std::string&,
    const std::unordered_map<std::string, std::string>&) { return false; }
bool WebSocketStream::wait_open(int) { return false; }
int WebSocketStream::send(const void*, std::size_t, bool, int) { return -1; }
int WebSocketStream::receive(void*, std::size_t, std::size_t&, bool&, bool&,
                             bool&, int) { return -1; }
int WebSocketStream::shutdown(std::uint16_t, const void*, std::size_t) {
    return -1;
}
int WebSocketStream::close(std::uint16_t, const void*, std::size_t, int,
                           std::uint16_t&, std::vector<std::uint8_t>&) {
    return -1;
}
void WebSocketStream::cancel() {}
const std::string& WebSocketStream::error() const noexcept {
    static const std::string k_empty;
    return k_empty;
}
bool WebSocketStream::peer_close(std::uint16_t&, std::vector<std::uint8_t>&) const { return false; }

SystemProxyConfig system_proxy_config() { return {}; }
std::vector<std::string> discover_wpad_urls(bool, bool) { return {}; }
ProxyResolution resolve_proxy(const ProxyQuery&) {
    ProxyResolution r;
    r.status = ProxyStatus::DownloadFailed;
    return r;
}

} // namespace vitreo::winapi::winhttp
#endif

// =============================================================================
// PAC result parsing (platform independent)
// =============================================================================

namespace vitreo::winapi::inline winhttp {

#include "http_auth_constants.inc"

namespace {
std::string trim_pac(const std::string& text) {
    size_t b = 0, e = text.size();
    while (b < e && (text[b] == ' ' || text[b] == '\t')) ++b;
    while (e > b && (text[e - 1] == ' ' || text[e - 1] == '\t')) --e;
    return text.substr(b, e - b);
}
} // namespace

// Measured on Windows (http_winhttp_handles_probe): tokens are ';'-separated
// and trimmed, empty tokens skipped; keywords are case-sensitive; PROXY is
// scheme http (default port 80), HTTPS is https, SOCKS is socks (SOCKS5 and
// lower-case keywords are dropped); DIRECT yields a bypass entry and ends the
// list; an empty result is DIRECT.
std::vector<ProxyEntry> parse_pac_result(const std::string& result) {
    std::vector<ProxyEntry> out;
    if (trim_pac(result).empty()) {
        ProxyEntry direct;
        direct.bypass = true;
        out.push_back(direct);
        return out;
    }
    size_t pos = 0;
    while (pos < result.size()) {
        size_t semi = result.find(';', pos);
        if (semi == std::string::npos) semi = result.size();
        const std::string token = trim_pac(result.substr(pos, semi - pos));
        pos = semi + 1;
        if (token.empty()) continue;
        const size_t space = token.find_first_of(" \t");
        const std::string keyword = token.substr(0, space);
        const std::string target = space == std::string::npos ? std::string() : trim_pac(token.substr(space));
        if (keyword == "DIRECT") {
            ProxyEntry direct;
            direct.bypass = true;
            out.push_back(direct);
            break;
        }
        ProxyEntry e;
        e.proxy = true;
        if (keyword == "PROXY") {
            e.scheme = http_contract::INTERNET_SCHEME_HTTP;
            e.port = static_cast<uint16_t>(http_contract::INTERNET_DEFAULT_HTTP_PORT);
        } else if (keyword == "HTTPS") {
            e.scheme = http_contract::INTERNET_SCHEME_HTTPS;
            e.port = static_cast<uint16_t>(http_contract::INTERNET_DEFAULT_HTTPS_PORT);
        } else if (keyword == "SOCKS") {
            e.scheme = http_contract::INTERNET_SCHEME_SOCKS;
            e.port = static_cast<uint16_t>(http_contract::INTERNET_DEFAULT_SOCKS_PORT);
        } else {
            continue;
        }
        if (target.empty()) continue;
        e.text = target;
        size_t colon = std::string::npos;
        if (target[0] == '[') {
            const size_t close = target.find(']');
            if (close != std::string::npos && close + 1 < target.size() && target[close + 1] == ':')
                colon = close + 1;
        } else {
            colon = target.rfind(':');
        }
        e.host = colon == std::string::npos ? target : target.substr(0, colon);
        if (colon != std::string::npos) {
            unsigned long port = 0;
            bool digits = colon + 1 < target.size();
            for (size_t i = colon + 1; i < target.size(); ++i) {
                if (target[i] < '0' || target[i] > '9') { digits = false; break; }
                port = port * 10 + static_cast<unsigned long>(target[i] - '0');
                if (port > 0xFFFF) { digits = false; break; }
            }
            if (!digits) continue;
            e.port = static_cast<uint16_t>(port);
        }
        out.push_back(e);
    }
    return out;
}

} // namespace vitreo::winapi::winhttp
