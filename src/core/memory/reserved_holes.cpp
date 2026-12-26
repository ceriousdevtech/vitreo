// SPDX-License-Identifier: LGPL-2.1-only

/// @file reserved_holes.cpp
/// @brief GuestMemory: reserved holes, the address ranges allocations must avoid.

#include "guest_memory.hpp"
#include "mem_watch.hpp"
#include "early_low_reservation.hpp"
#include "write_watch_traps.hpp"
#include "host_reservation_internal.hpp"

#include <vitreo/common.hpp>

#include <algorithm>
#include <cstring>
#include <limits>
#include <unordered_map>
#include <vector>
#include <sys/mman.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <mach/vm_region.h>
#include <mach/vm_statistics.h>
#include <mach-o/loader.h>
#include <crt_externs.h>
#include <cstdio>
#include <cstdlib>
#include <cerrno>
#include <unistd.h>

namespace vitreo {

void GuestMemory::add_reserved_hole(GuestAddr lo, GuestAddr hi) {
    if (hi <= lo) return;
    std::unique_lock lk(m_regions_mutex);
    insert_reserved_hole(m_reserved_holes, lo, hi);
}

bool GuestMemory::overlaps_reserved_hole(GuestAddr addr,
                                         usize size) const noexcept {
    if (size == 0) return false;
    const GuestAddr end = addr + size;
    for (const auto& [lo, hi] : m_reserved_holes) {
        if (lo >= end) break;          // sorted: nothing further can overlap
        if (addr < hi) return true;
    }
    return false;
}

GuestAddr GuestMemory::next_address_clear_of_holes(GuestAddr addr,
                                                   usize size) const noexcept {
    if (size == 0) return addr;
    // Holes are sorted and coalesced, so one forward pass suffices: each time
    // the candidate collides, it can only move to that hole's end.
    for (const auto& [lo, hi] : m_reserved_holes) {
        if (lo >= addr + size) break;
        if (addr < hi && lo < addr + size) addr = hi;
    }
    return addr;
}

std::vector<std::pair<GuestAddr, GuestAddr>>
GuestMemory::reserved_holes() const {
    std::shared_lock lk(m_regions_mutex);
    return m_reserved_holes;
}

} // namespace vitreo
