// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file host_bulk_mapping.hpp
/// @brief Where Vitreo places its own large host mappings.
///
/// On macOS arm64 a mapping placed without a hint goes in the low ~64 GiB:
/// the kernel refuses [64 GiB, 448 GiB) (KERN_NO_SPACE; a hint there moves
/// to 0x70'0000'0000), and the guest linear reservation takes
/// 0x70'0000'0000 up to kHostTopHeadroom below MACH_VM_MAX_ADDRESS
/// (linear_reservation.cpp). Once the low part is full, unhinted mappings
/// spill into that top headroom.
///
/// xzone malloc cannot follow them there. It stores each segment's metadata
/// address in a 31-bit field shifted by the metadata block size
/// (libmalloc xzone_inline_internal.h, _xzm_segment_to_segment_table_entry:
/// `xzm_assert(segment >> XZM_METAPOOL_SEGMENT_BLOCK_SHIFT <
/// XZM_SEGMENT_TABLE_LIMIT_ENTRY)`), and allocates that metadata unhinted
/// (xzm_metapool_alloc). With the low 64 GiB full, the next segment's
/// metadata lands near 0x7eff'xxxx'xxxx and malloc traps the process
/// (`_xzm_segment_table_allocated_at`).
///
/// So Vitreo's own bulk mappings (the JIT code arena, translation store and
/// translation image files, block-cache page maps) start their search at
/// the top headroom, leaving the low 64 GiB to malloc and the system
/// frameworks. A hint is never MAP_FIXED: a hint the kernel cannot honour
/// falls back to its usual placement, so nothing is ever displaced.
///
/// Only arm64. On the native x86_64 backend the guest address is the host
/// address, and the top of the 47-bit space is where 64-bit Windows loads
/// its system DLLs.

#include <vitreo/common.hpp>

#include <mach/mach_vm.h>

namespace vitreo::platform {

/// The host's share at the top of the user address space, above the guest
/// linear reservation.
inline constexpr usize kHostTopHeadroom = usize{1} << 40;

/// The address a bulk host mapping should pass to mmap / mach_vm_map as its
/// (non-fixed) hint: nullptr where there is no such region.
[[nodiscard]] inline void* host_bulk_mapping_hint() noexcept {
#if defined(__aarch64__)
    // The first 1 GiB boundary inside the headroom.
    constexpr uintptr_t kGiB = uintptr_t{1} << 30;
    return reinterpret_cast<void*>(
        (static_cast<uintptr_t>(MACH_VM_MAX_ADDRESS) - kHostTopHeadroom + kGiB - 1) &
        ~(kGiB - 1));
#else
    return nullptr;
#endif
}

}  // namespace vitreo::platform
