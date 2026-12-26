// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
// DLL registry part: notepad.exe and vitreo_open.exe, the system programs
// that hand Windows' in-box document types to the host's apps.
//
// Windows ships a handler for .txt (Notepad), local web documents (the
// default browser), images (Paint / Photos) and Internet shortcuts
// (ieframe.dll OpenURL); installers open READMEs and release notes with
// ShellExecute and expect them to open. The capsule registry names these
// programs under Windows' own classes (Registry::seed_inbox_document_classes:
// txtfilelegacy, Applications\notepad.exe, htmlfile, ..., InternetShortcut),
// so CreateProcess("notepad.exe file"), ShellExecute, FindExecutable and the
// registry agree; the program itself hands the file to the Mac:
//   notepad.exe [/A|/W] <file>      the host's default text editor
//   notepad.exe /p|/pt ...          printing: fails loudly (exit 1)
//   vitreo_open.exe /browser <file> the host's default browser (the app https
//                                   links open with: one choice for both)
//   vitreo_open.exe /url <file.url> the shortcut's URL= with its host app
//   vitreo_open.exe /print <file>   printing: fails loudly (exit 1)
//   vitreo_open.exe <file>          the host's default app for the file
// A file with no host path (a mounted image) fails loudly (exit 1).
// The process ends once LaunchServices has the document (exit 0), so a
// SEE_MASK_NOCLOSEPROCESS caller's hProcess is this program's process, which
// exits at once; the host app is not a guest process.

#include "dll_registry_internal.hpp"

#include "capsule/vfs/vfs.hpp"
#include "capsule/vfs/win_path.hpp"
#include "vitreo/case_fold.hpp"
#include "windowing/cocoa/cocoa_bridge.hpp"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>

namespace vitreo::cli {

namespace {

/// The command line after the program name (CommandLineToArgvW's first
/// token: quoted, or up to the first blank), leading blanks removed.
std::string after_program(std::string_view line) {
    usize i = 0;
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
    if (i < line.size() && line[i] == '"') {
        const usize close = line.find('"', i + 1);
        i = close == std::string_view::npos ? line.size() : close + 1;
    } else {
        while (i < line.size() && line[i] != ' ' && line[i] != '\t') ++i;
    }
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
    return std::string(line.substr(i));
}

std::string trim(std::string s) {
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) s.pop_back();
    usize b = 0;
    while (b < s.size() && (s[b] == ' ' || s[b] == '\t')) ++b;
    return s.substr(b);
}

std::string unquote(std::string s) {
    s = trim(std::move(s));
    if (s.size() >= 2 && s.front() == '"' && s.back() == '"') s = s.substr(1, s.size() - 2);
    return s;
}

/// The host file of guest path @p path (relative to the process's current
/// directory); empty with a logged reason when there is none.
std::string host_file(RuntimeContext& ctx, const char* program, const std::string& path) {
    const std::string absolute = capsule::make_absolute_win_path(path, ctx.k32_ext_mgr.current_directory());
    if (absolute.empty()) {
        std::fprintf(stderr, "[vitreo] %s: '%s' is not a file path\n", program, path.c_str());
        return {};
    }
    auto host = ctx.vfs.resolve_host_path(absolute);
    std::error_code ec;
    // A file the guest sees whose bytes are not a host file (a mounted
    // image, a generated system file) has no host path to hand over.
    const bool guest_only = (host.is_err() || host.value().empty() ||
                             !std::filesystem::exists(host.value(), ec)) &&
                            ctx.vfs.stat(absolute).is_ok();
    if (host.is_err() || host.value().empty() || guest_only) {
        if (guest_only || host.is_err()) {
            std::fprintf(stderr,
                         "[vitreo] UNIMPLEMENTED %s: '%s' has no host file (a mounted image or generated "
                         "file); the host app cannot open it\n",
                         program, absolute.c_str());
        }
        return {};
    }
    return host.value();
}

bool open_with(const char* program, const std::string& guest, const std::string& host,
               windowing::HostDocumentApp app) {
    std::string app_name;
    const bool ok = windowing::host_open_document(host, app, app_name);
    std::fprintf(stderr, "[vitreo] %s: '%s' -> host %s: %s\n", program, guest.c_str(), app_name.c_str(),
                 ok ? "opened" : "FAILED");
    return ok;
}

u32 run_notepad(RuntimeContext& ctx, const std::string& command_line) {
    std::string rest = after_program(command_line);
    // Notepad's switches come first: /A and /W choose how the file is read
    // (the host editor detects the encoding itself), /P and /PT print.
    for (;;) {
        rest = trim(rest);
        if (rest.size() < 2 || rest[0] != '/') break;
        usize end = 1;
        while (end < rest.size() && rest[end] != ' ' && rest[end] != '\t') ++end;
        const std::string sw = rest.substr(0, end);
        if (ascii_iequals(sw, "/P") || ascii_iequals(sw, "/PT")) {
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED notepad.exe: printing (%s %s); Vitreo has no print path\n",
                         sw.c_str(), trim(rest.substr(end)).c_str());
            return 1;
        }
        if (!ascii_iequals(sw, "/A") && !ascii_iequals(sw, "/W")) break;  // a path that starts with '/'
        rest = rest.substr(end);
    }
    // The rest of the line is one file name, quoted or not (Notepad takes
    // spaces in it; Applications\notepad.exe's command is "NOTEPAD.EXE %1").
    const std::string path = unquote(rest);
    if (path.empty()) {
        std::string app_name;
        const bool ok = windowing::host_open_document({}, windowing::HostDocumentApp::TextEditor, app_name);
        std::fprintf(stderr, "[vitreo] notepad.exe: host %s %s\n", app_name.c_str(), ok ? "opened" : "FAILED");
        return ok ? 0 : 1;
    }
    std::string host = host_file(ctx, "notepad.exe", path);
    if (host.empty()) return 1;
    std::error_code ec;
    if (!std::filesystem::exists(host, ec)) {
        // Notepad tries the name with ".txt" when it has no extension.
        const usize slash = path.find_last_of("\\/");
        const usize dot = path.find_last_of('.');
        if (dot == std::string::npos || (slash != std::string::npos && dot < slash)) {
            const std::string with_txt = host_file(ctx, "notepad.exe", path + ".txt");
            if (!with_txt.empty() && std::filesystem::exists(with_txt, ec)) host = with_txt;
        }
    }
    if (!std::filesystem::exists(host, ec)) {
        std::fprintf(stderr,
                     "[vitreo] UNIMPLEMENTED notepad.exe: '%s' does not exist (Notepad offers to create it)\n",
                     path.c_str());
        return 1;
    }
    return open_with("notepad.exe", path, host, windowing::HostDocumentApp::TextEditor) ? 0 : 1;
}

