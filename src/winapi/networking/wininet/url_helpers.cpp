// SPDX-License-Identifier: LGPL-2.1-only
/// @file url_helpers.cpp
/// @brief wininet.dll URL helpers.
///
/// InternetCrackUrlA/W and InternetCanonicalizeUrlA/W.

#include "wininet.hpp"
#include "winapi/networking/winhttp/http_bridge.hpp"
#include "winapi/networking/winhttp/url_components.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/core/guest_text.hpp"
#include "winapi/system/shlwapi/shlwapi_url_core.hpp"

#include <algorithm>
#include <cctype>

namespace vitreo::winapi::inline wininet {

#include "winapi/networking/winhttp/http_auth_constants.inc"

// =============================================================================
// URL Helpers
// =============================================================================

void WinInetManager::internet_crack_url_a(Marshaler& m) {
    // BOOL InternetCrackUrlA(LPCSTR lpszUrl, DWORD dwUrlLength, DWORD dwFlags,
    //                        LPURL_COMPONENTSA lpUrlComponents)
    m.set_return(urlcrack::crack(m, urlcrack::Api::WinInetA, m.arg_ptr(0), m.arg32(1),
                                 m.arg32(2), m.arg_ptr(3), m_guest_alloc));
}

void WinInetManager::internet_crack_url_w(Marshaler& m) {
    // BOOL InternetCrackUrlW(LPCWSTR lpszUrl, DWORD dwUrlLength, DWORD dwFlags,
    //                        LPURL_COMPONENTSW lpUrlComponents)
    m.set_return(urlcrack::crack(m, urlcrack::Api::WinInetW, m.arg_ptr(0), m.arg32(1),
                                 m.arg32(2), m.arg_ptr(3), m_guest_alloc));
}

// InternetCanonicalizeUrlA/W (Learn; wininet_canon_status_probe canonA/W and
// size*/null* rows): the result is shlwapi's UrlCanonicalize with the ICU_*
// bits passed through, ICU_NO_ENCODE inverted into URL_ESCAPE_UNSAFE, and
// URL_WININET_COMPATIBILITY (file: URLs become "file://C:\\path"); every
// probed URL and flag matched that. A NULL argument or *lpdwBufferLength 0
// is ERROR_INVALID_PARAMETER with the length untouched; a short buffer is
// ERROR_INSUFFICIENT_BUFFER with the length set to the characters needed
// including the terminator and the buffer untouched; success writes the
// string and its terminator and sets the length without it. The ANSI form
// converts through the ANSI code page.
shlwapi_url::Result wininet_url::canonicalize(const std::u16string& url, u32 flags) {
    return shlwapi_url::canonicalize(
        url, (flags ^ shlwapi_url::URL_ESCAPE_UNSAFE) | shlwapi_url::URL_WININET_COMPATIBILITY);
}

namespace {

void canonicalize_url(Marshaler& m, bool wide) {
    // BOOL InternetCanonicalizeUrl(LPCxSTR lpszUrl, LPxSTR lpszBuffer,
    //     LPDWORD lpdwBufferLength, DWORD dwFlags)
    const GuestAddr url_addr = m.arg_ptr(0);
    const GuestAddr buf_addr = m.arg_ptr(1);
    const GuestAddr len_ptr = m.arg_ptr(2);
    const u32 flags = m.arg32(3);
    const auto fail = [&](u32 error) {
        set_last_error(error);
        m.set_return(0);
    };
    if (url_addr == 0 || buf_addr == 0 || len_ptr == 0) return fail(error_codes::ERROR_INVALID_PARAMETER);
    const auto capacity = m.read_u32(len_ptr);
    if (capacity.is_err()) return fail(error_codes::ERROR_INVALID_PARAMETER);
    if (capacity.value() == 0) return fail(error_codes::ERROR_INVALID_PARAMETER);

    std::u16string url;
    if (wide) {
        auto text = guest_text::read_u16z(m.memory(), url_addr, 0x7FFFFFFF, guest_text::OnFault::Fail,
                                          guest_text::OnCap::Fail);
        if (!text) return fail(error_codes::ERROR_INVALID_PARAMETER);
        url = std::move(*text);
    } else {
        auto text = m.read_ansi_string(url_addr);
        if (text.is_err()) return fail(error_codes::ERROR_INVALID_PARAMETER);
        url = shlwapi_url::from_ansi(text.value());
    }
    const auto result = wininet_url::canonicalize(url, flags);
    if (result.hr != shlwapi_url::kSOk && result.hr != shlwapi_url::kSFalse) {
        // Not reached by any probed input; a Win32-facility HRESULT carries
        // its error, anything else is reported as an invalid URL.
        const bool win32 = ((result.hr >> 16) & 0x1FFFu) == 7u;
        return fail(win32 ? (result.hr & 0xFFFFu) : http_contract::ERROR_INTERNET_INVALID_URL);
    }
    if (wide) {
        const u32 needed = static_cast<u32>(result.text.size() + 1);
        if (capacity.value() < needed) {
            (void)m.write_u32(len_ptr, needed);
            return fail(error_codes::ERROR_INSUFFICIENT_BUFFER);
        }
        for (usize i = 0; i < result.text.size(); ++i)
            (void)m.write_u16(buf_addr + static_cast<GuestAddr>(i * 2), result.text[i]);
        (void)m.write_u16(buf_addr + static_cast<GuestAddr>(result.text.size() * 2), 0);
        (void)m.write_u32(len_ptr, needed - 1);
    } else {
        const std::string bytes = shlwapi_url::to_ansi(result.text);
        const u32 needed = static_cast<u32>(bytes.size() + 1);
        if (capacity.value() < needed) {
            (void)m.write_u32(len_ptr, needed);
            return fail(error_codes::ERROR_INSUFFICIENT_BUFFER);
        }
        (void)m.memory().write_bytes(buf_addr, reinterpret_cast<const u8*>(bytes.data()), bytes.size());
        (void)m.write_u8(buf_addr + static_cast<GuestAddr>(bytes.size()), 0);
        (void)m.write_u32(len_ptr, needed - 1);
    }
    m.set_return(1);
}

} // namespace

void WinInetManager::internet_canonicalize_url_a(Marshaler& m) { canonicalize_url(m, false); }
void WinInetManager::internet_canonicalize_url_w(Marshaler& m) { canonicalize_url(m, true); }

} // namespace vitreo::winapi::wininet
