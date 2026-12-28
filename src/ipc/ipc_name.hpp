// SPDX-License-Identifier: LGPL-2.1-only
/// @file ipc_name.hpp
/// @brief Map a Windows kernel-object name to a host resource name.
///
/// Windows IPC names (GUIDs, "Global\\...") routinely exceed POSIX limits
/// (shm_open/sem_open names are ~31 chars incl. leading '/'; AF_UNIX sun_path
/// is 104). We therefore HASH the (namespace-stripped) name into a short,
/// deterministic host name so that two Vitreo host processes derive the same
/// host name from the SAME Windows name. Header-only (no link deps).

#pragma once

#include <vitreo/case_fold.hpp>
#include <vitreo/hash.hpp>

#include <cctype>
#include <cstdlib>
#include <cstdint>
#include <cstdio>
#include <string>
#include <unistd.h>

namespace vitreo::ipc {

/// FNV-1a 64-bit hash from the historical truncated basis: these values name
/// host resources shared across processes, so the basis must not change.
[[nodiscard]] inline std::uint64_t fnv1a64(const std::string& s) noexcept {
    return vitreo::fnv1a64(s, kFnv1a64TruncatedBasis);
}

/// Scope all host IPC resources to one capsule. `execute_pe` sets this to the
/// canonical capsule root before any guest-visible IPC object is created, and
/// ProcessSession children inherit it. The per-user fallback keeps standalone
/// IPC unit tests isolated from other macOS users.
[[nodiscard]] inline std::string ipc_scope_key() {
    if (const char* scope = std::getenv("VITREO_IPC_SCOPE");
        scope != nullptr && scope[0] != '\0') {
        return scope;
    }
    return "uid:" + std::to_string(static_cast<unsigned>(::getuid()));
}

[[nodiscard]] inline std::string scoped_ipc_name(
    const std::string& win_name) {
    std::string scoped = ipc_scope_key();
    scoped.push_back('\x1f');
    scoped += win_name;
    return scoped;
}

/// Strip a leading Windows object-namespace prefix: "Global\\", "Local\\",
/// "Session\\N\\". Comparison is case-insensitive. Returns the bare name.
[[nodiscard]] inline std::string strip_ns_prefix(const std::string& name) {
    auto bs = name.find('\\');
    if (bs == std::string::npos) return name;
    std::string head;
    for (std::size_t i = 0; i < bs; ++i) {
        head += static_cast<char>(std::tolower(static_cast<unsigned char>(name[i])));
    }
    if (head == "global" || head == "local") {
        return name.substr(bs + 1);
    }
    if (head == "session") {
        auto bs2 = name.find('\\', bs + 1);
        if (bs2 != std::string::npos) return name.substr(bs2 + 1);
    }
    return name;
}

/// Deterministic POSIX shm/sem name for a Windows object name.
/// "/vtm" + 16 hex = 20 chars (< 31-char macOS limit). Includes the leading
/// '/' required by shm_open/sem_open.
[[nodiscard]] inline std::string posix_shm_name(const std::string& win_name) {
    std::uint64_t h =
        fnv1a64(scoped_ipc_name(strip_ns_prefix(win_name)));
    char buf[32];
    std::snprintf(buf, sizeof(buf), "/vtm%016llx",
                  static_cast<unsigned long long>(h));
    return std::string(buf);
}

/// A name with the case of its letters folded as the object manager and the
/// pipe file system compare names (RtlUpcaseUnicodeChar). Only good as a key:
/// folded characters outside ASCII come out as two raw bytes.
[[nodiscard]] inline std::string case_folded_key(const std::string& utf8) {
    std::string out;
    out.reserve(utf8.size());
    const auto at = [&utf8](std::size_t i) { return static_cast<unsigned char>(utf8[i]); };
    for (std::size_t i = 0; i < utf8.size();) {
        const unsigned char lead = at(i);
        unsigned unit = 0;
        std::size_t length = 1;
        if (lead >= 0xC2 && lead < 0xE0 && i + 1 < utf8.size()) {
            unit = (lead & 0x1Fu) << 6 | (at(i + 1) & 0x3Fu);
            length = 2;
        } else if (lead >= 0xE0 && lead < 0xF0 && i + 2 < utf8.size()) {
            unit = (lead & 0x0Fu) << 12 | (at(i + 1) & 0x3Fu) << 6 | (at(i + 2) & 0x3Fu);
            length = 3;
        }
        if (length == 1) {
            // ASCII, or a byte of a character outside the BMP (no case pairs there).
            out.push_back(static_cast<char>(ascii_upper(utf8[i])));
        } else {
            const auto folded = static_cast<unsigned>(rtl_upcase(static_cast<char16_t>(unit)));
            out.push_back(static_cast<char>(folded & 0xFF));
            out.push_back(static_cast<char>(folded >> 8));
        }
        i += length;
    }
    return out;
}

/// Deterministic AF_UNIX socket path for a Windows pipe name ("\\.\pipe\X").
/// Both server and client pass the same full name, so hashing the whole string
/// agrees; names that differ in case alone are one pipe. Kept short to stay
/// under the 104-byte sun_path limit; per-uid.
[[nodiscard]] inline std::string posix_pipe_path(const std::string& win_name) {
    // Win32's extended prefix and device prefix address the same pipe.
    // Canonicalize before hashing so either spelling reaches one listener
    // and its metadata, without changing the capsule scope.
    std::string canonical = win_name;
    if (canonical.size() >= 4 && canonical.compare(0, 4, "\\\\?\\") == 0) {
        canonical[2] = '.';
    }
    std::uint64_t h = fnv1a64(scoped_ipc_name(case_folded_key(canonical)));
    char buf[64];
    std::snprintf(buf, sizeof(buf), "/tmp/vtmp%u_%016llx",
                  static_cast<unsigned>(::getuid()),
                  static_cast<unsigned long long>(h));
    return std::string(buf);
}

} // namespace vitreo::ipc
