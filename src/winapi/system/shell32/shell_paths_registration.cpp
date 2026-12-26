// SPDX-License-Identifier: LGPL-2.1-only

/// @file shell_paths_registration.cpp
/// @brief Export table for shell32's path and folder-browsing surface.
///
/// Composition only: maps export names to ShellPathManager handlers and records
/// each one's stdcall byte count.
///
/// It carries an anonymous namespace of three helpers, which came with it
/// because they existed only for this table -- nothing above the factory in
/// shell_paths.cpp referenced any of them. All three serve SHBrowseForFolder,
/// whose BROWSEINFO out-parameter callers disagree about: one passes lParam
/// as a path, another as a struct starting with an HWND, and telling those
/// apart means sniffing the guest buffer.
///
/// Split out of shell_paths.cpp, which was 2,957 lines.
///
/// The export inventory this produces is verified byte-for-byte by
/// tools/architecture/check_export_inventory.sh.
///
/// VITREO_LARGE_FILE_OK: declarative ABI table -- one entry per export, each
/// naming a handler and its stdcall byte count. Plan section 4.1 exempts these
/// because length here tracks how many shell exports Vitreo implements, not how
/// much logic one file carries.

#include "winapi/system/shell32/shell_paths.hpp"
#include "winapi/system/shell32/shell_association.hpp"
#include "vitreo/case_fold.hpp"
#include "winapi/common/elevation.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/kernel32/process/process.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/com/ole32/task_memory.hpp"
#include "winapi/system/ntdll/nls/codepage_convert.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"
#include "capsule/vfs/vfs.hpp"
#include "capsule/vfs/host_filesystem.hpp"
#include "winapi/ui/comctl32/comctl32.hpp"
#include "windowing/cocoa/cocoa_bridge.hpp"
#include "core/memory/guest_memory.hpp"
#include <algorithm>
#include <mutex>
#include <cctype>
#include <cstring>
#include <sstream>
#include <cstdio>
#include "winapi/system/shell32/shell_paths_internal.hpp"
#include "winapi/core/export_table.hpp"

