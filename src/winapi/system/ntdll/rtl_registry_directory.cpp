// SPDX-License-Identifier: LGPL-2.1-only

/// @file rtl_registry_directory.cpp
/// @brief RtlQueryRegistryValues(Ex), RtlCheckRegistryKey,
///        RtlSetCurrentDirectory_U and RtlGet/SetCurrentTransaction.
///
/// Contract: Learn (wdm.h RtlQueryRegistryValues / RtlQueryRegistryValuesEx /
/// RtlCheckRegistryKey, RTL_QUERY_REGISTRY_TABLE; ntifs/winternl
/// RtlSetCurrentDirectory_U; RtlGetCurrentTransaction /
/// RtlSetCurrentTransaction, TEB.CurrentTransactionHandle x64 +0x17B8,
/// x86 +0xFAC). RelativeTo: RTL_REGISTRY_ABSOLUTE (\Registry\Machine\...,
/// \Registry\User\...), SERVICES, CONTROL, WINDOWS_NT, DEVICEMAP, USER,
/// RTL_REGISTRY_HANDLE, | RTL_REGISTRY_OPTIONAL. The table runs until an
/// entry with neither QueryRoutine nor Name; RTL_QUERY_REGISTRY_SUBKEY /
/// TOPKEY move the key the following entries read, REQUIRED makes a missing
/// value STATUS_OBJECT_NAME_NOT_FOUND, DIRECT stores the data at
/// EntryContext (strings into its UNICODE_STRING, allocating when Buffer is
/// NULL; data of at most 4 bytes in place; longer data into the buffer whose
/// negated size is the first LONG), NOEXPAND keeps REG_EXPAND_SZ unexpanded,
/// TYPECHECK compares DefaultType's top byte, DELETE removes the value
/// afterwards. A QueryRoutine entry calls back into the guest, which this
/// host path cannot do: it fails loudly with STATUS_NOT_IMPLEMENTED.

#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/heap/heap.hpp"
#include "winapi/system/ntdll/nt_status.hpp"
#include "winapi/system/ntdll/ntdll_registration_parts.hpp"
#include "winapi/system/ntdll/rtl_registry_directory.hpp"

#include <atomic>
#include <cstdio>
#include <string>
#include <vector>

