// SPDX-License-Identifier: LGPL-2.1-only

/// @file identity_mapping.cpp
/// @brief GuestMemory: identity mapping below 4 GiB (guest address == host address).
///
/// Host occupancy capture, reserving the identity space, and preparing,
/// restoring and protecting identity spans.

#include "guest_memory.hpp"
#include "identity_exec_extents.hpp"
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

bool GuestMemory::enable_identity_mapping() {
    std::unique_lock lk(m_regions_mutex);
    if (m_linear_base != nullptr) return false;   // linear reservation active
    if (m_linear_identity)        return false;   // already enabled
    if (!regions_.empty())        return false;   // must precede any mapping

    // No reservation mmap here. Under identity mapping the guest address IS
    // the host address, so there is nothing to reserve *relative to* -- the
    // ranges must already have been claimed from the host process before
    // anything else could take them. That claim is a startup concern (and a
    // link-time one), not something
    // GuestMemory can retrofit.
    m_linear_identity = true;
    memory::identity_exec_extents_epoch.fetch_add(1, std::memory_order_release);
    m_linear_size = 0;   // unbounded: bounded by the reserved holes instead
    return true;
}

namespace {

/// vmsize of the main executable's __PAGEZERO segment.
///
/// This CANNOT be discovered with mach_vm_region: __PAGEZERO is not a VM map
/// entry at all -- the kernel raises the task map's minimum offset above it, so
/// the region walk skips straight past and reports the whole range as free.
/// Measured on both backends: on a default-linked binary the first region
/// mach_vm_region returns is already above 4 GiB, yet every address below it
/// returns KERN_INVALID_ADDRESS. Believing the walk would hand the guest 4 GiB
/// of address space that can never be mapped. The Mach-O header is the
/// authority.
u64 main_image_pagezero_size() {
    const auto* mh = _NSGetMachExecuteHeader();
    if (mh == nullptr || mh->magic != MH_MAGIC_64) return 0;

    const auto* header = reinterpret_cast<const mach_header_64*>(mh);
    const auto* lc = reinterpret_cast<const load_command*>(header + 1);
    for (u32 i = 0; i < header->ncmds; ++i) {
        if (lc->cmdsize == 0) break;   // malformed: would not advance
        if (lc->cmd == LC_SEGMENT_64) {
            const auto* seg = reinterpret_cast<const segment_command_64*>(lc);
            if (std::strncmp(seg->segname, SEG_PAGEZERO,
                             sizeof(seg->segname)) == 0) {
                return seg->vmsize;
            }
        }
        lc = reinterpret_cast<const load_command*>(
            reinterpret_cast<const u8*>(lc) + lc->cmdsize);
    }
    return 0;
}

} // namespace

usize GuestMemory::capture_host_occupancy_below_4gb() {
    constexpr mach_vm_address_t k4GiB = 0x1'0000'0000ull;
    {
        std::shared_lock lk(m_regions_mutex);
        // Only meaningful under identity mapping, and only truthful while the
        // address space is still pristine -- mach_vm_region cannot tell a host
        // occupant from a guest region we mapped ourselves.
        if (!m_linear_identity || !regions_.empty()) return 0;
    }

    usize recorded = 0;

    if (const u64 pagezero = main_image_pagezero_size(); pagezero != 0) {
        add_reserved_hole(0, static_cast<GuestAddr>(
                                 std::min<u64>(pagezero, k4GiB)));
        ++recorded;
    }

    mach_vm_address_t addr = 0;
    while (addr < k4GiB) {
        mach_vm_size_t size = 0;
        vm_region_basic_info_data_64_t info{};
        mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t object = MACH_PORT_NULL;

        // mach_vm_region reports the first mapping at OR AFTER *addr, so the
        // gaps between mappings are exactly the free ranges and never need to
        // be probed individually.
        kern_return_t kr = mach_vm_region(
            mach_task_self(), &addr, &size, VM_REGION_BASIC_INFO_64,
            reinterpret_cast<vm_region_info_t>(&info), &count, &object);
        if (kr != KERN_SUCCESS) break;   // KERN_INVALID_ADDRESS = nothing left
        if (size == 0) break;            // defensive: would not advance
        if (addr >= k4GiB) break;

        const mach_vm_address_t end = std::min(addr + size, k4GiB);
        add_reserved_hole(static_cast<GuestAddr>(addr),
                          static_cast<GuestAddr>(end));
        ++recorded;
        addr += size;
    }
    return recorded;
}

