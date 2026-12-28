// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

#pragma once

/// @file low_image_reserve.hpp
/// @brief Host addresses kept free for a 64-bit executable without relocations.
///
/// Such an executable runs at the base its file names, nearly always
/// 0x140000000, and the JIT view (GuestMemory::enable_linear_jit_view) needs
/// the same addresses of the host. macOS puts its own things there: malloc's
/// arenas from the first one on. So Vitreo's Mach-O has a segment without
/// contents over the range, which the kernel maps before any code runs. It
/// takes no memory, and it stays for the whole life of every process: dyld
/// counts all addresses of a segment as the executable's, so a library that
/// macOS loaded into a part given back (the GPU driver) would not be found.

#include <vitreo/common.hpp>

namespace vitreo::memory {

/// The range the segment covers wherever the kernel slides the executable
/// (by up to 80 MB). The main thread's stack begins 100 MB above its end.
inline constexpr GuestAddr kLowImageFloor = 0x1'1000'0000ull;
inline constexpr GuestAddr kLowImageCeiling = 0x1'5C00'0000ull;

/// Whether [low, high) is reserved in this process. It denies every access.
[[nodiscard]] bool low_image_reserved(GuestAddr low, GuestAddr high) noexcept;

/// Close [low, high) again after its user is done with it.
void low_image_restore(GuestAddr low, GuestAddr high) noexcept;

}  // namespace vitreo::memory
