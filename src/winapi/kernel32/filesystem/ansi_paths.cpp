// SPDX-License-Identifier: LGPL-2.1-only

/// @file ansi_paths.cpp
/// @brief ANSI directory and system-path exports, and the _l* file functions.
///
/// SetDllDirectoryA/W, CreateDirectoryA, SetCurrentDirectoryA, GetTempPathA,
/// GetTempFileNameA, GetFullPathNameA, GetShortPathNameA, GetWindowsDirectoryA,
/// GetSystemDirectoryA, and winbase.h's _lopen / _lcreat / _lread / _lwrite /
/// _llseek / _lclose. Observed with CPU-Z.

#include "winapi/advapi32/security/file_security.hpp"
#include "winapi/system/ntdll/io/vfs_status.hpp"
#include "winapi/system/ntdll/nls/codepage_convert.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"
#include "winapi/kernel32/kernel32_ext.hpp"
#include "winapi/kernel32/kernel32_ext_internal.hpp"
#include "winapi/advapi32/security/security.hpp"
#include "winapi/kernel32/memory/global_local.hpp"
#include "winapi/system/ntdll/vm/memory.hpp"
#include "winapi/system/ntdll/io/file.hpp"
#include "winapi/system/ntdll/vm/file_mapping.hpp"
#include "winapi/kernel32/filesystem/file_search.hpp"
#include "winapi/system/ntdll/error/error.hpp"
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
#include "capsule/vfs/path_encoding.hpp"
#include "winapi/kernel32/environment/environment.hpp"
#include "winapi/kernel32/handle_exports.hpp"
#include "capsule/vfs/win32_full_path.hpp"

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

// =============================================================================
// ANSI File/Directory APIs (observed with CPU-Z)
// =============================================================================

void Kernel32ExtManager::impl_SetDllDirectoryA(Marshaler& m) {
    const GuestAddr path_ptr = m.arg_ptr(0);
    if (m_module_manager == nullptr) {
        set_last_error(error_codes::ERROR_CALL_NOT_IMPLEMENTED);
        m.set_return(0);
        return;
    }

    if (path_ptr == 0) {
        m_module_manager->set_dll_directory(std::nullopt);
        VITREO_TRACE("[k32ext] SetDllDirectoryA(NULL) -> TRUE\n");
        m.set_return(1);
        return;
    }

    auto path = m.read_ansi_string(path_ptr, 32768);
    if (path.is_err()) {
        set_last_error(error_codes::ERROR_NOACCESS);
        m.set_return(0);
        return;
    }
    m_module_manager->set_dll_directory(path.value());
    VITREO_TRACE("[k32ext] SetDllDirectoryA('%s') -> TRUE\n", path.value().c_str());
    m.set_return(1);
}

void Kernel32ExtManager::impl_SetDllDirectoryW(Marshaler& m) {
    const GuestAddr path_ptr = m.arg_ptr(0);
    if (m_module_manager == nullptr) {
        set_last_error(error_codes::ERROR_CALL_NOT_IMPLEMENTED);
        m.set_return(0);
        return;
    }

    if (path_ptr == 0) {
        m_module_manager->set_dll_directory(std::nullopt);
        VITREO_TRACE("[k32ext] SetDllDirectoryW(NULL) -> TRUE\n");
        m.set_return(1);
        return;
    }

    const std::string path = read_wide_ascii_z(path_ptr, 32768);
    m_module_manager->set_dll_directory(path);
    VITREO_TRACE("[k32ext] SetDllDirectoryW('%s') -> TRUE\n", path.c_str());
    m.set_return(1);
}

