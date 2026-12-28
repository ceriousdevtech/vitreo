// SPDX-License-Identifier: LGPL-2.1-only

/// @file process_ext.cpp
/// @brief Launching a guest process and reporting on the ones already running.
///
/// CreateProcess in all its forms, LoadModule, and the queries around process
/// identity and exit. process.cpp owns the process table; this is the surface
/// that puts things into it.
///
/// The four helpers below travelled with it. They are what CreateProcess does
/// before it launches anything: resolve the command line to a real capsule
/// path, read the requested execution level out of the target's manifest, parse
/// the environment block, and work out a display name. None is used anywhere
/// else, so they stay file-local here rather than becoming header entries.
///
/// CreateProcessA and LoadModule were 4,000 lines away in a run named
/// "Additional Win32 stubs" -- gathered in, because process creation belongs
/// with process creation.

#include "winapi/kernel32/kernel32_ext.hpp"
#include "vitreo/case_fold.hpp"
#include "winapi/kernel32/console/console.hpp"
#include "winapi/kernel32/memory/remote_memory.hpp"

#include <algorithm>
#include "winapi/kernel32/kernel32_ext_internal.hpp"
#include "winapi/kernel32/kernel32_switches.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/object/handle.hpp"
#include "winapi/system/ntdll/io/file.hpp"
#include "winapi/system/ntdll/vm/file_mapping.hpp"
#include "winapi/kernel32/process/materialize_executable.hpp"
#include "winapi/common/elevation.hpp"
#include "platform/macos/elevation_authorization.hpp"
#include "winapi/kernel32/process/process.hpp"
#include "winapi/kernel32/process/batch_command_line.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "winapi/system/ntdll/loader/module.hpp"
#include "winapi/kernel32/environment/environment.hpp"
#include "winapi/system/ntdll/sync/sync.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/advapi32/security/security.hpp"
#include "winapi/advapi32/security/file_execute_access.hpp"
#include "capsule/vfs/vfs.hpp"
#include "capsule/vfs/win_path.hpp"
#include "core/memory/guest_memory.hpp"
#include "core/pe/parser/pe_parser.hpp"
#include "core/pe/parser/manifest_info.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"
#include "winapi/system/ntdll/nls/codepage_convert.hpp"
#include "ipc/ipc_gate.hpp"
#include "ipc/process_handle.hpp"
#include "ipc/hwnd_registry.hpp"
#include "ipc/startup_message.hpp"
#include "winapi/kernel32/process/winexec_contract.inc"

#include <cstring>
#include <mutex>
#include <string>
#include <utility>
#include <fstream>
#include <vector>
#include <unistd.h>

namespace vitreo::winapi::inline kernel32 {

namespace {

/// Held by CreateProcess from preparing the inheritable handles until the
/// child is spawned and their FD_CLOEXEC is restored. Inheritance works by
/// clearing FD_CLOEXEC on process-wide descriptors, so two concurrent
/// CreateProcess calls (a browser can launch its GPU and utility processes from
/// different threads) would otherwise restore each other's descriptors before
/// the second spawn, and each child would inherit the other's handles. On
/// Windows the handle set a child inherits is fixed by its own CreateProcess.
std::mutex g_inherited_handle_spawn_mutex;

[[nodiscard]] bool createprocess_has_directory(const std::string& name) {
    return name.find_first_of("\\/") != std::string::npos;
}

/// Learn CreateProcessW: append .exe when lpApplicationName is NULL and the
/// module token has no extension, unless it ends in '.' or contains a path.
[[nodiscard]] std::string createprocess_maybe_append_exe(
    const std::string& name) {
    if (name.empty() || createprocess_has_directory(name)) return name;
    if (name.back() == '.') return name;
    const usize slash = name.find_last_of("\\/");
    const usize base = slash == std::string::npos ? 0 : slash + 1;
    const usize dot = name.find('.', base);
    if (dot != std::string::npos) return name;
    return name + ".exe";
}

[[nodiscard]] std::string createprocess_parent_dir(std::string_view path) {
    const usize slash = path.find_last_of("\\/");
    if (slash == std::string::npos) return {};
    return std::string(path.substr(0, slash));
}

[[nodiscard]] std::string createprocess_join_dir(const std::string& dir,
                                                 const std::string& name) {
    if (dir.empty()) return name;
    if (dir.back() == '\\' || dir.back() == '/') return dir + name;
    return dir + "\\" + name;
}

[[nodiscard]] std::vector<std::string> createprocess_split_path(
    const std::string& path_env) {
    std::vector<std::string> dirs;
    usize start = 0;
    while (start <= path_env.size()) {
        const usize semi = path_env.find(';', start);
        const usize end = semi == std::string::npos ? path_env.size() : semi;
        if (end > start) {
            dirs.emplace_back(path_env.substr(start, end - start));
        }
        if (semi == std::string::npos) break;
        start = semi + 1;
    }
    return dirs;
}

/// The image starts with an MZ header whose e_lfanew (offset 0x3C) names a
/// "PE\0\0" signature (winnt.h IMAGE_DOS_SIGNATURE / IMAGE_NT_SIGNATURE).
[[nodiscard]] bool createprocess_is_pe_image(const std::string& host_path) {
    std::ifstream in(host_path, std::ios::binary);
    unsigned char dos[0x40] = {};
    if (!in.read(reinterpret_cast<char*>(dos), sizeof dos)) return false;
    if (dos[0] != 'M' || dos[1] != 'Z') return false;
    const u32 lfanew = static_cast<u32>(dos[0x3C]) | (static_cast<u32>(dos[0x3D]) << 8) |
                       (static_cast<u32>(dos[0x3E]) << 16) | (static_cast<u32>(dos[0x3F]) << 24);
    unsigned char sig[4] = {};
    in.seekg(lfanew);
    if (!in.read(reinterpret_cast<char*>(sig), sizeof sig)) return false;
    return sig[0] == 'P' && sig[1] == 'E' && sig[2] == 0 && sig[3] == 0;
}

[[nodiscard]] bool createprocess_guest_file_exists(capsule::Vfs& vfs,
                                                   const std::string& path) {
    auto opened = vfs.open(path, capsule::AccessMode::Read,
                           capsule::ShareMode::Read,
                           capsule::CreationDisposition::OpenExisting);
    if (opened.is_err()) return false;
    (void)vfs.close(opened.value());
    return true;
}

} // namespace

Result<std::string, capsule::VfsError> materialize_guest_executable(
    capsule::Vfs& vfs, const std::string& guest_path) {
    auto opened = vfs.open(guest_path, capsule::AccessMode::Read,
                           capsule::ShareMode::Read,
                           capsule::CreationDisposition::OpenExisting);
    if (opened.is_err()) {
        return Result<std::string, capsule::VfsError>::err(opened.error());
    }

    const char* tmpdir = ::getenv("TMPDIR");
    if (!tmpdir || !*tmpdir) tmpdir = "/tmp";
    std::string pattern = std::string(tmpdir) + "/vitreo_vfs_launch_XXXXXX.exe";
    std::vector<char> path(pattern.begin(), pattern.end());
    path.push_back('\0');
    const int fd = ::mkstemps(path.data(), 4);
    if (fd < 0) {
        (void)vfs.close(opened.value());
        return Result<std::string, capsule::VfsError>::err(capsule::VfsError::IoError);
    }

    std::array<u8, 64 * 1024> buffer{};
    bool ok = true;
    while (ok) {
        auto read = vfs.read(opened.value(), buffer);
        if (read.is_err()) {
            ok = false;
            break;
        }
        if (read.value() == 0) break;
        usize offset = 0;
        while (offset < read.value()) {
            const ssize_t written = ::write(fd, buffer.data() + offset,
                                            read.value() - offset);
            if (written < 0) {
                if (errno == EINTR) continue;
                ok = false;
                break;
            }
            offset += static_cast<usize>(written);
        }
    }
    (void)vfs.close(opened.value());
    ::close(fd);
    if (!ok) {
        ::unlink(path.data());
        return Result<std::string, capsule::VfsError>::err(capsule::VfsError::ReadError);
    }
    return Result<std::string, capsule::VfsError>::ok(std::string(path.data()));
}

/// Read a CreateProcess environment block from guest memory into NAME=VALUE
/// entries suitable for `--env`. Unicode blocks are UTF-16LE; ANSI blocks are
/// treated as bytes (Windows ACP ≈ Latin-1 for installer paths we care about).
[[nodiscard]] std::vector<std::string> read_createprocess_environment_block(
    GuestMemory& memory, GuestAddr block, bool unicode) {
    std::vector<std::string> entries;
    if (block == 0) {
        return entries;
    }
    constexpr usize kMaxBlockBytes = 64u * 1024u;
    if (unicode) {
        std::vector<u16> units;
        units.reserve(256);
        for (usize i = 0; i + 1 < kMaxBlockBytes; i += 2) {
            const auto lo = memory.read_u8(block + i);
            const auto hi = memory.read_u8(block + i + 1);
            if (lo.is_err() || hi.is_err()) {
                break;
            }
            const u16 unit = static_cast<u16>(
                lo.value() | (static_cast<u16>(hi.value()) << 8));
            if (unit == 0) {
                if (units.empty()) {
                    break; // double-NUL terminator
                }
                const std::string entry = utf16_to_utf8(
                    units.data(), static_cast<int>(units.size()));
                if (entry.find('=') != std::string::npos) {
                    entries.push_back(entry);
                }
                units.clear();
                continue;
            }
            units.push_back(unit);
        }
        return entries;
    }

    std::string entry;
    entry.reserve(64);
    for (usize i = 0; i < kMaxBlockBytes; ++i) {
        const auto b = memory.read_u8(block + i);
        if (b.is_err()) {
            break;
        }
        if (b.value() == 0) {
            if (entry.empty()) {
                break;
            }
            if (entry.find('=') != std::string::npos) {
                entries.push_back(std::move(entry));
            }
            entry.clear();
            continue;
        }
        entry.push_back(static_cast<char>(b.value()));
    }
    return entries;
}

Result<std::pair<std::string, bool>, capsule::VfsError> resolve_guest_executable(
    capsule::Vfs& vfs, const std::string& guest_path) {
    // resolve_host_path always returns a mapped string; require the guest file
    // to actually exist before treating it as a launchable host path.
    if (!createprocess_guest_file_exists(vfs, guest_path)) {
        return Result<std::pair<std::string, bool>, capsule::VfsError>::err(
            capsule::VfsError::FileNotFound);
    }
    auto host_path = vfs.resolve_host_path(guest_path);
    if (host_path.is_ok() &&
        ::access(host_path.value().c_str(), R_OK) == 0) {
        return Result<std::pair<std::string, bool>, capsule::VfsError>::ok(
            std::make_pair(std::move(host_path.value()), false));
    }
    auto materialized = materialize_guest_executable(vfs, guest_path);
    if (materialized.is_err()) {
        return Result<std::pair<std::string, bool>, capsule::VfsError>::err(
            materialized.error());
    }
    return Result<std::pair<std::string, bool>, capsule::VfsError>::ok(
        std::make_pair(std::move(materialized.value()), true));
}

pe::RequestedExecutionLevel requested_execution_level(
    const std::string& host_path) {
    std::ifstream input(host_path, std::ios::binary);
    if (!input) return pe::RequestedExecutionLevel::Unspecified;
    input.seekg(0, std::ios::end);
    const auto end = input.tellg();
    if (end <= 0) return pe::RequestedExecutionLevel::Unspecified;
    input.seekg(0, std::ios::beg);
    std::vector<u8> bytes(static_cast<usize>(end));
    input.read(
        reinterpret_cast<char*>(bytes.data()),
        static_cast<std::streamsize>(bytes.size()));
    if (!input) return pe::RequestedExecutionLevel::Unspecified;
    auto parsed = pe::parse_pe(bytes);
    if (parsed.is_err()) {
        return pe::RequestedExecutionLevel::Unspecified;
    }
    return pe::pe_requested_execution_level(bytes, parsed.value());
}

std::string executable_display_name(const std::string& guest_path) {
    const usize slash = guest_path.find_last_of("\\/");
    const usize start = slash == std::string::npos ? 0 : slash + 1;
    std::string name = guest_path.substr(start);
    if (name.size() >= 4) {
        std::string extension = name.substr(name.size() - 4);
        std::transform(
            extension.begin(), extension.end(), extension.begin(),
            [](unsigned char ch) {
                return static_cast<char>(std::tolower(ch));
            });
        if (extension == ".exe") name.resize(name.size() - 4);
    }
    return name;
}

// =============================================================================
// Process
// =============================================================================

void Kernel32ExtManager::impl_CreateProcessW(Marshaler& m) {
    impl_CreateProcessCommon(m, 0, std::nullopt);
}

void Kernel32ExtManager::impl_CreateProcessAsUserW(Marshaler& m) {
    impl_CreateProcessAsUserCommon(m, /*ansi_strings=*/false);
}

void Kernel32ExtManager::impl_CreateProcessAsUserA(Marshaler& m) {
    impl_CreateProcessAsUserCommon(m, /*ansi_strings=*/true);
}

void Kernel32ExtManager::impl_CreateProcessAsUserCommon(Marshaler& m,
                                                        bool ansi_strings) {
    // BOOL CreateProcessAsUser{A,W}(HANDLE hToken, <CreateProcess arguments>).
    // https://learn.microsoft.com/en-us/windows/win32/api/processthreadsapi/nf-processthreadsapi-createprocessasuserw
    //
    // Learn says the caller "may require" SeAssignPrimaryTokenPrivilege when
    // the token "is not assignable" without defining the term. Measured on
    // Windows (tools/oracle_probe/createprocess_as_user_probe.c and its
    // .expected / .x86.expected), identically from a caller holding no
    // privileges at all:
    //  - hToken NULL runs the child under the caller's own token, exactly as
    //    CreateProcessW does.
    //  - a handle that is not a token: ERROR_INVALID_HANDLE.
    //  - TOKEN_ASSIGN_PRIMARY | TOKEN_QUERY access is required, failing with
    //    ERROR_ACCESS_DENIED; TOKEN_DUPLICATE is not, though Learn lists it.
    //  - an impersonation token at SecurityImpersonation or above is
    //    accepted; Identification or Anonymous: ERROR_BAD_IMPERSONATION_LEVEL.
    //  - the caller's own token, a duplicate of it (primary or impersonation)
    //    and a restricted version of it are all assignable: no
    //    ERROR_PRIVILEGE_NOT_HELD. The privilege only matters for a token from
    //    another logon session, and every token a Vitreo guest can hold
    //    derives from its own process token (LogonUserW refuses), so that
    //    failure has no input that reaches it.
    //  - every failure zeroes *lpProcessInformation.
    constexpr u32 TOKEN_ASSIGN_PRIMARY = 0x0001;
    constexpr u32 TOKEN_QUERY = 0x0008;
    constexpr u32 REQUIRED_ACCESS = TOKEN_ASSIGN_PRIMARY | TOKEN_QUERY;
    constexpr u32 kSecurityImpersonation = 2;
    constexpr u32 kTokenImpersonation = 2;

    const Handle token = static_cast<Handle>(m.arg(0));
    if (token == 0) {
        impl_CreateProcessCommon(m, 1, std::nullopt,
                                 /*with_token_w_layout=*/false, ansi_strings);
        return;
    }
    const auto fail = [&](u32 error) {
        if (const GuestAddr pi = m.arg_ptr(10); pi != 0) {
            const u32 ptr_size = m.cpu_is_64bit() ? 8u : 4u;
            (void)m.write_ptr(pi, 0);
            (void)m.write_ptr(pi + ptr_size, 0);
            (void)m_memory.write_u32(pi + ptr_size * 2, 0);
            (void)m_memory.write_u32(pi + ptr_size * 2 + 4, 0);
        }
        ipc::ipc_log("CreateProcessAsUser token=0x%x FAILED error=%u",
                     static_cast<unsigned>(token), error);
        set_last_error(error);
        m.set_return(0);
    };
    if (m_security_stubs == nullptr ||
        !m_security_stubs->is_token_handle(token)) {
        fail(error_codes::ERROR_INVALID_HANDLE);
        return;
    }
    if (!m_security_stubs->token_has_access(token, REQUIRED_ACCESS)) {
        fail(error_codes::ERROR_ACCESS_DENIED);
        return;
    }
    if (m_security_stubs->token_type(token) == kTokenImpersonation &&
        m_security_stubs->token_impersonation_level(token) <
            kSecurityImpersonation) {
        fail(error_codes::ERROR_BAD_IMPERSONATION_LEVEL);
        return;
    }

    ipc::ipc_log("CreateProcessAsUser token=0x%x restricted=%d",
                 static_cast<unsigned>(token),
                 m_security_stubs->token_has_restrictions(token) ? 1 : 0);
    impl_CreateProcessCommon(m, 1, token, /*with_token_w_layout=*/false,
                             ansi_strings);
}

void Kernel32ExtManager::impl_CreateProcessWithTokenW(Marshaler& m) {
    // BOOL CreateProcessWithTokenW(
    //   HANDLE hToken, DWORD dwLogonFlags,
    //   LPCWSTR lpApplicationName, LPWSTR lpCommandLine,
    //   DWORD dwCreationFlags, LPVOID lpEnvironment,
    //   LPCWSTR lpCurrentDirectory, LPSTARTUPINFOW lpStartupInfo,
    //   LPPROCESS_INFORMATION lpProcessInformation);
    // https://learn.microsoft.com/en-us/windows/win32/api/winbase/nf-winbase-createprocesswithtokenw
    constexpr u32 TOKEN_ASSIGN_PRIMARY = 0x0001;
    constexpr u32 TOKEN_DUPLICATE = 0x0002;
    constexpr u32 TOKEN_QUERY = 0x0008;
    constexpr u32 REQUIRED_ACCESS =
        TOKEN_ASSIGN_PRIMARY | TOKEN_DUPLICATE | TOKEN_QUERY;

    const Handle token = static_cast<Handle>(m.arg(0));
    const u32 logon_flags = static_cast<u32>(m.arg(1));
    if (m_security_stubs == nullptr ||
        !m_security_stubs->is_token_handle(token)) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0);
        return;
    }
    if (m_security_stubs->token_type(token) != 1) {
        set_last_error(error_codes::ERROR_BAD_TOKEN_TYPE);
        m.set_return(0);
        return;
    }
    if (!m_security_stubs->token_has_access(token, REQUIRED_ACCESS)) {
        set_last_error(error_codes::ERROR_ACCESS_DENIED);
        m.set_return(0);
        return;
    }
    // CreateProcessWithTokenW requires SE_IMPERSONATE_NAME. Model that as the
    // same gate CreateProcessAsUserW uses: restricted tokens or an elevated
    // process. Otherwise fail so callers can fall back to
    // CreateProcessW.
    if (!m_security_stubs->token_has_restrictions(token) &&
        (m_elevation == nullptr || !m_elevation->is_elevated())) {
        set_last_error(error_codes::ERROR_PRIVILEGE_NOT_HELD);
        m.set_return(0);
        return;
    }
    // LOGON_WITH_PROFILE / LOGON_NETCREDENTIALS_ONLY need profile load we do
    // not implement; fail rather than pretend the profile exists.
    if (logon_flags != 0) {
        ipc::ipc_log(
            "CreateProcessWithTokenW unsupported logon_flags=0x%x",
            logon_flags);
        set_last_error(error_codes::ERROR_NOT_SUPPORTED);
        m.set_return(0);
        return;
    }

    ipc::ipc_log("CreateProcessWithTokenW token=0x%x restricted=%d",
                 static_cast<unsigned>(token),
                 m_security_stubs->token_has_restrictions(token) ? 1 : 0);
    impl_CreateProcessCommon(m, 0, token, /*with_token_w_layout=*/true);
}

