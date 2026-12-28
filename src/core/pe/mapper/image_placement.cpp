// SPDX-License-Identifier: LGPL-2.1-only

/// @file image_placement.cpp
/// @brief Choosing an image base that clears the reserved holes.

#include "image_placement.hpp"

#include "core/memory/low_image_reserve.hpp"
#include "core/base/runtime_shared_switches.hpp"
#include "core/pe/loader/teb_setup.hpp"

#include <vitreo/common.hpp>

#include <cstdlib>

namespace vitreo::pe {

namespace {

/// Windows allocation granularity. Every image base is a multiple of it, and
/// VirtualQuery/VirtualAlloc semantics assume it, so a rebased image must stay
/// aligned even though the holes are only page-aligned.
constexpr GuestAddr kAllocGranularity = 0x10000;

/// Highest address a 32-bit guest image may occupy. Windows gives a 32-bit
/// process a 2 GiB user space by default; the top 64 KiB is the no-access
/// region. Placing an image above this would hand the guest a pointer it
/// cannot form.
constexpr GuestAddr kWin32UserSpaceEnd = 0x7FFF0000;

/// Above 4 GiB the host occupancy scan records nothing, so the only bound
/// that matters for a Win64 image is arithmetic overflow.
constexpr GuestAddr kWin64UserSpaceEnd = 0x0000'7FFF'FFFF'0000ull;

} // namespace

ImagePlacement select_image_base(const GuestMemory& memory,
                                 const ParsedPe& pe,
                                 GuestAddr preferred) noexcept {
    ImagePlacement out{};

    if (pe.size_of_image == 0) {
        out.failure = "image has a zero SizeOfImage";
        return out;
    }
    const usize size = static_cast<usize>(
        align_up<GuestAddr>(pe.size_of_image, GuestAddr{0x1000}));

    const GuestAddr requested = (preferred != 0) ? preferred : pe.image_base;
    if (!memory.overlaps_reserved_hole(requested, size)) {
        out.base = requested;
        return out;
    }

    // The preferred base is inside memory the host owns. Only a relocatable
    // image can be moved; without a .reloc table its absolute addresses are
    // baked in, and loading it anywhere else would be silent corruption.
    if (!pe.has_relocations()) {
        out.failure =
            "preferred image base is occupied by the host and the image has "
            "no relocation table";
        return out;
    }

    const GuestAddr limit = pe.is_64bit ? kWin64UserSpaceEnd
                                        : kWin32UserSpaceEnd;

    // next_address_clear_of_holes() answers at page granularity; re-aligning
    // to the allocation granularity can push the candidate back into the next
    // hole, so iterate until the two agree. Holes are coalesced and the
    // candidate only ever moves forward, so this terminates.
    GuestAddr candidate = align_up<GuestAddr>(requested, kAllocGranularity);
    for (;;) {
        if (candidate > limit || size > limit - candidate) {
            out.failure =
                "no address clear of host-owned memory fits the image";
            return out;
        }
        const GuestAddr next =
            memory.next_address_clear_of_holes(candidate, size);
        if (next == candidate) break;
        const GuestAddr aligned = align_up<GuestAddr>(next, kAllocGranularity);
        if (aligned < next) {   // wrapped
            out.failure =
                "no address clear of host-owned memory fits the image";
            return out;
        }
        candidate = aligned;
    }

    out.base = candidate;
    out.relocated = (candidate != requested);
    return out;
}

namespace {

/// Windows moves a relocatable 64-bit executable that carries DYNAMIC_BASE.
bool moved_by_aslr(const ParsedPe& pe) noexcept {
    constexpr u16 kDynamicBase = 0x0040;
    constexpr u16 kRelocsStripped = 0x0001;
    return pe.is_64bit && (pe.dll_characteristics & kDynamicBase) != 0 &&
           (pe.characteristics & kRelocsStripped) == 0 && pe.has_relocations() &&
           pe.size_of_image != 0;
}

} // namespace

UnmovableImageRange unmovable_image_range(const ParsedPe& pe) noexcept {
    if (!pe.is_64bit || pe.size_of_image == 0 || moved_by_aslr(pe) ||
        pe.image_base < memory::kLowImageFloor || pe.image_base >= memory::kLowImageCeiling ||
        pe.size_of_image > memory::kLowImageCeiling - pe.image_base ||
        (pe.image_base & (kAllocGranularity - 1)) != 0) {
        return {};
    }
    return {pe.image_base,
            pe.image_base + align_up<GuestAddr>(pe.size_of_image, kAllocGranularity)};
}

bool wants_linear_jit_view(const ParsedPe& pe) noexcept {
    constexpr u16 kHighEntropyVa = 0x0020;
    return (moved_by_aslr(pe) || unmovable_image_range(pe)) &&
           (pe.dll_characteristics & kHighEntropyVa) != 0 &&
           switches::runtime_shared::jit_view.read_now();
}

GuestAddr primary_teb_address(const ParsedPe& pe) noexcept {
    return wants_linear_jit_view(pe) ? kLinearJitViewLow + PRIMARY_TEB_ADDRESS
                                     : PRIMARY_TEB_ADDRESS;
}

GuestAddr aslr_main_image_base(const ParsedPe& pe) noexcept {
    if (!moved_by_aslr(pe)) return 0;
    // Windows uses 0x7FF6'0000'0000 .. 0x7FF8'0000'0000. Vitreo mirrors it
    // one bit lower: the guest-base reservation that gives direct memory
    // access covers the first 2^46 bytes (a 47-bit host cannot back more),
    // and an image above it would send every access to its own code and data
    // through the checked path. (Its system DLLs sit lower still, where every
    // process has them: core/memory/x64_high_arena.hpp.)
    // Diagnostic: VITREO_MAIN_IMAGE_BASE=<hex> places every relocatable
    // 64-bit executable at that (64 KB aligned) base instead.
    if (const char* forced = std::getenv("VITREO_MAIN_IMAGE_BASE");
        forced != nullptr && forced[0] != '\0') {
        const GuestAddr want = std::strtoull(forced, nullptr, 16);
        if (want != 0 && (want & (kAllocGranularity - 1)) == 0) return want;
    }
    // The JIT view halves the window, and the range moves with its end.
    const GuestAddr window = wants_linear_jit_view(pe)
                                 ? GuestAddr{kLinearJitViewMaxWindow}
                                 : 0x0000'4000'0000'0000ull;
    const GuestAddr range_start = window - 0xA'0000'0000ull;
    constexpr GuestAddr kRangeSize = 0x2'0000'0000ull;
    const GuestAddr size = align_up<GuestAddr>(pe.size_of_image, kAllocGranularity);
    if (size >= kRangeSize) return 0;
    const u64 slots = (kRangeSize - size) / kAllocGranularity;
    // FNV-1a over the header fields that identify the build.
    u64 hash = 0xcbf29ce484222325ull;
    for (const u64 value : {pe.image_base, static_cast<u64>(pe.entry_point_rva),
                            static_cast<u64>(pe.size_of_image),
                            static_cast<u64>(pe.size_of_headers),
                            static_cast<u64>(pe.section_alignment)}) {
        for (u32 shift = 0; shift < 64; shift += 8) {
            hash ^= (value >> shift) & 0xFFu;
            hash *= 0x100000001b3ull;
        }
    }
    const GuestAddr base = range_start + (hash % slots) * kAllocGranularity;
    // An image whose file already names this exact base is not "moved".
    return base == pe.image_base ? base + kAllocGranularity : base;
}

} // namespace vitreo::pe
