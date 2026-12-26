// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file locally_unique_id.hpp
/// @brief The process's one LUID allocator.

#include <vitreo/common.hpp>

#include <atomic>

namespace vitreo::winapi {

/// The next LUID, as AllocateLocallyUniqueId returns it: unique for this
/// boot (Learn), so one counter serves every DLL that allocates them.
/// d3d10core's D3DKMTOpenAdapterFromHdc takes its LUID from the same
/// allocator on Windows (d3dkmt_core_query_probe: the LUID is the one after
/// the previous AllocateLocallyUniqueId and before the next).
[[nodiscard]] inline u64 allocate_locally_unique_id() noexcept {
    static std::atomic<u64> next{0x10000};
    return next.fetch_add(1, std::memory_order_relaxed);
}

} // namespace vitreo::winapi
