// SPDX-License-Identifier: LGPL-2.1-only
/// @file ipc_gate.hpp
/// @brief Master gate for cross-process IPC behavior.
///
/// Shared memory, named sync objects, and named pipes are part of the normal
/// Windows process contract and are enabled by default. VITREO_IPC=0 remains a
/// diagnostic escape hatch for isolating IPC behavior. Real ProcessSession
/// child handles and read-only capsule process discovery remain available even
/// when that override is active: CreateProcess must always return the real
/// child identity and a handle that becomes signaled only when that child exits.

#pragma once

#include <fcntl.h>
#include <algorithm>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <pthread.h>
#include <unistd.h>

#include "core/base/runtime_shared_switches.hpp"

namespace vitreo::ipc {

/// True unless env VITREO_IPC is exactly "0". Read once and cached.
[[nodiscard]] inline bool ipc_enabled() noexcept {
    return switches::runtime_shared::ipc.enabled();
}

/// True only when IPC diagnostics are explicitly requested. IPC itself is a
/// normal runtime facility and must not imply synchronous stderr writes on
/// every operation.
[[nodiscard]] inline bool ipc_logging_enabled() noexcept {
    // Marker file as well as the env var: a guest launched by a store client
    // is several re-execs removed from the shell and does not reliably inherit
    // the environment, so an env-only switch is silently off in exactly the
    // processes whose IPC is in question -- and no output then reads as "no IPC
    // happened". touch /tmp/vitreo-ipc-trace to enable.
    return switches::runtime_shared::ipc_trace.enabled();
}

/// Where ipc_log writes. stderr is unreachable for a launcher-spawned guest,
/// so the marker-file mode writes a per-pid file beside the marker.
[[nodiscard]] inline int ipc_log_fd() noexcept {
    static const int fd = [] {
        if (!switches::runtime_shared::ipc_trace_marker.present()) return 2;
        char path[128];
        std::snprintf(path, sizeof(path), "/tmp/vitreo-ipc-%d.log",
                      static_cast<int>(::getpid()));
        const int opened = ::open(path, O_WRONLY | O_CREAT | O_APPEND, 0644);
        return opened >= 0 ? opened : 2;
    }();
    return fd;
}

/// Lightweight opt-in diagnostic for cross-process IPC operations.
/// No-op unless VITREO_IPC_TRACE is set to a value other than "0".
__attribute__((format(printf, 1, 2)))
inline void ipc_log(const char* fmt, ...) {
    if (!ipc_logging_enabled()) return;

    // One write per line: a guest process tree shares this stderr, so a
    // separate write for the prefix, the body, and the newline lets other
    // processes interleave inside a single log line.
    // Wall-clock milliseconds and the host thread: lines from the processes on
    // either end of a pipe live in separate per-pid files, and only a shared
    // clock lines a request up with its reply.
    timespec now{};
    ::clock_gettime(CLOCK_REALTIME, &now);
    std::uint64_t host_tid = 0;
    (void)::pthread_threadid_np(nullptr, &host_tid);
    char line[1024];
    const int prefix = std::snprintf(
        line, sizeof(line), "[ipc pid=%d t=%lld.%03ld tid=%llu] ",
        static_cast<int>(::getpid()), static_cast<long long>(now.tv_sec),
        now.tv_nsec / 1000000L, static_cast<unsigned long long>(host_tid));
    if (prefix < 0) return;

    std::va_list ap;
    va_start(ap, fmt);
    const int body = std::vsnprintf(
        line + prefix, sizeof(line) - static_cast<std::size_t>(prefix) - 1,
        fmt, ap);
    va_end(ap);
    if (body < 0) return;

    std::size_t total = static_cast<std::size_t>(prefix) +
                        std::min<std::size_t>(static_cast<std::size_t>(body),
                                              sizeof(line) -
                                                  static_cast<std::size_t>(
                                                      prefix) - 1);
    line[total++] = '\n';
    // One write() so a line stays intact when the whole process tree shares
    // this destination.
    (void)::write(ipc_log_fd(), line, total);
}

} // namespace vitreo::ipc
