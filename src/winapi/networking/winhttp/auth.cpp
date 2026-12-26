// SPDX-License-Identifier: LGPL-2.1-only
/// @file auth.cpp
/// @brief WinHTTP authentication: WinHttpSetCredentials and
///        WinHttpQueryAuthSchemes.
///
/// Contract: Microsoft Learn (WinHttpSetCredentials, WinHttpQueryAuthSchemes,
/// "Authentication in WinHTTP") and the Windows 11 measurements in
/// tools/oracle_probe/winhttp_auth_schemes_probe{64,32}.expected and
/// http_options_contract{64,32}.expected (x86 = x64 in every case).
///
/// QueryAuthSchemes reads the challenges of the response the request last
/// received: a 401's WWW-Authenticate fields, every challenge of each field
/// (RFC 9110 11.6.1, a comma list whose auth-params and quoted strings do
/// not start a challenge), in wire order. Basic, NTLM, Digest and Negotiate
/// are recognised case-insensitively; others (Bearer, Kerberos, Passport1.4)
/// are skipped. A 407 names a proxy, and a request sent directly (every
/// Vitreo request) answers it like any other status: ERROR_INVALID_OPERATION.
///
/// SetCredentials stores one credential per target, replacing the previous
/// one, for the next send only. On that send a Basic credential becomes the
/// Authorization header; a Digest one adds nothing (measured: Windows 11
/// sends no Digest response for MD5, MD5-sess, SHA-256, auth-int or no-qop
/// challenges); NTLM, Negotiate and Passport need their SSP handshakes,
/// which Vitreo does not have, so that send fails loudly.

#include "winhttp.hpp"
#include <vitreo/case_fold.hpp>
#include "http_headers.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"

#include <atomic>
#include <cstdio>
#include <string>
#include <string_view>

namespace vitreo::winapi::inline winhttp {

#include "http_auth_constants.inc"

namespace {

constexpr u32 kErrorInvalidOperation = 4317;  // winerror.h ERROR_INVALID_OPERATION

bool is_tchar(char c) {
    // RFC 9110 5.6.2 tchar.
    if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')) return true;
    return std::string_view("!#$%&'*+-.^_`|~").find(c) != std::string_view::npos;
}

u32 scheme_bit(std::string_view name) {
    struct Entry { std::string_view name; u32 bit; };
    static constexpr Entry kSchemes[] = {
        {"Basic", http_contract::WINHTTP_AUTH_SCHEME_BASIC},
        {"NTLM", http_contract::WINHTTP_AUTH_SCHEME_NTLM},
        {"Digest", http_contract::WINHTTP_AUTH_SCHEME_DIGEST},
        {"Negotiate", http_contract::WINHTTP_AUTH_SCHEME_NEGOTIATE},
    };
    for (const auto& entry : kSchemes)
        if (ascii_iequals(name, entry.name)) return entry.bit;
    return 0;
}

} // namespace

/// The schemes of every challenge in @p value, in order (RFC 9110 11.6.1):
/// list elements are split at commas outside quoted strings; an element
/// whose leading token is followed by '=' continues the current challenge
/// (an auth-param), any other element starts a challenge named by its token.
std::vector<std::string> auth_challenge_schemes(std::string_view value) {
    std::vector<std::string> schemes;
    std::size_t i = 0;
    while (i <= value.size()) {
        // One list element: up to the next comma outside a quoted string.
        std::size_t end = i;
        bool quoted = false;
        while (end < value.size()) {
            const char c = value[end];
            if (quoted) {
                if (c == '\\' && end + 1 < value.size()) ++end;
                else if (c == '"') quoted = false;
            } else if (c == '"') {
                quoted = true;
            } else if (c == ',') {
                break;
            }
            ++end;
        }
        std::string_view element = value.substr(i, end - i);
        while (!element.empty() && (element.front() == ' ' || element.front() == '\t')) element.remove_prefix(1);
        std::size_t token = 0;
        while (token < element.size() && is_tchar(element[token])) ++token;
        if (token != 0) {
            std::size_t next = token;
            while (next < element.size() && (element[next] == ' ' || element[next] == '\t')) ++next;
            const bool auth_param = next < element.size() && element[next] == '=';
            if (!auth_param) schemes.emplace_back(element.substr(0, token));
        }
        if (end >= value.size()) break;
        i = end + 1;
    }
    return schemes;
}

void WinHttpManager::win_http_query_auth_schemes(Marshaler& m) {
    // BOOL WinHttpQueryAuthSchemes(HINTERNET hRequest, LPDWORD
    //     lpdwSupportedSchemes, LPDWORD lpdwFirstScheme, LPDWORD pdwAuthTarget)
    // Measured: NULL / session / connection handles ERROR_INVALID_HANDLE;
    // no received response (before a send, between send and receive), a
    // status other than 401, or a 401 with no recognised challenge
    // ERROR_INVALID_OPERATION with the outputs untouched (checked before
    // the outputs are touched). Success clears the last error.
    std::lock_guard lock(m_mutex);
    Object* object = m.arg(0) > UINT32_MAX ? nullptr : live_object(static_cast<u32>(m.arg(0)));
    if (!object || object->kind != Kind::Request) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0);
        return;
    }
    const RequestInfo& request = m_requests[static_cast<u32>(m.arg(0))];
    u32 supported = 0;
    u32 first = 0;
    if (request.sent && request.status_code == 401) {
        for (std::size_t index = 0;; ++index) {
            const auto* field = request.response.find("WWW-Authenticate", index);
            if (!field) break;
            std::string value = field->value;
            for (const auto& continuation : field->continuations) value += " " + continuation;
            for (const auto& scheme : auth_challenge_schemes(value)) {
                const u32 bit = scheme_bit(scheme);
                if (bit != 0 && first == 0) first = bit;
                supported |= bit;
            }
        }
    }
    if (supported == 0) {
        set_last_error(kErrorInvalidOperation);
        m.set_return(0);
        return;
    }
    // A NULL output faults on Windows (x86 and x64); an unwritable one fails
    // here with ERROR_NOACCESS instead of corrupting state.
    if (!m.write_u32(m.arg_ptr(1), supported).is_ok() || !m.write_u32(m.arg_ptr(2), first).is_ok() ||
        !m.write_u32(m.arg_ptr(3), http_contract::WINHTTP_AUTH_TARGET_SERVER).is_ok()) {
        set_last_error(error_codes::ERROR_NOACCESS);
        m.set_return(0);
        return;
    }
    set_last_error(0);
    m.set_return(1);
}

