// SPDX-License-Identifier: LGPL-2.1-only

/// @file registry_registration.cpp
/// @brief Export table for advapi32's registry surface.
///
/// Composition only: maps export names to RegistryManager handlers and records
/// each one's stdcall byte count. Every registry API exists in an A and a W
/// form, and the A entries widen their arguments here before calling the same
/// implementation, which is why this table is not purely forwarding.
///
/// Split out of registry.cpp, which was 2,426 lines and half this table.
///
/// The export inventory this produces is verified byte-for-byte by
/// tools/architecture/check_export_inventory.sh.
///
/// VITREO_LARGE_FILE_OK: declarative ABI table -- one entry per export, each
/// naming a handler and its stdcall byte count. Plan section 4.1 exempts these
/// because length here tracks how many registry exports advapi32 implements,
/// not how much logic one file carries.

#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/nls/codepage_convert.hpp"
#include "winapi/advapi32/registry/registry.hpp"
#include "winapi/advapi32/registry/registry_internal.hpp"
#include "winapi/kernel32/environment/environment.hpp"
#include "winapi/system/ntdll/sync/sync.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/advapi32/security/sddl.hpp"
#include "winapi/system/shlwapi/indirect_string.hpp"
#include <tuple>
#include <mutex>
#include <algorithm>
#include <atomic>
#include <vector>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwctype>
#include <string>
#include <variant>