usize GuestMemory::reserve_identity_space_below_4gb() {
    constexpr mach_vm_address_t k4GiB = 0x1'0000'0000ull;
    {
        std::shared_lock lk(m_regions_mutex);
        if (!m_linear_identity || !regions_.empty()) return 0;
    }

    // The gaps between the reserved holes are exactly the ranges the host does
    // not own, so they are what the guest may claim.
    std::vector<std::pair<GuestAddr, GuestAddr>> gaps;
    {
        std::shared_lock lk(m_regions_mutex);
        GuestAddr cursor = 0;
        for (const auto& [lo, hi] : m_reserved_holes) {
            if (lo >= k4GiB) break;
            if (lo > cursor) gaps.emplace_back(cursor, lo);
            cursor = std::max(cursor, hi);
        }
        if (cursor < k4GiB) gaps.emplace_back(cursor, k4GiB);
    }

    usize reserved = 0;
    for (const auto& [lo, hi] : gaps) {
        mach_vm_address_t addr = lo;
        const mach_vm_size_t size = hi - lo;

        // mach_vm_allocate with VM_FLAGS_FIXED fails with KERN_NO_SPACE when
        // the range is occupied. mmap(MAP_FIXED) would instead UNMAP whatever
        // is there -- on a range list assembled from a VM-map walk that could
        // silently destroy dyld or the main thread stack. macOS has no
        // MAP_FIXED_NOREPLACE, so this is the only non-destructive claim.
        const int flags = VM_FLAGS_FIXED |
            VM_MAKE_TAG(static_cast<int>(memory::kGuestIdentityVmTag));
        kern_return_t kr = mach_vm_allocate(mach_task_self(), &addr, size,
                                            flags);
        if (kr != KERN_SUCCESS || addr != lo) {
            if (kr == KERN_SUCCESS) {
                (void)mach_vm_deallocate(mach_task_self(), addr, size);
            }
            std::fprintf(stderr,
                         "[identity] could not claim guest range "
                         "0x%llx-0x%llx (kr=%d); reserving it against the "
                         "guest\n",
                         static_cast<unsigned long long>(lo),
                         static_cast<unsigned long long>(hi),
                         static_cast<int>(kr));
            add_reserved_hole(lo, hi);
            continue;
        }

        // Reserved, not committed: the guest's own map_region() decides what
        // becomes accessible, exactly as under the linear reservation.
        (void)mprotect(reinterpret_cast<void*>(static_cast<uintptr_t>(lo)),
                       static_cast<usize>(size), PROT_NONE);
        reserved += static_cast<usize>(size);
    }
    return reserved;
}

static bool is_host_owned_vm_tag(unsigned tag) noexcept {
    // Tiny/small/nano zones, their guard pages, and VM_MEMORY_GUARD are never
    // ours. VM_MEMORY_MALLOC (1) is the kernel default for mach_vm_allocate
    // and for anonymous mmap -- tests and the untagged fallback reservation
    // still use it, so it is allowed when the pages are PROT_NONE.
    switch (tag) {
        case VM_MEMORY_MALLOC_SMALL:
        case VM_MEMORY_MALLOC_LARGE:
        case VM_MEMORY_MALLOC_HUGE:
        case VM_MEMORY_MALLOC_TINY:
        case VM_MEMORY_REALLOC:
        case VM_MEMORY_MALLOC_LARGE_REUSABLE:
        case VM_MEMORY_MALLOC_LARGE_REUSED:
        case VM_MEMORY_MALLOC_NANO:
        case VM_MEMORY_GUARD:
            return true;
        default:
            return false;
    }
}