void Kernel32ExtManager::impl_CreateDirectoryA(Marshaler& m) {
    GuestAddr path_ptr = m.arg_ptr(0);
    named_sd::Parts supplied_sd;
    bool has_sd = false;
    if (const u32 e = file_security::begin_create(m, m.arg_ptr(1), m_security_stubs,
                                                  supplied_sd, has_sd);
        e != error_codes::ERROR_SUCCESS) {
        set_last_error(e);
        m.set_return(0);
        return;
    }

    if (path_ptr == 0) {
        set_last_error(error_codes::ERROR_PATH_NOT_FOUND);
        m.set_return(0);
        return;
    }
    auto r = m.read_ansi_string(path_ptr, 260);
    if (r.is_err()) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    // MS Learn: empty / missing intermediate path → ERROR_PATH_NOT_FOUND.
    // VFS maps "" to the capsule root, so create_dir("") would mkdir the root
    // and return PathAlreadyExists (seen as -5006 : 0x800700b7 after the
    // ERROR_ALREADY_EXISTS fix). Reject before touching the VFS.
    if (r.value().empty()) {
        set_last_error(error_codes::ERROR_PATH_NOT_FOUND);
        VITREO_TRACE("[k32ext] CreateDirectoryA('') -> FALSE (PATH_NOT_FOUND)\n");
        m.set_return(0);
        return;
    }
    const auto created = m_vfs.create_dir(r.value());
    if (created.is_err()) {
        // CreateDirectoryA reports ERROR_ALREADY_EXISTS for a collision.
        const auto err = created.error();
        const u32 dos = vfs_error_to_win32(err, VfsNameCollision::AlreadyExists);
        set_last_error(dos);
        VITREO_TRACE("[k32ext] CreateDirectoryA('%s') -> FALSE (%s) gle=%u\n",
                     r.value().c_str(), capsule::vfs_error_to_string(err), dos);
        m.set_return(0);
        return;
    }
    if (has_sd) {
        (void)file_security::assign_created(m_security_stubs, m_vfs,
                                            capsule::ansi_to_utf8(r.value()),
                                            /*is_directory=*/true, supplied_sd);
    }
    VITREO_TRACE("[k32ext] CreateDirectoryA('%s') -> TRUE\n", r.value().c_str());
    m.set_return(1);
}

void Kernel32ExtManager::impl_GetTempPathA(Marshaler& m) {
    // DWORD GetTempPathA(DWORD nBufferLength, LPSTR lpBuffer): the same path
    // as GetTempPathW (Learn), in CP_ACP. Fits: the string and NUL, returning
    // its length; too small (or no buffer): the size needed including NUL.
    const u32 buf_len = static_cast<u32>(m.arg(0));
    const GuestAddr buf_ptr = m.arg_ptr(1);
    const std::vector<u16> wide = utf8_to_utf16(resolve_temp_path());
    std::vector<u8> ansi(wide.size() * 4 + 4, 0);
    const auto conv = codepage::wide_to_multi_byte(codepage::kCpAcp, 0, wide.data(), wide.size(),
                                                   ansi.data(), ansi.size(), nullptr, false);
    const u32 len = conv.count;
    if (buf_ptr == 0 || buf_len < len + 1) {
        m.set_return(len + 1);
        return;
    }
    (void)m_memory.write_bytes(buf_ptr, ansi.data(), len);
    (void)m_memory.write_u8(buf_ptr + len, 0);
    VITREO_TRACE("[k32ext] GetTempPathA -> %u\n", len);
    m.set_return(len);
}

void Kernel32ExtManager::impl_GetWindowsDirectoryA(Marshaler& m) {
    GuestAddr buf_ptr = m.arg_ptr(0);
    (void)m.arg(1); // uSize

    const char* windir = "C:\\Windows";
    u32 len = 10;

    if (buf_ptr != 0) {
        for (u32 i = 0; i < len; ++i) {
            (void)m_memory.write_u8(buf_ptr + i, static_cast<u8>(windir[i]));
        }
        (void)m_memory.write_u8(buf_ptr + len, 0);
    }
    VITREO_TRACE("[k32ext] GetWindowsDirectoryA -> %u\n", len);
    m.set_return(len);
}

void Kernel32ExtManager::impl_GetSystemDirectoryA(Marshaler& m) {
    // UINT GetSystemDirectoryA(LPSTR lpBuffer, UINT uSize)
    GuestAddr buf_ptr = m.arg_ptr(0);
    u32 size = static_cast<u32>(m.arg(1));

    const char* sysdir = "C:\\Windows\\system32";
    constexpr u32 len = 19;

    if (buf_ptr == 0 || size == 0 || size <= len) {
        m.set_return(len + 1);
        return;
    }
    for (u32 i = 0; i < len; ++i) {
        (void)m_memory.write_u8(buf_ptr + i, static_cast<u8>(sysdir[i]));
    }
    (void)m_memory.write_u8(buf_ptr + len, 0);
    VITREO_TRACE("[k32ext] GetSystemDirectoryA -> %u\n", len);
    m.set_return(len);
}

