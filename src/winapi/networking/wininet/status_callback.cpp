// SPDX-License-Identifier: LGPL-2.1-only
/// @file status_callback.cpp
/// @brief wininet.dll InternetSetStatusCallback(A/W) and the
///        INTERNET_STATUS_* notifications of synchronous operations.
///
/// Contract: Learn "InternetSetStatusCallback" / "INTERNET_STATUS_CALLBACK"
/// and tools/oracle_probe/wininet_canon_status_probe.c, measured in
/// tests/oracle_data/wininet_canon_status_probe{32,64}.expected:
///  - a bad or closed handle returns INTERNET_INVALID_STATUS_CALLBACK with
///    ERROR_INVALID_HANDLE; a NULL handle with ERROR_INTERNET_INCORRECT_HANDLE_TYPE;
///  - success returns the previous callback (NULL at first) with last error 0;
///    INTERNET_INVALID_STATUS_CALLBACK can be stored and is returned later;
///  - a handle created from one with a callback inherits it;
///  - notifications go to the handle's callback only when its dwContext is
///    non-zero; HANDLE_CREATED goes to the parent (an InternetOpenUrl
///    request's internal connection) with the new handle's context and
///    lpvStatusInformation holding the new handle (pointer-sized length);
///    HANDLE_CLOSING carries the closing handle the same way; REQUEST_SENT
///    is a DWORD byte count; REDIRECT is the new URL as an ANSI string with
///    its terminator, for the A and W callbacks alike.

#include "wininet.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"

#include <cstdio>
#include <mutex>

