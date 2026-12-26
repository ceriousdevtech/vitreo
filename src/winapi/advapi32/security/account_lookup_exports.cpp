// SPDX-License-Identifier: LGPL-2.1-only

/// @file account_lookup_exports.cpp
/// @brief advapi32 account and privilege lookups: LookupPrivilegeValueA/W,
/// LookupPrivilegeNameA/W, LookupPrivilegeDisplayNameA/W, LookupAccountSidW/NameW,
/// GetCurrentHwProfileW and the SID accessors (GetSidIdentifierAuthority ..
/// EqualSid).
///
/// The registration functions are separate because other groups sit between
/// them in the registration order (see security_registration.cpp);
/// regrouping them would move thunk addresses.
///
/// Registration order is ABI-visible: thunk addresses follow entries[] order
/// and the by-name table keeps the last of any duplicate names. The call order
/// lives in security_registration.cpp; this file only supplies registrations.

#include "winapi/advapi32/security/security.hpp"
#include "winapi/advapi32/security/security_exports.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"
#include "winapi/kernel32/system/machine_identity_registry.hpp"

#include <cctype>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace vitreo::winapi::inline advapi32 {

namespace {

/// BOOL LookupPrivilegeValue{A,W}(LPCTSTR lpSystemName, LPCTSTR lpName,
/// PLUID lpLuid) -- stdcall 12. tools/oracle_probe/advapi_wksid_probe:
///  - an unknown name: FALSE, ERROR_NO_SUCH_PRIVILEGE, *lpLuid zeroed;
///  - NULL or "" system: success with last error ERROR_SUCCESS; another name
///    for this machine (".", "\\.", "localhost") succeeds with last error
///    ERROR_IO_PENDING (the LSA RPC leaves it; probe lpv_system);
///  - a remote system: FALSE, RPC_S_SERVER_UNAVAILABLE, *lpLuid untouched.
void lookup_privilege_value(Marshaler& m, SecurityStubs& stubs, bool wide) {
    constexpr u32 ERROR_NO_SUCH_PRIVILEGE = 1313;
    constexpr u32 ERROR_IO_PENDING = 997;
    constexpr u32 RPC_S_SERVER_UNAVAILABLE = 1722;
    const GuestAddr system = m.arg_ptr(0);
    const GuestAddr name_ptr = m.arg_ptr(1);
    const GuestAddr luid_ptr = m.arg_ptr(2);
    if (luid_ptr == 0 || name_ptr == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    u32 success_error = error_codes::ERROR_SUCCESS;
    if (system != 0) {
        auto sys = wide ? m.read_wide_string(system) : m.read_ansi_string(system);
        const std::string text = sys.is_ok() ? sys.value() : std::string();
        if (!text.empty()) {
            const std::wstring wtext(text.begin(), text.end());
            std::string lower;
            for (char c : text) lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
            if (!SecurityStubs::is_local_system_name(wtext) && lower != "localhost" &&
                lower != "\\\\localhost") {
                set_last_error(RPC_S_SERVER_UNAVAILABLE);
                m.set_return(0);
                return;
            }
            success_error = ERROR_IO_PENDING;
        }
    }
    auto name_res = wide ? m.read_wide_string(name_ptr) : m.read_ansi_string(name_ptr);
    std::wstring name_w;
    if (name_res.is_ok()) {
        for (char ch : name_res.value()) {
            name_w.push_back(static_cast<wchar_t>(static_cast<unsigned char>(ch)));
        }
    }
    u64 luid = 0;
    if (name_res.is_err() || !stubs.lookup_privilege_value_w(name_w, luid)) {
        (void)m.write_u32(luid_ptr, 0);
        (void)m.write_u32(luid_ptr + 4, 0);
        set_last_error(ERROR_NO_SUCH_PRIVILEGE);
        m.set_return(0);
        return;
    }
    (void)m.write_u32(luid_ptr, static_cast<u32>(luid & 0xFFFFFFFFu));
    (void)m.write_u32(luid_ptr + 4, static_cast<u32>(luid >> 32));
    set_last_error(success_error);
    m.set_return(1);
}

/// BOOL LookupPrivilegeValueW(LPCWSTR, LPCWSTR, PLUID)
void advapi32_LookupPrivilegeValueW(Marshaler& m, SecurityStubs& stubs) {
    lookup_privilege_value(m, stubs, true);
}

/// BOOL LookupAccountSid{A,W}(LPCTSTR, PSID, LPTSTR, LPDWORD, LPTSTR,
///                            LPDWORD, PSID_NAME_USE)
/// The A form is the W form in CP_ACP: sizes count characters including the
/// terminator, the same protocol and errors
/// (tools/oracle_probe/lookup_account_sid_a_probe.expected, x86 = x64).
void lookup_account_sid(Marshaler& m, SecurityStubs& stubs, bool wide) {
    GuestAddr sid_ptr = m.arg_ptr(1);
    GuestAddr name_buf = m.arg_ptr(2);
    // Only this machine can be asked; a remote lpSystemName is an
    // unreachable RPC server (advapi_token_probe las_remote: 0x6ba).
    if (const GuestAddr system = m.arg_ptr(0); system != 0) {
        std::wstring system_name;
        for (GuestAddr p = system; system_name.size() < 260; p += wide ? 2 : 1) {
            const u16 ch = wide ? m.read_u16(p).value_or(0) : m.read_u8(p).value_or(0);
            if (ch == 0) break;
            system_name.push_back(static_cast<wchar_t>(ch));
        }
        if (!SecurityStubs::is_local_system_name(system_name)) {
            set_last_error(1722u /*RPC_S_SERVER_UNAVAILABLE*/);
            m.set_return(0);
            return;
        }
    }
    GuestAddr name_len_ptr = m.arg_ptr(3);
    GuestAddr domain_buf = m.arg_ptr(4);
    GuestAddr domain_len_ptr = m.arg_ptr(5);
    GuestAddr use_ptr = m.arg_ptr(6);

    if (sid_ptr == 0 || name_len_ptr == 0 || domain_len_ptr == 0 ||
        use_ptr == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    if (SecurityStubs::is_valid_sid(m, sid_ptr) == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }

    u32 name_len = m.read_u32(name_len_ptr).is_ok() ? m.read_u32(name_len_ptr).value() : 0;
    u32 domain_len = m.read_u32(domain_len_ptr).is_ok() ? m.read_u32(domain_len_ptr).value() : 0;

    const u32 sid_len = SecurityStubs::get_length_sid(m, sid_ptr);
    std::vector<u8> sid(sid_len);
    if (sid_len == 0 ||
        m.memory().read_bytes(
            sid_ptr, reinterpret_cast<Byte*>(sid.data()), sid_len)
            .is_err()) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }

    std::wstring name;
    std::wstring domain;
    u32 use = 0;
    if (!stubs.lookup_account_sid_w(sid, name, domain, use)) {
        set_last_error(error_codes::ERROR_NONE_MAPPED);
        m.set_return(0);
        return;
    }

    if (!wide) {
        // CP_ACP spellings; their lengths are the A sizes.
        auto to_acp = [](const std::wstring& w) {
            std::string utf8;
            for (wchar_t c : w) {
                const u32 cp = static_cast<u32>(c);
                if (cp < 0x80) utf8.push_back(static_cast<char>(cp));
                else if (cp < 0x800) { utf8.push_back(static_cast<char>(0xC0 | (cp >> 6))); utf8.push_back(static_cast<char>(0x80 | (cp & 0x3F))); }
                else { utf8.push_back(static_cast<char>(0xE0 | (cp >> 12))); utf8.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F))); utf8.push_back(static_cast<char>(0x80 | (cp & 0x3F))); }
            }
            return utf8_to_acp(utf8);
        };
        const std::string name_a = to_acp(name);
        const std::string domain_a = to_acp(domain);
        const u32 need_name = static_cast<u32>(name_a.size() + 1);
        const u32 need_domain = static_cast<u32>(domain_a.size() + 1);
        if (name_buf == 0 || domain_buf == 0 || name_len < need_name || domain_len < need_domain) {
            (void)m.write_u32(name_len_ptr, need_name);
            (void)m.write_u32(domain_len_ptr, need_domain);
            set_last_error(error_codes::ERROR_INSUFFICIENT_BUFFER);
            m.set_return(0);
            return;
        }
        (void)m.memory().write_bytes(name_buf, reinterpret_cast<const Byte*>(name_a.c_str()), need_name);
        (void)m.memory().write_bytes(domain_buf, reinterpret_cast<const Byte*>(domain_a.c_str()), need_domain);
        (void)m.write_u32(name_len_ptr, need_name - 1);
        (void)m.write_u32(domain_len_ptr, need_domain - 1);
        (void)m.write_u32(use_ptr, use);
        m.set_return(1);
        return;
    }

    u32 need_name = static_cast<u32>(name.size() + 1);
    u32 need_domain = static_cast<u32>(domain.size() + 1);

    if (name_buf == 0 || domain_buf == 0 || name_len < need_name || domain_len < need_domain) {
        (void)m.write_u32(name_len_ptr, need_name);
        (void)m.write_u32(domain_len_ptr, need_domain);
        set_last_error(error_codes::ERROR_INSUFFICIENT_BUFFER);
        m.set_return(0);
        return;
    }

    for (u32 i = 0; i < static_cast<u32>(name.size()); ++i) {
        (void)m.write_u16(name_buf + i * 2, static_cast<u16>(name[i]));
    }
    (void)m.write_u16(name_buf + static_cast<u32>(name.size()) * 2, 0);
    for (u32 i = 0; i < static_cast<u32>(domain.size()); ++i) {
        (void)m.write_u16(domain_buf + i * 2, static_cast<u16>(domain[i]));
    }
    (void)m.write_u16(domain_buf + static_cast<u32>(domain.size()) * 2, 0);

    (void)m.write_u32(name_len_ptr, static_cast<u32>(name.size()));
    (void)m.write_u32(domain_len_ptr, static_cast<u32>(domain.size()));
    (void)m.write_u32(use_ptr, use);

    m.set_return(1);
}

