// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file linear_jit_view.cpp
/// @brief The JIT view: a second, protection-ENFORCING mapping of the linear
///        reservation's pages, used only by translated code (a direct access
///        needs no lookup and no window test). An x64 guest's lies AT THE GUEST
///        ADDRESSES, a 32-bit guest's at a base of its own.
///
/// See GuestMemory::enable_linear_jit_view() and enable_linear32_jit_view()
/// for the contracts. "Guest address" below is an offset from
/// m_linear_jit_view_base, which is 0 for x64. Three rules carry all of the
/// correctness:
///
///  1. ALIASING. The two views must map the same pages. mach_vm_remap_new with
///     copy=FALSE makes them share VM objects, but anything that later
///     replaces the host view's backing (a MAP_FIXED drop on MEM_RELEASE, a
///     remap of shared memory) leaves the JIT view on the OLD pages, so each
///     such site re-aliases. `linear_jit_view_coherent` checks it.
///  2. ENFORCEMENT. A host page's JIT protection never grants what any guest
///     page inside it denies, and never grants WRITE while a store there owes
///     a helper (translated code, write watch).
///  3. FAIL CLOSED. Every decision is serialized with its mprotect under
///     m_jit_view_mutex, and when the host ever refuses a re-alias the whole
///     view is POISONED to PROT_NONE: translated code then faults on every
///     access and takes the checked host-view path, which is slow but exact.

#include "guest_memory.hpp"
#include "core/memory/core_memory_switches.hpp"
#include "core/memory/host_reservation_internal.hpp"
#include "core/memory/low_image_reserve.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <shared_mutex>
#include <sys/mman.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <mach/vm_region.h>