/// URL= of an Internet shortcut's [InternetShortcut] section.
std::string shortcut_url(const std::string& host) {
    std::ifstream in(host);
    bool section = false;
    for (std::string line; std::getline(in, line);) {
        line = trim(line);
        if (!line.empty() && line[0] == '[') {
            section = ascii_iequals(line, "[InternetShortcut]");
            continue;
        }
        if (section && line.size() > 4 && ascii_iequals(std::string_view(line).substr(0, 4), "URL=")) {
            return trim(line.substr(4));
        }
    }
    return {};
}

u32 run_vitreo_open(RuntimeContext& ctx, const std::string& command_line) {
    std::string rest = trim(after_program(command_line));
    std::string mode;
    if (!rest.empty() && rest[0] == '/') {
        usize end = 1;
        while (end < rest.size() && rest[end] != ' ' && rest[end] != '\t') ++end;
        mode = rest.substr(0, end);
        rest = rest.substr(end);
    }
    const std::string path = unquote(rest);
    if (ascii_iequals(mode, "/print")) {
        std::fprintf(stderr, "[vitreo] UNIMPLEMENTED vitreo_open.exe: printing '%s'; Vitreo has no print path\n",
                     path.c_str());
        return 1;
    }
    if (path.empty()) {
        std::fprintf(stderr, "[vitreo] vitreo_open.exe: no document named\n");
        return 1;
    }
    const std::string host = host_file(ctx, "vitreo_open.exe", path);
    if (host.empty()) return 1;
    std::error_code ec;
    if (!std::filesystem::exists(host, ec)) {
        std::fprintf(stderr, "[vitreo] vitreo_open.exe: '%s' does not exist\n", path.c_str());
        return 1;
    }
    if (ascii_iequals(mode, "/url")) {
        // ieframe.dll's OpenURL: the shortcut's URL, opened as ShellExecute
        // opens a URL (its scheme's host app; https: the default browser).
        const std::string url = shortcut_url(host);
        if (url.empty()) {
            std::fprintf(stderr, "[vitreo] vitreo_open.exe: '%s' has no [InternetShortcut] URL=\n", path.c_str());
            return 1;
        }
        const bool ok = windowing::host_open_url(url);
        std::fprintf(stderr, "[vitreo] vitreo_open.exe: '%s' -> %s: %s\n", path.c_str(), url.c_str(),
                     ok ? "opened" : "FAILED");
        return ok ? 0 : 1;
    }
    if (!mode.empty() && !ascii_iequals(mode, "/browser")) {
        std::fprintf(stderr, "[vitreo] vitreo_open.exe: unknown switch '%s'\n", mode.c_str());
        return 1;
    }
    return open_with("vitreo_open.exe", path, host,
                     mode.empty() ? windowing::HostDocumentApp::Default : windowing::HostDocumentApp::Browser)
               ? 0
               : 1;
}

}  // namespace

u32 run_host_document_program(RuntimeContext& ctx, std::string_view image) {
    const std::string command_line = ctx.env_mgr.get_command_line_w_utf8();
    if (ascii_iequals(image, "notepad.exe")) return run_notepad(ctx, command_line);
    return run_vitreo_open(ctx, command_line);
}

}  // namespace vitreo::cli
