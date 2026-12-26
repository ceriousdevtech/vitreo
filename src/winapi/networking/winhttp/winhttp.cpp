// SPDX-License-Identifier: LGPL-2.1-only
/// @file winhttp.cpp
/// @brief winhttp.dll -- WinHTTP implementation over the HTTP/1.1 transport
///
/// Implements WinHTTP API surface with real HTTP transport (HttpStream):
/// WinHTTP builds each request's header list and follows its redirects.
/// Connection and request state is tracked so the multi-step WinHTTP flow
/// (Open → Connect → OpenRequest → SendRequest → ReceiveResponse → ReadData)
/// results in an actual HTTP request on macOS.
///
/// Handle, callback and request/response behaviour follows Learn plus the
/// measurements in tools/oracle_probe/http_winhttp_handles_probe.expected and
/// http_request_probe.expected (Windows 11, x86 and x64).

#include "winhttp.hpp"
#include "http_bridge.hpp"
#include "http_headers.hpp"
#include "misc_exports.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/networking/networking_switches.hpp"
#include "winapi/networking/net_recorder.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <new>
#include <thread>

namespace vitreo::winapi::inline winhttp {

#include "http_auth_constants.inc"

namespace {

void winhttp_diag(const char* operation, u32 handle, u64 detail = 0) {
    const bool enabled = switches::networking::winhttp_diag.enabled();
    static std::atomic<u32> emitted{0};
    if (!enabled || emitted.fetch_add(1, std::memory_order_relaxed) >= 512) {
        return;
    }
    std::fprintf(stderr,
                 "[winhttp-diag] op=%s handle=0x%x detail=0x%llx thread=%zu\n",
                 operation, handle,
                 static_cast<unsigned long long>(detail),
                 std::hash<std::thread::id>{}(std::this_thread::get_id()));
}

void unimplemented_once(std::atomic_flag& flag, const char* what) {
    if (!flag.test_and_set()) std::fprintf(stderr, "[vitreo] UNIMPLEMENTED winhttp!%s\n", what);
}

// Read a wide header block: dwHeadersLength characters, or up to the
// terminator when the length is (DWORD)-1.
std::string read_header_block(Marshaler& m, GuestAddr address, u32 length) {
    if (address == 0 || length == 0) return {};
    if (length == 0xFFFFFFFFu) return m.read_wide_string(address).value_or("");
    return m.read_wide_string(address, length).value_or("");
}

// Transport failure codes (NSURLErrorDomain values, http_bridge.hpp) -> WinHTTP errors.
u32 map_transport_error(int code, bool finished) {
    switch (code) {
    case -1001: return http_contract::ERROR_WINHTTP_TIMEOUT;           // TimedOut
    case -1003: return http_contract::ERROR_WINHTTP_NAME_NOT_RESOLVED; // CannotFindHost
    case -1004: return http_contract::ERROR_WINHTTP_CANNOT_CONNECT;    // CannotConnectToHost
    case -1999: case -999: return http_contract::ERROR_WINHTTP_OPERATION_CANCELLED;
    case -1200: return http_contract::ERROR_WINHTTP_SECURE_FAILURE;    // SecureConnectionFailed
    default: break;
    }
    return finished ? http_contract::ERROR_WINHTTP_CONNECTION_ERROR
                    : http_contract::ERROR_WINHTTP_TIMEOUT;
}

} // namespace

// =============================================================================
// WinHTTP Constants
// =============================================================================


// =============================================================================
// Manager lifetime, service thread, handle table
// =============================================================================

WinHttpManager::WinHttpManager()
    : m_proxy_engine(resolve_proxy), m_system_proxy(system_proxy_config) {}

WinHttpManager::~WinHttpManager() {
    {
        std::lock_guard lock(m_job_mutex);
        m_stop = true;
    }
    m_job_cv.notify_all();
    // Pending asynchronous waits return once their transport is cancelled.
    {
        std::lock_guard lock(m_mutex);
        for (auto& [handle, request] : m_requests) {
            (void)handle;
            if (request.stream) request.stream->cancel();
        }
    }
    {
        std::unique_lock lock(m_job_mutex);
        m_job_cv.wait(lock, [&] { return m_active_waits == 0; });
    }
    if (m_worker.joinable()) m_worker.join();
}

void WinHttpManager::post_job(std::function<void()> job) {
    std::lock_guard lock(m_job_mutex);
    if (m_stop) return;
    m_jobs.push_back(std::move(job));
    if (!m_worker.joinable()) m_worker = std::thread([this] { worker_loop(); });
    m_job_cv.notify_one();
}

void WinHttpManager::worker_loop() {
    for (;;) {
        std::function<void()> job;
        {
            std::unique_lock lock(m_job_mutex);
            m_job_cv.wait(lock, [&] { return m_stop || !m_jobs.empty(); });
            if (m_stop) return;
            job = std::move(m_jobs.front());
            m_jobs.pop_front();
        }
        job();
    }
}

void WinHttpManager::start_async_wait(std::function<void()> wait) {
    {
        std::lock_guard lock(m_job_mutex);
        if (m_stop) return;
        ++m_active_waits;
    }
    std::thread([this, wait = std::move(wait)] {
        wait();
        std::lock_guard lock(m_job_mutex);
        --m_active_waits;
        m_job_cv.notify_all();
    }).detach();
}

bool WinHttpManager::request_is_async(const RequestInfo& request) const {
    const auto connection = m_objects.find(request.conn_handle);
    if (connection == m_objects.end()) return false;
    const auto session = m_sessions.find(connection->second.parent);
    return session != m_sessions.end() && session->second.async;
}

void WinHttpManager::post_completion(u32 handle, u32 status,
                                     CompletionInfo info) {
    post_job([this, handle, status, info] {
        CallbackInfo callback;
        u64 context = 0;
        {
            std::lock_guard lock(m_mutex);
            const Object* object = live_object(handle);
            if (!object) return;
            callback = object->callback;
            context = object->context;
        }
        if (callback.procedure == 0 ||
            (callback.notification_flags & status) == 0 ||
            !m_async_callback_invoker) {
            return;
        }
        GuestAddr address = 0;
        u32 length = 0;
        bool owned = false;
        switch (info.kind) {
        case CompletionInfo::Kind::None:
            break;
        case CompletionInfo::Kind::Buffer:
            address = info.address;
            length = info.value;
            break;
        case CompletionInfo::Kind::Dword:
            length = sizeof(u32);
            address = m_guest_alloc ? m_guest_alloc(length) : 0;
            if (address == 0 || m_memory == nullptr) return;
            owned = true;
            (void)m_memory->write_u32(address, info.value);
            break;
        case CompletionInfo::Kind::AsyncResult:
            // WINHTTP_ASYNC_RESULT: DWORD_PTR dwResult, DWORD dwError,
            // padded to pointer alignment.
            length = m_guest_64 ? 16u : 8u;
            address = m_guest_alloc ? m_guest_alloc(length) : 0;
            if (address == 0 || m_memory == nullptr) return;
            owned = true;
            if (m_guest_64) (void)m_memory->write_u64(address, info.api);
            else (void)m_memory->write_u32(address, info.api);
            (void)m_memory->write_u32(address + length / 2, info.value);
            break;
        }
        VITREO_TRACE("[winhttp] async completion handle=0x%x status=0x%x "
                     "info=0x%llx len=%u\n",
                     handle, status, static_cast<unsigned long long>(address),
                     length);
        m_async_callback_invoker(callback.procedure, handle, context, status,
                                 address, length);
        if (owned && m_guest_free) m_guest_free(address);
    });
}

WinHttpManager::Object* WinHttpManager::live_object(u32 handle) {
    auto it = m_objects.find(handle);
    if (it == m_objects.end() || it->second.guest_closed) return nullptr;
    return &it->second;
}

// Caller holds m_mutex (add_object / destroy_object are the table operations
// the locked Open*/Close entry points compose).
WinHttpManager::Notification WinHttpManager::add_object(u32 handle, Kind kind, u32 parent) {
    Object object;
    object.kind = kind;
    object.parent = parent;
    if (auto it = m_objects.find(parent); parent != 0 && it != m_objects.end()) {
        // Children inherit the callback and the context value
        // (http_winhttp_handles_probe created-connect-ctx / child-context).
        object.callback = it->second.callback;
        object.context = it->second.context;
        ++it->second.live_children;
    }
    m_objects[handle] = object;
    return Notification{handle, object.callback, object.context,
                        http_contract::WINHTTP_CALLBACK_STATUS_HANDLE_CREATED};
}

// Caller holds m_mutex.
void WinHttpManager::destroy_object(u32 handle, std::vector<Notification>& notes) {
    auto it = m_objects.find(handle);
    if (it == m_objects.end()) return;
    const Object object = it->second;
    notes.push_back(Notification{handle, object.callback, object.context,
                                 http_contract::WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING});
    if (auto request = m_requests.find(handle); request != m_requests.end()) {
        if (request->second.stream) request->second.stream->cancel();
        if (request->second.websocket) request->second.websocket->cancel();
        m_requests.erase(request);
    }
    if (auto socket = m_websockets.find(handle); socket != m_websockets.end()) {
        if (socket->second.stream) socket->second.stream->cancel();
        m_websockets.erase(socket);
    }
    m_sessions.erase(handle);
    m_connections.erase(handle);
    m_resolvers.erase(handle);
    m_objects.erase(it);
    if (object.parent != 0) {
        auto parent = m_objects.find(object.parent);
        if (parent != m_objects.end()) {
            if (parent->second.live_children > 0) --parent->second.live_children;
            if (parent->second.guest_closed && parent->second.live_children == 0)
                destroy_object(object.parent, notes);
        }
    }
}

void WinHttpManager::notify_status(u32 handle, const CallbackInfo& callback,
                                   u64 context, u32 status,
                                   GuestAddr status_information,
                                   u32 status_information_length) {
    if (callback.procedure == 0 ||
        (callback.notification_flags & status) == 0 ||
        !m_status_callback_invoker) {
        return;
    }
    VITREO_TRACE("[winhttp] status callback handle=0x%x proc=0x%llx"
                 " context=0x%llx status=0x%x info=0x%llx len=%u\n",
                 handle,
                 static_cast<unsigned long long>(callback.procedure),
                 static_cast<unsigned long long>(context), status,
                 static_cast<unsigned long long>(status_information),
                 status_information_length);
    m_status_callback_invoker(callback.procedure, handle, context, status,
                              status_information, status_information_length);
}

void WinHttpManager::notify_handle(Marshaler& m, const Notification& note) {
    if (note.callback.procedure == 0 || (note.callback.notification_flags & note.status) == 0 ||
        !m_status_callback_invoker)
        return;
    // lpvStatusInformation points to the HINTERNET value;
    // dwStatusInformationLength is sizeof(HINTERNET) (probe: len=8 / len=4).
    const u32 size = m.cpu_is_64bit() ? 8u : 4u;
    const GuestAddr info = m_guest_alloc ? m_guest_alloc(size) : 0;
    if (info == 0) {
        static std::atomic_flag warned = ATOMIC_FLAG_INIT;
        unimplemented_once(warned, "status callback: no guest heap for lpvStatusInformation");
        return;
    }
    (void)m.write_ptr(info, note.handle);
    notify_status(note.handle, note.callback, note.context, note.status, info, size);
    if (m_guest_free) m_guest_free(info);
}

// =============================================================================
// Session / Connection Lifecycle
// =============================================================================

void WinHttpManager::win_http_open(Marshaler& m) {
    // HINTERNET WinHttpOpen(LPCWSTR pszAgentW, DWORD dwAccessType,
    //                       LPCWSTR pszProxyW, LPCWSTR pszProxyBypassW,
    //                       DWORD dwFlags)
    const u32 flags = m.arg32(4);
    std::lock_guard lock(m_mutex);
    m_guest_64 = m.cpu_is_64bit();
    const u32 handle = alloc_handle();
    SessionInfo info;
    info.async = (flags & http_contract::WINHTTP_FLAG_ASYNC) != 0;
    if (const GuestAddr agent = m.arg_ptr(0)) info.agent = m.read_wide_string(agent).value_or("");
    m_sessions.emplace(handle, std::move(info));
    (void)add_object(handle, Kind::Session, 0);
    winhttp_diag("open", handle, flags);
    VITREO_TRACE("[winhttp] WinHttpOpen -> 0x%x\n", handle);
    m.set_return(handle);
}

void WinHttpManager::win_http_connect(Marshaler& m) {
    // HINTERNET WinHttpConnect(HINTERNET hSession, LPCWSTR pswzServerName,
    //                          INTERNET_PORT nServerPort, DWORD dwReserved)
    const u32 session = static_cast<u32>(m.arg(0));
    const GuestAddr server_addr = m.arg_ptr(1);
    const u16 port = static_cast<u16>(m.arg(2));

    Notification created;
    u32 handle = 0;
    {
        std::lock_guard lock(m_mutex);
        Object* parent = live_object(session);
        if (!parent) {
            set_last_error(error_codes::ERROR_INVALID_HANDLE);
            m.set_return(0);
            return;
        }
        if (parent->kind != Kind::Session) {
            set_last_error(http_contract::ERROR_WINHTTP_INCORRECT_HANDLE_TYPE);
            m.set_return(0);
            return;
        }
        handle = alloc_handle();
        ConnInfo ci;
        ci.port = port;
        if (server_addr) ci.server = m.read_wide_string(server_addr).value_or("");
        m_connections[handle] = std::move(ci);
        created = add_object(handle, Kind::Connection, session);
    }
    notify_handle(m, created);
    VITREO_TRACE("[winhttp] WinHttpConnect(port %u) -> 0x%x\n", port, handle);
    m.set_return(handle);
}

void WinHttpManager::win_http_open_request(Marshaler& m) {
    // HINTERNET WinHttpOpenRequest(HINTERNET hConnect, LPCWSTR pwszVerb,
    //     LPCWSTR pwszObjectName, LPCWSTR pwszVersion,
    //     LPCWSTR pwszReferrer, LPCWSTR *ppwszAcceptTypes, DWORD dwFlags)
    const u32 conn = static_cast<u32>(m.arg(0));
    const GuestAddr verb_addr = m.arg_ptr(1);
    const GuestAddr path_addr = m.arg_ptr(2);
    const u32 flags = m.arg32(6);

    Notification created;
    u32 handle = 0;
    {
        std::lock_guard lock(m_mutex);
        Object* parent = live_object(conn);
        if (!parent) {
            set_last_error(error_codes::ERROR_INVALID_HANDLE);
            m.set_return(0);
            return;
        }
        if (parent->kind != Kind::Connection) {
            set_last_error(http_contract::ERROR_WINHTTP_INCORRECT_HANDLE_TYPE);
            m.set_return(0);
            return;
        }
        handle = alloc_handle();
        RequestInfo ri;
        ri.conn_handle = conn;
        if (const auto session = m_sessions.find(parent->parent); session != m_sessions.end()) {
            ri.timeouts = session->second.timeouts;
            if (!session->second.agent.empty()) ri.agent = session->second.agent;
            ri.redirect_policy = session->second.redirect_policy;
            ri.max_redirects = session->second.max_redirects;
        }
        ri.method = verb_addr ? m.read_wide_string(verb_addr).value_or("GET") : "GET";
        if (ri.method.empty()) ri.method = "GET";
        ri.path = path_addr ? m.read_wide_string(path_addr).value_or("/") : "/";
        // Only WINHTTP_FLAG_SECURE selects TLS; a connection to port 443
        // without it is plain HTTP (http_request_probe url-port443-plain).
        ri.tls = (flags & http_contract::WINHTTP_FLAG_SECURE) != 0;
        m_requests[handle] = std::move(ri);
        created = add_object(handle, Kind::Request, conn);
    }
    notify_handle(m, created);
    VITREO_TRACE("[winhttp] WinHttpOpenRequest -> 0x%x\n", handle);
    m.set_return(handle);
}

void WinHttpManager::win_http_close_handle(Marshaler& m) {
    // BOOL WinHttpCloseHandle(HINTERNET hInternet)
    // NULL, unknown and already-closed handles fail with ERROR_INVALID_HANDLE.
    // HANDLE_CLOSING is delivered on the calling thread before the call
    // returns, whether or not a context value was set; a parent closed while
    // children are open is torn down (with its notification) after its last
    // child (http_winhttp_handles_probe).
    const u64 raw = m.arg(0);
    std::vector<Notification> notes;
    {
        std::lock_guard lock(m_mutex);
        Object* object = raw > 0xFFFFFFFFull ? nullptr : live_object(static_cast<u32>(raw));
        if (!object) {
            set_last_error(error_codes::ERROR_INVALID_HANDLE);
            m.set_return(0);
            return;
        }
        const u32 h = static_cast<u32>(raw);
        object->guest_closed = true;
        // Cancel transport work immediately so blocked calls on other
        // threads return.
        if (auto request = m_requests.find(h); request != m_requests.end()) {
            if (request->second.stream) request->second.stream->cancel();
            if (request->second.websocket) request->second.websocket->cancel();
        }
        if (object->live_children == 0) destroy_object(h, notes);
    }
    for (const auto& note : notes) notify_handle(m, note);
    VITREO_TRACE("[winhttp] WinHttpCloseHandle(0x%llx) -> TRUE\n",
                 static_cast<unsigned long long>(raw));
    set_last_error(0);
    m.set_return(1);
}

// =============================================================================
// Request / Response
// =============================================================================

void WinHttpManager::win_http_send_request(Marshaler& m) {
    // BOOL WinHttpSendRequest(HINTERNET hRequest, LPCWSTR lpszHeaders,
    //     DWORD dwHeadersLength, LPVOID lpOptional, DWORD dwOptionalLength,
    //     DWORD dwTotalLength, DWORD_PTR dwContext)
    //
    // The request is started here; WinHttpReceiveResponse waits for the
    // response headers and WinHttpReadData pulls body bytes progressively.
    const u32 h = static_cast<u32>(m.arg(0));
    const GuestAddr headers_addr = m.arg_ptr(1);
    const u32 headers_length = m.arg32(2);
    const GuestAddr opt_addr = m.arg_ptr(3);
    const u32 opt_len = m.arg32(4);
    const u32 total_len = m.arg32(5);
    const u64 send_context = m.arg(6);
    auto fail = [&](u32 error) { set_last_error(error); m.set_return(0); };

    // Headers, body and the transport are prepared outside the lock.
    std::string block = read_header_block(m, headers_addr, headers_length);
    std::vector<u8> body;
    if (opt_addr && opt_len > 0) {
        body.resize(opt_len);
        if (m.memory().read_bytes(opt_addr, reinterpret_cast<Byte*>(body.data()), opt_len).is_err())
            return fail(error_codes::ERROR_INVALID_PARAMETER);
    }

    std::unique_lock lock(m_mutex);
    Object* object = live_object(h);
    if (!object) return fail(error_codes::ERROR_INVALID_HANDLE);
    if (object->kind != Kind::Request) return fail(http_contract::ERROR_WINHTTP_INCORRECT_HANDLE_TYPE);
    auto& ri = m_requests[h];
    winhttp_diag("send-request", h, ri.websocket_upgrade);
    // dwTotalLength is the Content-Length and may not be smaller than the
    // optional data (measured: 3 < 6 and 0 < 6 both fail with 87).
    if (total_len < opt_len) return fail(error_codes::ERROR_INVALID_PARAMETER);
    if (!block.empty()) {
        auto lines = http_headers::parse_block(block, false);
        if (!lines) return fail(error_codes::ERROR_INVALID_PARAMETER);
        for (const auto& line : *lines)
            (void)http_headers::apply(ri.headers, line, http_contract::WINHTTP_ADDREQ_FLAG_ADD, false,
                                      http_contract::WINHTTP_ADDREQ_FLAG_ADD,
                                      http_contract::WINHTTP_ADDREQ_FLAG_ADD_IF_NEW,
                                      http_contract::WINHTTP_ADDREQ_FLAG_COALESCE,
                                      http_contract::WINHTTP_ADDREQ_FLAG_COALESCE_WITH_COMMA,
                                      http_contract::WINHTTP_ADDREQ_FLAG_COALESCE_WITH_SEMICOLON,
                                      http_contract::WINHTTP_ADDREQ_FLAG_REPLACE);
    }
    if (http_headers::find(ri.headers, "Transfer-Encoding") != ri.headers.end()) {
        static std::atomic_flag warned = ATOMIC_FLAG_INIT;
        unimplemented_once(warned, "WinHttpSendRequest: Transfer-Encoding request bodies");
        return fail(http_contract::ERROR_WINHTTP_INTERNAL_ERROR);
    }
    // A pending server credential whose scheme needs an SSP handshake.
    if (ri.server_scheme == http_contract::WINHTTP_AUTH_SCHEME_NTLM ||
        ri.server_scheme == http_contract::WINHTTP_AUTH_SCHEME_NEGOTIATE ||
        ri.server_scheme == http_contract::WINHTTP_AUTH_SCHEME_PASSPORT) {
        static std::atomic_flag warned = ATOMIC_FLAG_INIT;
        unimplemented_once(warned, "WinHttpSendRequest: NTLM, Negotiate or Passport server credentials");
        return fail(http_contract::ERROR_WINHTTP_INTERNAL_ERROR);
    }
    // Only a Basic credential adds a header (auth.cpp); every credential is
    // used by this send only.
    std::string authorization;
    if (ri.server_scheme == http_contract::WINHTTP_AUTH_SCHEME_BASIC) authorization = ri.authorization;
    auto consume_credentials = [&ri] {
        ri.server_scheme = 0;
        ri.authorization.clear();
        ri.proxy_scheme = 0;
        ri.proxy_authorization.clear();
    };
    if (send_context != 0) object->context = send_context;
    auto cit = m_connections.find(ri.conn_handle);
    if (cit == m_connections.end()) return fail(http_contract::ERROR_WINHTTP_INCORRECT_HANDLE_STATE);

    const std::string url = request_url(ri);
    const bool async = [&] {
        const auto conn_object = m_objects.find(ri.conn_handle);
        if (conn_object == m_objects.end()) return false;
        const auto session = m_sessions.find(conn_object->second.parent);
        return session != m_sessions.end() && session->second.async;
    }();

    std::shared_ptr<HttpStream> send_stream;
    if (ri.websocket_upgrade) {
        const Timeouts defaults;
        if (!std::equal(std::begin(ri.timeouts.requested), std::end(ri.timeouts.requested),
                        std::begin(defaults.requested))) {
            static std::atomic_flag warned = ATOMIC_FLAG_INIT;
            unimplemented_once(warned, "WinHttpSendRequest: WebSocket timeout phases");
            return fail(http_contract::ERROR_WINHTTP_INTERNAL_ERROR);
        }
        std::unordered_map<std::string, std::string> ws_headers;
        for (const auto& [k, v] : ri.headers) ws_headers[k] = v;
        if (!ri.agent.empty() && ws_headers.find("User-Agent") == ws_headers.end()) ws_headers["User-Agent"] = ri.agent;
        if (!authorization.empty()) {
            for (auto it = ws_headers.begin(); it != ws_headers.end();)
                it = ascii_iequals(it->first, "Authorization") ? ws_headers.erase(it) : std::next(it);
            ws_headers["Authorization"] = authorization;
        }
        std::string ws_url = url;
        ws_url.replace(0, ri.tls ? 5 : 4, ri.tls ? "wss" : "ws");
        ri.websocket = std::make_shared<WebSocketStream>();
        if (!ri.websocket->start(ws_url, ws_headers)) {
            ri.websocket.reset();
            return fail(http_contract::ERROR_WINHTTP_CANNOT_CONNECT);
        }
        ri.sent = true;
        ri.status_code = 0;
        ri.response = {};
        consume_credentials();
    } else {
        const bool streamed = total_len > opt_len;
        ri.body = std::move(body);
        ri.url.clear();
        ri.redirects = 0;
        ri.redirected = false;
        ri.sent_headers = ri.headers;
        if (!authorization.empty()) {
            std::erase_if(ri.sent_headers,
                          [](const auto& hdr) { return ascii_iequals(hdr.first, "Authorization"); });
            ri.sent_headers.emplace_back("Authorization", authorization);
        }
        consume_credentials();
        if (const u32 error = start_transport(h, ri, streamed ? total_len : 0); error != 0) {
            VITREO_TRACE("[winhttp] WinHttpSendRequest -> FALSE (start failed)\n");
            return fail(error);
        }
        ri.sent = true;
        ri.bytes_read = 0;
        ri.total_length = streamed ? total_len : 0;
        ri.written = opt_len;
        send_stream = ri.stream;
    }
    lock.unlock();
    VITREO_TRACE("[winhttp] WinHttpSendRequest: %s (body=%u total=%u)\n", url.c_str(), opt_len,
                 total_len);
    // The transport owns DNS, connect and send waits. Synchronous callers
    // receive the phase error directly. Asynchronous callers receive the
    // corresponding completion after the transport reports the outcome.
    auto wait_send = [this, h, send_stream]() -> u32 {
        if (!send_stream) return 0;  // WebSocket has its own upgrade handshake.
        const bool sent = send_stream->wait_sent();
        std::lock_guard relock(m_mutex);
        if (!live_object(h) || m_requests.at(h).stream != send_stream) {
            return http_contract::ERROR_WINHTTP_OPERATION_CANCELLED;
        }
        return sent ? 0u : map_transport_error(send_stream->error_code(), true);
    };
    if (async) {
        m_memory = &m.memory();
        m_guest_64 = m.cpu_is_64bit();
        start_async_wait([this, h, wait_send, opt_addr, opt_len] {
            const u32 error = wait_send();
            if (error == http_contract::ERROR_WINHTTP_OPERATION_CANCELLED) return;
            if (error == 0) {
                post_completion(h, http_contract::WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE,
                                {CompletionInfo::Kind::Buffer, opt_len != 0 ? opt_addr : 0, opt_len, 0});
            } else {
                post_completion(h, http_contract::WINHTTP_CALLBACK_STATUS_REQUEST_ERROR,
                                {CompletionInfo::Kind::AsyncResult, 0, error,
                                 http_contract::API_SEND_REQUEST});
            }
        });
    } else if (const u32 error = wait_send(); error != 0) {
        return fail(error);
    }
    set_last_error(0);
    m.set_return(1u);
}

static_assert(http_contract::WINHTTP_OPTION_REDIRECT_POLICY_DEFAULT == 1,
              "SessionInfo/RequestInfo redirect_policy default");

// Caller holds m_mutex.
std::string WinHttpManager::request_url(const RequestInfo& ri) const {
    if (!ri.url.empty()) return ri.url;
    const auto conn = m_connections.find(ri.conn_handle);
    if (conn == m_connections.end()) return {};
    // INTERNET_DEFAULT_PORT (0) is the scheme's default port, chosen per
    // request; the URL names the port only when it is not that default
    // (http_request_probe url-port0 / url-port0-secure / url-*).
    const u16 default_port = static_cast<u16>(ri.tls ? http_contract::INTERNET_DEFAULT_HTTPS_PORT
                                                     : http_contract::INTERNET_DEFAULT_HTTP_PORT);
    const u16 port = conn->second.port == 0 ? default_port : conn->second.port;
    std::string url = std::string(ri.tls ? "https" : "http") + "://" + conn->second.server;
    if (port != default_port) url += ":" + std::to_string(port);
    if (ri.path.empty() || ri.path[0] != '/') url += "/";
    url += ri.path;
    return url;
}

// Caller holds m_mutex.
u32 WinHttpManager::start_transport(u32 handle, RequestInfo& ri, u64 streamed_total) {
    // WinHTTP's request header list (raw-request): the added headers in
    // order, then User-Agent, Connection: Keep-Alive and Content-Length (for
    // a body, and 0 for an empty POST or PUT). On the wire (wire-*,
    // wire-*-hdrs): the listed headers that have an http.h HTTP_HEADER_ID,
    // in id order, then the others in order, then Content-Length, then Host.
    auto& list = ri.sent_headers;
    auto absent = [&](const char* name) { return http_headers::find(list, name) == list.end(); };
    if (!ri.agent.empty() && absent("User-Agent")) list.emplace_back("User-Agent", ri.agent);
    if (absent("Connection")) list.emplace_back("Connection", "Keep-Alive");
    const u64 length = streamed_total > 0 ? streamed_total : ri.body.size();
    if (absent("Content-Length") &&
        (length > 0 || ascii_iequals(ri.method, "POST") || ascii_iequals(ri.method, "PUT")))
        list.emplace_back("Content-Length", std::to_string(length));

    const std::string url = request_url(ri);
    const auto target = http_wire::parse_url(url);
    if (!target) return http_contract::ERROR_WINHTTP_INVALID_URL;
    std::vector<std::pair<std::string, std::string>> known, other, tail;
    for (const auto& field : list) {
        if (ascii_iequals(field.first, "Content-Length") || ascii_iequals(field.first, "Host"))
            tail.push_back(field);
        else if (http_wire::request_header_id(field.first) >= 0)
            known.push_back(field);
        else
            other.push_back(field);
    }
    std::stable_sort(known.begin(), known.end(), [](const auto& a, const auto& b) {
        return http_wire::request_header_id(a.first) < http_wire::request_header_id(b.first);
    });
    std::vector<std::pair<std::string, std::string>> wire = std::move(known);
    wire.insert(wire.end(), other.begin(), other.end());
    std::stable_sort(tail.begin(), tail.end(), [](const auto& a, const auto&) {
        return ascii_iequals(a.first, "Content-Length");
    });
    wire.insert(wire.end(), tail.begin(), tail.end());
    if (http_headers::find(wire, "Host") == wire.end()) {
        std::string host = target->host.find(':') != std::string::npos ? "[" + target->host + "]" : target->host;
        if (target->port != (target->tls ? http_contract::INTERNET_DEFAULT_HTTPS_PORT
                                         : http_contract::INTERNET_DEFAULT_HTTP_PORT))
            host += ":" + std::to_string(target->port);
        wire.emplace_back("Host", std::move(host));
    }
    auto stream = std::make_shared<HttpStream>();
    const HttpTransportTimeouts timeouts{ri.timeouts.milliseconds(0), ri.timeouts.milliseconds(1),
                                         ri.timeouts.milliseconds(2), ri.timeouts.milliseconds(3)};
    if (!stream->start(ri.method, url, wire, ri.body, timeouts, streamed_total,
                       HttpStream::ShortBody::Eof)) {
        VITREO_TRACE("[winhttp] start failed for %s (%s)\n", url.c_str(), stream->error().c_str());
        return map_transport_error(stream->error_code(), true);
    }
    VITREO_TRACE("[winhttp] request 0x%x: %s %s (body=%zu total=%llu)\n", handle, ri.method.c_str(), url.c_str(),
                 ri.body.size(), static_cast<unsigned long long>(streamed_total));
    ri.sent_line = ri.method + " " + target->target + " HTTP/1.1";
    ri.stream = std::move(stream);
    ri.status_code = 0;
    ri.response = {};
    return 0;
}

// Caller holds m_mutex.
u32 WinHttpManager::follow_redirect(u32 handle, RequestInfo& ri, bool& followed) {
    // Measured (http_request_probe redirect-*, policy-*, disable-*, max-*,
    // and https -> http against a public server): WINHTTP_DISABLE_REDIRECTS
    // and REDIRECT_POLICY_NEVER return the 3xx; DISALLOW_HTTPS_TO_HTTP (the
    // default) returns an https -> http redirect; a redirect beyond
    // MAX_HTTP_AUTOMATIC_REDIRECTS (default 10; 0 allows none) fails with
    // ERROR_WINHTTP_REDIRECT_FAILED; 301/302 turn a POST into a GET and 303
    // turns any method but HEAD into one, dropping the body with its
    // Content-Length and Content-Type; 307/308 resend the method and body.
    followed = false;
    const int status = ri.status_code;
    if (status != 301 && status != 302 && status != 303 && status != 307 && status != 308) return 0;
    if ((ri.disabled_features & http_contract::WINHTTP_DISABLE_REDIRECTS) != 0 ||
        ri.redirect_policy == http_contract::WINHTTP_OPTION_REDIRECT_POLICY_NEVER)
        return 0;
    const auto* location = ri.response.find("Location");
    if (location == nullptr) return 0;
    const std::string current = request_url(ri);
    const auto next = http_wire::resolve_location(current, location->value);
    if (!next) return 0;
    const auto from = http_wire::parse_url(current);
    const auto to = http_wire::parse_url(*next);
    if (ri.redirect_policy == http_contract::WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP &&
        from && to && from->tls && !to->tls)
        return 0;
    const bool to_get = (status == 303 && !ascii_iequals(ri.method, "HEAD")) ||
                        ((status == 301 || status == 302) && ascii_iequals(ri.method, "POST"));
    // A body supplied through WinHttpWriteData is gone; it cannot be resent.
    if (!to_get && ri.total_length != 0) return 0;
    if (ri.redirects >= ri.max_redirects) {
        // The failed request has no response to query (max-zero, max-two-loop:
        // the status query fails afterwards).
        ri.stream->cancel();
        ri.status_code = 0;
        ri.response = {};
        return http_contract::ERROR_WINHTTP_REDIRECT_FAILED;
    }
    if (const auto object = m_objects.find(handle);
        object != m_objects.end() &&
        (object->second.callback.notification_flags & http_contract::WINHTTP_CALLBACK_STATUS_REDIRECT) != 0) {
        static std::atomic_flag warned = ATOMIC_FLAG_INIT;
        unimplemented_once(warned, "WinHttpReceiveResponse: WINHTTP_CALLBACK_STATUS_REDIRECT notification");
    }
    ++ri.redirects;
    ri.stream->cancel();
    VITREO_TRACE("[winhttp] redirect 0x%x %d -> %s\n", handle, status, next->c_str());
    ri.url = *next;
    ri.redirected = true;
    std::erase_if(ri.sent_headers, [&](const auto& hdr) {
        return ascii_iequals(hdr.first, "Connection") ||
               (to_get && (ascii_iequals(hdr.first, "Content-Length") ||
                           ascii_iequals(hdr.first, "Content-Type")));
    });
    if (to_get) {
        ri.method = "GET";
        ri.body.clear();
    }
    ri.total_length = 0;
    if (const u32 error = start_transport(handle, ri, 0); error != 0) return error;
    followed = true;
    return 0;
}

void WinHttpManager::win_http_receive_response(Marshaler& m) {
    // BOOL WinHttpReceiveResponse(HINTERNET hRequest, LPVOID lpReserved)
    const u32 h = static_cast<u32>(m.arg(0));
    auto fail = [&](u32 error) { set_last_error(error); m.set_return(0); };
    std::unique_lock lock(m_mutex);
    Object* object = live_object(h);
    if (!object) return fail(error_codes::ERROR_INVALID_HANDLE);
    if (object->kind != Kind::Request) return fail(http_contract::ERROR_WINHTTP_INCORRECT_HANDLE_TYPE);
    auto& ri = m_requests[h];
    if (!ri.sent) return fail(http_contract::ERROR_WINHTTP_INCORRECT_HANDLE_STATE);
    winhttp_diag("receive-response-enter", h, ri.websocket_upgrade);
    const bool async = request_is_async(ri);
    if (async) {
        m_memory = &m.memory();
        m_guest_64 = m.cpu_is_64bit();
    }

    if (ri.websocket_upgrade) {
        auto socket = ri.websocket;
        // didOpenWithProtocol is emitted only after NSURLSession validates
        // the server's HTTP 101 upgrade response.
        auto finish = [this, h, socket](bool open) -> u32 {
            std::lock_guard relock(m_mutex);
            if (!live_object(h)) return http_contract::ERROR_WINHTTP_OPERATION_CANCELLED;
            if (!open) {
                VITREO_TRACE("[winhttp] WebSocket handshake failed: %s\n",
                             socket ? socket->error().c_str() : "no transport");
                return http_contract::ERROR_WINHTTP_CANNOT_CONNECT;
            }
            auto& req = m_requests[h];
            req.status_code = 101;
            req.response = {};
            return 0;
        };
        lock.unlock();
        if (async) {
            // Learn WinHttpReceiveResponse: in asynchronous mode the call
            // returns at once and HEADERS_AVAILABLE (or REQUEST_ERROR with
            // API_RECEIVE_RESPONSE) reports the outcome.
            start_async_wait([this, h, socket, finish] {
                const u32 error = finish(socket && socket->wait_open(60 * 1000));
                if (error == http_contract::ERROR_WINHTTP_OPERATION_CANCELLED) return;
                if (error == 0)
                    post_completion(h, http_contract::WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE, {});
                else
                    post_completion(h, http_contract::WINHTTP_CALLBACK_STATUS_REQUEST_ERROR,
                                    {CompletionInfo::Kind::AsyncResult, 0, error,
                                     http_contract::API_RECEIVE_RESPONSE});
            });
            set_last_error(0);
            m.set_return(1);
            return;
        }
        const u32 error = finish(socket && socket->wait_open(60 * 1000));
        if (error != 0) return fail(error);
        set_last_error(0);
        m.set_return(1);
        return;
    }
    auto stream = ri.stream;
    if (!stream) return fail(http_contract::ERROR_WINHTTP_INCORRECT_HANDLE_STATE);
    // A streamed body that received exactly dwTotalLength bytes is complete.
    // A short body stays open: the server waits for the rest and the wait
    // below times out (measured: receive-short-body -> ERROR_WINHTTP_TIMEOUT).
    if (ri.total_length != 0 && ri.written == ri.total_length) stream->finish_body();
    const int64_t timeout_ms = ri.written < ri.total_length ? ri.timeouts.milliseconds(3) : -1;
    lock.unlock();

    // Waits for the response headers and records them; returns the WinHTTP
    // error, or 0 once they are available.
    auto receive = [this, h, first = stream, timeout_ms]() -> u32 {
        auto stream = first;
        for (;;) {
            const bool ok = stream->wait_headers(timeout_ms);
            std::lock_guard relock(m_mutex);
            if (!live_object(h)) return http_contract::ERROR_WINHTTP_OPERATION_CANCELLED;
            if (!ok) {
                const bool finished = stream->finished();
                stream->cancel();
                VITREO_TRACE("[winhttp] WinHttpReceiveResponse failed (%s)\n", stream->error().c_str());
                return finished ? map_transport_error(stream->error_code(), true)
                                : http_contract::ERROR_WINHTTP_TIMEOUT;
            }
            auto& req = m_requests[h];
            if (req.stream != stream) return http_contract::ERROR_WINHTTP_OPERATION_CANCELLED;
            req.status_code = stream->status_code();
            req.response = stream->response_head();
            VITREO_TRACE("[winhttp] WinHttpReceiveResponse headers (status=%d)\n", req.status_code);
            bool followed = false;
            if (const u32 error = follow_redirect(h, req, followed); error != 0) return error;
            if (!followed) return 0;
            stream = req.stream;
        }
    };
    if (async) {
        start_async_wait([this, h, receive] {
            const u32 error = receive();
            if (error == http_contract::ERROR_WINHTTP_OPERATION_CANCELLED) return;
            if (error == 0)
                post_completion(h, http_contract::WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE, {});
            else
                post_completion(h, http_contract::WINHTTP_CALLBACK_STATUS_REQUEST_ERROR,
                                {CompletionInfo::Kind::AsyncResult, 0, error,
                                 http_contract::API_RECEIVE_RESPONSE});
        });
        set_last_error(0);
        m.set_return(1);
        return;
    }
    const u32 error = receive();
    if (error != 0) return fail(error);
    set_last_error(0);
    m.set_return(1);
}

void WinHttpManager::win_http_query_headers(Marshaler& m) {
    // BOOL WinHttpQueryHeaders(HINTERNET hRequest, DWORD dwInfoLevel,
    //     LPCWSTR pwszName, LPVOID lpBuffer, LPDWORD lpdwBufferLength,
    //     LPDWORD lpdwIndex)
    const u32 h = static_cast<u32>(m.arg(0));
    const u32 info_level = m.arg32(1);
    const GuestAddr name_ptr = m.arg_ptr(2);
    const GuestAddr buf_ptr = m.arg_ptr(3);
    const GuestAddr buf_len_ptr = m.arg_ptr(4);
    const GuestAddr index_ptr = m.arg_ptr(5);
    auto fail = [&](u32 error) { set_last_error(error); m.set_return(0); };

    std::lock_guard lock(m_mutex);
    Object* object = live_object(h);
    if (!object) return fail(error_codes::ERROR_INVALID_HANDLE);
    if (object->kind != Kind::Request) return fail(http_contract::ERROR_WINHTTP_INCORRECT_HANDLE_TYPE);
    const auto& ri = m_requests[h];
    const u32 query = info_level & 0xFFFFu;
    const bool request_headers = (info_level & http_contract::WINHTTP_QUERY_FLAG_REQUEST_HEADERS) != 0;
    const bool as_number = (info_level & http_contract::WINHTTP_QUERY_FLAG_NUMBER) != 0;
    const bool as_number64 = (info_level & http_contract::WINHTTP_QUERY_FLAG_NUMBER64) != 0;
    const bool as_time = (info_level & http_contract::WINHTTP_QUERY_FLAG_SYSTEMTIME) != 0;
    if (buf_len_ptr == 0) return fail(error_codes::ERROR_INVALID_PARAMETER);

    // Resolve the level to a header name (or a special value).
    const char* level_name = nullptr;
    for (const auto& level : http_contract::winhttp_query_levels)
        if (level.level == query) level_name = level.name;
    if (query != http_contract::WINHTTP_QUERY_CUSTOM &&
        (level_name == nullptr || query > http_contract::WINHTTP_QUERY_MAX))
        return fail(error_codes::ERROR_INVALID_PARAMETER);
    if (!request_headers && (!ri.sent || ri.status_code == 0))
        return fail(http_contract::ERROR_WINHTTP_INCORRECT_HANDLE_STATE);

    std::string name;
    if (query == http_contract::WINHTTP_QUERY_CUSTOM) {
        if (name_ptr == 0) return fail(error_codes::ERROR_INVALID_PARAMETER);
        name = m.read_wide_string(name_ptr).value_or("");
        if (name.empty()) return fail(error_codes::ERROR_INVALID_PARAMETER);
    } else {
        name = level_name;
    }
    u32 index = 0;
    if (index_ptr != 0) index = m.read_u32(index_ptr).value_or(0);

    std::optional<std::string> value;
    if (query == http_contract::WINHTTP_QUERY_CUSTOM || std::strcmp(level_name, "STATUS_CODE") != 0) {
        // Special non-header levels.
        const std::string level = query == http_contract::WINHTTP_QUERY_CUSTOM ? "" : level_name;
        if (level == "REQUEST_METHOD") {
            if (index == 0) value = ri.method;
        } else if (level == "VERSION" || level == "STATUS_TEXT" || level == "RAW_HEADERS" ||
                   level == "RAW_HEADERS_CRLF") {
            // Measured (http_request_probe status-text, version, raw,
            // raw-crlf, raw-request, raw-request-before-send, version-number,
            // raw-index1, request-version, request-status-text): the status
            // line's version and reason phrase; the raw block is the status
            // line and the response headers (http.h HTTP_HEADER_ID ones
            // first), or with REQUEST_HEADERS the request line and WinHTTP's
            // request header list, each line ended by CRLF plus a closing
            // CRLF, or by NUL; only index 0 exists; a request has no version
            // or status text, and FLAG_NUMBER fails, with INVALID_QUERY_REQUEST.
            const bool raw = level == "RAW_HEADERS" || level == "RAW_HEADERS_CRLF";
            if (as_number || as_number64 || as_time || (request_headers && !raw))
                return fail(http_contract::ERROR_WINHTTP_INVALID_QUERY_REQUEST);
            if (index == 0) {
                if (raw && request_headers) {
                    const bool on_wire = !ri.sent_line.empty();
                    std::vector<std::string> lines{on_wire ? ri.sent_line
                                                           : ri.method + " " + ri.path + " HTTP/1.1"};
                    for (const auto& [k, v] : on_wire ? ri.sent_headers : ri.headers)
                        lines.push_back(k + ": " + v);
                    value = http_wire::join_raw(lines, level == "RAW_HEADERS_CRLF");
                } else if (raw) {
                    value = http_wire::join_raw(
                        http_wire::raw_response_lines(ri.response, http_wire::HeaderStyle::WinHttp),
                        level == "RAW_HEADERS_CRLF");
                } else {
                    value = level == "VERSION" ? ri.response.version : ri.response.reason;
                }
            }
        } else if (level == "ORIG_URI") {
            static std::atomic_flag warned = ATOMIC_FLAG_INIT;
            unimplemented_once(warned, "WinHttpQueryHeaders: WINHTTP_QUERY_ORIG_URI");
            return fail(http_contract::ERROR_WINHTTP_INTERNAL_ERROR);
        } else {
            const std::string header = query == http_contract::WINHTTP_QUERY_CUSTOM
                ? name : http_headers::header_name_for_level(level_name);
            if (request_headers) {
                u32 seen = 0;
                for (const auto& [k, v] : ri.sent_line.empty() ? ri.headers : ri.sent_headers)
                    if (ascii_iequals(k, header) && seen++ == index) { value = v; break; }
            } else if (const auto* field = ri.response.find(header, index)) {
                value = http_wire::field_value(*field, http_wire::HeaderStyle::WinHttp);
            }
        }
    } else if (index == 0 && !request_headers) {
        value = std::to_string(ri.status_code);
    }
    if (!value) return fail(http_contract::ERROR_WINHTTP_HEADER_NOT_FOUND);

    const u32 supplied = m.read_u32(buf_len_ptr).value_or(0);
    if (as_number || as_number64) {
        const u32 size = as_number64 ? 8u : 4u;
        // Measured: a short buffer fails with 122 and leaves the length.
        if (buf_ptr == 0 || supplied < size) return fail(error_codes::ERROR_INSUFFICIENT_BUFFER);
        if (as_number64) {
            u64 v = 0;
            for (char c : http_headers::trim(*value)) { if (c < '0' || c > '9') break; v = v * 10 + static_cast<u64>(c - '0'); }
            (void)m.write_u64(buf_ptr, v);
        } else {
            (void)m.write_u32(buf_ptr, http_headers::leading_number(*value));
        }
        (void)m.write_u32(buf_len_ptr, size);
    } else if (as_time) {
        constexpr u32 size = 16;
        if (buf_ptr == 0 || supplied < size) {
            (void)m.write_u32(buf_len_ptr, size);
            return fail(error_codes::ERROR_INSUFFICIENT_BUFFER);
        }
        const auto time = http_headers::parse_http_date(*value);
        if (!time) return fail(http_contract::ERROR_WINHTTP_INVALID_QUERY_REQUEST);
        const u16 fields[8] = {time->year, time->month, time->day_of_week, time->day,
                               time->hour, time->minute, time->second, time->milliseconds};
        for (int i = 0; i < 8; ++i) (void)m.write_u16(buf_ptr + static_cast<GuestAddr>(i) * 2, fields[i]);
        (void)m.write_u32(buf_len_ptr, size);
    } else {
        const u64 required = (static_cast<u64>(value->size()) + 1u) * sizeof(u16);
        if (buf_ptr == 0 || supplied < required) {
            (void)m.write_u32(buf_len_ptr, static_cast<u32>(required));
            return fail(error_codes::ERROR_INSUFFICIENT_BUFFER);
        }
        if (m.write_wide_string(buf_ptr, *value).is_err()) return fail(error_codes::ERROR_NOACCESS);
        (void)m.write_u32(buf_len_ptr, static_cast<u32>(required - sizeof(u16)));
    }
    if (index_ptr != 0) (void)m.write_u32(index_ptr, index + 1);
    set_last_error(0);
    m.set_return(1);
}

void WinHttpManager::win_http_read_data(Marshaler& m) {
    // BOOL WinHttpReadData(HINTERNET hRequest, LPVOID lpBuffer,
    //     DWORD dwNumberOfBytesToRead, LPDWORD lpdwNumberOfBytesRead)
    //
    // WinHTTP returns whatever is available (at least one byte, or zero at
    // the end of the response); callers loop until zero bytes come back.
    const u32 h = static_cast<u32>(m.arg(0));
    const GuestAddr buf = m.arg_ptr(1);
    const u32 to_read = m.arg32(2);
    const GuestAddr bytes_read_ptr = m.arg_ptr(3);
    auto fail = [&](u32 error) { set_last_error(error); m.set_return(0); };
    // The count is written only on success (measured: read-null/-session
    // leave it untouched).

    std::unique_lock lock(m_mutex);
    Object* object = live_object(h);
    if (!object) return fail(error_codes::ERROR_INVALID_HANDLE);
    if (object->kind != Kind::Request) return fail(http_contract::ERROR_WINHTTP_INCORRECT_HANDLE_TYPE);
    auto& ri = m_requests[h];
    if (!ri.sent || ri.status_code == 0 || !ri.stream)
        return fail(http_contract::ERROR_WINHTTP_INCORRECT_HANDLE_STATE);
    if (to_read != 0 && buf == 0) return fail(error_codes::ERROR_INVALID_PARAMETER);
    auto stream = ri.stream;
    const bool async = request_is_async(ri);
    GuestMemory* memory = &m.memory();
    if (async) {
        m_memory = memory;
        m_guest_64 = m.cpu_is_64bit();
    }
    lock.unlock();

    // Reads into lpBuffer; returns the byte count, or -(WinHTTP error).
    auto read = [this, h, stream, to_read, buf, memory]() -> i64 {
        std::unique_ptr<u8[]> scratch;
        if (to_read != 0) scratch.reset(new (std::nothrow) u8[to_read]);
        if (to_read != 0 && !scratch) {
            return -static_cast<i64>(error_codes::ERROR_NOT_ENOUGH_MEMORY);
        }
        size_t filled = 0;
        int last_read = 0;
        // WinHTTP fills a read across transport fragments (including in
        // asynchronous mode). Drain each fragment as it arrives so a read
        // larger than the transport's bounded queue can still make progress.
        // A terminal transport error after some bytes is reported by the
        // next read, after these bytes have been delivered.
        while (filled < to_read) {
            last_read = stream->read(scratch.get() + filled, to_read - filled, -1);
            if (last_read <= 0) break;
            filled += static_cast<size_t>(last_read);
        }
        std::lock_guard relock(m_mutex);
        if (!live_object(h) || m_requests.at(h).stream != stream)
            return -static_cast<i64>(http_contract::ERROR_WINHTTP_OPERATION_CANCELLED);
        if (last_read < 0 && filled == 0) {
            const bool finished = stream->finished() || stream->error_code() != 0;
            stream->cancel();
            VITREO_TRACE("[winhttp] WinHttpReadData failed (%s)\n", stream->error().c_str());
            return -static_cast<i64>(finished ? map_transport_error(stream->error_code(), true)
                                              : http_contract::ERROR_WINHTTP_TIMEOUT);
        }
        if (filled > 0) {
            if (memory->write_bytes(buf, reinterpret_cast<const Byte*>(scratch.get()),
                                    filled).is_err())
                return -static_cast<i64>(error_codes::ERROR_NOACCESS);
            m_requests.at(h).bytes_read += filled;
        }
        return static_cast<i64>(filled);
    };
    if (async) {
        // Learn WinHttpReadData: asynchronously, the call returns at once and
        // READ_COMPLETE carries lpBuffer and the byte count; the caller
        // passes lpdwNumberOfBytesRead as NULL.
        start_async_wait([this, h, buf, read] {
            const i64 result = read();
            if (result == -static_cast<i64>(http_contract::ERROR_WINHTTP_OPERATION_CANCELLED)) return;
            if (result >= 0)
                post_completion(h, http_contract::WINHTTP_CALLBACK_STATUS_READ_COMPLETE,
                                {CompletionInfo::Kind::Buffer, buf, static_cast<u32>(result), 0});
            else
                post_completion(h, http_contract::WINHTTP_CALLBACK_STATUS_REQUEST_ERROR,
                                {CompletionInfo::Kind::AsyncResult, 0, static_cast<u32>(-result),
                                 http_contract::API_READ_DATA});
        });
        set_last_error(0);
        m.set_return(1);
        return;
    }
    const i64 result = read();
    if (result < 0) return fail(static_cast<u32>(-result));
    if (bytes_read_ptr) (void)m.write_u32(bytes_read_ptr, static_cast<u32>(result));
    set_last_error(0);
    m.set_return(1);
}

void WinHttpManager::win_http_write_data(Marshaler& m) {
    // BOOL WinHttpWriteData(HINTERNET hRequest, LPCVOID lpBuffer,
    //     DWORD dwNumberOfBytesToWrite, LPDWORD lpdwNumberOfBytesWritten)
    // Measured: before WinHttpSendRequest, or on a request sent without
    // dwTotalLength > dwOptionalLength, fails with INCORRECT_HANDLE_STATE;
    // writing past dwTotalLength fails with ERROR_INVALID_PARAMETER; the
    // count is written only on success.
    const u32 h = static_cast<u32>(m.arg(0));
    const GuestAddr buffer = m.arg_ptr(1);
    const u32 to_write = m.arg32(2);
    const GuestAddr written_ptr = m.arg_ptr(3);
    auto fail = [&](u32 error) { set_last_error(error); m.set_return(0); };

    std::unique_lock lock(m_mutex);
    Object* object = live_object(h);
    if (!object) return fail(error_codes::ERROR_INVALID_HANDLE);
    if (object->kind != Kind::Request) return fail(http_contract::ERROR_WINHTTP_INCORRECT_HANDLE_TYPE);
    auto& ri = m_requests[h];
    if (!ri.sent || !ri.stream || ri.total_length == 0 || ri.status_code != 0)
        return fail(http_contract::ERROR_WINHTTP_INCORRECT_HANDLE_STATE);
    if (ri.written + to_write > ri.total_length) return fail(error_codes::ERROR_INVALID_PARAMETER);
    std::vector<u8> bytes(to_write);
    if (to_write != 0 &&
        (buffer == 0 || m.memory().read_bytes(buffer, bytes.data(), bytes.size()).is_err()))
        return fail(error_codes::ERROR_INVALID_PARAMETER);
    auto stream = ri.stream;
    ri.written += to_write;  // reserved before the (blocking) transfer
    const bool async = request_is_async(ri);
    if (async) {
        m_memory = &m.memory();
        m_guest_64 = m.cpu_is_64bit();
    }
    lock.unlock();

    // Sends the bytes; returns the WinHTTP error, or 0.
    auto write = [this, h, stream, bytes = std::move(bytes)]() -> u32 {
        const bool ok = bytes.empty() || stream->write_body(bytes.data(), bytes.size());
        std::lock_guard relock(m_mutex);
        if (!live_object(h)) return http_contract::ERROR_WINHTTP_OPERATION_CANCELLED;
        return ok ? 0u : map_transport_error(stream->error_code(), true);
    };
    if (async) {
        // WRITE_COMPLETE: lpvStatusInformation -> DWORD bytes written.
        start_async_wait([this, h, to_write, write = std::move(write)] {
            const u32 error = write();
            if (error == http_contract::ERROR_WINHTTP_OPERATION_CANCELLED) return;
            if (error == 0)
                post_completion(h, http_contract::WINHTTP_CALLBACK_STATUS_WRITE_COMPLETE,
                                {CompletionInfo::Kind::Dword, 0, to_write, 0});
            else
                post_completion(h, http_contract::WINHTTP_CALLBACK_STATUS_REQUEST_ERROR,
                                {CompletionInfo::Kind::AsyncResult, 0, error,
                                 http_contract::API_WRITE_DATA});
        });
        set_last_error(0);
        m.set_return(1);
        return;
    }
    const u32 error = write();
    if (error != 0) return fail(error);
    if (written_ptr) (void)m.write_u32(written_ptr, to_write);
    VITREO_TRACE("[winhttp] WinHttpWriteData(%u) -> TRUE\n", to_write);
    set_last_error(0);
    m.set_return(1);
}

void WinHttpManager::win_http_query_data_available(Marshaler& m) {
    // BOOL WinHttpQueryDataAvailable(HINTERNET hRequest,
    //     LPDWORD lpdwNumberOfBytesAvailable)
    // Waits until at least one byte is available or the response ended
    // (0 bytes). Measured: at the end of the response it succeeds with 0 and
    // ERROR_SUCCESS; on a slow body it waits for data.
    const u32 h = static_cast<u32>(m.arg(0));
    const GuestAddr avail_ptr = m.arg_ptr(1);
    auto fail = [&](u32 error) { set_last_error(error); m.set_return(0); };

    std::unique_lock lock(m_mutex);
    Object* object = live_object(h);
    if (!object) return fail(error_codes::ERROR_INVALID_HANDLE);
    if (object->kind != Kind::Request) return fail(http_contract::ERROR_WINHTTP_INCORRECT_HANDLE_TYPE);
    auto& ri = m_requests[h];
    if (!ri.sent || ri.status_code == 0 || !ri.stream)
        return fail(http_contract::ERROR_WINHTTP_INCORRECT_HANDLE_STATE);
    auto stream = ri.stream;
    const bool async = request_is_async(ri);
    if (async) {
        m_memory = &m.memory();
        m_guest_64 = m.cpu_is_64bit();
    }
    lock.unlock();

    // Returns the available byte count, or -(WinHTTP error).
    auto query = [this, h, stream]() -> i64 {
        std::size_t available = 0;
        const bool ok = stream->wait_available(-1, available);
        std::lock_guard relock(m_mutex);
        if (!live_object(h)) return -static_cast<i64>(http_contract::ERROR_WINHTTP_OPERATION_CANCELLED);
        if (!ok) {
            const bool finished = stream->error_code() != 0;
            stream->cancel();
            return -static_cast<i64>(finished ? map_transport_error(stream->error_code(), true)
                                              : http_contract::ERROR_WINHTTP_TIMEOUT);
        }
        return static_cast<i64>(std::min<std::size_t>(available, 0xFFFFFFFFu));
    };
    if (async) {
        // Learn: asynchronously the count arrives with DATA_AVAILABLE,
        // lpvStatusInformation -> DWORD (winhttp_async_flow_probe: len=4,
        // value=577); lpdwNumberOfBytesAvailable is NULL and not written.
        start_async_wait([this, h, query] {
            const i64 result = query();
            if (result == -static_cast<i64>(http_contract::ERROR_WINHTTP_OPERATION_CANCELLED)) return;
            if (result >= 0)
                post_completion(h, http_contract::WINHTTP_CALLBACK_STATUS_DATA_AVAILABLE,
                                {CompletionInfo::Kind::Dword, 0, static_cast<u32>(result), 0});
            else
                post_completion(h, http_contract::WINHTTP_CALLBACK_STATUS_REQUEST_ERROR,
                                {CompletionInfo::Kind::AsyncResult, 0, static_cast<u32>(-result),
                                 http_contract::API_QUERY_DATA_AVAILABLE});
        });
        set_last_error(0);
        m.set_return(1);
        return;
    }
    const i64 result = query();
    if (result < 0) return fail(static_cast<u32>(-result));
    const u32 avail = static_cast<u32>(result);
    if (avail_ptr) (void)m.write_u32(avail_ptr, avail);
    VITREO_TRACE("[winhttp] WinHttpQueryDataAvailable -> TRUE (%u bytes)\n", avail);
    set_last_error(0);
    m.set_return(1);
}

// =============================================================================
// WebSocket
// =============================================================================

void WinHttpManager::win_http_websocket_complete_upgrade(Marshaler& m) {
    const u32 request_handle = static_cast<u32>(m.arg(0));
    const u64 context = m.arg(1);
    std::lock_guard lock(m_mutex);
    Object* object = live_object(request_handle);
    if (!object || object->kind != Kind::Request) {
        set_last_error(object ? http_contract::ERROR_WINHTTP_INCORRECT_HANDLE_TYPE
                              : error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0);
        return;
    }
    auto& request = m_requests[request_handle];
    if (!request.websocket_upgrade || request.status_code != 101 || !request.websocket) {
        set_last_error(http_contract::ERROR_WINHTTP_INCORRECT_HANDLE_STATE);
        m.set_return(0);
        return;
    }
    const u32 handle = alloc_handle();
    WebSocketInfo info;
    info.stream = std::move(request.websocket);
    m_websockets.emplace(handle, std::move(info));
    (void)add_object(handle, Kind::WebSocket, 0);
    m_objects[handle].callback = object->callback;
    m_objects[handle].context = context != 0 ? context : object->context;
    winhttp_diag("websocket-complete-upgrade", handle, request_handle);
    m.set_return(handle);
}

void WinHttpManager::win_http_websocket_send(Marshaler& m) {
    constexpr u32 ERROR_INVALID_OPERATION = 4317;
    const u32 handle = static_cast<u32>(m.arg(0));
    const u32 buffer_type = m.arg32(1);
    const GuestAddr buffer = m.arg_ptr(2);
    const u32 length = m.arg32(3);
    std::unique_lock lock(m_mutex);
    auto socket = m_websockets.find(handle);
    winhttp_diag("websocket-send-enter", handle,
                 (static_cast<u64>(buffer_type) << 32) | length);
    if (socket == m_websockets.end() || !live_object(handle)) {
        m.set_return(error_codes::ERROR_INVALID_HANDLE);
        return;
    }
    if (socket->second.failed) {
        m.set_return(http_contract::ERROR_WINHTTP_CONNECTION_ERROR);
        return;
    }
    if (socket->second.send_closed) {
        m.set_return(ERROR_INVALID_OPERATION);
        return;
    }
    if (buffer_type > 3 || (buffer == 0 && length != 0)) {
        m.set_return(error_codes::ERROR_INVALID_PARAMETER);
        return;
    }
    std::vector<u8> bytes(length);
    if (length != 0 &&
        !m.memory().read_bytes(buffer, bytes.data(), bytes.size()).is_ok()) {
        m.set_return(error_codes::ERROR_INVALID_PARAMETER);
        return;
    }
    auto stream = socket->second.stream;
    lock.unlock();
    const bool utf8 = buffer_type == 2 || buffer_type == 3;
    const int result = stream->send(bytes.data(), bytes.size(), utf8, 30 * 1000);
    winhttp_diag("websocket-send-exit", handle, static_cast<u32>(result));
    m.set_return(result == 0 ? 0u : http_contract::ERROR_WINHTTP_CONNECTION_ERROR);
}

void WinHttpManager::win_http_websocket_receive(Marshaler& m) {
    const u32 handle = static_cast<u32>(m.arg(0));
    const GuestAddr buffer = m.arg_ptr(1);
    const u32 capacity = m.arg32(2);
    const GuestAddr bytes_read_out = m.arg_ptr(3);
    const GuestAddr buffer_type_out = m.arg_ptr(4);
    std::unique_lock lock(m_mutex);
    auto socket = m_websockets.find(handle);
    winhttp_diag("websocket-receive-enter", handle, capacity);
    if (socket == m_websockets.end() || !live_object(handle)) {
        m.set_return(error_codes::ERROR_INVALID_HANDLE);
        return;
    }
    if (buffer == 0 || capacity == 0 || bytes_read_out == 0 ||
        buffer_type_out == 0) {
        m.set_return(error_codes::ERROR_INVALID_PARAMETER);
        return;
    }
    auto stream = socket->second.stream;
    lock.unlock();
    std::vector<u8> bytes(capacity);
    std::size_t bytes_read = 0;
    bool utf8 = false;
    bool final = true;
    bool closed = false;
    const int result = stream->receive(bytes.data(), bytes.size(), bytes_read, utf8, final,
                                       closed, 30 * 1000);
    winhttp_diag("websocket-receive-exit", handle,
                 (static_cast<u64>(static_cast<u32>(result)) << 32) |
                     static_cast<u32>(bytes_read));
    if (result != 0) {
        m.set_return(http_contract::ERROR_WINHTTP_TIMEOUT);
        return;
    }
    if (bytes_read != 0 &&
        !m.memory().write_bytes(buffer, bytes.data(), bytes_read).is_ok()) {
        m.set_return(error_codes::ERROR_INVALID_PARAMETER);
        return;
    }
    (void)m.write_u32(bytes_read_out, static_cast<u32>(bytes_read));
    const u32 buffer_type = closed ? 4u
        : utf8 ? (final ? 2u : 3u)
               : (final ? 0u : 1u);
    (void)m.write_u32(buffer_type_out, buffer_type);
    m.set_return(0);
}

void WinHttpManager::win_http_websocket_shutdown(Marshaler& m) {
    const u32 handle = static_cast<u32>(m.arg(0));
    const u16 status = static_cast<u16>(m.arg(1));
    const GuestAddr reason = m.arg_ptr(2);
    const u32 reason_length = m.arg32(3);
    std::unique_lock lock(m_mutex);
    auto socket = m_websockets.find(handle);
    winhttp_diag("websocket-shutdown", handle,
                 (static_cast<u64>(status) << 32) | reason_length);
    if (socket == m_websockets.end() || !live_object(handle)) {
        m.set_return(error_codes::ERROR_INVALID_HANDLE);
        return;
    }
    if (socket->second.failed) {
        m.set_return(http_contract::ERROR_WINHTTP_CONNECTION_ERROR);
        return;
    }
    if (socket->second.closed) {
        m.set_return(4317u);   // ERROR_INVALID_OPERATION (net_staples_probe shutdown-after)
        return;
    }
    if ((reason == 0 && reason_length != 0) || reason_length > 123) {
        m.set_return(error_codes::ERROR_INVALID_PARAMETER);
        return;
    }
    std::vector<u8> reason_bytes(reason_length);
    if (reason_length != 0 &&
        !m.memory().read_bytes(reason, reason_bytes.data(), reason_length).is_ok()) {
        m.set_return(error_codes::ERROR_INVALID_PARAMETER);
        return;
    }
    auto stream = socket->second.stream;
    lock.unlock();
    const int result = stream->shutdown(status, reason_bytes.data(), reason_bytes.size());
    if (result == 0) {
        std::lock_guard relock(m_mutex);
        if (auto again = m_websockets.find(handle); again != m_websockets.end())
            again->second.send_closed = true;
    }
    m.set_return(result == 0 ? 0u : error_codes::ERROR_INVALID_PARAMETER);
}

namespace {

/// WebSocket close status codes WinHttpWebSocketClose accepts: 1000-1003,
/// 1005 (no status: then no reason either), 1007-1014 and 3000 up
/// (net_staples_probe wsc*: 999, 1004, 1006, 1015 and 2999 are
/// ERROR_INVALID_PARAMETER; 3000, 4999 and 5000 are sent).
bool websocket_close_status_valid(u16 status, u32 reason_length) {
    if (status == 1005) return reason_length == 0;
    return (status >= 1000 && status <= 1003) || (status >= 1007 && status <= 1014) ||
           status >= 3000;
}

}  // namespace

void WinHttpManager::win_http_websocket_close(Marshaler& m) {
    // DWORD WinHttpWebSocketClose(HINTERNET hWebSocket, USHORT usStatus,
    //     PVOID pvReason, DWORD dwReasonLength)
    // Learn: sends a close frame and waits for the server's, completing the
    // close handshake. Measured (net_staples_probe "WinHttpWebSocketClose",
    // x86 = x64): NULL / unknown handle ERROR_INVALID_HANDLE, a handle of
    // another kind ERROR_WINHTTP_INCORRECT_HANDLE_TYPE; an invalid status, a
    // reason over 123 bytes or a NULL reason with a length
    // ERROR_INVALID_PARAMETER without changing the socket; a second Close
    // NO_ERROR; a connection that is gone ERROR_WINHTTP_CONNECTION_ERROR (and
    // so from then on). The last error is not touched.
    const u32 handle = static_cast<u32>(m.arg(0));
    const u16 status = static_cast<u16>(m.arg(1));
    const GuestAddr reason = m.arg_ptr(2);
    const u32 reason_length = m.arg32(3);
    std::unique_lock lock(m_mutex);
    Object* object = live_object(handle);
    auto socket = m_websockets.find(handle);
    if (!object) {
        m.set_return(error_codes::ERROR_INVALID_HANDLE);
        return;
    }
    if (object->kind != Kind::WebSocket || socket == m_websockets.end()) {
        m.set_return(http_contract::ERROR_WINHTTP_INCORRECT_HANDLE_TYPE);
        return;
    }
    if (socket->second.failed) {
        m.set_return(http_contract::ERROR_WINHTTP_CONNECTION_ERROR);
        return;
    }
    if (!websocket_close_status_valid(status, reason_length) ||
        (reason == 0 && reason_length != 0) || reason_length > 123) {
        m.set_return(error_codes::ERROR_INVALID_PARAMETER);
        return;
    }
    if (socket->second.closed) {
        m.set_return(0u);
        return;
    }
    std::vector<u8> reason_bytes(reason_length);
    if (reason_length != 0 &&
        !m.memory().read_bytes(reason, reason_bytes.data(), reason_length).is_ok()) {
        m.set_return(error_codes::ERROR_INVALID_PARAMETER);
        return;
    }
    auto stream = socket->second.stream;
    lock.unlock();
    u16 peer_status = 0;
    std::vector<u8> peer_reason;
    const int result = stream->close(status, reason_bytes.data(), reason_bytes.size(),
                                     30 * 1000, peer_status, peer_reason);
    winhttp_diag("websocket-close", handle, (static_cast<u64>(status) << 32) |
                                                static_cast<u32>(result));
    std::lock_guard relock(m_mutex);
    auto again = m_websockets.find(handle);
    if (result == -2) {
        m.set_return(http_contract::ERROR_WINHTTP_TIMEOUT);
        return;
    }
    if (result != 0) {
        if (again != m_websockets.end()) again->second.failed = true;
        m.set_return(http_contract::ERROR_WINHTTP_CONNECTION_ERROR);
        return;
    }
    if (again != m_websockets.end()) {
        again->second.closed = true;
        again->second.send_closed = true;
        again->second.close_status = peer_status;
        again->second.close_reason = std::move(peer_reason);
    }
    m.set_return(0u);
}

void WinHttpManager::win_http_websocket_query_close_status(Marshaler& m) {
    // DWORD WinHttpWebSocketQueryCloseStatus(HINTERNET hWebSocket,
    //     USHORT* pusStatus, PVOID pvReason, DWORD dwReasonLength,
    //     DWORD* pdwReasonLengthConsumed)
    // Learn: the close status the server sent, after WinHttpWebSocketClose
    // succeeded or WinHttpWebSocketReceive returned the close buffer type;
    // ERROR_INVALID_OPERATION before a close frame arrived,
    // ERROR_INVALID_PARAMETER for a bad parameter, ERROR_INSUFFICIENT_BUFFER
    // when the reason does not fit (pdwReasonLengthConsumed then holds the
    // size needed; a reason is at most 123 bytes). Measured
    // (winhttp_misc_exports_probe, x86 = x64): an unknown handle
    // ERROR_INVALID_HANDLE, a session or request handle
    // ERROR_WINHTTP_INCORRECT_HANDLE_TYPE before any parameter check, the
    // outputs untouched.
    const u32 handle = static_cast<u32>(m.arg(0));
    const GuestAddr status_out = m.arg_ptr(1);
    const GuestAddr reason = m.arg_ptr(2);
    const u32 reason_length = m.arg32(3);
    const GuestAddr consumed_out = m.arg_ptr(4);
    std::unique_lock lock(m_mutex);
    Object* object = live_object(handle);
    auto socket = m_websockets.find(handle);
    if (!object) return m.set_return(error_codes::ERROR_INVALID_HANDLE);
    if (object->kind != Kind::WebSocket || socket == m_websockets.end())
        return m.set_return(http_contract::ERROR_WINHTTP_INCORRECT_HANDLE_TYPE);
    if (status_out == 0 || consumed_out == 0 || (reason == 0 && reason_length != 0) || reason_length > 123)
        return m.set_return(error_codes::ERROR_INVALID_PARAMETER);
    u16 status = 0;
    std::vector<u8> peer_reason;
    if (socket->second.closed) {
        status = socket->second.close_status;
        peer_reason = socket->second.close_reason;
    } else if (!socket->second.stream || !socket->second.stream->peer_close(status, peer_reason)) {
        return m.set_return(4317u);  // ERROR_INVALID_OPERATION
    }
    lock.unlock();
    if (!m.write_u16(status_out, status).is_ok())
        return m.set_return(error_codes::ERROR_INVALID_PARAMETER);
    const u32 needed = static_cast<u32>(peer_reason.size());
    if (!m.write_u32(consumed_out, needed).is_ok())
        return m.set_return(error_codes::ERROR_INVALID_PARAMETER);
    if (needed > reason_length) return m.set_return(error_codes::ERROR_INSUFFICIENT_BUFFER);
    if (needed != 0 && !m.memory().write_bytes(reason, peer_reason.data(), needed).is_ok())
        return m.set_return(error_codes::ERROR_INVALID_PARAMETER);
    m.set_return(0u);
}

// =============================================================================
// Export Table Factory
// =============================================================================

namespace {

// WinHttpGetProxyForUrlEx2 / WinHttpGetProxyResultEx take an interface
// selection context and WINHTTP_PROXY_RESULT_EX, which Vitreo does not
// model; they fail loudly instead of ignoring those fields.
void winhttp_WinHttpGetProxyForUrlEx2(Marshaler& m) {
            static std::atomic_flag warned = ATOMIC_FLAG_INIT;
            unimplemented_once(warned, "WinHttpGetProxyForUrlEx2: interface selection context");
            (void)m;
            m.set_return(http_contract::ERROR_WINHTTP_AUTO_PROXY_SERVICE_ERROR);
}

void winhttp_WinHttpGetProxyResultEx(Marshaler& m) {
            static std::atomic_flag warned = ATOMIC_FLAG_INIT;
            unimplemented_once(warned, "WinHttpGetProxyResultEx: WINHTTP_PROXY_RESULT_EX");
            m.set_return(http_contract::ERROR_WINHTTP_INCORRECT_HANDLE_STATE);
}

void winhttp_WinHttpFreeProxyResultEx(Marshaler& m) { (void)m.arg_ptr(0); }  // nothing is ever produced by ResultEx

void winhttp_WinHttpFreeProxySettings(Marshaler& m) { (void)m.arg_ptr(0); }  // no Vitreo API produces WINHTTP_PROXY_SETTINGS

// Every winhttp.dll export, generated from the Windows 11 (26100) export
// table: the x64 ordinal (x86 swaps WinHttpGetProxyForUrlEx = 43 and
// WinHttpGetProxyForUrlEx2 = 42) and the x86 stdcall bytes from the SDK
// winhttp.h prototypes, or for the undocumented exports the `ret N` of the
// real x86 DLL.
constexpr ExportRow<WinHttpManager> kWinHttpExports[] = {
    row<WinHttpManager, winhttp_DllCanUnloadNow>("DllCanUnloadNow", 1, 0),
    row<WinHttpManager, winhttp_DllGetClassObject>("DllGetClassObject", 2, 12),
    row<WinHttpManager, winhttp_Private1>("Private1", 3, 20),
    row<WinHttpManager, winhttp_SvchostPushServiceGlobals>("SvchostPushServiceGlobals", 4, 4),
    row<WinHttpManager, &WinHttpManager::win_http_add_request_headers>("WinHttpAddRequestHeaders", 5, 16),
    row<WinHttpManager, winhttp_WinHttpAddRequestHeadersEx>("WinHttpAddRequestHeadersEx", 6, 32),
    row<WinHttpManager, winhttp_WinHttpAutoProxySvcMain>("WinHttpAutoProxySvcMain", 7, 8),
    row<WinHttpManager, winhttp_WinHttpCheckPlatform>("WinHttpCheckPlatform", 8, 0),
    row<WinHttpManager, &WinHttpManager::win_http_close_handle>("WinHttpCloseHandle", 9, 4),
    row<WinHttpManager, &WinHttpManager::win_http_connect>("WinHttpConnect", 10, 16),
    row<WinHttpManager, winhttp_WinHttpConnectionDeletePolicyEntries>("WinHttpConnectionDeletePolicyEntries", 11, 8),
    row<WinHttpManager, winhttp_WinHttpConnectionDeletePolicyEntriesByAppSid>("WinHttpConnectionDeletePolicyEntriesByAppSid", 12, 12),
    row<WinHttpManager, winhttp_WinHttpConnectionDeleteProxyInfo>("WinHttpConnectionDeleteProxyInfo", 13, 8),
    row<WinHttpManager, winhttp_WinHttpConnectionFreeNameList>("WinHttpConnectionFreeNameList", 14, 4),
    row<WinHttpManager, winhttp_WinHttpConnectionFreeProxyInfo>("WinHttpConnectionFreeProxyInfo", 15, 4),
    row<WinHttpManager, winhttp_WinHttpConnectionFreeProxyList>("WinHttpConnectionFreeProxyList", 16, 4),
    row<WinHttpManager, winhttp_WinHttpConnectionGetNameList>("WinHttpConnectionGetNameList", 17, 4),
    row<WinHttpManager, winhttp_WinHttpConnectionGetProxyInfo>("WinHttpConnectionGetProxyInfo", 18, 12),
    row<WinHttpManager, winhttp_WinHttpConnectionGetProxyList>("WinHttpConnectionGetProxyList", 19, 8),
    row<WinHttpManager, winhttp_WinHttpConnectionOnlyConvert>("WinHttpConnectionOnlyConvert", 20, 8),
    row<WinHttpManager, winhttp_WinHttpConnectionOnlyReceive>("WinHttpConnectionOnlyReceive", 21, 24),
    row<WinHttpManager, winhttp_WinHttpConnectionOnlySend>("WinHttpConnectionOnlySend", 22, 20),
    row<WinHttpManager, winhttp_WinHttpConnectionSetPolicyEntries>("WinHttpConnectionSetPolicyEntries", 23, 12),
    row<WinHttpManager, winhttp_WinHttpConnectionSetProxyInfo>("WinHttpConnectionSetProxyInfo", 24, 12),
    row<WinHttpManager, winhttp_WinHttpConnectionUpdateIfIndexTable>("WinHttpConnectionUpdateIfIndexTable", 25, 8),
    row<WinHttpManager, &WinHttpManager::win_http_crack_url>("WinHttpCrackUrl", 26, 16),
    row<WinHttpManager, winhttp_WinHttpCreateProxyList>("WinHttpCreateProxyList", 27, 20),
    row<WinHttpManager, winhttp_WinHttpCreateProxyManager>("WinHttpCreateProxyManager", 28, 16),
    row<WinHttpManager, &WinHttpManager::win_http_create_proxy_resolver>("WinHttpCreateProxyResolver", 29, 8),
    row<WinHttpManager, winhttp_WinHttpCreateProxyResult>("WinHttpCreateProxyResult", 30, 24),
    row<WinHttpManager, winhttp_WinHttpCreateUiCompatibleProxyString>("WinHttpCreateUiCompatibleProxyString", 31, 8),
    row<WinHttpManager, &WinHttpManager::win_http_create_url>("WinHttpCreateUrl", 32, 16),
    row<WinHttpManager, &WinHttpManager::win_http_detect_auto_proxy_config_url>("WinHttpDetectAutoProxyConfigUrl", 33, 8),
    row<WinHttpManager, &WinHttpManager::win_http_free_proxy_result>("WinHttpFreeProxyResult", 34, 4),
    row<WinHttpManager, winhttp_WinHttpFreeProxyResultEx>("WinHttpFreeProxyResultEx", 35, 4),
    row<WinHttpManager, winhttp_WinHttpFreeProxySettings>("WinHttpFreeProxySettings", 36, 4),
    row<WinHttpManager, winhttp_WinHttpFreeProxySettingsEx>("WinHttpFreeProxySettingsEx", 37, 8),
    row<WinHttpManager, winhttp_WinHttpFreeQueryConnectionGroupResult>("WinHttpFreeQueryConnectionGroupResult", 38, 4),
    row<WinHttpManager, &WinHttpManager::win_http_get_default_proxy_configuration>("WinHttpGetDefaultProxyConfiguration", 39, 4),
    row<WinHttpManager, &WinHttpManager::win_http_get_ie_proxy_config>("WinHttpGetIEProxyConfigForCurrentUser", 40, 4),
    row<WinHttpManager, &WinHttpManager::win_http_get_proxy_for_url>("WinHttpGetProxyForUrl", 41, 16),
    row<WinHttpManager, &WinHttpManager::win_http_get_proxy_for_url_ex>("WinHttpGetProxyForUrlEx", 42, 16),
    row<WinHttpManager, winhttp_WinHttpGetProxyForUrlEx2>("WinHttpGetProxyForUrlEx2", 43, 24),
    row<WinHttpManager, winhttp_WinHttpGetProxyForUrlHvsi>("WinHttpGetProxyForUrlHvsi", 44, 36),
    row<WinHttpManager, &WinHttpManager::win_http_get_proxy_result>("WinHttpGetProxyResult", 45, 8),
    row<WinHttpManager, winhttp_WinHttpGetProxyResultEx>("WinHttpGetProxyResultEx", 46, 8),
    row<WinHttpManager, winhttp_WinHttpGetProxySettingsEx>("WinHttpGetProxySettingsEx", 47, 16),
    row<WinHttpManager, winhttp_WinHttpGetProxySettingsResultEx>("WinHttpGetProxySettingsResultEx", 48, 8),
    row<WinHttpManager, winhttp_WinHttpGetProxySettingsVersion>("WinHttpGetProxySettingsVersion", 49, 8),
    row<WinHttpManager, winhttp_WinHttpGetTunnelSocket>("WinHttpGetTunnelSocket", 50, 16),
    row<WinHttpManager, &WinHttpManager::win_http_open>("WinHttpOpen", 51, 20),
    row<WinHttpManager, &WinHttpManager::win_http_open_request>("WinHttpOpenRequest", 52, 28),
    row<WinHttpManager, winhttp_WinHttpPacJsWorkerMain>("WinHttpPacJsWorkerMain", 53, 8),
    row<WinHttpManager, winhttp_WinHttpProbeConnectivity>("WinHttpProbeConnectivity", 54, 24),
    row<WinHttpManager, winhttp_WinHttpProtocolCompleteUpgrade>("WinHttpProtocolCompleteUpgrade", 55, 8),
    row<WinHttpManager, winhttp_WinHttpProtocolReceive>("WinHttpProtocolReceive", 56, 24),
    row<WinHttpManager, winhttp_WinHttpProtocolSend>("WinHttpProtocolSend", 57, 20),
    row<WinHttpManager, &WinHttpManager::win_http_query_auth_schemes>("WinHttpQueryAuthSchemes", 58, 16),
    row<WinHttpManager, winhttp_WinHttpQueryConnectionGroup>("WinHttpQueryConnectionGroup", 59, 20),
    row<WinHttpManager, &WinHttpManager::win_http_query_data_available>("WinHttpQueryDataAvailable", 60, 8),
    row<WinHttpManager, &WinHttpManager::win_http_query_headers>("WinHttpQueryHeaders", 61, 24),
    row<WinHttpManager, winhttp_WinHttpQueryHeadersEx>("WinHttpQueryHeadersEx", 62, 44),
    row<WinHttpManager, &WinHttpManager::win_http_query_option>("WinHttpQueryOption", 63, 16),
    row<WinHttpManager, &WinHttpManager::win_http_read_data>("WinHttpReadData", 64, 16),
    row<WinHttpManager, winhttp_WinHttpReadDataEx>("WinHttpReadDataEx", 65, 32),
    row<WinHttpManager, winhttp_WinHttpReadProxySettings>("WinHttpReadProxySettings", 66, 28),
    row<WinHttpManager, winhttp_WinHttpReadProxySettingsHvsi>("WinHttpReadProxySettingsHvsi", 67, 32),
    row<WinHttpManager, &WinHttpManager::win_http_receive_response>("WinHttpReceiveResponse", 68, 8),
    row<WinHttpManager, winhttp_WinHttpRefreshProxySettings>("WinHttpRefreshProxySettings", 69, 16),
    row<WinHttpManager, winhttp_WinHttpRegisterProxyChangeNotification>("WinHttpRegisterProxyChangeNotification", 70, 20),
    row<WinHttpManager, winhttp_WinHttpResetAutoProxy>("WinHttpResetAutoProxy", 71, 8),
    row<WinHttpManager, winhttp_WinHttpResolverGetProxyForUrl>("WinHttpResolverGetProxyForUrl", 72, 28),
    row<WinHttpManager, winhttp_WinHttpSaveProxyCredentials>("WinHttpSaveProxyCredentials", 73, 16),
    row<WinHttpManager, &WinHttpManager::win_http_send_request>("WinHttpSendRequest", 74, 28),
    row<WinHttpManager, &WinHttpManager::win_http_set_credentials>("WinHttpSetCredentials", 75, 24),
    row<WinHttpManager, winhttp_WinHttpSetDefaultProxyConfiguration>("WinHttpSetDefaultProxyConfiguration", 76, 4),
    row<WinHttpManager, &WinHttpManager::win_http_set_option>("WinHttpSetOption", 77, 16),
    row<WinHttpManager, winhttp_WinHttpSetProxySettingsPerUser>("WinHttpSetProxySettingsPerUser", 78, 4),
    row<WinHttpManager, winhttp_WinHttpSetSecureLegacyServersAppCompat>("WinHttpSetSecureLegacyServersAppCompat", 79, 0),
    row<WinHttpManager, &WinHttpManager::win_http_set_status_callback>("WinHttpSetStatusCallback", 80, 16),
    row<WinHttpManager, &WinHttpManager::win_http_set_timeouts>("WinHttpSetTimeouts", 81, 20),
    row<WinHttpManager, winhttp_WinHttpTimeFromSystemTime>("WinHttpTimeFromSystemTime", 82, 8),
    row<WinHttpManager, winhttp_WinHttpTimeToSystemTime>("WinHttpTimeToSystemTime", 83, 8),
    row<WinHttpManager, winhttp_WinHttpUnregisterProxyChangeNotification>("WinHttpUnregisterProxyChangeNotification", 84, 4),
    row<WinHttpManager, &WinHttpManager::win_http_websocket_close>("WinHttpWebSocketClose", 85, 16),
    row<WinHttpManager, &WinHttpManager::win_http_websocket_complete_upgrade>("WinHttpWebSocketCompleteUpgrade", 86, 8),
    row<WinHttpManager, &WinHttpManager::win_http_websocket_query_close_status>("WinHttpWebSocketQueryCloseStatus", 87, 20),
    row<WinHttpManager, &WinHttpManager::win_http_websocket_receive>("WinHttpWebSocketReceive", 88, 20),
    row<WinHttpManager, &WinHttpManager::win_http_websocket_send>("WinHttpWebSocketSend", 89, 16),
    row<WinHttpManager, &WinHttpManager::win_http_websocket_shutdown>("WinHttpWebSocketShutdown", 90, 16),
    row<WinHttpManager, &WinHttpManager::win_http_write_data>("WinHttpWriteData", 91, 16),
    row<WinHttpManager, winhttp_WinHttpWriteProxySettings>("WinHttpWriteProxySettings", 92, 12),
};

}  // namespace

/// What the return value of an export means, for the network call recorder.
static networking::NetResult winhttp_result(std::string_view name) {
    using enum networking::NetResult;
    if (name.starts_with("WinHttpFree") || name == "WinHttpSetStatusCallback") return None;
    if (name == "WinHttpWebSocketCompleteUpgrade") return Bool;
    if (name.starts_with("WinHttpWebSocket") || name.starts_with("WinHttpGetProxyForUrlEx") ||
        name.starts_with("WinHttpGetProxyResult") || name == "WinHttpCreateProxyResolver" ||
        name == "WinHttpResetAutoProxy" || name == "WinHttpAddRequestHeadersEx" ||
        name == "WinHttpQueryHeadersEx" || name == "WinHttpReadDataEx") {
        return Status;
    }
    return Bool;
}

DllExports create_winhttp_thunks(WinHttpManager& mgr) {
    DllExports exports;
    exports.entries.reserve(std::size(kWinHttpExports));
    append_rows(exports, kWinHttpExports, mgr);
    networking::record_calls(exports, "winhttp", &winhttp_result);
    return exports;
}

} // namespace vitreo::winapi::winhttp
