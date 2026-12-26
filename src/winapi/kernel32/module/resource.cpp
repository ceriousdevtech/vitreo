// SPDX-License-Identifier: LGPL-2.1-only

/// @file resource.cpp
/// @brief Resource lookup and loading APIs.
///
/// FindResourceA/W, FindResourceExA, LoadResource, LockResource, SizeofResource
/// and LoadStringW, and the message-table accessors (message_table_languages /
/// message_table_data).

#include "winapi/kernel32/kernel32_ext.hpp"
#include "winapi/kernel32/kernel32_ext_internal.hpp"
#include "winapi/advapi32/security/security.hpp"
#include "winapi/kernel32/memory/global_local.hpp"
#include "winapi/system/ntdll/vm/memory.hpp"
#include "winapi/system/ntdll/io/file.hpp"
#include "winapi/system/ntdll/vm/file_mapping.hpp"
#include "winapi/kernel32/filesystem/file_search.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/error/nt_status_to_dos.hpp"
#include "winapi/system/ntdll/loader/module.hpp"
#include "winapi/kernel32/process/process.hpp"
#include "winapi/system/ntdll/sync/sync.hpp"
#include "winapi/system/ntdll/sync/critical_section.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "winapi/system/ntdll/thread/thread_suspend.hpp"
#include "winapi/kernel32/memory/virtual_query.hpp"
#include "core/cpu/state/cpu_state.hpp"
#include <vitreo/diagnostics.hpp>
#include "winapi/system/ntdll/ntdll_ext.hpp"
#include "winapi/core/marshaler.hpp"
#include "ipc/ipc_gate.hpp"
#include "ipc/process_handle.hpp"
#include "winapi/kernel32/memory/remote_memory.hpp"
#include "ipc/process_session.hpp"
#include "core/pe/loader/teb_setup.hpp"
#include "core/pe/parser/manifest_info.hpp"
#include "core/pe/parser/pe_parser.hpp"
#include "platform/macos/elevation_authorization.hpp"
#include "windowing/resources/resource_walker.hpp"
#include "capsule/vfs/vfs.hpp"
#include "capsule/vfs/filesystem.hpp"
#include "capsule/vfs/win_path.hpp"
#include "winapi/kernel32/environment/environment.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"
#include "winapi/system/ntdll/nls/codepage_convert.hpp"
#include "winapi/system/ntdll/ldr_resource.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwctype>
#include <fstream>
#include <filesystem>
#include <limits>
#include <mutex>
#include <optional>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>
#include <sys/sysctl.h>
#include <sys/file.h>
#include <sys/resource.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <libproc.h>
#include <sys/statvfs.h>
#include <unistd.h>