namespace vitreo::winapi::inline shell32 {

namespace {

/// True if guest memory at `addr` looks like an ANSI filesystem path buffer
/// (empty, UNC, or `X:\…`). Used to distinguish a bare path (lParam → path)
/// from a struct (lParam → `{HWND; char path[]}`).
bool guest_looks_like_ansi_path(Marshaler& m, GuestAddr addr) {
    auto b0 = m.read_u8(addr);
    if (b0.is_err()) {
        return false;
    }
    const u8 c0 = b0.value();
    if (c0 == 0 || c0 == '\\') {
        return true;
    }
    auto b1 = m.read_u8(addr + 1);
    auto b2 = m.read_u8(addr + 2);
    return b1.is_ok() && b2.is_ok() && b1.value() == ':' &&
           (b2.value() == '\\' || b2.value() == '/');
}

bool guest_looks_like_wide_path(Marshaler& m, GuestAddr addr) {
    auto w0 = m.memory().read_u16(addr);
    if (w0.is_err()) {
        return false;
    }
    const u16 c0 = w0.value();
    if (c0 == 0 || c0 == L'\\') {
        return true;
    }
    auto w1 = m.memory().read_u16(addr + 2);
    auto w2 = m.memory().read_u16(addr + 4);
    return w1.is_ok() && w2.is_ok() && w1.value() == L':' &&
           (w2.value() == L'\\' || w2.value() == L'/');
}

/// Write the selected folder path into BROWSEINFO output buffers.
///
/// `BROWSEINFO.lParam` is opaque callback user data -- **not** a path buffer.
/// One caller stores `{DWORD hwnd; char path[…]}` there and reads the path
/// from `lParam+4` after return. Writing the path at `lParam+0` overwrote
/// the HWND dword and shifted the path by 4 (`C:\Program…` → `rogram…`).
/// Callers that pass a bare path buffer as lParam are detected and written
/// at +0.
void write_browse_folder_path_ansi(Marshaler& m, GuestAddr bi_ptr,
                                   const std::string& ansi_path) {
    auto dn = m.memory().read_u32(bi_ptr + 8);
    if (dn.is_ok() && dn.value() != 0) {
        (void)m.write_ansi_string(static_cast<GuestAddr>(dn.value()), ansi_path);
        VITREO_TRACE(
            "[shell32] SHBrowseForFolderA: wrote path to pszDisplayName 0x%x: '%s'\n",
            dn.value(), ansi_path.c_str());
    }

    auto lp = m.memory().read_u32(bi_ptr + 24);
    if (lp.is_err() || lp.value() == 0) {
        return;
    }
    const GuestAddr lparam = static_cast<GuestAddr>(lp.value());
    const bool at0 = guest_looks_like_ansi_path(m, lparam);
    const bool at4 = guest_looks_like_ansi_path(m, lparam + 4);
    GuestAddr dest = 0;
    const char* kind = nullptr;
    if (at4 && !at0) {
        dest = lparam + 4;
        kind = "lParam+4 (path after header)";
    } else if (at0 && !at4) {
        dest = lparam;
        kind = "lParam (path at buffer start)";
    } else if (at0) {
        // Both empty or both path-like: only write at +0 when it already
        // holds path text. Leave an empty or HWND-zero header alone so the
        // caller falls back to pszDisplayName.
        auto b0 = m.read_u8(lparam);
        if (b0.is_ok() && b0.value() != 0) {
            dest = lparam;
            kind = "lParam (path buffer)";
        }
    }
    if (dest != 0) {
        (void)m.write_ansi_string(dest, ansi_path);
        VITREO_TRACE(
            "[shell32] SHBrowseForFolderA: wrote path to %s 0x%x: '%s'\n",
            kind, static_cast<u32>(dest), ansi_path.c_str());
    }
}

void write_browse_folder_path_wide(Marshaler& m, GuestAddr bi_ptr,
                                   const std::string& utf8_path) {
    auto dn = m.memory().read_u32(bi_ptr + 8);
    if (dn.is_ok() && dn.value() != 0) {
        (void)m.write_wide_string(static_cast<GuestAddr>(dn.value()), utf8_path);
        VITREO_TRACE(
            "[shell32] SHBrowseForFolderW: wrote path to pszDisplayName 0x%x: '%s'\n",
            dn.value(), utf8_path.c_str());
    }

    auto lp = m.memory().read_u32(bi_ptr + 24);
    if (lp.is_err() || lp.value() == 0) {
        return;
    }
    const GuestAddr lparam = static_cast<GuestAddr>(lp.value());
    const bool at0 = guest_looks_like_wide_path(m, lparam);
    const bool at4 = guest_looks_like_wide_path(m, lparam + 4);
    GuestAddr dest = 0;
    const char* kind = nullptr;
    if (at4 && !at0) {
        dest = lparam + 4;
        kind = "lParam+4 (path after header)";
    } else if (at0 && !at4) {
        dest = lparam;
        kind = "lParam (path at buffer start)";
    } else if (at0) {
        auto w0 = m.memory().read_u16(lparam);
        if (w0.is_ok() && w0.value() != 0) {
            dest = lparam;
            kind = "lParam (path buffer)";
        }
    }
    if (dest != 0) {
        (void)m.write_wide_string(dest, utf8_path);
        VITREO_TRACE(
            "[shell32] SHBrowseForFolderW: wrote path to %s 0x%x: '%s'\n",
            kind, static_cast<u32>(dest), utf8_path.c_str());
    }
}

// BOOL InitNetworkAddressControl(void)
//
// Windows registers WC_NETADDRESS ("msctls_netaddress") so callers can
// subsequently create the control. USER32 recognizes that named class
// and delegates it to Vitreo's edit-like native control path.
void shell32_InitNetworkAddressControl(Marshaler& m) {
    VITREO_TRACE(
        "[shell32] InitNetworkAddressControl: "
        "msctls_netaddress available -> TRUE\n");
    m.set_return(1);
}

void shell32_SHGetFolderPathW(Marshaler& m, ShellPathManager& mgr) {
    GuestAddr out = m.arg_ptr(4);
    if (out == 0) { m.set_return(0x80070057u /* E_INVALIDARG */); return; }
    (void)m.write_wide_string(out, "");
    auto folder_id = static_cast<i32>(m.arg(1));
    std::wstring wpath;
    // Verifies existence unless CSIDL_FLAG_DONT_VERIFY
    // (shell_paths_probe csidl 0x3a / csidl_oem_dontverify).
    u32 result = mgr.get_folder_path(folder_id, wpath, true, m.cpu_is_64bit());
    if (result != hr::S_OK) {
        VITREO_TRACE(
            "[shell32] SHGetFolderPathW csidl=0x%08x -> "
            "HRESULT=0x%08x\n",
            static_cast<u32>(folder_id), result);
        m.set_return(static_cast<u64>(result));
        return;
    }
    std::string narrow(wpath.begin(), wpath.end());
    (void)m.write_wide_string(out, narrow);
    VITREO_TRACE(
        "[shell32] SHGetFolderPathW csidl=0x%08x -> \"%s\"\n",
        static_cast<u32>(folder_id), narrow.c_str());
    m.set_return(static_cast<u64>(hr::S_OK));
}

void shell32_SHGetFolderPathA(Marshaler& m, ShellPathManager& mgr) {
    GuestAddr out = m.arg_ptr(4);
    if (out == 0) { m.set_return(0x80070057u /* E_INVALIDARG */); return; }
    (void)m.write_ansi_string(out, "");
    auto folder_id = static_cast<i32>(m.arg(1));
    std::wstring wpath;
    u32 result = mgr.get_folder_path(folder_id, wpath, true, m.cpu_is_64bit());
    if (result != hr::S_OK) {
        m.set_return(static_cast<u64>(result));
        return;
    }
    std::string narrow(wpath.begin(), wpath.end());
    (void)m.write_ansi_string(out, narrow);
    m.set_return(static_cast<u64>(hr::S_OK));
}

void shell32_SHGetKnownFolderPath(Marshaler& m, ShellPathManager& mgr) {
    // HRESULT SHGetKnownFolderPath(REFKNOWNFOLDERID rfid, DWORD dwFlags,
    //   HANDLE hToken, PWSTR *ppszPath)
    // Folders and results come from the generated Windows table
    // (known_folder_table.inc); hToken selects a user, and the
    // capsule has exactly one, so NULL and its token agree.
    const GuestAddr rfid_ptr = m.arg_ptr(0);
    const u32 flags = static_cast<u32>(m.arg(1));
    const GuestAddr ppszPath = m.arg_ptr(3);
    if (ppszPath == 0) {
        m.set_return(static_cast<u64>(hr::E_INVALIDARG));
        return;
    }
    // Learn: the caller frees *ppszPath "whether SHGetKnownFolderPath
    // succeeds or not"; Windows stores NULL on failure
    // (shell_paths_probe outNull=1).
    (void)m.write_ptr(ppszPath, 0);
    u8 guid[16]{};
    if (rfid_ptr == 0 || m.memory().read_bytes(rfid_ptr, guid, 16).is_err()) {
        m.set_return(static_cast<u64>(hr::E_INVALIDARG));
        return;
    }
    std::wstring wpath;
    const u32 result =
        mgr.get_known_folder_path_by_guid(guid, flags, m.cpu_is_64bit(), wpath);
    if (result != hr::S_OK) {
        m.set_return(static_cast<u64>(result));
        return;
    }
    // The string comes from the COM task allocator (CoTaskMemFree).
    const GuestAddr str_addr = mgr.task_memory().allocate((wpath.size() + 1) * 2);
    if (str_addr == 0) {
        m.set_return(static_cast<u64>(0x8007000Eu)); // E_OUTOFMEMORY
        return;
    }
    for (usize i = 0; i < wpath.size(); ++i) {
        (void)m.write_u16(str_addr + i * 2, static_cast<u16>(wpath[i]));
    }
    (void)m.write_u16(str_addr + wpath.size() * 2, 0);
    (void)m.write_ptr(ppszPath, str_addr);
    m.set_return(static_cast<u64>(hr::S_OK));
}

void shell32_CommandLineToArgvW(Marshaler& m, ShellPathManager& mgr) {
    // LPWSTR* CommandLineToArgvW(LPCWSTR lpCmdLine, int* pNumArgs)
    GuestAddr cmd_ptr = m.arg_ptr(0);
    GuestAddr num_args_ptr = m.arg_ptr(1);
    GuestAddr result = mgr.command_line_to_argv_guest(m, cmd_ptr, num_args_ptr);
    m.set_return(static_cast<u64>(result));
}

// int SHCreateDirectoryExW(HWND, PCWSTR pszPath, const SECURITY_ATTRIBUTES*)
// The return value doubles as the last error (create_directory_ex).
void shell32_SHCreateDirectoryExW(Marshaler& m, ShellPathManager& mgr) {
    const GuestAddr path_addr = m.arg_ptr(1);
    const std::string path = path_addr != 0
        ? m.read_wide_string(path_addr, 32768).value_or("") : std::string{};
    m.set_return(mgr.create_directory_ex(path));
}

void shell32_SHCreateDirectoryExA(Marshaler& m, ShellPathManager& mgr) {
    const GuestAddr path_addr = m.arg_ptr(1);
    std::string path;
    if (path_addr != 0) {
        // ANSI (CP_ACP) path, not UTF-8.
        const std::string bytes =
            m.read_ansi_string(path_addr, 32768).value_or("");
        std::vector<u16> wide(bytes.size() + 1, 0);
        const auto converted = codepage::multi_byte_to_wide(
            codepage::kCpAcp, 0, reinterpret_cast<const u8*>(bytes.data()),
            bytes.size(), wide.data(), wide.size());
        path = utf16_to_utf8(wide.data(), static_cast<int>(converted.count));
    }
    m.set_return(mgr.create_directory_ex(path));
}

// int SHCreateDirectory(HWND, PCWSTR) -- shell32 ordinal 165: the same
// operation as SHCreateDirectoryExW(hwnd, path, NULL) (Learn; measured
// identical codes in s7_shell_probe.expected).
void shell32_SHCreateDirectory(Marshaler& m, ShellPathManager& mgr) {
    const GuestAddr path_addr = m.arg_ptr(1);
    const std::string path = path_addr != 0
        ? m.read_wide_string(path_addr, 32768).value_or("") : std::string{};
    m.set_return(mgr.create_directory_ex(path));
}

// BROWSEINFOW structure (32-bit):
//   HWND hwndOwner;         // 0
//   LPCITEMIDLIST pidlRoot; // 4
//   LPWSTR pszDisplayName;  // 8
//   LPCWSTR lpszTitle;      // 12
//   UINT ulFlags;           // 16
//   BFFCALLBACK lpfn;       // 20
//   LPARAM lParam;          // 24
//   int iImage;             // 28
void shell32_SHBrowseForFolderW(Marshaler& m, ShellPathManager& mgr) {
    GuestAddr bi_ptr = m.arg_ptr(0);
    if (bi_ptr == 0) {
        m.set_return(0);
        return;
    }

    GuestAddr title_ptr = 0;
    auto title_addr_result = m.memory().read_u32(bi_ptr + 12);
    if (title_addr_result.is_ok()) {
        title_ptr = title_addr_result.value();
    }

    std::wstring title = L"Select Folder";
    if (title_ptr != 0) {
        auto title_result = m.read_wide_string(title_ptr, 256);
        if (title_result.is_ok()) {
            const std::string& narrow = title_result.value();
            title.clear();
            for (char c : narrow) {
                title.push_back(static_cast<wchar_t>(static_cast<unsigned char>(c)));
            }
        }
    }

    GuestAddr pidl = mgr.browse_for_folder(title);

    if (pidl != 0) {
        std::wstring selected_path;
        if (mgr.get_path_from_pidl(pidl, selected_path)) {
            write_browse_folder_path_wide(
                m, bi_ptr, wstring_to_utf8(selected_path));
        }
    }

    VITREO_TRACE( "[shell32] SHBrowseForFolderW: pidl=0x%llx, setting return\n",
                 (unsigned long long)pidl);
    m.set_return(static_cast<u64>(pidl));
}

// SHBrowseForFolderA -- same BROWSEINFO layout on 32-bit; ANSI title / path
// buffers. Callers GetProcAddress the A export.
void shell32_SHBrowseForFolderA(Marshaler& m, ShellPathManager& mgr) {
    GuestAddr bi_ptr = m.arg_ptr(0);
    if (bi_ptr == 0) {
        m.set_return(0);
        return;
    }

    GuestAddr title_ptr = 0;
    auto title_addr_result = m.memory().read_u32(bi_ptr + 12);
    if (title_addr_result.is_ok()) {
        title_ptr = title_addr_result.value();
    }

    std::wstring title = L"Select Folder";
    if (title_ptr != 0) {
        auto title_result = m.read_ansi_string(title_ptr, 256);
        if (title_result.is_ok()) {
            const std::string& narrow = title_result.value();
            title.clear();
            for (unsigned char c : narrow) {
                title.push_back(static_cast<wchar_t>(c));
            }
        }
    }

    GuestAddr pidl = mgr.browse_for_folder(title);

    if (pidl != 0) {
        std::wstring selected_path;
        if (mgr.get_path_from_pidl(pidl, selected_path)) {
            std::string ansi_path(selected_path.begin(), selected_path.end());
            write_browse_folder_path_ansi(m, bi_ptr, ansi_path);
        }
    }

    VITREO_TRACE(
        "[shell32] SHBrowseForFolderA: pidl=0x%llx\n",
        static_cast<unsigned long long>(pidl));
    m.set_return(static_cast<u64>(pidl));
}

// SHGetPathFromIDListW (2 args: pidl, pszPath; stdcall_bytes=8)
void shell32_SHGetPathFromIDListW(Marshaler& m, ShellPathManager& mgr) {
    GuestAddr pidl = m.arg_ptr(0);
    GuestAddr path_buf = m.arg_ptr(1);

    VITREO_TRACE( "[shell32] SHGetPathFromIDListW: pidl=%llx path_buf=%llx\n",
                 (unsigned long long)pidl, (unsigned long long)path_buf);

    if (pidl == 0 || path_buf == 0) {
        m.set_return(0);  // FALSE
        return;
    }

    std::wstring path;
    if (!mgr.get_path_from_pidl(pidl, path)) {
        VITREO_TRACE( "[shell32] SHGetPathFromIDListW: PIDL not found\n");
        m.set_return(0);  // FALSE
        return;
    }

    // Convert wide path to UTF-8, then write as wide string
    std::string utf8_path = wstring_to_utf8(path);
    VITREO_TRACE( "[shell32] SHGetPathFromIDListW: path='%s'\n", utf8_path.c_str());
    
    (void)m.write_wide_string(path_buf, utf8_path);

    m.set_return(1);  // TRUE
}

void shell32_SHGetPathFromIDListA(Marshaler& m, ShellPathManager& mgr) {
    GuestAddr pidl = m.arg_ptr(0);
    GuestAddr path_buf = m.arg_ptr(1);
    std::wstring path;
    if (pidl == 0 || path_buf == 0 || !mgr.get_path_from_pidl(pidl, path)) {
        VITREO_TRACE(
            "[shell32] SHGetPathFromIDListA: pidl=0x%llx path_buf=0x%llx -> FALSE\n",
            static_cast<unsigned long long>(pidl),
            static_cast<unsigned long long>(path_buf));
        m.set_return(0);
        return;
    }
    std::string ansi(path.begin(), path.end());
    (void)m.write_ansi_string(path_buf, ansi);
    VITREO_TRACE(
        "[shell32] SHGetPathFromIDListA: pidl=0x%llx -> '%s'\n",
        static_cast<unsigned long long>(pidl), ansi.c_str());
    m.set_return(1);
}

// void SHFree(void* pv) -- shell32 ordinal 195 (dumpbin shell32.dll).
void shell32_SHFree(Marshaler& m, ShellPathManager& mgr) {
    mgr.sh_free(m.arg_ptr(0));
}

// shell32 does not export CoTaskMemFree (Windows 11 export table);
// PIDLs are ole32 task memory, freed by ole32!CoTaskMemFree.
void shell32_SHFileOperationW(Marshaler& m, ShellPathManager& mgr) {
    GuestAddr file_op_ptr = m.arg_ptr(0);
    m.set_return(static_cast<u64>(mgr.file_operation(m, file_op_ptr)));
}

// SHGetFileInfoW (5 args, stdcall_bytes=20)
void shell32_SHGetFileInfoW(Marshaler& m, ShellPathManager& mgr) {
    m.set_return(mgr.get_file_info(m));
}

void shell32_SHGetFileInfoA(Marshaler& m, ShellPathManager& mgr) {
    m.set_return(mgr.get_file_info_ansi(m));
}

// SHGetSpecialFolderLocation (3 args: HWND, int csidl, PIDLIST_ABSOLUTE*, stdcall_bytes=12)
void shell32_SHGetSpecialFolderLocation(Marshaler& m, ShellPathManager& mgr) {
    // Win32 rejects a NULL out-pidl pointer with E_INVALIDARG.
    if (m.arg(2) == 0) { m.set_return(0x80070057u /* E_INVALIDARG */); return; }
    auto csidl = static_cast<i32>(m.arg32(1));
    GuestAddr pidl = 0;
    // The PIDL out-parameter is pointer-sized, and a 32-bit caller
    // sees the WOW64 folder view.
    u32 result = mgr.get_special_folder_location(csidl, pidl, m.cpu_is_64bit());
    (void)m.write_ptr(m.arg_ptr(2), result == hr::S_OK ? pidl : 0);
    m.set_return(static_cast<u64>(result));
}

// ShellExecuteW (6 args, stdcall_bytes=24)
// HINSTANCE ShellExecuteW(HWND hwnd, LPCWSTR lpOperation, LPCWSTR lpFile,
//     LPCWSTR lpParameters, LPCWSTR lpDirectory, INT nShowCmd)
void shell32_ShellExecuteW(Marshaler& m, ShellPathManager& mgr) {
    (void)m.arg(0); // hwnd
    GuestAddr op_ptr    = m.arg_ptr(1);
    GuestAddr file_ptr  = m.arg_ptr(2);
    GuestAddr param_ptr = m.arg_ptr(3);
    GuestAddr dir_ptr   = m.arg_ptr(4);
    i32 show_cmd        = static_cast<i32>(m.arg(5));

    std::string operation, file, params, directory;
    if (op_ptr)    { auto r = m.read_wide_string(op_ptr);    if (r.is_ok()) operation = r.value(); }
    if (file_ptr)  { auto r = m.read_wide_string(file_ptr);  if (r.is_ok()) file      = r.value(); }
    if (param_ptr) { auto r = m.read_wide_string(param_ptr); if (r.is_ok()) params    = r.value(); }
    if (dir_ptr)   { auto r = m.read_wide_string(dir_ptr);   if (r.is_ok()) directory  = r.value(); }

    u64 result = mgr.shell_execute(operation, file, params, directory,
                                   show_cmd);
    m.set_return(result);
}

// ShellExecuteA -- ANSI variant. Reads strings as ANSI and delegates
// to the same shell_execute() helper.
void shell32_ShellExecuteA(Marshaler& m, ShellPathManager& mgr) {
    (void)m.arg(0); // hwnd
    GuestAddr op_ptr    = m.arg_ptr(1);
    GuestAddr file_ptr  = m.arg_ptr(2);
    GuestAddr param_ptr = m.arg_ptr(3);
    GuestAddr dir_ptr   = m.arg_ptr(4);
    i32 show_cmd        = static_cast<i32>(m.arg(5));

    std::string operation, file, params, directory;
    if (op_ptr)    { auto r = m.read_ansi_string(op_ptr);    if (r.is_ok()) operation = r.value(); }
    if (file_ptr)  { auto r = m.read_ansi_string(file_ptr);  if (r.is_ok()) file      = r.value(); }
    if (param_ptr) { auto r = m.read_ansi_string(param_ptr); if (r.is_ok()) params    = r.value(); }
    if (dir_ptr)   { auto r = m.read_ansi_string(dir_ptr);   if (r.is_ok()) directory = r.value(); }

    VITREO_TRACE("[shell32] ShellExecuteA: op='%s' file='%s' params='%s' dir='%s' show=%d\n",
                 operation.c_str(), file.c_str(), params.c_str(),
                 directory.c_str(), show_cmd);

    u64 result = mgr.shell_execute(operation, file, params, directory,
                                   show_cmd);
    m.set_return(result);
}

// FindExecutableA/W (3 args)
// HINSTANCE FindExecutableA(LPCSTR lpFile, LPCSTR lpDirectory,
//                           LPSTR lpResult)
//
// Returns a value > 32 on success and writes the associated executable's
// path to lpResult (a MAX_PATH buffer). Values <= 32 are SE_ERR_* codes.
// Vitreo resolves a file that is itself executable to its own path. Any
// other existing file reports SE_ERR_NOASSOC with an empty result: Windows
// does the same for a class registered under HKCU\Software\Classes whose
// open command ShellExecute runs (shell_assoc_probe find_doc*,
// find_ext_key_shell); an in-box type answers its handler (find_txt).
template <bool wide>
void shell32_FindExecutable(Marshaler& m, ShellPathManager& mgr) {
    constexpr u64 SE_ERR_FNF = 2;        // file not found
    constexpr u64 SE_ERR_NOASSOC = 31;   // no association
    constexpr u64 SE_SUCCESS = 42;       // any value > 32

    const GuestAddr file_ptr = m.arg_ptr(0);
    const GuestAddr dir_ptr = m.arg_ptr(1);
    const GuestAddr result_ptr = m.arg_ptr(2);

    std::string file, directory;
    if (file_ptr) {
        auto r = wide ? m.read_wide_string(file_ptr) : m.read_ansi_string(file_ptr);
        if (r.is_ok()) file = r.value();
    }
    if (dir_ptr) {
        auto r = wide ? m.read_wide_string(dir_ptr) : m.read_ansi_string(dir_ptr);
        if (r.is_ok()) directory = r.value();
    }

    const auto write_result = [&](std::string_view value) {
        return wide ? m.write_wide_string(result_ptr, value)
                    : m.write_ansi_string(result_ptr, value);
    };
    if (result_ptr == 0 || write_result("").is_err()) {
        m.set_return(5); // SE_ERR_ACCESSDENIED
        return;
    }

    if (file.empty()) {
        VITREO_TRACE("[shell32] FindExecutableA: empty file -> SE_ERR_FNF\n");
        m.set_return(SE_ERR_FNF);
        return;
    }

    // A relative name is resolved against lpDirectory when supplied.
    std::string path = file;
    const bool absolute = file.size() >= 2 && file[1] == ':';
    if (!absolute && !directory.empty()) {
        path = directory;
        if (path.back() != '\\' && path.back() != '/') path += '\\';
        path += file;
    }

    if (mgr.vfs().stat(path).is_err()) {
        VITREO_TRACE("[shell32] FindExecutableA: '%s' not found\n",
                     path.c_str());
        m.set_return(SE_ERR_FNF);
        return;
    }

    std::string lowered = path;
    std::transform(lowered.begin(), lowered.end(), lowered.begin(),
                   [](unsigned char c) {
                       return static_cast<char>(std::tolower(c));
                   });
    const bool is_executable =
        lowered.size() >= 4 &&
        (lowered.compare(lowered.size() - 4, 4, ".exe") == 0 ||
         lowered.compare(lowered.size() - 4, 4, ".com") == 0 ||
         lowered.compare(lowered.size() - 4, 4, ".bat") == 0 ||
         lowered.compare(lowered.size() - 4, 4, ".cmd") == 0 ||
         lowered.compare(lowered.size() - 4, 4, ".pif") == 0);

    if (!is_executable) {
        // An in-box document type (shell_assoc_probe find_txt: 42 and
        // Notepad's path) answers with its handler; Vitreo's in-box
        // handlers are notepad.exe and vitreo_open.exe
        // (Registry::seed_inbox_document_classes). Classes an application
        // registers answer SE_ERR_NOASSOC as measured (find_doc*).
        const usize dot = path.find_last_of('.');
        const usize slash = path.find_last_of("\\/");
        if (dot != std::string::npos && (slash == std::string::npos || dot > slash)) {
            const ShellAssociation assoc = mgr.document_association(path.substr(dot), "");
            std::string program, rest;
            if (assoc.status == ShellAssociation::Status::Found)
                split_association_command(assoc.command, program, rest);
            const usize leaf_at = program.find_last_of("\\/");
            const std::string leaf = leaf_at == std::string::npos ? program : program.substr(leaf_at + 1);
            if (!program.empty() && (ascii_iequals(leaf, "notepad.exe") || ascii_iequals(leaf, "vitreo_open.exe")) &&
                write_result(program).is_ok()) {
                m.set_return(SE_SUCCESS);
                return;
            }
        }
        VITREO_TRACE("[shell32] FindExecutableA: '%s' has no capsule "
                     "association -> SE_ERR_NOASSOC\n", path.c_str());
        m.set_return(SE_ERR_NOASSOC);
        return;
    }

    if (write_result(path).is_err()) {
        m.set_return(SE_ERR_FNF);
        return;
    }
    VITREO_TRACE("[shell32] FindExecutableA: '%s' -> '%s'\n",
                 file.c_str(), path.c_str());
    m.set_return(SE_SUCCESS);
}

// ShellExecuteExW (1 arg, stdcall_bytes=4)
// BOOL ShellExecuteExW(SHELLEXECUTEINFOW* pExecInfo)
// BOOL ShellExecuteEx{W,A}(SHELLEXECUTEINFO* pExecInfo): one
// implementation for both; the A form used to hard-code the x86 offsets
// (lpVerb read as lpFile on x64) and wrote a 32-bit hInstApp.
void shell_execute_ex(Marshaler& m, ShellPathManager& mgr, bool wide) {
    GuestAddr sei = m.arg_ptr(0);
    if (sei == 0) {
        m.set_return(0);
        return;
    }

    // SHELLEXECUTEINFOW. Every pointer field is pointer-sized and the
    // struct is pointer-aligned, so the offsets differ per bitness:
    //
    //          x86                     x64
    //   +0  cbSize(4)             +0  cbSize(4)
    //   +4  fMask(4)              +4  fMask(4)
    //   +8  hwnd(4)               +8  hwnd(8)
    //  +12  lpVerb(4)            +16  lpVerb(8)
    //  +16  lpFile(4)            +24  lpFile(8)
    //  +20  lpParameters(4)      +32  lpParameters(8)
    //  +24  lpDirectory(4)       +40  lpDirectory(8)
    //  +28  nShow(4)             +48  nShow(4)
    //  +32  hInstApp(4)          +56  hInstApp(8)
    //  +56  hProcess(4)         +104  hProcess(8)
    //
    // This read the x86 offsets unconditionally. On an x64 guest that shifts
    // every field by one slot: lpFile lands on lpVerb, so Cerious AASM's
    // "Open Directory" arrived as op='' file='explore' show=22336 -- the VERB
    // in the FILE slot and garbage for nShow -- and the call could not
    // possibly do anything but fail. Measured from the trace.
    const bool w64 = m.cpu_is_64bit();
    const u32 off_verb   = w64 ? 16u : 12u;
    const u32 off_file   = w64 ? 24u : 16u;
    const u32 off_params = w64 ? 32u : 20u;
    const u32 off_dir    = w64 ? 40u : 24u;
    const u32 off_nshow  = w64 ? 48u : 28u;
    const u32 off_hinst  = w64 ? 56u : 32u;
    const u32 off_hproc  = w64 ? 104u : 56u;

    auto fmask_r = m.read_u32(sei + 4);
    u32 fmask = fmask_r.is_ok() ? fmask_r.value() : 0;

    auto verb_ptr_r  = m.read_ptr(sei + off_verb);
    auto file_ptr_r  = m.read_ptr(sei + off_file);
    auto param_ptr_r = m.read_ptr(sei + off_params);
    auto dir_ptr_r   = m.read_ptr(sei + off_dir);
    auto nshow_r     = m.read_u32(sei + off_nshow);

    GuestAddr verb_ptr  = verb_ptr_r.is_ok()  ? verb_ptr_r.value()  : 0;
    GuestAddr file_ptr  = file_ptr_r.is_ok()  ? file_ptr_r.value()  : 0;
    GuestAddr param_ptr = param_ptr_r.is_ok() ? param_ptr_r.value() : 0;
    GuestAddr dir_ptr   = dir_ptr_r.is_ok()   ? dir_ptr_r.value()   : 0;
    i32 show_cmd        = nshow_r.is_ok() ? static_cast<i32>(nshow_r.value()) : 1;

    // SHELLEXECUTEINFOA has the identical layout; its strings are
    // CP_ACP, not UTF-8.
    const auto read_text = [&m, wide](GuestAddr at) -> std::string {
        if (at == 0) return {};
        if (wide) return m.read_wide_string(at).value_or("");
        const std::string bytes = m.read_ansi_string(at).value_or("");
        std::vector<u16> units(bytes.size() + 1, 0);
        const auto r = codepage::multi_byte_to_wide(
            codepage::kCpAcp, 0, reinterpret_cast<const u8*>(bytes.data()),
            bytes.size(), units.data(), units.size());
        return utf16_to_utf8(units.data(), static_cast<int>(r.count));
    };
    std::string operation = read_text(verb_ptr);
    std::string file = read_text(file_ptr);
    std::string params = read_text(param_ptr);
    std::string directory = read_text(dir_ptr);

    VITREO_TRACE("[shell32] ShellExecuteEx%c: op='%s' file='%s' params='%s' dir='%s' show=%d mask=0x%x\n",
                 wide ? 'W' : 'A', operation.c_str(), file.c_str(),
                 params.c_str(), directory.c_str(), show_cmd, fmask);

    // fMask (Learn SHELLEXECUTEINFOW):
    constexpr u32 SEE_MASK_CLASSNAME = 0x00000001;
    constexpr u32 SEE_MASK_CLASSKEY = 0x00000003;
    constexpr u32 SEE_MASK_IDLIST = 0x00000004;
    constexpr u32 SEE_MASK_NOCLOSEPROCESS = 0x00000040;
    constexpr u32 SEE_MASK_DOENVSUBST = 0x00000200;
    constexpr u32 SEE_MASK_WAITFORINPUTIDLE = 0x02000000;
    const u32 off_idlist = w64 ? 64u : 36u;
    const u32 off_class = w64 ? 72u : 40u;
    if ((fmask & SEE_MASK_DOENVSUBST) != 0) {
        file = mgr.expand_environment(file);
        directory = mgr.expand_environment(directory);
    }
    if ((fmask & SEE_MASK_IDLIST) != 0 && file.empty()) {
        const GuestAddr pidl = static_cast<GuestAddr>(
            m.read_ptr(sei + off_idlist).value_or(0));
        std::string pidl_file;
        if (pidl != 0 && mgr.path_for_pidl(pidl, pidl_file)) file = pidl_file;
    }
    std::string class_name;
    if ((fmask & SEE_MASK_CLASSKEY) == SEE_MASK_CLASSNAME) {
        const GuestAddr cls = static_cast<GuestAddr>(
            m.read_ptr(sei + off_class).value_or(0));
        if (cls != 0) class_name = read_text(cls);
    } else if ((fmask & SEE_MASK_CLASSKEY) == SEE_MASK_CLASSKEY) {
        std::fprintf(stderr,
            "[vitreo] UNIMPLEMENTED shell32!ShellExecuteExW: "
            "SEE_MASK_CLASSKEY (hkeyClass) ignored\n");
    }
    if ((fmask & SEE_MASK_WAITFORINPUTIDLE) != 0) {
        static bool warned = false;
        if (!warned) {
            warned = true;
            std::fprintf(stderr,
                "[vitreo] UNIMPLEMENTED shell32!ShellExecuteExW: "
                "SEE_MASK_WAITFORINPUTIDLE (child input-idle not observable)\n");
        }
    }

    constexpr u32 SEE_MASK_FLAG_NO_UI = 0x00000400;
    constexpr u32 SEE_MASK_ASYNCOK = 0x00100000;
    ShellExecuteUi ui;
    ui.error_ui = (fmask & SEE_MASK_FLAG_NO_UI) == 0;
    ui.async_ok = (fmask & SEE_MASK_ASYNCOK) != 0;
    u32 process_handle = 0;
    u64 result = mgr.shell_execute(operation, file, params, directory,
                                   show_cmd, &process_handle, class_name, ui);

    // hInstApp and hProcess are pointer-sized HANDLEs, so they move
    // with bitness like every other field above.
    (void)m.write_ptr(sei + off_hinst, result);

    // Learn: hProcess "is always NULL unless SEE_MASK_NOCLOSEPROCESS"
    // (shell_paths_probe see_missing hProcNull=1); a handle the
    // caller did not ask for is closed rather than leaked.
    if ((fmask & SEE_MASK_NOCLOSEPROCESS) != 0) {
        (void)m.write_ptr(sei + off_hproc, static_cast<u64>(process_handle));
    } else {
        (void)m.write_ptr(sei + off_hproc, 0);
        mgr.close_guest_handle(process_handle);
    }

    m.set_return(result > 32 ? 1u : 0u);
}

void shell32_ShellExecuteExW(Marshaler& m, ShellPathManager& mgr) {
    shell_execute_ex(m, mgr, true);
}

void shell32_ShellExecuteExA(Marshaler& m, ShellPathManager& mgr) {
    shell_execute_ex(m, mgr, false);
}

// IsUserAnAdmin -- ordinal 680, 0 args, stdcall_bytes=0
void shell32_IsUserAnAdmin(Marshaler& m, ShellPathManager& mgr) {
    m.set_return(static_cast<u64>(mgr.is_user_an_admin()));
}

// INT ShellAboutA/W(HWND hWnd, LPCTSTR szApp, LPCTSTR szOtherStuff, HICON hIcon)
void shell_about(Marshaler& m, ShellPathManager& mgr, bool wide) {
    auto read_text = [&](GuestAddr p, std::string& out) {
        auto text = wide ? m.read_wide_string(p) : m.read_ansi_string(p);
        if (text.is_err()) return false;
        out = text.value();
        return true;
    };
    const GuestAddr app_ptr = m.arg_ptr(1);
    const GuestAddr other_ptr = m.arg_ptr(2);
    std::string app, other;
    // szApp is required. The error for a missing or unreadable string needs
    // an oracle row.
    if (app_ptr == 0 || !read_text(app_ptr, app) ||
        (other_ptr != 0 && !read_text(other_ptr, other))) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0u);
        return;
    }
    m.set_return(mgr.shell_about(m.arg(0), app, other, m.arg(3)));
}

