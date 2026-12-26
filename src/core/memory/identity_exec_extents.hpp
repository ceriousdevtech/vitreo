// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

#include <vitreo/types.hpp>
#include <atomic>

namespace vitreo::memory {

/// Process-wide invalidation for native executable extent snapshots. Writers
/// publish before changing permissions under the exclusive region lock.
inline std::atomic<u64> identity_exec_extents_epoch{1};

} // namespace vitreo::memory