namespace vitreo::winapi::inline advapi32 {
#include "reg_rename_contract.inc"

namespace {

/// lpSecurityAttributes->lpSecurityDescriptor as a self-relative descriptor
/// (empty when either is NULL). Returns ERROR_SUCCESS or the error a
/// descriptor that cannot be read gives (sddl::capture_guest_sd).
u32 read_creator_sd(Marshaler& m, GuestAddr attributes, std::vector<u8>& out) {
    out.clear();
    if (attributes == 0) return 0;
    // SECURITY_ATTRIBUTES { DWORD nLength; LPVOID lpSecurityDescriptor; BOOL bInheritHandle; }
    const auto descriptor = m.read_ptr(attributes + (m.cpu_is_64bit() ? 8u : 4u));
    if (descriptor.is_err()) return 998u;   // ERROR_NOACCESS
    if (descriptor.value() == 0) return 0;
    sddl::SdView view;
    if (const u32 e = sddl::capture_guest_sd(m, descriptor.value(), view); e != 0) return e;
    out = sddl::build_self_relative(view);
    return 0;
}


// RegQueryValueEx A/W share argument validation and output ownership. The
// caller's capacity does not control a host allocation: size the stored value
// first, then allocate only the bytes that can actually be returned.
void reg_query_value_ex(RegistryThunks& thunks, Marshaler& m, bool wide) {
    RegistryWindowTimer timer;
    const u64 key = m.arg(0);
    const GuestAddr name_ptr = m.arg_ptr(1), reserved = m.arg_ptr(2);
    const GuestAddr type_ptr = m.arg_ptr(3), data_ptr = m.arg_ptr(4), size_ptr = m.arg_ptr(5);
    if (reserved != 0 || (data_ptr != 0 && size_ptr == 0)) {
        m.set_return(ERROR_INVALID_PARAMETER); return;
    }
    u32 capacity = 0;
    if (size_ptr != 0) {
        const auto size = m.read_u32(size_ptr);
        if (size.is_err()) { m.set_return(ERROR_NOACCESS); return; }
        capacity = size.value();
    }
    std::wstring wide_name;
    std::string ansi_name;
    if (name_ptr != 0) {
        if (wide) {
            for (usize index = 0; ; ++index) {
                const auto unit = m.read_u16(name_ptr + index * sizeof(u16));
                if (unit.is_err()) { m.set_return(ERROR_NOACCESS); return; }
                if (unit.value() == 0) break;
                wide_name.push_back(static_cast<wchar_t>(unit.value()));
            }
        } else {
            const auto name = m.read_ansi_string(name_ptr, 0);
            if (name.is_err()) { m.set_return(ERROR_NOACCESS); return; }
            ansi_name = name.value();
        }
    }
    u32 type = REG_NONE, required = capacity;
    const auto query = [&](u8* data, u32* size) {
        return wide ? thunks.reg_query_value_ex_w(key, wide_name, &type, data, size)
                    : thunks.reg_query_value_ex_a(key, ansi_name, &type, data, size);
    };
    u32 error = query(nullptr, size_ptr != 0 ? &required : nullptr);
    if (error == ERROR_SUCCESS && data_ptr != 0) {
        if (capacity < required) error = ERROR_MORE_DATA;
        else if (required != 0) {
            std::vector<u8> data(required);
            u32 available = required;
            error = query(data.data(), &available);
            required = available;
            if (error == ERROR_SUCCESS && m.memory().write_bytes(data_ptr,
                    reinterpret_cast<const Byte*>(data.data()), required).is_err())
                error = ERROR_NOACCESS;
        }
    }
    // Windows preserves outputs on invalid arguments/handles; a missing
    // value or missing query access sets REG_NONE without changing size/data.
    const bool type_written = error == ERROR_SUCCESS || error == ERROR_MORE_DATA ||
                              error == ERROR_FILE_NOT_FOUND || error == ERROR_ACCESS_DENIED;
    if (type_ptr != 0 && type_written && m.write_u32(type_ptr, type).is_err()) error = ERROR_NOACCESS;
    if (size_ptr != 0 && (error == ERROR_SUCCESS || error == ERROR_MORE_DATA) &&
        m.write_u32(size_ptr, required).is_err()) error = ERROR_NOACCESS;
    log_registry_query(wide ? "RegQueryValueExW" : "RegQueryValueExA", key,
                       wide ? wide_name : ansi_to_wide(ansi_name), error, type, required);
    m.set_return(error);
}

/// RegEnumValueW / RegEnumValueA. Every rule below is measured on Windows 11,
/// identical on x86 and x64 (tools/oracle_probe/s4_registry_probe.expected).
///  - lpValueName or lpcchValueName NULL, or lpData without lpcbData:
///    ERROR_INVALID_PARAMETER, nothing written (enumw_name_null,
///    enumw_data_noptr_size).
///  - unknown key / past the end: ERROR_INVALID_HANDLE / ERROR_NO_MORE_ITEMS;
///    the W form still stores REG_NONE in *lpType, the A form leaves it
///    (enumw_bad_key, enumw_past_end, enuma_all_5).
///  - name buffer too small (it needs room for the NUL): ERROR_MORE_DATA,
///    *lpcchValueName unchanged, *lpType and the required *lpcbData stored,
///    no data copied. W writes no name; A copies cch-1 characters plus a NUL
///    (enumw_name_exact, enumw_both_small, enuma_name_exact).
///  - data buffer too small: ERROR_MORE_DATA, required size in *lpcbData,
///    type stored, data untouched. W still returns the name and its length;
///    A returns neither (enumw_data_small, enuma_data_small).
void reg_enum_value(RegistryThunks& thunks, Marshaler& m, bool wide) {
    const u64 hkey = m.arg(0);
    const u32 index = m.arg32(1);
    const GuestAddr name_ptr = m.arg_ptr(2);
    const GuestAddr namelen_ptr = m.arg_ptr(3);
    const GuestAddr type_ptr = m.arg_ptr(5);
    const GuestAddr data_ptr = m.arg_ptr(6);
    const GuestAddr datalen_ptr = m.arg_ptr(7);
    if (name_ptr == 0 || namelen_ptr == 0 || (data_ptr != 0 && datalen_ptr == 0)) {
        m.set_return(ERROR_INVALID_PARAMETER);
        return;
    }
    std::wstring name;
    capsule::RegValue value;
    const u32 err = thunks.reg_enum_value_entry(hkey, index, name, value);
    if (err != ERROR_SUCCESS) {
        if (wide && type_ptr != 0) (void)m.write_u32(type_ptr, 0);
        m.set_return(err);
        return;
    }
    const u32 type = RegistryThunks::reg_type_to_win32(value);
    const u32 required = wide ? RegistryThunks::serialise_value(value, nullptr, 0)
                              : RegistryThunks::serialise_value_ansi(value, nullptr, 0);
    const u32 cch = m.read_u32(namelen_ptr).value_or(0);
    const u32 name_len = static_cast<u32>(name.size());
    if (type_ptr != 0) (void)m.write_u32(type_ptr, type);
    if (cch <= name_len) {
        if (!wide && cch != 0) {
            for (u32 i = 0; i + 1 < cch; ++i) {
                const wchar_t ch = name[i];
                (void)m.write_u8(name_ptr + i, ch <= 0xff ? static_cast<u8>(ch) : '?');
            }
            (void)m.write_u8(name_ptr + cch - 1, 0);
        }
        if (datalen_ptr != 0) (void)m.write_u32(datalen_ptr, required);
        m.set_return(ERROR_MORE_DATA);
        return;
    }
    auto write_name = [&]() {
        for (u32 i = 0; i < name_len; ++i) {
            const wchar_t ch = name[i];
            if (wide) {
                (void)m.write_u16(name_ptr + i * 2, static_cast<u16>(ch));
            } else {
                (void)m.write_u8(name_ptr + i, ch <= 0xff ? static_cast<u8>(ch) : '?');
            }
        }
        if (wide) {
            (void)m.write_u16(name_ptr + name_len * 2, 0);
        } else {
            (void)m.write_u8(name_ptr + name_len, 0);
        }
        (void)m.write_u32(namelen_ptr, name_len);
    };
    if (data_ptr != 0) {
        const u32 avail = m.read_u32(datalen_ptr).value_or(0);
        if (avail < required) {
            if (wide) write_name();
            (void)m.write_u32(datalen_ptr, required);
            m.set_return(ERROR_MORE_DATA);
            return;
        }
        std::vector<u8> bytes(required);
        if (required != 0) {
            (void)(wide ? RegistryThunks::serialise_value(value, bytes.data(), required)
                        : RegistryThunks::serialise_value_ansi(value, bytes.data(), required));
            (void)m.memory().write_bytes(data_ptr,
                reinterpret_cast<const Byte*>(bytes.data()), required);
        }
    }
    write_name();
    if (datalen_ptr != 0) (void)m.write_u32(datalen_ptr, required);
    m.set_return(ERROR_SUCCESS);
}

/// RegQueryInfoKeyW / RegQueryInfoKeyA (s4_registry_probe qikw / qika).
/// Keys carry no class string: *lpcchClass becomes 0 and a non-empty class
/// buffer gets its NUL; lpClass without lpcchClass is ERROR_INVALID_PARAMETER;
/// an unknown key is ERROR_INVALID_HANDLE with *lpcSubKeys zeroed.
void reg_query_info_key(RegistryThunks& thunks, Marshaler& m, bool wide) {
    const u64 hkey = m.arg(0);
    const GuestAddr class_ptr = m.arg_ptr(1);
    const GuestAddr class_len_ptr = m.arg_ptr(2);
    GuestAddr outs[8];
    for (usize i = 0; i < 8; ++i) outs[i] = m.arg_ptr(4 + i);
    // outs: 0 lpcSubKeys, 1 lpcbMaxSubKeyLen, 2 lpcbMaxClassLen, 3 lpcValues,
    //       4 lpcbMaxValueNameLen, 5 lpcbMaxValueLen,
    //       6 lpcbSecurityDescriptor, 7 lpftLastWriteTime
    if (class_ptr != 0 && class_len_ptr == 0) {
        m.set_return(ERROR_INVALID_PARAMETER);
        return;
    }
    u32 num_sub_keys = 0, max_subkey_len = 0, num_values = 0;
    u32 max_value_len = 0, max_data_len = 0;
    const u32 err = thunks.reg_query_info_key_a(
        hkey, &num_sub_keys, &max_subkey_len, &num_values, &max_value_len,
        &max_data_len);
    if (err != ERROR_SUCCESS) {
        if (outs[0] != 0) (void)m.write_u32(outs[0], 0);
        m.set_return(err);
        return;
    }
    if (class_len_ptr != 0) {
        const u32 cch = m.read_u32(class_len_ptr).value_or(0);
        if (class_ptr != 0 && cch != 0) {
            if (wide) {
                (void)m.write_u16(class_ptr, 0);
            } else {
                (void)m.write_u8(class_ptr, 0);
            }
        }
        (void)m.write_u32(class_len_ptr, 0);
    }
    const u32 values[6] = {num_sub_keys, max_subkey_len, 0u, num_values,
                           max_value_len, max_data_len};
    for (usize i = 0; i < 6; ++i) {
        if (outs[i] != 0) (void)m.write_u32(outs[i], values[i]);
    }
    if (outs[6] != 0 || outs[7] != 0) {
        // Windows reports the key's security-descriptor size and last-write
        // time; the capsule registry models neither yet.
        static std::atomic<bool> logged{false};
        if (!logged.exchange(true)) {
            std::fprintf(stderr,
                "[vitreo] UNIMPLEMENTED advapi32!RegQueryInfoKey: "
                "lpcbSecurityDescriptor / lpftLastWriteTime (reported as 0)\n");
        }
        if (outs[6] != 0) (void)m.write_u32(outs[6], 0);
        if (outs[7] != 0) {
            (void)m.write_u32(outs[7], 0);
            (void)m.write_u32(outs[7] + 4, 0);
        }
    }
    m.set_return(ERROR_SUCCESS);
}


// =============================================================================
// Export implementations, in registration order
// =============================================================================

void reg_connect_registry(RegistryThunks& thunks, Marshaler& m, bool ansi) {
    const GuestAddr machine = m.arg_ptr(0);
    const u64 hkey = m.arg(1);
    const GuestAddr result_ptr = m.arg_ptr(2);
    if (result_ptr == 0) {
        m.set_return(ERROR_INVALID_PARAMETER);
        return;
    }
    if (machine != 0) {
        VITREO_TRACE(
            "[registry] RegConnectRegistry%c(remote) -> "
            "ERROR_CALL_NOT_IMPLEMENTED\n",
            ansi ? 'A' : 'W');
        m.set_return(ERROR_CALL_NOT_IMPLEMENTED);
        return;
    }
    u64 result_handle = 0;
    const u32 error =
        thunks.reg_connect_registry(hkey, &result_handle);
    if (error == ERROR_SUCCESS) {
        write_guest_hkey(m, result_ptr, result_handle);
    }
    VITREO_TRACE(
        "[registry] RegConnectRegistry%c(local, 0x%llx) -> %u "
        "handle=0x%llx\n",
        ansi ? 'A' : 'W', static_cast<unsigned long long>(hkey), error,
        static_cast<unsigned long long>(result_handle));
    m.set_return(error);
}

void advapi32_RegConnectRegistryA(Marshaler& m, RegistryThunks& thunks) {
    reg_connect_registry(thunks, m, true);
}

void advapi32_RegConnectRegistryW(Marshaler& m, RegistryThunks& thunks) {
    reg_connect_registry(thunks, m, false);
}

// -------------------------------------------------------------------------
// RegOpenKeyExW(HKEY hKey, LPCWSTR lpSubKey, DWORD ulOptions,
//               REGSAM samDesired, PHKEY phkResult)
//   5 args, stdcall_bytes=20
// -------------------------------------------------------------------------
void advapi32_RegOpenKeyExW(Marshaler& m, RegistryThunks& thunks) {
    RegistryWindowTimer window_timer;
    u64 hkey     = m.arg(0);
    GuestAddr subkey_ptr = m.arg_ptr(1);
    u32 options  = static_cast<u32>(m.arg(2));
    u32 sam      = static_cast<u32>(m.arg(3));
    GuestAddr result_ptr = m.arg_ptr(4);

    std::wstring subkey = read_guest_wstring(m.memory(), subkey_ptr);
    u64 result_handle = 0;
    u32 err = thunks.reg_open_key_ex_w(hkey, subkey, options, sam,
                                       result_ptr ? &result_handle : nullptr);
    if (result_ptr != 0) {
        write_guest_hkey(m, result_ptr, result_handle);
    }
    VITREO_TRACE( "[registry] RegOpenKeyExW(0x%llx, \"%ls\", sam=0x%x) -> %u handle=0x%llx\n",
                 hkey, subkey.c_str(), sam, err,
                 static_cast<unsigned long long>(result_handle));
    log_registry_open("RegOpenKeyExW", hkey, subkey, err);
    m.set_return(err);
}

// -------------------------------------------------------------------------
// RegOpenKeyExA(HKEY hKey, LPCSTR lpSubKey, DWORD ulOptions,
//               REGSAM samDesired, PHKEY phkResult)
//   5 args, stdcall_bytes=20
// -------------------------------------------------------------------------
void advapi32_RegOpenKeyExA(Marshaler& m, RegistryThunks& thunks) {
    RegistryWindowTimer window_timer;
    u64 hkey     = m.arg(0);
    GuestAddr subkey_ptr = m.arg_ptr(1);
    u32 options  = static_cast<u32>(m.arg(2));
    u32 sam      = static_cast<u32>(m.arg(3));
    GuestAddr result_ptr = m.arg_ptr(4);

    std::string subkey_a = read_guest_astring(m.memory(), subkey_ptr);
    u64 result_handle = 0;
    u32 err = thunks.reg_open_key_ex_a(hkey, subkey_a, options, sam,
                                       result_ptr ? &result_handle : nullptr);
    if (result_ptr != 0 && hkey != 0) {
        write_guest_hkey(m, result_ptr, result_handle);
    }
    if (subkey_a.find("Internal") != std::string::npos) {
        std::fprintf(stderr,
            "[registry] RegOpenKeyExA(0x%llx, \"%s\") -> %u handle=0x%llx\n",
            static_cast<unsigned long long>(hkey),
            subkey_a.c_str(), err,
            static_cast<unsigned long long>(result_handle));
    }
    VITREO_TRACE( "[registry] RegOpenKeyExA(0x%llx, \"%s\", sam=0x%x) -> %u handle=0x%llx\n",
                 hkey, subkey_a.c_str(), sam, err,
                 static_cast<unsigned long long>(result_handle));
    log_registry_open("RegOpenKeyExA", hkey, ansi_to_wide(subkey_a), err);
    m.set_return(err);
}

// -------------------------------------------------------------------------
// RegCreateKeyExW(HKEY hKey, LPCWSTR lpSubKey, DWORD Reserved,
//                 LPWSTR lpClass, DWORD dwOptions, REGSAM samDesired,
//                 LPSECURITY_ATTRIBUTES lpSA, PHKEY phkResult,
//                 LPDWORD lpdwDisposition)
//   9 args, stdcall_bytes=36
// -------------------------------------------------------------------------
void advapi32_RegCreateKeyExW(Marshaler& m, RegistryThunks& thunks) {
    u64 hkey            = m.arg(0);
    GuestAddr subkey_ptr = m.arg_ptr(1);
    // args 2-4 ignored (reserved, class, options); arg 5 (samDesired)
    // carries the KEY_WOW64_* registry view; arg 6 the new key's security.
    GuestAddr result_ptr = m.arg_ptr(7);
    GuestAddr disp_ptr   = m.arg_ptr(8);

    std::wstring subkey = read_guest_wstring(m.memory(), subkey_ptr);
    u64 result_handle = 0;
    u32 disposition = 0;
    std::vector<u8> creator_sd;
    u32 err = read_creator_sd(m, m.arg_ptr(6), creator_sd);
    if (err == ERROR_SUCCESS) {
        err = thunks.reg_create_key_ex_w(hkey, subkey,
                                         &result_handle, &disposition,
                                         static_cast<u32>(m.arg(5)), &creator_sd);
    }
    if (err == ERROR_SUCCESS && result_ptr != 0) {
        write_guest_hkey(m, result_ptr, result_handle);
    }
    if (err == ERROR_SUCCESS && disp_ptr != 0) {
        (void)m.write_u32(disp_ptr, disposition);
    }
    VITREO_TRACE( "[registry] RegCreateKeyExW(0x%llx, \"%ls\", sam=0x%x) -> %u handle=0x%llx disp=%u\n",
                 (unsigned long long)hkey, subkey.c_str(), static_cast<u32>(m.arg(5)), err,
                 (unsigned long long)result_handle, disposition);
    m.set_return(err);
}

// -------------------------------------------------------------------------
// RegCreateKeyTransactedW(HKEY, LPCWSTR lpSubKey, DWORD Reserved,
//   LPWSTR lpClass, DWORD dwOptions, REGSAM samDesired,
//   LPSECURITY_ATTRIBUTES, PHKEY phkResult, LPDWORD lpdwDisposition,
//   HANDLE hTransaction, PVOID pExtendedParemeter)
//   11 args, stdcall_bytes=44.
// The key becomes part of hTransaction (a KTM transaction). Vitreo has no
// Kernel Transaction Manager: ktmw32!CreateTransaction always fails, so
// no valid transaction handle can exist and every call is refused with
// ERROR_INVALID_HANDLE rather than creating a key outside a transaction.
// -------------------------------------------------------------------------
void advapi32_RegCreateKeyTransactedW(Marshaler& m) {
    static bool warned = false;
    if (!warned) {
        warned = true;
        std::fprintf(stderr,
            "[vitreo] UNIMPLEMENTED advapi32!RegCreateKeyTransactedW: "
            "no Kernel Transaction Manager (transaction 0x%llx)\n",
            static_cast<unsigned long long>(m.arg(9)));
    }
    if (const GuestAddr result = m.arg_ptr(7); result != 0) {
        (void)m.write_ptr(result, 0);
    }
    m.set_return(6u /*ERROR_INVALID_HANDLE*/);
}

// -------------------------------------------------------------------------
// RegQueryValueExW(HKEY hKey, LPCWSTR lpValueName, LPDWORD lpReserved,
//                  LPDWORD lpType, LPBYTE lpData, LPDWORD lpcbData)
//   6 args, stdcall_bytes=24
// -------------------------------------------------------------------------
void advapi32_RegQueryValueExW(Marshaler& m, RegistryThunks& thunks) {
    reg_query_value_ex(thunks, m, true);
}

// -------------------------------------------------------------------------
// RegGetValueW(HKEY hKey, LPCWSTR lpSubKey, LPCWSTR lpValue,
//              DWORD dwFlags, LPDWORD pdwType, PVOID pvData,
//              LPDWORD pcbData)
//   7 args, stdcall_bytes=28
// -------------------------------------------------------------------------
void advapi32_RegGetValueW(Marshaler& m, RegistryThunks& thunks) {
    constexpr u32 RRF_ZEROONFAILURE = 0x20000000u;
    const u64 hkey = m.arg(0);
    const std::wstring subkey = read_guest_wstring(m.memory(), m.arg_ptr(1));
    const std::wstring value_name = read_guest_wstring(m.memory(), m.arg_ptr(2));
    const u32 flags = static_cast<u32>(m.arg(3));
    const GuestAddr type_ptr = m.arg_ptr(4);
    const GuestAddr data_ptr = m.arg_ptr(5);
    const GuestAddr size_ptr = m.arg_ptr(6);

    u32 capacity = 0;
    if (size_ptr != 0) capacity = m.read_u32(size_ptr).value_or(0);
    std::vector<u8> data(capacity);
    u32 type = 0;
    u32 size = capacity;
    u32 err = thunks.reg_get_value_w(
        hkey, subkey, value_name, flags, &type,
        data_ptr != 0 ? data.data() : nullptr,
        size_ptr != 0 ? &size : nullptr);

    if (type_ptr != 0) (void)m.write_u32(type_ptr, type);
    if (size_ptr != 0) (void)m.write_u32(size_ptr, size);
    if (err == ERROR_SUCCESS && data_ptr != 0 && size != 0) {
        (void)m.memory().write_bytes(
            data_ptr, reinterpret_cast<const Byte*>(data.data()), size);
    } else if (err != ERROR_SUCCESS && data_ptr != 0 &&
               (flags & RRF_ZEROONFAILURE) != 0) {
        for (u32 i = 0; i < capacity; ++i) (void)m.write_u8(data_ptr + i, 0);
    }

    VITREO_TRACE("[registry] RegGetValueW(0x%llx, \"%ls\", \"%ls\", flags=0x%x) -> err=%u type=%u size=%u\n",
                 static_cast<unsigned long long>(hkey), subkey.c_str(),
                 value_name.c_str(), flags, err, type, size);
    log_registry_query("RegGetValueW", hkey, value_name, err, type,
                       size);
    m.set_return(err);
}

// -------------------------------------------------------------------------
// RegGetValueA(HKEY hKey, LPCSTR lpSubKey, LPCSTR lpValue,
//              DWORD dwFlags, LPDWORD pdwType, PVOID pvData,
//              LPDWORD pcbData)
//   7 args, stdcall_bytes=28
// -------------------------------------------------------------------------
void advapi32_RegGetValueA(Marshaler& m, RegistryThunks& thunks) {
    constexpr u32 RRF_ZEROONFAILURE = 0x20000000u;
    const u64 hkey = m.arg(0);
    const std::string subkey =
        read_guest_astring(m.memory(), m.arg_ptr(1));
    const std::string value_name =
        read_guest_astring(m.memory(), m.arg_ptr(2));
    const u32 flags = static_cast<u32>(m.arg(3));
    const GuestAddr type_ptr = m.arg_ptr(4);
    const GuestAddr data_ptr = m.arg_ptr(5);
    const GuestAddr size_ptr = m.arg_ptr(6);

    u32 capacity = 0;
    if (size_ptr != 0) capacity = m.read_u32(size_ptr).value_or(0);
    std::vector<u8> data(capacity);
    u32 type = 0;
    u32 size = capacity;
    const u32 err = thunks.reg_get_value_a(
        hkey, subkey, value_name, flags, &type,
        data_ptr != 0 ? data.data() : nullptr,
        size_ptr != 0 ? &size : nullptr);

    if (type_ptr != 0) (void)m.write_u32(type_ptr, type);
    if (size_ptr != 0) (void)m.write_u32(size_ptr, size);
    if (err == ERROR_SUCCESS && data_ptr != 0 && size != 0) {
        (void)m.memory().write_bytes(
            data_ptr, reinterpret_cast<const Byte*>(data.data()), size);
    } else if (err != ERROR_SUCCESS && data_ptr != 0 &&
               (flags & RRF_ZEROONFAILURE) != 0) {
        for (u32 i = 0; i < capacity; ++i) {
            (void)m.write_u8(data_ptr + i, 0);
        }
    }

    VITREO_TRACE(
        "[registry] RegGetValueA(0x%llx, \"%s\", \"%s\", "
        "flags=0x%x) -> err=%u type=%u size=%u\n",
        static_cast<unsigned long long>(hkey), subkey.c_str(),
        value_name.c_str(), flags, err, type, size);
    log_registry_query("RegGetValueA", hkey, ansi_to_wide(value_name),
                       err, type, size);
    m.set_return(err);
}

// -------------------------------------------------------------------------
// RegQueryValueExA(HKEY hKey, LPCSTR lpValueName, LPDWORD lpReserved,
//                  LPDWORD lpType, LPBYTE lpData, LPDWORD lpcbData)
//   6 args, stdcall_bytes=24
// -------------------------------------------------------------------------
void advapi32_RegQueryValueExA(Marshaler& m, RegistryThunks& thunks) {
    reg_query_value_ex(thunks, m, false);
}

// -------------------------------------------------------------------------
// RegSetValueExW(HKEY hKey, LPCWSTR lpValueName, DWORD Reserved,
//                DWORD dwType, const BYTE* lpData, DWORD cbData)
//   6 args, stdcall_bytes=24
// -------------------------------------------------------------------------
void advapi32_RegSetValueExW(Marshaler& m, RegistryThunks& thunks) {
    u64 hkey             = m.arg(0);
    GuestAddr name_ptr   = m.arg_ptr(1);
    // arg(2) = reserved
    u32 type             = static_cast<u32>(m.arg(3));
    GuestAddr data_ptr   = m.arg_ptr(4);
    u32 data_size        = static_cast<u32>(m.arg(5));

    std::wstring value_name = read_guest_wstring(m.memory(), name_ptr);

    // Read data from guest memory
    std::vector<u8> host_data(data_size);
    if (data_ptr != 0 && data_size > 0) {
        (void)m.memory().read_bytes(data_ptr,
            reinterpret_cast<Byte*>(host_data.data()), data_size);
    }

    u32 err = thunks.reg_set_value_ex_w(
        hkey, value_name, type, host_data.data(), data_size);
    m.set_return(err);
}

// -------------------------------------------------------------------------
// RegDeleteValueW(HKEY hKey, LPCWSTR lpValueName)
//   2 args, stdcall_bytes=8
// -------------------------------------------------------------------------
void advapi32_RegDeleteValueW(Marshaler& m, RegistryThunks& thunks) {
    u64 hkey           = m.arg(0);
    GuestAddr name_ptr = m.arg_ptr(1);
    std::wstring value_name = read_guest_wstring(m.memory(), name_ptr);
    u32 err = thunks.reg_delete_value_w(hkey, value_name);
    m.set_return(err);
}

// -------------------------------------------------------------------------
// RegSetKeyValueW(HKEY hKey, LPCWSTR lpSubKey, LPCWSTR lpValueName,
//                 DWORD dwType, LPCVOID lpData, DWORD cbData)
//   6 args, stdcall_bytes=24
// -------------------------------------------------------------------------
void advapi32_RegSetKeyValueW(Marshaler& m, RegistryThunks& thunks) {
    u64 hkey             = m.arg(0);
    GuestAddr subkey_ptr = m.arg_ptr(1);
    GuestAddr name_ptr   = m.arg_ptr(2);
    u32 type             = static_cast<u32>(m.arg(3));
    GuestAddr data_ptr   = m.arg_ptr(4);
    u32 data_size        = static_cast<u32>(m.arg(5));

    std::wstring subkey = read_guest_wstring(m.memory(), subkey_ptr);
    std::wstring value_name = read_guest_wstring(m.memory(), name_ptr);

    std::vector<u8> host_data(data_size);
    if (data_ptr != 0 && data_size > 0) {
        (void)m.memory().read_bytes(data_ptr,
            reinterpret_cast<Byte*>(host_data.data()), data_size);
    }

    u32 err = thunks.reg_set_key_value_w(
        hkey, subkey, value_name, type,
        host_data.empty() ? nullptr : host_data.data(), data_size);
    VITREO_TRACE("[registry] RegSetKeyValueW(0x%llx, \"%ls\", \"%ls\", type=%u, size=%u) -> %u\n",
                 static_cast<unsigned long long>(hkey),
                 subkey.c_str(), value_name.c_str(), type, data_size, err);
    m.set_return(err);
}

// -------------------------------------------------------------------------
// RegDeleteKeyValueW(HKEY hKey, LPCWSTR lpSubKey, LPCWSTR lpValueName)
//   3 args, stdcall_bytes=12
// -------------------------------------------------------------------------
void advapi32_RegDeleteKeyValueW(Marshaler& m, RegistryThunks& thunks) {
    u64 hkey             = m.arg(0);
    GuestAddr subkey_ptr = m.arg_ptr(1);
    GuestAddr name_ptr   = m.arg_ptr(2);
    std::wstring subkey = read_guest_wstring(m.memory(), subkey_ptr);
    std::wstring value_name = read_guest_wstring(m.memory(), name_ptr);
    u32 err = thunks.reg_delete_key_value_w(hkey, subkey, value_name);
    VITREO_TRACE("[registry] RegDeleteKeyValueW(0x%llx, \"%ls\", \"%ls\") -> %u\n",
                 static_cast<unsigned long long>(hkey),
                 subkey.c_str(), value_name.c_str(), err);
    m.set_return(err);
}

// -------------------------------------------------------------------------
// RegCloseKey(HKEY hKey)
//   1 arg, stdcall_bytes=4
// -------------------------------------------------------------------------
void advapi32_RegCloseKey(Marshaler& m, RegistryThunks& thunks) {
    u64 hkey = m.arg(0);
    u32 err = thunks.reg_close_key(hkey, m.cpu_is_64bit());
    m.set_return(err);
}

// -------------------------------------------------------------------------
// RegNotifyChangeKeyValue(HKEY, BOOL, DWORD, HANDLE, BOOL)
//   5 args, stdcall_bytes=20
// -------------------------------------------------------------------------
void advapi32_RegNotifyChangeKeyValue(Marshaler& m, RegistryThunks& thunks) {
    const u64 hkey = m.arg(0);
    // BOOL/DWORD parameters are 32-bit: only the low half of the x64
    // register or stack slot is defined (fAsynchronous is on the
    // stack at index 4).
    const bool watch_subtree = m.arg32(1) != 0;
    const u32 filter = m.arg32(2);
    const Handle event = static_cast<Handle>(m.arg(3));
    const bool asynchronous = m.arg32(4) != 0;
    const u32 err = thunks.reg_notify_change_key_value(
        hkey, watch_subtree, filter, event, asynchronous);
    m.set_return(err);
}

// -------------------------------------------------------------------------
// RegFlushKey(HKEY hKey)
//   1 arg, stdcall_bytes=4
//
// The capsule registry is an in-memory store that is serialized to the
// capsule's registry directory before child launch and when the process
// exits. Every value written by RegSetValueEx is therefore already visible
// to any subsequent in-process query. The remaining difference from
// Windows is durability: Vitreo does not write the hive to disk at the
// point of RegFlushKey itself, so changes are lost if the host process is
// killed before either persistence boundary. Validating the handle keeps
// the current supported contract accurate.
// -------------------------------------------------------------------------
void advapi32_RegFlushKey(Marshaler& m, RegistryThunks& thunks) {
    u64 hkey = m.arg(0);
    if (!thunks.is_valid_key(hkey)) {
        VITREO_TRACE("[advapi32] RegFlushKey hkey=0x%llx -> "
                     "ERROR_INVALID_HANDLE\n",
                     static_cast<unsigned long long>(hkey));
        m.set_return(ERROR_INVALID_HANDLE);
        return;
    }
    VITREO_TRACE("[advapi32] RegFlushKey hkey=0x%llx -> ERROR_SUCCESS "
                 "(capsule hive persists before child launch/exit)\n",
                 static_cast<unsigned long long>(hkey));
    m.set_return(ERROR_SUCCESS);
}

// -------------------------------------------------------------------------
// RegEnumKeyExW(HKEY hKey, DWORD dwIndex, LPWSTR lpName,
//               LPDWORD lpcchName, LPDWORD lpReserved,
//               LPWSTR lpClass, LPDWORD lpcchClass,
//               PFILETIME lpftLastWriteTime)
//   8 args, stdcall_bytes=32
// -------------------------------------------------------------------------
void advapi32_RegEnumKeyExW(Marshaler& m, RegistryThunks& thunks) {
    u64 hkey              = m.arg(0);
    u32 index             = static_cast<u32>(m.arg(1));
    GuestAddr name_ptr    = m.arg_ptr(2);
    GuestAddr namelen_ptr = m.arg_ptr(3);

    std::wstring name_out;
    u32 err = thunks.reg_enum_key_ex_w(hkey, index, name_out);

    if (err == ERROR_SUCCESS) {
        // lpcchName is required; Windows rejects a NULL one rather
        // than guessing a buffer size.
        if (namelen_ptr == 0) {
            m.set_return(ERROR_INVALID_PARAMETER);
            return;
        }
        auto nr = m.read_u32(namelen_ptr);
        const u32 max_chars = nr.is_ok() ? nr.value() : 0;

        // Callers probe with a deliberately small buffer and grow on
        // ERROR_MORE_DATA. Verified against Windows: when the name
        // does not fit, the buffer and *lpcchName are both left
        // untouched and the call fails. Truncating and reporting
        // success instead hands back a one-character key name that
        // the caller then uses as if it were real.
        if (name_out.size() + 1 > max_chars) {
            m.set_return(ERROR_MORE_DATA);
            return;
        }
        if (name_ptr != 0) {
            write_guest_wstring(m.memory(), name_ptr, name_out,
                                max_chars);
        }
        // On success lpcchName is the length excluding the NUL.
        (void)m.write_u32(namelen_ptr,
                          static_cast<u32>(name_out.size()));
    }
    m.set_return(err);
}

// -------------------------------------------------------------------------
// RegEnumValueW(HKEY hKey, DWORD dwIndex, LPWSTR lpValueName,
//               LPDWORD lpcchValueName, LPDWORD lpReserved,
//               LPDWORD lpType, LPBYTE lpData, LPDWORD lpcbData)
//   8 args, stdcall_bytes=32
// -------------------------------------------------------------------------
void advapi32_RegEnumValueW(Marshaler& m, RegistryThunks& thunks) {
    reg_enum_value(thunks, m, /*wide=*/true);
}

// -------------------------------------------------------------------------
// RegCreateKeyExA(HKEY hKey, LPCSTR lpSubKey, DWORD Reserved,
//                 LPSTR lpClass, DWORD dwOptions, REGSAM samDesired,
//                 LPSECURITY_ATTRIBUTES lpSA, PHKEY phkResult,
//                 LPDWORD lpdwDisposition)
//   9 args, stdcall_bytes=36
// -------------------------------------------------------------------------
void advapi32_RegCreateKeyExA(Marshaler& m, RegistryThunks& thunks) {
    u64 hkey            = m.arg(0);
    GuestAddr subkey_ptr = m.arg_ptr(1);
    // args 2-4 ignored (reserved, class, options); arg 5 (samDesired)
    // carries the KEY_WOW64_* registry view; arg 6 the new key's security.
    GuestAddr result_ptr = m.arg_ptr(7);
    GuestAddr disp_ptr   = m.arg_ptr(8);

    std::string subkey = read_guest_astring(m.memory(), subkey_ptr);
    u64 result_handle = 0;
    u32 disposition = 0;
    std::vector<u8> creator_sd;
    u32 err = read_creator_sd(m, m.arg_ptr(6), creator_sd);
    if (err == ERROR_SUCCESS) {
        err = thunks.reg_create_key_ex_a(hkey, subkey,
                                         &result_handle, &disposition,
                                         static_cast<u32>(m.arg(5)), &creator_sd);
    }
    if (err == ERROR_SUCCESS && result_ptr != 0) {
        write_guest_hkey(m, result_ptr, result_handle);
    }
    if (err == ERROR_SUCCESS && disp_ptr != 0) {
        (void)m.write_u32(disp_ptr, disposition);
    }
    VITREO_TRACE( "[registry] RegCreateKeyExA(0x%llx, \"%s\", sam=0x%x) -> %u handle=0x%llx\n",
                 hkey, subkey.c_str(), static_cast<u32>(m.arg(5)), err,
                 static_cast<unsigned long long>(result_handle));
    m.set_return(err);
}

// -------------------------------------------------------------------------
// RegOpenKeyA(HKEY hKey, LPCSTR lpSubKey, PHKEY phkResult)
//   3 args, stdcall_bytes=12
// -------------------------------------------------------------------------
void advapi32_RegOpenKeyA(Marshaler& m, RegistryThunks& thunks) {
    u64 hkey     = m.arg(0);
    GuestAddr subkey_ptr = m.arg_ptr(1);
    GuestAddr result_ptr = m.arg_ptr(2);

    std::string subkey_a = read_guest_astring(m.memory(), subkey_ptr);
    u64 result_handle = 0;
    u32 err = thunks.reg_open_key_a(hkey, subkey_a, &result_handle);
    if (err == ERROR_SUCCESS && result_ptr != 0) {
        write_guest_hkey(m, result_ptr, result_handle);
    }
    VITREO_TRACE( "[registry] RegOpenKeyA(0x%llx, \"%s\") -> %u\n",
                 hkey, subkey_a.c_str(), err);
    m.set_return(err);
}

// -------------------------------------------------------------------------
// RegSetValueExA(HKEY hKey, LPCSTR lpValueName, DWORD Reserved,
//                DWORD dwType, const BYTE* lpData, DWORD cbData)
//   6 args, stdcall_bytes=24
// -------------------------------------------------------------------------
void advapi32_RegSetValueExA(Marshaler& m, RegistryThunks& thunks) {
    u64 hkey             = m.arg(0);
    GuestAddr name_ptr   = m.arg_ptr(1);
    // arg(2) = reserved
    u32 type             = static_cast<u32>(m.arg(3));
    GuestAddr data_ptr   = m.arg_ptr(4);
    u32 data_size        = static_cast<u32>(m.arg(5));

    std::string value_name = read_guest_astring(m.memory(), name_ptr);

    // Read data from guest memory
    std::vector<u8> host_data(data_size);
    if (data_ptr != 0 && data_size > 0) {
        (void)m.memory().read_bytes(data_ptr,
            reinterpret_cast<Byte*>(host_data.data()), data_size);
    }

    u32 err = thunks.reg_set_value_ex_a(
        hkey, value_name, type, host_data.data(), data_size);
    VITREO_TRACE( "[registry] RegSetValueExA(0x%llx, \"%s\", type=%u, size=%u) -> %u\n",
                 hkey, value_name.c_str(), type, data_size, err);
    m.set_return(err);
}

// -------------------------------------------------------------------------
// RegDeleteKeyW(HKEY hKey, LPCWSTR lpSubKey)
//   2 args, stdcall_bytes=8
// -------------------------------------------------------------------------
void advapi32_RegDeleteKeyW(Marshaler& m, RegistryThunks& thunks) {
    // Real advapi32 returns ERROR_INVALID_PARAMETER (87) when the
    // root HKEY is NULL.
    if (m.arg(0) == 0) {
        m.set_return(static_cast<u64>(87u));
        return;
    }
    std::wstring subkey;
    if (GuestAddr p = m.arg_ptr(1); p != 0) {
        auto r = m.read_wide_string(p);
        if (r.is_ok()) subkey = ansi_to_wide(r.value());
    }
    u32 err = thunks.reg_delete_key(m.arg(0), subkey);
    VITREO_TRACE("[registry] RegDeleteKeyW(0x%llx, \"%ls\") -> %u\n",
                 static_cast<unsigned long long>(m.arg(0)),
                 subkey.c_str(), err);
    m.set_return(err);
}

// -------------------------------------------------------------------------
// RegDeleteKeyExW(HKEY hKey, LPCWSTR lpSubKey, REGSAM samDesired,
//                 DWORD Reserved)
//   4 args, stdcall_bytes=16
//
// Resolved by GetProcAddress. Callers treat a missing export as fatal.
// The supported contract deletes the key; it is not a feature-probe
// success stub.
// -------------------------------------------------------------------------
void advapi32_RegDeleteKeyExW(Marshaler& m, RegistryThunks& thunks) {
    if (m.arg(0) == 0 || m.arg_ptr(1) == 0) {
        m.set_return(static_cast<u64>(ERROR_INVALID_PARAMETER));
        return;
    }

    std::wstring subkey;
    auto read = m.read_wide_string(m.arg_ptr(1));
    if (read.is_err()) {
        m.set_return(static_cast<u64>(ERROR_INVALID_PARAMETER));
        return;
    }
    subkey = ansi_to_wide(read.value());

    const u32 sam_desired = static_cast<u32>(m.arg(2));
    const u32 reserved = static_cast<u32>(m.arg(3));
    const u32 err = thunks.reg_delete_key_ex(
        m.arg(0), subkey, sam_desired, reserved);
    VITREO_TRACE(
        "[registry] RegDeleteKeyExW(0x%llx, \"%ls\", view=0x%x, reserved=%u) -> %u\n",
        static_cast<unsigned long long>(m.arg(0)), subkey.c_str(),
        sam_desired, reserved, err);
    m.set_return(err);
}

// RegDeleteKeyExA(HKEY, LPCSTR, REGSAM, DWORD) -- stdcall 16.
// Same deletion as RegDeleteKeyExW. The subkey is an ANSI string.
void advapi32_RegDeleteKeyExA(Marshaler& m, RegistryThunks& thunks) {
    if (m.arg(0) == 0 || m.arg_ptr(1) == 0) {
        m.set_return(static_cast<u64>(ERROR_INVALID_PARAMETER));
        return;
    }
    auto read = m.read_ansi_string(m.arg_ptr(1));
    if (read.is_err()) {
        m.set_return(static_cast<u64>(ERROR_INVALID_PARAMETER));
        return;
    }
    const u32 sam_desired = static_cast<u32>(m.arg(2));
    const u32 reserved = static_cast<u32>(m.arg(3));
    const u32 err = thunks.reg_delete_key_ex(
        m.arg(0), ansi_to_wide(read.value()), sam_desired, reserved);
    VITREO_TRACE(
        "[registry] RegDeleteKeyExA(0x%llx, \"%s\", view=0x%x, reserved=%u) -> %u\n",
        static_cast<unsigned long long>(m.arg(0)),
        read.value().c_str(), sam_desired, reserved, err);
    m.set_return(err);
}

// -------------------------------------------------------------------------
// RegDeleteKeyA(HKEY hKey, LPCSTR lpSubKey)
//   2 args, stdcall_bytes=8
//
// Previously unregistered, so it fell through to the missing-export stub
// which pops none of its 8 stdcall bytes and corrupts the guest stack.
// -------------------------------------------------------------------------
void advapi32_RegDeleteKeyA(Marshaler& m, RegistryThunks& thunks) {
    if (m.arg(0) == 0) {
        m.set_return(static_cast<u64>(87u));
        return;
    }
    std::wstring subkey;
    if (GuestAddr p = m.arg_ptr(1); p != 0) {
        auto r = m.read_ansi_string(p);
        if (r.is_ok()) subkey = ansi_to_wide(r.value());
    }
    u32 err = thunks.reg_delete_key(m.arg(0), subkey);
    VITREO_TRACE("[registry] RegDeleteKeyA(0x%llx, \"%ls\") -> %u\n",
                 static_cast<unsigned long long>(m.arg(0)),
                 subkey.c_str(), err);
    m.set_return(err);
}

// LSTATUS RegDeleteTreeA(HKEY hKey, LPCSTR lpSubKey)
// https://learn.microsoft.com/en-us/windows/win32/api/winreg/nf-winreg-regdeletetreea
void advapi32_RegDeleteTreeA(Marshaler& m, RegistryThunks& thunks) {
    if (m.arg(0) == 0) {
        m.set_return(ERROR_INVALID_HANDLE);
        return;
    }
    std::wstring subkey;
    if (GuestAddr p = m.arg_ptr(1); p != 0) {
        auto r = m.read_ansi_string(p);
        if (r.is_ok()) subkey = ansi_to_wide(r.value());
    }
    m.set_return(thunks.reg_delete_tree(m.arg(0), subkey));
}

void advapi32_RegDeleteTreeW(Marshaler& m, RegistryThunks& thunks) {
    if (m.arg(0) == 0) {
        m.set_return(ERROR_INVALID_HANDLE);
        return;
    }
    std::wstring subkey;
    if (GuestAddr p = m.arg_ptr(1); p != 0) {
        auto r = m.read_wide_string(p);
        if (r.is_ok()) subkey = ansi_to_wide(r.value());
    }
    m.set_return(thunks.reg_delete_tree(m.arg(0), subkey));
}

// SDK/export metadata and same-binary Windows oracle, both ABIs.
void advapi32_RegRenameKey(Marshaler& m, RegistryThunks& thunks) {
    std::wstring names[2];
    for (u32 arg = 1; arg <= 2; ++arg) {
        const GuestAddr address = m.arg_ptr(arg);
        if (!address && arg == 2) { m.set_return(ERROR_INVALID_PARAMETER); return; }
        if (!address) continue;
        const usize limit = arg == 2 ? reg_rename_contract::max_new_name_utf16_units + 1 : 32768;
        bool terminated = false;
        for (usize i = 0; i <= limit; ++i) {
            auto ch = m.read_u16(address + i * 2);
            if (ch.is_err()) { m.set_return(ERROR_NOACCESS); return; }
            if (!ch.value()) { terminated = true; break; }
            names[arg - 1].push_back(static_cast<wchar_t>(ch.value()));
        }
        if (!terminated) { m.set_return(ERROR_INVALID_PARAMETER); return; }
    }
    m.set_return(thunks.reg_rename_key(m.arg(0), names[0], names[1]));
}

// LONG RegDisableReflectionKey(HKEY hBase)
// LONG RegEnableReflectionKey(HKEY hBase)
// LONG RegQueryReflectionKey(HKEY hBase, BOOL* bIsReflectionDisabled)
// https://learn.microsoft.com/en-us/windows/win32/api/winreg/nf-winreg-regdisablereflectionkey
// Registry reflection was removed in Windows 7 (Learn, "Registry
// Reflection"). On Windows 11 all three succeed for any handle, even an
// invalid or NULL one, and the query always reports reflection disabled
// (wow64_registry_probe refl_*, x86 and x64 identical).
void advapi32_RegDisableReflectionKey(Marshaler& m) {
    (void)m.arg(0);
    m.set_return(ERROR_SUCCESS);
}

void advapi32_RegEnableReflectionKey(Marshaler& m) {
    (void)m.arg(0);
    m.set_return(ERROR_SUCCESS);
}

void advapi32_RegQueryReflectionKey(Marshaler& m) {
    (void)m.arg(0);
    // A NULL or unwritable output faults inside advapi32 on Windows;
    // report the bad pointer instead of claiming a result.
    const GuestAddr out = m.arg_ptr(1);
    if (out == 0 || m.write_u32(out, 1u /*TRUE*/).is_err()) {
        m.set_return(ERROR_NOACCESS);
        return;
    }
    m.set_return(ERROR_SUCCESS);
}

// -------------------------------------------------------------------------
// RegEnumKeyA(HKEY hKey, DWORD dwIndex, LPSTR lpName, DWORD cchName)
//   4 args, stdcall_bytes=16
//
// The legacy ANSI form of RegEnumKeyEx. It was previously unregistered, so
// it resolved to the generic missing-export stub, which returns
// 0xFFFFFFFF and pops none of its 16 stdcall bytes -- corrupting the guest
// stack on every call.
// -------------------------------------------------------------------------
void advapi32_RegEnumKeyA(Marshaler& m, RegistryThunks& thunks) {
    u64 hkey           = m.arg(0);
    u32 index          = static_cast<u32>(m.arg(1));
    GuestAddr name_ptr = m.arg_ptr(2);
    u32 cch_name       = static_cast<u32>(m.arg(3));

    std::string name_out;
    u32 err = thunks.reg_enum_key_ex_a(hkey, index, name_out);
    if (err == ERROR_SUCCESS && name_ptr != 0) {
        if (name_out.size() + 1 > cch_name) {
            err = ERROR_MORE_DATA;
        } else {
            for (usize i = 0; i < name_out.size(); ++i) {
                (void)m.memory().write_u8(
                    name_ptr + static_cast<GuestAddr>(i),
                    static_cast<u8>(name_out[i]));
            }
            (void)m.memory().write_u8(
                name_ptr + static_cast<GuestAddr>(name_out.size()), 0);
        }
    }
    VITREO_TRACE("[registry] RegEnumKeyA(0x%llx, %u) -> %u \"%s\"\n",
                 static_cast<unsigned long long>(hkey), index, err,
                 name_out.c_str());
    m.set_return(err);
}

// -------------------------------------------------------------------------
// RegEnumKeyW(HKEY hKey, DWORD dwIndex, LPWSTR lpName, DWORD cchName)
//   4 args, stdcall_bytes=16
// -------------------------------------------------------------------------
void advapi32_RegEnumKeyW(Marshaler& m, RegistryThunks& thunks) {
    u64 hkey            = m.arg(0);
    u32 index           = static_cast<u32>(m.arg(1));
    GuestAddr name_ptr  = m.arg_ptr(2);
    u32 cch_name        = static_cast<u32>(m.arg(3));

    std::wstring name_out;
    u32 err = thunks.reg_enum_key_ex_w(hkey, index, name_out);
    if (err == ERROR_SUCCESS && name_ptr != 0) {
        write_guest_wstring(m.memory(), name_ptr, name_out, cch_name);
    }
    m.set_return(err);
}

// LONG RegSetValueW/A(HKEY hKey, LPCTSTR lpSubKey, DWORD dwType,
//                     LPCTSTR lpData, DWORD cbData)
// Sets the default value of lpSubKey (created when missing, nested paths
// included; NULL or "" is hKey itself) to the string lpData as REG_SZ.
// Measured (m1e_advapi32_probe regset rows): dwType other than REG_SZ and
// a NULL lpData are ERROR_INVALID_PARAMETER before any key is touched;
// cbData is ignored -- the stored size is the string's, terminator
// included; the A form converts through the ANSI code page and stores
// UTF-16; the last error is untouched.
void reg_set_value(RegistryThunks& thunks, Marshaler& m, bool wide) {
    constexpr u32 kRegSz = 1;
    const u64 hkey = m.arg(0);
    const GuestAddr subkey_ptr = m.arg_ptr(1);
    const u32 type = static_cast<u32>(m.arg(2));
    const GuestAddr data_ptr = m.arg_ptr(3);
    (void)m.arg(4);
    if (type != kRegSz || data_ptr == 0) {
        m.set_return(ERROR_INVALID_PARAMETER);
        return;
    }
    if (hkey == 0) {
        m.set_return(ERROR_INVALID_HANDLE);
        return;
    }
    std::wstring subkey;
    std::vector<u16> text;
    if (wide) {
        if (subkey_ptr != 0) subkey = read_guest_wstring(m.memory(), subkey_ptr);
        for (u64 i = 0;; ++i) {
            auto c = m.memory().read_u16(data_ptr + i * 2);
            if (c.is_err() || c.value() == 0) break;
            text.push_back(c.value());
        }
    } else {
        const auto to_utf16 = [](const std::string& a) {
            std::vector<u16> w(a.size() + 1);
            const auto r = codepage::multi_byte_to_wide(
                codepage::ansi_code_page(), 0, reinterpret_cast<const u8*>(a.data()),
                a.size(), w.data(), w.size());
            w.resize(a.empty() ? 0 : r.count);
            return w;
        };
        if (subkey_ptr != 0) {
            for (u16 c : to_utf16(read_guest_astring(m.memory(), subkey_ptr))) {
                subkey.push_back(static_cast<wchar_t>(c));
            }
        }
        text = to_utf16(read_guest_astring(m.memory(), data_ptr));
    }
    text.push_back(0);
    std::vector<u8> bytes(text.size() * 2);
    for (usize i = 0; i < text.size(); ++i) {
        bytes[i * 2] = static_cast<u8>(text[i] & 0xFF);
        bytes[i * 2 + 1] = static_cast<u8>(text[i] >> 8);
    }
    m.set_return(thunks.reg_set_key_value_w(hkey, subkey, L"", kRegSz, bytes.data(),
                                            static_cast<u32>(bytes.size())));
}

void advapi32_RegSetValueW(Marshaler& m, RegistryThunks& thunks) {
    reg_set_value(thunks, m, true);
}

void advapi32_RegSetValueA(Marshaler& m, RegistryThunks& thunks) {
    reg_set_value(thunks, m, false);
}

// Shutdown family (winreg.h). Learn: the caller needs SE_SHUTDOWN_NAME
// enabled (SE_REMOTE_SHUTDOWN_NAME for another machine); the BOOL forms
// fail with FALSE and GetLastError, InitiateShutdown returns
// ERROR_ACCESS_DENIED for a caller without the privilege. A guest never
// shuts down, restarts or stops the shutdown of the Mac, so every call is
// that refusal: ERROR_PRIVILEGE_NOT_HELD for the BOOL forms. Never
// measured on winoracle (a probe calling them took it offline once).
void refuse_shutdown(Marshaler& m, const char* api, bool dword_result) {
    static std::once_flag once;
    std::call_once(once, [] {
        std::fprintf(stderr, "[vitreo] UNIMPLEMENTED advapi32!InitiateSystemShutdown*: "
                             "host shutdown is never performed\n");
    });
    VITREO_TRACE("[advapi32] %s -> refused (no host shutdown)\n", api);
    if (dword_result) {
        m.set_return(5u);  // ERROR_ACCESS_DENIED
        return;
    }
    set_last_error(1314u);  // ERROR_PRIVILEGE_NOT_HELD
    m.set_return(0);
}

// LSTATUS RegOpenCurrentUser(REGSAM samDesired, PHKEY phkResult) -- 8.
// Learn: a handle to HKEY_CURRENT_USER for the user the thread is
// impersonating (the process's user without impersonation; capsule guests
// run as one user). Measured on Windows 11 (wine_staples_payload_probe
// "-- advapi32"): a new key handle, not the predefined HKEY_CURRENT_USER,
// that opens subkeys and is closed with RegCloseKey; samDesired 0 ->
// ERROR_ACCESS_DENIED; a NULL phkResult -> ERROR_INVALID_PARAMETER.
void advapi32_RegOpenCurrentUser(Marshaler& m, RegistryThunks& thunks) {
    const u32 sam = m.arg32(0);
    const GuestAddr result_ptr = m.arg_ptr(1);
    constexpr u64 kHkeyCurrentUser = 0x80000001u;
    if (result_ptr == 0) {
        m.set_return(87u);
        return;
    }
    if (sam == 0) {
        m.set_return(5u);
        return;
    }
    u64 handle = 0;
    const u32 err = thunks.reg_open_key_ex_w(kHkeyCurrentUser, std::wstring(), 0, sam, &handle);
    if (err == 0) write_guest_hkey(m, result_ptr, handle);
    m.set_return(err);
}

// LSTATUS RegLoadKeyW(HKEY hKey, LPCWSTR lpSubKey, LPCWSTR lpFile) -- 12.
// LSTATUS RegUnLoadKeyW(HKEY hKey, LPCWSTR lpSubKey) -- 8.
// Learn: loading or unloading a hive needs SE_RESTORE_NAME and
// SE_BACKUP_NAME. Measured on Windows 11 (wine_staples_payload_probe): a
// NULL lpSubKey or lpFile -> ERROR_INVALID_PARAMETER. The capsule registry
// has no loadable hive files, so every other call is the refusal a caller
// without those privileges gets: ERROR_PRIVILEGE_NOT_HELD (loudly).
void refuse_hive(Marshaler& m, const char* api) {
    static std::once_flag once;
    std::call_once(once, [api] {
        std::fprintf(stderr, "[vitreo] UNIMPLEMENTED advapi32!%s: no registry hive files in the capsule; "
                             "ERROR_PRIVILEGE_NOT_HELD\n", api);
    });
    m.set_return(1314u);
}

void advapi32_RegLoadKeyW(Marshaler& m) {
    (void)m.arg(0);
    if (m.arg_ptr(1) == 0 || m.arg_ptr(2) == 0) {
        m.set_return(87u);
        return;
    }
    refuse_hive(m, "RegLoadKeyW");
}

// LSTATUS RegSaveKeyW(HKEY hKey, LPCWSTR lpFile, LPSECURITY_ATTRIBUTES lpSecurityAttributes)
// (Learn RegSaveKeyW; tools/oracle_probe/regsavekey_probe.c, x86 = x64):
// a NULL lpFile is ERROR_INVALID_PARAMETER; Windows then creates the file
// (an existing one is ERROR_ALREADY_EXISTS), checks SE_BACKUP_NAME
// (ERROR_PRIVILEGE_NOT_HELD, the empty file left behind) and the key
// (ERROR_INVALID_HANDLE), and writes a "regf" hive. Vitreo writes no hive
// files: past the NULL check it is ERROR_PRIVILEGE_NOT_HELD, logged, with
// no file created.
void advapi32_RegSaveKeyW(Marshaler& m) {
    (void)m.arg(0);
    const GuestAddr file = m.arg_ptr(1);
    (void)m.arg_ptr(2);
    if (file == 0) {
        m.set_return(87u);
        return;
    }
    refuse_hive(m, "RegSaveKeyW");
}

// LSTATUS RegRestoreKeyW(HKEY hKey, LPCWSTR lpFile, DWORD dwFlags) -- 12.
// LSTATUS RegReplaceKeyW(HKEY hKey, LPCWSTR lpSubKey, LPCWSTR lpNewFile,
//                        LPCWSTR lpOldFile) -- 16.
// Learn: both read a registry hive file and need SE_RESTORE_NAME and
// SE_BACKUP_NAME. Like RegLoadKeyW: a missing file name is
// ERROR_INVALID_PARAMETER; the capsule registry has no hive files, so every
// other call is the refusal of a caller without those privileges
// (ERROR_PRIVILEGE_NOT_HELD, logged once).
void advapi32_RegRestoreKeyW(Marshaler& m) {
    (void)m.arg(0);
    if (m.arg_ptr(1) == 0) {
        m.set_return(87u);
        return;
    }
    refuse_hive(m, "RegRestoreKeyW");
}

void advapi32_RegReplaceKeyW(Marshaler& m) {
    (void)m.arg(0);
    if (m.arg_ptr(2) == 0 || m.arg_ptr(3) == 0) {
        m.set_return(87u);
        return;
    }
    refuse_hive(m, "RegReplaceKeyW");
}

void advapi32_RegUnLoadKeyW(Marshaler& m) {
    (void)m.arg(0);
    if (m.arg_ptr(1) == 0) {
        m.set_return(87u);
        return;
    }
    refuse_hive(m, "RegUnLoadKeyW");
}

void advapi32_InitiateSystemShutdownA(Marshaler& m) {
    refuse_shutdown(m, "InitiateSystemShutdownA", false);
}

void advapi32_InitiateSystemShutdownW(Marshaler& m) {
    refuse_shutdown(m, "InitiateSystemShutdownW", false);
}

void advapi32_InitiateSystemShutdownExA(Marshaler& m) {
    refuse_shutdown(m, "InitiateSystemShutdownExA", false);
}

void advapi32_InitiateSystemShutdownExW(Marshaler& m) {
    refuse_shutdown(m, "InitiateSystemShutdownExW", false);
}

void advapi32_AbortSystemShutdownA(Marshaler& m) {
    refuse_shutdown(m, "AbortSystemShutdownA", false);
}

void advapi32_AbortSystemShutdownW(Marshaler& m) {
    refuse_shutdown(m, "AbortSystemShutdownW", false);
}

void advapi32_InitiateShutdownA(Marshaler& m) {
    refuse_shutdown(m, "InitiateShutdownA", true);
}

void advapi32_InitiateShutdownW(Marshaler& m) {
    refuse_shutdown(m, "InitiateShutdownW", true);
}

// RegQueryValueA(hKey, lpSubKey, lpData, lpcbData) → LONG
void advapi32_RegQueryValueA(Marshaler& m) {
    (void)m.arg(0); (void)m.arg(1); (void)m.arg(2); (void)m.arg(3);
    m.set_return(2u); // ERROR_FILE_NOT_FOUND -- key not found
}

// -------------------------------------------------------------------------
// RegQueryValueW(HKEY hKey, LPCWSTR lpSubKey, LPWSTR lpData, PLONG lpcbData)
//   4 args, stdcall_bytes=16
// -------------------------------------------------------------------------
void advapi32_RegQueryValueW(Marshaler& m, RegistryThunks& thunks) {
    u64 hkey            = m.arg(0);
    GuestAddr subkey_ptr = m.arg_ptr(1);
    GuestAddr data_ptr  = m.arg_ptr(2);
    GuestAddr size_ptr  = m.arg_ptr(3);

    std::wstring subkey = read_guest_wstring(m.memory(), subkey_ptr);

    u32 buf_size = 0;
    if (size_ptr != 0) {
        auto sr = m.read_u32(size_ptr);
        if (sr.is_ok()) buf_size = sr.value();
    }

    std::vector<u8> host_buf(buf_size);
    u32 data_size = buf_size;
    u32 err = thunks.reg_query_value_w(hkey, subkey,
                                       data_ptr != 0 ? host_buf.data() : nullptr,
                                       &data_size);
    if (err == ERROR_SUCCESS && data_ptr != 0 && data_size > 0) {
        u32 copy_len = (data_size <= buf_size) ? data_size : buf_size;
        (void)m.memory().write_bytes(data_ptr,
            reinterpret_cast<const Byte*>(host_buf.data()), copy_len);
    }
    if (size_ptr != 0) {
        (void)m.write_u32(size_ptr, data_size);
    }
    VITREO_TRACE("[registry] RegQueryValueW(0x%llx, \"%ls\") -> %u\n",
                 (unsigned long long)hkey, subkey.c_str(), err);
    m.set_return(err);
}

// -------------------------------------------------------------------------
// RegEnumKeyExA(HKEY hKey, DWORD dwIndex, LPSTR lpName,
//               LPDWORD lpcchName, LPDWORD lpReserved,
//               LPSTR lpClass, LPDWORD lpcchClass,
//               PFILETIME lpftLastWriteTime)
//   8 args, stdcall_bytes=32
// -------------------------------------------------------------------------
void advapi32_RegEnumKeyExA(Marshaler& m, RegistryThunks& thunks) {
    u64 hkey              = m.arg(0);
    u32 index             = static_cast<u32>(m.arg(1));
    GuestAddr name_ptr    = m.arg_ptr(2);
    GuestAddr namelen_ptr = m.arg_ptr(3);

    std::string name_out;
    u32 err = thunks.reg_enum_key_ex_a(hkey, index, name_out);

    if (err == ERROR_SUCCESS) {
        if (namelen_ptr == 0) {
            m.set_return(ERROR_INVALID_PARAMETER);
            return;
        }
        auto nr = m.read_u32(namelen_ptr);
        const u32 max_chars = nr.is_ok() ? nr.value() : 0;
        // Same small-buffer contract as the wide variant: fail with
        // ERROR_MORE_DATA rather than truncating the name.
        if (name_out.size() + 1 > max_chars) {
            m.set_return(ERROR_MORE_DATA);
            return;
        }
        const u32 n = static_cast<u32>(name_out.size());
        if (name_ptr != 0) {
            for (u32 i = 0; i < n; ++i) {
                (void)m.write_u8(name_ptr + i,
                                 static_cast<u8>(name_out[i]));
            }
            (void)m.write_u8(name_ptr + n, 0);
        }
        (void)m.write_u32(namelen_ptr, n);
    }
    m.set_return(err);
}

// -------------------------------------------------------------------------
// RegQueryInfoKeyA(HKEY hKey, LPSTR lpClass, LPDWORD lpcchClass,
//   LPDWORD lpReserved, LPDWORD lpcSubKeys, LPDWORD lpcbMaxSubKeyLen,
//   LPDWORD lpcbMaxClassLen, LPDWORD lpcValues, LPDWORD lpcbMaxValueNameLen,
//   LPDWORD lpcbMaxValueLen, LPDWORD lpcbSecurityDescriptor,
//   PFILETIME lpftLastWriteTime)
//   12 args, stdcall_bytes=48
// -------------------------------------------------------------------------
void advapi32_RegQueryInfoKeyA(Marshaler& m, RegistryThunks& thunks) {
    reg_query_info_key(thunks, m, /*wide=*/false);
}

// -------------------------------------------------------------------------
// RegOpenKeyW(HKEY hKey, LPCWSTR lpSubKey, PHKEY phkResult)
//   3 args, stdcall_bytes=12
// -------------------------------------------------------------------------
void advapi32_RegOpenKeyW(Marshaler& m, RegistryThunks& thunks) {
    u64 hkey            = m.arg(0);
    GuestAddr subkey_ptr = m.arg_ptr(1);
    GuestAddr result_ptr = m.arg_ptr(2);

    std::wstring subkey = read_guest_wstring(m.memory(), subkey_ptr);
    u64 result_handle = 0;
    u32 err = thunks.reg_open_key_w(hkey, subkey, &result_handle);
    if (err == ERROR_SUCCESS && result_ptr != 0) {
        write_guest_hkey(m, result_ptr, result_handle);
    }
    VITREO_TRACE("[registry] RegOpenKeyW(0x%llx, \"%ls\") -> %u\n",
                 (unsigned long long)hkey, subkey.c_str(), err);
    m.set_return(err);
}

// -------------------------------------------------------------------------
// RegDeleteValueA(HKEY hKey, LPCSTR lpValueName)
//   2 args, stdcall_bytes=8
// -------------------------------------------------------------------------
void advapi32_RegDeleteValueA(Marshaler& m, RegistryThunks& thunks) {
    u64 hkey           = m.arg(0);
    GuestAddr name_ptr = m.arg_ptr(1);
    std::string value_name_a = read_guest_astring(m.memory(), name_ptr);
    std::wstring value_name  = ansi_to_wide(value_name_a);
    u32 err = thunks.reg_delete_value_w(hkey, value_name);
    VITREO_TRACE("[registry] RegDeleteValueA(0x%llx, \"%s\") -> %u\n",
                 (unsigned long long)hkey, value_name_a.c_str(), err);
    m.set_return(err);
}

// -------------------------------------------------------------------------
// RegQueryInfoKeyW -- wide variant (see reg_query_info_key)
//   12 args, stdcall_bytes=48
// -------------------------------------------------------------------------
void advapi32_RegQueryInfoKeyW(Marshaler& m, RegistryThunks& thunks) {
    reg_query_info_key(thunks, m, /*wide=*/true);
}

// -------------------------------------------------------------------------
// RegEnumValueA(HKEY hKey, DWORD dwIndex, LPSTR lpValueName,
//               LPDWORD lpcchValueName, LPDWORD lpReserved,
//               LPDWORD lpType, LPBYTE lpData, LPDWORD lpcbData)
//   8 args, stdcall_bytes=32
// -------------------------------------------------------------------------
void advapi32_RegEnumValueA(Marshaler& m, RegistryThunks& thunks) {
    reg_enum_value(thunks, m, /*wide=*/false);
}

// -------------------------------------------------------------------------
// RegCreateKeyA(HKEY hKey, LPCSTR lpSubKey, PHKEY phkResult)
//   3 args, stdcall_bytes=12
// Legacy 16-bit-style API; forward to the Ex variant via thunks.
// -------------------------------------------------------------------------
void advapi32_RegCreateKeyA(Marshaler& m, RegistryThunks& thunks) {
    u64 hkey            = m.arg(0);
    GuestAddr subkey_ptr = m.arg_ptr(1);
    GuestAddr result_ptr = m.arg_ptr(2);

    std::string subkey_a = read_guest_astring(m.memory(), subkey_ptr);
    std::wstring subkey  = ansi_to_wide(subkey_a);
    u64 result_handle = 0;
    u32 disposition = 0;
    u32 err = thunks.reg_create_key_ex_w(hkey, subkey,
                                          &result_handle, &disposition,
                                          reg_rename_contract::MAXIMUM_ALLOWED);
    if (err == ERROR_SUCCESS && result_ptr != 0) {
        write_guest_hkey(m, result_ptr, result_handle);
    }
    VITREO_TRACE("[registry] RegCreateKeyA(0x%llx, \"%s\") -> %u handle=0x%llx\n",
                 (unsigned long long)hkey, subkey_a.c_str(), err,
                 (unsigned long long)result_handle);
    m.set_return(err);
}

// -------------------------------------------------------------------------
// RegCreateKeyW(HKEY hKey, LPCWSTR lpSubKey, PHKEY phkResult)
//   3 args, stdcall_bytes=12
// Learn: "This function is provided only for compatibility with 16-bit
// versions of Windows" and behaves as RegCreateKeyEx with Reserved 0, no
// class, REG_OPTION_NON_VOLATILE and MAXIMUM_ALLOWED access; it has no
// disposition out-parameter, and it returns ERROR_SUCCESS or a nonzero
// system error code (not a BOOL). A NULL or empty lpSubKey opens hKey
// itself, which reg_create_key_ex_w already models.
// -------------------------------------------------------------------------
void advapi32_RegCreateKeyW(Marshaler& m, RegistryThunks& thunks) {
    u64 hkey             = m.arg(0);
    GuestAddr subkey_ptr = m.arg_ptr(1);
    GuestAddr result_ptr = m.arg_ptr(2);

    std::wstring subkey = read_guest_wstring(m.memory(), subkey_ptr);
    u64 result_handle = 0;
    u32 disposition = 0;
    u32 err = thunks.reg_create_key_ex_w(hkey, subkey,
                                          &result_handle, &disposition,
                                          reg_rename_contract::MAXIMUM_ALLOWED);
    if (err == ERROR_SUCCESS && result_ptr != 0) {
        write_guest_hkey(m, result_ptr, result_handle);
    }
    VITREO_TRACE("[registry] RegCreateKeyW(0x%llx, \"%ls\") -> %u handle=0x%llx\n",
                 (unsigned long long)hkey, subkey.c_str(), err,
                 (unsigned long long)result_handle);
    m.set_return(err);
}

// RegSetKeyValueA -- the convenience wrapper: open (creating) the subkey,
// write the value, close. Windows documents it as exactly that sequence,
// so it is implemented as that sequence rather than refused.
void advapi32_RegSetKeyValueA(Marshaler& m, RegistryThunks& thunks) {
    const u64 hkey = m.arg(0);
    const GuestAddr subkey_ptr = m.arg_ptr(1);
    const GuestAddr name_ptr = m.arg_ptr(2);
    const u32 type = static_cast<u32>(m.arg(3));
    const GuestAddr data_ptr = m.arg_ptr(4);
    const u32 data_size = static_cast<u32>(m.arg(5));

    const std::string subkey =
        subkey_ptr == 0 ? std::string()
                        : read_guest_astring(m.memory(), subkey_ptr);
    const std::string value_name =
        name_ptr == 0 ? std::string()
                      : read_guest_astring(m.memory(), name_ptr);
    std::vector<u8> host_data(data_size);
    if (data_ptr != 0 && data_size > 0) {
        (void)m.memory().read_bytes(
            data_ptr, reinterpret_cast<Byte*>(host_data.data()),
            data_size);
    }

    u64 target = hkey;
    bool opened = false;
    if (!subkey.empty()) {
        u64 created = 0;
        u32 disposition = 0;
        const u32 err = thunks.reg_create_key_ex_a(
            hkey, subkey, &created, &disposition);
        if (err != 0) {
            m.set_return(err);
            return;
        }
        target = created;
        opened = true;
    }
    const u32 err = thunks.reg_set_value_ex_a(
        target, value_name, type, host_data.data(), data_size);
    if (opened) (void)thunks.reg_close_key(target);
    VITREO_TRACE(
        "[registry] RegSetKeyValueA(0x%llx, \"%s\", \"%s\", type=%u, "
        "size=%u) -> %u\n",
        static_cast<unsigned long long>(hkey), subkey.c_str(),
        value_name.c_str(), type, data_size, err);
    m.set_return(err);
}

// LSTATUS RegLoadMUIStringW(HKEY hKey, LPCWSTR pszValue, LPWSTR pszOutBuf,
//     DWORD cbOutBuf, LPDWORD pcbData, DWORD Flags, LPCWSTR pszDirectory)
//
// Learn RegLoadMUIStringW; measured on Windows 11 (tools/oracle_probe/
// gimp_misc_probe.c, tests/oracle_data/gimp_misc_probe{32,64}.expected,
// x86 = x64):
//  - ERROR_INVALID_PARAMETER for a NULL key, an odd cbOutBuf, a NULL buffer
//    with a nonzero size, Flags other than 0 / REG_MUI_STRING_TRUNCATE, and
//    TRUNCATE together with pcbData; an unknown key is ERROR_INVALID_HANDLE.
//  - A missing value is ERROR_FILE_NOT_FOUND and a value that is not
//    REG_SZ / REG_EXPAND_SZ ERROR_INVALID_DATA, the last error untouched.
//  - The string must be an indirect "@module,-id" string: a plain string,
//    a missing comma or a non-negative id is ERROR_INVALID_DATA; a relative
//    module is looked for only in pszDirectory; a module or id that cannot
//    be found is ERROR_FILE_NOT_FOUND. From here the result is also the
//    last error.
//  - The result is NUL-terminated; *pcbData is the byte count it needs. A
//    buffer too small (NULL included) is ERROR_MORE_DATA with *pcbData set;
//    with TRUNCATE the string is cut to fit and the call succeeds.
void advapi32_RegLoadMUIStringW(Marshaler& m, RegistryThunks& thunks) {
    constexpr u32 REG_MUI_STRING_TRUNCATE = 1;
    const u64 key = m.arg(0);
    const GuestAddr value_ptr = m.arg_ptr(1), out = m.arg_ptr(2);
    const u32 capacity = m.arg32(3);
    const GuestAddr pcb = m.arg_ptr(4);
    const u32 flags = m.arg32(5);
    const GuestAddr dir_ptr = m.arg_ptr(6);
    if ((out == 0 && capacity != 0) || (capacity & 1) != 0 || (flags & ~REG_MUI_STRING_TRUNCATE) != 0 ||
        ((flags & REG_MUI_STRING_TRUNCATE) != 0 && pcb != 0) || key == 0) {
        m.set_return(ERROR_INVALID_PARAMETER);
        return;
    }
    const auto read_wide = [&](GuestAddr p) {
        std::u16string text;
        for (usize i = 0; p != 0; ++i) {
            const auto unit = m.read_u16(p + i * 2);
            if (unit.is_err() || unit.value() == 0) break;
            text.push_back(static_cast<char16_t>(unit.value()));
        }
        return text;
    };
    std::wstring name;
    for (char16_t c : read_wide(value_ptr)) name.push_back(static_cast<wchar_t>(c));
    u32 type = REG_NONE, size = 0;
    u32 err = thunks.reg_query_value_ex_w(key, name, &type, nullptr, &size);
    if (err != ERROR_SUCCESS) {
        m.set_return(err);
        return;
    }
    if (type != REG_SZ && type != REG_EXPAND_SZ) {
        m.set_return(error_codes::ERROR_INVALID_DATA);
        return;
    }
    std::vector<u8> data(size);
    u32 got = size;
    err = size ? thunks.reg_query_value_ex_w(key, name, &type, data.data(), &got) : ERROR_SUCCESS;
    if (err != ERROR_SUCCESS) {
        m.set_return(err);
        return;
    }
    std::u16string value;
    for (usize i = 0; i + 1 < got; i += 2) {
        const char16_t c = static_cast<char16_t>(data[i] | (data[i + 1] << 8));
        if (c == 0) break;
        value.push_back(c);
    }
    const auto finish = [&](u32 result) {
        set_last_error(result);
        m.set_return(result);
    };
    if (value.empty() || value[0] != u'@') {
        finish(error_codes::ERROR_INVALID_DATA);
        return;
    }
    std::vector<std::u16string> directories;
    if (dir_ptr != 0) directories.push_back(read_wide(dir_ptr));
    const auto loaded = shlwapi_indirect::load_indirect_string(std::u16string_view(value).substr(1), directories);
    if (loaded.error != 0) {
        finish(loaded.error);
        return;
    }
    std::u16string text = loaded.text;
    const u32 needed = static_cast<u32>((text.size() + 1) * 2);
    if (capacity < needed) {
        if ((flags & REG_MUI_STRING_TRUNCATE) == 0 || capacity == 0) {
            if (pcb != 0) (void)m.write_u32(pcb, needed);
            finish(ERROR_MORE_DATA);
            return;
        }
        text.resize(capacity / 2 - 1);
    }
    for (usize i = 0; i < text.size(); ++i) (void)m.write_u16(out + i * 2, text[i]);
    (void)m.write_u16(out + text.size() * 2, 0);
    if (pcb != 0) (void)m.write_u32(pcb, needed);
    finish(ERROR_SUCCESS);
}

constexpr ExportRow<RegistryThunks> kAdvapi32RegistryExports[] = {
    row<RegistryThunks, advapi32_RegLoadMUIStringW>("RegLoadMUIStringW", 0, 28),
    row<RegistryThunks, advapi32_RegConnectRegistryA>("RegConnectRegistryA", 0, 12),
    row<RegistryThunks, advapi32_RegConnectRegistryW>("RegConnectRegistryW", 0, 12),
    row<RegistryThunks, advapi32_RegOpenKeyExW>("RegOpenKeyExW", 1, 20),
    row<RegistryThunks, advapi32_RegOpenKeyExA>("RegOpenKeyExA", 2, 20),
    row<RegistryThunks, advapi32_RegCreateKeyExW>("RegCreateKeyExW", 3, 36),
    row<RegistryThunks, advapi32_RegCreateKeyTransactedW>("RegCreateKeyTransactedW", 0, 44),
    row<RegistryThunks, advapi32_RegQueryValueExW>("RegQueryValueExW", 4, 24),
    row<RegistryThunks, advapi32_RegGetValueW>("RegGetValueW", 0, 28),
    row<RegistryThunks, advapi32_RegGetValueA>("RegGetValueA", 0, 28),
    row<RegistryThunks, advapi32_RegQueryValueExA>("RegQueryValueExA", 5, 24),
    row<RegistryThunks, advapi32_RegSetValueExW>("RegSetValueExW", 6, 24),
    row<RegistryThunks, advapi32_RegDeleteValueW>("RegDeleteValueW", 7, 8),
    row<RegistryThunks, advapi32_RegSetKeyValueW>("RegSetKeyValueW", 0, 24),
    row<RegistryThunks, advapi32_RegDeleteKeyValueW>("RegDeleteKeyValueW", 0, 12),
    row<RegistryThunks, advapi32_RegCloseKey>("RegCloseKey", 8, 4),
    row<RegistryThunks, advapi32_RegNotifyChangeKeyValue>("RegNotifyChangeKeyValue", 0, 20),
    row<RegistryThunks, advapi32_RegFlushKey>("RegFlushKey", 0, 4),
    row<RegistryThunks, advapi32_RegEnumKeyExW>("RegEnumKeyExW", 9, 32),
    row<RegistryThunks, advapi32_RegEnumValueW>("RegEnumValueW", 10, 32),
    row<RegistryThunks, advapi32_RegCreateKeyExA>("RegCreateKeyExA", 13, 36),
    row<RegistryThunks, advapi32_RegOpenKeyA>("RegOpenKeyA", 14, 12),
    row<RegistryThunks, advapi32_RegSetValueExA>("RegSetValueExA", 15, 24),
    row<RegistryThunks, advapi32_RegDeleteKeyW>("RegDeleteKeyW", 11, 8),
    row<RegistryThunks, advapi32_RegDeleteKeyExW>("RegDeleteKeyExW", 0, 16),
    row<RegistryThunks, advapi32_RegDeleteKeyExA>("RegDeleteKeyExA", 0, 16),
    row<RegistryThunks, advapi32_RegDeleteKeyA>("RegDeleteKeyA", 0, 8),
    row<RegistryThunks, advapi32_RegDeleteTreeA>("RegDeleteTreeA", 0, 8),
    row<RegistryThunks, advapi32_RegDeleteTreeW>("RegDeleteTreeW", 0, 8),
    row<RegistryThunks, advapi32_RegRenameKey>("RegRenameKey", reg_rename_contract::reg_rename_ordinal64,
        static_cast<u16>(reg_rename_contract::reg_rename_stdcall_bytes)),
    row<RegistryThunks, advapi32_RegDisableReflectionKey>("RegDisableReflectionKey", 0, 4),
    row<RegistryThunks, advapi32_RegEnableReflectionKey>("RegEnableReflectionKey", 0, 4),
    row<RegistryThunks, advapi32_RegQueryReflectionKey>("RegQueryReflectionKey", 0, 8),
    row<RegistryThunks, advapi32_RegEnumKeyA>("RegEnumKeyA", 0, 16),
    row<RegistryThunks, advapi32_RegEnumKeyW>("RegEnumKeyW", 12, 16),
    row<RegistryThunks, advapi32_RegSetValueW>("RegSetValueW", 0, 20),
    row<RegistryThunks, advapi32_RegSetValueA>("RegSetValueA", 0, 20),
    row<RegistryThunks, advapi32_InitiateSystemShutdownA>("InitiateSystemShutdownA", 0, 20),
    row<RegistryThunks, advapi32_InitiateSystemShutdownW>("InitiateSystemShutdownW", 0, 20),
    row<RegistryThunks, advapi32_InitiateSystemShutdownExA>("InitiateSystemShutdownExA", 0, 24),
    row<RegistryThunks, advapi32_InitiateSystemShutdownExW>("InitiateSystemShutdownExW", 0, 24),
    row<RegistryThunks, advapi32_AbortSystemShutdownA>("AbortSystemShutdownA", 0, 4),
    row<RegistryThunks, advapi32_AbortSystemShutdownW>("AbortSystemShutdownW", 0, 4),
    row<RegistryThunks, advapi32_InitiateShutdownA>("InitiateShutdownA", 0, 20),
    row<RegistryThunks, advapi32_InitiateShutdownW>("InitiateShutdownW", 0, 20),
    row<RegistryThunks, advapi32_RegQueryValueA>("RegQueryValueA", 0, 16),
    row<RegistryThunks, advapi32_RegQueryValueW>("RegQueryValueW", 16, 16),
    row<RegistryThunks, advapi32_RegEnumKeyExA>("RegEnumKeyExA", 17, 32),
    row<RegistryThunks, advapi32_RegQueryInfoKeyA>("RegQueryInfoKeyA", 18, 48),
    row<RegistryThunks, advapi32_RegOpenKeyW>("RegOpenKeyW", 19, 12),
    row<RegistryThunks, advapi32_RegDeleteValueA>("RegDeleteValueA", 0, 8),
    row<RegistryThunks, advapi32_RegQueryInfoKeyW>("RegQueryInfoKeyW", 0, 48),
    row<RegistryThunks, advapi32_RegEnumValueA>("RegEnumValueA", 0, 32),
    row<RegistryThunks, advapi32_RegCreateKeyA>("RegCreateKeyA", 0, 12),
    row<RegistryThunks, advapi32_RegCreateKeyW>("RegCreateKeyW", 0, 12),
    row<RegistryThunks, advapi32_RegSetKeyValueA>("RegSetKeyValueA", 0, 24),
    row<RegistryThunks, advapi32_RegOpenCurrentUser>("RegOpenCurrentUser", 0, 8),
    row<RegistryThunks, advapi32_RegLoadKeyW>("RegLoadKeyW", 0, 12),
    row<RegistryThunks, advapi32_RegSaveKeyW>("RegSaveKeyW", 0, 12),
    row<RegistryThunks, advapi32_RegUnLoadKeyW>("RegUnLoadKeyW", 0, 8),
    // Appended so earlier entries keep their thunk addresses.
    row<RegistryThunks, advapi32_RegRestoreKeyW>("RegRestoreKeyW", 0, 12),
    row<RegistryThunks, advapi32_RegReplaceKeyW>("RegReplaceKeyW", 0, 16),
};

} // namespace


// =============================================================================
// DLL Export Factory
// =============================================================================

DllExports create_advapi32_registry_thunks(RegistryThunks& thunks) {
    DllExports exports;
    append_rows(exports, kAdvapi32RegistryExports, thunks);
    return exports;
}

} // namespace vitreo::winapi::advapi32