// ShellAboutW -- 4 args (hWnd, szApp, szOtherStuff, hIcon), stdcall_bytes=16
void shell32_ShellAboutW(Marshaler& m, ShellPathManager& mgr) {
    shell_about(m, mgr, true);
}

// SHGetSpecialFolderPathW -- 4 args, stdcall_bytes=16
void shell32_SHGetSpecialFolderPathW(Marshaler& m, ShellPathManager& mgr) {
    // BOOL SHGetSpecialFolderPathW(HWND hwndOwner, LPWSTR lpszPath, int csidl, BOOL fCreate)
    [[maybe_unused]] auto hwnd = m.arg(0);
    auto lpszPath = m.arg_ptr(1);
    auto csidl_val = static_cast<i32>(m.arg32(2));
    // Learn: "If this value is nonzero, the folder is created";
    // otherwise a missing folder fails. 32-bit callers get the WOW64
    // view (Program Files (x86) etc.).
    constexpr i32 CSIDL_FLAG_CREATE = 0x8000;
    if (m.arg32(3) != 0) csidl_val |= CSIDL_FLAG_CREATE;

    std::wstring wpath;
    u32 hr = mgr.get_folder_path(csidl_val, wpath, true, m.cpu_is_64bit());
    if (hr == hr::S_OK && lpszPath != 0) {
        // Convert to narrow string and use write_wide_string
        std::string narrow(wpath.begin(), wpath.end());
        (void)m.write_wide_string(lpszPath, narrow);
        m.set_return(1u); // TRUE
    } else {
        m.set_return(0u); // FALSE
    }
}

