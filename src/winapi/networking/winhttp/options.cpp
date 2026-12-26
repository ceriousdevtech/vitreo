// SPDX-License-Identifier: LGPL-2.1-only
/// @file options.cpp
/// @brief winhttp.dll option and timeout exports.
///
/// WinHttpSetOption, WinHttpQueryOption and WinHttpSetTimeouts over the session,
/// connection and request state of WinHttpManager.

#include "winhttp.hpp"
#include "http_bridge.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>

namespace vitreo::winapi::inline winhttp {

#include "http_auth_constants.inc"

// =============================================================================
// Options
// =============================================================================

// WinHTTP option constants
static constexpr u32 WINHTTP_OPTION_CONNECT_TIMEOUT  = http_contract::WINHTTP_OPTION_CONNECT_TIMEOUT;
static constexpr u32 WINHTTP_OPTION_SEND_TIMEOUT     = http_contract::WINHTTP_OPTION_SEND_TIMEOUT;
static constexpr u32 WINHTTP_OPTION_RECEIVE_TIMEOUT  = http_contract::WINHTTP_OPTION_RECEIVE_TIMEOUT;
static constexpr u32 WINHTTP_OPTION_SECURITY_FLAGS   = http_contract::WINHTTP_OPTION_SECURITY_FLAGS;
static constexpr u32 WINHTTP_OPTION_URL              = http_contract::WINHTTP_OPTION_URL;
static constexpr u32 WINHTTP_OPTION_CONTEXT_VALUE    = http_contract::WINHTTP_OPTION_CONTEXT_VALUE;
static constexpr u32 WINHTTP_OPTION_DISABLE_FEATURE  = http_contract::WINHTTP_OPTION_DISABLE_FEATURE;
static constexpr u32 WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET = http_contract::WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET;

static const char* winhttp_option_name(u32 opt) {
    switch (opt) {
    case WINHTTP_OPTION_CONNECT_TIMEOUT: return "CONNECT_TIMEOUT";
    case WINHTTP_OPTION_SEND_TIMEOUT:    return "SEND_TIMEOUT";
    case WINHTTP_OPTION_RECEIVE_TIMEOUT: return "RECEIVE_TIMEOUT";
    case WINHTTP_OPTION_SECURITY_FLAGS:  return "SECURITY_FLAGS";
    case WINHTTP_OPTION_DISABLE_FEATURE: return "DISABLE_FEATURE";
    case WINHTTP_OPTION_URL:             return "URL";
    case WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET:
        return "UPGRADE_TO_WEB_SOCKET";
    default: return nullptr;
    }
}

static int timeout_option_index(u32 option) {
    switch (option) {
    case http_contract::WINHTTP_OPTION_RESOLVE_TIMEOUT:  return 0;
    case http_contract::WINHTTP_OPTION_CONNECT_TIMEOUT:  return 1;
    case http_contract::WINHTTP_OPTION_SEND_TIMEOUT:     return 2;
    case http_contract::WINHTTP_OPTION_RECEIVE_TIMEOUT:  return 3;
    default: return -1;
    }
}

void WinHttpManager::win_http_set_option(Marshaler& m) {
    // BOOL WinHttpSetOption(HINTERNET hInternet, DWORD dwOption,
    //     LPVOID lpBuffer, DWORD dwBufferLength)
    const u32 option = m.arg32(1);
    const u64 raw = m.arg(0);
    const u32 handle = static_cast<u32>(raw);
    const GuestAddr buf_addr = m.arg_ptr(2);
    const u32 buf_len = m.arg32(3);
    auto fail = [&](u32 error) { set_last_error(error); m.set_return(0); };

    std::lock_guard lock(m_mutex);
    // NULL -> INCORRECT_HANDLE_TYPE, unknown -> INVALID_HANDLE
    // (http_winhttp_handles_probe set-option-null / -bogus).
    if (raw == 0) return fail(http_contract::ERROR_WINHTTP_INCORRECT_HANDLE_TYPE);
    Object* object = raw > 0xFFFFFFFFull ? nullptr : live_object(handle);
    if (!object) return fail(error_codes::ERROR_INVALID_HANDLE);

    if (const int index = timeout_option_index(option); index >= 0) {
        // Native timeout_option_probe checks DWORD size before handle kind.
        if (!buf_addr || buf_len == 0) return fail(error_codes::ERROR_INVALID_PARAMETER);
        if (buf_len != sizeof(u32)) return fail(error_codes::ERROR_INSUFFICIENT_BUFFER);
        Timeouts* timeouts = nullptr;
        if (object->kind == Kind::Session) timeouts = &m_sessions.at(handle).timeouts;
        if (object->kind == Kind::Request) timeouts = &m_requests.at(handle).timeouts;
        if (!timeouts) return fail(http_contract::ERROR_WINHTTP_INCORRECT_HANDLE_TYPE);
        const auto value = m.read_u32(buf_addr);
        if (!value.is_ok()) return fail(error_codes::ERROR_INVALID_PARAMETER);
        timeouts->requested[index] = value.value();
        set_last_error(0);
        m.set_return(1);
        return;
    }

    if (option == WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET) {
        if (object->kind != Kind::Request) return fail(http_contract::ERROR_WINHTTP_INCORRECT_HANDLE_TYPE);
        if (buf_addr != 0 || buf_len != 0) return fail(error_codes::ERROR_INVALID_PARAMETER);
        m_requests[handle].websocket_upgrade = true;
        set_last_error(0);
        m.set_return(1);
        return;
    }

    if (option == http_contract::WINHTTP_OPTION_REDIRECT_POLICY ||
        option == http_contract::WINHTTP_OPTION_MAX_HTTP_AUTOMATIC_REDIRECTS ||
        option == WINHTTP_OPTION_DISABLE_FEATURE) {
        // Measured (http_request_probe policy-set-*, max-set-zero,
        // disable-set-*): the redirect policy and limit belong to a session
        // (inherited by requests opened later) or a request, the feature
        // switches to a request only; another handle fails with
        // INCORRECT_HANDLE_TYPE; the DWORD must be exactly 4 bytes (122
        // otherwise); a policy above always fails with 87; unknown
        // DISABLE_FEATURE bits are accepted.
        const bool feature = option == WINHTTP_OPTION_DISABLE_FEATURE;
        if (feature ? object->kind != Kind::Request
                    : (object->kind != Kind::Session && object->kind != Kind::Request))
            return fail(http_contract::ERROR_WINHTTP_INCORRECT_HANDLE_TYPE);
        if (buf_addr == 0) return fail(error_codes::ERROR_INVALID_PARAMETER);
        if (buf_len != 4) return fail(error_codes::ERROR_INSUFFICIENT_BUFFER);
        const u32 value = m.read_u32(buf_addr).value_or(0);
        if (option == http_contract::WINHTTP_OPTION_REDIRECT_POLICY &&
            value > http_contract::WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS)
            return fail(error_codes::ERROR_INVALID_PARAMETER);
        if (feature) {
            if ((value & http_contract::WINHTTP_DISABLE_KEEP_ALIVE) != 0) {
                static std::atomic_flag warned = ATOMIC_FLAG_INIT;
                if (!warned.test_and_set()) std::fprintf(stderr,
                    "[vitreo] UNIMPLEMENTED winhttp!WinHttpSetOption: WINHTTP_DISABLE_KEEP_ALIVE\n");
            }
            m_requests[handle].disabled_features |= value;
        } else if (object->kind == Kind::Session) {
            auto& session = m_sessions[handle];
            (option == http_contract::WINHTTP_OPTION_REDIRECT_POLICY ? session.redirect_policy
                                                                     : session.max_redirects) = value;
        } else {
            auto& request = m_requests[handle];
            (option == http_contract::WINHTTP_OPTION_REDIRECT_POLICY ? request.redirect_policy
                                                                     : request.max_redirects) = value;
        }
        set_last_error(0);
        m.set_return(1);
        return;
    }

    if (option == WINHTTP_OPTION_CONTEXT_VALUE) {
        // DWORD_PTR: a buffer shorter than a pointer fails with 122
        // (measured on x64 with 4 bytes; x86 accepts 4).
        const u32 pointer = m.cpu_is_64bit() ? 8u : 4u;
        if (buf_addr == 0) return fail(error_codes::ERROR_INVALID_PARAMETER);
        if (buf_len < pointer) return fail(error_codes::ERROR_INSUFFICIENT_BUFFER);
        object->context = pointer == 8 ? m.read_u64(buf_addr).value_or(0)
                                       : static_cast<u64>(m.read_u32(buf_addr).value_or(0));
        set_last_error(0);
        m.set_return(1);
        return;
    }

    if (buf_addr && buf_len > 0 && buf_len <= 65536) {
        std::vector<u8> data(buf_len);
        (void)m.memory().read_bytes(buf_addr, data.data(), buf_len);
        m_options[option] = std::move(data);
    }

    const char* name = winhttp_option_name(option);
    if (name) {
        VITREO_TRACE("[winhttp] WinHttpSetOption(%s, %u bytes) -> TRUE\n", name, buf_len);
    } else {
        VITREO_TRACE("[winhttp] WinHttpSetOption(opt=%u, %u bytes) -> TRUE\n", option, buf_len);
    }
    m.set_return(1);
}

void WinHttpManager::win_http_query_option(Marshaler& m) {
    // BOOL WinHttpQueryOption(HINTERNET hInternet, DWORD dwOption,
    //     LPVOID lpBuffer, LPDWORD lpdwBufferLength)
    u32 option = static_cast<u32>(m.arg(1));
    GuestAddr buf_addr = m.arg_ptr(2);
    GuestAddr buf_len_ptr = m.arg_ptr(3);

    // Find data: stored value or default
    const u8* data_ptr = nullptr;
    u32 data_size = 0;
    std::vector<u8> default_buf;

    const u64 raw = m.arg(0);
    const u32 handle = static_cast<u32>(raw);
    std::lock_guard lock(m_mutex);
    if (raw == 0) {
        set_last_error(http_contract::ERROR_WINHTTP_INCORRECT_HANDLE_TYPE);
        m.set_return(0);
        return;
    }
    Object* object = raw > 0xFFFFFFFFull ? nullptr : live_object(handle);
    if (!object) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0);
        return;
    }
    if (option == WINHTTP_OPTION_CONTEXT_VALUE) {
        const u32 pointer = m.cpu_is_64bit() ? 8u : 4u;
        default_buf.resize(pointer);
        std::memcpy(default_buf.data(), &object->context, pointer);
        data_ptr = default_buf.data();
        data_size = pointer;
    } else if (option == WINHTTP_OPTION_URL && object->kind == Kind::Request) {
        // The request URL, with the port only when it is not the scheme
        // default (http_request_probe url-*); after an automatic redirect,
        // the target (wire redirect-* url).
        const std::string url = request_url(m_requests[handle]);
        std::u16string wide;
        for (unsigned char c : url) wide.push_back(c);
        default_buf.resize((wide.size() + 1) * 2, 0);
        std::memcpy(default_buf.data(), wide.data(), wide.size() * 2);
        data_ptr = default_buf.data();
        data_size = static_cast<u32>(default_buf.size());
    }
    if (option == http_contract::WINHTTP_OPTION_REDIRECT_POLICY ||
        option == http_contract::WINHTTP_OPTION_MAX_HTTP_AUTOMATIC_REDIRECTS) {
        // Session or request (measured policy-*-default, max-*-default,
        // policy-connect -> INCORRECT_HANDLE_TYPE).
        u32 value = 0;
        const bool policy = option == http_contract::WINHTTP_OPTION_REDIRECT_POLICY;
        if (object->kind == Kind::Session) {
            const auto& session = m_sessions[handle];
            value = policy ? session.redirect_policy : session.max_redirects;
        } else if (object->kind == Kind::Request) {
            const auto& request = m_requests[handle];
            value = policy ? request.redirect_policy : request.max_redirects;
        } else {
            set_last_error(http_contract::ERROR_WINHTTP_INCORRECT_HANDLE_TYPE);
            m.set_return(0);
            return;
        }
        default_buf.resize(sizeof(value));
        std::memcpy(default_buf.data(), &value, sizeof(value));
        data_ptr = default_buf.data();
        data_size = sizeof(value);
    } else if (option == WINHTTP_OPTION_DISABLE_FEATURE) {
        // Set-only (measured disable-feature-query -> 87).
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    if (const int index = timeout_option_index(option); index >= 0) {
        const Timeouts* timeouts = nullptr;
        if (object->kind == Kind::Request) timeouts = &m_requests.at(handle).timeouts;
        if (object->kind == Kind::Session) timeouts = &m_sessions.at(handle).timeouts;
        if (object->kind == Kind::Connection) {
            const auto session = m_sessions.find(object->parent);
            if (session != m_sessions.end()) timeouts = &session->second.timeouts;
        }
        if (!timeouts) {
            set_last_error(http_contract::ERROR_WINHTTP_INCORRECT_HANDLE_TYPE);
            m.set_return(0);
            return;
        }
        const u32 value = timeouts->requested[index];
        default_buf.resize(sizeof(value));
        std::memcpy(default_buf.data(), &value, sizeof(value));
        data_ptr = default_buf.data();
        data_size = sizeof(value);
    }

    auto it = m_options.find(option);
    if (data_ptr) {
        // Request/session timeout state above takes precedence.
    } else if (it != m_options.end()) {
        data_ptr = it->second.data();
        data_size = static_cast<u32>(it->second.size());
    } else {
        // Provide common defaults
        u32 default_u32 = 0;
        bool has_default = true;
        switch (option) {
        case WINHTTP_OPTION_SECURITY_FLAGS:   default_u32 = 0;     break;
        default:
            has_default = false;
            break;
        }
        if (has_default) {
            default_buf.resize(4);
            std::memcpy(default_buf.data(), &default_u32, 4);
            data_ptr = default_buf.data();
            data_size = 4;
        }
        if (!has_default) {
            const char* name = winhttp_option_name(option);
            if (name) {
                VITREO_TRACE("[winhttp] WinHttpQueryOption(%s) -> FALSE (unknown)\n", name);
            } else {
                VITREO_TRACE("[winhttp] WinHttpQueryOption(opt=%u) -> FALSE (unknown)\n", option);
            }
            m.set_return(0);
            return;
        }
    }

    // If lpBuffer is null, return required size
    if (!buf_addr) {
        if (buf_len_ptr) (void)m.write_u32(buf_len_ptr, data_size);
        set_last_error(error_codes::ERROR_INSUFFICIENT_BUFFER);
        VITREO_TRACE("[winhttp] WinHttpQueryOption(opt=%u) -> FALSE (need %u bytes)\n", option, data_size);
        m.set_return(0);
        return;
    }

    // Check buffer size
    u32 caller_size = buf_len_ptr ? m.read_u32(buf_len_ptr).value_or(0) : 0;
    if (caller_size < data_size) {
        if (buf_len_ptr) (void)m.write_u32(buf_len_ptr, data_size);
        set_last_error(error_codes::ERROR_INSUFFICIENT_BUFFER);
        VITREO_TRACE("[winhttp] WinHttpQueryOption(opt=%u) -> FALSE (buf %u < %u)\n", option, caller_size, data_size);
        m.set_return(0);
        return;
    }

    // Write data to guest. A string option reports its length without the
    // terminator.
    (void)m.memory().write_bytes(buf_addr, data_ptr, data_size);
    if (buf_len_ptr)
        (void)m.write_u32(buf_len_ptr, option == WINHTTP_OPTION_URL ? data_size - 2 : data_size);
    set_last_error(0);

    const char* name = winhttp_option_name(option);
    if (name) {
        VITREO_TRACE("[winhttp] WinHttpQueryOption(%s, %u bytes) -> TRUE\n", name, data_size);
    } else {
        VITREO_TRACE("[winhttp] WinHttpQueryOption(opt=%u, %u bytes) -> TRUE\n", option, data_size);
    }
    m.set_return(1);
}

