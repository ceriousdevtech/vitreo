// SPDX-License-Identifier: LGPL-2.1-only

/// @file binary_type.cpp
/// @brief GetBinaryTypeA/W.
///
/// Classifies a file as GetBinaryType does (SCS_32BIT_BINARY,
/// SCS_64BIT_BINARY, SCS_DOS_BINARY, SCS_PIF_BINARY, SCS_POSIX_BINARY) from
/// its headers and, for non-images, its extension. Every rule is a measured
/// tools/oracle_probe/get_binary_type_probe case.

#include "winapi/kernel32/system/kuser_shared_data.hpp"
#include "winapi/common/object_access.hpp"
#include "winapi/kernel32/filesystem/directory_changes.hpp"
#include "winapi/kernel32/kernel32_ext.hpp"
#include "winapi/kernel32/kernel32_ext_internal.hpp"
#include "winapi/advapi32/security/security.hpp"
#include "winapi/kernel32/memory/global_local.hpp"
#include "winapi/system/ntdll/vm/memory.hpp"
#include "winapi/system/ntdll/io/file.hpp"
#include "winapi/system/ntdll/loader/module_internal.hpp"
#include "capsule/vfs/path_encoding.hpp"
#include "core/pe/parser/pe_parser.hpp"
#include "winapi/system/ntdll/vm/file_mapping.hpp"
#include "winapi/kernel32/filesystem/file_search.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/loader/module.hpp"
#include "winapi/kernel32/process/process.hpp"
#include "winapi/kernel32/console/console.hpp"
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

#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include <algorithm>
#include <cwctype>
#include <fstream>
#include <filesystem>
#include <limits>
#include <random>
#include <sys/sysctl.h>
#include <sys/file.h>
#include <sys/resource.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <libproc.h>
#include <sys/statvfs.h>
#include <unistd.h>