// int SHFileOperationA(LPSHFILEOPSTRUCTA lpFileOp)
//
//   typedef struct _SHFILEOPSTRUCTA {   // x86 layout, 1-byte packed
//     HWND   hwnd;              // +0
//     UINT   wFunc;             // +4
//     PCZZSTR pFrom;            // +8   double-NUL terminated list
//     PCZZSTR pTo;              // +12
//     FILEOP_FLAGS fFlags;      // +16  (WORD)
//     BOOL   fAnyOperationsAborted; // +18
//     LPVOID hNameMappings;     // +22
//     PCSTR  lpszProgressTitle; // +26
//   } SHFILEOPSTRUCTA;          // 30 bytes, /Zp1 -- the WORD at +16 makes
//                               // every following field unaligned.
//
// Only the operations Vitreo can carry out through the capsule VFS are
// performed; anything else reports a real error code so a guest never
// believes a copy happened that did not.
void shell32_SHFileOperationA(Marshaler& m, ShellPathManager& mgr) {
    constexpr u32 FO_MOVE   = 0x0001;
    constexpr u32 FO_COPY   = 0x0002;
    constexpr u32 FO_DELETE = 0x0003;
    constexpr u32 FO_RENAME = 0x0004;
    // Shell error codes (DE_*), which are not Win32 error codes.
    constexpr u32 DE_INVALIDFILES = 0x7C;
    constexpr u32 DE_OPCANCELLED  = 0x75;
    constexpr u32 ERROR_GEN_FAILURE_SHELL = 0x1F;

    const GuestAddr op = m.arg_ptr(0);
    if (op == 0) {
        m.set_return(DE_INVALIDFILES);
        return;
    }

    const bool is_64bit = m.cpu_is_64bit();
    // On x64 the pointers widen to 8 bytes but the struct stays
    // 1-byte packed, so the offsets shift rather than realign.
    const GuestAddr func_off  = is_64bit ? 8 : 4;
    const GuestAddr from_off  = is_64bit ? 16 : 8;
    const GuestAddr to_off    = is_64bit ? 24 : 12;
    const GuestAddr flags_off = is_64bit ? 32 : 16;
    const GuestAddr aborted_off = flags_off + 2;

    auto func_res = m.read_u32(op + func_off);
    auto from_res = m.read_ptr(op + from_off);
    auto to_res   = m.read_ptr(op + to_off);
    auto flags_res = m.read_u16(op + flags_off);
    if (func_res.is_err() || from_res.is_err()) {
        m.set_return(DE_INVALIDFILES);
        return;
    }
    const u32 func = func_res.value();
    const u16 flags = flags_res.is_ok() ? flags_res.value() : 0;

    // pFrom/pTo are double-NUL terminated lists of NUL-separated
    // paths, not plain strings.
    const auto read_path_list =
        [&m](GuestAddr list) -> std::vector<std::string> {
        std::vector<std::string> paths;
        if (list == 0) return paths;
        GuestAddr cursor = list;
        for (usize guard = 0; guard < 4096; ++guard) {
            auto entry = m.read_ansi_string(cursor);
            if (entry.is_err() || entry.value().empty()) break;
            cursor += entry.value().size() + 1;
            paths.push_back(entry.value());
        }
        return paths;
    };

    const std::vector<std::string> source_specs =
        read_path_list(static_cast<GuestAddr>(from_res.value()));
    const std::vector<std::string> destinations =
        read_path_list(to_res.is_ok()
                           ? static_cast<GuestAddr>(to_res.value())
                           : 0);

    if (source_specs.empty()) {
        m.set_return(DE_INVALIDFILES);
        return;
    }
    // A source spec may name a set ("dir\\*"), which the shell expands
    // before it does anything. FO_COPY re-expands inside
    // copy_operation, so it keeps the unexpanded specs.
    bool had_wildcard = false;
    const std::vector<std::string> sources =
        mgr.expand_wildcard_sources(source_specs, had_wildcard);
    if (sources.empty()) {
        m.set_return(DE_INVALIDFILES);
        return;
    }

    auto& vfs = mgr.vfs();
    u32 result = 0;
    bool aborted = false;

    switch (func) {
    case FO_DELETE:
        for (const std::string& source : sources) {
            // FO_DELETE on a directory takes its contents with it.
            if (!mgr.remove_tree(source)) {
                std::fprintf(stderr,
                    "[shell32] SHFileOperationA FO_DELETE \"%s\" "
                    "failed\n", source.c_str());
                result = ERROR_GEN_FAILURE_SHELL;
                aborted = true;
            }
        }
        break;

    case FO_RENAME:
    case FO_MOVE: {
        if (destinations.empty()) {
            m.set_return(DE_INVALIDFILES);
            return;
        }
        // With one destination and several sources the destination is
        // a target directory; with matching counts it is 1:1. A
        // wildcard source is always a set, so its destination is the
        // directory the set lands in.
        const bool one_to_one =
            !had_wildcard && destinations.size() == sources.size();
        if (!one_to_one && !mgr.ensure_directory(destinations[0])) {
            m.set_return(DE_INVALIDFILES);
            return;
        }
        for (usize i = 0; i < sources.size(); ++i) {
            std::string target = one_to_one ? destinations[i]
                                            : destinations[0];
            if (!one_to_one) {
                const usize slash = sources[i].find_last_of("\\/");
                const std::string leaf =
                    slash == std::string::npos
                        ? sources[i] : sources[i].substr(slash + 1);
                if (!target.empty() && target.back() != '\\') {
                    target.push_back('\\');
                }
                target += leaf;
            }
            if (vfs.rename(sources[i], target).is_err() &&
                !(mgr.copy_tree(sources[i], target) &&
                  mgr.remove_tree(sources[i]))) {
                // rename refuses a cross-filesystem move, and a move
                // onto an existing directory; the copy+delete fallback
                // covers both.
                std::fprintf(stderr,
                    "[shell32] SHFileOperationA FO_MOVE \"%s\" -> "
                    "\"%s\" failed\n",
                    sources[i].c_str(), target.c_str());
                result = ERROR_GEN_FAILURE_SHELL;
                aborted = true;
            }
        }
        break;
    }

    case FO_COPY: {
        if (destinations.empty()) {
            m.set_return(DE_INVALIDFILES);
            return;
        }
        result =
            static_cast<u32>(mgr.copy_operation(source_specs, destinations));
        aborted = result != 0;
        break;
    }

    default:
        std::fprintf(stderr,
            "[shell32] SHFileOperationA wFunc=0x%x (flags=0x%x) is "
            "not implemented -> DE_OPCANCELLED\n", func, flags);
        result = DE_OPCANCELLED;
        aborted = true;
        break;
    }

    (void)m.write_u32(op + aborted_off, aborted ? 1u : 0u);
    m.set_return(result);
}