void Kernel32ExtManager::impl_CreateProcessWithLogonW(Marshaler& m) {
    // BOOL CreateProcessWithLogonW(LPCWSTR lpUsername, LPCWSTR lpDomain,
    //   LPCWSTR lpPassword, DWORD dwLogonFlags, LPCWSTR lpApplicationName,
    //   LPWSTR lpCommandLine, DWORD dwCreationFlags, LPVOID lpEnvironment,
    //   LPCWSTR lpCurrentDirectory, LPSTARTUPINFOW, LPPROCESS_INFORMATION)
    // https://learn.microsoft.com/en-us/windows/win32/api/winbase/nf-winbase-createprocesswithlogonw
    constexpr u32 LOGON_WITH_PROFILE = 0x00000001;
    constexpr u32 LOGON_NETCREDENTIALS_ONLY = 0x00000002;
    constexpr u32 ERROR_LOGON_FAILURE = 1326;
    const GuestAddr user_ptr = m.arg_ptr(0);
    const GuestAddr domain_ptr = m.arg_ptr(1);
    const GuestAddr password_ptr = m.arg_ptr(2);
    const u32 logon_flags = m.arg32(3);
    if (user_ptr == 0 || (logon_flags & ~(LOGON_WITH_PROFILE |
                                          LOGON_NETCREDENTIALS_ONLY)) != 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    // LOGON_NETCREDENTIALS_ONLY: the new process runs as the caller and the
    // credentials are only presented to remote servers, so nothing local is
    // validated (Learn). Otherwise the credentials must name a local account.
    if ((logon_flags & LOGON_NETCREDENTIALS_ONLY) == 0) {
        auto read = [&](GuestAddr p) -> std::wstring {
            std::wstring s;
            for (GuestAddr a = p; p != 0 && s.size() < 1024; a += 2) {
                const u16 ch = m.read_u16(a).value_or(0);
                if (ch == 0) break;
                s.push_back(static_cast<wchar_t>(ch));
            }
            return s;
        };
        std::wstring user = read(user_ptr);
        std::wstring domain = read(domain_ptr);
        if (const usize at = user.find(L'@'); at != std::wstring::npos && domain_ptr == 0) {
            domain = user.substr(at + 1); // UPN form user@domain
            user = user.substr(0, at);
        }
        std::vector<u8> sid;
        std::wstring resolved_domain;
        u32 use = 0;
        const std::wstring qualified =
            domain.empty() || domain == L"." ? user : domain + L"\\" + user;
        const bool known =
            m_security_stubs != nullptr &&
            m_security_stubs->lookup_account_name_w(L"", qualified, sid,
                                                    resolved_domain, use) &&
            sid == SecurityStubs::synthetic_sid();
        // The capsule's only interactive account has no password, so only
        // an empty password authenticates it.
        const bool password_ok = read(password_ptr).empty();
        if (!known || !password_ok) {
            set_last_error(ERROR_LOGON_FAILURE);
            m.set_return(0);
            return;
        }
    }
    impl_CreateProcessCommon(m, 2, std::nullopt, /*with_token_w_layout=*/true);
}

// A CreateProcess that returns FALSE without saying why is very hard to
// diagnose from a guest trace: the caller usually just CHECK-crashes on the
// spot, so the failure surfaces as an illegal instruction far from its cause.
// Every early-out below reports its reason at [ipc] volume.
#define VITREO_CREATEPROCESS_FAIL(reason_literal)                             \
    ipc::ipc_log("CreateProcess FAILED: %s", reason_literal)

/// Everything one CreateProcess call carries from one step to the next: the
/// decoded arguments, what the attribute list selected, the resolved image,
/// the inheritance descriptors and the child's environment, then the handles
/// reported back to the caller.
struct Kernel32ExtManager::CreateProcessState {
    GuestAddr application_name_ptr = 0;
    GuestAddr command_line_ptr = 0;
    GuestAddr process_attributes_ptr = 0;
    GuestAddr thread_attributes_ptr = 0;
    bool inherit_handles = false;
    u32 creation_flags = 0;
    GuestAddr environment_ptr = 0;
    GuestAddr current_directory_ptr = 0;
    GuestAddr startup_info_ptr = 0;
    GuestAddr process_information_ptr = 0;
    bool ansi_strings = false;

    bool process_handle_inherit = false;
    bool thread_handle_inherit = false;
    bool breakaway = false;

    std::optional<std::vector<Handle>> selected_inherited_handles;
    std::optional<std::vector<Handle>> selected_job_handles;
    std::vector<std::shared_ptr<JobState>> jobs;
    std::array<u64, 2> selected_mitigation_policy{};
    u32 selected_mitigation_policy_size = 0;
    std::optional<u32> selected_child_process_policy;
    std::optional<u64> selected_pseudo_console;

    std::string pseudo_console_handles;
    std::vector<Handle> console_channels;

    std::string app_path;
    std::string full_cmdline;
    std::string child_current_directory;
    std::vector<std::string> app_candidates;

    Result<std::pair<std::string, bool>, capsule::VfsError> executable =
        Result<std::pair<std::string, bool>, capsule::VfsError>::err(
            capsule::VfsError::FileNotFound);
    bool current_elevated = false;

    std::string inherited_pipes;
    std::string inherited_sync;
    std::string inherited_mappings;
    std::string inherited_jobs;
    u32 reported_pid = 0;
    u32 reported_tid = 0;
    std::vector<std::string> process_attribute_environment;
    std::vector<std::string> guest_environment;

    pid_t child_pid = 0;
    Handle process_handle = 0;
    Handle thread_handle = NULL_HANDLE;
};

namespace {

// SECURITY_ATTRIBUTES.bInheritHandle for the returned hProcess / hThread.
// Layout: nLength (4), pad to pointer, lpSecurityDescriptor, BOOL bInherit.
[[nodiscard]] bool createprocess_read_sa_inherit(Marshaler& m,
                                                 GuestMemory& memory,
                                                 GuestAddr sa) {
    if (sa == 0) return false;
    const GuestAddr inherit_off = m.cpu_is_64bit() ? 16u : 8u;
    const auto v = memory.read_u32(sa + inherit_off);
    return v.is_ok() && v.value() != 0;
}

} // namespace

void Kernel32ExtManager::createprocess_read_arguments(
    Marshaler& m, usize argument_offset, bool with_token_w_layout,
    CreateProcessState& st) {
    // CreateProcessW layout (argument_offset applied):
    //   app, cmd, psa, tsa, inherit, flags, env, cwd, si, pi
    // CreateProcessWithTokenW layout (with_token_w_layout):
    //   token, logonFlags, app, cmd, flags, env, cwd, si, pi
    if (with_token_w_layout) {
        // argument_offset skips the extra leading credential arguments of
        // CreateProcessWithLogonW (user, domain, password vs. hToken).
        st.application_name_ptr = m.arg_ptr(argument_offset + 2);
        st.command_line_ptr = m.arg_ptr(argument_offset + 3);
        st.inherit_handles = false;
        st.creation_flags = m.arg32(argument_offset + 4);
        st.environment_ptr = m.arg_ptr(argument_offset + 5);
        st.current_directory_ptr = m.arg_ptr(argument_offset + 6);
        st.startup_info_ptr = m.arg_ptr(argument_offset + 7);
        st.process_information_ptr = m.arg_ptr(argument_offset + 8);
    } else {
        st.application_name_ptr = m.arg_ptr(argument_offset + 0);
        st.command_line_ptr = m.arg_ptr(argument_offset + 1);
        st.process_attributes_ptr = m.arg_ptr(argument_offset + 2);
        st.thread_attributes_ptr = m.arg_ptr(argument_offset + 3);
        st.inherit_handles = m.arg32(argument_offset + 4) != 0;
        st.creation_flags = static_cast<u32>(m.arg(argument_offset + 5));
        st.environment_ptr = m.arg_ptr(argument_offset + 6);
        st.current_directory_ptr = m.arg_ptr(argument_offset + 7);
        st.startup_info_ptr = m.arg_ptr(argument_offset + 8);
        st.process_information_ptr = m.arg_ptr(argument_offset + 9);
    }
}

bool Kernel32ExtManager::createprocess_read_attribute_list(
    Marshaler& m, CreateProcessState& st) {
    constexpr u32 EXTENDED_STARTUPINFO_PRESENT = 0x00080000;
    if ((st.creation_flags & EXTENDED_STARTUPINFO_PRESENT) != 0) {
        if (st.startup_info_ptr == 0) {
            set_last_error(error_codes::ERROR_INVALID_PARAMETER);
            VITREO_CREATEPROCESS_FAIL("ERROR_INVALID_PARAMETER");
            m.set_return(0);
            return false;
        }

        // STARTUPINFOEXW appends lpAttributeList immediately after
        // STARTUPINFOW: offset 68 in x86 and 104 in x64.
        const GuestAddr attribute_list_offset =
            m.cpu_is_64bit() ? 104u : 68u;
        GuestAddr attribute_list = 0;
        if (m.cpu_is_64bit()) {
            auto value =
                m_memory.read_u64(st.startup_info_ptr + attribute_list_offset);
            if (value.is_err()) {
                set_last_error(error_codes::ERROR_INVALID_PARAMETER);
                VITREO_CREATEPROCESS_FAIL("ERROR_INVALID_PARAMETER");
                m.set_return(0);
                return false;
            }
            attribute_list = value.value();
        } else {
            auto value =
                m_memory.read_u32(st.startup_info_ptr + attribute_list_offset);
            if (value.is_err()) {
                set_last_error(error_codes::ERROR_INVALID_PARAMETER);
                VITREO_CREATEPROCESS_FAIL("ERROR_INVALID_PARAMETER");
                m.set_return(0);
                return false;
            }
            attribute_list = value.value();
        }

        if (attribute_list != 0) {
            std::lock_guard<std::mutex> lock(m_proc_thread_attribute_mutex);
            const auto found =
                m_proc_thread_attribute_lists.find(attribute_list);
            if (found == m_proc_thread_attribute_lists.end()) {
                VITREO_TRACE(
                    "[kernel32_ext] CreateProcessW: unknown process "
                    "attribute list 0x%llx\n",
                    static_cast<unsigned long long>(attribute_list));
                set_last_error(error_codes::ERROR_INVALID_PARAMETER);
                VITREO_CREATEPROCESS_FAIL("ERROR_INVALID_PARAMETER");
                m.set_return(0);
                return false;
            }
            st.selected_inherited_handles = found->second.inherited_handles;
            st.selected_job_handles = found->second.job_handles;
            st.selected_mitigation_policy = found->second.mitigation_policy;
            st.selected_mitigation_policy_size =
                found->second.mitigation_policy_size;
            st.selected_child_process_policy =
                found->second.child_process_policy;
            st.selected_pseudo_console = found->second.pseudo_console;
        }
    }
    return true;
}

bool Kernel32ExtManager::createprocess_attach_pseudo_console(
    Marshaler& m, CreateProcessState& st) {
    // PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE: the child's console is the
    // pseudoconsole, so both of its pipe ends have to cross the process
    // boundary with the same numeric handle values, and the child has to be
    // told which they are. Windows does this inside conhost; here the two are
    // transferred explicitly and named on the child's command line.
    if (st.selected_pseudo_console.has_value() && m_console_manager != nullptr) {
        const auto pc =
            m_console_manager->pseudo_consoles().find(*st.selected_pseudo_console);
        if (!pc.has_value()) {
            VITREO_TRACE("[conpty] CreateProcess: unknown HPCON 0x%llx\n",
                         static_cast<unsigned long long>(*st.selected_pseudo_console));
            set_last_error(error_codes::ERROR_INVALID_PARAMETER);
            VITREO_CREATEPROCESS_FAIL("ERROR_INVALID_PARAMETER");
            m.set_return(0);
            return false;
        }
        for (const Handle h : {pc->input, pc->output}) {
            if (h != NULL_HANDLE) st.console_channels.push_back(h);
        }
        char buf[48];
        std::snprintf(buf, sizeof(buf), "%u,%u",
                      static_cast<unsigned>(pc->input),
                      static_cast<unsigned>(pc->output));
        st.pseudo_console_handles = buf;
        VITREO_TRACE("[conpty] CreateProcess: child console = HPCON 0x%llx "
                     "(in=0x%x out=0x%x)\n",
                     static_cast<unsigned long long>(*st.selected_pseudo_console),
                     pc->input, pc->output);
    }
    return true;
}

bool Kernel32ExtManager::createprocess_validate_attribute_handles(
    Marshaler& m, CreateProcessState& st) {
    if (st.selected_inherited_handles.has_value() && !st.inherit_handles) {
        // PROC_THREAD_ATTRIBUTE_HANDLE_LIST requires bInheritHandles=TRUE.
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        VITREO_CREATEPROCESS_FAIL("ERROR_INVALID_PARAMETER");
        m.set_return(0);
        return false;
    }
    {
        std::lock_guard lock(m_job_mutex);
        st.jobs = m_current_jobs;
        // PE limit flags occupy offset 16 in either extended-limit layout.
        // Job membership does not depend on inheriting a job HANDLE.
        constexpr u32 kBreakawayOk = 0x00000800;
        constexpr u32 kSilentBreakawayOk = 0x00001000;
        while (!st.jobs.empty()) {
            const auto& job = st.jobs.back();
            u32 flags = 0;
            if (job->shared) {
                ipc::JobSettings settings;
                if (!job->shared->read_settings(settings)) {
                    set_last_error(error_codes::ERROR_INVALID_HANDLE);
                    m.set_return(0);
                    return false;
                }
                std::memcpy(&flags, settings.extended_limits.data() + 16, sizeof(flags));
            } else {
                std::memcpy(&flags, job->extended_limits.data() + 16, sizeof(flags));
            }
            if ((flags & kSilentBreakawayOk) != 0 ||
                (st.breakaway && (flags & kBreakawayOk) != 0)) {
                st.jobs.pop_back();
                continue;
            }
            if (st.breakaway && st.jobs.size() == m_current_jobs.size()) {
                set_last_error(error_codes::ERROR_ACCESS_DENIED);
                m.set_return(0);
                return false;
            }
            break;
        }
    }
    if (st.selected_job_handles.has_value()) {
        for (const Handle job_handle : *st.selected_job_handles) {
            constexpr u32 kAssignProcess = 0x0001; // JOB_OBJECT_ASSIGN_PROCESS
            const auto job = job_from_handle(job_handle, kAssignProcess);
            if (!job) {
                m.set_return(0);
                return false;
            }
            if (std::ranges::none_of(st.jobs, [&](const auto& member_job) {
                    return member_job == job || (member_job->shared && job->shared &&
                        member_job->shared->identity() == job->shared->identity());
                })) {
                st.jobs.push_back(job);
            }
        }
    }
    return true;
}

// Learn CreateProcessW: lpCommandLine may be up to 32,767 characters
// including the terminator. Strings are carried as UTF-8 internally, so
// the W form converts every UTF-16 unit (surrogate pairs included) and the
// A form converts from CP_ACP -- never narrowing each unit to its low byte
// (process_contract_probe.expected: "xé€\U0001F600" and a
// "dé€" current directory reach the child intact).
std::string Kernel32ExtManager::createprocess_read_string(
    Marshaler& m, bool ansi_strings, GuestAddr address) {
    constexpr usize kMaxProcessString = 32767;
    if (address == 0) return std::string{};
    if (!ansi_strings) {
        auto wide = m.read_wide_string(address, kMaxProcessString);
        return wide.is_ok() ? wide.value() : std::string{};
    }
    std::string bytes;
    for (usize offset = 0; offset < kMaxProcessString; ++offset) {
        const auto byte = m_memory.read_u8(address + offset);
        if (byte.is_err() || byte.value() == 0) break;
        bytes.push_back(static_cast<char>(byte.value()));
    }
    const auto* src = reinterpret_cast<const u8*>(bytes.data());
    std::vector<u16> wide(codepage::multi_byte_to_wide(
        codepage::kAnsiCodePage, 0, src, bytes.size(), nullptr, 0).count);
    if (!wide.empty()) {
        (void)codepage::multi_byte_to_wide(codepage::kAnsiCodePage, 0, src,
                                           bytes.size(), wide.data(),
                                           wide.size());
    }
    return utf16_to_utf8(wide.data(), static_cast<int>(wide.size()));
}

bool Kernel32ExtManager::createprocess_read_command_line(
    Marshaler& m, CreateProcessState& st) {
    // Capture the FULL command line so the spawned child's GetCommandLineW
    // returns it verbatim. A child must see the exact command line it was
    // given.
    if (st.command_line_ptr != 0) {
        st.full_cmdline =
            createprocess_read_string(m, st.ansi_strings, st.command_line_ptr);
    }
    if (st.application_name_ptr != 0) {
        st.app_path = createprocess_read_string(m, st.ansi_strings,
                                                st.application_name_ptr);
    }
    if (st.current_directory_ptr != 0) {
        st.child_current_directory = createprocess_read_string(
            m, st.ansi_strings, st.current_directory_ptr);
    }

    // With lpApplicationName supplied there is exactly one candidate. Without
    // it the module name is taken from lpCommandLine, and an *unquoted* name
    // containing spaces is genuinely ambiguous: CreateProcess documents that
    // the system tries the successive prefixes ending at each space, shortest
    // first, until one names a file. Stopping at the first token instead makes
    // every unquoted path with a space unlaunchable -- the caller sees
    // ERROR_FILE_NOT_FOUND for an executable that is plainly there.
    if (st.app_path.empty() && !st.full_cmdline.empty()) {
        const std::string& cmd = st.full_cmdline;
        if (cmd.front() == '"') {
            auto end = cmd.find('"', 1);
            st.app_candidates.push_back((end != std::string::npos) ? cmd.substr(1, end - 1)
                                                                   : cmd.substr(1));
        } else {
            for (usize sp = cmd.find_first_of(" \t"); sp != std::string::npos;
                 sp = cmd.find_first_of(" \t", sp + 1)) {
                st.app_candidates.push_back(cmd.substr(0, sp));
            }
            st.app_candidates.push_back(cmd);
        }
        if (!st.app_candidates.empty()) st.app_path = st.app_candidates.front();
    } else if (!st.app_path.empty()) {
        st.app_candidates.push_back(st.app_path);
    }

    // Generic diagnostic hook for child-only command-line switches. Some
    // multiprocess guests consume diagnostics in a spawned service process,
    // while their top-level executable deliberately filters unknown switches.
    // This is inert unless explicitly configured by the host.
    if (const char* extra = switches::kernel32::child_append_cmdline.read_now();
        extra != nullptr && *extra != '\0') {
        if (!st.full_cmdline.empty() && st.full_cmdline.back() != ' ') {
            st.full_cmdline.push_back(' ');
        }
        st.full_cmdline.append(extra);
    }

    if (st.app_path.empty()) {
        set_last_error(error_codes::ERROR_FILE_NOT_FOUND);
        VITREO_CREATEPROCESS_FAIL("ERROR_FILE_NOT_FOUND");
        m.set_return(0);
        return false;
    }
    return true;
}

bool Kernel32ExtManager::createprocess_run_builtin(Marshaler& m,
                                                   CreateProcessState& st) {
    // System executables the runtime implements itself are resolved by name
    // before the filesystem is consulted -- there is no PE on disk to find.
    for (const std::string& candidate : st.app_candidates) {
        if (find_builtin_process(candidate) != nullptr) {
            st.app_path = candidate;
            break;
        }
        const std::string with_exe = createprocess_maybe_append_exe(candidate);
        if (with_exe != candidate &&
            find_builtin_process(with_exe) != nullptr) {
            st.app_path = with_exe;
            break;
        }
    }
    if (const auto* builtin = find_builtin_process(st.app_path)) {
        const u32 code = (*builtin)(st.full_cmdline);
        VITREO_TRACE("[kernel32_ext] CreateProcess builtin '%s' -> exit=%u\n",
                     st.app_path.c_str(), code);

        Handle process_handle = NULL_HANDLE;
        if (m_sync_manager != nullptr) {
            process_handle = m_sync_manager->create_completed_process_handle(code);
        }
        if (process_handle == NULL_HANDLE) {
            set_last_error(error_codes::ERROR_NOT_ENOUGH_MEMORY);
            VITREO_CREATEPROCESS_FAIL("ERROR_NOT_ENOUGH_MEMORY");
            m.set_return(0);
            return true;
        }

        // PROCESS_INFORMATION { hProcess, hThread, dwProcessId, dwThreadId }.
        // hThread is the same already-signaled object: a parent that waits on
        // the thread rather than the process must not block forever.
        if (st.process_information_ptr != 0) {
            const u32 ptr_size = m.cpu_is_64bit() ? 8u : 4u;
            (void)m.write_ptr(st.process_information_ptr, process_handle);
            (void)m.write_ptr(st.process_information_ptr + ptr_size, process_handle);
            (void)m_memory.write_u32(st.process_information_ptr + ptr_size * 2, 0);
            (void)m_memory.write_u32(st.process_information_ptr + ptr_size * 2 + 4, 0);
        }

        m.set_return(1); // TRUE -- the process ran and has already exited.
        return true;
    }
    return false;
}

bool Kernel32ExtManager::createprocess_resolve_executable(
    Marshaler& m, CreateProcessState& st) {
    // Learn CreateProcessW (lpApplicationName NULL): append .exe when the
    // module token has no extension/path, then search application dir, CWD,
    // System32, System, Windows, and PATH.
    // Each search path remembers the module token it came from: a batch
    // file's interpreter command line is rebuilt from that token.
    std::vector<std::pair<std::string, usize>> resolve_paths;
    const auto push_unique = [&](const std::string& path, usize candidate) {
        if (path.empty()) return;
        if (std::find_if(resolve_paths.begin(), resolve_paths.end(),
                         [&](const auto& entry) { return entry.first == path; }) ==
            resolve_paths.end()) {
            resolve_paths.emplace_back(path, candidate);
        }
    };
    if (st.application_name_ptr == 0) {
        std::string app_dir;
        if (m_module_manager != nullptr) {
            app_dir = createprocess_parent_dir(
                m_module_manager->main_module_path());
        }
        std::vector<std::string> path_dirs;
        if (m_environment_manager != nullptr) {
            auto path_var = m_environment_manager->get_variable("PATH");
            if (path_var.is_ok()) {
                path_dirs = createprocess_split_path(path_var.value());
            }
        }
        constexpr const char* kSystem32 = "C:\\Windows\\System32";
        constexpr const char* kSystem = "C:\\Windows\\System";
        constexpr const char* kWindows = "C:\\Windows";
        for (usize index = 0; index < st.app_candidates.size(); ++index) {
            const std::string module =
                createprocess_maybe_append_exe(st.app_candidates[index]);
            if (createprocess_has_directory(module)) {
                push_unique(module, index);
                continue;
            }
            push_unique(createprocess_join_dir(app_dir, module), index);
            push_unique(createprocess_join_dir(m_current_directory, module), index);
            push_unique(createprocess_join_dir(kSystem32, module), index);
            push_unique(createprocess_join_dir(kSystem, module), index);
            push_unique(createprocess_join_dir(kWindows, module), index);
            for (const auto& dir : path_dirs) {
                push_unique(createprocess_join_dir(dir, module), index);
            }
        }
    } else {
        for (usize index = 0; index < st.app_candidates.size(); ++index) {
            push_unique(st.app_candidates[index], index);
        }
    }
    for (const auto& [path, candidate] : resolve_paths) {
        if (is_batch_file_name(path)) {
            if (!createprocess_guest_file_exists(m_vfs, path)) continue;
            // A batch file runs in %ComSpec% (batch_command_line.hpp).
            std::string comspec;
            if (m_environment_manager != nullptr) {
                auto value = m_environment_manager->get_variable("ComSpec");
                if (value.is_ok()) comspec = value.value();
            }
            if (comspec.empty()) comspec = "C:\\Windows\\System32\\cmd.exe";
            auto interpreter = resolve_guest_executable(m_vfs, comspec);
            if (interpreter.is_err()) {
                VITREO_TRACE("[kernel32_ext] CreateProcessW: batch '%s' needs "
                             "interpreter '%s', which is missing\n",
                             path.c_str(), comspec.c_str());
                break;
            }
            const std::string command_line =
                st.command_line_ptr != 0
                    ? createprocess_read_string(m, st.ansi_strings, st.command_line_ptr)
                    : std::string{};
            const std::string application_name =
                st.application_name_ptr != 0
                    ? createprocess_read_string(m, st.ansi_strings, st.application_name_ptr)
                    : std::string{};
            st.full_cmdline = batch_interpreter_command_line(
                comspec, st.application_name_ptr != 0, application_name,
                command_line, st.app_candidates[candidate]);
            st.app_path = comspec;
            st.executable = std::move(interpreter);
            break;
        }
        auto try_exe = resolve_guest_executable(m_vfs, path);
        if (try_exe.is_ok()) {
            st.app_path = path;
            st.executable = std::move(try_exe);
            break;
        }
    }
    if (st.executable.is_err()) {
        VITREO_TRACE("[kernel32_ext] CreateProcessW: resolve_path failed for '%s'"
                     " lpApplicationName=%s cmdline='%s'\n", st.app_path.c_str(),
                     st.application_name_ptr == 0 ? "NULL"
                         : (createprocess_read_string(m, st.ansi_strings,
                                                      st.application_name_ptr)
                                    .empty()
                                ? "\"\""
                                : "set"),
                     st.full_cmdline.c_str());
        set_last_error(error_codes::ERROR_FILE_NOT_FOUND);
        VITREO_CREATEPROCESS_FAIL("ERROR_FILE_NOT_FOUND");
        m.set_return(0);
        return false;
    }
    const auto& [host_path, temporary] = st.executable.value();
    // A module that is not a PE image (no MZ header or no PE signature at
    // e_lfanew) fails ERROR_BAD_EXE_FORMAT, through lpApplicationName or the
    // command line alike (batch_process_probe w_app_txt / w_cmd_txt).
    if (!createprocess_is_pe_image(host_path)) {
        if (temporary) (void)::unlink(host_path.c_str());
        set_last_error(error_codes::ERROR_BAD_EXE_FORMAT);
        VITREO_CREATEPROCESS_FAIL("ERROR_BAD_EXE_FORMAT");
        m.set_return(0);
        return false;
    }
    st.current_elevated =
        m_elevation != nullptr && m_elevation->is_elevated();
    if (!st.current_elevated &&
        pe::requests_elevation(requested_execution_level(host_path))) {
        if (temporary) (void)::unlink(host_path.c_str());
        VITREO_TRACE(
            "[kernel32_ext] CreateProcessW('%s') -> FALSE "
            "(manifest requires elevation)\n",
            st.app_path.c_str());
        set_last_error(error_codes::ERROR_ELEVATION_REQUIRED);
        VITREO_CREATEPROCESS_FAIL("ERROR_ELEVATION_REQUIRED");
        m.set_return(0);
        return false;
    }
    return true;
}

bool Kernel32ExtManager::createprocess_prepare_inherited_handles(
    Marshaler& m, CreateProcessState& st) {
    if (st.inherit_handles) {
        st.inherited_jobs = prepare_inherited_job_handles(st.selected_inherited_handles);
        std::optional<std::string> prepared_mappings;
        if (st.selected_inherited_handles.has_value()) {
            const auto selected =
                std::span<const Handle>(*st.selected_inherited_handles);
            if (m_file_mapping_manager) {
                prepared_mappings =
                    m_file_mapping_manager->prepare_inherited_handles(selected);
            }
            if (prepared_mappings.has_value()) {
                st.inherited_mappings = std::move(*prepared_mappings);
            } else if (m_file_mapping_manager) {
                set_last_error(error_codes::ERROR_NOT_ENOUGH_MEMORY);
                VITREO_CREATEPROCESS_FAIL("ERROR_NOT_ENOUGH_MEMORY");
                m.set_return(0);
                return false;
            }
            if (m_file_manager) {
                st.inherited_pipes =
                    m_file_manager->prepare_inherited_named_pipes(selected);
            }
            if (m_sync_manager) {
                st.inherited_sync =
                    m_sync_manager->prepare_inherited_handles(selected);
            }
        } else {
            if (m_file_mapping_manager) {
                prepared_mappings =
                    m_file_mapping_manager->prepare_inherited_handles();
            }
            if (prepared_mappings.has_value()) {
                st.inherited_mappings = std::move(*prepared_mappings);
            } else if (m_file_mapping_manager) {
                set_last_error(error_codes::ERROR_NOT_ENOUGH_MEMORY);
                VITREO_CREATEPROCESS_FAIL("ERROR_NOT_ENOUGH_MEMORY");
                m.set_return(0);
                return false;
            }
            if (m_file_manager) {
                st.inherited_pipes =
                    m_file_manager->prepare_inherited_named_pipes();
            }
            if (m_sync_manager) {
                st.inherited_sync = m_sync_manager->prepare_inherited_handles();
            }
        }
    }
    if (!st.console_channels.empty() && m_file_manager) {
        // Pseudoconsole attachment is independent of bInheritHandles and the
        // caller's handle flags (Microsoft Learn pseudoconsole launch sample).
        // Avoid importing an endpoint twice if ordinary inheritance included it.
        std::vector<Handle> console_only;
        for (const Handle h : st.console_channels) {
            const bool already_inherited = st.inherit_handles &&
                (m_file_manager->handle_table().get_flags(h) & HandleFlags::Inherit) != 0 &&
                (!st.selected_inherited_handles.has_value() ||
                 std::find(st.selected_inherited_handles->begin(),
                           st.selected_inherited_handles->end(), h) !=
                     st.selected_inherited_handles->end());
            if (!already_inherited) console_only.push_back(h);
        }
        auto descriptors = m_file_manager->prepare_inherited_named_pipes(
            console_only, /*require_inheritable=*/false);
        if (!descriptors.empty()) {
            if (!st.inherited_pipes.empty()) st.inherited_pipes.push_back(';');
            st.inherited_pipes += descriptors;
        }
    }
    return true;
}

bool Kernel32ExtManager::createprocess_reserve_client_ids(
    Marshaler& m, CreateProcessState& st) {
    st.reported_pid = ipc::allocate_client_id();
    st.reported_tid = m_thread_manager
        ? m_thread_manager->allocate_thread_id()
        : ipc::allocate_system_thread_id();
    if (st.reported_pid == 0 || st.reported_tid == 0) {
        const auto& [host_path, temporary] = st.executable.value();
        if (temporary) (void)::unlink(host_path.c_str());
        if (m_file_manager) m_file_manager->restore_inherited_pipe_close_on_exec();
        set_last_error(error_codes::ERROR_NOT_ENOUGH_MEMORY);
        m.set_return(0);
        return false;
    }
    return true;
}

void Kernel32ExtManager::createprocess_build_attribute_environment(
    Marshaler& m, CreateProcessState& st,
    const std::optional<Handle>& token) {
    st.process_attribute_environment = std::vector<std::string>{
        "VITREO_GUEST_PROCESS_ID=" + std::to_string(st.reported_pid),
        "VITREO_PRIMARY_THREAD_ID=" + std::to_string(st.reported_tid)};
    if (st.selected_mitigation_policy_size != 0) {
        char value[2 * 16 + 2]{};
        std::snprintf(
            value, sizeof(value), "%llx:%llx",
            static_cast<unsigned long long>(st.selected_mitigation_policy[0]),
            static_cast<unsigned long long>(st.selected_mitigation_policy[1]));
        st.process_attribute_environment.emplace_back(
            std::string("VITREO_PROCESS_MITIGATION_POLICY=") + value);
    }
    if (st.selected_child_process_policy.has_value()) {
        const bool restricted =
            (*st.selected_child_process_policy & 0x1u) != 0;
        st.process_attribute_environment.emplace_back(
            restricted ? "VITREO_CHILD_PROCESS_RESTRICTED=1"
                       : "VITREO_CHILD_PROCESS_RESTRICTED=0");
    }
    st.process_attribute_environment.emplace_back(
        (st.creation_flags & CREATE_SUSPENDED) != 0 || !st.inherited_jobs.empty() || !st.jobs.empty()
            ? "VITREO_PRIMARY_THREAD_SUSPENDED=1"
            : "VITREO_PRIMARY_THREAD_SUSPENDED=0");
    // Microsoft Learn (STARTUPINFOW.lpDesktop / CreateProcessAsUserW): the
    // child attaches to windowstation\desktop (or desktop alone). Forward the
    // name so the child USER32 manager can apply it at construction.
    if (st.startup_info_ptr != 0) {
        const GuestAddr desktop_field =
            st.startup_info_ptr + (m.cpu_is_64bit() ? 16u : 8u);
        GuestAddr desktop_name_ptr = 0;
        if (m.cpu_is_64bit()) {
            desktop_name_ptr =
                m_memory.read_u64(desktop_field).value_or(0);
        } else {
            desktop_name_ptr =
                m_memory.read_u32(desktop_field).value_or(0);
        }
        if (desktop_name_ptr != 0) {
            auto desktop_name = m.read_wide_string(desktop_name_ptr);
            if (desktop_name.is_ok() && !desktop_name.value().empty()) {
                st.process_attribute_environment.emplace_back(
                    std::string("VITREO_STARTUP_DESKTOP=") +
                    desktop_name.value());
                ipc::ipc_log("CreateProcess lpDesktop='%s'",
                             desktop_name.value().c_str());
            }
        }
    }
    // STARTUPINFOW.lpTitle: with STARTF_TITLEISAPPID it is the child's
    // AppUserModelID, which becomes its explicit process identity
    // (window_propstore_probe: the child's
    // GetCurrentProcessExplicitAppUserModelID returns it).
    if (st.startup_info_ptr != 0) {
        const GuestAddr title_field =
            st.startup_info_ptr + (m.cpu_is_64bit() ? 24u : 12u);
        const GuestAddr title_ptr = m.cpu_is_64bit()
            ? static_cast<GuestAddr>(m_memory.read_u64(title_field).value_or(0))
            : m_memory.read_u32(title_field).value_or(0);
        const std::string title =
            createprocess_read_string(m, st.ansi_strings, title_ptr);
        if (!title.empty()) {
            st.process_attribute_environment.emplace_back(
                "VITREO_STARTUP_TITLE=" + title);
        }
    }
    createprocess_append_startup_info_environment(m, st);
    if (token.has_value() && m_security_stubs != nullptr) {
        auto token_environment =
            m_security_stubs->token_launch_environment(*token);
        st.process_attribute_environment.insert(
            st.process_attribute_environment.end(),
            std::make_move_iterator(token_environment.begin()),
            std::make_move_iterator(token_environment.end()));
    }
}

void Kernel32ExtManager::createprocess_append_startup_info_environment(
    Marshaler& m, CreateProcessState& st) {
    // STARTUPINFO: the child's GetStartupInfo reports the creator's dwFlags,
    // wShowWindow and geometry, and with STARTF_USESTDHANDLES its
    // GetStdHandle returns hStdInput/hStdOutput/hStdError (Learn STARTUPINFOW;
    // process_contract_probe.expected "redirected child"). Without that flag
    // an inheriting child starts with the creator's current std handles.
    // Handle values cross unchanged (inheritable pipes/files are imported
    // under the same numbers); this process's own console handles are named
    // by role so the child maps them to its console.
    GuestStartupInfo si{};
    if (st.startup_info_ptr != 0) {
        const bool w64 = m.cpu_is_64bit();
        const GuestAddr base = st.startup_info_ptr + (w64 ? 32u : 16u);
        const auto rd32 = [&](GuestAddr a) {
            return m_memory.read_u32(a).value_or(0);
        };
        si.x = rd32(base + 0);
        si.y = rd32(base + 4);
        si.x_size = rd32(base + 8);
        si.y_size = rd32(base + 12);
        si.x_count_chars = rd32(base + 16);
        si.y_count_chars = rd32(base + 20);
        si.fill_attribute = rd32(base + 24);
        si.flags = rd32(base + 28);
        si.show_window = m_memory.read_u16(base + 32).value_or(0);
        for (u32 i = 0; i < 3; ++i) {
            const u32 v = w64
                ? static_cast<u32>(m_memory.read_u64(st.startup_info_ptr + 80 + i * 8).value_or(0))
                : rd32(st.startup_info_ptr + 56 + i * 4);
            (i == 0 ? si.std_input : i == 1 ? si.std_output : si.std_error) = v;
        }
    }
    const bool use_std = (si.flags & STARTF_USESTDHANDLES) != 0;
    // DETACHED_PROCESS without STARTF_USESTDHANDLES: the child has no console
    // and no standard handles at all, whatever the creator's are -- console,
    // pipe or file (std_handle_probe cui_detached, from a console parent and
    // from a pipe parent: h=null, CRT descriptors -2).
    constexpr u32 kDetachedProcess = 0x00000008u;
    const bool detached = (st.creation_flags & kDetachedProcess) != 0;
    std::string kinds;
    for (u32 i = 0; i < 3; ++i) {
        u32& slot = i == 0 ? si.std_input : i == 1 ? si.std_output : si.std_error;
        if (!use_std) {
            slot = 0;
            if (m_console_manager != nullptr) {
                const u32 saved = get_last_error();
                slot = m_console_manager->get_std_handle(
                    i == 0 ? STD_INPUT_HANDLE : i == 1 ? STD_OUTPUT_HANDLE
                                                       : STD_ERROR_HANDLE);
                set_last_error(saved);
            }
        }
        const u32 role = m_console_manager != nullptr
            ? m_console_manager->console_handle_role(slot) : 0;
        char kind = 'h';
        if (detached && !use_std) {
            kind = 'z';
        } else if (role == 1) {
            kind = 'i';
        } else if (role == 2) {
            kind = 'o';
        } else if (role == 3) {
            kind = 'e';
        } else if (!use_std) {
            const bool inheritable = m_handle_table != nullptr && slot != 0 &&
                (m_handle_table->get_flags(slot) & HandleFlags::Inherit) != 0;
            kind = st.inherit_handles && inheritable ? 'h' : 'n';
        }
        if (!kinds.empty()) kinds.push_back(',');
        kinds.push_back(kind);
    }
    st.process_attribute_environment.emplace_back(
        "VITREO_STARTUP_INFO=" + encode_guest_startup_info(si));
    st.process_attribute_environment.emplace_back(
        "VITREO_STARTUP_STD_KINDS=" + kinds);
    // cbReserved2 / lpReserved2 (the C runtime's inherited-descriptor
    // block) reach the child byte for byte as its RuntimeData; a zero size
    // or a NULL pointer gives it none (crt_inherit_probe "raw" cases).
    if (st.startup_info_ptr != 0) {
        const bool w64 = m.cpu_is_64bit();
        const u16 cb = m_memory.read_u16(st.startup_info_ptr + (w64 ? 66u : 50u)).value_or(0);
        const u64 data = w64 ? m_memory.read_u64(st.startup_info_ptr + 72).value_or(0)
                             : m_memory.read_u32(st.startup_info_ptr + 52).value_or(0);
        if (cb != 0 && data != 0) {
            std::vector<Byte> bytes(cb);
            if (m_memory.read_bytes(data, bytes.data(), cb).is_ok()) {
                static constexpr char kHex[] = "0123456789abcdef";
                std::string hex = "VITREO_STARTUP_RESERVED2=";
                hex.reserve(hex.size() + 2u * cb);
                for (const Byte b : bytes) {
                    hex.push_back(kHex[static_cast<u8>(b) >> 4]);
                    hex.push_back(kHex[static_cast<u8>(b) & 0xF]);
                }
                st.process_attribute_environment.emplace_back(std::move(hex));
            }
        }
    }
}

void Kernel32ExtManager::createprocess_build_guest_environment(
    CreateProcessState& st, const std::optional<Handle>& token) {
    // Honor CreateProcess lpEnvironment. NULL means inherit the parent's
    // guest environment (Windows contract). A child inherits variables the
    // parent set for it, including loader paths.
    constexpr u32 CREATE_UNICODE_ENVIRONMENT = 0x00000400;
    if (st.environment_ptr != 0) {
        st.guest_environment = read_createprocess_environment_block(
            m_memory, st.environment_ptr,
            (st.creation_flags & CREATE_UNICODE_ENVIRONMENT) != 0);
        ipc::ipc_log("CreateProcess env block entries=%zu unicode=%d",
                     st.guest_environment.size(),
                     (st.creation_flags & CREATE_UNICODE_ENVIRONMENT) != 0 ? 1 : 0);
    } else {
        st.guest_environment = inherited_guest_environment();
    }

    if (switches::kernel32::createprocess_diag.read_now()) {
        std::fprintf(
            stderr,
            "[process-diag] app='%s' cmdline='%s' cwd='%s' flags=0x%x "
            "inherit=%u explicit_env=%u env_entries=%zu token=%u\n",
            st.app_path.c_str(), st.full_cmdline.c_str(),
            st.child_current_directory.c_str(), st.creation_flags,
            st.inherit_handles ? 1u : 0u, st.environment_ptr != 0 ? 1u : 0u,
            st.guest_environment.size(), token.has_value() ? 1u : 0u);
    }
}

bool Kernel32ExtManager::createprocess_launch(
    Marshaler& m, CreateProcessState& st,
    std::unique_lock<std::mutex>& inherited_spawn_lock) {
    const auto& [host_path, temporary] = st.executable.value();
    st.child_pid = static_cast<pid_t>(launch_guest_worker(
        host_path, st.app_path, st.full_cmdline, st.child_current_directory,
        st.inherited_pipes, st.inherited_sync, st.inherited_mappings,
        st.current_elevated ? m_elevation->credential() : std::string_view{},
        std::move(st.process_attribute_environment),
        std::move(st.guest_environment), st.breakaway, st.pseudo_console_handles,
        st.inherited_jobs));
    if (temporary) {
        (void)::unlink(host_path.c_str());
    }
    if (m_file_manager) {
        m_file_manager->restore_inherited_pipe_close_on_exec();
    }
    inherited_spawn_lock.unlock();
    if (st.child_pid < 0) {
        set_last_error(error_codes::ERROR_ACCESS_DENIED);
        VITREO_CREATEPROCESS_FAIL("ERROR_ACCESS_DENIED");
        m.set_return(0);
        return false;
    }
    return true;
}

void Kernel32ExtManager::createprocess_create_child_handles(
    CreateProcessState& st) {
    // hProcess must track the real child regardless of the optional
    // shared-object IPC gate. A pre-signaled stand-in makes a live child look
    // terminated and causes launch supervisors to relaunch it indefinitely.
    if (m_sync_manager) {
        st.process_handle = m_sync_manager->create_process_handle(static_cast<int>(st.child_pid));
    }
    if (st.process_handle == 0 && m_sync_manager) {
        st.process_handle = m_sync_manager->create_event(
            true,  // manual reset
            true,  // already signaled (legacy detached launch, no join semantics)
            std::string{}
        );
    }
    if (st.process_handle != 0 && m_handle_table != nullptr) {
        if (auto* created = m_handle_table->get_as<ipc::ProcessObject>(
                st.process_handle, HandleType::Process)) {
            created->client_id.store(st.reported_pid);
        }
    }
    if (st.process_handle != 0 && st.process_handle_inherit && m_handle_table != nullptr) {
        (void)m_handle_table->set_flags(st.process_handle, HandleFlags::Inherit,
                                        HandleFlags::Inherit);
    }
    // The child uses the ID reserved before launch, including its TEB.
    const u32 thread_flags =
        st.thread_handle_inherit ? HandleFlags::Inherit : 0;
    st.thread_handle = m_file_manager
        ? m_file_manager->handle_table().allocate(
              HandleType::Thread, nullptr, thread_flags)
        : NULL_HANDLE;
    if (st.thread_handle != NULL_HANDLE && m_handle_table != nullptr) {
        auto* process = m_handle_table->get_as<ipc::ProcessObject>(
            st.process_handle, HandleType::Process);
        if (process != nullptr) {
            std::lock_guard lock(m_external_thread_mutex);
            m_external_primary_by_tid[st.reported_tid] = ExternalPrimaryThread{
                process,
                (st.creation_flags & CREATE_SUSPENDED) != 0 ? 1u : 0u,
                st.reported_tid,
            };
            m_external_primary_handles.emplace(st.thread_handle, st.reported_tid);
        }
    }
}

bool Kernel32ExtManager::createprocess_add_to_jobs(CreateProcessState& st) {
    for (const auto& job : st.jobs) {
        if (!add_job_member(job, st.process_handle)) return false;
    }
    return true;
}

void Kernel32ExtManager::createprocess_report_success(Marshaler& m,
                                                      CreateProcessState& st) {
    // PROCESS_INFORMATION identifies the child by its Windows client IDs.
    if (st.process_information_ptr != 0) {
        // PROCESS_INFORMATION layout is bitness-dependent: HANDLEs are
        // pointer-sized. Writing the x86 layout on x64 made the guest read
        // hThread == dwProcessId (it then called CloseHandle(pid)) and
        // dwProcessId/dwThreadId from uninitialized bytes at +16/+20.
        if (m.cpu_is_64bit()) {
            (void)m_memory.write_u64(st.process_information_ptr + 0, st.process_handle); // hProcess
            (void)m_memory.write_u64(st.process_information_ptr + 8, st.thread_handle);  // hThread
            (void)m_memory.write_u32(st.process_information_ptr + 16, st.reported_pid);  // dwProcessId
            (void)m_memory.write_u32(st.process_information_ptr + 20, st.reported_tid);  // dwThreadId
        } else {
            (void)m_memory.write_u32(st.process_information_ptr + 0, st.process_handle); // hProcess
            (void)m_memory.write_u32(st.process_information_ptr + 4, st.thread_handle);  // hThread
            (void)m_memory.write_u32(st.process_information_ptr + 8, st.reported_pid);   // dwProcessId
            (void)m_memory.write_u32(st.process_information_ptr + 12, st.reported_tid);  // dwThreadId
        }
    }

    ipc::ipc_log("CreateProcessW '%s' -> pid=%d hProc=0x%x",
                 st.app_path.c_str(), static_cast<int>(st.child_pid),
                 static_cast<unsigned>(st.process_handle));
    // The command line, not the image name, is what distinguishes the members
    // of a multi-process tree: every child re-executes the same executable
    // and is identified only by its command line.
    VITREO_TRACE("[kernel32_ext] CreateProcessW('%s') -> TRUE (pid=%d, ipc=%d)"
                 " cmdline='%s'\n",
                 st.app_path.c_str(), static_cast<int>(st.child_pid),
                 ipc::ipc_enabled() ? 1 : 0, st.full_cmdline.c_str());
    set_last_error(error_codes::ERROR_SUCCESS);
    m.set_return(1);
}

void Kernel32ExtManager::impl_CreateProcessCommon(
    Marshaler& m, usize argument_offset, std::optional<Handle> token,
    bool with_token_w_layout, bool ansi_strings) {
    CreateProcessState st;
    st.ansi_strings = ansi_strings;
    createprocess_read_arguments(m, argument_offset, with_token_w_layout, st);
    // A failed CreateProcessW/A leaves PROCESS_INFORMATION zeroed (file not
    // found, bad image format, invalid parameter: batch_process_probe "cp"
    // rows, x86 and x64), so clear it before anything can fail.
    if (!with_token_w_layout && st.process_information_ptr != 0) {
        const u32 pi_size = m.cpu_is_64bit() ? 24u : 16u;
        for (u32 i = 0; i < pi_size; i += 4) {
            (void)m_memory.write_u32(st.process_information_ptr + i, 0);
        }
    }

    st.process_handle_inherit =
        createprocess_read_sa_inherit(m, m_memory, st.process_attributes_ptr);
    st.thread_handle_inherit =
        createprocess_read_sa_inherit(m, m_memory, st.thread_attributes_ptr);

    // A child created with CREATE_BREAKAWAY_FROM_JOB is not part of its
    // creator's job; it must outlive the creator, so it breaks away from the
    // session's kill-on-close ownership (no parent-death watch).
    constexpr u32 CREATE_BREAKAWAY_FROM_JOB = 0x01000000;
    st.breakaway = (st.creation_flags & CREATE_BREAKAWAY_FROM_JOB) != 0;

    if (!createprocess_read_attribute_list(m, st)) return;
    if (!createprocess_attach_pseudo_console(m, st)) return;
    if (!createprocess_validate_attribute_handles(m, st)) return;
    if (!createprocess_read_command_line(m, st)) return;
    if (createprocess_run_builtin(m, st)) return;
    if (!createprocess_resolve_executable(m, st)) return;

    // Released on every return below, after the spawn and the restore.
    std::unique_lock<std::mutex> inherited_spawn_lock(
        g_inherited_handle_spawn_mutex);
    if (!createprocess_prepare_inherited_handles(m, st)) return;
    if (!createprocess_reserve_client_ids(m, st)) return;
    createprocess_build_attribute_environment(m, st, token);
    createprocess_build_guest_environment(st, token);
    if (!createprocess_launch(m, st, inherited_spawn_lock)) return;

    // The worker publishes its controller after importing inherited handles.
    // Keep its entry point parked during the acknowledgment, so even a child
    // that immediately exits cannot race the creator's handoff.
    const bool parked_for_jobs = !st.inherited_jobs.empty() || !st.jobs.empty();
    if (parked_for_jobs && !ipc::remote_primary_suspend_count(st.child_pid, 0)) {
        if (auto* child = ipc::track_process(st.child_pid)) {
            (void)ipc::terminate_process(*child, error_codes::ERROR_INVALID_HANDLE);
        }
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0);
        return;
    }
    createprocess_create_child_handles(st);
    if (!createprocess_add_to_jobs(st) ||
        (parked_for_jobs && (st.creation_flags & CREATE_SUSPENDED) == 0 &&
            !ipc::remote_resume_primary_thread(st.child_pid))) {
        if (auto* child = ipc::track_process(st.child_pid)) {
            (void)ipc::terminate_process(*child, error_codes::ERROR_INVALID_HANDLE);
        }
        if (st.thread_handle) (void)m_handle_table->close(st.thread_handle);
        if (st.process_handle) (void)m_handle_table->close(st.process_handle);
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0);
        return;
    }
    createprocess_report_success(m, st);
}