static bool is_legacy_identity_tag(unsigned tag) noexcept {
    return tag == 0 || tag == VM_MEMORY_MALLOC;
}

struct IdentityVmRegion {
    mach_vm_address_t addr = 0;
    mach_vm_size_t size = 0;
    unsigned tag = 0;
    vm_prot_t protection = VM_PROT_NONE;
};

static bool query_identity_region(mach_vm_address_t page, IdentityVmRegion* out) {
    natural_t depth = 0;
    for (int n = 0; n < 16; ++n) {
        mach_vm_address_t q = page;
        mach_vm_size_t sz = 0;
        vm_region_submap_info_data_64_t info{};
        mach_msg_type_number_t count = VM_REGION_SUBMAP_INFO_COUNT_64;
        natural_t d = depth;
        kern_return_t kr = mach_vm_region_recurse(
            mach_task_self(), &q, &sz, &d,
            reinterpret_cast<vm_region_recurse_info_t>(&info), &count);
        if (kr != KERN_SUCCESS || sz == 0) return false;
        if (info.is_submap) {
            depth = d + 1;
            continue;
        }
        out->addr = q;
        out->size = sz;
        out->tag = static_cast<unsigned>(info.user_tag);
        out->protection = info.protection;
        return true;
    }
    return false;
}

static void log_identity_prepare_fail(const char* why, GuestAddr guest_addr,
                                      usize size, uintptr_t at,
                                      kern_return_t kr) {
    IdentityVmRegion region{};
    const bool have = query_identity_region(at, &region);
    std::fprintf(stderr,
                 "[memory] identity prepare failed (%s) guest=0x%llx size=0x%zx "
                 "at=0x%lx kr=%d errno=%d tag=%u prot=%x mapped=0x%llx-0x%llx\n",
                 why,
                 static_cast<unsigned long long>(guest_addr), size,
                 static_cast<unsigned long>(at), static_cast<int>(kr), errno,
                 have ? region.tag : 0u,
                 have ? static_cast<unsigned>(region.protection) : 0u,
                 have ? static_cast<unsigned long long>(region.addr) : 0ull,
                 have ? static_cast<unsigned long long>(region.addr + region.size)
                      : 0ull);
}

static int identity_mmap_prot(MemoryProtection prot) noexcept {
    // Unlike to_mmap_prot(), identity must honour Execute even on writable
    // pages: natively executed guest code lives at these addresses.
    const auto bits = static_cast<u8>(prot);
    int host_prot = PROT_NONE;
    if (bits & static_cast<u8>(MemoryProtection::Read))    host_prot |= PROT_READ;
    if (bits & static_cast<u8>(MemoryProtection::Write))   host_prot |= PROT_WRITE;
    if (bits & static_cast<u8>(MemoryProtection::Execute)) host_prot |= PROT_EXEC;
    return host_prot;
}