// BOOL SHGetSpecialFolderPathA(HWND, LPSTR lpszPath, int csidl, BOOL fCreate)
void shell32_SHGetSpecialFolderPathA(Marshaler& m, ShellPathManager& mgr) {
    [[maybe_unused]] auto hwnd = m.arg(0);
    auto lpszPath = m.arg_ptr(1);
    auto csidl_val = static_cast<i32>(m.arg32(2));
    constexpr i32 CSIDL_FLAG_CREATE = 0x8000;
    if (m.arg32(3) != 0) csidl_val |= CSIDL_FLAG_CREATE;

    if (lpszPath == 0) {
        m.set_return(0u);
        return;
    }
    std::wstring wpath;
    const u32 hr = mgr.get_folder_path(csidl_val, wpath, true, m.cpu_is_64bit());
    if (hr != hr::S_OK) {
        m.set_return(0u);
        return;
    }
    // The guest paths this returns are Windows paths inside the
    // capsule and stay within the ANSI range, so the narrowing here
    // cannot lose a character.
    const std::string narrow(wpath.begin(), wpath.end());
    m.set_return(m.write_ansi_string(lpszPath, narrow).is_ok() ? 1u
                                                              : 0u);
}

// ShellAboutA(hWnd, szApp, szOtherStuff, hIcon) → INT
void shell32_ShellAboutA(Marshaler& m, ShellPathManager& mgr) {
    shell_about(m, mgr, false);
}

// SHChangeNotify(LONG wEventId, UINT uFlags, LPCVOID dwItem1, LPCVOID dwItem2) -- void
// 4 args, stdcall_bytes=16
void shell32_SHChangeNotify(Marshaler& m) {
    (void)m.arg(0); (void)m.arg(1); (void)m.arg(2); (void)m.arg(3);
    // void return -- no-op
}

