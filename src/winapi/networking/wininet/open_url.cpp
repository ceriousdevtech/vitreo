// SPDX-License-Identifier: LGPL-2.1-only
/// @file open_url.cpp
/// @brief wininet.dll InternetOpenUrlA/W.
///
/// Opens a request for a full URL in one call; the response body is streamed
/// and drained by InternetReadFile.

#include "wininet.hpp"
#include "winapi/networking/winhttp/http_bridge.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"

#include <algorithm>
#include <cctype>

namespace vitreo::winapi::inline wininet {

// =============================================================================
// Open URL
// =============================================================================

void WinInetManager::internet_open_url(Marshaler& m, bool wide) {
    // HINTERNET InternetOpenUrl(HINTERNET hInternet, LPCxSTR lpszUrl,
    //     LPCxSTR lpszHeaders, DWORD dwHeadersLength, DWORD dwFlags,
    //     DWORD_PTR dwContext)
    // The response body is streamed: InternetReadFile drains it.
    const u32 session = static_cast<u32>(m.arg(0));
    const GuestAddr url_addr = m.arg_ptr(1);
    if (!url_addr) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    const std::string url = (wide ? m.read_wide_string(url_addr) : m.read_ansi_string(url_addr)).value_or("");
    const GuestAddr headers_addr = m.arg_ptr(2);
    const u32 headers_len = m.arg32(3);
    std::string block;
    if (headers_addr && headers_len)
        block = (headers_len == 0xFFFFFFFFu
                     ? (wide ? m.read_wide_string(headers_addr) : m.read_ansi_string(headers_addr))
                     : (wide ? m.read_wide_string(headers_addr, headers_len)
                             : m.read_ansi_string(headers_addr, headers_len))).value_or("");
    u32 handle = 0;
    std::vector<Notification> pending;
    {
        std::lock_guard lock(m_mutex);
        if (!m_sessions.contains(session)) {
            set_last_error(error_codes::ERROR_INVALID_HANDLE);
            m.set_return(0);
            return;
        }
        handle = alloc_handle();
        RequestInfo ri;
        ri.method = "GET";
        ri.url = url;
        ri.flags = m.arg32(4);
        ri.context = m.arg(5);
        ri.session = session;
        ri.timeouts = m_sessions[session].timeouts;
        // HANDLE_CREATED comes from InternetOpenUrl's internal connection
        // handle, not the session (wininet_canon_status_probe seq openurl).
        ri.internal_connect = alloc_handle();
        created_status(pending, session, handle, ri.context, m.cpu_is_64bit());
        for (auto& n : pending) n.hinternet = ri.internal_connect;
        m_requests[handle] = std::move(ri);
    }
    deliver(m, pending);
    const u32 error = send_request(m, handle, block, wide, {}, 0, true);
    if (error != 0) {
        std::lock_guard lock(m_mutex);
        m_requests.erase(handle);
        m_status_callbacks.erase(handle);
        set_last_error(error);
        m.set_return(0);
        return;
    }
    set_last_error(0);  // measured: open-url err=0
    m.set_return(handle);
}

void WinInetManager::internet_open_url_a(Marshaler& m) { internet_open_url(m, false); }
void WinInetManager::internet_open_url_w(Marshaler& m) { internet_open_url(m, true); }

} // namespace vitreo::winapi::wininet
