// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file wininet.hpp
/// @brief wininet.dll -- WinINet API with the HTTP/1.1 transport (HttpStream)

#include <vitreo/common.hpp>
#include "winapi/core/thunk_registry.hpp"
#include "winapi/networking/winhttp/http_bridge.hpp"
#include "winapi/networking/winhttp/url_components.hpp"
#include "winapi/system/shlwapi/shlwapi_url_core.hpp"

#include <functional>
#include <memory>
#include <mutex>
#include <string_view>
#include <utility>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>
#include "winapi/fwd.hpp"

namespace vitreo::winapi::inline wininet {

class WinInetManager {
public:
    WinInetManager() = default;
    ~WinInetManager() = default;
    WinInetManager(const WinInetManager&) = delete;
    WinInetManager& operator=(const WinInetManager&) = delete;

    // Session / connection lifecycle
    void internet_open_a(Marshaler& m);
    void internet_open_w(Marshaler& m);
    void internet_connect_a(Marshaler& m);
    void internet_connect_w(Marshaler& m);
    void internet_close_handle(Marshaler& m);

    // HTTP request / response
    void http_open_request_a(Marshaler& m);
    void http_open_request_w(Marshaler& m);
    void http_send_request_a(Marshaler& m);
    void http_send_request_w(Marshaler& m);
    void http_send_request_ex_a(Marshaler& m);
    void http_end_request_a(Marshaler& m);
    void internet_error_dlg(Marshaler& m);
    void http_query_info_a(Marshaler& m);
    void http_query_info_w(Marshaler& m);
    void http_add_request_headers_a(Marshaler& m);
    void http_add_request_headers_w(Marshaler& m);

    // Reading / writing
    void internet_read_file(Marshaler& m);
    void internet_read_file_ex_a(Marshaler& m);
    void internet_write_file(Marshaler& m);
    void internet_query_data_available(Marshaler& m);

    // Options
    void internet_set_option_a(Marshaler& m);
    void internet_set_option_w(Marshaler& m);
    void internet_query_option_a(Marshaler& m);
    void internet_query_option_w(Marshaler& m);

    // URL helpers
    void internet_crack_url_a(Marshaler& m);
    void internet_crack_url_w(Marshaler& m);
    void internet_canonicalize_url_a(Marshaler& m);
    void internet_canonicalize_url_w(Marshaler& m);

    // Status / callback
    void internet_set_status_callback(Marshaler& m);
    void internet_set_cookie_w(Marshaler& m);
    void internet_get_connected_state(Marshaler& m);
    void internet_get_connected_state_ex_a(Marshaler& m);
    void internet_get_connected_state_ex_w(Marshaler& m);
    void internet_check_connection_a(Marshaler& m);
    void internet_attempt_connect(Marshaler& m);

    // Open URL
    void internet_open_url_a(Marshaler& m);
    void internet_open_url_w(Marshaler& m);

    // FTP (stubs)
    void ftp_open_file_a(Marshaler& m);

    // Error
    void internet_get_last_response_info_a(Marshaler& m);
    void internet_get_last_response_info_w(Marshaler& m);
    void internet_set_file_pointer(Marshaler& m);

    /// Process-heap (GlobalAlloc GMEM_FIXED) allocations the guest may keep.
    void set_guest_allocator(urlcrack::ScratchAlloc alloc) { m_guest_alloc = std::move(alloc); }

    /// Calls the guest INTERNET_STATUS_CALLBACK (WINAPI: hInternet,
    /// dwContext, dwInternetStatus, lpvStatusInformation, dwLength).
    using GuestCall = std::function<u64(GuestAddr, const u64*, usize, bool)>;
    void set_guest_call(GuestCall call) { m_guest_call = std::move(call); }

    /// The per-handle timeout options (INTERNET_OPTION_CONNECT_TIMEOUT 2,
    /// _CONNECT_RETRIES 3, _SEND_TIMEOUT 5, _RECEIVE_TIMEOUT 6,
    /// _DATA_SEND_TIMEOUT 7, _DATA_RECEIVE_TIMEOUT 8). Defaults measured
    /// (wininet_canon_status_probe "null-default" / "session-default").
    struct Timeouts {
        u32 connect = 60000;
        u32 retries = 5;
        u32 send = 30000;
        u32 receive = 30000;
        u32 data_send = 30000;
        u32 data_receive = 30000;
        /// The slot for @p option, or nullptr when it is not one of these.
        [[nodiscard]] u32* slot(u32 option);
    };

private:
    urlcrack::ScratchAlloc m_guest_alloc;
    GuestCall m_guest_call;

