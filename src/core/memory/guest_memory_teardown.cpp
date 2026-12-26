// SPDX-License-Identifier: LGPL-2.1-only

/// @file guest_memory_teardown.cpp
/// @brief GuestMemory: teardown hooks and the destructor that runs them.

#include "guest_memory.hpp"
#include "mem_watch.hpp"
#include "early_low_reservation.hpp"
#include "write_watch_traps.hpp"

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

namespace {
std::atomic<GuestMemory::TeardownHook> g_teardown_hook{nullptr};
std::atomic<GuestMemory::TeardownHook> g_extra_teardown_hooks[4]{};
}  // namespace

void GuestMemory::set_teardown_hook(TeardownHook hook) noexcept {
    g_teardown_hook.store(hook, std::memory_order_release);
}

bool GuestMemory::add_teardown_hook(TeardownHook hook) noexcept {
    for (auto& slot : g_extra_teardown_hooks) {
        TeardownHook expected = nullptr;
        if (slot.load(std::memory_order_acquire) == hook) return true;
        if (slot.compare_exchange_strong(expected, hook,
                                         std::memory_order_acq_rel)) {
            return true;
        }
        if (expected == hook) return true;
    }
    return false;
}

GuestMemory::~GuestMemory() {
    // First, before any page bookkeeping is torn down: a registrant may
    // still release code-page retains into this object.
    if (const TeardownHook hook =
            g_teardown_hook.load(std::memory_order_acquire)) {
        hook(this);
    }
    for (auto& slot : g_extra_teardown_hooks) {
        if (const TeardownHook hook = slot.load(std::memory_order_acquire)) {
            hook(this);
        }
    }
    // The JIT view first: it aliases the reservation's pages and is sized by
    // m_linear_size.
    linear_jit_view_teardown();
    // Borrowed regions (owns()==false) never munmap; the reservation owns the
    // whole address window, so releasing it here frees everything at once.
    if (m_linear_base != nullptr) {
        munmap(m_linear_base, m_linear_size);  // core and extension
        m_linear_base = nullptr;
        m_linear_size = 0;
        m_linear_pow2_size = 0;
        m_linear_materialized.clear();
        for (usize i = 0; i < kMaxLinearHoles; ++i) {
            m_linear_hole_hi[i].store(0, std::memory_order_relaxed);
            m_linear_hole_lo[i].store(0, std::memory_order_relaxed);
        }
        m_linear_hole_slots.store(0, std::memory_order_release);
    }
    if (m_linear_check_map != nullptr) {
        // Before the munmap: a registration arriving after this point must not
        // reach a publisher whose map is gone.
        write_watch::clear_page_publisher(this);
        // The length the allocation used; m_linear_check_count is the number
        // of REAL page entries and would under-free the padded form by a page.
        munmap(m_linear_check_map, m_linear_check_map_bytes);
        m_linear_check_map = nullptr;
        m_linear_check_map_bytes = 0;
        m_linear_check_map_at_va_limit = false;
        if (m_linear_subpage_map != nullptr) {
            munmap(m_linear_subpage_map, m_linear_subpage_map_bytes);
            m_linear_subpage_map = nullptr;
            m_linear_subpage_map_bytes = 0;
        }
        m_linear_check_count = 0;
    }
}

} // namespace vitreo
