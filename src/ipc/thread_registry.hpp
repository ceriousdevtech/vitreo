// SPDX-License-Identifier: LGPL-2.1-only

/// @file thread_registry.hpp
/// @brief The capsule's thread list: which thread IDs each guest process has.
///
/// A Tool Help thread snapshot (TH32CS_SNAPTHREAD) lists every thread in the
/// system, whatever process ID the caller passed (Learn:
/// CreateToolhelp32Snapshot), and a program that looks for another process's
/// window walks that process's threads with EnumThreadWindows. Each Vitreo
/// guest process knows only its own threads, so every process publishes its
/// live thread IDs here and a snapshot reads the peers' lists.
#pragma once

#include "vitreo/types.hpp"

#include <vector>

namespace vitreo::ipc {

/// Replace this process's published list of live guest thread IDs. No-op
/// outside a capsule scope (VITREO_IPC_SCOPE unset).
void thread_registry_publish(const std::vector<u32>& live_thread_ids);

struct PeerThread {
    /// Windows client ID of the owning process.
    u32 process_id{0};
    u32 thread_id{0};
};

/// The live threads of every other live guest process in the capsule. A peer
/// that has published no list yet contributes its primary thread.
[[nodiscard]] std::vector<PeerThread> thread_registry_peers();

}  // namespace vitreo::ipc