namespace vitreo::winapi::inline wininet {

#include "winapi/networking/winhttp/http_auth_constants.inc"

namespace {

constexpr u32 INTERNET_STATUS_SENDING_REQUEST = 30;
constexpr u32 INTERNET_STATUS_REQUEST_SENT = 31;

/// The notifications of a synchronous request Vitreo's transport does not
/// surface (its socket phases run inside HttpStream): reported once.
void report_unraised_once() {
    static std::once_flag once;
    std::call_once(once, [] {
        std::fprintf(stderr,
                     "[vitreo] UNIMPLEMENTED wininet!InternetSetStatusCallback: "
                     "INTERNET_STATUS_DETECTING_PROXY, RESOLVING_NAME, NAME_RESOLVED, "
                     "CONNECTING_TO_SERVER, CONNECTED_TO_SERVER, RESPONSE_RECEIVED, "
                     "CLOSING_CONNECTION and CONNECTION_CLOSED are not raised\n");
    });
}

std::vector<u8> pointer_bytes(u64 value, bool is64) {
    std::vector<u8> out(is64 ? 8u : 4u);
    for (usize i = 0; i < out.size(); ++i) out[i] = static_cast<u8>(value >> (8 * i));
    return out;
}

} // namespace

u32* WinInetManager::Timeouts::slot(u32 option) {
    switch (option) {
    case 2: return &connect;       // INTERNET_OPTION_CONNECT_TIMEOUT
    case 3: return &retries;       // INTERNET_OPTION_CONNECT_RETRIES
    case 5: return &send;          // INTERNET_OPTION_SEND_TIMEOUT
    case 6: return &receive;       // INTERNET_OPTION_RECEIVE_TIMEOUT
    case 7: return &data_send;     // INTERNET_OPTION_DATA_SEND_TIMEOUT
    case 8: return &data_receive;  // INTERNET_OPTION_DATA_RECEIVE_TIMEOUT
    default: return nullptr;
    }
}

// Caller holds m_mutex.
WinInetManager::Timeouts& WinInetManager::timeouts_for(u32 handle) {
    if (auto s = m_sessions.find(handle); s != m_sessions.end()) return s->second.timeouts;
    if (auto c = m_connections.find(handle); c != m_connections.end()) return c->second.timeouts;
    if (auto r = m_requests.find(handle); r != m_requests.end()) return r->second.timeouts;
    return m_default_timeouts;
}

// Caller holds m_mutex.
GuestAddr WinInetManager::callable_callback(u32 handle, bool is64) const {
    const auto it = m_status_callbacks.find(handle);
    if (it == m_status_callbacks.end() || it->second == 0) return 0;
    const GuestAddr invalid = is64 ? ~GuestAddr{0} : GuestAddr{0xFFFFFFFFu};
    return it->second == invalid ? 0 : it->second;
}

// Caller holds m_mutex.
void WinInetManager::queue_request_status(std::vector<Notification>& out, u32 handle, u32 status,
                                          std::vector<u8> info, bool is64) const {
    const auto r = m_requests.find(handle);
    if (r == m_requests.end() || r->second.context == 0) return;
    const GuestAddr callback = callable_callback(handle, is64);
    if (callback == 0) return;
    out.push_back(Notification{handle, callback, r->second.context, status, std::move(info)});
}

// Caller holds m_mutex.
void WinInetManager::created_status(std::vector<Notification>& out, u32 parent, u32 child, u64 context,
                                    bool is64) {
    const auto it = m_status_callbacks.find(parent);
    if (it != m_status_callbacks.end()) m_status_callbacks[child] = it->second;
    if (context == 0) return;
    const GuestAddr callback = callable_callback(parent, is64);
    if (callback == 0) return;
    out.push_back(Notification{parent, callback, context, 60 /*INTERNET_STATUS_HANDLE_CREATED*/,
                               pointer_bytes(child, is64)});
}

void WinInetManager::deliver(Marshaler& m, std::vector<Notification>& pending) {
    if (pending.empty()) return;
    if (!m_guest_call || !m_guest_alloc) {
        pending.clear();
        return;
    }
    const bool is64 = m.cpu_is_64bit();
    // lpvStatusInformation lives in a per-thread guest block: callbacks run
    // on the calling thread and the data is only valid during the call.
    thread_local GuestAddr t_block = 0;
    thread_local u64 t_size = 0;
    for (auto& n : pending) {
        GuestAddr info = 0;
        if (!n.info.empty()) {
            if (t_size < n.info.size()) {
                const u64 want = std::max<u64>(256, n.info.size());
                t_block = m_guest_alloc(want);
                t_size = t_block == 0 ? 0 : want;
            }
            if (t_block == 0) continue;
            (void)m.memory().write_bytes(t_block, n.info.data(), n.info.size());
            info = t_block;
        }
        const u64 args[5] = {n.hinternet, is64 ? n.context : (n.context & 0xFFFFFFFFu), n.status, info,
                             static_cast<u64>(n.info.size())};
        (void)m_guest_call(n.callback, args, 5, is64);
    }
    pending.clear();
}

void WinInetManager::raise_send_status(Marshaler& m, u32 handle) {
    const bool is64 = m.cpu_is_64bit();
    std::vector<Notification> pending;
    std::shared_ptr<HttpStream> stream;
    u64 sent = 0;
    {
        std::lock_guard lock(m_mutex);
        auto r = m_requests.find(handle);
        if (r == m_requests.end() || !r->second.stream) return;
        stream = r->second.stream;
        sent = r->second.sent_bytes;
        queue_request_status(pending, handle, INTERNET_STATUS_SENDING_REQUEST, {}, is64);
    }
    if (pending.empty()) return;
    report_unraised_once();
    deliver(m, pending);
    if (!stream->wait_sent()) return;
    std::vector<u8> count(4);
    const u32 bytes = static_cast<u32>(std::min<u64>(sent, 0xFFFFFFFFu));
    for (usize i = 0; i < 4; ++i) count[i] = static_cast<u8>(bytes >> (8 * i));
    {
        std::lock_guard lock(m_mutex);
        queue_request_status(pending, handle, INTERNET_STATUS_REQUEST_SENT, std::move(count), is64);
    }
    deliver(m, pending);
}

void WinInetManager::internet_set_status_callback(Marshaler& m) {
    // INTERNET_STATUS_CALLBACK InternetSetStatusCallback(HINTERNET hInternet,
    //     INTERNET_STATUS_CALLBACK lpfnInternetCallback)
    const u64 raw = m.arg(0);
    const GuestAddr callback = m.arg_ptr(1);
    const u64 invalid = m.cpu_is_64bit() ? ~0ull : 0xFFFFFFFFull;
    std::lock_guard lock(m_mutex);
    const u32 handle = static_cast<u32>(raw);
    if (raw == 0 || raw > 0xFFFFFFFFull || !is_known_handle(handle)) {
        set_last_error(raw == 0 ? http_contract::ERROR_INTERNET_INCORRECT_HANDLE_TYPE
                                : error_codes::ERROR_INVALID_HANDLE);
        m.set_return(invalid);
        return;
    }
    const auto it = m_status_callbacks.find(handle);
    const GuestAddr previous = it == m_status_callbacks.end() ? 0 : it->second;
    if (callback == 0) m_status_callbacks.erase(handle);
    else m_status_callbacks[handle] = callback;
    VITREO_TRACE("[wininet] InternetSetStatusCallback(0x%x, 0x%llx) -> 0x%llx\n", handle,
                 static_cast<unsigned long long>(callback), static_cast<unsigned long long>(previous));
    set_last_error(0);
    m.set_return(previous);
}

} // namespace vitreo::winapi::wininet