    /// One status notification, raised after m_mutex is released.
    struct Notification {
        u32 hinternet = 0;
        GuestAddr callback = 0;
        u64 context = 0;
        u32 status = 0;
        std::vector<u8> info;  ///< empty: lpvStatusInformation NULL, length 0
    };
    /// Caller holds m_mutex. The callback @p handle notifies through, or 0
    /// when none (or INTERNET_INVALID_STATUS_CALLBACK) is set.
    [[nodiscard]] GuestAddr callable_callback(u32 handle, bool is64) const;
    /// Caller holds m_mutex. Queue @p status for @p handle (its callback and
    /// context) when it has a callback and a non-zero context.
    void queue_request_status(std::vector<Notification>& out, u32 handle, u32 status,
                              std::vector<u8> info, bool is64) const;
    /// Caller holds m_mutex. @p child (created from @p parent) inherits the
    /// parent's callback; HANDLE_CREATED is queued for a non-zero context.
    void created_status(std::vector<Notification>& out, u32 parent, u32 child, u64 context, bool is64);
    /// Raise @p pending on the calling thread (m_mutex not held).
    void deliver(Marshaler& m, std::vector<Notification>& pending);
    /// SENDING_REQUEST / REQUEST_SENT for the transport just started on
    /// @p handle (m_mutex not held).
    void raise_send_status(Marshaler& m, u32 handle);
    /// Caller holds m_mutex. The timeouts in effect for @p handle (the
    /// process defaults for 0 or an unknown handle).
    [[nodiscard]] Timeouts& timeouts_for(u32 handle);
    Timeouts m_default_timeouts;
    u32 m_next_handle = 0xB0010000;

    u32 alloc_handle() { return m_next_handle++; }
    bool is_known_handle(u32 handle) const;
    bool read_response(Marshaler& m, u32 handle, GuestAddr buffer,
                       u32 capacity, u32& bytes_read);
    std::string cookie_header_for_url(std::string_view url) const;
    void attach_cookies(std::vector<std::pair<std::string, std::string>>& headers,
                        std::string_view url) const;
    /// Start the transport for @p handle and wait for the response headers
    /// (HttpSendRequest / HttpEndRequest). Returns the WinINet error or 0.
    u32 send_request(Marshaler& m, u32 handle, const std::string& extra_headers, bool wide,
                     const std::vector<u8>& body, u64 streamed_total, bool wait);
    struct RequestInfo;
    /// Build the request's wire header list and start its transport. Caller
    /// holds m_mutex. Returns the WinINet error or 0.
    u32 start_transport(u32 handle, RequestInfo& ri, const std::vector<u8>& body, u64 streamed_total);
    /// Wait for the response head, following automatic redirects.
    u32 wait_response(Marshaler& m, u32 handle);
    void http_query_info(Marshaler& m, bool wide);
    void http_add_request_headers(Marshaler& m, bool wide);
    void http_send_request(Marshaler& m, bool wide);
    void internet_open_url(Marshaler& m, bool wide);
    std::string request_url(u32 handle) const;
    std::string agent_for(u32 handle) const;

    /// Guards every map below; never held across a transport wait.
    mutable std::mutex m_mutex;

    struct SessionInfo {
        std::string agent;  ///< lpszAgent: the User-Agent request header
        Timeouts timeouts;  ///< the process defaults when it was opened
    };
    std::unordered_map<u32, SessionInfo> m_sessions;
    std::unordered_map<u32, GuestAddr> m_status_callbacks;
    std::unordered_map<std::string,
                       std::unordered_map<std::string, std::string>> m_cookies;

    // Connection state: handle → {server, port}
    struct ConnInfo {
        std::string server;
        u16 port = 80;   ///< resolved at InternetConnect (0 -> service default)
        u32 session_handle = 0;
        u64 context = 0;    ///< dwContext
        Timeouts timeouts;  ///< the session's when it was created
    };
    std::unordered_map<u32, ConnInfo> m_connections;

    struct RequestInfo {
        u32 conn_handle = 0;
        std::string method;
        std::string path;
        std::string url;  ///< full URL for InternetOpenUrl requests
        u32 session = 0;  ///< owning session of an InternetOpenUrl request
        /// InternetOpenUrl's internal connection handle: the hInternet of its
        /// INTERNET_STATUS_HANDLE_CREATED (never returned to the caller).
        u32 internal_connect = 0;
        Timeouts timeouts;  ///< the parent's when it was created
        u64 sent_bytes = 0; ///< request head + initial body on the wire
        std::vector<std::pair<std::string, std::string>> headers;
        u32 flags = 0;
        u64 context = 0;

        // After send
        bool sent = false;
        int  status_code = 0;
        http_wire::ResponseHead response;  ///< final response head, as received
        std::string sent_line;             ///< request line of the request on the wire
        std::vector<std::pair<std::string, std::string>> sent_headers;  ///< its header lines
        u32 redirects = 0;                 ///< automatic redirects followed so far
        bool redirected = false;           ///< the current request follows a redirect
        u64 total_length = 0;   ///< HttpSendRequestEx dwBufferTotal
        u64 written = 0;

        /// Streaming body; InternetReadFile drains it incrementally.
        std::shared_ptr<HttpStream> stream;
    };
    std::unordered_map<u32, RequestInfo> m_requests;
};

namespace wininet_url {
/// InternetCanonicalizeUrlW's conversion of @p url under the ICU_* @p flags.
[[nodiscard]] shlwapi_url::Result canonicalize(const std::u16string& url, u32 flags);
} // namespace wininet_url

/// Create wininet.dll export thunks
DllExports create_wininet_thunks(WinInetManager& mgr);

} // namespace vitreo::winapi::wininet
