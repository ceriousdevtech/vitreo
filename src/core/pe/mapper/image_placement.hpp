// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS
// Image base selection against the guest address space's reserved holes

#pragma once

#include "../parser/pe_parser.hpp"
#include "core/memory/guest_memory.hpp"

namespace vitreo::pe {

// ============================================================================
// Image Placement
// ============================================================================

/// Outcome of choosing where an image may be mapped.
///
/// Under identity mapping (the Intel native backend) the guest shares its
/// address space with the host process, so a preferred ImageBase can still
/// belong to the host (dyld, leftover stack if relocation failed). Windows
/// already permits a relocatable image to load elsewhere, so the right
/// response is to rebase, not to fail. An image with no relocation table has
/// no such freedom, and pretending otherwise would map it where its absolute
/// addresses do not point.
struct ImagePlacement {
    /// Chosen guest base; 0 when the image cannot be placed.
    GuestAddr base = 0;
    /// True when @ref base differs from the requested base.
    bool relocated = false;
    /// nullptr on success; otherwise why no base exists. Static storage.
    const char* failure = nullptr;

    [[nodiscard]] bool ok() const noexcept { return failure == nullptr; }
};

/// Pick the guest base for @p pe.
///
/// @param memory      Guest memory whose reserved holes constrain placement.
/// @param pe          Parsed image (SizeOfImage, ImageBase, reloc table).
/// @param preferred   Caller's requested base, or 0 to use `pe.image_base`.
///
/// With no reserved holes recorded -- every translated (ARM) run -- this returns
/// the requested base unchanged, so the existing linear-reservation path is
/// unaffected.
[[nodiscard]] ImagePlacement select_image_base(
    const GuestMemory& memory,
    const ParsedPe& pe,
    GuestAddr preferred = 0) noexcept;

/// Where Windows' address-space layout randomization puts the main image of
/// a process, or 0 when it does not move it.
///
/// A 64-bit executable marked IMAGE_DLLCHARACTERISTICS_DYNAMIC_BASE that kept
/// its relocation table is always mapped away from the base its file names,
/// and PEB.BitField records it (process_startup_state_probe:
/// "loaded_at_file_base=0 ... top16=0x7ff6" with BitField 0x04; the same
/// source linked without DYNAMIC_BASE stays at its file base with BitField
/// 0). Windows uses 0x7FF6'0000'0000 .. 0x7FF8'0000'0000 and draws the base
/// once per boot. Vitreo uses the mirrored range 0x3FF6'0000'0000 ..
/// 0x3FF8'0000'0000, which its direct-access memory window covers (half those
/// addresses under VITREO_JIT_VIEW, whose window is half as large), and
/// derives the base from the image's own header so the same program gets the
/// same base on every run, which keeps translated code reusable.
///
/// 32-bit images are not moved here: their Windows range overlaps addresses
/// Vitreo places its own structures at, and that needs its own work.
[[nodiscard]] GuestAddr aslr_main_image_base(const ParsedPe& pe) noexcept;

/// Whether a process of this executable gets the JIT view (translated code
/// reaches guest memory at the guest address itself; see
/// GuestMemory::enable_linear_jit_view). The view needs every region at or
/// above 1 TiB. That is where Windows puts them for a 64-bit executable that is
/// moved by ASLR and says it handles high addresses (HIGH_ENTROPY_VA); one
/// that does not may rely on low ones and keeps the ordinary layout. An
/// executable that says so but cannot be moved gets the view too, with a part
/// of it at the image's own base (unmovable_image_range).
/// A function of the file and VITREO_JIT_VIEW alone, so a parent and its child
/// agree on it.
[[nodiscard]] bool wants_linear_jit_view(const ParsedPe& pe) noexcept;

/// Where a 64-bit executable that Windows does not move has to lie, when the
/// host keeps that range free for it (core/memory/low_image_reserve.hpp).
/// Empty for every other one. Host pages.
struct UnmovableImageRange {
    GuestAddr low{0};
    GuestAddr high{0};
    [[nodiscard]] explicit operator bool() const noexcept { return low < high; }
};
[[nodiscard]] UnmovableImageRange unmovable_image_range(const ParsedPe& pe) noexcept;

/// Primary TEB of a process of this executable (the primary stack ends there):
/// PRIMARY_TEB_ADDRESS, or the same offset inside the JIT view.
[[nodiscard]] GuestAddr primary_teb_address(const ParsedPe& pe) noexcept;

} // namespace vitreo::pe
