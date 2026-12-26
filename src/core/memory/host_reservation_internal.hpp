// SPDX-License-Identifier: LGPL-2.1-only

/// @file host_reservation_internal.hpp
/// @brief Helpers shared by the GuestMemory host-reservation translation units
/// (linear_reservation.cpp, identity_mapping.cpp, reserved_holes.cpp).

#pragma once

#include <vitreo/common.hpp>

#include <algorithm>
#include <utility>
#include <vector>
#include <unistd.h>

namespace vitreo {

// Host page size (16 KiB on Apple Silicon). Linear commit/protect operate at
// this granularity, so sub-page guest protections are coarsened to the host
// page -- over-permissive, which is safe for apps that don't rely on their own
// pages faulting (Vitreo models no guard pages). See the doc's 16 KiB caveat.
inline usize host_page_size() {
    static const usize s = static_cast<usize>(::getpagesize());
    return s;
}

/// Inserts [lo, hi] into a sorted hole list, merging every hole it touches.
inline void insert_reserved_hole(std::vector<std::pair<GuestAddr, GuestAddr>>& holes,
                                 GuestAddr lo, GuestAddr hi) {
    if (hi <= lo) return;
    auto it = holes.begin();
    while (it != holes.end() && it->second < lo) ++it;
    while (it != holes.end() && it->first <= hi) {
        lo = std::min(lo, it->first);
        hi = std::max(hi, it->second);
        it = holes.erase(it);
    }
    holes.insert(it, {lo, hi});
}

} // namespace vitreo