bool GuestMemory::identity_prepare_span(GuestAddr guest_addr, usize size,
                                        MemoryProtection prot,
                                        bool existing_guest_region) {
    if (!m_linear_identity || size == 0) return true;
    if (overlaps_reserved_hole(guest_addr, size)) return false;

    const usize hp = host_page_size();
    uintptr_t lo = static_cast<uintptr_t>(guest_addr) & ~(hp - 1);
    uintptr_t hi = (static_cast<uintptr_t>(guest_addr) + size + hp - 1)
                   & ~(hp - 1);
    const vm_prot_t host_prot =
        static_cast<vm_prot_t>(identity_mmap_prot(prot));

    // A commit, protection change or decommit inside a region the guest
    // already owns (every caller resolved it in the region table and checked
    // containment) needs no ownership walk: the span was claimed or verified
    // when the region was mapped, and allocated guest pages cannot turn into
    // host pages while the region exists. The walk is one
    // mach_vm_region_recurse per VM entry, linear in the size of the whole
    // VM map, and it would dominate: 1.67 s of the 2.03 s that a browser
    // engine's renderer process spends in VirtualAlloc at startup.
    // vm_map_protect validates the entire range before changing anything, so
    // when the kernel refuses (a hole, or a page whose max protection forbids
    // the request) nothing was applied and the verifying walk below repairs
    // the span.
    if (existing_guest_region &&
        mach_vm_protect(mach_task_self(), lo, hi - lo, FALSE, host_prot) ==
            KERN_SUCCESS) {
        return true;
    }

    const auto refuse_foreign = [&](const IdentityVmRegion& region) -> bool {
        const unsigned tag = region.tag;
        if (tag == memory::kGuestIdentityVmTag) return false;
        if (is_host_owned_vm_tag(tag)) return true;
        // New reservations may adopt leftover PROT_NONE anonymous pages
        // (test mmaps, untagged fallback claims). Anything else is host.
        if (!existing_guest_region &&
            (region.protection != VM_PROT_NONE ||
             !is_legacy_identity_tag(tag))) {
            return true;
        }
        return false;
    };

    auto claim_gap = [&](uintptr_t gap_lo, uintptr_t gap_hi) -> bool {
        if (gap_lo >= gap_hi) return true;
        mach_vm_address_t addr = gap_lo;
        const mach_vm_size_t bytes = gap_hi - gap_lo;
        const int flags = VM_FLAGS_FIXED |
            VM_MAKE_TAG(static_cast<int>(memory::kGuestIdentityVmTag));
        kern_return_t kr = mach_vm_allocate(mach_task_self(), &addr, bytes,
                                            flags);
        if (kr == KERN_SUCCESS && addr == gap_lo) {
            (void)mach_vm_protect(mach_task_self(), gap_lo, bytes, FALSE,
                                  VM_PROT_NONE);
            return true;
        }
        if (kr == KERN_SUCCESS) {
            (void)mach_vm_deallocate(mach_task_self(), addr, bytes);
        }
        // Walk thought this was a gap, but the kernel already has a mapping.
        // Accept it only when every page is ours (or an allowed leftover).
        uintptr_t covered = gap_lo;
        while (covered < gap_hi) {
            IdentityVmRegion region{};
            if (!query_identity_region(covered, &region) ||
                region.addr > covered) {
                log_identity_prepare_fail("claim-gap", guest_addr, size,
                                          covered, kr);
                return false;
            }
            if (refuse_foreign(region)) {
                insert_reserved_hole(
                    m_reserved_holes,
                    static_cast<GuestAddr>(std::max(gap_lo,
                        static_cast<uintptr_t>(region.addr))),
                    static_cast<GuestAddr>(std::min(gap_hi,
                        static_cast<uintptr_t>(region.addr + region.size))));
                log_identity_prepare_fail("host-owned", guest_addr, size,
                                          covered, kr);
                return false;
            }
            const uintptr_t region_end =
                static_cast<uintptr_t>(region.addr + region.size);
            if (region_end <= covered) {
                log_identity_prepare_fail("zero-size", guest_addr, size,
                                          covered, KERN_FAILURE);
                return false;
            }
            covered = region_end;
        }
        return true;
    };

    uintptr_t cursor = lo;
    while (cursor < hi) {
        IdentityVmRegion region{};
        if (!query_identity_region(cursor, &region) || region.addr >= hi) {
            if (!claim_gap(cursor, hi)) return false;
            break;
        }
        if (region.addr > cursor) {
            if (!claim_gap(cursor,
                           std::min(hi, static_cast<uintptr_t>(region.addr)))) {
                return false;
            }
            cursor = static_cast<uintptr_t>(region.addr);
            if (cursor >= hi) break;
        }

        if (refuse_foreign(region)) {
            insert_reserved_hole(
                m_reserved_holes,
                static_cast<GuestAddr>(std::max(
                    lo, static_cast<uintptr_t>(region.addr))),
                static_cast<GuestAddr>(std::min(
                    hi, static_cast<uintptr_t>(region.addr + region.size))));
            log_identity_prepare_fail("host-owned", guest_addr, size, cursor,
                                      KERN_SUCCESS);
            return false;
        }

        const uintptr_t region_end =
            static_cast<uintptr_t>(region.addr + region.size);
        if (region_end <= cursor) {
            log_identity_prepare_fail("zero-size", guest_addr, size, cursor,
                                      KERN_FAILURE);
            return false;
        }
        cursor = region_end;
    }

    kern_return_t kr = mach_vm_protect(mach_task_self(), lo, hi - lo, FALSE,
                                       host_prot);
    if (kr == KERN_SUCCESS) return true;

    // Whole-span protect failed: typically a hole the walk missed, or a
    // PROT_NONE page whose max-protection will not accept RW. Refill and
    // replace uncommitted pages; never deallocate a writable mapping.
    for (uintptr_t page = lo; page < hi; page += hp) {
        IdentityVmRegion region{};
        const bool mapped = query_identity_region(page, &region) &&
                            region.addr <= page;
        if (mapped && refuse_foreign(region)) {
            insert_reserved_hole(
                m_reserved_holes,
                static_cast<GuestAddr>(page),
                static_cast<GuestAddr>(page + hp));
            log_identity_prepare_fail("host-owned", guest_addr, size, page,
                                      kr);
            return false;
        }

        const bool prot_none = mapped && region.protection == VM_PROT_NONE;
        if (!mapped || (prot_none && host_prot != VM_PROT_NONE)) {
            if (mapped) {
                (void)mach_vm_deallocate(mach_task_self(), page, hp);
            }
            if (!claim_gap(page, page + hp)) return false;
        }

        const kern_return_t page_kr = mach_vm_protect(
            mach_task_self(), page, hp, FALSE, host_prot);
        if (page_kr != KERN_SUCCESS) {
            log_identity_prepare_fail("protect", guest_addr, size, page,
                                      page_kr);
            return false;
        }
    }
    return true;
}