bool Kernel32ExtManager::launch_shell_executable(
    const std::string& app_path,
    const std::string& parameters,
    const std::string& directory,
    i32 show_cmd,
    bool request_elevation,
    Handle& process_handle,
    u32& error) {
    process_handle = NULL_HANDLE;
    error = error_codes::ERROR_SUCCESS;
    auto executable = resolve_guest_executable(m_vfs, app_path);
    if (executable.is_err()) {
        VITREO_TRACE("[kernel32_ext] Shell launch: resolve_path failed for '%s'\n",
                     app_path.c_str());
        error = error_codes::ERROR_FILE_NOT_FOUND;
        return false;
    }

    std::string full_cmdline = "\"" + app_path + "\"";
    if (!parameters.empty()) {
        full_cmdline += " ";
        full_cmdline += parameters;
    }

    const auto& [host_path, temporary] = executable.value();
    bool target_elevated =
        m_elevation != nullptr && m_elevation->is_elevated();
    std::string target_credential =
        target_elevated ? std::string(m_elevation->credential())
                        : std::string{};
    const auto requested_level = requested_execution_level(host_path);
    if (!target_elevated &&
        (request_elevation || pe::requests_elevation(requested_level))) {
        if (m_elevation_authorizer == nullptr) {
            error = error_codes::ERROR_ACCESS_DENIED;
            if (temporary) (void)::unlink(host_path.c_str());
            return false;
        }
        const auto authorization = m_elevation_authorizer->authorize(
            {
                executable_display_name(app_path),
                host_path,
            },
            target_credential);
        if (authorization != platform::ElevationAuthorizationResult::Authorized ||
            target_credential.empty()) {
            error =
                authorization ==
                        platform::ElevationAuthorizationResult::Cancelled
                    ? error_codes::ERROR_CANCELLED
                    : error_codes::ERROR_ACCESS_DENIED;
            if (temporary) (void)::unlink(host_path.c_str());
            return false;
        }
        target_elevated = true;
    }
    // SHELLEXECUTEINFO: lpDirectory is the child's working directory and
    // nShow its show state (STARTF_USESHOWWINDOW, wShowWindow).
    GuestStartupInfo si{};
    si.flags = 0x00000001u; // STARTF_USESHOWWINDOW
    si.show_window = static_cast<u16>(show_cmd);
    std::vector<std::string> startup_environment{
        "VITREO_STARTUP_INFO=" + encode_guest_startup_info(si)};
    // ShellExecute starts the program with CreateProcess and no environment
    // block, so the child inherits the caller's environment (Learn
    // CreateProcess lpEnvironment: NULL uses the calling process's).
    const pid_t child_pid = static_cast<pid_t>(
        launch_guest_worker(
            host_path, app_path, full_cmdline, directory, {}, {}, {},
            target_credential, std::move(startup_environment),
            inherited_guest_environment()));
    if (temporary) {
        (void)::unlink(host_path.c_str());
    }
    if (child_pid < 0) {
        error = error_codes::ERROR_ACCESS_DENIED;
        return false;
    }

    if (m_sync_manager != nullptr) {
        process_handle = m_sync_manager->create_process_handle(
            static_cast<int>(child_pid));
        if (process_handle == NULL_HANDLE) {
            process_handle = m_sync_manager->create_event(
                true, true, std::string{});
        }
    }

    ipc::ipc_log("ShellExecute '%s' -> pid=%d hProc=0x%x",
                 app_path.c_str(), static_cast<int>(child_pid),
                 static_cast<unsigned>(process_handle));
    VITREO_TRACE("[kernel32_ext] Shell launch '%s' -> pid=%d hProc=0x%x\n",
                 app_path.c_str(), static_cast<int>(child_pid),
                 static_cast<unsigned>(process_handle));
    return true;
}

