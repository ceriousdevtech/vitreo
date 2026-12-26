// SPDX-License-Identifier: LGPL-2.1-only

/// @file move_file.cpp
/// @brief MoveFileA/W, MoveFileExA/W and MoveFileWithProgressA/W.
///
/// Kernel32ExtManager's plain MoveFile and FileOpsManager's MoveFileEx family
/// with its shared body (move_file_ex_common), the progress-routine form, and
/// the MOVEFILE_DELAY_UNTIL_REBOOT record (record_pending_rename).

#include "winapi/advapi32/security/file_security.hpp"
#include "winapi/system/ntdll/io/vfs_status.hpp"
#include "capsule/vfs/share_access.hpp"
#include "vitreo/filetime.hpp"
#include "winapi/kernel32/filesystem/file_ops.hpp"
#include "winapi/system/ntdll/loader/module.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/io/file.hpp"
#include "winapi/kernel32/filesystem/short_name_83.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"
#include "winapi/advapi32/registry/registry.hpp"
#include "capsule/vfs/path_encoding.hpp"
#include "capsule/vfs/win32_full_path.hpp"
#include "winapi/core/marshaler.hpp"
#include "ipc/ipc_gate.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <optional>
#include <span>
#include <string>
#include <vector>
#include "winapi/kernel32/kernel32_ext.hpp"
#include "winapi/kernel32/kernel32_ext_internal.hpp"
#include "winapi/advapi32/security/security.hpp"
#include "winapi/kernel32/memory/global_local.hpp"
#include "winapi/system/ntdll/vm/memory.hpp"
#include "winapi/system/ntdll/vm/file_mapping.hpp"
#include "winapi/kernel32/filesystem/file_search.hpp"
#include "winapi/kernel32/process/process.hpp"
#include "winapi/system/ntdll/sync/sync.hpp"
#include "winapi/system/ntdll/sync/critical_section.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "winapi/system/ntdll/thread/thread_suspend.hpp"
#include "winapi/kernel32/memory/virtual_query.hpp"
#include "core/cpu/state/cpu_state.hpp"
#include "winapi/system/ntdll/ntdll_ext.hpp"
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

#include <vitreo/diagnostics.hpp>
#include <array>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdarg>
#include <cstdlib>
#include <cwctype>
#include <fstream>
#include <filesystem>
#include <limits>
#include <mutex>
#include <random>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <utility>
#include <sys/sysctl.h>
#include <sys/file.h>
#include <sys/resource.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <libproc.h>
#include <sys/statvfs.h>
#include <unistd.h>

namespace vitreo::winapi::inline kernel32 {

void Kernel32ExtManager::impl_MoveFileW(Marshaler& m) {
    // BOOL MoveFileW(LPCWSTR lpExistingFileName, LPCWSTR lpNewFileName)
    auto src_res = m.read_wide_string(m.arg_ptr(0));
    auto dst_res = m.read_wide_string(m.arg_ptr(1));

    if (src_res.is_err() || dst_res.is_err()) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        VITREO_TRACE("[kernel32_ext] MoveFileW() -> FALSE (bad params)\n");
        m.set_return(0);
        return;
    }

    file_security::before_move(m_security_stubs, m_vfs, src_res.value(), dst_res.value());
    auto r = m_vfs.rename(src_res.value(), dst_res.value());
    bool ok = r.is_ok();
    if (!ok) {
        // files_ns_probe: destination collision is ERROR_ALREADY_EXISTS.
        set_last_error(vfs_error_to_win32(r.error(), VfsNameCollision::AlreadyExists));
    }
    VITREO_TRACE("[kernel32_ext] MoveFileW(%s, %s) -> %s\n",
                 src_res.value().c_str(), dst_res.value().c_str(),
                 ok ? "TRUE" : "FALSE");
    m.set_return(ok ? 1 : 0);
}

