// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file http_bridge.hpp
/// @brief HTTP transports for WinHTTP, WinINet and crypt32.
///
/// - `HttpStream`: the WinHTTP/WinINet request transport, an HTTP/1.1
///   client matching the WinHTTP state machine (SendRequest →
///   ReceiveResponse → ReadData …). The head is delivered as soon as it
///   arrives; body bytes flow into a bounded buffer the guest drains.

#include "http_wire.hpp"

#include <string>
#include <vector>
#include <unordered_map>
#include <cstdint>
#include <memory>
#include <utility>

namespace vitreo::winapi::inline winhttp {

// -----------------------------------------------------------------------------
// Streaming (WinHTTP / WinInet async-friendly) API
// -----------------------------------------------------------------------------

/// One HTTP/1.1 request/response exchange (own client over Network.framework,
/// keep-alive connections pooled per origin). Thread-safe: a worker thread
/// feeds the body queue, the guest thread drains it via `read`.
///
/// The request is sent exactly as given: the request line, then @p headers
/// in order (repeated names as separate lines) -- the API layer supplies
/// Host, Content-Length, Connection and every other field. Redirects and
/// authentication are the API layer's: the transport returns each response.
///
/// Lifecycle:
///   1. `start()`           -- starts the exchange. Non-blocking.
///   2. `wait_headers(ms)`  -- blocks until the response head arrives or error.
///                            After return, `status_code()`,
///                            `response_head()` and `content_length()` are
///                            valid.
///   3. `available()`       -- bytes currently buffered (drain with `read`).
///   4. `read(buf, cap, ms)`-- copy up to `cap` bytes; blocks up to `ms` ms
///                            for more data. Returns 0 at EOF. -1 on error.
///   5. `cancel()`          -- abort the request (safe from any thread).
struct HttpTransportTimeouts {
    int64_t resolve_ms = -1;
    int64_t connect_ms = 60000;
    int64_t send_ms = 60000;
    int64_t receive_ms = 60000;
    bool resolve_separately = true;
};

class HttpStream {
public:
    // WinHTTP accepts an orderly close within a Content-Length body as EOF.
    // A short response always closes its transport connection.
    enum class ShortBody { Error, Eof };

    HttpStream();
    ~HttpStream();

    HttpStream(const HttpStream&) = delete;
    HttpStream& operator=(const HttpStream&) = delete;

    /// Start the exchange. False (with error_code()) for a URL that is not an
    /// absolute http/https URL.
    /// @param headers  request header lines, sent verbatim and in order.
    /// @param unbounded_transport  no connect / idle-read deadline (otherwise
    ///                 60 s each).
    /// @param streamed_total  when larger than body.size(), the request body
    ///                 is a stream of exactly this many bytes; the rest is
    ///                 supplied with write_body(). The caller's headers carry
    ///                 the matching Content-Length.
    bool start(const std::string& method,
               const std::string& url,
               const std::vector<std::pair<std::string, std::string>>& headers,
               const std::vector<uint8_t>& body,
               bool unbounded_transport = false,
               uint64_t streamed_total = 0);

    bool start(const std::string& method,
               const std::string& url,
               const std::vector<std::pair<std::string, std::string>>& headers,
               const std::vector<uint8_t>& body,
               const HttpTransportTimeouts& timeouts,
               uint64_t streamed_total,
               ShortBody short_body = ShortBody::Error);

    /// Wait for the request headers and initial body to be submitted.
    bool wait_sent();

    /// Append request-body bytes (streamed requests). Blocks until the
    /// transport has accepted them. False when the transfer failed.
    bool write_body(const void* data, std::size_t size);

    /// Signal the end of a streamed request body.
    void finish_body();

    /// Failure code, in the NSURLErrorDomain code space (Foundation
    /// NSURLError.h: -999 cancelled, -1001 timed out, -1003 host not found,
    /// -1004 cannot connect, -1005 connection lost, -1011 bad server
    /// response, -1200 TLS failure); 0 while none.
    int error_code() const noexcept;

    /// Block until headers arrive (or error / timeout). ms<0 = wait forever.
    bool wait_headers(int64_t timeout_ms);

    /// True once the server has responded with final headers.
    bool headers_ready() const noexcept;

    /// True once the full body has been received (or stream closed).
    bool finished() const noexcept;

    /// HTTP status code (valid after wait_headers).
    int status_code() const noexcept;

    /// The final response head as received (status line, field lines in
    /// order, duplicates kept). Valid once wait_headers() returned true.
    const http_wire::ResponseHead& response_head() const noexcept;

    /// Declared content-length from response headers (-1 if unknown/chunked).
    long long content_length() const noexcept;

    /// Bytes currently buffered and ready to read.
    std::size_t available() const noexcept;

    /// Wait (up to @p timeout_ms, <0 forever) until at least one byte is
    /// buffered or the response ended. True with @p available = buffered
    /// bytes (0 at a clean end); false on timeout, cancellation or error.
    bool wait_available(int64_t timeout_ms, std::size_t& available);

