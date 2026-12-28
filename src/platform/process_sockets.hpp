// SPDX-License-Identifier: LGPL-2.1-only
/// @file process_sockets.hpp
/// @brief Whether a process takes part in a network.

#pragma once

#include <vitreo/types.hpp>

#include <libproc.h>
#include <sys/proc_info.h>
#include <sys/socket.h>
#include <sys/types.h>

#include <vector>

namespace vitreo::platform {

/// Whether @p process has an IPv4 or IPv6 socket open: it listens, or it talks
/// to somebody. True when the host does not say.
[[nodiscard]] inline bool has_network_socket(pid_t process) {
    // Room for files opened between the two calls; the second one fills what
    // fits.
    constexpr usize kSpare = 32;
    const int size = ::proc_pidinfo(process, PROC_PIDLISTFDS, 0, nullptr, 0);
    if (size <= 0) return true;
    std::vector<proc_fdinfo> files(static_cast<usize>(size) / sizeof(proc_fdinfo) + kSpare);
    const int filled = ::proc_pidinfo(process, PROC_PIDLISTFDS, 0, files.data(),
                                      static_cast<int>(files.size() * sizeof(proc_fdinfo)));
    if (filled <= 0) return true;
    files.resize(static_cast<usize>(filled) / sizeof(proc_fdinfo));
    for (const proc_fdinfo& file : files) {
        if (file.proc_fdtype != PROX_FDTYPE_SOCKET) continue;
        socket_fdinfo socket{};
        if (::proc_pidfdinfo(process, file.proc_fd, PROC_PIDFDSOCKETINFO, &socket,
                             static_cast<int>(sizeof(socket))) != static_cast<int>(sizeof(socket))) {
            continue; // closed meanwhile
        }
        if (socket.psi.soi_family == AF_INET || socket.psi.soi_family == AF_INET6) return true;
    }
    return false;
}

} // namespace vitreo::platform