namespace vitreo {

namespace {

constexpr usize kHostPage = usize{1} << kLinearHostPageShift;
constexpr int kProtRW = PROT_READ | PROT_WRITE;
/// End of the x64 Windows user address space (47 bits).
constexpr GuestAddr kGuestUserSpaceEnd64 = GuestAddr{1} << 47;

/// Most-restrictive protection shared by a MIXED host page's four guest pages,
/// from its subpage byte (bit k: guest page k readable; bit 4+k: writable).
/// Writable-without-readable has no host form, so it is NONE like no-read.
[[nodiscard]] int mixed_meet(u8 subpage) noexcept {
    constexpr u8 kAllRead = 0x0F;
    constexpr u8 kAllWrite = 0xF0;
    if ((subpage & kAllRead) != kAllRead) return PROT_NONE;
    return (subpage & kAllWrite) == kAllWrite ? kProtRW : PROT_READ;
}

/// The host-view VM entry holding @p addr: its protection and the highest one
/// it can take (PROT_READ/WRITE bits only), and its end address. False when the
/// kernel reports nothing.
bool host_entry(mach_vm_address_t addr, int& prot, int& max_prot,
                mach_vm_address_t& end) {
    mach_vm_address_t start = addr;
    mach_vm_size_t size = 0;
    vm_region_basic_info_data_64_t info{};
    mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t object = MACH_PORT_NULL;
    if (mach_vm_region(mach_task_self(), &start, &size, VM_REGION_BASIC_INFO_64,
                       reinterpret_cast<vm_region_info_t>(&info), &count,
                       &object) != KERN_SUCCESS) {
        return false;
    }
    if (start > addr) {
        // A hole: nothing maps addr, so nothing may be granted there.
        prot = PROT_NONE;
        max_prot = PROT_NONE;
        end = start;
        return true;
    }
    prot = info.protection & (VM_PROT_READ | VM_PROT_WRITE);
    max_prot = info.max_protection & (VM_PROT_READ | VM_PROT_WRITE);
    end = start + size;
    return true;
}

/// The VM object and object offset backing @p addr, for the coherence check.
struct BackingAt {
    u32 object_id;
    u64 offset;     // object offset of addr itself
    u64 entry_end;  // end of the VM entry holding addr
};

bool backing_at(mach_vm_address_t addr, BackingAt& out) {
    mach_vm_address_t start = addr;
    mach_vm_size_t size = 0;
    natural_t depth = 0;
    vm_region_submap_info_data_64_t info{};
    mach_msg_type_number_t count = VM_REGION_SUBMAP_INFO_COUNT_64;
    if (mach_vm_region_recurse(mach_task_self(), &start, &size, &depth,
                               reinterpret_cast<vm_region_recurse_info_t>(&info),
                               &count) != KERN_SUCCESS ||
        start > addr) {
        return false;
    }
    out.object_id = info.object_id;
    out.offset = info.offset + (addr - start);
    out.entry_end = start + size;
    return true;
}

bool jit_view_verify_enabled() {
    return switches::core_memory::jit_view_verify.enabled();
}

}  // namespace

bool GuestMemory::enable_linear_jit_view(GuestAddr image_low, GuestAddr image_high) {
    std::unique_lock lk(m_regions_mutex);
    if (m_linear_jit_view_low != 0) return false;
    if (m_linear_base == nullptr || m_linear_identity) return false;
    if (m_linear_size <= kLinearJitViewLow ||
        m_linear_size > kLinearJitViewMaxWindow ||
        (m_linear_size & (kHostPage - 1)) != 0) {
        return false;
    }
    // The view mirrors hardware enforcement and decides mixed pages from the
    // subpage map; without either it would have nothing exact to mirror.
    if (!m_linear_hw_protect || m_linear_check_map == nullptr ||
        m_linear_subpage_map == nullptr) {
        return false;
    }
    if (!regions_.empty()) return false;
    const bool with_image = image_low < image_high;
    if (with_image && !memory::low_image_reserved(image_low, image_high)) return false;

    // Claim the guest addresses themselves. FIXED without OVERWRITE: a host
    // mapping already there is never displaced, the view is refused instead.
    const usize span = m_linear_size - kLinearJitViewLow;
    mach_vm_address_t claim = kLinearJitViewLow;
    if (mach_vm_map(mach_task_self(), &claim, span, 0, VM_FLAGS_FIXED,
                    MEMORY_OBJECT_NULL, 0, FALSE, VM_PROT_NONE, VM_PROT_NONE,
                    VM_INHERIT_NONE) != KERN_SUCCESS) {
        return false;
    }
    u8* const view = reinterpret_cast<u8*>(kLinearJitViewLow);
    const auto fail = [&] {
        munmap(view, span);
        m_linear_jit_view_low = 0;
        m_linear_jit_view_image_low = 0;
        m_linear_jit_view_image_high = 0;
        return false;
    };

    {
        std::lock_guard view_lock(m_jit_view_mutex);
        m_linear_jit_view_low = kLinearJitViewLow;
        m_linear_jit_view_poisoned = false;
        m_jit_view_blocks.assign(((m_linear_size >> kJitViewBlockShift) + 64) / 64, 0);
        const bool proven = linear_jit_view_prove_locked();
        if (with_image) {
            // Reserved and closed already; aliased when something in it is
            // granted, like the rest.
            m_linear_jit_view_image_low = image_low;
            m_linear_jit_view_image_high = image_high;
        }
        if (!proven) return fail();
    }
    // A direct access carries no window test: outside the view it reaches
    // whatever the HOST has at that address. Below 4 GiB nothing can (the
    // executable's __PAGEZERO), so the access faults and takes the checked
    // path. The other ranges are the host's, so no guest region may ever
    // lie there: a placement search skips them and an explicit request is
    // refused as occupied, which Windows may answer for any address.
    if (with_image) {
        insert_reserved_hole(m_reserved_holes, GuestAddr{1} << 32, image_low);
        insert_reserved_hole(m_reserved_holes, image_high, kLinearJitViewLow);
    } else {
        insert_reserved_hole(m_reserved_holes, GuestAddr{1} << 32, kLinearJitViewLow);
    }
    insert_reserved_hole(m_reserved_holes, m_linear_size, kGuestUserSpaceEnd64);
    forget_fit_floors();
    return true;
}

bool GuestMemory::linear_jit_view_prove_locked() {
    // On the view's first host page, where nothing is mapped yet -- once as
    // aliased now, once after the MAP_FIXED drop + re-alias that MEM_RELEASE
    // performs, since that is the path a broken kernel contract would
    // silently corrupt.
    const usize low = static_cast<usize>(m_linear_jit_view_low);
    if (!linear_materialize(low, kHostPage)) return false;
    linear_jit_view_alias_blocks_locked(low, low + kHostPage);
    if (m_linear_jit_view_poisoned) return false;
    u8* const host = m_linear_base + low;
    void* const view = reinterpret_cast<void*>(m_linear_jit_view_base + low);
    volatile u64* const h = reinterpret_cast<volatile u64*>(host);
    volatile u64* const j = static_cast<volatile u64*>(view);
    bool proven = true;
    for (const u64 magic : {0x5649'5452'554D'4A56ull, 0x4A49'5456'4945'5721ull}) {
        if (mprotect(host, kHostPage, kProtRW) != 0 ||
            mprotect(view, kHostPage, PROT_READ) != 0) {
            proven = false;
            break;
        }
        *h = magic;
        proven = proven && *j == magic;
        *h = 0;
        void* dropped = mmap(host, kHostPage, PROT_NONE,
                             MAP_FIXED | MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (dropped != host) {
            proven = false;
            break;
        }
        linear_jit_view_realias_locked(low, low + kHostPage);
        if (!proven || m_linear_jit_view_poisoned) break;
    }
    (void)mprotect(host, kHostPage, PROT_NONE);
    proven = proven && !m_linear_jit_view_poisoned;
    if (!proven) {
        std::fprintf(stderr, "[jit-view] the two views do not alias; JIT view off\n");
    }
    return proven;
}

bool GuestMemory::enable_linear32_jit_view() {
    constexpr usize kWindow = usize{1} << 32;
    std::unique_lock lk(m_regions_mutex);
    if (m_linear_jit_view_low != 0) return false;
    if (m_linear_base == nullptr || m_linear_identity || m_linear_size != kWindow) return false;
    // With hardware protection a page's guest pages may disagree, and the
    // checked access then asks the subpage map; the direct 32-bit variants
    // only know the store's bits.
    if (m_linear_hw_protect || m_linear_check_map == nullptr) return false;
    if (!regions_.empty()) return false;

    // One claim that has a multiple of 4 GiB in it with a guard on each side,
    // whatever address the host picks. The rest of it goes back.
    constexpr usize kGuarded = kWindow + 2 * kLinear32JitViewGuard;
    constexpr usize kClaim = kGuarded + kWindow;
    mach_vm_address_t claim = 0;
    if (mach_vm_map(mach_task_self(), &claim, kClaim, 0, VM_FLAGS_ANYWHERE,
                    MEMORY_OBJECT_NULL, 0, FALSE, VM_PROT_NONE, VM_PROT_NONE,
                    VM_INHERIT_NONE) != KERN_SUCCESS) {
        return false;
    }
    const usize base = (static_cast<usize>(claim) + kLinear32JitViewGuard + kWindow - 1) &
                       ~(kWindow - 1);
    const usize guarded = base - kLinear32JitViewGuard;
    if (guarded > claim) munmap(reinterpret_cast<void*>(claim), guarded - claim);
    if (guarded + kGuarded < claim + kClaim) {
        munmap(reinterpret_cast<void*>(guarded + kGuarded),
               static_cast<usize>(claim) + kClaim - (guarded + kGuarded));
    }

    std::lock_guard view_lock(m_jit_view_mutex);
    m_linear_jit_view_base = base;
    m_linear_jit_view_low = kLinear32JitViewLow;
    m_linear_jit_view_poisoned = false;
    m_jit_view_blocks.assign(((kWindow >> kJitViewBlockShift) + 64) / 64, 0);
    if (linear_jit_view_prove_locked()) return true;
    linear_jit_view_teardown();
    return false;
}

void GuestMemory::linear_jit_view_follow(GuestAddr guest_addr, usize size) {
    if (linear_jit_view_enabled() && linear_backs(guest_addr, size)) {
        linear_jit_view_refresh(static_cast<usize>(guest_addr),
                                static_cast<usize>(guest_addr) + size);
    }
}

void GuestMemory::confine_to_linear_window() {
    std::unique_lock lk(m_regions_mutex);
    if (m_linear_base == nullptr || m_linear_identity ||
        m_linear_size >= kGuestUserSpaceEnd64) {
        return;
    }
    insert_reserved_hole(m_reserved_holes, m_linear_size, kGuestUserSpaceEnd64);
    forget_fit_floors();
}

bool GuestMemory::linear_jit_view_block_aliased(usize block) const noexcept {
    return (__atomic_load_n(&m_jit_view_blocks[block / 64], __ATOMIC_ACQUIRE) >>
            (block % 64)) & 1u;
}

template <typename Fn>
void GuestMemory::for_each_jit_view_part(usize lo, usize hi, Fn&& fn) const {
    if (m_linear_jit_view_low == 0) return;
    const auto part = [&](usize from, usize to) {
        from = std::max(from, lo);
        to = std::min(to, hi);
        if (from < to) fn(from, to);
    };
    part(static_cast<usize>(m_linear_jit_view_image_low),
         static_cast<usize>(m_linear_jit_view_image_high));
    part(static_cast<usize>(m_linear_jit_view_low), m_linear_size);
}

template <typename Fn>
void GuestMemory::for_each_aliased_run(usize lo, usize hi, Fn&& fn) const {
    constexpr usize kBlock = usize{1} << kJitViewBlockShift;
    while (lo < hi) {
        usize end = lo;
        const bool aliased = linear_jit_view_block_aliased(lo >> kJitViewBlockShift);
        do {
            end = std::min(hi, (end & ~(kBlock - 1)) + kBlock);
        } while (end < hi && linear_jit_view_block_aliased(
                                 end >> kJitViewBlockShift) == aliased);
        if (aliased) fn(lo, end);
        lo = end;
    }
}

void GuestMemory::linear_jit_view_alias_locked(usize lo, usize hi) {
    // Closed from its first moment: the caller decides what it grants.
    const auto alias = [this](usize from, usize to, vm_prot_t max) {
        const mach_vm_address_t wanted = m_linear_jit_view_base + from;
        mach_vm_address_t target = wanted;
        vm_prot_t cur = VM_PROT_NONE;
        const kern_return_t kr = mach_vm_remap_new(
            mach_task_self(), &target, to - from, 0,
            VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, mach_task_self(),
            reinterpret_cast<mach_vm_address_t>(m_linear_base + from),
            /*copy=*/FALSE, &cur, &max, VM_INHERIT_NONE);
        return kr == KERN_SUCCESS && target != wanted ? KERN_FAILURE : kr;
    };
    constexpr vm_prot_t kMax = VM_PROT_READ | VM_PROT_WRITE;
    kern_return_t kr = alias(lo, hi, kMax);
    if (kr == KERN_PROTECTION_FAILURE) {
        // Something in there can never be writable (a file the host opened
        // read-only), and an alias may not ask for more than its source has.
        kr = KERN_SUCCESS;
        const mach_vm_address_t base = reinterpret_cast<mach_vm_address_t>(m_linear_base);
        for (usize from = lo; from < hi && kr == KERN_SUCCESS;) {
            int prot = PROT_NONE;
            int max = PROT_NONE;
            mach_vm_address_t end = 0;
            if (!host_entry(base + from, prot, max, end)) {
                kr = KERN_FAILURE;
                break;
            }
            const usize to = std::min(hi, static_cast<usize>(end - base));
            kr = alias(from, to, max & kMax);
            from = to;
        }
    }
    if (kr != KERN_SUCCESS) {
        // The JIT view may now map pages the host view no longer has. Nothing
        // short of denying every access through it is safe.
        std::fprintf(stderr,
                     "[jit-view] re-alias failed guest=0x%zx-0x%zx kr=%d; "
                     "JIT view POISONED (every access takes the checked path)\n",
                     lo, hi, static_cast<int>(kr));
        linear_jit_view_poison_locked();
    }
}

// [lo, hi) lies in one part of the view, and a block is aliased as far as it
// belongs to that part.
void GuestMemory::linear_jit_view_alias_blocks_locked(usize lo, usize hi) {
    const bool image = lo < m_linear_jit_view_low;
    const usize part_lo =
        static_cast<usize>(image ? m_linear_jit_view_image_low : m_linear_jit_view_low);
    const usize part_hi =
        image ? static_cast<usize>(m_linear_jit_view_image_high) : m_linear_size;
    const usize last = (hi - 1) >> kJitViewBlockShift;
    for (usize block = lo >> kJitViewBlockShift; block <= last; ++block) {
        if (linear_jit_view_block_aliased(block)) continue;
        linear_jit_view_alias_locked(std::max(block << kJitViewBlockShift, part_lo),
                                     std::min((block + 1) << kJitViewBlockShift, part_hi));
        if (m_linear_jit_view_poisoned) return;
        __atomic_fetch_or(&m_jit_view_blocks[block / 64], u64{1} << (block % 64),
                          __ATOMIC_ACQ_REL);
    }
}

void GuestMemory::linear_jit_view_realias_locked(usize lo, usize hi) {
    for_each_jit_view_part(lo, hi, [&](usize part_lo, usize part_hi) {
        for_each_aliased_run(part_lo, part_hi, [&](usize from, usize to) {
            if (!m_linear_jit_view_poisoned) linear_jit_view_alias_locked(from, to);
        });
    });
}

void GuestMemory::linear_jit_view_protect_locked(usize lo, usize hi, int prot) {
    if (m_linear_jit_view_poisoned) return;
    const auto protect = [&](usize from, usize to) {
        if (m_linear_jit_view_poisoned ||
            mprotect(reinterpret_cast<void*>(m_linear_jit_view_base + from), to - from,
                     prot) == 0) {
            return;
        }
        // A protection the view could not take may be MORE permissive than
        // the decision; deny everything instead.
        std::fprintf(stderr,
                     "[jit-view] mprotect failed guest=0x%zx-0x%zx prot=%d "
                     "errno=%d; JIT view POISONED\n",
                     from, to, prot, errno);
        linear_jit_view_poison_locked();
    };
    for_each_jit_view_part(lo, hi, [&](usize from, usize to) {
        if (prot == PROT_NONE) {  // what no block aliases denies everything already
            for_each_aliased_run(from, to, protect);
            return;
        }
        linear_jit_view_alias_blocks_locked(from, to);
        protect(from, to);
    });
}

void GuestMemory::linear_jit_view_poison_locked() noexcept {
    m_linear_jit_view_poisoned = true;
    (void)mprotect(reinterpret_cast<void*>(m_linear_jit_view_base + m_linear_jit_view_low),
                   m_linear_size - m_linear_jit_view_low, PROT_NONE);
    if (m_linear_jit_view_image_low != 0) {
        (void)mprotect(reinterpret_cast<void*>(m_linear_jit_view_image_low),
                       m_linear_jit_view_image_high - m_linear_jit_view_image_low, PROT_NONE);
    }
}

int GuestMemory::linear_jit_view_final_prot(usize index, int meet) const noexcept {
    const u8 byte = __atomic_load_n(&m_linear_check_map[index], __ATOMIC_ACQUIRE);
    if ((byte & (kLinearCheckHoldsCode | kLinearCheckWatched)) != 0) {
        meet &= ~PROT_WRITE;
    }
    return meet;
}

void GuestMemory::linear_jit_view_refresh(usize lo, usize hi) {
    if (m_linear_jit_view_low == 0) return;
    std::lock_guard view_lock(m_jit_view_mutex);
    linear_jit_view_refresh_locked(lo, hi);
}

void GuestMemory::linear_jit_view_refresh_locked(usize lo, usize hi) {
    for_each_jit_view_part(lo & ~(kHostPage - 1), (hi + kHostPage - 1) & ~(kHostPage - 1),
                           [this](usize from, usize to) { linear_jit_view_decide_locked(from, to); });
}

// The protection of the host pages of [lo, hi), which lie in one part.
void GuestMemory::linear_jit_view_decide_locked(usize lo, usize hi) {
    usize run_lo = lo;
    int run_prot = -1;
    const auto flush = [&](usize upto) {
        if (run_prot >= 0) linear_jit_view_protect_locked(run_lo, upto, run_prot);
    };
    for (usize page = lo; page < hi;) {
        int base = PROT_NONE;
        int max = PROT_NONE;
        mach_vm_address_t end_abs = 0;
        usize entry_hi = hi;
        if (host_entry(reinterpret_cast<mach_vm_address_t>(m_linear_base + page),
                       base, max, end_abs)) {
            const usize end = static_cast<usize>(
                end_abs - reinterpret_cast<mach_vm_address_t>(m_linear_base));
            entry_hi = std::min(hi, std::max(end, page + kHostPage));
        } else {
            base = PROT_NONE;  // unknown: deny
        }
        for (; page < entry_hi; page += kHostPage) {
            const usize index = page >> kLinearHostPageShift;
            const u8 byte =
                __atomic_load_n(&m_linear_check_map[index], __ATOMIC_ACQUIRE);
            // A mixed page's host-view protection is the most PERMISSIVE of
            // its guest pages; the subpage map has the exact ones.
            const int meet = (byte & kLinearCheckMixedProt) != 0
                ? mixed_meet(__atomic_load_n(&m_linear_subpage_map[index],
                                             __ATOMIC_ACQUIRE))
                : base;
            const int prot = linear_jit_view_final_prot(index, meet);
            if (prot != run_prot) {
                flush(page);
                run_lo = page;
                run_prot = prot;
            }
        }
    }
    flush(hi);
}

bool GuestMemory::linear_jit_view_coherent(GuestAddr lo, GuestAddr hi) const {
    bool coherent = true;
    for_each_jit_view_part(static_cast<usize>(lo) & ~(kHostPage - 1), static_cast<usize>(hi),
                           [&](usize from, usize to) {
                               coherent = coherent && linear_jit_view_part_coherent(from, to);
                           });
    return coherent;
}

bool GuestMemory::linear_jit_view_part_coherent(usize x, usize end) const {
    const auto host0 = reinterpret_cast<mach_vm_address_t>(m_linear_base);
    while (x < end) {
        if (!linear_jit_view_block_aliased(x >> kJitViewBlockShift)) {
            x = ((x >> kJitViewBlockShift) + 1) << kJitViewBlockShift;
            continue;
        }
        BackingAt h{};
        BackingAt j{};
        if (!backing_at(host0 + x, h) || !backing_at(m_linear_jit_view_base + x, j)) {
            return false;
        }
        // Two entries with no object yet would fault in DIFFERENT pages.
        if (h.object_id == 0 || h.object_id != j.object_id ||
            h.offset != j.offset) {
            return false;
        }
        x = std::min(static_cast<usize>(h.entry_end - host0),
                     static_cast<usize>(j.entry_end) - m_linear_jit_view_base);
    }
    return true;
}

bool GuestMemory::linear_jit_view_verify_after_reconcile(usize lo, usize hi) const {
    if (m_linear_jit_view_low == 0 || !jit_view_verify_enabled()) return true;
    if (linear_jit_view_coherent(static_cast<GuestAddr>(lo),
                                 static_cast<GuestAddr>(hi))) {
        return true;
    }
    std::fprintf(stderr, "[jit-view] INCOHERENT guest=0x%zx-0x%zx\n", lo, hi);
    std::abort();
}

void GuestMemory::linear_jit_view_teardown() noexcept {
    if (m_linear_jit_view_low == 0) return;
    if (m_linear_jit_view_base != 0) {
        munmap(reinterpret_cast<void*>(m_linear_jit_view_base - kLinear32JitViewGuard),
               m_linear_size + 2 * kLinear32JitViewGuard);
    } else {
        munmap(reinterpret_cast<void*>(m_linear_jit_view_low),
               m_linear_size - m_linear_jit_view_low);
        memory::low_image_restore(m_linear_jit_view_image_low, m_linear_jit_view_image_high);
    }
    m_linear_jit_view_low = 0;
    m_linear_jit_view_base = 0;
    m_linear_jit_view_image_low = 0;
    m_linear_jit_view_image_high = 0;
}

}  // namespace vitreo