namespace {

/// Builtin system executables, keyed by lower-case file name.
std::map<std::string, BuiltinProcessHandler>& builtin_process_table() {
    static std::map<std::string, BuiltinProcessHandler> table;
    return table;
}

std::string lower_file_name(const std::string& path) {
    // Accept a bare name, a Windows path, or a mixed one -- a guest may launch
    // a system executable any of those ways.
    const usize slash = path.find_last_of("\\/");
    return ascii_to_lower((slash == std::string::npos) ? std::string_view(path)
                                                       : std::string_view(path).substr(slash + 1));
}

} // namespace

void register_builtin_process(const std::string& image_name,
                              BuiltinProcessHandler handler) {
    if (!handler) return;
    builtin_process_table()[lower_file_name(image_name)] = std::move(handler);
}

const BuiltinProcessHandler* find_builtin_process(const std::string& image_path) {
    auto& table = builtin_process_table();
    auto it = table.find(lower_file_name(image_path));
    return (it == table.end()) ? nullptr : &it->second;
}

void Kernel32ExtManager::impl_GetExitCodeProcess(Marshaler& m) {
    // BOOL GetExitCodeProcess(HANDLE hProcess, LPDWORD lpExitCode)
    //
    // Measured on Windows 11 (tools/oracle_probe/process_contract_probe.expected):
    //  - GetCurrentProcess(): TRUE, STILL_ACTIVE (259), last error untouched;
    //  - invalid / thread / file / mutex / semaphore handles and the
    //    GetCurrentThread() pseudo handle: FALSE + ERROR_INVALID_HANDLE,
    //    *lpExitCode untouched;
    //  - an EVENT handle: TRUE, *lpExitCode = 0, last error
    //    ERROR_INVALID_HANDLE (reproducible Windows quirk, ev probe x5);
    //  - a process handle lacking PROCESS_QUERY_[LIMITED_]INFORMATION:
    //    FALSE + ERROR_ACCESS_DENIED.
    constexpr u32 STILL_ACTIVE = 259;
    constexpr u32 PROCESS_QUERY_INFORMATION = 0x0400;
    constexpr u32 PROCESS_QUERY_LIMITED_INFORMATION = 0x1000;
    const auto h_process = static_cast<Handle>(m.arg(0));
    const GuestAddr exit_code_ptr = m.arg_ptr(1);
    const auto write_code = [&](u32 code) {
        if (m_memory.write_u32(exit_code_ptr, code).is_err()) {
            set_last_error(error_codes::ERROR_NOACCESS);
            return false;
        }
        return true;
    };
    if (h_process == CURRENT_PROCESS_PSEUDO) {
        m.set_return(write_code(STILL_ACTIVE) ? 1u : 0u);
        return;
    }
    const HandleType type = m_handle_table != nullptr
        ? m_handle_table->get_type(h_process) : HandleType::Invalid;
    if (type == HandleType::Event) {
        if (!write_code(0)) { m.set_return(0u); return; }
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(1u);
        return;
    }
    u32 code = 0;
    if (type != HandleType::Process || m_sync_manager == nullptr ||
        !m_sync_manager->process_exit_code(h_process, code)) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0u);
        return;
    }
    const u32 access = m_handle_table->get_access(h_process);
    if (access != HandleAccess::All &&
        (access & (PROCESS_QUERY_INFORMATION |
                   PROCESS_QUERY_LIMITED_INFORMATION)) == 0) {
        set_last_error(error_codes::ERROR_ACCESS_DENIED);
        m.set_return(0u);
        return;
    }
    m.set_return(write_code(code) ? 1u : 0u);
}