void Kernel32ExtManager::impl_MoveFileA(Marshaler& m) {
    // BOOL MoveFileA(LPCSTR lpExistingFileName, LPCSTR lpNewFileName)
    auto src_res = m.read_ansi_string(m.arg_ptr(0));
    auto dst_res = m.read_ansi_string(m.arg_ptr(1));

    if (src_res.is_err() || dst_res.is_err()) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }

    file_security::before_move(m_security_stubs, m_vfs, capsule::ansi_to_utf8(src_res.value()),
                               capsule::ansi_to_utf8(dst_res.value()));
    auto r = m_vfs.rename(src_res.value(), dst_res.value());
    bool ok = r.is_ok();
    if (!ok) {
        const auto error = r.error();
        set_last_error(error == capsule::VfsError::PathNotFound
                           ? error_codes::ERROR_FILE_NOT_FOUND
                           : vfs_error_to_win32(error, VfsNameCollision::AlreadyExists));
    }
    VITREO_TRACE("[kernel32_ext] MoveFileA(%s, %s) -> %s\n",
                 src_res.value().c_str(), dst_res.value().c_str(),
                 ok ? "TRUE" : "FALSE");
    m.set_return(ok ? 1 : 0);
}

/// MOVEFILE_DELAY_UNTIL_REBOOT (Learn MoveFileEx; layout measured by
/// tools/oracle_probe/movefile_delay_probe.c on Windows 11): appends to the
/// REG_MULTI_SZ HKLM\\SYSTEM\\CurrentControlSet\\Control\\Session Manager
/// \\PendingFileRenameOperations the pair
///   "*1\\??\\<full source>" ("*2" when the source does not exist) and
///   "" (delete) or "*1\\??\\<full target>" ("*1!\\??\\..." with
///   MOVEFILE_REPLACE_EXISTING).
/// Paths are made full like GetFullPathName. The call succeeds without
/// touching the files; the last error becomes 0 except for a delete of a
/// source that does not exist, which leaves it alone (measured).
bool FileOpsManager::record_pending_rename(const std::string& src_utf8, const std::string* dst_utf8, bool replace) {
    if (m_registry == nullptr) {
        set_last_error(error_codes::ERROR_ACCESS_DENIED);
        return false;
    }
    const std::string cwd = m_vfs.cwd();
    const auto src_full = capsule::win32_full_path(src_utf8, cwd);
    std::optional<capsule::Win32FullPath> dst_full;
    if (dst_utf8 != nullptr) dst_full = capsule::win32_full_path(*dst_utf8, cwd);
    if (!src_full || (dst_utf8 != nullptr && !dst_full)) {
        set_last_error(error_codes::ERROR_INVALID_NAME);
        return false;
    }
    const bool src_exists = m_vfs.stat(src_full->path).is_ok();
    std::vector<u16> added;
    auto append = [&](std::string_view text) {
        const auto w = utf8_to_utf16(text);
        added.insert(added.end(), w.begin(), w.end());
    };
    append(src_exists ? "*1\\??\\" : "*2\\??\\");
    append(src_full->path);
    added.push_back(0);
    if (dst_full) {
        append(replace ? "*1!\\??\\" : "*1\\??\\");
        append(dst_full->path);
    }
    added.push_back(0);

    constexpr u64 kHkeyLocalMachine = 0x80000002;
    constexpr u32 kRegMultiSz = 7;
    const std::wstring key_path = L"SYSTEM\\CurrentControlSet\\Control\\Session Manager";
    const std::wstring value_name = L"PendingFileRenameOperations";
    u64 key = 0;
    u32 disposition = 0;
    if (const u32 rc = m_registry->reg_create_key_ex_w(kHkeyLocalMachine, key_path, &key, &disposition); rc != 0) {
        set_last_error(rc);
        return false;
    }
    // The existing strings, without the list's final empty string.
    std::vector<u16> value;
    u32 type = 0, size = 0;
    if (m_registry->reg_query_value_ex_w(key, value_name, &type, nullptr, &size) == 0 && size >= 2 &&
        type == kRegMultiSz) {
        std::vector<u8> bytes(size);
        if (m_registry->reg_query_value_ex_w(key, value_name, &type, bytes.data(), &size) == 0) {
            for (u32 i = 0; i + 1 < size; i += 2) value.push_back(static_cast<u16>(bytes[i] | (bytes[i + 1] << 8)));
            // Drop the list's terminating empty string only.
            if (value.size() >= 2 && value.back() == 0 && value[value.size() - 2] == 0) value.pop_back();
            if (value.size() == 1 && value[0] == 0) value.clear();
        }
    }
    value.insert(value.end(), added.begin(), added.end());
    value.push_back(0);
    std::vector<u8> out;
    out.reserve(value.size() * 2);
    for (const u16 c : value) { out.push_back(static_cast<u8>(c)); out.push_back(static_cast<u8>(c >> 8)); }
    const u32 rc = m_registry->reg_set_value_ex_w(key, value_name, kRegMultiSz, out.data(), static_cast<u32>(out.size()));
    (void)m_registry->reg_close_key(key);
    if (rc != 0) {
        set_last_error(rc);
        return false;
    }
    if (dst_full || src_exists) set_last_error(0);
    return true;
}