namespace vitreo::winapi::inline kernel32 {

namespace {

/// SCS_* (Learn GetBinaryTypeW).
constexpr u32 kScs32BitBinary = 0;
constexpr u32 kScs64BitBinary = 6;
constexpr u32 kScsDosBinary = 1;
constexpr u32 kScsPifBinary = 3;
constexpr u32 kScsPosixBinary = 4;

/// Classify @p data as GetBinaryType does. Returns the SCS_* value, or
/// nullopt for ERROR_BAD_EXE_FORMAT. Every rule below is a measured
/// tools/oracle_probe/get_binary_type_probe case (x86 and x64 identical):
///  * an image is a file that would make an image section: "MZ", then
///    "PE\0\0" at e_lfanew with the COFF header and the whole optional
///    header in the file (pe64_cut_after_optional; pe64_cut_mid_optional is
///    still an MS-DOS program). It must be a valid executable image for this
///    host: PE32 i386 -> SCS_32BIT_BINARY, PE32+ AMD64 -> SCS_64BIT_BINARY,
///    the POSIX subsystem -> SCS_POSIX_BINARY; a DLL, a missing
///    EXECUTABLE_IMAGE flag, any other machine (ARM64, ARMNT, IA64), a
///    machine that disagrees with the magic, SizeOfImage 0 or section data
///    past the end of the file is ERROR_BAD_EXE_FORMAT (own_*). The
///    extension does not matter for an image (own_image_as_*).
///  * any other "MZ" file is an MS-DOS program whatever its name
///    (mz_dos_only, ne_*, le/lx_header, mz_dos_named_pif/_bat). "ZM" is not
///    "MZ" here (own_image_zm_signature falls to the name rule).
///  * anything else goes by name: .pif -> SCS_PIF_BINARY, .exe/.com ->
///    SCS_DOS_BINARY (text_named_exe, one_byte_exe), otherwise
///    ERROR_BAD_EXE_FORMAT (text_txt, bat, cmd, scr_text, text_no_extension).
///    An empty file is ERROR_BAD_EXE_FORMAT under any name (empty_*).
std::optional<u32> classify_binary(std::span<const u8> data, std::string_view name) {
    if (data.empty()) return std::nullopt;
    const auto read16 = [&](usize at) -> u16 {
        u16 v = 0;
        std::memcpy(&v, data.data() + at, sizeof v);
        return v;
    };
    const auto read32 = [&](usize at) -> u32 {
        u32 v = 0;
        std::memcpy(&v, data.data() + at, sizeof v);
        return v;
    };
    if (data.size() >= 2 && data[0] == 'M' && data[1] == 'Z') {
        bool image = false;
        if (data.size() >= 0x40) {
            const u64 nt = read32(0x3C);
            if (nt + 24 <= data.size() && std::memcmp(data.data() + nt, "PE\0\0", 4) == 0) {
                const u64 optional_size = read16(static_cast<usize>(nt) + 20);
                image = nt + 24 + optional_size <= data.size();
            }
        }
        if (!image) return kScsDosBinary;
        auto parsed = pe::parse_pe(data);
        if (parsed.is_err()) return std::nullopt;
        const pe::ParsedPe& pe = parsed.value();
        if (pe.size_of_image == 0 || !pe.is_executable() || pe.is_dll()) return std::nullopt;
        for (const auto& section : pe.sections) {
            if (static_cast<u64>(section.raw_offset) + section.raw_size > data.size()) {
                return std::nullopt;
            }
        }
        u32 type = 0;
        if (pe.machine == pe::MachineType::I386 && !pe.is_64bit) {
            type = kScs32BitBinary;
        } else if (pe.machine == pe::MachineType::AMD64 && pe.is_64bit) {
            type = kScs64BitBinary;
        } else {
            return std::nullopt;
        }
        if (pe.subsystem == pe::Subsystem::PosixCui) type = kScsPosixBinary;
        return type;
    }
    const usize slash = name.find_last_of("\\/");
    const std::string_view leaf = slash == std::string_view::npos ? name : name.substr(slash + 1);
    const usize dot = leaf.rfind('.');
    std::string ext;
    if (dot != std::string_view::npos) {
        for (char c : leaf.substr(dot + 1)) {
            ext.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
        }
    }
    if (ext == "pif") return kScsPifBinary;
    if (ext == "exe" || ext == "com") return kScsDosBinary;
    return std::nullopt;
}

} // namespace

void Kernel32ExtManager::get_binary_type_impl(Marshaler& m, bool wide) {
    // BOOL GetBinaryType(LPCTSTR lpApplicationName, LPDWORD lpBinaryType).
    // On failure *lpBinaryType is left as it was and on success the last
    // error is untouched (get_binary_type_probe: type=0xdead / err=0xdead).
    const GuestAddr name_ptr = m.arg_ptr(0);
    const GuestAddr type_ptr = m.arg_ptr(1);
    const auto fail = [&](u32 error) {
        set_last_error(error);
        m.set_return(0u);
    };
    auto name = wide ? m.read_wide_string(name_ptr) : m.read_ansi_string(name_ptr);
    if (name_ptr == 0 || name.is_err()) {
        fail(error_codes::ERROR_NOACCESS);
        return;
    }
    const std::string path = wide ? name.value() : capsule::ansi_to_utf8(name.value());
    // empty_string: ERROR_INVALID_NAME.
    if (path.empty()) {
        fail(error_codes::ERROR_INVALID_NAME);
        return;
    }
    // missing_file / missing_dir: the path errors; directory_named_exe:
    // ERROR_ACCESS_DENIED (opening a directory as a file).
    auto info = m_vfs.stat(path);
    if (info.is_err()) {
        fail(vfs_error_to_win32(info.error()));
        return;
    }
    if (capsule::has_attribute(info.value().attributes, capsule::FileAttributes::Directory)) {
        fail(error_codes::ERROR_ACCESS_DENIED);
        return;
    }
    auto data = module_read_all_bytes(m_vfs, path);
    if (data.is_err()) {
        fail(vfs_error_to_win32(data.error()));
        return;
    }
    const auto type = classify_binary(data.value(), path);
    if (!type) {
        fail(error_codes::ERROR_BAD_EXE_FORMAT);
        return;
    }
    (void)m.write_u32(type_ptr, *type);
    m.set_return(1u);
}

void Kernel32ExtManager::impl_GetBinaryTypeW(Marshaler& m) {
    get_binary_type_impl(m, true);
}

void Kernel32ExtManager::impl_GetBinaryTypeA(Marshaler& m) {
    get_binary_type_impl(m, false);
}

} // namespace vitreo::winapi::kernel32