// ---------------------------------------------------------------------------
// OpenFile-era HFILE calls: _lopen, _lcreat, _lread/_hread, _lwrite/_hwrite,
// _llseek, _lclose. An HFILE is the Win32 file handle (m1e_kernel32_probe:
// WriteFile works on an _lcreat handle and _lwrite on a CreateFile handle),
// so every call is the corresponding CreateFile/ReadFile/WriteFile/
// SetFilePointer/CloseHandle on the FileManager. They used to run on raw VFS
// handle numbers, which no other kernel32 call understood.
// ---------------------------------------------------------------------------
namespace {
constexpr u32 kHfileError = 0xFFFFFFFFu;
constexpr u32 kGenericRead = 0x80000000u;
constexpr u32 kGenericWrite = 0x40000000u;
constexpr u32 kFileShareRead = 0x1u;
constexpr u32 kFileShareWrite = 0x2u;
constexpr u32 kOpenExisting = 3u;
constexpr u32 kCreateAlways = 2u;
} // namespace

void Kernel32ExtManager::impl__lopen(Marshaler& m) {
    // HFILE _lopen(LPCSTR lpPathName, int iReadWrite)
    const GuestAddr name_ptr = m.arg_ptr(0);
    const u32 mode = static_cast<u32>(m.arg(1));
    if (m_file_manager == nullptr || name_ptr == 0) {
        set_last_error(error_codes::ERROR_PATH_NOT_FOUND);
        m.set_return(kHfileError);
        return;
    }
    auto name = m.read_ansi_string(name_ptr);
    if (name.is_err()) {
        set_last_error(error_codes::ERROR_NOACCESS);
        m.set_return(kHfileError);
        return;
    }
    // OF_READ 0 / OF_WRITE 1 / OF_READWRITE 2 (3 measured as read-write).
    const u32 rw = mode & 3u;
    const u32 access = rw == 0 ? kGenericRead
                     : rw == 1 ? kGenericWrite
                               : kGenericRead | kGenericWrite;
    // OF_SHARE_COMPAT 0x00 and OF_SHARE_DENY_NONE 0x40 share both ways,
    // OF_SHARE_EXCLUSIVE 0x10 nothing, DENY_WRITE 0x20 read, DENY_READ 0x30
    // write (lopen rows: what a second CreateFile could still open).
    u32 share = kFileShareRead | kFileShareWrite;
    switch (mode & 0x70u) {
    case 0x10u: share = 0; break;
    case 0x20u: share = kFileShareRead; break;
    case 0x30u: share = kFileShareWrite; break;
    default: break;
    }
    const Handle h = m_file_manager->create_file(capsule::ansi_to_utf8(name.value()),
                                                 access, share, kOpenExisting, 0);
    m.set_return(h == INVALID_HANDLE ? kHfileError : static_cast<u32>(h));
}

void Kernel32ExtManager::impl__lcreat(Marshaler& m) {
    // HFILE _lcreat(LPCSTR lpPathName, int iAttribute): CreateFile with
    // CREATE_ALWAYS, shared read/write, iAttribute as the file attributes
    // (lcreat attr rows: 1/2/4 give READONLY/HIDDEN/SYSTEM plus ARCHIVE,
    // 0x100 TEMPORARY; the returned handle can write a read-only file).
    const GuestAddr name_ptr = m.arg_ptr(0);
    const u32 attributes = static_cast<u32>(m.arg(1));
    if (m_file_manager == nullptr || name_ptr == 0) {
        set_last_error(error_codes::ERROR_PATH_NOT_FOUND);
        m.set_return(kHfileError);
        return;
    }
    auto name = m.read_ansi_string(name_ptr);
    if (name.is_err()) {
        set_last_error(error_codes::ERROR_NOACCESS);
        m.set_return(kHfileError);
        return;
    }
    const Handle h = m_file_manager->create_file(
        capsule::ansi_to_utf8(name.value()), kGenericRead | kGenericWrite,
        kFileShareRead | kFileShareWrite, kCreateAlways, attributes);
    m.set_return(h == INVALID_HANDLE ? kHfileError : static_cast<u32>(h));
}