// void DragFinish(HDROP hDrop): releases the HDROP.
void shell32_DragFinish(Marshaler& m, ShellPathManager& mgr) {
    mgr.drag_finish(m.arg(0));
}

// BOOL DragQueryPoint(HDROP hDrop, POINT* ppt)
// https://learn.microsoft.com/en-us/windows/win32/api/shellapi/nf-shellapi-dragquerypoint
void shell32_DragQueryPoint(Marshaler& m, ShellPathManager& mgr) {
    m.set_return(mgr.drag_query_point(m, m.arg(0), m.arg_ptr(1)));
}

// UINT DragQueryFileW(HDROP hDrop, UINT iFile, LPWSTR lpszFile, UINT cch)
// https://learn.microsoft.com/en-us/windows/win32/api/shellapi/nf-shellapi-dragqueryfilew
void shell32_DragQueryFileW(Marshaler& m, ShellPathManager& mgr) {
    m.set_return(mgr.drag_query_file(m, m.arg(0), m.arg32(1), m.arg_ptr(2),
                                     m.arg32(3), /*wide=*/true));
}

// SHAppBarMessage (2 args: dwMessage, pData, stdcall_bytes=8)
void shell32_SHAppBarMessage(Marshaler& m) {
    (void)m.arg(0); (void)m.arg(1);
    VITREO_TRACE("[shell32] SHAppBarMessage -> 0\n");
    m.set_return(0);
}

// BOOL Shell_NotifyIcon{A,W}(DWORD dwMessage, PNOTIFYICONDATA lpData)
// https://learn.microsoft.com/en-us/windows/win32/api/shellapi/nf-shellapi-shell_notifyiconw
//
// The notification area is the macOS menu bar: each icon is a status
// item (notify_icons.hpp has the contract and its probes). A Dock click
// on an app showing no window activates its icon, so an app that hides
// in the tray still has a way back.
template <bool wide>
void shell32_Shell_NotifyIcon(Marshaler& m, ShellPathManager& mgr) {
    const u32 message = m.arg32(0);
    const GuestAddr data = m.arg_ptr(1);
    m.set_return(mgr.notify_icons().notify(m, message, data, wide));
}

// HRESULT Shell_NotifyIconGetRect(const NOTIFYICONIDENTIFIER* identifier,
//                                 RECT* iconLocation)
void shell32_Shell_NotifyIconGetRect(Marshaler& m, ShellPathManager& mgr) {
    m.set_return(mgr.notify_icons().get_rect(m, m.arg_ptr(0), m.arg_ptr(1)));
}

// DragAcceptFiles(hWnd, fAccept) -- VOID; pop 8 bytes
void shell32_DragAcceptFiles(Marshaler& m) {
    (void)m.arg(0); (void)m.arg(1);
    m.set_return(0);
}

// ExtractIconExA(lpszFile, nIconIndex, phiconLarge, phiconSmall, nIcons)
// HICON ExtractIconW(HINSTANCE, LPCWSTR pszExeFileName, UINT nIconIndex);
// UINT ExtractIconEx{W,A}(LPCTSTR lpszFile, int nIconIndex, HICON* phiconLarge,
// HICON* phiconSmall, UINT nIcons). Contract and measurements:
// shell_extract_icon.cpp.
void shell32_ExtractIconW(Marshaler& m, ShellPathManager& mgr) {
    (void)m.arg_ptr(0);  // hInst: not used
    const GuestAddr path = m.arg_ptr(1);
    const std::string name = path != 0 ? m.read_wide_string(path, 32768).value_or("") : std::string{};
    m.set_return(mgr.extract_icon(name, path != 0 && !name.empty(), m.arg32(2)));
}
void shell32_ExtractAssociatedIconW(Marshaler& m, ShellPathManager& mgr) {
    (void)m.arg_ptr(0);  // hInst: not used
    m.set_return(mgr.extract_associated_icon(m, m.arg_ptr(1), m.arg_ptr(2)));
}
void shell32_ExtractIconExW(Marshaler& m, ShellPathManager& mgr) {
    const GuestAddr path = m.arg_ptr(0);
    const std::string name = path != 0 ? m.read_wide_string(path, 32768).value_or("") : std::string{};
    m.set_return(mgr.extract_icon_ex(m, name, path != 0 && !name.empty(), static_cast<i32>(m.arg32(1)),
                                     m.arg_ptr(2), m.arg_ptr(3), m.arg32(4)));
}
void shell32_ExtractIconExA(Marshaler& m, ShellPathManager& mgr) {
    // The ANSI name in the process code page, as UTF-8.
    const GuestAddr path = m.arg_ptr(0);
    std::string name;
    if (path != 0) {
        const std::string bytes = m.read_ansi_string(path, 32768).value_or("");
        std::vector<u16> wide(bytes.size() + 1);
        const auto r = codepage::multi_byte_to_wide(codepage::ansi_code_page(), 0,
                                                    reinterpret_cast<const u8*>(bytes.data()),
                                                    bytes.size(), wide.data(), wide.size());
        for (u32 i = 0; r.ok() && i < r.count; ++i) {
            const u32 cp = wide[i];
            if (cp < 0x80) name.push_back(static_cast<char>(cp));
            else if (cp < 0x800) { name.push_back(static_cast<char>(0xC0 | (cp >> 6))); name.push_back(static_cast<char>(0x80 | (cp & 0x3F))); }
            else { name.push_back(static_cast<char>(0xE0 | (cp >> 12))); name.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F))); name.push_back(static_cast<char>(0x80 | (cp & 0x3F))); }
        }
    }
    m.set_return(mgr.extract_icon_ex(m, name, path != 0 && !name.empty(), static_cast<i32>(m.arg32(1)),
                                     m.arg_ptr(2), m.arg_ptr(3), m.arg32(4)));
}

// HRESULT SHGetFolderLocation(HWND, int csidl, HANDLE hToken, DWORD dwFlags,
// PIDLIST_ABSOLUTE* ppidl). Learn: a wrapper of SHGetKnownFolderIDList;
// E_INVALIDARG for an unknown CSIDL, HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND)
// for one whose folder does not exist; *ppidl NULL on failure. Measured
// (wine_staples_lib_probe shgetfolderlocation, x86 = x64): NULL ppidl
// E_INVALIDARG; CSIDL_FLAG_CREATE / CSIDL_FLAG_DONT_VERIFY apply; dwFlags
// is not used; the last error is not part of the contract. hToken NULL is
// the capsule's one user, as for SHGetKnownFolderPath; -1 (the Default User
// profile) has no folders in a capsule and fails loudly, and so do the
// virtual folders other than CSIDL_DRIVES (Control Panel, Printers, Recycle
// Bin, Network, Internet, Connections, Computers Near Me), which Vitreo's
// shell namespace does not model. The PIDL is Vitreo's single-item path
// PIDL that SHGetPathFromIDList and the folder objects read -- also for
// CSIDL_DESKTOP, which Windows answers with the empty (2-byte) root PIDL.
void shell32_SHGetFolderLocation(Marshaler& m, ShellPathManager& mgr) {
    constexpr i32 kFlagMask = 0xFF00;
    const i32 csidl_value = static_cast<i32>(m.arg32(1));
    const u64 token = m.arg(2);
    const GuestAddr out = m.arg_ptr(4);
    (void)m.arg32(3);  // dwFlags
    if (out == 0) { m.set_return(0x80070057u /* E_INVALIDARG */); return; }
    (void)m.write_ptr(out, 0);
    const bool default_user = m.cpu_is_64bit() ? token == 0xFFFFFFFFFFFFFFFFull : static_cast<u32>(token) == 0xFFFFFFFFu;
    const i32 base = csidl_value & ~kFlagMask;
    // shlobj_core.h: CSIDL_INTERNET 1, CONTROLS 3, PRINTERS 4, BITBUCKET 0xa,
    // NETWORK 0x12, CONNECTIONS 0x31, COMPUTERSNEARME 0x3d.
    const bool virtual_folder = base == 0x01 || base == 0x03 || base == 0x04 || base == 0x0a ||
                                base == 0x12 || base == 0x31 || base == 0x3d;
    if (default_user || virtual_folder) {
        static std::once_flag once_user, once_virtual;
        std::call_once(default_user ? once_user : once_virtual, [default_user] {
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED shell32!SHGetFolderLocation: %s\n",
                         default_user ? "hToken -1 (Default User profile)"
                                      : "virtual shell folders other than CSIDL_DRIVES");
        });
        m.set_return(0x80004001u /* E_NOTIMPL */);
        return;
    }
    if (base != csidl::CSIDL_DRIVES) {
        // Existence first, with SHGetFolderPath's CSIDL_FLAG_* handling.
        std::wstring path;
        const u32 checked = mgr.get_folder_path(csidl_value, path, true, m.cpu_is_64bit());
        if (checked != hr::S_OK) { m.set_return(checked); return; }
    }
    GuestAddr pidl = 0;
    const u32 result = mgr.get_special_folder_location(base, pidl, m.cpu_is_64bit());
    (void)m.write_ptr(out, result == hr::S_OK ? pidl : 0);
    m.set_return(result);
}

void shell32_not_implemented(Marshaler& m) { m.set_return(0x80004001u); }

// PIDL helpers imported by ordinal: #190, #155, and
// SHOpenFolderAndSelectItems.
// Ordinals from the Windows 11 shell32.dll export table.
//
// void ILFree(PIDLIST_RELATIVE) -- #155. Learn: frees with the COM task
// allocator; NULL is ignored. Last error untouched (s7_shell_probe).
void shell32_ILFree(Marshaler& m, ShellPathManager& mgr) {
    mgr.sh_free(m.arg_ptr(0));
}