namespace vitreo::winapi::inline ntdll {

namespace {

constexpr u32 kStatusObjectNameNotFound = 0xC0000034u;
constexpr u32 kStatusObjectTypeMismatch = 0xC0000024u;
constexpr u32 kStatusBufferTooSmall = 0xC0000023u;
constexpr u32 kRtlRegistryHandle = 0x40000000u;
constexpr u32 kRtlRegistryOptional = 0x80000000u;
constexpr u32 kSubkey = 0x01, kTopkey = 0x02, kRequired = 0x04, kNoValue = 0x08,
              kNoExpand = 0x10, kDirect = 0x20, kDelete = 0x40, kTypecheck = 0x100;
constexpr u64 kHklm = 0x80000002u, kHkcu = 0x80000001u, kHku = 0x80000003u;

std::u16string read_wide(Marshaler& m, GuestAddr p) {
    std::u16string s;
    for (; p != 0 && s.size() < 32768; p += 2) {
        const u16 ch = m.read_u16(p).value_or(0);
        if (ch == 0) break;
        s.push_back(static_cast<char16_t>(ch));
    }
    return s;
}

std::wstring to_w(std::u16string_view s) { return std::wstring(s.begin(), s.end()); }

bool starts_ci(std::u16string_view s, std::u16string_view prefix) {
    if (s.size() < prefix.size()) return false;
    for (usize i = 0; i < prefix.size(); ++i) {
        char16_t a = s[i], b = prefix[i];
        if (a >= u'a' && a <= u'z') a = static_cast<char16_t>(a - 32);
        if (b >= u'a' && b <= u'z') b = static_cast<char16_t>(b - 32);
        if (a != b) return false;
    }
    return true;
}

/// The (root key, subkey) RelativeTo + Path names, or false.
bool resolve(u32 relative, std::u16string path, u64& root, std::wstring& subkey) {
    while (!path.empty() && path.front() == u'\\' && relative != 0) path.erase(0, 1);
    const auto join = [](std::u16string_view base, const std::u16string& rest) {
        return to_w(rest.empty() ? std::u16string(base) : std::u16string(base) + u"\\" + rest);
    };
    switch (relative) {
    case 0: {  // RTL_REGISTRY_ABSOLUTE
        constexpr std::u16string_view machine = u"\\Registry\\Machine";
        constexpr std::u16string_view user = u"\\Registry\\User";
        if (starts_ci(path, machine)) {
            root = kHklm;
            std::u16string rest = path.substr(machine.size());
            while (!rest.empty() && rest.front() == u'\\') rest.erase(0, 1);
            subkey = to_w(rest);
            return true;
        }
        if (starts_ci(path, user)) {
            root = kHku;
            std::u16string rest = path.substr(user.size());
            while (!rest.empty() && rest.front() == u'\\') rest.erase(0, 1);
            subkey = to_w(rest);
            return true;
        }
        return false;
    }
    case 1: root = kHklm; subkey = join(u"System\\CurrentControlSet\\Services", path); return true;
    case 2: root = kHklm; subkey = join(u"System\\CurrentControlSet\\Control", path); return true;
    case 3: root = kHklm; subkey = join(u"Software\\Microsoft\\Windows NT\\CurrentVersion", path); return true;
    case 4: root = kHklm; subkey = join(u"Hardware\\DeviceMap", path); return true;
    case 5: root = kHkcu; subkey = to_w(path); return true;
    default: return false;
    }
}

/// Open the key RelativeTo/Path names. @p owned reports whether to close it.
u32 open_base(Marshaler& m, const RtlRegistryServices& reg, u32 relative_to, GuestAddr path_arg,
              u64& key, bool& owned) {
    const u32 relative = relative_to & ~kRtlRegistryOptional;
    owned = false;
    if (relative == kRtlRegistryHandle) {
        key = path_arg;
        return nt_status::STATUS_SUCCESS;
    }
    u64 root = 0;
    std::wstring subkey;
    if (!resolve(relative, read_wide(m, path_arg), root, subkey)) {
        return relative > 5 ? nt_status::STATUS_INVALID_PARAMETER : kStatusObjectNameNotFound;
    }
    if (subkey.empty()) {
        key = root;
        return nt_status::STATUS_SUCCESS;
    }
    if (reg.open_key(root, subkey, key) != 0) return kStatusObjectNameNotFound;
    owned = true;
    return nt_status::STATUS_SUCCESS;
}

GuestAddr heap_alloc(NtdllExtManager& mgr, u64 size) {
    HeapManager* heaps = mgr.heap_manager();
    return heaps == nullptr ? 0 : heaps->heap_alloc(heaps->get_process_heap(), 0, size);
}

/// RTL_QUERY_REGISTRY_DIRECT: store @p data of @p type at @p context.
u32 store_direct(Marshaler& m, NtdllExtManager& mgr, GuestAddr context, u32 type,
                 const std::vector<u8>& data) {
    const bool is64 = m.cpu_is_64bit();
    if (type == 1 || type == 2 || type == 7) {  // REG_SZ / EXPAND_SZ / MULTI_SZ
        // A UNICODE_STRING: the string without its terminator.
        usize bytes = data.size() & ~usize{1};
        if (type != 7) {
            while (bytes >= 2 && data[bytes - 2] == 0 && data[bytes - 1] == 0) bytes -= 2;
        }
        const GuestAddr buffer_field = context + (is64 ? 8u : 4u);
        GuestAddr buffer = is64 ? m.read_u64(buffer_field).value_or(0)
                                : m.read_u32(buffer_field).value_or(0);
        u16 maximum = m.read_u16(context + 2).value_or(0);
        if (buffer == 0) {
            buffer = heap_alloc(mgr, bytes + 2);
            if (buffer == 0) return nt_status::STATUS_NO_MEMORY;
            maximum = static_cast<u16>(bytes + 2);
            (void)m.write_ptr(buffer_field, buffer);
            (void)m.write_u16(context + 2, maximum);
        }
        if (bytes > maximum) return kStatusBufferTooSmall;
        if (bytes != 0) {
            (void)m.memory().write_bytes(buffer, reinterpret_cast<const Byte*>(data.data()), bytes);
        }
        if (bytes + 2 <= maximum) (void)m.write_u16(buffer + bytes, 0);
        (void)m.write_u16(context, static_cast<u16>(bytes));
        return nt_status::STATUS_SUCCESS;
    }
    if (data.size() <= 4) {
        std::vector<u8> padded(data);
        padded.resize(4, 0);
        (void)m.memory().write_bytes(context, reinterpret_cast<const Byte*>(padded.data()), 4);
        return nt_status::STATUS_SUCCESS;
    }
    // Longer data: the first LONG is -(buffer size); the data replaces it.
    const i32 room = static_cast<i32>(m.read_u32(context).value_or(0));
    if (room >= 0 || static_cast<u64>(-static_cast<i64>(room)) < data.size()) return kStatusBufferTooSmall;
    (void)m.memory().write_bytes(context, reinterpret_cast<const Byte*>(data.data()), data.size());
    return nt_status::STATUS_SUCCESS;
}

/// RtlQueryRegistryValues(Ex)(ULONG RelativeTo, PCWSTR Path,
///     PRTL_QUERY_REGISTRY_TABLE QueryTable, PVOID Context, PVOID Environment)
void query_values(Marshaler& m, NtdllExtManager& mgr, const RtlRegistryServices& reg) {
    const u32 relative_to = static_cast<u32>(m.arg(0));
    const GuestAddr path = m.arg_ptr(1);
    const GuestAddr table = m.arg_ptr(2);
    const bool is64 = m.cpu_is_64bit();
    const u32 ptr = is64 ? 8u : 4u;
    const u32 entry_size = is64 ? 56u : 28u;
    u64 base = 0;
    bool owned = false;
    if (const u32 st = open_base(m, reg, relative_to, path, base, owned); st != nt_status::STATUS_SUCCESS) {
        m.set_return(st);
        return;
    }
    u64 current = base;
    bool current_owned = false;
    u32 status = nt_status::STATUS_SUCCESS;
    for (GuestAddr entry = table; status == nt_status::STATUS_SUCCESS; entry += entry_size) {
        const auto read_p = [&](u32 off) {
            return is64 ? m.read_u64(entry + off).value_or(0) : u64{m.read_u32(entry + off).value_or(0)};
        };
        const GuestAddr routine = read_p(0);
        const u32 flags = m.read_u32(entry + ptr).value_or(0);
        const GuestAddr name_ptr = read_p(2 * ptr);
        const GuestAddr context = read_p(3 * ptr);
        const u32 default_type = m.read_u32(entry + 4 * ptr).value_or(0);
        if (routine == 0 && name_ptr == 0 && (flags & (kSubkey | kTopkey)) == 0) break;
        if ((flags & (kSubkey | kTopkey)) != 0) {
            if (current_owned) (void)reg.close_key(current);
            current = base;
            current_owned = false;
            if ((flags & kSubkey) != 0 && name_ptr != 0) {
                u64 sub = 0;
                if (reg.open_key(base, to_w(read_wide(m, name_ptr)), sub) != 0) {
                    status = kStatusObjectNameNotFound;
                    break;
                }
                current = sub;
                current_owned = true;
            }
            if (routine == 0) continue;
        }
        if ((flags & kDirect) == 0 || routine != 0) {
            static std::atomic<bool> reported{false};
            if (!reported.exchange(true)) {
                std::fprintf(stderr, "[vitreo] UNIMPLEMENTED ntdll!RtlQueryRegistryValues: "
                                     "QueryRoutine callback entries\n");
            }
            status = nt_status::STATUS_NOT_IMPLEMENTED;
            break;
        }
        if ((flags & kNoValue) != 0 || name_ptr == 0) {
            status = nt_status::STATUS_INVALID_PARAMETER;
            break;
        }
        const std::wstring name = to_w(read_wide(m, name_ptr));
        u32 type = 0;
        std::vector<u8> data;
        u32 size = 0;
        u32 rc = reg.query_value(current, name, type, data, size, (flags & kNoExpand) == 0);
        if (rc != 0) {
            if ((flags & kRequired) != 0) {
                status = kStatusObjectNameNotFound;
                break;
            }
            // The default value, if the entry gives one.
            if (default_type == 0 || (default_type & 0xFFFFFFu) == 0) continue;
            type = default_type & 0xFFFFFFu;
            const GuestAddr default_data = read_p(5 * ptr);
            u32 length = m.read_u32(entry + 6 * ptr).value_or(0);
            if (length == 0 && (type == 1 || type == 2) && default_data != 0) {
                length = static_cast<u32>(read_wide(m, default_data).size() * 2 + 2);
            }
            data.resize(length);
            if (length != 0) (void)m.memory().read_bytes(default_data, reinterpret_cast<Byte*>(data.data()), length);
        }
        if ((flags & kTypecheck) != 0 && (default_type >> 24) != type) {
            status = kStatusObjectTypeMismatch;
            break;
        }
        status = store_direct(m, mgr, context, type, data);
        if (status == nt_status::STATUS_SUCCESS && (flags & kDelete) != 0) {
            (void)reg.delete_value(current, name);
        }
    }
    if (current_owned) (void)reg.close_key(current);
    if (owned) (void)reg.close_key(base);
    m.set_return(status);
}

// NTSTATUS RtlCheckRegistryKey(ULONG RelativeTo, PWSTR Path)
void check_key(Marshaler& m, const RtlRegistryServices& reg) {
    u64 key = 0;
    bool owned = false;
    const u32 st = open_base(m, reg, static_cast<u32>(m.arg(0)), m.arg_ptr(1), key, owned);
    if (owned) (void)reg.close_key(key);
    m.set_return(st);
}

// NTSTATUS RtlSetCurrentDirectory_U(PUNICODE_STRING PathName)
void set_current_directory(Marshaler& m, const RtlRegistryServices& services) {
    const GuestAddr us = m.arg_ptr(0);
    const u16 bytes = m.read_u16(us).value_or(0);
    const GuestAddr buffer = m.cpu_is_64bit() ? m.read_u64(us + 8).value_or(0) : m.read_u32(us + 4).value_or(0);
    std::string path;
    for (u32 i = 0; i + 1 < bytes + 1u && i < bytes; i += 2) {
        const u16 ch = m.read_u16(buffer + i).value_or(0);
        if (ch < 0x80) {
            path.push_back(static_cast<char>(ch));
        } else if (ch < 0x800) {
            path.push_back(static_cast<char>(0xC0 | (ch >> 6)));
            path.push_back(static_cast<char>(0x80 | (ch & 0x3F)));
        } else {
            path.push_back(static_cast<char>(0xE0 | (ch >> 12)));
            path.push_back(static_cast<char>(0x80 | ((ch >> 6) & 0x3F)));
            path.push_back(static_cast<char>(0x80 | (ch & 0x3F)));
        }
    }
    if (path.starts_with("\\??\\")) path.erase(0, 4);
    const u32 error = services.change_directory(path);
    switch (error) {
    case 0: m.set_return(nt_status::STATUS_SUCCESS); break;
    case 2: m.set_return(kStatusObjectNameNotFound); break;
    case 3: m.set_return(0xC000003Au); break;  // STATUS_OBJECT_PATH_NOT_FOUND
    case 267: m.set_return(0xC0000103u); break;  // STATUS_NOT_A_DIRECTORY
    case 123: m.set_return(0xC0000033u); break;  // STATUS_OBJECT_NAME_INVALID
    case 5: m.set_return(nt_status::STATUS_ACCESS_DENIED); break;
    default: m.set_return(nt_status::STATUS_INVALID_PARAMETER); break;
    }
}

GuestAddr transaction_slot(Marshaler& m, NtdllExtManager& mgr) {
    (void)mgr;
    const GuestAddr teb = current_teb(m);
    return teb == 0 ? 0 : teb + (m.cpu_is_64bit() ? 0x17B8u : 0xFACu);
}

}  // namespace

void append_rtl_registry_directory_exports(NtdllExtManager& mgr, DllExports& exports,
                                           RtlRegistryServices services) {
    auto shared = std::make_shared<RtlRegistryServices>(std::move(services));
    exports.entries.push_back({"RtlQueryRegistryValues", 0,
        [&mgr, shared](Marshaler& m) { query_values(m, mgr, *shared); }, 20});
    exports.entries.push_back({"RtlQueryRegistryValuesEx", 0,
        [&mgr, shared](Marshaler& m) { query_values(m, mgr, *shared); }, 20});
    exports.entries.push_back({"RtlCheckRegistryKey", 0,
        [shared](Marshaler& m) { check_key(m, *shared); }, 8});
    exports.entries.push_back({"RtlSetCurrentDirectory_U", 0,
        [shared](Marshaler& m) { set_current_directory(m, *shared); }, 4});
    // HANDLE RtlGetCurrentTransaction(void) / BOOLEAN RtlSetCurrentTransaction(HANDLE)
    exports.entries.push_back({"RtlGetCurrentTransaction", 0, [&mgr](Marshaler& m) {
        const GuestAddr slot = transaction_slot(m, mgr);
        m.set_return(slot == 0 ? 0 : (m.cpu_is_64bit() ? m.read_u64(slot).value_or(0)
                                                        : m.read_u32(slot).value_or(0)));
    }, 0});
    exports.entries.push_back({"RtlSetCurrentTransaction", 0, [&mgr](Marshaler& m) {
        const GuestAddr slot = transaction_slot(m, mgr);
        m.set_return(slot != 0 && m.write_ptr(slot, m.arg(0)).is_ok() ? 1 : 0);
    }, 4});
}

}  // namespace vitreo::winapi::ntdll