void Kernel32ExtManager::impl__lread(Marshaler& m, bool huge) {
    // UINT _lread(HFILE, LPVOID, UINT) / long _hread(HFILE, LPVOID, long)
    const Handle h = static_cast<Handle>(m.arg(0));
    const GuestAddr buffer = m.arg_ptr(1);
    const u32 count = static_cast<u32>(m.arg(2));
    // HFILE_ERROR for _lread/_lwrite, -1 (a 32-bit LONG) for _hread/_hwrite:
    // the same bits either way.
    (void)huge;
    const auto fail = [&] { m.set_return(kHfileError); };
    if (m_file_manager == nullptr) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        return fail();
    }
    u32 n = 0;
    if (!m_file_manager->read_file(h, buffer, count, 0, &n)) return fail();
    m.set_return(n);
}

void Kernel32ExtManager::impl__lwrite(Marshaler& m, bool huge) {
    // UINT _lwrite(HFILE, LPCCH, UINT) / long _hwrite(HFILE, LPCCH, long).
    // A count of zero sets the end of file at the current position
    // (lwrite/hwrite truncate0 rows); a NULL buffer with a count is
    // ERROR_INVALID_USER_BUFFER, as WriteFile reports it.
    const Handle h = static_cast<Handle>(m.arg(0));
    const GuestAddr buffer = m.arg_ptr(1);
    const u32 count = static_cast<u32>(m.arg(2));
    // HFILE_ERROR for _lread/_lwrite, -1 (a 32-bit LONG) for _hread/_hwrite:
    // the same bits either way.
    (void)huge;
    const auto fail = [&] { m.set_return(kHfileError); };
    if (m_file_manager == nullptr) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        return fail();
    }
    if (count == 0) {
        if (!m_file_manager->set_end_of_file(h)) return fail();
        m.set_return(0);
        return;
    }
    if (buffer == 0) {
        set_last_error(error_codes::ERROR_INVALID_USER_BUFFER);
        return fail();
    }
    u32 n = 0;
    if (!m_file_manager->write_file(h, buffer, count, 0, &n)) return fail();
    m.set_return(n);
}

void Kernel32ExtManager::impl__llseek(Marshaler& m) {
    // LONG _llseek(HFILE, LONG lOffset, int iOrigin): FILE_BEGIN/CURRENT/END.
    // An origin past FILE_END fails without touching the last error; a
    // position before the start is ERROR_NEGATIVE_SEEK (llseek rows).
    const Handle h = static_cast<Handle>(m.arg(0));
    const i32 offset = static_cast<i32>(m.arg(1));
    const u32 origin = static_cast<u32>(m.arg(2));
    if (origin > 2) {
        m.set_return(kHfileError);
        return;
    }
    if (m_file_manager == nullptr) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(kHfileError);
        return;
    }
    // A target before the start of the file is ERROR_NEGATIVE_SEEK and the
    // pointer stays where it was.
    const auto here = m_file_manager->set_file_pointer64(h, 0, 1);
    if (!here) {
        m.set_return(kHfileError);
        return;
    }
    const auto size = origin == 2 ? m_file_manager->get_file_size64(h) : std::optional<u64>(0);
    const i64 base = origin == 0 ? 0 : origin == 1 ? static_cast<i64>(*here)
                                                    : static_cast<i64>(size.value_or(0));
    if (base + offset < 0) {
        set_last_error(error_codes::ERROR_NEGATIVE_SEEK);
        m.set_return(kHfileError);
        return;
    }
    const auto pos = m_file_manager->set_file_pointer64(h, offset, origin);
    if (!pos) {
        m.set_return(kHfileError);
        return;
    }
    m.set_return(static_cast<u32>(*pos));
}

void Kernel32ExtManager::impl__lclose(Marshaler& m) {
    // HFILE _lclose(HFILE): CloseHandle; 0 on success, HFILE_ERROR on
    // failure. HFILE_ERROR itself is the current-process pseudo handle, which
    // closes successfully (lclose bad row).
    if (m_handle_table == nullptr) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(kHfileError);
        return;
    }
    impl_CloseHandle(m, *m_handle_table);
    m.set_return(m.return_value() != 0 ? 0u : kHfileError);
}

