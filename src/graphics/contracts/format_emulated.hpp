// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

#include "graphics/contracts/format_converter.hpp"

#include <vitreo/common.hpp>

/// @file format_emulated.hpp
/// @brief How each emulated format's guest texels map onto storage texels.
///
/// The rows come from VITREO_EMULATED_FORMATS (format_emulated_list.hpp);
/// graphics/metal/metal_transcode.mm executes the codecs on the GPU timeline.

namespace vitreo::graphics {

enum class EmulatedCodec : u8 {
    None,
    /// Three guest components (comp_bytes each) -> four storage components;
    /// alpha written as `alpha`. swap_rb exchanges R and B (B8G8R8).
    ExpandRgb,
    /// Bytes 0 and 2 exchanged (B8G8R8A8 snorm/uint/sint over RGBA8).
    SwapRb32,
    /// 16-bit fields at bits 0-4 and 11-15 exchanged.
    Swap565,
    /// 5-bit fields at bits 1-5 and 11-15 exchanged (alpha in bit 0).
    Swap5551,
    /// 4-bit fields at bits 4-7 and 12-15 exchanged (alpha in 0-3).
    Swap4444,
    /// 10-bit fields at bits 0-9 and 20-29 exchanged.
    Swap2101010,
    /// One byte, R in bits 4-7 and G in 0-3 -> RG8 (x 17 per channel).
    R4G4,
    /// Signed 2:10:10:10 -> 16-bit snorm (value / 511, alpha / 1) or sint.
    Signed2101010,
    /// Integer components read as floats: half storage for 8- and 10-bit,
    /// float storage for 16-bit (comp_bytes 0: packed 2:10:10:10).
    Scaled,
};

struct EmulatedFormat {
    EmulatedCodec codec{EmulatedCodec::None};
    u8 guest_bytes{0};
    u8 comp_bytes{0};
    u8 channels{0};
    bool swap_rb{false};
    bool is_signed{false};
    bool normalized{false};
    u32 alpha{0};
    u8 store_bytes{0};
    u8 store_channels{0};
};

[[nodiscard]] inline constexpr EmulatedFormat emulated_format(PixelFormat format) noexcept {
    switch (format) {
#define VITREO_EMULATED_CODEC(name, mtl, store_bytes, store_channels, codec, guest_bytes, comp_bytes,   \
                              channels, swap_rb, is_signed, normalized, alpha)                         \
    case PixelFormat::name:                                                                             \
        return {EmulatedCodec::codec, guest_bytes, comp_bytes, channels, (swap_rb) != 0,                \
                (is_signed) != 0, (normalized) != 0, alpha, store_bytes, store_channels};
        VITREO_EMULATED_FORMATS(VITREO_EMULATED_CODEC)
#undef VITREO_EMULATED_CODEC
    default:
        return {};
    }
}

[[nodiscard]] inline constexpr bool is_emulated_storage(PixelFormat format) noexcept {
    return emulated_format(format).codec != EmulatedCodec::None;
}

} // namespace vitreo::graphics