void FileOpsManager::impl_MoveFileExW(Marshaler& m) {
    move_file_ex_common(m, true, static_cast<u32>(m.arg(2)));
}

// MoveFileExA is the same contract with ANSI names (s4_movefile_probe a_*:
// NULL names are ERROR_PATH_NOT_FOUND, REPLACE_EXISTING and COPY_ALLOWED are
// honoured, unknown flag bits are ignored). It used to be a separate,
// flag-blind implementation that always refused an existing destination.
void FileOpsManager::impl_MoveFileExA(Marshaler& m) {
    move_file_ex_common(m, false, static_cast<u32>(m.arg(2)));
}

// MoveFileWithProgress is MoveFileEx plus an optional CopyProgressRoutine
// (Learn MoveFileWithProgressW). A NULL routine is that move. A non-NULL
// routine is a different measured callback sequence (CopyFileEx's is not
// this one); fail it instead of pretending the move finished.
void FileOpsManager::impl_MoveFileWithProgressW(Marshaler& m) {
    move_file_with_progress(m, true);
}
void FileOpsManager::impl_MoveFileWithProgressA(Marshaler& m) {
    move_file_with_progress(m, false);
}

namespace {

// LPPROGRESS_ROUTINE, same register layout as CopyFileEx
// (copy_file_engine.cpp). CALLBACK_STREAM_SWITCH is 1, CHUNK_FINISHED is 0.
// PROGRESS_CANCEL and PROGRESS_STOP are 1 and 2.
u32 move_progress(const FileOpsManager::GuestCall& call, Marshaler& m,
                  GuestAddr routine, GuestAddr data, u64 size, u64 done,
                  u32 reason) {
    if (!call || routine == 0) return 0;
    const bool is64 = m.cpu_is_64bit();
    if (is64) {
        const u64 args[9] = {size, done, size, done, 1, reason, 0, 0,
                             static_cast<u64>(data)};
        return static_cast<u32>(call(routine, args, 9, true));
    }
    const u64 args[13] = {
        size & 0xFFFFFFFFu, size >> 32,
        done & 0xFFFFFFFFu, done >> 32,
        size & 0xFFFFFFFFu, size >> 32,
        done & 0xFFFFFFFFu, done >> 32,
        1, reason, 0, 0, static_cast<u64>(data) & 0xFFFFFFFFu};
    return static_cast<u32>(call(routine, args, 13, false));
}

bool progress_aborted(u32 act) { return act == 1 || act == 2; }

}  // namespace

