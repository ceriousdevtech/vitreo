// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file compat_capture.hpp
/// @brief One-run captures for compatibility bring-up: the files a process
///        opens and the bytes that travel over a named pipe.
///
/// Off unless VITREO_CAPTURE_DIR names a directory. Then, in processes whose
/// host name matches VITREO_CAPTURE_PROCESS (all when unset):
///  * VITREO_CAPTURE_OPENS: one line per CreateFile/NtCreateFile/NtOpenFile
///    with the path, access, share, disposition, options, the result and its
///    error, and the caller as module+rva, in <name>.<pid>.opens.log;
///  * VITREO_CAPTURE_PIPE=<text>[,<text>...]: every read and write on a pipe
///    whose name contains one of the texts (case-insensitive), as hex plus
///    printable text (the first `pipe_bytes` bytes, default 256; 0 = all),
///    in <name>.<pid>.pipe.log. The same log gets one line per pipe API call
///    on such a pipe, failed or short ones included (create/open with their
///    flags, connect, mode changes, reads and writes with bytes requested and
///    transferred and the OVERLAPPED state, GetOverlappedResult, cancels,
///    closes), the overlapped stages of its requests, and the waits on its
///    handles, its OVERLAPPED events and its completion port (an `enter` line
///    before a blocking call, the result after).
/// Each record is flushed when written, so a process that dies keeps its log.
///
/// Every setting can also come from a capture file, so that every process in a
/// capsule captures no matter which environment its parent handed it (a launch
/// request can be served by a launcher already running, and launchers build
/// their children's environment blocks): VITREO_CAPTURE_CONFIG=<file>, else
/// <capsule>/vitreo-capture.conf. One `key = value` per line, `#` comments;
/// keys dir, opens, pipe, process, apis, apis_hash, cpuid. An environment
/// variable that is set wins over the file.
///
/// The process filter matches the host process name (the app bundle name,
/// e.g. "My App") OR the guest image name ("app.exe").

#include <vitreo/common.hpp>

#include <functional>
#include <string>
#include <string_view>

namespace vitreo::winapi::inline ntdll::capture {

/// Load the capture file of @p capsule_root and remember the guest image
/// name for the process filter and the log names. Called once by the runtime
/// before the image loads; without it only the environment is consulted.
void configure(std::string_view capsule_root, std::string_view guest_image_name);

/// Replace the guest image name once the Windows path is known (a spawned
/// child first loads a "vitreo_launch_*.exe" snapshot). Re-evaluates the
/// process filter; call before the first capture record.
void set_guest_image_name(std::string_view guest_image_name);

/// Parse capture-file text into the settings (exposed for tests).
void configure_from_text(std::string_view text, std::string_view guest_image_name);

/// One setting by key (see above): environment first, then the capture file.
/// Empty when neither has it.
[[nodiscard]] std::string setting(std::string_view key);

/// Diagnostic guest command-line append from the capture file: when
/// `cmdline_append_match` is a substring of @p cmdline, returns @p cmdline with
/// " " + `cmdline_append`; otherwise @p cmdline unchanged. Lets a capture pass
/// switches (e.g. a browser engine's logging) to CreateProcess children whose
/// parent builds their command line and environment.
[[nodiscard]] std::string apply_cmdline_append(std::string cmdline);

/// The capture directory when this process captures, else empty.
[[nodiscard]] const std::string& directory();

/// Whether a process named @p host_name running @p guest_image matches the
/// comma-separated @p filter (case-insensitive substrings; empty = all).
[[nodiscard]] bool process_matches(std::string_view filter, std::string_view host_name,
                                   std::string_view guest_image);

/// Append one already formatted line (time and tid are prefixed) to
/// <dir>/<name>.<pid>.<kind>.log. No-op when this process does not capture.
void write_line(const char* kind, std::string_view line);

/// Files to follow (setting `files`: comma list of path substrings). An open
/// whose path matches remembers the handle; reads, writes, size and time
/// queries on it are recorded by the API capture (lengths and hashes only)
/// until it is closed.
[[nodiscard]] bool file_watch_matches(std::string_view path);
void watch_handle(u64 handle, std::string_view path);
[[nodiscard]] bool watched_handle(u64 handle, std::string* path = nullptr);
void unwatch_handle(u64 handle);

/// Forget the cached settings (tests only).
void reset_for_tests();

[[nodiscard]] bool opens_enabled();
[[nodiscard]] bool pipe_enabled(std::string_view pipe_name);

void record_open(const char* api, std::string_view path, u32 access, u32 share,
                 u32 disposition, u32 options, u64 result, u32 error,
                 u64 caller);

void record_pipe(const char* direction, std::string_view pipe_name,
                 u32 handle, const u8* data, usize len);

/// Whether any pipe is captured in this process (cheap after the first call).
[[nodiscard]] bool pipe_capture_on();

/// Append one already formatted line to the pipe log (no name check: the
/// caller decided the line belongs to a captured pipe).
void record_pipe_event(std::string_view line);

/// Objects tied to a captured pipe, keyed by their value in this process:
/// pipe handles, OVERLAPPED hEvents, OVERLAPPED addresses and completion
/// ports. @p label names the pipe ("h:\\.\pipe\x", "ev:...").
void note_pipe_object(u64 key, std::string_view label);
[[nodiscard]] bool pipe_object(u64 key, std::string* label = nullptr);
void forget_pipe_object(u64 key);

/// The first @p len bytes to dump for a pipe transfer of @p len (exposed for tests).
[[nodiscard]] usize pipe_dump_limit(usize len);

/// Names a guest code address ("app.exe+0x1234"); installed by the runtime,
/// which owns the module list. Empty string: unnamed.
void set_symbolizer(std::function<std::string(u64)> fn);

} // namespace vitreo::winapi::ntdll::capture