void WinHttpManager::win_http_set_timeouts(Marshaler& m) {
    // BOOL WinHttpSetTimeouts(HINTERNET hInternet, int nResolveTimeout,
    //     int nConnectTimeout, int nSendTimeout, int nReceiveTimeout)
    const u64 handle = m.arg(0);
    std::lock_guard lock(m_mutex);
    Object* object = handle > UINT32_MAX ? nullptr : live_object(static_cast<u32>(handle));
    if (!object) {
        // NULL -> INCORRECT_HANDLE_TYPE (probe timeouts-null), unknown ->
        // INVALID_HANDLE (timeouts-bogus).
        set_last_error(handle == 0 ? http_contract::ERROR_WINHTTP_INCORRECT_HANDLE_TYPE
                                   : error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0);
        return;
    }
    auto session = m_sessions.find(static_cast<u32>(handle));
    auto request = m_requests.find(static_cast<u32>(handle));
    if (session == m_sessions.end() && request == m_requests.end()) {
        set_last_error(http_contract::ERROR_WINHTTP_INCORRECT_HANDLE_TYPE);
        m.set_return(0);
        return;
    }
    int values[4];
    for (unsigned index = 0; index < 4; ++index) {
        values[index] = static_cast<i32>(m.arg(index + 1));
        if (values[index] < -1) {
            set_last_error(error_codes::ERROR_INVALID_PARAMETER);
            m.set_return(0);
            return;
        }
    }
    Timeouts& timeouts = request != m_requests.end() ? request->second.timeouts : session->second.timeouts;
    for (unsigned index = 0; index < 4; ++index)
        timeouts.requested[index] = static_cast<u32>(values[index]);
    set_last_error(0);
    m.set_return(1);
}

} // namespace vitreo::winapi::winhttp
