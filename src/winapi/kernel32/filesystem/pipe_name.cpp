// SPDX-License-Identifier: LGPL-2.1-only

/// @file pipe_name.cpp
/// @brief Win32 spellings of a pipe name. See pipe_name.hpp.

#include "winapi/kernel32/filesystem/pipe_name.hpp"

#include "capsule/vfs/win32_full_path.hpp"
#include "platform/host_computer_name.hpp"
#include "vitreo/case_fold.hpp"
#include "winapi/kernel32/filesystem/file_path_internal.hpp"
#include "winapi/system/ntdll/error/error.hpp"

#include <algorithm>
#include <cctype>

namespace vitreo::winapi::inline kernel32 {
namespace {

constexpr std::string_view kPipes = "\\\\.\\pipe\\";
/// MAX_PATH with its terminator: the longest path outside "\\?\".
constexpr usize kMaxPath = 260;
constexpr u32 kErrorBadNetName = 67;

bool slash(char c) { return c == '\\' || c == '/'; }

std::string backslashed(std::string_view text) {
    std::string out(text);
    std::ranges::replace(out, '/', '\\');
    return out;
}

/// Drops @p head from the front of @p text; false (and no change) without it.
bool take(std::string_view& text, std::string_view head) {
    if (text.size() < head.size() || !ascii_iequals(text.substr(0, head.size()), head)) {
        return false;
    }
    text.remove_prefix(head.size());
    return true;
}

/// What follows the pipe device in a path behind "\\.\" or "\\?\". Empty when
/// the path names the device or its root; nullopt when it is not the device.
std::optional<std::string_view> behind_pipe_device(std::string_view rest) {
    while (take(rest, "Global\\")) {}
    std::string_view name = rest;
    if (take(name, "GLOBALROOT\\Device\\NamedPipe")) {
        if (name.empty()) return name;
        if (take(name, "\\")) return name;
        return std::nullopt;
    }
    if (ascii_iequals(rest, "pipe")) return std::string_view{};
    if (take(rest, "pipe\\")) return rest;
    return std::nullopt;
}

/// "\\server\share\rest" of a UNC path, separators already '\'.
struct Unc {
    std::string_view server, share, rest;
    bool has_rest{false};   ///< a separator follows the share
};

std::optional<Unc> split_unc(std::string_view path) {
    if (!take(path, "\\\\")) return std::nullopt;
    Unc out;
    const usize server_end = path.find('\\');
    if (server_end == std::string_view::npos || server_end == 0) return std::nullopt;
    out.server = path.substr(0, server_end);
    path.remove_prefix(server_end + 1);
    const usize share_end = path.find('\\');
    out.share = path.substr(0, share_end);
    out.has_rest = share_end != std::string_view::npos;
    if (out.has_rest) out.rest = path.substr(share_end + 1);
    return out;
}

/// This machine, by a name its own redirector answers to.
bool is_this_machine(std::string_view server) {
    if (ascii_iequals(server, "localhost") || server == "127.0.0.1") return true;
    const auto names = platform::host_computer_name();
    return ascii_iequals(server, names.netbios) || ascii_iequals(server, names.dns_host);
}

/// The first component behind "\\.\" is a device other than the pipe file
/// system, which takes no request to create a pipe.
bool is_other_device(std::string_view rest) {
    const std::string first = ascii_to_lower(rest.substr(0, rest.find('\\')));
    if (first.size() == 2 && first[1] == ':') return true;
    for (const char* name : {"nul", "con", "aux", "prn", "conin$", "conout$", "mailslot"}) {
        if (first == name) return true;
    }
    return physical_drive_number(first).has_value();
}

}  // namespace

std::optional<std::string> canonical_device_path(std::string_view path) {
    if (path.starts_with("\\\\?\\")) return std::string(path);
    if (path.starts_with("\\??\\")) return "\\\\?\\" + std::string(path.substr(4));
    if (path.size() < 4 || !slash(path[0]) || !slash(path[1]) ||
        (path[2] != '.' && path[2] != '?') || !slash(path[3])) {
        return std::nullopt;
    }
    auto full = capsule::win32_full_path(path, "C:\\");
    if (!full) return std::nullopt;
    return std::move(full->path);
}

std::optional<std::string> pipe_path(std::string_view path, std::string* network) {
    if (const auto device = canonical_device_path(path)) {
        const std::string_view rest = std::string_view(*device).substr(4);
        if (const auto name = behind_pipe_device(rest)) {
            if (name->empty()) return std::nullopt;
            return std::string(kPipes) + std::string(*name);
        }
        std::string_view unc = rest;
        if (!device->starts_with("\\\\?\\") || !take(unc, "UNC\\")) return std::nullopt;
        // "." names no server there (pipe_name_forms_probe server_dot_unc).
        if (unc.starts_with(".\\") || unc.starts_with("?\\")) return std::nullopt;
        return pipe_path("\\\\" + std::string(unc), network);
    }
    if (path.size() < 2 || !slash(path[0]) || !slash(path[1])) return std::nullopt;
    const auto full = capsule::win32_full_path(path, "C:\\");
    if (!full) return std::nullopt;
    const auto unc = split_unc(full->path);
    if (!unc || !ascii_iequals(unc->share, "pipe") || unc->rest.empty() ||
        !is_this_machine(unc->server)) {
        return std::nullopt;
    }
    if (network != nullptr) *network = full->path;
    return std::string(kPipes) + std::string(unc->rest);
}

bool is_pipe_of_another_machine(std::string_view path) {
    if (path.size() < 3 || !slash(path[0]) || !slash(path[1]) || canonical_device_path(path)) {
        return false;
    }
    const auto full = capsule::win32_full_path(path, "C:\\");
    if (!full) return false;
    const auto unc = split_unc(full->path);
    return unc && ascii_iequals(unc->share, "pipe") && !is_this_machine(unc->server);
}

std::optional<std::string> new_pipe_path(std::string_view path, u32& error) {
    auto fail = [&error](u32 code) {
        error = code;
        return std::optional<std::string>{};
    };
    if (path.empty()) return fail(error_codes::ERROR_PATH_NOT_FOUND);
    const bool literal = path.starts_with("\\\\?\\") || path.starts_with("\\??\\");
    std::string full;
    if (const auto device = canonical_device_path(path)) {
        if (!literal && device->size() >= kMaxPath) {
            return fail(error_codes::ERROR_PATH_NOT_FOUND);
        }
        std::string_view rest = std::string_view(*device).substr(4);
        if (const auto name = behind_pipe_device(rest)) {
            if (name->empty()) return fail(error_codes::ERROR_INVALID_NAME);
            return std::string(kPipes) + std::string(*name);
        }
        // ".." took the pipe device away too ("\\.\pipe\..").
        if (rest.empty()) return fail(error_codes::ERROR_INVALID_NAME);
        if (!literal || !take(rest, "UNC\\")) {
            if (is_other_device(rest)) return fail(error_codes::ERROR_INVALID_NAME);
            return fail(rest.find('\\') == std::string_view::npos
                            ? error_codes::ERROR_FILE_NOT_FOUND
                            : error_codes::ERROR_PATH_NOT_FOUND);
        }
        full = "\\\\" + std::string(rest);
    } else if (path.size() > 2 && slash(path[0]) && slash(path[1])) {
        full = backslashed(path);
    } else {
        return fail(error_codes::ERROR_INVALID_NAME);
    }
    // A network path: the redirector makes no pipes, on this machine or another.
    const auto unc = split_unc(full);
    if (!unc) return fail(error_codes::ERROR_BAD_PATHNAME);
    if (!is_this_machine(unc->server)) return fail(error_codes::ERROR_BAD_NETPATH);
    return fail(ascii_iequals(unc->share, "pipe") ? error_codes::ERROR_INVALID_NAME
                                                  : kErrorBadNetName);
}

std::optional<std::string> waited_pipe_path(std::string_view path, u32& error) {
    const std::string text = backslashed(path);
    const auto unc = split_unc(text);
    if (!unc || unc->server == "?" || !ascii_iequals(unc->share, "pipe") || !unc->has_rest) {
        error = error_codes::ERROR_BAD_PATHNAME;
        return std::nullopt;
    }
    if (unc->server != "." && !is_this_machine(unc->server)) {
        error = error_codes::ERROR_BAD_NETPATH;
        return std::nullopt;
    }
    std::string_view name = unc->rest;
    (void)take(name, "\\");
    if (name.empty()) {
        error = error_codes::ERROR_INVALID_PARAMETER;
        return std::nullopt;
    }
    return std::string(kPipes) + std::string(name);
}

} // namespace vitreo::winapi::kernel32