void advapi32_LookupAccountSidW(Marshaler& m, SecurityStubs& stubs) { lookup_account_sid(m, stubs, true); }
void advapi32_LookupAccountSidA(Marshaler& m, SecurityStubs& stubs) { lookup_account_sid(m, stubs, false); }

/// BOOL LookupAccountNameW(LPCWSTR, LPCWSTR, PSID, LPDWORD, LPWSTR,
///                         LPDWORD, PSID_NAME_USE)
void advapi32_LookupAccountNameW(Marshaler& m, SecurityStubs& stubs) {
    const GuestAddr system_ptr = m.arg_ptr(0);
    const GuestAddr account_ptr = m.arg_ptr(1);
    const GuestAddr sid_buffer = m.arg_ptr(2);
    const GuestAddr sid_size_ptr = m.arg_ptr(3);
    const GuestAddr domain_buffer = m.arg_ptr(4);
    const GuestAddr domain_size_ptr = m.arg_ptr(5);
    const GuestAddr use_ptr = m.arg_ptr(6);

    if (account_ptr == 0 || sid_size_ptr == 0 ||
        domain_size_ptr == 0 || use_ptr == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }

    const auto account_result = m.read_wide_string(account_ptr);
    const auto system_result = system_ptr == 0
        ? VResult<std::string>::ok({})
        : m.read_wide_string(system_ptr);
    const auto sid_size_result = m.read_u32(sid_size_ptr);
    const auto domain_size_result = m.read_u32(domain_size_ptr);
    if (account_result.is_err() || system_result.is_err() ||
        sid_size_result.is_err() || domain_size_result.is_err()) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }

    const u32 sid_capacity = sid_size_result.value();
    const u32 domain_capacity = domain_size_result.value();
    if ((sid_buffer == 0 && sid_capacity != 0) ||
        (domain_buffer == 0 && domain_capacity != 0)) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }

    const std::wstring system(system_result.value().begin(),
                              system_result.value().end());
    const std::wstring account(account_result.value().begin(),
                               account_result.value().end());
    std::vector<u8> sid;
    std::wstring domain;
    u32 use = 0;
    if (!stubs.lookup_account_name_w(
            system, account, sid, domain, use)) {
        VITREO_TRACE(
            "[advapi32] LookupAccountNameW account=\"%s\" "
            "system=\"%s\" -> ERROR_NONE_MAPPED\n",
            account_result.value().c_str(),
            system_result.value().c_str());
        set_last_error(error_codes::ERROR_NONE_MAPPED);
        m.set_return(0);
        return;
    }

    const u32 required_sid = static_cast<u32>(sid.size());
    const u32 required_domain =
        static_cast<u32>(domain.size() + 1);
    if (sid_buffer == 0 || sid_capacity < required_sid ||
        domain_buffer == 0 ||
        domain_capacity < required_domain) {
        (void)m.write_u32(sid_size_ptr, required_sid);
        (void)m.write_u32(domain_size_ptr, required_domain);
        VITREO_TRACE(
            "[advapi32] LookupAccountNameW account=\"%s\" "
            "size query sid=%u domain=%u\n",
            account_result.value().c_str(), required_sid,
            required_domain);
        set_last_error(error_codes::ERROR_INSUFFICIENT_BUFFER);
        m.set_return(0);
        return;
    }

    for (u32 i = 0; i < required_sid; ++i) {
        if (m.write_u8(sid_buffer + i, sid[i]).is_err()) {
            set_last_error(error_codes::ERROR_NOACCESS);
            m.set_return(0);
            return;
        }
    }
    for (u32 i = 0; i < static_cast<u32>(domain.size()); ++i) {
        if (m.write_u16(domain_buffer + i * 2,
                        static_cast<u16>(domain[i])).is_err()) {
            set_last_error(error_codes::ERROR_NOACCESS);
            m.set_return(0);
            return;
        }
    }
    if (m.write_u16(
            domain_buffer + static_cast<u32>(domain.size()) * 2,
            0).is_err() ||
        m.write_u32(sid_size_ptr, required_sid).is_err() ||
        m.write_u32(domain_size_ptr,
                    static_cast<u32>(domain.size())).is_err() ||
        m.write_u32(use_ptr, use).is_err()) {
        set_last_error(error_codes::ERROR_NOACCESS);
        m.set_return(0);
        return;
    }

    VITREO_TRACE(
        "[advapi32] LookupAccountNameW account=\"%s\" -> "
        "sid_bytes=%u domain=\"VITREO\" use=%u\n",
        account_result.value().c_str(), required_sid, use);
    m.set_return(1);
}