void WinHttpManager::win_http_set_credentials(Marshaler& m) {
    // BOOL WinHttpSetCredentials(HINTERNET hRequest, DWORD AuthTargets,
    //     DWORD AuthScheme, LPCWSTR pwszUserName, LPCWSTR pwszPassword,
    //     LPVOID pAuthParams)
    // Measured: a handle that is not a request ERROR_INVALID_HANDLE; a target
    // other than SERVER/PROXY, or a scheme that is not exactly one
    // WINHTTP_AUTH_SCHEME_* ERROR_INVALID_PARAMETER; pAuthParams ignored. A
    // NULL user name (default credentials) is accepted for NTLM, Negotiate
    // and Passport and rejected for Basic and Digest; a user name with a NULL
    // password is rejected. Basic and Digest names and passwords must be
    // ISO-8859-1. Any scheme is accepted whatever the challenge offered.
    // Success clears the last error; a failure leaves the previous credential.
    std::lock_guard lock(m_mutex);
    Object* object = m.arg(0) > UINT32_MAX ? nullptr : live_object(static_cast<u32>(m.arg(0)));
    if (!object || object->kind != Kind::Request) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0);
        return;
    }
    auto& request = m_requests[static_cast<u32>(m.arg(0))];
    const u32 target = m.arg32(1);
    const u32 scheme = m.arg32(2);
    const GuestAddr user = m.arg_ptr(3);
    const GuestAddr password = m.arg_ptr(4);
    auto invalid = [&] {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
    };
    if (target > http_contract::WINHTTP_AUTH_TARGET_PROXY ||
        (scheme != http_contract::WINHTTP_AUTH_SCHEME_BASIC && scheme != http_contract::WINHTTP_AUTH_SCHEME_NTLM &&
         scheme != http_contract::WINHTTP_AUTH_SCHEME_PASSPORT && scheme != http_contract::WINHTTP_AUTH_SCHEME_DIGEST &&
         scheme != http_contract::WINHTTP_AUTH_SCHEME_NEGOTIATE))
        return invalid();
    const bool latin1_scheme = scheme == http_contract::WINHTTP_AUTH_SCHEME_BASIC ||
                               scheme == http_contract::WINHTTP_AUTH_SCHEME_DIGEST;
    if (user == 0 && latin1_scheme) return invalid();
    if (user != 0 && password == 0) return invalid();

    std::string encoded;
    if (latin1_scheme) {
        // Windows encodes each UTF-16 unit as ISO-8859-1; nonrepresentable
        // characters fail rather than being replaced.
        std::string credentials;
        auto read_latin1 = [&](GuestAddr address) {
            for (GuestAddr current = address; current <= UINT64_MAX - 2; current += 2) {
                auto value = m.memory().read_u16(current);
                if (value.is_err() || value.value() > 255) return false;
                if (value.value() == 0) return true;
                credentials.push_back(static_cast<char>(value.value()));
            }
            return false;
        };
        if (!read_latin1(user)) return invalid();
        credentials.push_back(':');
        if (!read_latin1(password)) return invalid();
        if (scheme == http_contract::WINHTTP_AUTH_SCHEME_BASIC) {
            constexpr char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
            encoded = "Basic ";
            for (size_t i = 0; i < credentials.size(); i += 3) {
                const u32 a = static_cast<u8>(credentials[i]);
                const u32 b = i + 1 < credentials.size() ? static_cast<u8>(credentials[i + 1]) : 0;
                const u32 c = i + 2 < credentials.size() ? static_cast<u8>(credentials[i + 2]) : 0;
                encoded.push_back(alphabet[a >> 2]);
                encoded.push_back(alphabet[((a & 3) << 4) | (b >> 4)]);
                encoded.push_back(i + 1 < credentials.size() ? alphabet[((b & 15) << 2) | (c >> 6)] : '=');
                encoded.push_back(i + 2 < credentials.size() ? alphabet[c & 63] : '=');
            }
        }
    }
    if (target == http_contract::WINHTTP_AUTH_TARGET_SERVER) {
        request.server_scheme = scheme;
        request.authorization = std::move(encoded);
    } else {
        request.proxy_scheme = scheme;
        request.proxy_authorization = std::move(encoded);
    }
    set_last_error(0);
    m.set_return(1);
}

} // namespace vitreo::winapi::winhttp
