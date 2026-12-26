// SPDX-License-Identifier: LGPL-2.1-only

/// @file shell_execute.cpp
/// @brief shell32.dll ShellExecute: documents, URLs and programs, with the
/// environment-string expansion and host-path resolution it uses.

#include "shell_paths.hpp"
#include "vitreo/case_fold.hpp"
#include "winapi/system/shell32/shell_association.hpp"
#include "winapi/system/shell32/shell_paths_internal.hpp"
#include "winapi/common/elevation.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"
#include "winapi/kernel32/process/process.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/com/ole32/task_memory.hpp"
#include "capsule/registry/registry.hpp"
#include "capsule/vfs/vfs.hpp"
#include "capsule/vfs/host_filesystem.hpp"
#include "winapi/ui/comctl32/comctl32.hpp"
#include "windowing/cocoa/cocoa_bridge.hpp"
#include "core/memory/guest_memory.hpp"
#include <algorithm>
#include <cctype>
#include <cstring>
#include <sstream>
#include <cstdio>
#include <mutex>
#include <spawn.h>
#include <string>
#include <string_view>
#include <thread>
#include <vector>
#include <unistd.h>
#include <sys/wait.h>

extern char** environ;

namespace vitreo::winapi::inline shell32 {

/// Guest path -> host path for anything handed to NSWorkspace.
///
/// Returns empty when the path cannot be resolved, which callers must treat as
/// SE_ERR_FNF rather than pretending success -- an "Open Directory" button
/// that reports success and does nothing is strictly worse than one that
/// fails, because nothing upstream ever learns.
std::string ShellPathManager::host_path_for_shell(const std::string& guest_path) {
    if (guest_path.empty()) return {};
    // Already a host path (a POSIX absolute path): pass it through.
    if (guest_path[0] == '/') return guest_path;
    auto resolved = m_vfs.resolve_host_path(guest_path);
    if (resolved.is_ok() && !resolved.value().empty()) {
        return std::move(resolved.value());
    }
    return {};
}

namespace {

constexpr u64 kShellExecuteOk = 42;  // shell_assoc_probe: ret / hInstApp 42
constexpr u64 SE_ERR_FNF = 2, SE_ERR_PNF = 3, SE_ERR_ACCESSDENIED = 5,
              SE_ERR_OOM = 8, SE_ERR_NOASSOC = 31;
constexpr u32 kErrorBadFormat = 11;
constexpr u32 kErrorNoAssociation = 1155;
// A target with no class, or a class with no verbs: ShellExecute returns
// SE_ERR_ACCESSDENIED with this last error (shell_assoc_probe se_noscheme,
// see_doc_noassoc_noui; shell_paths_probe see_noassoc).
constexpr u32 kNoClassLastError = 0x80004021u;  // CO_E_NOT_SUPPORTED
// SEE_MASK_ASYNCOK hands the work to a background thread: TRUE, hInstApp 42,
// last error E_PENDING (shell_noassoc_probe seeW_*_asyncok*).
constexpr u32 kErrorPending = 0x8000000Au;

// The program Windows ships for an extension's association
// (tools/oracle_probe/gen_shell_inbox_associations.py).
struct InboxAssociation { const char* extension; const char* program; };
constexpr InboxAssociation kInboxAssociations[] = {
#include "shell_inbox_associations.inc"
};

const char* inbox_program(const std::string& extension) {
    const std::string lowered = ascii_to_lower(extension);
    for (const auto& entry : kInboxAssociations) {
        if (lowered == entry.extension) return entry.program;
    }
    return nullptr;
}

// Every failure reports the Win32 reason through the last error and the
// matching SE_ERR_* in hInstApp (shell_paths_probe see_missing*: gle=2,
// hInstApp=2 for a missing file or directory).
u64 fail(u32 win32_error, u64 se_err) {
    set_last_error(win32_error);
    return se_err;
}


bool ends_with(const std::string& lowered, std::string_view suffix) {
    return lowered.size() >= suffix.size() &&
           lowered.compare(lowered.size() - suffix.size(), suffix.size(), suffix) == 0;
}

std::string file_extension(const std::string& path) {
    const usize dot = path.rfind('.');
    const usize sep = path.find_last_of("\\/");
    if (dot == std::string::npos || (sep != std::string::npos && dot < sep)) return {};
    return path.substr(dot);
}

void warn_unimplemented_once(const std::string& what) {
    static std::mutex mutex;
    static std::vector<std::string> warned;
    std::lock_guard lock(mutex);
    if (std::find(warned.begin(), warned.end(), what) != warned.end()) return;
    warned.push_back(what);
    std::fprintf(stderr, "[vitreo] UNIMPLEMENTED shell32!ShellExecuteEx: %s\n", what.c_str());
}

} // namespace

u64 ShellPathManager::shell_execute(const std::string& operation,
                                    const std::string& file,
                                    const std::string& parameters,
                                    const std::string& directory,
                                    i32 show_cmd,
                                    u32* process_handle,
                                    const std::string& class_name,
                                    ShellExecuteUi ui) {
    VITREO_TRACE("[shell32] ShellExecuteW: op='%s' file='%s' params='%s' dir='%s' show=%d\n",
                 operation.c_str(), file.c_str(), parameters.c_str(),
                 directory.c_str(), show_cmd);
    std::fprintf(stderr,
                 "[vitreo] ShellExecute op='%s' file='%s' params='%s'\n",
                 operation.c_str(), file.c_str(), parameters.c_str());

    if (file.empty()) {
        return fail(error_codes::ERROR_FILE_NOT_FOUND, SE_ERR_FNF);
    }
    if (process_handle != nullptr) {
        *process_handle = 0;
    }
    const std::string op = ascii_to_lower(operation);

    if (const std::string scheme = shell_url_scheme(file); !scheme.empty()) {
        return shell_execute_url(scheme, op, file, parameters, directory, show_cmd,
                                 process_handle, class_name, ui);
    }

    // Explore/find mean "show me this folder", which is what Finder does when
    // handed a directory, so both map onto the same open.
    if (op == "explore" || op == "find") {
        return open_folder_on_host(file);
    }

    // SEE_MASK_CLASSNAME: lpClass names the file type instead of the
    // extension (".exe" or a ProgID such as "exefile").
    const std::string cls = ascii_to_lower(class_name);
    const std::string lowered = ascii_to_lower(file);
    const bool class_is_program =
        cls == ".exe" || cls == ".bat" || cls == ".cmd" || cls == ".com" ||
        cls == "exefile" || cls == "batfile" || cls == "cmdfile" || cls == "comfile";
    if (!cls.empty() ? class_is_program
                     : (ends_with(lowered, ".exe") || ends_with(lowered, ".bat") ||
                        ends_with(lowered, ".cmd") || ends_with(lowered, ".com"))) {
        return shell_execute_program(op, file, parameters, directory, show_cmd,
                                     process_handle);
    }
    return shell_execute_document(op, file, parameters, directory, show_cmd,
                                  process_handle, class_name, ui);
}

// A URL runs the verb command of HKCR\<scheme> (shell_assoc_probe se_url*).
// With no association, http, https and mailto open in the host's default
// handler as if a registered handler ran (owner policy for a capsule
// without a Windows browser or mail client); any other scheme fails.
u64 ShellPathManager::shell_execute_url(const std::string& scheme,
                                        const std::string& op,
                                        const std::string& file,
                                        const std::string& parameters,
                                        const std::string& directory,
                                        i32 show_cmd, u32* process_handle,
                                        const std::string& class_name,
                                        ShellExecuteUi ui) {
    const ShellAssociation association =
        class_name.empty() ? find_association(scheme, op, true)
                           : find_association(class_name, op, false);
    const bool host_scheme = scheme == "http" || scheme == "https" || scheme == "mailto";
    if (association.status == ShellAssociation::Status::NoAssociation &&
        class_name.empty() && host_scheme && (op.empty() || op == "open")) {
        const std::string url(trim_shell_url_suffix(file));
        const bool ok = m_host_url_opener ? m_host_url_opener(url) : m_bridge.shell_open(url);
        VITREO_TRACE("[shell32] ShellExecuteW: no capsule handler for '%s', host -> %s\n",
                     file.c_str(), ok ? "success" : "failed");
        return ok ? kShellExecuteOk : fail(error_codes::ERROR_FILE_NOT_FOUND, SE_ERR_FNF);
    }
    if (association.status == ShellAssociation::Status::NoAssociation) {
        return no_association(op, {}, "a '" + scheme + ":' URL", ui);
    }
    return run_association(association, canonical_shell_url(file), parameters,
                           directory, show_cmd, op == "runas", process_handle);
}

u64 ShellPathManager::shell_execute_program(const std::string& op,
                                            const std::string& file,
                                            const std::string& parameters,
                                            const std::string& directory,
                                            i32 show_cmd, u32* process_handle) {
    // The http association names the host's default browser. That exe is
    // not in the capsule; launching it runs the same host app.
    if ((op.empty() || op == "open") &&
        vitreo::windowing::launch_host_http_handler(file, parameters)) {
        return kShellExecuteOk;
    }
    // The exe class registers open (the default) and runas; any other
    // verb has no command (ERROR_NO_ASSOCIATION / SE_ERR_NOASSOC).
    if (!op.empty() && op != "open" && op != "runas") {
        return fail(kErrorNoAssociation, SE_ERR_NOASSOC);
    }
    if (m_vfs.resolve_host_path(file).is_err()) {
        auto info = m_vfs.stat(file);
        if (info.is_err() || capsule::has_attribute(
                info.value().attributes, capsule::FileAttributes::Directory)) {
            VITREO_TRACE("[shell32] ShellExecuteW: resolve_path failed for '%s'\n", file.c_str());
            return fail(error_codes::ERROR_FILE_NOT_FOUND, SE_ERR_FNF);
        }
        // The run pipeline can load a drive-qualified executable directly
        // from a non-host-backed filesystem such as a mounted ISO image.
    }
    return launch_executable(file, parameters, directory, show_cmd, op == "runas",
                             process_handle);
}

// A document runs the verb command of its class: lpClass, else its
// extension's ProgID (shell_assoc_probe se_doc*, see_class_*). A missing
// file is ERROR_FILE_NOT_FOUND before any class lookup (se_doc_missing).
// A folder opens on the host, as explore does.
u64 ShellPathManager::shell_execute_document(const std::string& op,
                                             const std::string& file,
                                             const std::string& parameters,
                                             const std::string& directory,
                                             i32 show_cmd, u32* process_handle,
                                             const std::string& class_name,
                                             ShellExecuteUi ui) {
    auto info = m_vfs.stat(file);
    if (info.is_err()) {
        VITREO_TRACE("[shell32] ShellExecuteW: '%s' not found\n", file.c_str());
        return fail(error_codes::ERROR_FILE_NOT_FOUND, SE_ERR_FNF);
    }
    if (capsule::has_attribute(info.value().attributes, capsule::FileAttributes::Directory)) {
        if (!op.empty() && op != "open") {
            warn_unimplemented_once("verb '" + op + "' on a folder");
            return fail(kErrorNoAssociation, SE_ERR_NOASSOC);
        }
        return open_folder_on_host(file);
    }
    const std::string cls = class_name.empty() ? file_extension(file) : class_name;
    const ShellAssociation association = find_association(cls, op, false);
    if (association.status == ShellAssociation::Status::NoAssociation) {
        // lpClass naming a ProgID that is not registered is a missing verb,
        // not a missing class (shell_noassoc_probe seeW_class_progid_noui);
        // an unregistered extension, as lpClass or the file's own, is the
        // no-class case (seeW_class_ext*, seeW_class_other_noui).
        if (!cls.empty() && cls[0] != '.') {
            bool registered = false;
            if (m_registry != nullptr) {
                const std::vector<u16> units = utf8_to_utf16(cls);
                auto key = m_registry->open_key(
                    capsule::HKEY_CLASSES_ROOT,
                    std::wstring(units.begin(), units.end()), false);
                registered = key.is_ok();
                if (registered) m_registry->close_key(key.value());
            }
            if (!registered) return fail(kErrorNoAssociation, SE_ERR_NOASSOC);
        }
        return no_association(op, cls,
                              cls.empty() ? std::string("a document with no extension")
                                          : "a '" + cls + "' document",
                              ui);
    }
    return run_association(association, file, parameters, directory, show_cmd,
                           op == "runas", process_handle);
}

// shell_noassoc_probe (interactive desktop session, x64 = x86): for a target
// whose type has no association,
//  - NULL, "", "open" and "openas" start the Open With picker
//    (OpenWith.exe "%1", also what AssocQueryString reports) and succeed
//    with 42, hProcess NULL, whatever SEE_MASK_FLAG_NO_UI / NOASYNC /
//    NOCLOSEPROCESS / INVOKEIDLIST say. Where the picker cannot run
//    (shell_noassoc_probe.noninteractive rows, an SSH session) the call
//    fails with SE_ERR_ACCESSDENIED and CO_E_NOT_SUPPORTED; Vitreo has no
//    picker and fails the same way;
//  - any other verb fails with SE_ERR_NOASSOC / ERROR_NO_ASSOCIATION;
//  - a failing ShellExecuteEx without SEE_MASK_FLAG_NO_UI first shows an
//    error box and reports ERROR_CANCELLED once it is dismissed;
//    ShellExecute never shows it. Vitreo has no box and reports the
//    SEE_MASK_FLAG_NO_UI values;
//  - SEE_MASK_ASYNCOK returns TRUE / 42 / E_PENDING in every case.
// An extension Windows itself associates (Notepad for .txt) never reaches
// the picker on Windows: the capsule lacks that in-box handler.
u64 ShellPathManager::no_association(const std::string& op, const std::string& extension,
                                     const std::string& what, ShellExecuteUi ui) {
    const bool picker = op.empty() || op == "open" || op == "openas";
    const char* program =
        extension.empty() || extension[0] != '.' ? nullptr : inbox_program(extension);
    if (program != nullptr) {
        warn_unimplemented_once("in-box handler for '" + ascii_to_lower(extension) +
                                "' documents is missing (Windows associates " +
                                program + ")");
    } else if (picker) {
        warn_unimplemented_once("Open With picker (OpenWith.exe) for " + what +
                                " with no association");
    }
    if (ui.error_ui && !picker) {
        // Windows shows the box (#32770 titled with the path) before it
        // fails, and reports ERROR_CANCELLED once it is dismissed. (The
        // picker verbs show it only where the picker cannot start.)
        warn_unimplemented_once("no-association error box for verb '" +
                                (op.empty() ? std::string("<default>") : op) + "' on " + what);
    }
    if (ui.async_ok) {
        set_last_error(kErrorPending);
        return kShellExecuteOk;
    }
    return picker ? fail(kNoClassLastError, SE_ERR_ACCESSDENIED)
                  : fail(kErrorNoAssociation, SE_ERR_NOASSOC);
}

u64 ShellPathManager::open_folder_on_host(const std::string& folder) {
    const std::string host = host_path_for_shell(folder);
    if (host.empty()) {
        VITREO_TRACE("[shell32] ShellExecuteW: folder '%s' -> no host path\n",
                     folder.c_str());
        return fail(error_codes::ERROR_FILE_NOT_FOUND, SE_ERR_FNF);
    }
    const bool ok = m_bridge.shell_open(host);
    VITREO_TRACE("[shell32] ShellExecuteW: folder '%s' -> host '%s' %s\n",
                 folder.c_str(), host.c_str(), ok ? "ok" : "FAILED");
    return ok ? kShellExecuteOk : fail(error_codes::ERROR_FILE_NOT_FOUND, SE_ERR_FNF);
}

u64 ShellPathManager::run_association(const ShellAssociation& association,
                                      const std::string& target,
                                      const std::string& parameters,
                                      const std::string& directory,
                                      i32 show_cmd, bool request_elevation,
                                      u32* process_handle) {
    switch (association.status) {
    case ShellAssociation::Status::Found:
        break;
    case ShellAssociation::Status::NoAssociation:
        VITREO_TRACE("[shell32] ShellExecuteW: '%s' has no association\n", target.c_str());
        return fail(kNoClassLastError, SE_ERR_ACCESSDENIED);
    case ShellAssociation::Status::NoVerb:
        return fail(kErrorNoAssociation, SE_ERR_NOASSOC);
    case ShellAssociation::Status::Unsupported:
        warn_unimplemented_once("DelegateExecute verb (COM IExecuteCommand handler)");
        return fail(kErrorNoAssociation, SE_ERR_NOASSOC);
    }

    std::vector<std::string> arguments;
    if (!parameters.empty()) {
        const std::vector<u16> units = utf8_to_utf16("x " + parameters);
        std::vector<std::u16string> split;
        command_line_to_argv(std::u16string(units.begin(), units.end()), u"", split);
        for (usize i = 1; i < split.size(); ++i) {
            arguments.push_back(utf16_to_utf8(reinterpret_cast<const u16*>(split[i].data()),
                                              static_cast<int>(split[i].size())));
        }
    }
    std::string command_line;
    char placeholder = 0;
    if (!substitute_association_command(association.command, target, parameters,
                                        arguments, command_line, placeholder)) {
        warn_unimplemented_once(std::string("command placeholder '%") + placeholder + "'");
        return fail(kErrorNoAssociation, SE_ERR_NOASSOC);
    }
    std::string program, rest;
    split_association_command(command_line, program, rest);
    if (program.empty()) {
        return fail(kErrorNoAssociation, SE_ERR_NOASSOC);
    }
    VITREO_TRACE("[shell32] ShellExecuteW: '%s' -> program '%s' args '%s'\n",
                 target.c_str(), program.c_str(), rest.c_str());
    return launch_executable(program, rest, directory, show_cmd, request_elevation,
                             process_handle);
}

u64 ShellPathManager::launch_executable(const std::string& path,
                                        const std::string& parameters,
                                        const std::string& directory,
                                        i32 show_cmd, bool request_elevation,
                                        u32* process_handle) {
    if (!m_executable_launcher) {
        VITREO_TRACE("[shell32] ShellExecuteW: no executable launcher for '%s'\n",
                     path.c_str());
        return fail(error_codes::ERROR_ACCESS_DENIED, SE_ERR_ACCESSDENIED);
    }
    u32 launched_process = 0;
    u32 launch_error = error_codes::ERROR_ACCESS_DENIED;
    if (!m_executable_launcher(path, parameters, directory, show_cmd, request_elevation,
                               launched_process, launch_error)) {
        std::fprintf(stderr,
                     "[vitreo] ShellExecute launch failed file='%s' runas=%d error=%u\n",
                     path.c_str(), request_elevation ? 1 : 0, launch_error);
        // hInstApp mirrors the reason (SE_ERR_* equal the Win32 codes
        // for file/path not found; a cancelled or refused elevation is
        // SE_ERR_ACCESSDENIED).
        u64 se = SE_ERR_ACCESSDENIED;
        if (launch_error == error_codes::ERROR_FILE_NOT_FOUND) se = SE_ERR_FNF;
        else if (launch_error == error_codes::ERROR_PATH_NOT_FOUND) se = SE_ERR_PNF;
        else if (launch_error == error_codes::ERROR_NOT_ENOUGH_MEMORY) se = SE_ERR_OOM;
        else if (launch_error == kErrorBadFormat) se = kErrorBadFormat;
        return fail(launch_error, se);
    }
    if (process_handle != nullptr) {
        *process_handle = launched_process;
    }
    std::fprintf(stderr, "[vitreo] ShellExecute launched '%s' hProc=0x%x\n",
                 path.c_str(), launched_process);
    // A run handler leaves the last error 0 (shell_assoc_probe se_url /
    // see_url, shell_html_probe seW_null / seeW_null_noui: gle=0 after
    // SetLastError(0xDEAD)).
    set_last_error(error_codes::ERROR_SUCCESS);
    return kShellExecuteOk;
}

std::string ShellPathManager::expand_environment(const std::string& text) const {
    std::string out;
    usize i = 0;
    while (i < text.size()) {
        const usize open = text.find('%', i);
        if (open == std::string::npos) { out += text.substr(i); break; }
        const usize close = text.find('%', open + 1);
        if (close == std::string::npos) { out += text.substr(i); break; }
        out += text.substr(i, open - i);
        const std::string name = text.substr(open + 1, close - open - 1);
        std::optional<std::string> value;
        if (!name.empty() && m_environment_lookup) value = m_environment_lookup(name);
        if (value) {
            out += *value;
            i = close + 1;
        } else {
            out += '%';          // not a variable: keep it and rescan from
            i = open + 1;        // the second '%'
        }
    }
    return out;
}

} // namespace vitreo::winapi::shell32