    /// Total bytes consumed via read() so far.
    std::size_t bytes_read() const noexcept;

    /// Block (up to `timeout_ms`) for at least one byte, then copy up to
    /// `cap` bytes into `dst`. Returns:
    ///   > 0: number of bytes copied
    ///   = 0: EOF (stream finished, no more data)
    ///   < 0: error
    int read(void* dst, std::size_t cap, int64_t timeout_ms);

    /// Abort the request. Safe to call more than once, from any thread.
    void cancel();

    /// Last error message (empty on success).
    const std::string& error() const noexcept;

    // Public so the transport's worker can name it; opaque to external users.
    struct Impl;

private:
    std::shared_ptr<Impl> m_impl;  // shared with the request's worker thread
};

/// Message-oriented WebSocket transport used by the WinHTTP WebSocket API.
/// The native task performs and validates the HTTP upgrade; callers can wait
/// for that result before exposing a WinHTTP WebSocket handle.
class WebSocketStream {
public:
    WebSocketStream();
    ~WebSocketStream();

    WebSocketStream(const WebSocketStream&) = delete;
    WebSocketStream& operator=(const WebSocketStream&) = delete;

    bool start(const std::string& url,
               const std::unordered_map<std::string, std::string>& headers);
    bool wait_open(int timeout_ms);
    int send(const void* data, std::size_t size, bool utf8, int timeout_ms);
    int receive(void* data, std::size_t capacity, std::size_t& bytes_read,
                bool& utf8, bool& final, bool& closed, int timeout_ms);
    int shutdown(std::uint16_t status, const void* reason,
                 std::size_t reason_size);
    /// Send a close frame and wait (up to @p timeout_ms, <0 forever) for the
    /// close handshake to finish. 0 with the peer's close status and reason;
    /// -1 when the connection failed (before or during the close); -2 on
    /// timeout.
    int close(std::uint16_t status, const void* reason, std::size_t reason_size,
              int timeout_ms, std::uint16_t& peer_status,
              std::vector<std::uint8_t>& peer_reason);
    void cancel();
    const std::string& error() const noexcept;
    /// The peer's close frame (status and reason) once one has arrived.
    bool peer_close(std::uint16_t& status, std::vector<std::uint8_t>& reason) const;

    struct Impl;

private:
    std::unique_ptr<Impl> m_impl;
};

// -----------------------------------------------------------------------------
// Proxy configuration and PAC evaluation (WinHTTP autoproxy on macOS)
// -----------------------------------------------------------------------------

/// The macOS system proxy settings (CFNetworkCopySystemProxySettings),
/// expressed in the Internet Explorer vocabulary WinHTTP reports.
struct SystemProxyConfig {
    bool auto_detect = false;          ///< ProxyAutoDiscoveryEnable
    std::string auto_config_url;       ///< ProxyAutoConfigURLString when enabled
    std::string proxy;                 ///< "http=h:p;https=h:p;ftp=h:p;socks=h:p"
    std::string bypass;                ///< ExceptionsList joined by ';' (+ "<local>")
};
SystemProxyConfig system_proxy_config();

/// One entry of a PAC result ("PROXY h:p", "HTTPS h:p", "SOCKS h:p", "DIRECT").
struct ProxyEntry {
    bool proxy = false;
    bool bypass = false;
    uint32_t scheme = 0;       ///< WinHTTP INTERNET_SCHEME (1 http, 2 https, 4 socks)
    std::string host;
    uint16_t port = 0;
    std::string text;          ///< host[:port] exactly as the script wrote it
};

enum class ProxyStatus {
    Ok,
    AutoDetectFailed,      ///< no WPAD script was discovered
    UnrecognizedPacScheme, ///< the PAC URL is not http: or https:
    DownloadFailed,        ///< the PAC file could not be fetched (or not 200)
    ScriptError,           ///< the script did not evaluate or lacks FindProxyForURL
};

struct ProxyQuery {
    std::string script_url;    ///< the url argument handed to FindProxyForURL
    std::string script_host;   ///< the host argument
    bool auto_detect = false;
    bool detect_dhcp = false;
    bool detect_dns = false;
    std::string config_url;    ///< empty when WINHTTP_AUTOPROXY_CONFIG_URL is not set
};

struct ProxyResolution {
    ProxyStatus status = ProxyStatus::Ok;
    std::vector<ProxyEntry> entries;
};

/// Discover/download the PAC script and evaluate FindProxyForURL with
/// JavaScriptCore. Blocking; call from a worker or the requesting thread.
ProxyResolution resolve_proxy(const ProxyQuery& query);

/// WPAD discovery: the PAC URL from DHCP option 252 and/or the DNS name
/// "wpad" (http://wpad/wpad.dat), in that order. Empty when none is found.
std::vector<std::string> discover_wpad_urls(bool dhcp, bool dns);

/// Parse a FindProxyForURL result string with the rules measured on Windows
/// (tools/oracle_probe/http_winhttp_handles_probe.expected).
std::vector<ProxyEntry> parse_pac_result(const std::string& result);

} // namespace vitreo::winapi::winhttp