// IsProcessCritical (Learn: Critical receives TRUE if the process is
// critical -- ProcessBreakOnTermination). Measured, tools/oracle_probe/
// is_process_critical_probe.c, x86 = x64: a process handle with
// PROCESS_QUERY_LIMITED_INFORMATION (or PROCESS_QUERY_INFORMATION) or the
// pseudo handle -> TRUE, last error untouched, *Critical written; a process
// handle without it -> FALSE, ERROR_ACCESS_DENIED; a NULL, unknown or
// non-process handle (thread pseudo handle, event) -> FALSE,
// ERROR_INVALID_HANDLE; *Critical is left alone on failure. Vitreo never
// makes a process critical (NtSetInformationProcess refuses
// ProcessBreakOnTermination), so a queried process is never critical.
void Kernel32ExtManager::impl_IsProcessCritical(Marshaler& m) {
    constexpr u32 PROCESS_QUERY_INFORMATION = 0x0400;
    constexpr u32 PROCESS_QUERY_LIMITED_INFORMATION = 0x1000;
    const auto h_process = static_cast<Handle>(m.arg(0));
    const GuestAddr critical = m.arg_ptr(1);
    if (h_process != CURRENT_PROCESS_PSEUDO) {
        const HandleType type = m_handle_table != nullptr
            ? m_handle_table->get_type(h_process) : HandleType::Invalid;
        if (type != HandleType::Process) {
            set_last_error(error_codes::ERROR_INVALID_HANDLE);
            m.set_return(0u);
            return;
        }
        const u32 access = m_handle_table->get_access(h_process);
        if (access != HandleAccess::All &&
            (access & (PROCESS_QUERY_INFORMATION | PROCESS_QUERY_LIMITED_INFORMATION)) == 0) {
            set_last_error(error_codes::ERROR_ACCESS_DENIED);
            m.set_return(0u);
            return;
        }
    }
    // Windows faults on a bad Critical pointer; report it instead.
    if (m_memory.write_u32(critical, 0u).is_err()) {
        set_last_error(error_codes::ERROR_NOACCESS);
        m.set_return(0u);
        return;
    }
    m.set_return(1u);
}