bool GuestMemory::identity_restore_span(GuestAddr guest_addr, usize size) {
    if (!m_linear_identity || size == 0) return true;

    const usize hp = host_page_size();
    uintptr_t lo = static_cast<uintptr_t>(guest_addr) & ~(hp - 1);
    uintptr_t hi = (static_cast<uintptr_t>(guest_addr) + size + hp - 1)
                   & ~(hp - 1);
    const mach_vm_size_t bytes = hi - lo;
    void* const host = reinterpret_cast<void*>(lo);
    void* const placed = mmap(host, static_cast<usize>(bytes), PROT_NONE,
                              MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (placed == host) {
        return true;
    }

    // mmap(MAP_FIXED) failed or moved. Record the span as a hole so a later
    // search will not hand it back to the guest as if it were still ours.
    insert_reserved_hole(m_reserved_holes,
                         static_cast<GuestAddr>(lo),
                         static_cast<GuestAddr>(hi));
    std::fprintf(stderr,
                 "[memory] identity restore failed guest=0x%llx size=0x%zx "
                 "errno=%d placed=%p\n",
                 static_cast<unsigned long long>(guest_addr), size, errno,
                 placed == MAP_FAILED ? nullptr : placed);
    return false;
}

bool GuestMemory::identity_host_protect(GuestAddr guest_addr, usize size,
                                        MemoryProtection prot) noexcept {
    if (!m_linear_identity || size == 0) return true;
    return identity_prepare_span(guest_addr, size, prot,
                                 /*existing_guest_region=*/true);
}

} // namespace vitreo