// PIDLIST_ABSOLUTE ILCombine(PCIDLIST_ABSOLUTE pidl1, PCUIDLIST_RELATIVE
// pidl2) -- #25 (Learn): a new task-allocated list of pidl1's items then
// pidl2's. Measured (gimp_misc_probe, x86 = x64): one NULL argument gives a
// copy of the other, both NULL give NULL.
void shell32_ILCombine(Marshaler& m, ShellPathManager& mgr) {
    const GuestAddr first = m.arg_ptr(0), second = m.arg_ptr(1);
    if (first == 0 && second == 0) { m.set_return(0); return; }
    const auto items = [&](GuestAddr at) {
        u64 size = 0;
        for (u32 guard = 0; at != 0 && guard < 65536; ++guard) {
            const u16 cb = m.read_u16(at + size).value_or(0);
            if (cb == 0) break;
            size += cb;
        }
        return size;
    };
    const u64 a = items(first), b = items(second);
    const GuestAddr out = mgr.task_memory().allocate(a + b + 2);
    if (out == 0) { m.set_return(0); return; }
    std::vector<Byte> bytes(static_cast<usize>(a + b));
    if (a != 0) (void)m.memory().read_bytes(first, bytes.data(), static_cast<usize>(a));
    if (b != 0) (void)m.memory().read_bytes(second, bytes.data() + a, static_cast<usize>(b));
    if (!bytes.empty()) (void)m.memory().write_bytes(out, bytes.data(), bytes.size());
    (void)m.write_u16(out + a + b, 0);
    m.set_return(out);
}

// UINT ILGetSize(PCUIDLIST_RELATIVE) -- #152: bytes including the
// two-byte terminator; 0 for NULL (s7_shell_probe).
void shell32_ILGetSize(Marshaler& m) {
    GuestAddr at = m.arg_ptr(0);
    if (at == 0) { m.set_return(0); return; }
    u64 size = 0;
    for (u32 guard = 0; guard < 65536; ++guard) {
        const u16 cb = m.read_u16(at).value_or(0);
        if (cb == 0) break;
        size += cb;
        at += cb;
    }
    m.set_return(static_cast<u32>(size + 2));
}

// PIDLIST_ABSOLUTE ILCreateFromPathW(PCWSTR) -- #190. NULL with the file
// system error when the item does not exist; on success Windows leaves
// ERROR_INVALID_PARAMETER as the last error (s7_shell_probe, x86 and x64).
void shell32_ILCreateFromPathW(Marshaler& m, ShellPathManager& mgr) {
    const GuestAddr path_addr = m.arg_ptr(0);
    const std::string path = path_addr != 0
        ? m.read_wide_string(path_addr, 32768).value_or("") : std::string{};
    m.set_return(mgr.il_create_from_path(path));
}

// ULONG SHChangeNotifyRegister(HWND, int, LONG, UINT, int,
//                              const SHChangeNotifyEntry*) -- #2.
// Change notifications come from Explorer's notification server; a
// Windows session without it (measured over ssh, s7_shell_probe) fails
// every registration with 0 / ERROR_INSUFFICIENT_BUFFER and a NULL hwnd
// with ERROR_INVALID_WINDOW_HANDLE. Vitreo has no such server.
void shell32_SHChangeNotifyRegister(Marshaler& m) {
    if (m.arg_ptr(0) == 0) {
        set_last_error(error_codes::ERROR_INVALID_WINDOW_HANDLE);
        m.set_return(0);
        return;
    }
    static std::once_flag once;
    std::call_once(once, [] {
        std::fprintf(stderr, "[vitreo] UNIMPLEMENTED shell32!SHChangeNotifyRegister: "
                             "no shell change-notification server\n");
    });
    set_last_error(error_codes::ERROR_INSUFFICIENT_BUFFER);
    m.set_return(0);
}

// BOOL SHChangeNotifyDeregister(ULONG) -- #4. Nothing can be registered
// (above); FALSE with the last error cleared, as measured without the
// notification server.
void shell32_SHChangeNotifyDeregister(Marshaler& m) {
    (void)m.arg32(0);
    set_last_error(error_codes::ERROR_SUCCESS);
    m.set_return(0);
}

// SHRestricted (ordinal 100) -> 0 (no restrictions)
void shell32_SHRestricted(Marshaler& m) {
    (void)m.arg(0);
    m.set_return(0);
}

// HRESULT SHOpenWithDialog(HWND hwndParent, const OPENASINFO* poainfo)
// (ordinal 548 on x86 and x64). The "How do you want to open this file?"
// chooser is not built: every request fails with E_NOTIMPL and one
// UNIMPLEMENTED line, before any OAIF_* action (register, execute) runs.
// Known difference: a NULL poainfo faults on Windows
// (chrome_delayload_probe owd_null); this returns E_INVALIDARG.
void shell32_SHOpenWithDialog(Marshaler& m) {
    (void)m.arg(0);
    if (m.arg_ptr(1) == 0) {
        m.set_return(0x80070057u); // E_INVALIDARG
        return;
    }
    static std::once_flag once;
    std::call_once(once, [] {
        std::fprintf(stderr, "[vitreo] UNIMPLEMENTED shell32!SHOpenWithDialog: "
                             "the Open With chooser dialog\n");
    });
    m.set_return(0x80004001u); // E_NOTIMPL
}

void shell32_SHOpenFolderAndSelectItems(Marshaler& m) {
    (void)m.arg_ptr(0); (void)m.arg(1);
    (void)m.arg_ptr(2); (void)m.arg(3);
    m.set_return(0x80004001u); // E_NOTIMPL
}

// UINT DragQueryFileA(HDROP hDrop, UINT iFile, LPSTR lpszFile, UINT cch)
void shell32_DragQueryFileA(Marshaler& m, ShellPathManager& mgr) {
    m.set_return(mgr.drag_query_file(m, m.arg(0), m.arg32(1), m.arg_ptr(2),
                                     m.arg32(3), /*wide=*/false));
}

// HRESULT SHCreateAssociationRegistration(REFIID riid, void** ppv)
// Learn (shobjidl_core.h): creates the stock Windows
// IApplicationAssociationRegistration object, which reads the machine's
// Default Programs association database. The capsule has no such database
// and no stock implementation to hand out, so clear *ppv and report that
// the class is not registered. The export must still exist: chrome.dll
// delay-loads it, and its delay-load failure hook calls ImmediateCrash for
// any module outside its small allowlist, so a missing procedure kills the
// process outright instead of surfacing an HRESULT the caller can handle.
void shell32_SHCreateAssociationRegistration(Marshaler& m) {
    (void)m.arg_ptr(0);  // riid
    const GuestAddr ppv = m.arg_ptr(1);
    if (ppv == 0) {
        m.set_return(0x80004003u);  // E_POINTER
        return;
    }
    (void)m.write_ptr(ppv, 0);
    VITREO_TRACE(
        "[shell32] SHCreateAssociationRegistration -> "
        "REGDB_E_CLASSNOTREG (no association registration database)\n");
    m.set_return(0x80040154u);  // REGDB_E_CLASSNOTREG
}