void Kernel32ExtManager::impl_CreateProcessA(Marshaler& m) {
    // CreateProcessA has the same process, inheritance, startup-info and
    // PROCESS_INFORMATION contracts as CreateProcessW; only its string
    // arguments differ. Keep both paths on the same implementation so ANSI
    // launches do not silently lose inherited IPC handles or hThread.
    impl_CreateProcessCommon(
        m, 0, std::nullopt, /*with_token_w_layout=*/false,
        /*ansi_strings=*/true);
}

void Kernel32ExtManager::impl_WinExec(Marshaler& m) {
    // Learn WinExec and winexec_probe_matrix{32,64}.expected. Windows uses
    // CreateProcess-style progressive resolution, including extensionless
    // paths; a quoted name is one candidate, even with an unmatched quote.
    namespace wc = ::winexec_contract;
    const auto fail = [&](u32 error) {
        set_last_error(error);
        // WinExec's legacy result is not GetLastError. Errors outside the
        // documented small-code domain become the resource-failure return.
        m.set_return(error == wc::ERROR_BAD_EXE_FORMAT ? wc::ERROR_BAD_FORMAT :
            (error == wc::ERROR_FILE_NOT_FOUND || error == wc::ERROR_PATH_NOT_FOUND) ? error : 0u);
    };
    {
        if (m.arg_ptr(0) == 0) { fail(wc::ERROR_INVALID_PARAMETER); return; }
        auto input = m.read_ansi_string(m.arg_ptr(0), 0);
        if (input.is_err()) { fail(error_codes::ERROR_NOACCESS); return; }
        if (input.value().empty() || input.value().front() == ' ' || input.value().front() == '\t') {
            fail(wc::ERROR_INVALID_PARAMETER); return;
        }
        const auto* bytes = reinterpret_cast<const u8*>(input.value().data());
        auto conversion = codepage::multi_byte_to_wide(codepage::kCpAcp, 0,
            bytes, input.value().size(), nullptr, 0);
        if (!conversion.ok()) { fail(conversion.error); return; }
        std::vector<u16> wide(conversion.count);
        conversion = codepage::multi_byte_to_wide(codepage::kCpAcp, 0,
            bytes, input.value().size(), wide.data(), wide.size());
        if (!conversion.ok()) { fail(conversion.error); return; }
        std::string command = utf16_to_utf8(wide.data(), static_cast<int>(wide.size()));
        struct Candidate { std::string name; usize end; };
        std::vector<Candidate> candidates;
        const bool quoted = command.front() == '"';
        if (quoted) {
            const usize end = command.find('"', 1);
            candidates.push_back({command.substr(1, end == std::string::npos ? end : end - 1),
                                  end == std::string::npos ? command.size() : end + 1});
        } else {
            for (usize end = command.find_first_of(" \t"); end != std::string::npos;
                 end = command.find_first_of(" \t", end + 1)) {
                candidates.push_back({command.substr(0, end), end});
            }
            candidates.push_back({command, command.size()});
        }
        if (candidates.front().name.empty()) { fail(wc::ERROR_INVALID_PARAMETER); return; }

        std::vector<std::string> search;
        if (m_module_manager) search.push_back(createprocess_parent_dir(m_module_manager->main_module_path()));
        search.push_back(m_current_directory);
        search.emplace_back("C:\\Windows\\System32");
        search.emplace_back("C:\\Windows");
        if (m_environment_manager) {
            auto path = m_environment_manager->get_variable("PATH");
            if (path.is_ok()) {
                auto dirs = createprocess_split_path(path.value());
                search.insert(search.end(), dirs.begin(), dirs.end());
            }
        }
        std::string image, host;
        bool temporary = false;
        usize selected_end = 0;
        for (const auto& candidate : candidates) {
            std::string name = candidate.name;
            const usize slash = name.find_last_of("\\/");
            const usize base = slash == std::string::npos ? 0 : slash + 1;
            if (name.find('.', base) == std::string::npos) name += ".exe";
            const std::vector<std::string> dirs = createprocess_has_directory(name)
                || (name.size() > 1 && name[1] == ':') ? std::vector<std::string>{""} : search;
            for (const auto& directory : dirs) {
                const std::string path = capsule::make_absolute_win_path(
                    createprocess_join_dir(directory, name), m_current_directory);
                auto opened = m_vfs.open(path, capsule::AccessMode::Read,
                    capsule::ShareMode::Read, capsule::CreationDisposition::OpenExisting);
                if (opened.is_err()) {
                    // Search misses are not launch failures. An existing
                    // image denied by permissions/sharing must not become a
                    // fictitious FILE_NOT_FOUND result.
                    const auto error = opened.error();
                    if (error == capsule::VfsError::FileNotFound ||
                        error == capsule::VfsError::PathNotFound ||
                        error == capsule::VfsError::DriveNotMounted) continue;
                    fail(vfs_error_to_win32(error)); return;
                }
                (void)m_vfs.close(opened.value());
                auto resolved = resolve_guest_executable(m_vfs, path);
                if (resolved.is_err()) { fail(vfs_error_to_win32(resolved.error())); return; }
                image = path; host = resolved.value().first; temporary = resolved.value().second;
                selected_end = candidate.end;
                break;
            }
            if (!image.empty()) break;
        }
        if (image.empty()) { fail(wc::ERROR_FILE_NOT_FOUND); return; }
        // All temporary optical materializations are owned until the worker
        // has snapshotted them, including every failure before spawn.
        struct MaterializedImage {
            const std::string& path; bool temporary;
            ~MaterializedImage() { if (temporary) (void)::unlink(path.c_str()); }
        } cleanup{host, temporary};
        std::ifstream stream(host, std::ios::binary | std::ios::ate);
        if (!stream) { fail(wc::ERROR_ACCESS_DENIED); return; }
        const auto size = stream.tellg();
        if (size <= 0) { fail(wc::ERROR_EXE_MACHINE_TYPE_MISMATCH); return; }
        std::vector<u8> image_bytes(static_cast<usize>(size));
        stream.seekg(0); stream.read(reinterpret_cast<char*>(image_bytes.data()), size);
        if (!stream) { fail(wc::ERROR_ACCESS_DENIED); return; }
        auto parsed = pe::parse_pe(image_bytes);
        if (parsed.is_err()) {
            fail(parsed.error() == pe::ParseError::UnsupportedMachine
                ? wc::ERROR_BAD_EXE_FORMAT : wc::ERROR_EXE_MACHINE_TYPE_MISMATCH);
            return;
        }
        if (static_cast<u32>(parsed.value().subsystem) != wc::IMAGE_SUBSYSTEM_WINDOWS_GUI &&
            static_cast<u32>(parsed.value().subsystem) != wc::IMAGE_SUBSYSTEM_WINDOWS_CUI) {
            fail(wc::ERROR_BAD_EXE_FORMAT); return;
        }
        const bool elevated = m_elevation && m_elevation->is_elevated();
        if (!elevated && pe::requests_elevation(pe::pe_requested_execution_level(image_bytes, parsed.value()))) {
            fail(wc::ERROR_ELEVATION_REQUIRED); return;
        }
        if (!m_process_session || !m_security_stubs) { fail(wc::ERROR_NOT_ENOUGH_MEMORY); return; }
        if (const u32 error = check_file_execute_access(*m_security_stubs, m_vfs, image)) {
            fail(error); return;
        }
        GuestStartupInfo startup{};
        startup.flags = wc::STARTF_USESHOWWINDOW;
        startup.show_window = static_cast<u16>(m.arg32(1));
        std::vector<std::string> extra{"VITREO_STARTUP_INFO=" + encode_guest_startup_info(startup)};
        const bool wait_for_messages = m_module_manager &&
            m_module_manager->get_module_handle("user32.dll") != 0 &&
            static_cast<u32>(parsed.value().subsystem) == wc::IMAGE_SUBSYSTEM_WINDOWS_GUI;
        std::unique_ptr<ipc::StartupMessageEvent> ready;
        if (wait_for_messages) {
            ready = std::make_unique<ipc::StartupMessageEvent>();
            if (!ready->valid()) { fail(wc::ERROR_NOT_ENOUGH_MEMORY); return; }
            extra.push_back(ready->environment_entry());
        }
        if (!quoted && candidates.size() > 1 && selected_end > candidates.front().end) {
            command = "\"" + command.substr(0, selected_end) + "\"" + command.substr(selected_end);
        }
        const int child = launch_guest_worker(host, image, command, {}, {}, {}, {},
            elevated ? m_elevation->credential() : std::string_view{},
            std::move(extra), inherited_guest_environment());
        if (child < 0) {
            fail(m_child_process_restricted ? wc::ERROR_ACCESS_DENIED : wc::ERROR_NOT_ENOUGH_MEMORY);
            return;
        }
        if (ready) {
            const auto* process = ipc::find_tracked_process(child);
            (void)ready->wait(wc::observed_timeout_elapsed_ms, process ? &process->exited : nullptr);
        }
        set_last_error(wc::ERROR_SUCCESS);
        m.set_return(wc::success_return);
    }
}

