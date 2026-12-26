// SPDX-License-Identifier: LGPL-2.1-only

/// @file linear_reservation.cpp
/// @brief GuestMemory: the linear (guest-base) host reservation.
///
/// The reservation and its extension to the VA limit, its check bits, watch
/// ranges and JIT code-page counts, mapping a region inside it, the
/// commit-freshness query, and reconciling host page state with the region
/// table.

#include "guest_memory.hpp"
#include "mem_watch.hpp"
#include "early_low_reservation.hpp"
#include "write_watch_traps.hpp"
#include "host_reservation_internal.hpp"
#include "core/memory/core_memory_switches.hpp"
#include "platform/host_bulk_mapping.hpp"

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
#include "core/base/status_log.hpp"

namespace vitreo {

// =============================================================================
// Linear (guest-base) reservation
// =============================================================================

namespace {

/// The first host mapping at or above @p addr, or @p limit when none.
mach_vm_address_t first_host_occupant_at_or_above(mach_vm_address_t addr,
                                                  mach_vm_address_t limit) {
    mach_vm_address_t a = addr;
    mach_vm_size_t sz = 0;
    vm_region_basic_info_data_64_t info{};
    mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t object = MACH_PORT_NULL;
    if (mach_vm_region(mach_task_self(), &a, &sz, VM_REGION_BASIC_INFO_64,
                       reinterpret_cast<vm_region_info_t>(&info), &count,
                       &object) != KERN_SUCCESS) {
        return limit;
    }
    return std::min<mach_vm_address_t>(a, limit);
}

/// Reserve the extension [base + core, base + span) of a range-by-fault
/// linear reservation and return span, or @p core when nothing could be
/// added. span is the largest multiple of 2^(2*kLinearHostPageShift) (so the
/// check map, one byte per host page, is a whole number of host pages) such
/// that the reservation still ends at or below the map placed to end at the
/// VA limit, less kLinearExtensionHostHeadroom left free for the host:
/// base + span + headroom + 2^47 / host_page <= MACH_VM_MAX_ADDRESS. The
/// range must be free -- an existing host mapping is never displaced -- so
/// the span stops at the first host occupant above the core. (The map is
/// now a fixed 2^47 / host_page bytes; see enable_linear_reservation.)
///
/// The headroom is the host's: on macOS arm64 anonymous memory cannot be
/// placed between ~64 GiB and the core's base (0x70'0000'0000, where the
/// first 2^46 fit), so without it a 32 GiB host mmap -- or the scattered
/// backing of a guest reservation above the span -- has nowhere to go
/// (measured: mmap(NULL, 32 GiB) fails once the rest is taken). 1 TiB keeps
/// every guest address below 2^47 - ~1.5 TiB on the inline path (~98% of a
/// uniformly random high-half placement) and leaves the host far more than
/// it has been seen to use.
constexpr usize kLinearExtensionHostHeadroom = ::vitreo::platform::kHostTopHeadroom;

/// x64 guest user space: every guest address below 2^47 is a Windows user
/// address an allocator may pick (a fixed lpAddress is honoured exactly).
constexpr usize kGuestUserSpan64 = usize{1} << 47;

usize reserve_linear_extension(u8* base, usize core) {
    const usize hp = usize{1} << kLinearHostPageShift;
    const usize granule = hp * hp;
    const uintptr_t lo = reinterpret_cast<uintptr_t>(base);
    if (lo >= MACH_VM_MAX_ADDRESS ||
        MACH_VM_MAX_ADDRESS - lo <= kLinearExtensionHostHeadroom ||
        (core & (granule - 1)) != 0) {
        return core;
    }
    // The check map below the VA limit has one entry per host page of the
    // whole 47-bit guest user space (enable_linear_reservation), whatever
    // the span: budget it first, then the headroom.
    const usize map_bytes = kGuestUserSpan64 >> kLinearHostPageShift;
    if (MACH_VM_MAX_ADDRESS - lo <= kLinearExtensionHostHeadroom + map_bytes) {
        return core;
    }
    const usize room = static_cast<usize>(MACH_VM_MAX_ADDRESS - lo) -
                       kLinearExtensionHostHeadroom - map_bytes;
    usize span = room & ~(granule - 1);
    for (int attempt = 0; attempt < 4 && span > core; ++attempt) {
        // A placeholder: maximum protection NONE, no memory object. FIXED
        // without OVERWRITE fails rather than displacing a host mapping.
        // See GuestMemory::m_linear_materialized for why not mmap.
        mach_vm_address_t want =
            reinterpret_cast<mach_vm_address_t>(base + core);
        if (mach_vm_map(mach_task_self(), &want, span - core, 0,
                        VM_FLAGS_FIXED, MEMORY_OBJECT_NULL, 0, FALSE,
                        VM_PROT_NONE, VM_PROT_NONE,
                        VM_INHERIT_NONE) == KERN_SUCCESS) {
            return span;
        }
        // Something of the host's already lives above the core: stop below
        // its first mapping instead of displacing it.
        const mach_vm_address_t occupant = first_host_occupant_at_or_above(
            reinterpret_cast<mach_vm_address_t>(base + core),
            reinterpret_cast<mach_vm_address_t>(base + span));
        const usize capped =
            static_cast<usize>(occupant - lo) & ~(granule - 1);
        if (capped >= span) break;  // nothing in the way, yet mmap refused
        span = capped;
    }
    return core;
}

constexpr unsigned kLinearChunkShift = 30;  // 1 GiB

}  // namespace

bool GuestMemory::linear_materialize(GuestAddr guest_addr, usize size) {
    if (m_linear_materialized.empty() || size == 0) return true;
    const usize start = m_linear_placeholder_start;
    const usize lo = static_cast<usize>(guest_addr);
    if (lo >= m_linear_size || size > m_linear_size - lo) return false;
    const usize hi = lo + size;
    if (hi <= start) return true;
    const usize first = (std::max(lo, start) - start) >> kLinearChunkShift;
    const usize last = (hi - 1 - start) >> kLinearChunkShift;
    for (usize c = first; c <= last; ++c) {
        u64& word = m_linear_materialized[c >> 6];
        const u64 bit = u64{1} << (c & 63);
        if ((word & bit) != 0) continue;
        const usize chunk_lo = start + (c << kLinearChunkShift);
        const usize chunk_hi = std::min(
            chunk_lo + (usize{1} << kLinearChunkShift), m_linear_size);
        // Replaces only our own placeholder: [chunk_lo, chunk_hi) lies inside
        // our reserved window and has never held a guest mapping.
        void* const at = m_linear_base + chunk_lo;
        if (mmap(at, chunk_hi - chunk_lo, PROT_NONE,
                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) != at) {
            std::fprintf(stderr,
                         "[memory] linear reservation chunk 0x%zx could not be "
                         "materialized (errno %d)\n",
                         chunk_lo, errno);
            return false;
        }
        word |= bit;
    }
    return true;
}

namespace {

/// Map [@p at, @p at + @p bytes) read-only to bytes of 0xFF, all sharing one
/// small memory object, so the check-map entries of guest addresses above
/// the linear window cost no physical memory per process beyond that object.
/// Every bit set: every emitted check-byte branch (TBNZ on any bit, CBNZ)
/// sends the access to its checked path, which resolves the address through
/// the region table. True on success.
bool map_check_map_tail(mach_vm_address_t at, usize bytes) {
    constexpr usize kChunk = usize{4} << 20;
    void* src = mmap(nullptr, kChunk, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (src == MAP_FAILED) return false;
    std::memset(src, 0xFF, kChunk);
    memory_object_size_t entry_size = kChunk;
    mach_port_t entry = MACH_PORT_NULL;
    const kern_return_t made = mach_make_memory_entry_64(
        mach_task_self(), &entry_size,
        static_cast<memory_object_offset_t>(reinterpret_cast<uintptr_t>(src)),
        VM_PROT_READ | MAP_MEM_VM_SHARE, &entry, MACH_PORT_NULL);
    bool ok = made == KERN_SUCCESS && entry_size >= kChunk;
    for (usize off = 0; ok && off < bytes; off += kChunk) {
        const usize n = bytes - off < kChunk ? bytes - off : kChunk;
        mach_vm_address_t addr = at + off;
        ok = mach_vm_map(mach_task_self(), &addr, n, 0,
                         VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, entry, 0, FALSE,
                         VM_PROT_READ, VM_PROT_READ,
                         VM_INHERIT_NONE) == KERN_SUCCESS &&
             addr == at + off;
    }
    if (entry != MACH_PORT_NULL) {
        (void)mach_port_deallocate(mach_task_self(), entry);
    }
    (void)munmap(src, kChunk);
    return ok;
}

}  // namespace

bool GuestMemory::enable_linear_reservation(usize size, bool extend_to_va_limit) {
    std::unique_lock lk(m_regions_mutex);
    if (m_linear_base != nullptr) return false;      // already enabled
    if (m_linear_identity) return false;             // identity mapping active
    if (!regions_.empty()) return false;             // must precede any mapping
    if (size == 0) return false;

    // A window that can carry the JIT view is placed above every address the
    // view needs for itself (enable_linear_jit_view): the host's own choice
    // would start right below them. Only a hint, the view checks.
    const bool under_view =
        size > kLinearJitViewLow && size <= kLinearJitViewMaxWindow;
    // A large anonymous mmap pays for the entire span at creation and
    // teardown (90 ms for 2^45). Reserve the x64 core like the extension and
    // replace only chunks containing guest regions.
    mach_vm_address_t address = under_view ? kLinearJitViewMaxWindow : 0;
    const bool lazy =
        (under_view || (extend_to_va_limit && size > kLinearJitViewMaxWindow)) &&
        !switches::core_memory::linear_eager_core.enabled() &&
        mach_vm_map(mach_task_self(), &address, size, 0, VM_FLAGS_ANYWHERE,
                    MEMORY_OBJECT_NULL, 0, FALSE, VM_PROT_NONE, VM_PROT_NONE,
                    VM_INHERIT_NONE) == KERN_SUCCESS;
    void* base = lazy ? reinterpret_cast<void*>(address)
                      : mmap(reinterpret_cast<void*>(
                                 under_view ? kLinearJitViewMaxWindow : 0),
                             size, PROT_NONE,
                             MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (base == MAP_FAILED) {
        // Non-fatal: caller keeps the scattered model, behavior is identical.
        return false;
    }
    m_linear_base = static_cast<u8*>(base);
    m_linear_size = size;
    m_linear_pow2_size = size;

    // The check-page map belongs to the reservation, not to hardware
    // protection: a store landing on translated code has to reach the
    // invalidating helper under every protection model, and that is the bit
    // that replaced the per-store code-span compare.
    //
    // The map is indexed by a fixed shift so JIT-emitted code can compute the
    // index with one UBFX, so a host page of any other size would silently
    // index the wrong byte. Leave the map absent in that case; the JIT then
    // declines the guest-base path rather than mis-checking.
    if (static_cast<usize>(::getpagesize()) ==
        (usize{1} << kLinearHostPageShift)) {
        const usize host_pages = m_linear_size >> kLinearHostPageShift;
        // One byte of padding past the last real page entry. An access of up
        // to 8 bytes spans at most two ADJACENT host pages, so the JIT's store
        // probe can cover both endpoints with a single halfword load of
        // map[i] and map[i+1] instead of two byte loads plus an index
        // computation and an OR. At the very last page that halfword would
        // otherwise read one byte past the mapping and fault. mmap rounds the
        // length up to a page, but host_pages is itself an exact multiple of
        // the host page size for every power-of-two reservation, so without
        // the explicit +1 there is no slack at all.
        void* map = MAP_FAILED;
        usize map_bytes = 0;
        // Preferred placement: ending exactly at the task's VA limit, with no
        // pad. Then an unmasked index past the last real entry is an address
        // no mapping can ever occupy, and the JIT's range-by-fault guard can
        // drop its per-access reservation test (an out-of-window EA faults on
        // the map load instead; see linear_check_map_ends_at_va_limit). The
        // pad only serves the 32-bit halfword store probe, whose EAs index
        // the first 2^18 entries. VITREO_LINEAR_CHECK_MAP_AT_TOP=0 keeps the
        // ordinary placement.
        const bool at_top_enabled =
            switches::core_memory::linear_check_map_at_top.enabled();
        // The extension (x64): the guest's 47-bit user space is twice the
        // 2^46 core, and allocators that pick their own random 47-bit
        // addresses (a fixed lpAddress is honoured exactly) put half their
        // reservations above the core. Backing them at linear_base + addr
        // keeps them on the same inline path. It needs the map at the VA
        // limit (an EA past the extension must fault on the map load), so it
        // is given back below if that placement fails.
        if (extend_to_va_limit && at_top_enabled) {
            m_linear_size = reserve_linear_extension(m_linear_base, size);
        }
        const usize top_pages = m_linear_size >> kLinearHostPageShift;
        // x64: the map spans the whole 47-bit guest user space, not just the
        // window. An EA above the window (the top ~1.5 TiB the host keeps,
        // or all of the upper half when the extension is refused) then reads
        // an all-ones tail entry and takes the checked path, instead of
        // faulting on the map load. The fault was cheap only where the
        // handler could rewrite the site to its range variant once; a site
        // in a shared translation image is never rewritten (its pages are
        // signed), so it faulted on every access -- measured: up to 1e7
        // faults per renderer thread on V8 heaps a browser placed there.
        // An EA at or above 2^47 still indexes past the VA limit and faults.
        const usize index_pages =
            extend_to_va_limit &&
                    top_pages < (kGuestUserSpan64 >> kLinearHostPageShift)
                ? kGuestUserSpan64 >> kLinearHostPageShift
                : top_pages;
        if (at_top_enabled && top_pages != 0 &&
            (top_pages % (usize{1} << kLinearHostPageShift)) == 0 &&
            index_pages < MACH_VM_MAX_ADDRESS) {
            mach_vm_address_t at = MACH_VM_MAX_ADDRESS - index_pages;
            if (mach_vm_allocate(mach_task_self(), &at, index_pages,
                                 VM_FLAGS_FIXED) == KERN_SUCCESS) {
                // The proof: nothing can be mapped at the limit itself.
                mach_vm_address_t above = MACH_VM_MAX_ADDRESS;
                const kern_return_t probe = mach_vm_allocate(
                    mach_task_self(), &above,
                    usize{1} << kLinearHostPageShift, VM_FLAGS_FIXED);
                if (probe == KERN_SUCCESS) {
                    // This task's VA extends further: not a fault boundary.
                    (void)mach_vm_deallocate(mach_task_self(), above,
                                             usize{1} << kLinearHostPageShift);
                    (void)mach_vm_deallocate(mach_task_self(), at, index_pages);
                } else if (index_pages != top_pages &&
                           !map_check_map_tail(at + top_pages,
                                               index_pages - top_pages)) {
                    (void)mach_vm_deallocate(mach_task_self(), at, index_pages);
                } else {
                    map = reinterpret_cast<void*>(at);
                    map_bytes = index_pages;
                    m_linear_check_map_at_va_limit = true;
                }
            }
        }
        if (map == MAP_FAILED && m_linear_size != size) {
            // No range-by-fault boundary: give the extension back.
            (void)munmap(m_linear_base + size, m_linear_size - size);
            m_linear_size = size;
        }
        if (map == MAP_FAILED && host_pages != 0) {
            map_bytes = host_pages + kCheckMapPadBytes;
            map = mmap(nullptr, map_bytes, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        }
        if (map != MAP_FAILED) {
            VITREO_LOG("[memory] linear check map %p..%p (%s)\n", map,
                         static_cast<void*>(static_cast<u8*>(map) + map_bytes),
                         m_linear_check_map_at_va_limit
                             ? "ends at the VA limit: range-by-fault"
                             : "ordinary placement");
            if (m_linear_size != size) {
                VITREO_LOG(
                             "[memory] linear reservation extended: guest "
                             "0..0x%llx backed at %p (core 2^%d)\n",
                             static_cast<unsigned long long>(m_linear_size),
                             static_cast<void*>(m_linear_base),
                             __builtin_ctzll(size));
            }
            m_linear_check_map = static_cast<u8*>(map);
            m_linear_check_map_bytes = map_bytes;
            m_linear_check_count = m_linear_size >> kLinearHostPageShift;
            m_linear_mixed_groups.assign(
                (m_linear_check_count + kMixedGroupPages - 1) / kMixedGroupPages, 0);
            // Same length and indexing. Optional: without it the cold stubs
            // send every mixed-page access to the helper, as before.
            // Indexed like the check map, so it spans the same index range:
            // an entry past the window is never written and reads 0 (every
            // guest page denied), which sends the sub-page stub to its
            // ordinary helper.
            const usize sub_bytes =
                (map_bytes > m_linear_check_count ? map_bytes
                                                  : m_linear_check_count) +
                kCheckMapPadBytes;
            void* sub = mmap(nullptr, sub_bytes, PROT_READ | PROT_WRITE,
                             MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (sub != MAP_FAILED) {
                m_linear_subpage_map = static_cast<u8*>(sub);
                m_linear_subpage_map_bytes = sub_bytes;
            }
            // Make every future MEM_WRITE_WATCH registration publish itself
            // into the map. Installed here rather than by the kernel32 layer so
            // no registration path can exist that forgets to.
            write_watch::set_page_publisher(
                [](void* ctx, u64 base, u64 size, bool set) {
                    auto* self = static_cast<GuestMemory*>(ctx);
                    if (set) {
                        self->linear_watch_range_retain(
                            static_cast<GuestAddr>(base), size);
                    } else {
                        self->linear_watch_range_release(
                            static_cast<GuestAddr>(base), size);
                    }
                },
                this);
        }
    }
    // Even if check-map placement failed, the core is still a placeholder.
    m_linear_placeholder_start = lazy ? 0 : size;
    if (m_linear_size > m_linear_placeholder_start) {
        const usize chunks = 1 + ((m_linear_size - m_linear_placeholder_start - 1)
                                  >> kLinearChunkShift);
        m_linear_materialized.assign((chunks + 63) / 64, 0);
    }
    return true;
}

void GuestMemory::linear_check_bits_update(GuestAddr guest_addr, usize size,
                                           u8 bits, bool set) noexcept {
    if (m_linear_check_map == nullptr || size == 0) return;

    const usize first = static_cast<usize>(guest_addr) >> kLinearHostPageShift;
    const usize last = (static_cast<usize>(guest_addr) + size - 1) >>
                       kLinearHostPageShift;
    if (first >= m_linear_check_count) return;
    const usize end = std::min(last + 1, m_linear_check_count);

    // Uniform reservations may span terabytes. Never touch a check byte
    // merely to remove mixed bits that this owner hasn't published. The
    // region lock serializes both mixed publishers (including linear holes)
    // with these clears. Watch and code publishers never touch this index.
    constexpr u8 mixed = kLinearCheckMixedProt | kLinearCheckMixedRead;
    if ((bits & mixed) && !switches::core_memory::linear_dense_clear.enabled()) {
        const usize first_group = first / kMixedGroupPages;
        const usize last_group = (end - 1) / kMixedGroupPages;
        if (set) {
            std::fill_n(m_linear_mixed_groups.data() + first_group,
                        last_group - first_group + 1, u8{1});
        } else if (bits == mixed) {
            for (usize group = first_group; group <= last_group; ++group) {
                if (!m_linear_mixed_groups[group]) continue;
                const usize base = group * kMixedGroupPages;
                const usize limit = std::min(base + kMixedGroupPages, m_linear_check_count);
                const usize stop = std::min(end, limit);
                for (usize page = std::max(first, base); page < stop; ++page) {
                    __atomic_fetch_and(&m_linear_check_map[page],
                                       static_cast<u8>(~mixed), __ATOMIC_RELEASE);
                }
                // A partial clear leaves a conservative hit for the group.
                if (first <= base && stop == limit) m_linear_mixed_groups[group] = 0;
            }
            return;
        }
    }

    // Byte-at-a-time rather than memset: the byte carries several independent
    // reasons and a publisher must never clear another owner's bit.
    //
    // ATOMIC read-modify-write, and not because a JIT thread races the update
    // (it only ever loads the byte). The publishers race EACH OTHER: this is
    // called under m_regions_mutex for kLinearCheckMixedProt and under a
    // code-page shard lock for kLinearCheckHoldsCode, so no single lock
    // serialises the two, and a plain RMW could drop the other owner's bit --
    // dropping kLinearCheckHoldsCode is exactly the direction that lets a
    // direct store run over a live translation.
    for (usize page = first; page < end; ++page) {
        if (set) {
            __atomic_fetch_or(&m_linear_check_map[page], bits, __ATOMIC_RELEASE);
        } else {
            __atomic_fetch_and(&m_linear_check_map[page],
                               static_cast<u8>(~bits), __ATOMIC_RELEASE);
        }
    }
}

bool GuestMemory::linear_hole_add_locked(GuestAddr base, usize size) {
    if (!straddles_linear_top(base, size)) return true;
    const usize lo = static_cast<usize>(base);
    const usize hi = m_linear_size;
    const usize hp = usize{1} << kLinearHostPageShift;
    // A hole sharing its first host page with a window region below would
    // force that region's page to the helper and be recomputed by its
    // reconciles; Windows places reservations on 64 KiB, so this refuses
    // nothing a guest asks for in practice.
    if ((lo & (hp - 1)) != 0) return false;
    u32 slot = kMaxLinearHoles;
    const u32 used = m_linear_hole_slots.load(std::memory_order_relaxed);
    for (u32 i = 0; i < used; ++i) {
        if (m_linear_hole_hi[i].load(std::memory_order_relaxed) == 0) {
            slot = i;
            break;
        }
    }
    if (slot == kMaxLinearHoles) {
        if (used >= kMaxLinearHoles) return false;
        slot = used;
    }
    // The region is not in the table yet, so nothing reaches these pages
    // before the bits below are set; still, publish the hole first so a
    // reader that does see the bytes also sees the hole.
    m_linear_hole_lo[slot].store(lo, std::memory_order_relaxed);
    m_linear_hole_hi[slot].store(hi, std::memory_order_release);
    if (slot == used) m_linear_hole_slots.store(used + 1, std::memory_order_release);
    // Every direct access in the hole takes the checked helper: a load tests
    // MixedRead, a store the whole byte, and the sub-page stub finds no
    // rights. The helper resolves the address through the region table.
    linear_check_bits_update(base, hi - lo,
                             kLinearCheckMixedProt | kLinearCheckMixedRead, true);
    if (m_linear_subpage_map != nullptr) {
        const usize end = std::min(hi >> kLinearHostPageShift, m_linear_check_count);
        for (usize page = lo >> kLinearHostPageShift; page < end; ++page) {
            __atomic_store_n(&m_linear_subpage_map[page], u8{0}, __ATOMIC_RELEASE);
        }
    }
    return true;
}

void GuestMemory::linear_hole_remove_locked(GuestAddr base) {
    const u32 used = m_linear_hole_slots.load(std::memory_order_relaxed);
    for (u32 i = 0; i < used; ++i) {
        const u64 hi = m_linear_hole_hi[i].load(std::memory_order_relaxed);
        if (hi == 0 ||
            m_linear_hole_lo[i].load(std::memory_order_relaxed) != static_cast<u64>(base)) {
            continue;
        }
        // The region is already out of the table: its pages go back to an
        // unmapped window page (no check bits, the hardware denies them).
        linear_check_bits_update(base, static_cast<usize>(hi) - static_cast<usize>(base),
                                 kLinearCheckMixedProt | kLinearCheckMixedRead, false);
        m_linear_hole_hi[i].store(0, std::memory_order_release);
        m_linear_hole_lo[i].store(0, std::memory_order_relaxed);
        return;
    }
}

void GuestMemory::linear_watch_range_retain(GuestAddr base,
                                            usize size) noexcept {
    if (m_linear_check_map == nullptr || size == 0) return;
    const usize first = static_cast<usize>(base) >> kLinearHostPageShift;
    const usize last = (static_cast<usize>(base) + size - 1) >>
                       kLinearHostPageShift;
    std::lock_guard<std::mutex> lock(m_linear_watch_mutex);
    for (usize page = first; page <= last; ++page) {
        if (++m_linear_watch_host_pages[page] == 1) {
            linear_check_bits_update(
                static_cast<GuestAddr>(page << kLinearHostPageShift),
                usize{1} << kLinearHostPageShift, kLinearCheckWatched,
                /*set=*/true);
        }
    }
    m_linear_watch_live.store(true, std::memory_order_relaxed);
    // Publish before the caller registers the region.
    std::atomic_thread_fence(std::memory_order_release);
    // A thread that proved its stack accesses against these pages owes the
    // recording helper from now on.
    stack_window::revoke(this, first << kLinearHostPageShift,
                         (last + 1) << kLinearHostPageShift);
    // The JIT view drops WRITE now, so a translated store into the watched
    // range faults and takes the recording helper.
    linear_jit_view_refresh(first << kLinearHostPageShift,
                            (last + 1) << kLinearHostPageShift);
}

void GuestMemory::linear_watch_range_release(GuestAddr base,
                                             usize size) noexcept {
    if (m_linear_check_map == nullptr || size == 0) return;
    const usize first = static_cast<usize>(base) >> kLinearHostPageShift;
    const usize last = (static_cast<usize>(base) + size - 1) >>
                       kLinearHostPageShift;
    std::lock_guard<std::mutex> lock(m_linear_watch_mutex);
    for (usize page = first; page <= last; ++page) {
        const auto it = m_linear_watch_host_pages.find(page);
        if (it == m_linear_watch_host_pages.end()) continue;
        if (--it->second != 0) {
            // Another live watched allocation still overlaps this host page.
            continue;
        }
        m_linear_watch_host_pages.erase(it);
        linear_check_bits_update(
            static_cast<GuestAddr>(page << kLinearHostPageShift),
            usize{1} << kLinearHostPageShift, kLinearCheckWatched,
            /*set=*/false);
    }
    m_linear_watch_live.store(!m_linear_watch_host_pages.empty(), std::memory_order_relaxed);
    // Only after the bits are clear may the JIT view grant WRITE again.
    linear_jit_view_refresh(first << kLinearHostPageShift,
                            (last + 1) << kLinearHostPageShift);
}

void GuestMemory::linear_code_page_retain(JitCodePageShard& shard,
                                          GuestAddr page) noexcept {
    if (m_linear_check_map == nullptr) return;
    const usize host_page = static_cast<usize>(page) >> kLinearHostPageShift;
    const u32 refs = ++shard.linear_host_refs[host_page];
    if (refs == 1) {
        // Publish before the translation is reachable: a racing store must
        // either take the helper or belong to a translation that does not yet
        // exist. The reverse (clearing) is ordered in the release path.
        linear_check_bits_update(page, 1, kLinearCheckHoldsCode, /*set=*/true);
        std::atomic_thread_fence(std::memory_order_release);
        // The byte covers the host page, and so does a refresh that reads it.
        stack_window::revoke(this, host_page << kLinearHostPageShift,
                             (host_page + 1) << kLinearHostPageShift);
        // And the JIT view drops WRITE before the translation is reachable,
        // so a translated store into it faults and reaches the SMC helper.
        linear_jit_view_refresh(host_page << kLinearHostPageShift,
                                (host_page + 1) << kLinearHostPageShift);
    }
}

void GuestMemory::linear_code_page_release(JitCodePageShard& shard,
                                           GuestAddr page) noexcept {
    if (m_linear_check_map == nullptr) return;
    const usize host_page = static_cast<usize>(page) >> kLinearHostPageShift;
    const auto it = shard.linear_host_refs.find(host_page);
    if (it == shard.linear_host_refs.end()) return;
    if (--it->second != 0) {
        // Another 4 KiB guest code page inside this host page still holds a
        // translation, so the bit stays set. This is why the refcount is per
        // HOST page and not per guest page.
        return;
    }
    shard.linear_host_refs.erase(it);
    linear_check_bits_update(page, 1, kLinearCheckHoldsCode, /*set=*/false);
    linear_jit_view_refresh(host_page << kLinearHostPageShift,
                            (host_page + 1) << kLinearHostPageShift);
}

bool GuestMemory::enable_linear_hardware_protection() {
    std::unique_lock lk(m_regions_mutex);
    if (m_linear_identity) return false;   // already applies real protection
    if (m_linear_base == nullptr) return false;
    if (!regions_.empty()) return false;   // must precede any mapping
    if (m_linear_hw_protect) return true;

    // The check-page map is allocated with the reservation and is indexed by a
    // fixed shift, so its absence means the host page size is not the 16 KiB
    // the emitted index arithmetic assumes. Refuse rather than mis-enforce.
    if (m_linear_check_map == nullptr) return false;
    m_linear_hw_protect = true;
    return true;
}

MemoryRegion GuestMemory::map_in_reservation(GuestAddr guest_addr,
                                             usize aligned_size,
                                             bool reserve_only) {
    // Identity mapping has no reservation window to bound against; the
    // reserved holes carry that role instead.
    if (m_linear_identity) {
        const MemoryProtection want = reserve_only
            ? MemoryProtection::None
            : MemoryProtection::ReadWrite;
        if (!identity_prepare_span(guest_addr, aligned_size, want,
                                   /*existing_guest_region=*/false)) {
            return MemoryRegion{};
        }
        return MemoryRegion::borrow(
            linear_host(guest_addr), aligned_size, want);
    }
    if (guest_addr > m_linear_size ||
        aligned_size > m_linear_size - guest_addr) {
        return MemoryRegion{};  // invalid → caller errors
    }
    if (!linear_materialize(guest_addr, aligned_size)) {
        return MemoryRegion{};
    }
    // Commit by mprotect within the reservation (not MAP_FIXED): mprotect never
    // remaps, so it neither zeroes nor clobbers neighbouring guest pages that
    // happen to share a 16 KiB host page. reserve_only stays PROT_NONE.
    if (!reserve_only) {
        const usize hp = host_page_size();
        uintptr_t lo = reinterpret_cast<uintptr_t>(linear_host(guest_addr));
        uintptr_t hi = lo + aligned_size;
        lo &= ~(hp - 1);
        hi = (hi + hp - 1) & ~(hp - 1);
        if (mprotect(reinterpret_cast<void*>(lo), hi - lo,
                     PROT_READ | PROT_WRITE) != 0) {
            return MemoryRegion{};
        }
    }
    // Borrow: the reservation owns the address space; the region's dtor must
    // not munmap it.
    return MemoryRegion::borrow(
        linear_host(guest_addr), aligned_size,
        reserve_only ? MemoryProtection::None : MemoryProtection::ReadWrite);
}

bool GuestMemory::commit_pages_are_fresh_locked(GuestAddr addr,
                                                usize size) const {
    if (size == 0 || !is_linear() || is_identity() ||
        !linear_backs(addr, size)) {
        return false;
    }
    const usize hp = host_page_size();
    const usize lo = static_cast<usize>(addr) & ~(hp - 1);
    const usize hi = (static_cast<usize>(addr) + size + hp - 1) & ~(hp - 1);
    std::vector<LinearSpan> spans;
    linear_collect_spans(lo, hi, spans);
    const usize range_lo = static_cast<usize>(addr);
    const usize range_hi = range_lo + size;
    for (const LinearSpan& span : spans) {
        if (!span.committed) continue;
        // A committed run that reaches outside the range shares a host page
        // with live data, so that page was never dropped and may be stale.
        if (span.lo < range_lo || span.hi > range_hi) return false;
    }
    return true;
}

bool GuestMemory::commit_pages_are_fresh(GuestAddr addr, usize size) const {
    std::shared_lock lk(m_regions_mutex);
    return commit_pages_are_fresh_locked(addr, size);
}

void GuestMemory::linear_collect_spans(usize lo, usize hi,
                                       std::vector<LinearSpan>& out) const {
    out.clear();
    const auto push = [&out](usize span_lo, usize span_hi, bool committed,
                             MemoryProtection prot) {
        if (span_hi <= span_lo) return;
        if (!out.empty() && out.back().hi == span_lo &&
            out.back().committed == committed && out.back().prot == prot) {
            out.back().hi = span_hi;
            return;
        }
        out.push_back({span_lo, span_hi, committed, prot});
    };

    usize cursor = lo;
    // regions_ is keyed by base; start at the region that may already cover
    // `lo` (upper_bound then step back), then walk forward.
    auto it = regions_.upper_bound(static_cast<GuestAddr>(lo));
    if (it != regions_.begin()) --it;
    for (; it != regions_.end() && cursor < hi; ++it) {
        const MappedRegion& mapped = it->second;
        const usize base = static_cast<usize>(mapped.base);
        const usize end = base + mapped.requested_size;
        if (end <= cursor) continue;
        if (base >= hi) break;
        // Gap before this region: unmapped, therefore uncommitted.
        push(cursor, std::min(base, hi), false, MemoryProtection::None);
        cursor = std::max(cursor, base);

        // Walk the region's committed and protection runs together. Both are
        // sorted offset->value maps with an implicit entry at offset 0, so the
        // next boundary is the nearer of the two.
        while (cursor < end && cursor < hi) {
            const usize offset = cursor - base;
            auto c = mapped.committed.upper_bound(offset);
            const bool committed = std::prev(c)->second;
            const usize c_end =
                c == mapped.committed.end() ? end : base + c->first;
            const ProtectionSpan p = protection_span(mapped, offset);
            const usize p_end = base + p.end;
            const usize next = std::min({c_end, p_end, end, hi});
            push(cursor, next, committed, p.protection);
            cursor = next;
        }
    }
    push(cursor, hi, false, MemoryProtection::None);
}

bool GuestMemory::refresh_stack_window(StackWindow& window, GuestAddr rsp,
                                       u64 need_lo, u64 need_hi) noexcept {
    // Off where the hardware does not enforce what the four guest pages of a
    // host page agree on (linear_reconcile_host_pages): every access is then
    // checked in software.
    if (!m_linear_hw_protect || m_linear_check_map == nullptr ||
        m_linear_identity || window.shoot_down == nullptr) {
        return false;
    }
    stack_window::add(window, this);
    if (stack_window::reuse(window, reinterpret_cast<u64>(m_linear_base),
                            need_lo, need_hi)) {
        return true;
    }
    // The reach of one window. A stack region can be large and mostly
    // reserved; a thread that moves further than this refreshes again.
    constexpr u64 kReach = u64{1} << 20;
    std::shared_lock lk(m_regions_mutex);
    u64 lo = 0;
    u64 hi = 0;
    const u64 at = static_cast<u64>(rsp);
    const MappedRegion* const mapped = find_region(rsp);
    if (mapped != nullptr && linear_backs(mapped->base, mapped->requested_size)) {
        const u64 base = static_cast<u64>(mapped->base);
        const usize size = mapped->requested_size;
        // The run around @p offset in which both maps say committed and
        // plain read-write, or an empty one.
        const auto run_at = [&](usize offset, usize& begin, usize& end) {
            const auto next = mapped->committed.upper_bound(offset);
            const auto c = std::prev(next);
            const ProtectionSpan p = protection_span(*mapped, offset);
            begin = std::max(c->first, p.begin);
            end = std::min({next == mapped->committed.end() ? size : next->first,
                            p.end, size});
            return c->second && has_flag(p.protection, MemoryProtection::ReadWrite);
        };
        const usize offset = static_cast<usize>(at - base);
        usize begin = 0;
        usize end = 0;
        if (run_at(offset, begin, end)) {
            usize b = 0;
            usize e = 0;
            while (begin != 0 && offset - begin < kReach &&
                   run_at(begin - 1, b, e)) {
                begin = b;
            }
            while (end < size && end - offset < kReach && run_at(end, b, e)) {
                end = e;
            }
            lo = std::max(base + begin, at < kReach ? 0 : at - kReach) &
                 ~u64{GUEST_PAGE_SIZE - 1};
            lo = std::max(lo, base + begin);
            hi = std::min(base + end, (at + kReach) & ~u64{GUEST_PAGE_SIZE - 1});
        }
    }
    // The bits are read once the range is visible: the code-page and
    // write-watch publishers set theirs and then revoke, without this lock.
    return stack_window::publish(
        window, reinterpret_cast<u64>(m_linear_base), at, lo, hi,
        [](const void* memory, u64 rsp_now, u64& from, u64& to) {
            const auto* const self = static_cast<const GuestMemory*>(memory);
            constexpr u8 kOwes = kLinearCheckHoldsCode | kLinearCheckWatched;
            constexpr u64 kPage = u64{1} << kLinearHostPageShift;
            const auto owes = [&](u64 page) {
                return page >= self->m_linear_check_count ||
                       (__atomic_load_n(&self->m_linear_check_map[page],
                                        __ATOMIC_ACQUIRE) & kOwes) != 0;
            };
            const u64 home = rsp_now >> kLinearHostPageShift;
            if (owes(home)) return false;
            for (u64 page = home; page > (from >> kLinearHostPageShift);) {
                --page;
                if (owes(page)) {
                    from = (page + 1) * kPage;
                    break;
                }
            }
            for (u64 page = home + 1; page * kPage < to; ++page) {
                if (owes(page)) {
                    to = page * kPage;
                    break;
                }
            }
            return true;
        });
}

namespace {

/// Host protection a single committed guest page with @p prot must carry.
///
/// Guest code is never host-executed in the linear model, so PAGE_EXECUTE*
/// contributes read access and nothing more -- PROT_EXEC here would only make
/// a guest's own W^X page host-executable, which nothing consumes.
[[nodiscard]] int linear_guest_page_host_prot(bool committed,
                                              MemoryProtection prot) noexcept {
    if (!committed) return PROT_NONE;
    if (has_flag(prot, MemoryProtection::Write)) return PROT_READ | PROT_WRITE;
    if (has_flag(prot, MemoryProtection::Read) ||
        has_flag(prot, MemoryProtection::Execute)) {
        return PROT_READ;
    }
    return PROT_NONE;  // PAGE_NOACCESS on a committed page
}

/// Whether the host protection above is an EXACT statement of @p prot, so that
/// a hardware fault means a guest access violation and its absence means the
/// guest permits the access.
///
/// Two guest protections have no host equivalent and must keep their software
/// check, or the direct path would silently allow what the guest forbids:
///   * PAGE_EXECUTE with no read -- the host page has to be PROT_READ for
///     anything to work, which grants a read the guest denies.
///   * write without read -- PROT_WRITE alone is not a thing here either.
[[nodiscard]] bool linear_host_prot_is_exact(bool committed,
                                             MemoryProtection prot) noexcept {
    if (!committed) return true;   // PROT_NONE denies everything, exactly
    if (has_flag(prot, MemoryProtection::Read)) return true;
    // No Read: only PAGE_NOACCESS (nothing set) maps exactly, onto PROT_NONE.
    return !has_flag(prot, MemoryProtection::Execute) &&
           !has_flag(prot, MemoryProtection::Write);
}

}  // namespace

// One decision per 16 KiB host page, coalesced into runs so a multi-
// gigabyte uniform commit stays a single mprotect.
struct GuestMemory::LinearHostSpan {
    usize lo;
    usize hi;
    int prot;
    bool owned;       // any committed guest page inside
    bool mixed;       // hardware protection is not exact for every guest page
    bool mixed_read;  // ... and the inexactness can let a READ through
};

void GuestMemory::linear_plan_host_runs(const std::vector<LinearSpan>& spans,
                                        usize guest_lo, usize guest_hi,
                                        usize hp,
                                        std::vector<LinearHostSpan>& host_runs) {
    usize si = 0;
    for (usize page = guest_lo; page < guest_hi; page += hp) {
        const usize page_end = page + hp;
        while (si + 1 < spans.size() && spans[si].hi <= page) ++si;

        // Every host page that falls entirely inside one span reaches the
        // identical decision, so the run they form can be emitted in a
        // single step. Stepping them 16 KiB at a time is what made this
        // loop the single largest CPU cost on both critical-path threads
        // during startup (~18% of the renderer's main thread): V8 reserves
        // its pointer cage at 2x and releases the padding, so one
        // VirtualFree hands this function a ~1 TB range = 68 million
        // iterations that all agree. linear_collect_spans already
        // coalesces, so a span boundary is the only place the decision can
        // change.
        // A/B gate: VITREO_LINEAR_RECONCILE_PAGE_STEP=1 restores the old
        // one-page-at-a-time walk so the same binary can measure both.
        const bool page_step =
            switches::core_memory::linear_reconcile_page_step.enabled();
        usize uniform_to = page_end;
        if (!page_step && !spans.empty() && spans[si].lo <= page &&
            spans[si].hi >= page_end) {
            uniform_to = std::max(
                page_end, std::min(guest_hi, spans[si].hi & ~(hp - 1)));
        }

        bool owned = false;
        bool uniform = true;
        bool have_first = false;
        int first_prot = PROT_NONE;
        int permissive = PROT_NONE;
        // Read-safety is tracked separately from `uniform`: the common
        // disagreement inside a host page is about WRITABILITY, and that
        // cannot make a read unsafe. See kLinearCheckMixedRead.
        bool any_denies_read = false;
        bool read_inexact = false;
        for (usize j = si; j < spans.size() && spans[j].lo < page_end; ++j) {
            if (spans[j].hi <= page) continue;
            owned = owned || spans[j].committed;
            const int p = linear_guest_page_host_prot(spans[j].committed,
                                                      spans[j].prot);
            if (!linear_host_prot_is_exact(spans[j].committed,
                                           spans[j].prot)) {
                uniform = false;
                // The only inexactness this helper reports is "the guest
                // denies read but the host page must grant it" -- execute
                // -only and write-without-read. That is a read hazard by
                // definition.
                read_inexact = true;
            }
            if ((p & PROT_READ) == 0) any_denies_read = true;
            // A run that only clips the page does not by itself make the
            // page mixed; disagreement between runs does.
            if (!have_first) {
                first_prot = p;
                have_first = true;
            } else if (p != first_prot) {
                uniform = false;
            }
            permissive |= p;   // JOIN: NONE < READ < RW
        }

        int prot;
        bool mixed;
        // Reads are unsafe only if hardware would permit one the guest
        // denies: a sub-page that denies read while the page grants it, or
        // a protection whose only inexactness IS "guest denies read".
        bool mixed_read = read_inexact ||
                          (((permissive & PROT_READ) != 0) && any_denies_read);
        // MEM_WRITE_WATCH hardware tracking is the other subsystem that
        // mprotects these pages (arming a clean page PROT_READ). It only
        // runs under identity mapping, which never reaches here, but if it
        // ever did its arming would silently undo this exactness -- so
        // concede the whole range to software checking rather than let two
        // owners fight over the same host page.
        if (!m_linear_hw_protect || write_watch::hardware_traps()) {
            // Legacy model: accessibility is software-only, so every
            // committed host page is RW and every access is checked.
            prot = owned ? (PROT_READ | PROT_WRITE) : PROT_NONE;
            mixed = true;
            // Software-only accessibility: reads are unchecked by hardware
            // here too, so they must keep the software check.
            mixed_read = true;
        } else if (uniform) {
            // Hardware states the guest's protection exactly.
            prot = first_prot;
            mixed = false;
            mixed_read = false;
        } else {
            // No host protection can be right for every guest page inside.
            // Most-permissive plus a software check: most-restrictive would
            // instead deny accesses the guest permits, and PE images make
            // that the common case (4 KiB SectionAlignment puts .rdata and
            // .data in one host page), so a hot store would fault forever.
            prot = permissive;
            mixed = true;
        }
        if (!owned) {
            // Nothing committed: PROT_NONE, and eligible for the discard
            // below. A mixed marking would be meaningless.
            prot = PROT_NONE;
            mixed = !m_linear_hw_protect;
            // PROT_NONE denies every read in hardware, so a load cannot
            // wrongly succeed and needs no software check.
            mixed_read = mixed;
        }

        if (!host_runs.empty() && host_runs.back().hi == page &&
            host_runs.back().prot == prot &&
            host_runs.back().owned == owned &&
            host_runs.back().mixed == mixed &&
            host_runs.back().mixed_read == mixed_read) {
            host_runs.back().hi = uniform_to;
        } else {
            host_runs.push_back({page, uniform_to, prot, owned, mixed,
                                 mixed_read});
        }
        page = uniform_to - hp;   // the loop's += hp lands on uniform_to
    }
}

void GuestMemory::linear_publish_mixed_checks(
    const std::vector<LinearSpan>& spans,
    const std::vector<LinearHostSpan>& host_runs, usize hp) {
    // Each mixed page's per-guest-page read/write bits, before its mixed
    // bit is (re)asserted and before any hardware change: a cold stub
    // that reads them must see this reconcile's state, never one that
    // grants more than the region table now does. Computed per host page
    // -- a run coalesces pages whose DECISION agrees, not whose guest
    // pages agree -- and only for mixed pages, so a terabyte-sized uniform
    // range costs nothing here.
    if (m_linear_subpage_map != nullptr) {
        usize si = 0;
        for (const auto& run : host_runs) {
            if (!run.mixed) continue;
            for (usize page = run.lo; page < run.hi; page += hp) {
                const usize index = page >> kLinearHostPageShift;
                if (index >= m_linear_check_count) break;
                u8 bits = 0;
                for (usize k = 0; k < (hp >> kLinearGuestPageShift); ++k) {
                    const usize g = page + (k << kLinearGuestPageShift);
                    while (si < spans.size() && spans[si].hi <= g) ++si;
                    if (si >= spans.size() || spans[si].lo > g ||
                        !spans[si].committed) {
                        continue;
                    }
                    if (has_flag(spans[si].prot, MemoryProtection::Read)) {
                        bits |= static_cast<u8>(1u << k);
                    }
                    if (has_flag(spans[si].prot, MemoryProtection::Write)) {
                        bits |= static_cast<u8>(0x10u << k);
                    }
                }
                __atomic_store_n(&m_linear_subpage_map[index], bits,
                                 __ATOMIC_RELEASE);
            }
        }
    }
    for (const auto& run : host_runs) {
        if (!run.mixed) continue;
        linear_check_bits_update(
            static_cast<GuestAddr>(run.lo), run.hi - run.lo,
            static_cast<u8>(kLinearCheckMixedProt |
                            (run.mixed_read ? kLinearCheckMixedRead : 0u)),
            /*set=*/true);
        // A page that is mixed for writes but read-safe must have the READ
        // bit CLEARED, not merely left alone: it may carry a stale set bit
        // from an earlier protection state.
        if (!run.mixed_read) {
            linear_check_bits_update(static_cast<GuestAddr>(run.lo),
                                     run.hi - run.lo,
                                     kLinearCheckMixedRead, /*set=*/false);
        }
    }
    std::atomic_thread_fence(std::memory_order_release);
}

void GuestMemory::linear_reconcile_host_pages(GuestAddr guest_addr, usize size,
                                              bool discard_unowned) {
    if (size == 0) {
        return;
    }
    // Clamp to the reservation: linear_host() of an out-of-window address is
    // outside the mmap, and every caller is expected to pre-filter with
    // linear_backs() -- this is the backstop for the one that forgets. Identity
    // (m_linear_base == nullptr) has no window and is exempt.
    if (m_linear_base != nullptr) {
        if (static_cast<usize>(guest_addr) >= m_linear_size) return;
        size = std::min(size, m_linear_size - static_cast<usize>(guest_addr));
    }

    const usize hp = host_page_size();
    const usize guest_lo = static_cast<usize>(guest_addr) & ~(hp - 1);
    const usize range_end = static_cast<usize>(guest_addr) + size;
    const usize guest_hi = (range_end + hp - 1) & ~(hp - 1);

    // The JIT view's decision for these pages is made below from the same
    // spans and bits, and must not interleave with a code-page or write-watch
    // publisher's refresh of the same page (enable_linear_jit_view).
    std::unique_lock<std::mutex> jit_view_lock(m_jit_view_mutex, std::defer_lock);
    if (linear_jit_view_enabled()) jit_view_lock.lock();

    std::vector<LinearSpan> spans;
    linear_collect_spans(guest_lo, guest_hi, spans);

    std::vector<LinearHostSpan> host_runs;
    linear_plan_host_runs(spans, guest_lo, guest_hi, hp, host_runs);

    // Fail closed while the two states disagree. A host page that is GAINING a
    // software check must have its map byte set before its hardware protection
    // is relaxed, or a concurrent thread would take the direct path against
    // hardware that no longer enforces anything. The reverse transition is
    // handled after the mprotects, below.
    if (m_linear_hw_protect && m_linear_check_map != nullptr) {
        linear_publish_mixed_checks(spans, host_runs, hp);
    }

    const auto apply_host_state = [&](usize lo, usize hi, bool committed,
                                      int host_prot) {
        if (lo >= hi) {
            return;
        }
        void* host_range = linear_host(static_cast<GuestAddr>(lo));
        // A dropped span gets its PROT_NONE from the mapping that replaces it.
        const bool drop = !committed && discard_unowned;
        if (!drop && mprotect(host_range, hi - lo, host_prot) != 0) {
            const int protect_error = errno;
            mach_vm_address_t address = reinterpret_cast<mach_vm_address_t>(host_range);
            mach_vm_size_t size = 0;
            vm_region_basic_info_data_64_t info{};
            mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
            mach_port_t object = MACH_PORT_NULL;
            const kern_return_t result = mach_vm_region(
                mach_task_self(), &address, &size, VM_REGION_BASIC_INFO_64,
                reinterpret_cast<vm_region_info_t>(&info), &count, &object);
            if (MACH_PORT_VALID(object)) {
                (void)mach_port_deallocate(mach_task_self(), object);
            }
            std::fprintf(stderr,
                         "[memory] linear host-page reconcile failed "
                         "pid=%d guest=0x%zx size=0x%zx requested=%#x errno=%d "
                         "query=%d region=0x%llx+0x%llx current=%#x max=%#x\n",
                         getpid(), lo, hi - lo, host_prot, protect_error, result,
                         static_cast<unsigned long long>(address),
                         static_cast<unsigned long long>(size),
                         info.protection, info.max_protection);
            return;
        }

        // Release the physical pages of an unowned (freed) host-page span and
        // guarantee they read back as zero when the guest address is later
        // re-committed. MADV_FREE alone is wrong here: it is lazy, so a page
        // reused before the kernel reclaims it still holds its old contents --
        // violating Windows' MEM_COMMIT zero-fill guarantee and producing
        // nondeterministic stale-data corruption (garbage high bits in a
        // reused pointer slot). A
        // fresh MAP_FIXED anonymous PROT_NONE mapping drops the old pages
        // without committing new ones (no OOM risk) and forces the kernel to
        // zero-fill on the next commit+touch. This is host-page granular, so
        // it is only applied to fully-unowned spans (never a 16 KiB page still
        // partly owned by a live 4 KiB allocation).
        if (drop) {
            // Dropping pages here destroys data if the span is wrong by even
            // one host page, and the symptom (a store that executed but reads
            // back zero) looks exactly like a JIT bug. Log the range so a
            // fault can be correlated against it.
            const bool log_drops =
                switches::core_memory::log_linear_drop.enabled();
            if (log_drops) {
                std::fprintf(stderr,
                             "[linear-drop] guest=0x%zx-0x%zx (0x%zx bytes)\n",
                             lo, hi, hi - lo);
            }
            void* r = mmap(host_range, hi - lo, PROT_NONE,
                           MAP_FIXED | MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (r == MAP_FAILED) {
                // The pages stay, so they are emptied here: the caller
                // counts on it (decommit_zeroes).
                if (mprotect(host_range, hi - lo, PROT_READ | PROT_WRITE) == 0) {
                    std::memset(host_range, 0, hi - lo);
                }
                (void)mprotect(host_range, hi - lo, PROT_NONE);
            } else {
                // New pages in the host view; the JIT view still maps the old
                // ones until it is pointed at these.
                linear_jit_view_realias_locked(lo, hi);
            }
        }
    };

    // Apply owned runs before unowned ones. A lock-free reader of a
    // neighbouring live allocation must never see a transient PROT_NONE
    // window, and only the unowned runs can drop physical pages.
    for (const auto& run : host_runs) {
        if (run.owned) apply_host_state(run.lo, run.hi, true, run.prot);
    }
    for (const auto& run : host_runs) {
        if (run.owned) continue;
        // Nothing committed: the JIT view denies it before the host view can
        // drop its pages, so translated code never reaches pages being freed.
        linear_jit_view_protect_locked(run.lo, run.hi, PROT_NONE);
        apply_host_state(run.lo, run.hi, false, run.prot);
    }

    // Only now may a host page STOP requiring a software check: its hardware
    // protection is already exact, so a thread that observes the cleared byte
    // and takes the direct path is enforced by the page itself.
    if (m_linear_hw_protect && m_linear_check_map != nullptr) {
        std::atomic_thread_fence(std::memory_order_release);
        for (const auto& run : host_runs) {
            if (run.mixed) continue;
            // Clears only this owner's bit: a host page holding translated
            // code keeps kLinearCheckHoldsCode however exact its protection is.
            linear_check_bits_update(
                static_cast<GuestAddr>(run.lo), run.hi - run.lo,
                static_cast<u8>(kLinearCheckMixedProt | kLinearCheckMixedRead),
                /*set=*/false);
        }
    }

    // The JIT view last, decided from exactly the state just published (the
    // host protection of a uniform page, the subpage byte of a mixed one, the
    // check byte). Unowned runs were denied before their pages dropped, so a
    // freed terabyte costs nothing here.
    if (linear_jit_view_enabled()) {
        for (const auto& run : host_runs) {
            if (run.owned) linear_jit_view_refresh_locked(run.lo, run.hi);
        }
        (void)linear_jit_view_verify_after_reconcile(guest_lo, guest_hi);
    }
}

} // namespace vitreo