namespace vitreo::winapi::inline kernel32 {

// =============================================================================
// Resource
// =============================================================================

// FindResource / FindResourceEx / LoadResource / SizeofResource /
// LockResource. An HRSRC is the address of the IMAGE_RESOURCE_DATA_ENTRY in
// the module's in-memory resource directory; LoadResource and SizeofResource
// read that entry. Contract: Learn (FindResourceW, FindResourceExW,
// LoadResource, SizeofResource, LockResource) and
// tests/oracle_data/resource_api_probe{,.x86}.expected, identical for x86 and
// x64. The directory walk and the entry-range rule are ntdll's
// (ldr_resource.hpp), the layer kernel32 sits on in Windows.

namespace {

/// The Win32 error for a resource-walk status (RtlNtStatusToDosError).
u32 resource_error(u32 status) {
    return rtl_nt_status_to_dos_error(status);
}

/// A FindResource type or name argument (Learn FindResourceW lpName / lpType):
/// MAKEINTRESOURCE, "#<decimal>" ("png/#105"), or a name the walk compares
/// upper-cased ("png(lower)/105", "named(lower)").
ldr::ResourceKey resource_key(std::u16string text) {
    ldr::ResourceKey key;
    if (text.size() > 1 && text[0] == u'#') {
        u32 value = 0;
        bool digits = true;
        for (usize i = 1; i < text.size() && digits; ++i) {
            digits = text[i] >= u'0' && text[i] <= u'9';
            value = value * 10u + static_cast<u32>(text[i] - u'0');
            digits = digits && value <= 0xFFFFu;
        }
        if (digits) {
            key.id = static_cast<u16>(value);
            return key;
        }
    }
    for (char16_t& unit : text) {
        if (unit >= u'a' && unit <= u'z') {
            unit = static_cast<char16_t>(unit - (u'a' - u'A'));
        } else if (unit >= 0x80u) {
            static std::once_flag once;
            std::call_once(once, [] {
                std::fprintf(stderr,
                             "[vitreo] UNIMPLEMENTED kernel32!FindResource: upper-casing "
                             "of non-ASCII resource names (compared as given)\n");
            });
        }
    }
    key.named = true;
    key.name = std::move(text);
    return key;
}

std::optional<ldr::ResourceKey> wide_key(Marshaler& m, GuestAddr value) {
    if ((value >> 16) == 0) {
        ldr::ResourceKey key;
        key.id = static_cast<u16>(value);
        return key;
    }
    std::u16string text;
    for (u32 i = 0; i < 0x8000u; ++i) {
        const auto unit = m.memory().read_u16(value + i * 2u);
        if (unit.is_err()) return std::nullopt;
        if (unit.value() == 0) break;
        text.push_back(static_cast<char16_t>(unit.value()));
    }
    return resource_key(std::move(text));
}

std::optional<ldr::ResourceKey> ansi_key(Marshaler& m, GuestAddr value) {
    if ((value >> 16) == 0) {
        ldr::ResourceKey key;
        key.id = static_cast<u16>(value);
        return key;
    }
    std::vector<u8> bytes;
    for (u32 i = 0; i < 0x10000u; ++i) {
        const auto byte = m.memory().read_u8(value + i);
        if (byte.is_err()) return std::nullopt;
        if (byte.value() == 0) break;
        bytes.push_back(byte.value());
    }
    std::u16string text(bytes.size(), u'\0');
    if (!bytes.empty()) {
        const auto r = codepage::multi_byte_to_wide(
            codepage::kCpAcp, 0, bytes.data(), bytes.size(),
            reinterpret_cast<u16*>(text.data()), text.size());
        text.resize(r.ok() ? r.count : 0);
    }
    return resource_key(std::move(text));
}

}  // namespace

std::optional<ldr::ResourceSection> Kernel32ExtManager::resource_module(GuestAddr hModule) {
    // Learn: a NULL hModule is the module used to create the current process
    // ("rcdata/1 null-module").
    const GuestAddr module = hModule != 0 ? hModule : m_rsrc_image_base;
    if (auto section = ldr::resource_section(m_memory, m_module_manager, module)) {
        return section;
    }
    // The main image as the PE loader recorded it, for a process whose
    // headers are not mapped.
    if (module == m_rsrc_image_base && m_rsrc_rva != 0) {
        const GuestAddr root = m_rsrc_image_base + m_rsrc_rva;
        return ldr::ResourceSection{m_rsrc_image_base, root, m_rsrc_size, root + m_rsrc_size};
    }
    return std::nullopt;
}

GuestAddr Kernel32ExtManager::find_resource(Marshaler& m, GuestAddr hModule,
                                            GuestAddr lpName, GuestAddr lpType,
                                            u16 language, bool wide) {
    const auto section = resource_module(hModule);
    if (!section) {
        set_last_error(error_codes::ERROR_RESOURCE_DATA_NOT_FOUND);  // "find not-image"
        return 0;
    }
    const auto type = wide ? wide_key(m, lpType) : ansi_key(m, lpType);
    const auto name = wide ? wide_key(m, lpName) : ansi_key(m, lpName);
    if (!type || !name) {
        set_last_error(error_codes::ERROR_NOACCESS);
        return 0;
    }
    GuestAddr entry = 0;
    const u32 status = ldr::find_data_entry(m_memory, *section, *type, *name, language, entry);
    if (status != ldr::kStatusSuccess) {
        set_last_error(resource_error(status));
        return 0;
    }
    return entry;
}

void Kernel32ExtManager::impl_FindResourceA(Marshaler& m) {
    // HRSRC FindResourceA(HMODULE hModule, LPCSTR lpName, LPCSTR lpType):
    // FindResourceEx with the neutral language ("rcdata/2(de only)").
    m.set_return(find_resource(m, m.arg_ptr(0), m.arg_ptr(1), m.arg_ptr(2), 0, false));
}

void Kernel32ExtManager::impl_FindResourceExA(Marshaler& m) {
    // HRSRC FindResourceExA(HMODULE hModule, LPCSTR lpType, LPCSTR lpName,
    //                       WORD wLanguage): type precedes name.
    m.set_return(find_resource(m, m.arg_ptr(0), m.arg_ptr(2), m.arg_ptr(1),
                               static_cast<u16>(m.arg(3)), false));
}

void Kernel32ExtManager::impl_FindResourceW(Marshaler& m) {
    // HRSRC FindResourceW(HMODULE hModule, LPCWSTR lpName, LPCWSTR lpType)
    m.set_return(find_resource(m, m.arg_ptr(0), m.arg_ptr(1), m.arg_ptr(2), 0, true));
}

void Kernel32ExtManager::impl_LoadStringW(Marshaler& m) {
    // Learn winuser.h / libloaderapi: int LoadStringW(HINSTANCE, UINT, LPWSTR, int)
    // Missing string → 0. A fail-thunk returning 0xFFFFFFFF is treated as a
    // huge character count and becomes std::bad_alloc.
    const GuestAddr instance = m.arg_ptr(0);
    const u32 id = static_cast<u32>(m.arg(1));
    const GuestAddr buf = m.arg_ptr(2);
    const u32 cch_max = static_cast<u32>(m.arg(3));
    if (buf == 0 || cch_max == 0) {
        m.set_return(0);
        return;
    }

    GuestAddr module_base = m_rsrc_image_base;
    u32 rsrc_rva = m_rsrc_rva;
    u32 rsrc_size = m_rsrc_size;
    if (instance != 0 && instance != m_rsrc_image_base) {
        u32 module_rva = 0;
        u32 module_size = 0;
        GuestAddr untagged = instance;
        if (m_module_manager == nullptr ||
            !m_module_manager->resource_directory_for_base(
                instance, module_rva, module_size, &untagged)) {
            m.set_return(0);
            return;
        }
        module_base = untagged;
        rsrc_rva = module_rva;
        rsrc_size = module_size;
    }
    if (rsrc_rva == 0 || rsrc_size == 0) {
        m.set_return(0);
        return;
    }

    const u16 block_id = static_cast<u16>((id / 16u) + 1u);
    const u16 index_in_block = static_cast<u16>(id % 16u);
    const auto entry = windowing::find_resource(
        m_memory, module_base, rsrc_rva, rsrc_size,
        windowing::RT::STRING, block_id);
    if (!entry.data || entry.size < 2) {
        m.set_return(0);
        return;
    }

    const u8* p = entry.data;
    const u8* end = entry.data + entry.size;
    for (u16 i = 0; i < 16; ++i) {
        if (p + 2 > end) {
            m.set_return(0);
            return;
        }
        const u16 len = static_cast<u16>(p[0] | (static_cast<u16>(p[1]) << 8));
        p += 2;
        const u32 bytes = static_cast<u32>(len) * 2u;
        if (p + bytes > end) {
            m.set_return(0);
            return;
        }
        if (i == index_in_block) {
            const u32 copy_len = std::min<u32>(static_cast<u32>(len), cch_max - 1);
            for (u32 j = 0; j < copy_len; ++j) {
                const u16 ch = static_cast<u16>(
                    p[j * 2] | (static_cast<u16>(p[j * 2 + 1]) << 8));
                (void)m_memory.write_u16(buf + j * 2, ch);
            }
            (void)m_memory.write_u16(buf + copy_len * 2, 0);
            m.set_return(copy_len);
            return;
        }
        p += bytes;
    }
    m.set_return(0);
}

namespace {

/// Resource directory of @p hmodule: NULL or the main image's base is the
/// main image; anything else goes through the loader (tagged datafile
/// handles included).
bool module_resource_directory(GuestAddr hmodule, GuestAddr main_base,
                               u32 main_rva, u32 main_size,
                               const ModuleManager* modules, GuestAddr& base,
                               u32& rva, u32& size) {
    if (hmodule == 0 || hmodule == main_base) {
        base = main_base;
        rva = main_rva;
        size = main_size;
    } else {
        GuestAddr untagged = hmodule;
        if (modules == nullptr ||
            !modules->resource_directory_for_base(hmodule, rva, size, &untagged)) {
            return false;
        }
        base = untagged;
    }
    return rva != 0 && size != 0;
}

constexpr u16 kMessageTableName = 1;

} // namespace

bool Kernel32ExtManager::message_table_languages(GuestAddr hmodule,
                                                 std::vector<u16>& out) const {
    GuestAddr base = 0;
    u32 rva = 0;
    u32 size = 0;
    if (!module_resource_directory(hmodule, m_rsrc_image_base, m_rsrc_rva,
                                   m_rsrc_size, m_module_manager, base, rva,
                                   size)) {
        return false;
    }
    const auto langs = windowing::enumerate_resource_languages(
        m_memory, base, rva, size, windowing::RT::MESSAGETABLE, false, nullptr,
        0, kMessageTableName, false, nullptr, 0);
    if (langs.status != windowing::ResourceLanguageEnum::Status::Ok ||
        langs.languages.empty()) {
        return false;
    }
    out = langs.languages;
    return true;
}

bool Kernel32ExtManager::message_table_data(GuestAddr hmodule, u16 language,
                                            std::vector<u8>& out) const {
    GuestAddr base = 0;
    u32 rva = 0;
    u32 size = 0;
    if (!module_resource_directory(hmodule, m_rsrc_image_base, m_rsrc_rva,
                                   m_rsrc_size, m_module_manager, base, rva,
                                   size)) {
        return false;
    }
    // Only an exact language is asked for (it came from the enumeration), so
    // the walker's own fallback never substitutes another table.
    const auto entry = windowing::find_resource(
        m_memory, base, rva, size, windowing::RT::MESSAGETABLE,
        kMessageTableName, language);
    if (entry.guest_addr == 0 || entry.size == 0) return false;
    out.resize(entry.size);
    return m_memory
        .read_bytes(entry.guest_addr, reinterpret_cast<Byte*>(out.data()),
                    out.size())
        .is_ok();
}

bool Kernel32ExtManager::access_resource(GuestAddr hModule, GuestAddr hResInfo,
                                         GuestAddr& data, u32& size) {
    if (hResInfo == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);  // "load null", "sizeof null"
        return false;
    }
    const auto section = resource_module(hModule);
    if (!section) {
        set_last_error(error_codes::ERROR_RESOURCE_DATA_NOT_FOUND);
        return false;
    }
    // "synthetic load", "real load other-module": an entry outside the
    // module's mapping is ERROR_BAD_EXE_FORMAT.
    const u32 status = ldr::access_resource(m_memory, *section, hResInfo, data, size);
    if (status != ldr::kStatusSuccess) {
        set_last_error(resource_error(status));
        return false;
    }
    return true;
}

void Kernel32ExtManager::impl_LoadResource(Marshaler& m) {
    // HGLOBAL LoadResource(HMODULE hModule, HRSRC hResInfo): the resource's
    // address in the mapping.
    GuestAddr data = 0;
    u32 size = 0;
    m.set_return(access_resource(m.arg_ptr(0), m.arg_ptr(1), data, size) ? data : 0);
}

void Kernel32ExtManager::impl_LockResource(Marshaler& m) {
    // LPVOID LockResource(HGLOBAL hResData): the address LoadResource gave,
    // unchanged; NULL stays NULL with the last error untouched ("lock null").
    m.set_return(m.arg_ptr(0));
}

void Kernel32ExtManager::impl_SizeofResource(Marshaler& m) {
    // DWORD SizeofResource(HMODULE hModule, HRSRC hResInfo): the data
    // entry's Size, 0 on failure.
    GuestAddr data = 0;
    u32 size = 0;
    m.set_return(access_resource(m.arg_ptr(0), m.arg_ptr(1), data, size) ? size : 0u);
}

} // namespace vitreo::winapi::kernel32
