// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file host_code_layout.hpp
/// @brief Where a 64-bit guest's Vitreo-owned code lives, and the image that
///        owns it.
///
/// On Windows every byte of code a process reaches through a system DLL's
/// exports lies in a mapped image: kernel32's forwarding exports jump into
/// kernelbase, and a VirtualQuery walk of a fresh process finds no executable
/// MEM_PRIVATE memory at all (module_image_probe on Windows 11:
/// exec_private=0). Vitreo's export veneers jump into the thunk slab, the x64
/// CRT accelerators and the CFG fallback stubs, which were three private
/// executable regions owned by no module.
///
/// On x64 they are one block above the thunk base, and kernelbase's synthetic
/// image is placed directly below it. Its PE header extends SizeOfImage over
/// the block with an executable `fothk` section (the forwarder-thunk section
/// real kernelbase has), so the export targets are MEM_IMAGE pages of
/// kernelbase, as they are on Windows.
///
///   thunk_base - kX64KernelbaseImageSize   kernelbase headers/.edata/.text/.rsrc
///   thunk_base                             thunk slab (ThunkRegistry)
///   thunk_base + kX64AccelOffset           x64 CRT accelerator arena
///   thunk_base + kX64GuardCfStubOffset     CFG fallback stub page
///   thunk_base + kX64HostCodeSpan          end of kernelbase's image

#include <vitreo/common.hpp>

#include <span>

namespace vitreo::winapi {

/// Bytes kernelbase's own synthetic image occupies below the thunk base. Its
/// exports need a few slots; the rest is zero padding up to the slab.
inline constexpr GuestAddr kX64KernelbaseImageSize = 0x100000;

/// The thunk slab's reserved size (ThunkRegistry::kRegionReservedSize). A
/// power of two: vcruntime_interpose finds the accelerator arena from a thunk
/// rip by masking with it.
inline constexpr GuestAddr kX64AccelOffset = 0x200000;
inline constexpr GuestAddr kX64AccelSize = 0x10000;
inline constexpr GuestAddr kX64GuardCfStubOffset = kX64AccelOffset + kX64AccelSize;
inline constexpr GuestAddr kX64GuardCfStubSize = 0x1000;
inline constexpr GuestAddr kX64HostCodeSpan = kX64GuardCfStubOffset + kX64GuardCfStubSize;

static_assert((kX64AccelOffset & (kX64AccelOffset - 1)) == 0);

/// The bytes the thunk slab holds before any thunk is patched: every 16-byte
/// slot is an 8-byte NOP entry sled and 8 bytes of int3 (the dispatch
/// gateway's address). The image file of kernelbase carries the same bytes
/// for its `fothk` section.
inline void fill_thunk_slab_pattern(std::span<Byte> slab) noexcept {
    for (usize i = 0; i < slab.size(); ++i) {
        slab[i] = (i % 16) < 8 ? Byte{0x90} : Byte{0xCC};
    }
}

} // namespace vitreo::winapi