// Unsuffixed names (SHBrowseForFolder, ShellExecuteEx, ...) are real
// exports at the same address as one suffixed variant -- the A variant, except
// ILCreateFromPath (W). Names and ordinals are from shell32.dll's export table
// (x86 and x64 match); tests/winapi/test_shell32_export_aliases.cpp audits it.
constexpr ExportRow<ShellPathManager> kShellPathExports[] = {
    row<ShellPathManager, shell32_InitNetworkAddressControl>("InitNetworkAddressControl", 0, 0),
    row<ShellPathManager, shell32_SHGetFolderPathW>("SHGetFolderPathW", 506, 20),
    row<ShellPathManager, shell32_SHGetFolderPathA>("SHGetFolderPathA", 0, 20),
    row<ShellPathManager, shell32_SHGetKnownFolderPath>("SHGetKnownFolderPath", 515, 16),
    row<ShellPathManager, shell32_CommandLineToArgvW>("CommandLineToArgvW", 273, 8),
    row<ShellPathManager, shell32_SHCreateDirectoryExW>("SHCreateDirectoryExW", 340, 12),
    row<ShellPathManager, shell32_SHCreateDirectoryExA>("SHCreateDirectoryExA", 0, 12),
    row<ShellPathManager, shell32_SHCreateDirectory>("SHCreateDirectory", 165, 8),
    row<ShellPathManager, shell32_SHBrowseForFolderW>("SHBrowseForFolderW", 328, 4),
    row<ShellPathManager, shell32_SHBrowseForFolderA>("SHBrowseForFolderA", 327, 4),
    row<ShellPathManager, shell32_SHBrowseForFolderA>("SHBrowseForFolder", 326, 4),
    row<ShellPathManager, shell32_SHGetPathFromIDListW>("SHGetPathFromIDListW", 530, 8),
    row<ShellPathManager, shell32_SHGetPathFromIDListA>("SHGetPathFromIDListA", 528, 8),
    row<ShellPathManager, shell32_SHGetPathFromIDListA>("SHGetPathFromIDList", 527, 8),
    row<ShellPathManager, shell32_SHFree>("SHFree", 195, 4),
    row<ShellPathManager, shell32_SHFileOperationW>("SHFileOperationW", 488, 4),
    row<ShellPathManager, shell32_SHGetFileInfoW>("SHGetFileInfoW", 500, 20),
    row<ShellPathManager, shell32_SHGetFileInfoA>("SHGetFileInfoA", 499, 20),
    row<ShellPathManager, shell32_SHGetFileInfoA>("SHGetFileInfo", 498, 20),
    row<ShellPathManager, shell32_SHGetSpecialFolderLocation>("SHGetSpecialFolderLocation", 535, 12),
    row<ShellPathManager, shell32_ShellExecuteW>("ShellExecuteW", 578, 24),
    row<ShellPathManager, shell32_ShellExecuteA>("ShellExecuteA", 0, 24),
    row<ShellPathManager, shell32_FindExecutable<false>>("FindExecutableA", 0, 12),
    row<ShellPathManager, shell32_FindExecutable<true>>("FindExecutableW", 0, 12),
    row<ShellPathManager, shell32_ShellExecuteExW>("ShellExecuteExW", 577, 4),
    row<ShellPathManager, shell32_ShellExecuteExA>("ShellExecuteExA", 576, 4),
    row<ShellPathManager, shell32_ShellExecuteExA>("ShellExecuteEx", 575, 4),
    row<ShellPathManager, shell32_IsUserAnAdmin>("IsUserAnAdmin", 680, 0),
    row<ShellPathManager, shell32_ShellAboutW>("ShellAboutW", 0, 16),
    row<ShellPathManager, shell32_SHGetSpecialFolderPathW>("SHGetSpecialFolderPathW", 0, 16),
    row<ShellPathManager, shell32_SHFileOperationA>("SHFileOperationA", 487, 4),
    row<ShellPathManager, shell32_SHFileOperationA>("SHFileOperation", 486, 4),
    row<ShellPathManager, shell32_SHGetSpecialFolderPathA>("SHGetSpecialFolderPathA", 0, 16),
    row<ShellPathManager, shell32_ShellAboutA>("ShellAboutA", 0, 16),
    row<ShellPathManager, shell32_SHChangeNotify>("SHChangeNotify", 0, 16),
    row<ShellPathManager, shell32_DragFinish>("DragFinish", 0, 4),
    row<ShellPathManager, shell32_DragQueryPoint>("DragQueryPoint", 0, 8),
    row<ShellPathManager, shell32_DragQueryFileW>("DragQueryFileW", 0, 16),
    row<ShellPathManager, shell32_SHAppBarMessage>("SHAppBarMessage", 0, 8),
    row<ShellPathManager, shell32_Shell_NotifyIcon<false>>("Shell_NotifyIconA", 583, 8),
    row<ShellPathManager, shell32_Shell_NotifyIcon<false>>("Shell_NotifyIcon", 582, 8),
    row<ShellPathManager, shell32_Shell_NotifyIcon<true>>("Shell_NotifyIconW", 0, 8),
    row<ShellPathManager, shell32_Shell_NotifyIconGetRect>("Shell_NotifyIconGetRect", 0, 8),
    row<ShellPathManager, shell32_DragAcceptFiles>("DragAcceptFiles", 0, 8),
    row<ShellPathManager, shell32_ExtractIconExA>("ExtractIconExA", 301, 20),
    row<ShellPathManager, shell32_ExtractIconExA>("ExtractIconEx", 300, 20),
    row<ShellPathManager, shell32_ExtractIconExW>("ExtractIconExW", 0, 20),
    row<ShellPathManager, shell32_ExtractIconW>("ExtractIconW", 0, 12),
    row<ShellPathManager, shell32_ExtractAssociatedIconW>("ExtractAssociatedIconW", 0, 12),
    row<ShellPathManager, shell32_SHGetFolderLocation>("SHGetFolderLocation", 0, 20),
    // SHGetMalloc(ppMalloc) -> HRESULT
    row<ShellPathManager, &ShellPathManager::sh_get_malloc>("SHGetMalloc", 0, 4),
    row<ShellPathManager, &ShellPathManager::sh_get_desktop_folder>("SHGetDesktopFolder", 0, 4),
    row<ShellPathManager, &ShellPathManager::shell_folder_query_interface>("Vitreo_ShellFolder_QueryInterface", 0, 12),
    row<ShellPathManager, &ShellPathManager::shell_folder_add_ref>("Vitreo_ShellFolder_AddRef", 0, 4),
    row<ShellPathManager, &ShellPathManager::shell_folder_release>("Vitreo_ShellFolder_Release", 0, 4),
    row<ShellPathManager, shell32_not_implemented>("Vitreo_ShellFolder_ParseDisplayName", 0, 24),
    row<ShellPathManager, &ShellPathManager::shell_folder_enum_objects>("Vitreo_ShellFolder_EnumObjects", 0, 16),
    row<ShellPathManager, &ShellPathManager::shell_folder_bind_to_object>("Vitreo_ShellFolder_BindToObject", 0, 20),
    row<ShellPathManager, shell32_not_implemented>("Vitreo_ShellFolder_BindToStorage", 0, 20),
    row<ShellPathManager, &ShellPathManager::shell_folder_compare_ids>("Vitreo_ShellFolder_CompareIDs", 0, 16),
    row<ShellPathManager, shell32_not_implemented>("Vitreo_ShellFolder_CreateViewObject", 0, 16),
    row<ShellPathManager, &ShellPathManager::shell_folder_get_attributes>("Vitreo_ShellFolder_GetAttributesOf", 0, 16),
    row<ShellPathManager, shell32_not_implemented>("Vitreo_ShellFolder_GetUIObjectOf", 0, 28),
    row<ShellPathManager, &ShellPathManager::shell_folder_get_display_name>("Vitreo_ShellFolder_GetDisplayNameOf", 0, 16),
    row<ShellPathManager, shell32_not_implemented>("Vitreo_ShellFolder_SetNameOf", 0, 24),
    row<ShellPathManager, &ShellPathManager::enum_id_list_query_interface>("Vitreo_EnumIDList_QueryInterface", 0, 12),
    row<ShellPathManager, &ShellPathManager::enum_id_list_add_ref>("Vitreo_EnumIDList_AddRef", 0, 4),
    row<ShellPathManager, &ShellPathManager::enum_id_list_release>("Vitreo_EnumIDList_Release", 0, 4),
    row<ShellPathManager, &ShellPathManager::enum_id_list_next>("Vitreo_EnumIDList_Next", 0, 16),
    row<ShellPathManager, &ShellPathManager::enum_id_list_skip>("Vitreo_EnumIDList_Skip", 0, 8),
    row<ShellPathManager, &ShellPathManager::enum_id_list_reset>("Vitreo_EnumIDList_Reset", 0, 4),
    row<ShellPathManager, &ShellPathManager::enum_id_list_clone>("Vitreo_EnumIDList_Clone", 0, 8),
    row<ShellPathManager, &ShellPathManager::shell_malloc_query_interface>("Vitreo_ShellMalloc_QueryInterface", 0, 12),
    row<ShellPathManager, &ShellPathManager::shell_malloc_add_ref>("Vitreo_ShellMalloc_AddRef", 0, 4),
    row<ShellPathManager, &ShellPathManager::shell_malloc_release>("Vitreo_ShellMalloc_Release", 0, 4),
    row<ShellPathManager, &ShellPathManager::shell_malloc_alloc>("Vitreo_ShellMalloc_Alloc", 0, 8),
    row<ShellPathManager, &ShellPathManager::shell_malloc_realloc>("Vitreo_ShellMalloc_Realloc", 0, 12),
    row<ShellPathManager, &ShellPathManager::shell_malloc_free>("Vitreo_ShellMalloc_Free", 0, 8),
    row<ShellPathManager, &ShellPathManager::shell_malloc_get_size>("Vitreo_ShellMalloc_GetSize", 0, 8),
    row<ShellPathManager, &ShellPathManager::shell_malloc_did_alloc>("Vitreo_ShellMalloc_DidAlloc", 0, 8),
    row<ShellPathManager, &ShellPathManager::shell_malloc_heap_minimize>("Vitreo_ShellMalloc_HeapMinimize", 0, 4),
    row<ShellPathManager, shell32_ILFree>("ILFree", 155, 4),
    row<ShellPathManager, shell32_ILGetSize>("ILGetSize", 152, 4),
    row<ShellPathManager, shell32_ILCombine>("ILCombine", 25, 8),
    row<ShellPathManager, &ShellPathManager::sh_bind_to_parent>("SHBindToParent", 325, 16),
    row<ShellPathManager, shell32_ILCreateFromPathW>("ILCreateFromPathW", 190, 4),
    // ILCreateFromPath is exported at ILCreateFromPathW's address (#157).
    row<ShellPathManager, shell32_ILCreateFromPathW>("ILCreateFromPath", 157, 4),
    row<ShellPathManager, shell32_SHChangeNotifyRegister>("SHChangeNotifyRegister", 2, 24),
    row<ShellPathManager, shell32_SHChangeNotifyDeregister>("SHChangeNotifyDeregister", 4, 4),
    row<ShellPathManager, shell32_SHRestricted>("SHRestricted", 100, 4),
    row<ShellPathManager, shell32_SHOpenWithDialog>("SHOpenWithDialog", 548, 8),
    // SHFlushClipboard: Windows 11 exports it only as an anonymous ordinal
    // (#121, forwarded to SHUNIMPL), never by name, so it is not published.
    row<ShellPathManager, shell32_SHOpenFolderAndSelectItems>("SHOpenFolderAndSelectItems", 0, 16),
    row<ShellPathManager, shell32_DragQueryFileA>("DragQueryFileA", 290, 16),
    row<ShellPathManager, shell32_DragQueryFileA>("DragQueryFile", 289, 16),
    // HRESULT SetCurrentProcessExplicitAppUserModelID(PCWSTR AppID)
    row<ShellPathManager, &ShellPathManager::set_current_process_explicit_app_user_model_id>("SetCurrentProcessExplicitAppUserModelID", 0, 4),
    // HRESULT GetCurrentProcessExplicitAppUserModelID(PWSTR* AppID)
    row<ShellPathManager, &ShellPathManager::get_current_process_explicit_app_user_model_id>("GetCurrentProcessExplicitAppUserModelID", 0, 4),
    // SHGetPropertyStoreForWindow is registered beside the other shell32
    // exports that return ole32 objects (dll_registry_shell_ole.cpp).
    row<ShellPathManager, shell32_SHCreateAssociationRegistration>("SHCreateAssociationRegistration", 0, 8),
};

} // namespace

DllExports create_shell_path_thunks(ShellPathManager& mgr) {
    DllExports exports;
    exports.entries.reserve(12);

    append_rows(exports, kShellPathExports, mgr);

    return exports;
}

} // namespace vitreo::winapi::shell32