/// BOOL GetCurrentHwProfileA(LPHW_PROFILE_INFOA) (Learn): the same
/// profile as the W form, in the ANSI structure -- dwDockInfo,
/// szHwProfileGuid[39], szHwProfileName[80].
void advapi32_GetCurrentHwProfileA(Marshaler& m) {
    constexpr u32 DOCKINFO_UNDOCKED = 0x00000001;
    constexpr usize HW_PROFILE_GUIDLEN = 39;
    constexpr usize MAX_PROFILE_LEN = 80;
    const GuestAddr info = m.arg_ptr(0);
    if (info == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    constexpr usize structure_bytes =
        sizeof(u32) + HW_PROFILE_GUIDLEN + MAX_PROFILE_LEN;
    for (usize i = 0; i < structure_bytes; ++i) {
        if (m.write_u8(info + i, 0).is_err()) {
            set_last_error(error_codes::ERROR_NOACCESS);
            m.set_return(0);
            return;
        }
    }
    (void)m.write_u32(info, DOCKINFO_UNDOCKED);
    const GuestAddr guid = info + sizeof(u32);
    const GuestAddr name = guid + HW_PROFILE_GUIDLEN;
    // Both identifiers are ASCII.
    for (usize i = 0; i < kHwProfileGuid.size(); ++i) {
        (void)m.write_u8(guid + i, static_cast<u8>(kHwProfileGuid[i]));
    }
    for (usize i = 0; i < kHwProfileName.size(); ++i) {
        (void)m.write_u8(name + i, static_cast<u8>(kHwProfileName[i]));
    }
    m.set_return(1);
}

/// BOOL GetCurrentHwProfileW(LPHW_PROFILE_INFOW)
void advapi32_GetCurrentHwProfileW(Marshaler& m) {
    constexpr u32 DOCKINFO_UNDOCKED = 0x00000001;
    constexpr usize HW_PROFILE_GUIDLEN = 39;
    constexpr usize MAX_PROFILE_LEN = 80;
    constexpr std::u16string_view profile_guid = kHwProfileGuid;
    constexpr std::u16string_view profile_name = kHwProfileName;
    const GuestAddr info = m.arg_ptr(0);
    if (info == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }

    constexpr usize structure_bytes =
        sizeof(u32) +
        HW_PROFILE_GUIDLEN * sizeof(u16) +
        MAX_PROFILE_LEN * sizeof(u16);
    for (usize i = 0; i < structure_bytes; ++i) {
        if (m.write_u8(info + i, 0).is_err()) {
            set_last_error(error_codes::ERROR_NOACCESS);
            m.set_return(0);
            return;
        }
    }
    if (m.write_u32(info, DOCKINFO_UNDOCKED).is_err()) {
        set_last_error(error_codes::ERROR_NOACCESS);
        m.set_return(0);
        return;
    }
    const GuestAddr guid = info + sizeof(u32);
    const GuestAddr name =
        guid + HW_PROFILE_GUIDLEN * sizeof(u16);
    for (usize i = 0; i < profile_guid.size(); ++i) {
        (void)m.write_u16(guid + i * sizeof(u16), profile_guid[i]);
    }
    for (usize i = 0; i < profile_name.size(); ++i) {
        (void)m.write_u16(name + i * sizeof(u16), profile_name[i]);
    }

    VITREO_TRACE(
        "[advapi32] GetCurrentHwProfileW -> "
        "dock=UNDOCKED guid={8F5A2C2E-6A80-4A3B-A39E-56495452554D}\n");
    m.set_return(1);
}

void advapi32_GetSidIdentifierAuthority(Marshaler& m) {
    GuestAddr sid = m.arg_ptr(0);
    GuestAddr result = SecurityStubs::get_sid_identifier_authority(sid);
    m.set_return(static_cast<u64>(result));
}

void advapi32_GetLengthSid(Marshaler& m) {
    GuestAddr sid = m.arg_ptr(0);
    u32 len = SecurityStubs::get_length_sid(m, sid);
    m.set_return(static_cast<u64>(len));
}

/// DWORD GetSidLengthRequired(UCHAR nSubAuthorityCount)
/// The count is passed in a full argument slot but has UCHAR semantics.
void advapi32_GetSidLengthRequired(Marshaler& m) {
    const u8 count = static_cast<u8>(m.arg(0));
    m.set_return(SecurityStubs::get_sid_length_required(count));
}

void advapi32_IsValidSid(Marshaler& m) {
    GuestAddr sid = m.arg_ptr(0);
    u32 valid = SecurityStubs::is_valid_sid(m, sid);
    m.set_return(static_cast<u64>(valid));
}

void advapi32_CopySid(Marshaler& m) {
    u32 dest_len = static_cast<u32>(m.arg(0));
    GuestAddr dest = m.arg_ptr(1);
    GuestAddr src = m.arg_ptr(2);
    const u32 error = SecurityStubs::copy_sid(m, dest_len, dest, src);
    // A short buffer is ERROR_INSUFFICIENT_BUFFER (advapi_token_probe
    // copysid_short); an unreadable source or unwritable destination
    // is ERROR_NOACCESS. Success leaves the last error untouched
    // (last_error_on_success_advapi32_probe.expected).
    if (error != error_codes::ERROR_SUCCESS) set_last_error(error);
    m.set_return(error == error_codes::ERROR_SUCCESS ? 1u : 0u);
}

void advapi32_GetSidSubAuthority(Marshaler& m) {
    GuestAddr sid = m.arg_ptr(0);
    u32 index = static_cast<u32>(m.arg(1));
    GuestAddr result = SecurityStubs::get_sid_sub_authority(sid, index);
    m.set_return(static_cast<u64>(result));
}

void advapi32_GetSidSubAuthorityCount(Marshaler& m) {
    GuestAddr sid = m.arg_ptr(0);
    GuestAddr result = SecurityStubs::get_sid_sub_authority_count(sid);
    m.set_return(static_cast<u64>(result));
}

void advapi32_InitializeSid(Marshaler& m) {
    GuestAddr sid = m.arg_ptr(0);
    GuestAddr authority = m.arg_ptr(1);
    u8 count = static_cast<u8>(m.arg(2));
    u32 ok = SecurityStubs::initialize_sid(m, sid, authority, count);
    m.set_return(static_cast<u64>(ok));
}

void advapi32_EqualSid(Marshaler& m) {
    GuestAddr sid1 = m.arg_ptr(0);
    GuestAddr sid2 = m.arg_ptr(1);
    u32 eq = SecurityStubs::equal_sid(m, sid1, sid2);
    m.set_return(static_cast<u64>(eq));
}

/// BOOL LookupPrivilegeName{A,W}(LPCTSTR lpSystemName, PLUID lpLuid,
///   LPTSTR lpName, LPDWORD cchName) -- stdcall 16.
/// tools/oracle_probe/advapi_wksid_probe lpn*: an unknown LUID (or a
/// non-zero HighPart) -> ERROR_NO_SUCH_PRIVILEGE with cchName untouched; a
/// buffer shorter than name + NUL -> ERROR_INSUFFICIENT_BUFFER and cchName
/// = name + NUL; success -> cchName = name length, last error ERROR_SUCCESS.
void lookup_privilege_name(Marshaler& m, bool wide) {
    constexpr u32 ERROR_NO_SUCH_PRIVILEGE = 1313;
    const GuestAddr luid_ptr = m.arg_ptr(1);
    const GuestAddr name_buf = m.arg_ptr(2);
    const GuestAddr size_ptr = m.arg_ptr(3);
    if (luid_ptr == 0 || size_ptr == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    const u64 luid = m.read_u64(luid_ptr).value_or(0);
    const std::string name = SecurityStubs::privilege_name(luid);
    if (name.empty()) {
        set_last_error(ERROR_NO_SUCH_PRIVILEGE);
        m.set_return(0);
        return;
    }
    const u32 capacity = m.read_u32(size_ptr).value_or(0);
    const u32 needed = static_cast<u32>(name.size() + 1);
    if (name_buf == 0 || capacity < needed) {
        (void)m.write_u32(size_ptr, needed);
        set_last_error(error_codes::ERROR_INSUFFICIENT_BUFFER);
        m.set_return(0);
        return;
    }
    for (u32 i = 0; i < needed; ++i) {
        const u8 c = i < name.size() ? static_cast<u8>(name[i]) : 0;
        if (wide) (void)m.write_u16(name_buf + i * 2, c);
        else (void)m.write_u8(name_buf + i, c);
    }
    (void)m.write_u32(size_ptr, needed - 1);
    set_last_error(error_codes::ERROR_SUCCESS);
    m.set_return(1);
}

void advapi32_LookupPrivilegeNameA(Marshaler& m) { lookup_privilege_name(m, false); }
void advapi32_LookupPrivilegeNameW(Marshaler& m) { lookup_privilege_name(m, true); }

/// The display name of each privilege LookupPrivilegeValue knows, as
/// tools/oracle_probe/lpdn_probe.expected records it. Most match the
/// "User Right:" text in Privilege Constants (Authorization),
/// https://learn.microsoft.com/en-us/windows/win32/secauthz/privilege-constants,
/// without its closing period; SeAssignPrimaryTokenPrivilege and
/// SeDelegateSessionUserImpersonatePrivilege differ from Learn.
struct PrivilegeDisplayName {
    const char* name;
    const char* text;
};
constexpr PrivilegeDisplayName kPrivilegeDisplayNames[] = {
    {"SeCreateTokenPrivilege", "Create a token object"},
    {"SeAssignPrimaryTokenPrivilege", "Replace a process level token"},
    {"SeLockMemoryPrivilege", "Lock pages in memory"},
    {"SeIncreaseQuotaPrivilege", "Adjust memory quotas for a process"},
    {"SeMachineAccountPrivilege", "Add workstations to domain"},
    {"SeTcbPrivilege", "Act as part of the operating system"},
    {"SeSecurityPrivilege", "Manage auditing and security log"},
    {"SeTakeOwnershipPrivilege", "Take ownership of files or other objects"},
    {"SeLoadDriverPrivilege", "Load and unload device drivers"},
    {"SeSystemProfilePrivilege", "Profile system performance"},
    {"SeSystemtimePrivilege", "Change the system time"},
    {"SeProfileSingleProcessPrivilege", "Profile single process"},
    {"SeIncreaseBasePriorityPrivilege", "Increase scheduling priority"},
    {"SeCreatePagefilePrivilege", "Create a pagefile"},
    {"SeCreatePermanentPrivilege", "Create permanent shared objects"},
    {"SeBackupPrivilege", "Back up files and directories"},
    {"SeRestorePrivilege", "Restore files and directories"},
    {"SeShutdownPrivilege", "Shut down the system"},
    {"SeDebugPrivilege", "Debug programs"},
    {"SeAuditPrivilege", "Generate security audits"},
    {"SeSystemEnvironmentPrivilege", "Modify firmware environment values"},
    {"SeChangeNotifyPrivilege", "Bypass traverse checking"},
    {"SeRemoteShutdownPrivilege", "Force shutdown from a remote system"},
    {"SeUndockPrivilege", "Remove computer from docking station"},
    {"SeSyncAgentPrivilege", "Synchronize directory service data"},
    {"SeEnableDelegationPrivilege",
     "Enable computer and user accounts to be trusted for delegation"},
    {"SeManageVolumePrivilege", "Perform volume maintenance tasks"},
    {"SeImpersonatePrivilege", "Impersonate a client after authentication"},
    {"SeCreateGlobalPrivilege", "Create global objects"},
    {"SeTrustedCredManAccessPrivilege", "Access Credential Manager as a trusted caller"},
    {"SeRelabelPrivilege", "Modify an object label"},
    {"SeIncreaseWorkingSetPrivilege", "Increase a process working set"},
    {"SeTimeZonePrivilege", "Change the time zone"},
    {"SeCreateSymbolicLinkPrivilege", "Create symbolic links"},
    {"SeDelegateSessionUserImpersonatePrivilege",
     "Obtain an impersonation token for another user in the same session"},
};

/// BOOL LookupPrivilegeDisplayName{A,W}(LPCTSTR lpSystemName, LPCTSTR lpName,
///   LPTSTR lpDisplayName, LPDWORD cchDisplayName, LPDWORD lpLanguageId)
/// -- five parameters, stdcall 20.
/// https://learn.microsoft.com/en-us/windows/win32/api/winbase/nf-winbase-lookupprivilegedisplaynamew
///  - lpName is a privilege name "as defined in Winnt.h"; display names exist
///    "only for the privileges specified in the Defined Privileges section of
///    Winnt.h". A name outside that list fails with ERROR_NO_SUCH_PRIVILEGE.
///  - cchDisplayName is in/out in TCHARs: on success the display-name length
///    without the terminating NUL; when lpDisplayName is too small, the
///    required size (the length plus the NUL, the buffer the caller needs).
///  - lpLanguageId receives the language of the returned display name.
/// The display names are ASCII, so the A form's character counts equal the
/// W form's.
/// lpSystemName is still not consulted (remote-system behavior needs an
/// oracle row).
void lookup_privilege_display_name(Marshaler& m, SecurityStubs& stubs, bool wide) {
    constexpr u32 ERROR_NO_SUCH_PRIVILEGE = 1313; // winerror.h
    // MAKELANGID(LANG_ENGLISH, SUBLANG_ENGLISH_US) (winnt.h): the language of
    // the English display strings above.
    constexpr u32 kEnglishUsLangId = (0x01u << 10) | 0x09u;

    (void)m.arg_ptr(0); // lpSystemName: not consulted (see above)
    const GuestAddr name_ptr = m.arg_ptr(1);
    const GuestAddr display_buf = m.arg_ptr(2);
    const GuestAddr size_ptr = m.arg_ptr(3);
    const GuestAddr lang_ptr = m.arg_ptr(4);
    if (name_ptr == 0 || size_ptr == 0 || lang_ptr == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }

    // The defined privilege names are the winnt.h SE_*_NAME constants that
    // LookupPrivilegeValue resolves (case-insensitive).
    auto name_res = wide ? m.read_wide_string(name_ptr) : m.read_ansi_string(name_ptr);
    std::wstring name_w;
    if (name_res.is_ok()) {
        for (char ch : name_res.value()) {
            name_w.push_back(static_cast<wchar_t>(static_cast<unsigned char>(ch)));
        }
    }
    u64 luid = 0;
    if (name_res.is_err() || !stubs.lookup_privilege_value_w(name_w, luid)) {
        set_last_error(ERROR_NO_SUCH_PRIVILEGE);
        m.set_return(0);
        return;
    }

    const std::string canonical = SecurityStubs::privilege_name(luid);
    const char* display = nullptr;
    for (const auto& entry : kPrivilegeDisplayNames) {
        if (canonical == entry.name) display = entry.text;
    }
    if (display == nullptr) {
        static std::once_flag once;
        std::call_once(once, [&canonical] {
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED advapi32!LookupPrivilegeDisplayName: "
                                 "no display name for %s\n", canonical.c_str());
        });
        set_last_error(error_codes::ERROR_CALL_NOT_IMPLEMENTED);
        m.set_return(0);
        return;
    }

    const u32 length = static_cast<u32>(std::strlen(display));
    const u32 capacity = m.read_u32(size_ptr).value_or(0);
    if (display_buf == 0 || capacity < length + 1) {
        (void)m.write_u32(size_ptr, length + 1);
        set_last_error(error_codes::ERROR_INSUFFICIENT_BUFFER);
        m.set_return(0);
        return;
    }
    for (u32 i = 0; i <= length; ++i) {
        const u8 c = i < length ? static_cast<u8>(display[i]) : 0;
        if (wide) (void)m.write_u16(display_buf + i * 2, c);
        else (void)m.write_u8(display_buf + i, c);
    }
    (void)m.write_u32(size_ptr, length);
    (void)m.write_u32(lang_ptr, kEnglishUsLangId);
    m.set_return(1);
}

void advapi32_LookupPrivilegeDisplayNameW(Marshaler& m, SecurityStubs& stubs) {
    lookup_privilege_display_name(m, stubs, true);
}

void advapi32_LookupPrivilegeDisplayNameA(Marshaler& m, SecurityStubs& stubs) {
    lookup_privilege_display_name(m, stubs, false);
}

/// BOOL LookupPrivilegeValueA(LPCSTR lpSystemName, LPCSTR lpName, PLUID lpLuid)
/// 3 args, stdcall_bytes=12
void advapi32_LookupPrivilegeValueA(Marshaler& m, SecurityStubs& stubs) {
    lookup_privilege_value(m, stubs, false);
}

/// add_account_lookup_exports, in the original registration order.
constexpr ExportRow<SecurityStubs> kAccountLookupExports[] = {
    row<SecurityStubs, advapi32_LookupPrivilegeValueW>("LookupPrivilegeValueW", 6, 12),
    row<SecurityStubs, advapi32_LookupAccountSidW>("LookupAccountSidW", 7, 28),
    row<SecurityStubs, advapi32_LookupAccountNameW>("LookupAccountNameW", 0, 28),
    row<SecurityStubs, advapi32_GetCurrentHwProfileA>("GetCurrentHwProfileA", 0, 4),
    row<SecurityStubs, advapi32_GetCurrentHwProfileW>("GetCurrentHwProfileW", 0, 4),
    // -- SID & privilege thunks (ordinals 8-17) --
    row<SecurityStubs, advapi32_GetSidIdentifierAuthority>("GetSidIdentifierAuthority", 8, 4),
    row<SecurityStubs, advapi32_GetLengthSid>("GetLengthSid", 9, 4),
    row<SecurityStubs, advapi32_GetSidLengthRequired>("GetSidLengthRequired", 0, 4),
    row<SecurityStubs, advapi32_IsValidSid>("IsValidSid", 10, 4),
    row<SecurityStubs, advapi32_CopySid>("CopySid", 11, 12),
    row<SecurityStubs, advapi32_GetSidSubAuthority>("GetSidSubAuthority", 12, 8),
    row<SecurityStubs, advapi32_GetSidSubAuthorityCount>("GetSidSubAuthorityCount", 13, 4),
    row<SecurityStubs, advapi32_InitializeSid>("InitializeSid", 14, 12),
    row<SecurityStubs, advapi32_EqualSid>("EqualSid", 15, 8),
    row<SecurityStubs, advapi32_LookupPrivilegeNameA>("LookupPrivilegeNameA", 0, 16),
    row<SecurityStubs, advapi32_LookupPrivilegeNameW>("LookupPrivilegeNameW", 16, 16),
    row<SecurityStubs, advapi32_LookupPrivilegeDisplayNameW>("LookupPrivilegeDisplayNameW", 17, 20),
    // Appended so every earlier entry keeps its thunk address.
    row<SecurityStubs, advapi32_LookupAccountSidA>("LookupAccountSidA", 0, 28),
};

/// add_lookup_privilege_value_a_export.
constexpr ExportRow<SecurityStubs> kLookupPrivilegeValueAExports[] = {
    row<SecurityStubs, advapi32_LookupPrivilegeValueA>("LookupPrivilegeValueA", 32, 12),
};

/// add_lookup_privilege_display_name_a_export.
constexpr ExportRow<SecurityStubs> kLookupPrivilegeDisplayNameAExports[] = {
    row<SecurityStubs, advapi32_LookupPrivilegeDisplayNameA>("LookupPrivilegeDisplayNameA", 0, 20),
};

} // namespace

/// Registers LookupPrivilegeValueW, LookupAccountSidW/NameW,
/// GetCurrentHwProfileW, the SID accessors (GetSidIdentifierAuthority ..
/// EqualSid), LookupPrivilegeNameA/W and LookupPrivilegeDisplayNameW.
void add_account_lookup_exports(DllExports& exports, SecurityStubs& stubs) {
    append_rows(exports, kAccountLookupExports, stubs);
}

/// Registers LookupPrivilegeValueA.
void add_lookup_privilege_value_a_export(DllExports& exports,
                                         SecurityStubs& stubs) {
    // SystemFunction036 (RtlGenRandom) is registered once, further below.
    append_rows(exports, kLookupPrivilegeValueAExports, stubs);
}

/// Registers LookupPrivilegeDisplayNameA.
void add_lookup_privilege_display_name_a_export(DllExports& exports,
                                                SecurityStubs& stubs) {
    append_rows(exports, kLookupPrivilegeDisplayNameAExports, stubs);
}

} // namespace vitreo::winapi::advapi32