void Kernel32ExtManager::impl_LoadModule(Marshaler& m) {
    // DWORD LoadModule(LPCSTR lpModuleName, LPVOID lpParameterBlock)
    //
    // The legacy 16-bit-era launcher. Windows implements it over CreateProcess
    // and returns a value > 31 on success, or a small error code (2/3/11).
    // lpParameterBlock is LOADPARMS32:
    //   +0 lpEnvAddress, +4 lpCmdLine, +8 lpCmdShow, +12 dwReserved
    // lpCmdLine points at a Pascal-style command tail: a length byte followed
    // by that many characters (no null terminator required).
    constexpr u64 LOAD_SUCCESS = 33; // any value > 31

    GuestAddr module_name_ptr = m.arg_ptr(0);
    GuestAddr parameter_block_ptr = m.arg_ptr(1);

    std::string module_name;
    if (module_name_ptr != 0) {
        auto r = m.read_ansi_string(module_name_ptr, 4096);
        if (r.is_ok()) module_name = r.value();
    }
    if (module_name.empty()) {
        VITREO_TRACE("[k32ext] LoadModule: empty module name\n");
        set_last_error(error_codes::ERROR_FILE_NOT_FOUND);
        m.set_return(error_codes::ERROR_FILE_NOT_FOUND);
        return;
    }

    std::string command_tail;
    if (parameter_block_ptr != 0) {
        const auto cmd_ptr = m.read_u32(parameter_block_ptr + 4);
        if (cmd_ptr.is_ok() && cmd_ptr.value() != 0) {
            const GuestAddr tail = cmd_ptr.value();
            const auto length = m.read_u8(tail);
            if (length.is_ok()) {
                for (u32 i = 0; i < length.value(); ++i) {
                    auto ch = m.read_u8(tail + 1 + i);
                    if (ch.is_err()) break;
                    command_tail.push_back(static_cast<char>(ch.value()));
                }
            }
        }
    }

    auto executable = resolve_guest_executable(m_vfs, module_name);
    if (executable.is_err()) {
        VITREO_TRACE("[k32ext] LoadModule: resolve failed for '%s'\n",
                     module_name.c_str());
        set_last_error(error_codes::ERROR_FILE_NOT_FOUND);
        m.set_return(error_codes::ERROR_FILE_NOT_FOUND);
        return;
    }

    const auto& [host_path, temporary] = executable.value();
    const bool current_elevated =
        m_elevation != nullptr && m_elevation->is_elevated();
    if (!current_elevated &&
        pe::requests_elevation(requested_execution_level(host_path))) {
        if (temporary) (void)::unlink(host_path.c_str());
        VITREO_TRACE(
            "[k32ext] LoadModule('%s') -> elevation required\n",
            module_name.c_str());
        set_last_error(error_codes::ERROR_ELEVATION_REQUIRED);
        m.set_return(error_codes::ERROR_ACCESS_DENIED);
        return;
    }
    const std::string command_line =
        command_tail.empty() ? module_name : module_name + " " + command_tail;
    // Learn LoadModule (LOADPARMS32.lpEnvAddress): NULL starts the new
    // process with the calling process's environment.
    std::vector<std::string> guest_environment;
    if (parameter_block_ptr == 0 ||
        m.read_u32(parameter_block_ptr).value_or(1) == 0) {
        guest_environment = inherited_guest_environment();
    }
    pid_t child_pid = static_cast<pid_t>(
        launch_guest_worker(
            host_path, module_name, command_line, {}, {}, {}, {},
            current_elevated ? m_elevation->credential()
                             : std::string_view{},
            {}, std::move(guest_environment)));
    if (temporary) {
        (void)::unlink(host_path.c_str());
    }
    if (child_pid < 0) {
        VITREO_TRACE("[k32ext] LoadModule('%s') -> launch failed\n",
                     module_name.c_str());
        set_last_error(error_codes::ERROR_ACCESS_DENIED);
        m.set_return(error_codes::ERROR_ACCESS_DENIED);
        return;
    }

    VITREO_TRACE("[k32ext] LoadModule('%s' tail='%s') -> %llu (pid=%d)\n",
                 module_name.c_str(), command_tail.c_str(),
                 static_cast<unsigned long long>(LOAD_SUCCESS),
                 static_cast<int>(child_pid));
    set_last_error(error_codes::ERROR_SUCCESS);
    m.set_return(LOAD_SUCCESS);
}