void FileOpsManager::move_file_with_progress(Marshaler& m, bool wide) {
    const GuestAddr routine = m.arg_ptr(2);
    const GuestAddr data = m.arg_ptr(3);
    const u32 flags = static_cast<u32>(m.arg(4));
    if (routine == 0) {
        move_file_ex_common(m, wide, flags);
        return;
    }
    if (!m_guest_call) {
        static std::atomic<bool> logged{false};
        if (!logged.exchange(true)) {
            std::fprintf(stderr,
                "[vitreo] UNIMPLEMENTED kernel32!MoveFileWithProgress%s: "
                "progress callback\n",
                wide ? "W" : "A");
        }
        set_last_error(error_codes::ERROR_CALL_NOT_IMPLEMENTED);
        m.set_return(0);
        return;
    }

    u64 size = 0;
    const GuestAddr src_ptr = m.arg_ptr(0);
    if (src_ptr != 0) {
        auto src_res = wide ? m.read_wide_string(src_ptr)
                            : m.read_ansi_string(src_ptr);
        if (src_res.is_ok() && !src_res.value().empty()) {
            const std::string utf8 = wide ? src_res.value()
                                          : capsule::ansi_to_utf8(src_res.value());
            auto info = m_vfs.stat(utf8);
            if (info.is_ok()) size = info.value().size;
        }
    }
    // One stream notification before the rename. CANCEL/STOP abort with the
    // source left in place (Learn MoveFileWithProgressW).
    const u32 started = move_progress(m_guest_call, m, routine, data, size, 0, 1);
    if (progress_aborted(started)) {
        set_last_error(error_codes::ERROR_REQUEST_ABORTED);
        m.set_return(0);
        return;
    }
    move_file_ex_common(m, wide, flags);
    const bool quiet = started == 3;
    u64 moved = 0;
    if (auto* cpu = m.cpu()) moved = cpu->gpr.rax;
    if (!quiet && moved != 0) {
        (void)move_progress(m_guest_call, m, routine, data, size, size, 0);
    }
}