void Kernel32ExtManager::impl_SetCurrentDirectoryA(Marshaler& m) {
    // BOOL SetCurrentDirectoryA(LPCSTR lpPathName): the W contract on the
    // ANSI (CP_ACP) spelling of the name.
    GuestAddr path_ptr = m.arg_ptr(0);
    if (path_ptr == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    auto res = m.read_ansi_string(path_ptr);
    if (res.is_err()) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    m.set_return(change_current_directory(capsule::ansi_to_utf8(res.value())) ? 1 : 0);
}

void Kernel32ExtManager::impl_GetShortPathNameA(Marshaler& m) {
    // The W contract on the ANSI spelling (environment_ext.cpp).
    short_path_name_common(m, false);
}

void Kernel32ExtManager::impl_GetFullPathNameA(Marshaler& m) {
    // GetFullPathNameW's contract on CP_ACP strings; sizes are in chars.
    const GuestAddr filename = m.arg_ptr(0);
    const u32 buflen = static_cast<u32>(m.arg(1));
    const GuestAddr buf = m.arg_ptr(2);
    const GuestAddr file_part = m.arg_ptr(3);
    auto path = m.read_ansi_string(filename);
    if (path.is_err()) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    auto full = capsule::win32_full_path(capsule::ansi_to_utf8(path.value()),
                                         m_current_directory);
    if (!full) {
        set_last_error(error_codes::ERROR_INVALID_NAME);
        m.set_return(0);
        return;
    }
    const std::string ansi = utf8_to_acp(full->path);
    const u32 need = static_cast<u32>(ansi.size());
    if (buf == 0 || buflen <= need) {
        if (file_part != 0) (void)m.write_ptr(file_part, 0);
        m.set_return(need + 1);
        return;
    }
    for (u32 i = 0; i < need; ++i) (void)m.write_u8(buf + i, static_cast<u8>(ansi[i]));
    (void)m.write_u8(buf + need, 0);
    if (file_part != 0) {
        if (full->file_part == std::string::npos) {
            (void)m.write_ptr(file_part, 0);
        } else {
            const u64 off = utf8_to_acp(
                std::string_view(full->path).substr(0, full->file_part)).size();
            (void)m.write_ptr(file_part, buf + off);
        }
    }
    m.set_return(need);
}

void Kernel32ExtManager::impl_GetTempFileNameA(Marshaler& m) {
    // UINT GetTempFileNameA(LPCSTR, LPCSTR, UINT, LPSTR): the W contract
    // (temp_file_name) through CP_ACP. Unlike W it writes the buffer only on
    // success (gettempfilename_probe: "A path=missing_u0 ... out=untouched").
    const GuestAddr path_p = m.arg_ptr(0);
    const GuestAddr prefix_p = m.arg_ptr(1);
    const u32 unique = m.arg32(2);
    const GuestAddr buf = m.arg_ptr(3);
    auto read_acp = [&](GuestAddr addr, std::u16string& out) {
        out.clear();
        if (addr == 0) return true;
        auto bytes = m.read_ansi_string(addr);
        if (bytes.is_err()) return false;
        for (u16 unit : utf8_to_utf16(capsule::ansi_to_utf8(bytes.value()))) {
            out.push_back(static_cast<char16_t>(unit));
        }
        return true;
    };
    std::u16string path, prefix;
    if (!read_acp(path_p, path)) {
        (void)m.raise_access_violation(false, path_p);
        m.set_return(0u);
        return;
    }
    if (!read_acp(prefix_p, prefix)) {
        (void)m.raise_access_violation(false, prefix_p);
        m.set_return(0u);
        return;
    }
    const TempFileNameResult result = temp_file_name(std::move(path), prefix, unique);
    if (result.value == 0) {
        m.set_return(0u);
        return;
    }
    const std::string ansi = utf8_to_acp(utf16_to_utf8(
        reinterpret_cast<const u16*>(result.buffer.data()),
        static_cast<int>(result.buffer.size())));
    for (usize i = 0; i <= ansi.size(); ++i) {
        const u8 byte = i < ansi.size() ? static_cast<u8>(ansi[i]) : 0;
        if (m.write_u8(buf + i, byte).is_err()) {
            (void)m.raise_access_violation(true, buf + i);
            m.set_return(0u);
            return;
        }
    }
    m.set_return(result.value);
}

} // namespace vitreo::winapi::kernel32