void Kernel32ExtManager::impl_GetProcessId(Marshaler& m) {
    // DWORD GetProcessId(HANDLE Process)
    //
    // Windows returns the identifier of the process the handle refers to, or 0
    // with LastError set on failure. The distinction between failure codes is
    // important: a 0 result paired with ERROR_INVALID_HANDLE is treated
    // as a handle-lifetime bug. A handle Vitreo genuinely tracks must
    // therefore resolve to its real pid.
    auto h_process = static_cast<Handle>(m.arg(0));

    // The GetCurrentProcess() pseudo-handle names this process. Report the same
    // identifier GetCurrentProcessId does so both agree.
    if (h_process == CURRENT_PROCESS_PSEUDO) {
        m.set_return(m_process_manager != nullptr
                         ? m_process_manager->get_current_process_id()
                         : ipc::guest_process_id());
        return;
    }

    // A real process handle reports the Windows client ID. process_pid()
    // stays the host pid because WaitForInputIdle finds the tracked process
    // object by it.
    if (m_handle_table != nullptr) {
        auto* process = m_handle_table->get_as<ipc::ProcessObject>(
            h_process, HandleType::Process);
        if (process != nullptr) {
            // Learn GetProcessId: the handle needs PROCESS_QUERY_INFORMATION or
            // PROCESS_QUERY_LIMITED_INFORMATION; a SYNCHRONIZE-only handle
            // returns 0 on Windows (open_suspended_child_probe).
            constexpr u32 kQuery = 0x0400u | 0x1000u;
            if (!(m_handle_table->get_access(h_process) & kQuery)) {
                set_last_error(error_codes::ERROR_ACCESS_DENIED);
                m.set_return(0);
                return;
            }
            const u32 id = ipc::windows_process_id(*process);
            if (id == 0) {
                set_last_error(error_codes::ERROR_INVALID_HANDLE);
                m.set_return(0);
                return;
            }
            m.set_return(id);
            return;
        }
    }

    // Anything else is not a process handle: NULL, a closed handle, or a handle
    // of another type. Windows fails these with ERROR_INVALID_HANDLE.
    VITREO_TRACE("[k32ext] GetProcessId(0x%x) -> 0 ERROR_INVALID_HANDLE "
                 "(not a tracked process handle)\n",
                 static_cast<unsigned>(h_process));
    set_last_error(error_codes::ERROR_INVALID_HANDLE);
    m.set_return(0u);
}

} // namespace vitreo::winapi::kernel32