void FileOpsManager::move_file_ex_common(Marshaler& m, bool wide, u32 flags) {
    // BOOL MoveFileEx(LPCTSTR lpExistingFileName, LPCTSTR lpNewFileName, DWORD dwFlags)
    // Contract from Learn + files_ns_probe MoveFileExW_* + s4_movefile_probe.
    const GuestAddr src_ptr = m.arg_ptr(0);
    const GuestAddr dst_ptr = m.arg_ptr(1);
    constexpr u32 kReplaceExisting = 0x1;
    constexpr u32 kCopyAllowed = 0x2;
    constexpr u32 kDelayUntilReboot = 0x4;

    // NULL source (with or without dest) -> ERROR_PATH_NOT_FOUND.
    if (src_ptr == 0) {
        set_last_error(error_codes::ERROR_PATH_NOT_FOUND);
        m.set_return(0);
        return;
    }

    // COPY_ALLOWED | DELAY_UNTIL_REBOOT is an invalid combination.
    if ((flags & kCopyAllowed) != 0 && (flags & kDelayUntilReboot) != 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }

    auto src_res = wide ? m.read_wide_string(src_ptr) : m.read_ansi_string(src_ptr);
    // An empty name is ERROR_PATH_NOT_FOUND like a NULL one (w_empty_empty).
    if (src_res.is_err() || src_res.value().empty()) {
        set_last_error(error_codes::ERROR_PATH_NOT_FOUND);
        m.set_return(0);
        return;
    }

    // Learn MOVEFILE_DELAY_UNTIL_REBOOT: the operation is recorded in
    // PendingFileRenameOperations and nothing moves now. A NULL new name is
    // a delete at restart (movefile_delay_probe).
    if ((flags & kDelayUntilReboot) != 0 && dst_ptr == 0) {
        const std::string src_utf8 = wide ? src_res.value() : capsule::ansi_to_utf8(src_res.value());
        m.set_return(record_pending_rename(src_utf8, nullptr, false) ? 1u : 0u);
        return;
    }

    // NULL destination without DELAY is not a delete -- Windows fails
    // ERROR_PATH_NOT_FOUND and leaves the source alone.
    if (dst_ptr == 0) {
        set_last_error(error_codes::ERROR_PATH_NOT_FOUND);
        VITREO_TRACE("[file_ops] MoveFileExW(%s, NULL, 0x%x) -> FALSE "
                     "(PATH_NOT_FOUND)\n",
                     src_res.value().c_str(), flags);
        m.set_return(0);
        return;
    }

    auto dst_res = wide ? m.read_wide_string(dst_ptr) : m.read_ansi_string(dst_ptr);
    if (dst_res.is_err() || dst_res.value().empty()) {
        set_last_error(error_codes::ERROR_PATH_NOT_FOUND);
        m.set_return(0);
        return;
    }

    // DELAY with a destination records the rename for the restart.
    if ((flags & kDelayUntilReboot) != 0) {
        const std::string src_utf8 = wide ? src_res.value() : capsule::ansi_to_utf8(src_res.value());
        const std::string dst_utf8 = wide ? dst_res.value() : capsule::ansi_to_utf8(dst_res.value());
        m.set_return(record_pending_rename(src_utf8, &dst_utf8, (flags & kReplaceExisting) != 0) ? 1u : 0u);
        return;
    }

    const std::string& src = src_res.value();
    const std::string& dst = dst_res.value();

    auto dst_info = m_vfs.stat(dst);
    // A destination that names the source itself -- the same path, or a
    // case-only rename on a case-insensitive volume -- is a rename, not a
    // replace: Windows succeeds with or without REPLACE_EXISTING and keeps
    // the file (s4_movefile_probe a_case_only_replace / a_same_path_*).
    // Treating it as an existing destination removed the source.
    if (dst_info.is_ok()) {
        if (auto src_same = m_vfs.stat(src); src_same.is_ok() &&
            src_same.value().file_id != 0 &&
            src_same.value().file_id == dst_info.value().file_id &&
            src_same.value().volume_id == dst_info.value().volume_id) {
            dst_info = Result<capsule::FileInfo, capsule::VfsError>::err(
                capsule::VfsError::FileNotFound);
        }
    }
    if (dst_info.is_ok()) {
        const bool dst_dir = capsule::has_attribute(
            dst_info.value().attributes, capsule::FileAttributes::Directory);
        const bool dst_ro = capsule::has_attribute(
            dst_info.value().attributes, capsule::FileAttributes::ReadOnly);
        if ((flags & kReplaceExisting) == 0) {
            set_last_error(error_codes::ERROR_ALREADY_EXISTS);
            m.set_return(0);
            return;
        }
        // REPLACE_EXISTING onto a directory or a read-only file fails
        // ACCESS_DENIED and leaves the destination (files_ns_probe
        // MoveFileExW_replace_onto_dir / _replace_readonly_dest /
        // _dir_replace_existing_dir).
        if (dst_dir || dst_ro) {
            set_last_error(error_codes::ERROR_ACCESS_DENIED);
            m.set_return(0);
            return;
        }
        // Remove the destination file, then rename. If the source is
        // missing, the remove must not have already happened -- check
        // source first.
        auto src_info = m_vfs.stat(src);
        if (src_info.is_err()) {
            set_last_error(vfs_error_to_win32(src_info.error()));
            m.set_return(0);
            return;
        }
        // Windows never replaces a destination another handle holds open:
        // ERROR_ACCESS_DENIED whatever that handle's share mode, delete
        // sharing included (movefile_open_target_probe dst_open op=0/1).
        // Sharing is arbitrated on the host identity (share_access.hpp); on
        // an NTFS-view volume file_id is the FRN, not the inode.
        const auto host_key = [](const capsule::FileInfo& i) {
            return i.host_ino != 0 ? std::pair<u64, u64>{i.host_dev, i.host_ino}
                                   : std::pair<u64, u64>{i.volume_id, i.file_id};
        };
        if (capsule::share_access_any_open(host_key(dst_info.value()).first,
                                           host_key(dst_info.value()).second)) {
            set_last_error(error_codes::ERROR_ACCESS_DENIED);
            m.set_return(0);
            return;
        }
        // A source held open without FILE_SHARE_DELETE fails the move with
        // ERROR_SHARING_VIOLATION and leaves the destination in place
        // (movefile_open_target_probe src_open). Check before removing the
        // destination, or a refused rename loses it.
        if (src_info.value().file_id != 0 &&
            !capsule::share_access_would_admit(host_key(src_info.value()).first,
                                               host_key(src_info.value()).second,
                                               capsule::share_bits::Delete,
                                               capsule::share_bits::All)) {
            set_last_error(error_codes::ERROR_SHARING_VIOLATION);
            m.set_return(0);
            return;
        }
        auto rem = m_vfs.remove(dst);
        if (rem.is_err()) {
            set_last_error(vfs_error_to_win32(rem.error()));
            m.set_return(0);
            return;
        }
    }

    file_security::before_move(m_file_manager ? m_file_manager->security_stubs() : nullptr,
                               m_vfs, src, dst);
    auto r = m_vfs.rename(src, dst);
    bool ok = r.is_ok();
    if (!ok) {
        using capsule::VfsError;
        auto err = r.error();
        if (err == VfsError::PathAlreadyExists) {
            set_last_error(error_codes::ERROR_ALREADY_EXISTS);
        } else if (err == VfsError::FileNotFound) {
            set_last_error(error_codes::ERROR_FILE_NOT_FOUND);
        } else if (err == VfsError::PathNotFound) {
            set_last_error(error_codes::ERROR_PATH_NOT_FOUND);
        } else if (err == VfsError::NotSupported ||
                   err == VfsError::NotSameDevice) {
            // Learn: without COPY_ALLOWED -> ERROR_NOT_SAME_DEVICE; with it,
            // simulate the move via CopyFile + DeleteFile.
            if ((flags & kCopyAllowed) == 0) {
                set_last_error(error_codes::ERROR_NOT_SAME_DEVICE);
            } else {
                auto src_info = m_vfs.stat(src);
                if (src_info.is_err()) {
                    set_last_error(vfs_error_to_win32(src_info.error()));
                } else if (capsule::has_attribute(
                               src_info.value().attributes,
                               capsule::FileAttributes::Directory)) {
                    // Directory cross-volume copy is a different API family.
                    set_last_error(error_codes::ERROR_ACCESS_DENIED);
                } else {
                    auto src_h = m_vfs.open(
                        src, capsule::AccessMode::Read,
                        capsule::ShareMode::Read,
                        capsule::CreationDisposition::OpenExisting);
                    if (src_h.is_err()) {
                        set_last_error(vfs_error_to_win32(src_h.error()));
                    } else {
                        std::vector<u8> buf(64 * 1024);
                        std::vector<u8> contents;
                        bool read_ok = true;
                        for (;;) {
                            auto nr = m_vfs.read(
                                src_h.value(), std::span<u8>(buf));
                            if (nr.is_err()) {
                                read_ok = false;
                                set_last_error(vfs_error_to_win32(nr.error()));
                                break;
                            }
                            if (nr.value() == 0) break;
                            contents.insert(
                                contents.end(), buf.begin(),
                                buf.begin() +
                                    static_cast<std::ptrdiff_t>(nr.value()));
                        }
                        (void)m_vfs.close(src_h.value());
                        if (read_ok) {
                            auto dst_h = m_vfs.open(
                                dst, capsule::AccessMode::Write,
                                capsule::ShareMode::None,
                                capsule::CreationDisposition::CreateAlways);
                            if (dst_h.is_err()) {
                                set_last_error(
                                    vfs_error_to_win32(dst_h.error()));
                            } else {
                                bool write_ok = true;
                                if (!contents.empty()) {
                                    auto nw = m_vfs.write(
                                        dst_h.value(),
                                        std::span<const u8>(contents));
                                    if (nw.is_err() ||
                                        nw.value() != contents.size()) {
                                        write_ok = false;
                                    }
                                }
                                (void)m_vfs.close(dst_h.value());
                                if (!write_ok) {
                                    (void)m_vfs.remove(dst);
                                    set_last_error(
                                        error_codes::ERROR_ACCESS_DENIED);
                                } else {
                                    u32 attrs = static_cast<u32>(
                                        src_info.value().attributes);
                                    attrs |= static_cast<u32>(
                                        capsule::FileAttributes::Archive);
                                    (void)m_vfs.set_attributes(dst, attrs);
                                    auto rem = m_vfs.remove(src);
                                    if (rem.is_err()) {
                                        set_last_error(
                                            vfs_error_to_win32(rem.error()));
                                    } else {
                                        ok = true;
                                    }
                                }
                            }
                        }
                    }
                }
            }
        } else {
            set_last_error(vfs_error_to_win32(err));
        }
    }
    VITREO_TRACE("[file_ops] MoveFileExW(%s, %s, 0x%x) -> %s\n",
                 src.c_str(), dst.c_str(), flags, ok ? "TRUE" : "FALSE");
    m.set_return(ok ? 1 : 0);
}

} // namespace vitreo::winapi::kernel32
