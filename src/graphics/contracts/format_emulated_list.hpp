// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file format_emulated_list.hpp
/// @brief The emulated texel formats: guest encodings Metal has no layout for,
/// kept in a wider native storage format and transcoded on every copy.
///
/// One list generates the PixelFormat enumerators, their format_table storage
/// rows and the codec table (format_emulated.hpp), so the three cannot drift.
/// Like the 4:2:2 formats (format_422.hpp), every copy into the texture
/// decodes guest texels into storage texels and every copy out encodes them
/// (graphics/metal/metal_transcode.mm).
///
/// Columns:
///   name            PixelFormat enumerator
///   mtl             storage MTLPixelFormat (MTLPixelFormat.h value)
///   store_bytes     bytes of one storage texel
///   store_channels  components of the storage texel (format_table
///                   component_count, and the transcoder's write width)
///   codec           EmulatedCodec (format_emulated.hpp)
///   guest_bytes     bytes of one guest texel
///   comp_bytes      bytes of one guest component (0: packed 2:10:10:10 or
///                   sub-byte fields)
///   channels        guest components
///   swap_rb         guest stores B where storage keeps R (BGR orders)
///   is_signed       signed guest integers / normalized values
///   normalized      UNORM / SNORM / SRGB guest values (else integer/scaled)
///   alpha           storage bit pattern a decode writes into alpha when the
///                   guest has none (one in the storage component's type)
///
/// Vulkan formats (VkFormat names) these back are listed beside each row.

// clang-format off
#define VITREO_EMULATED_FORMATS(X)                                                        \
    /* R4G4_UNORM_PACK8: R in bits 4-7, G in 0-3 -> RG8Unorm (30).        */             \
    X(R4G4Unorm_E,          30,  2, 2, R4G4,          1, 0, 2, 0, 0, 1, 0u)              \
    /* R8G8B8_* / B8G8R8_*: three bytes -> RGBA8 (70 unorm, 71 sRGB,      */             \
    /* 72 snorm, 73 uint, 74 sint).                                       */             \
    X(RGB8Unorm_E,          70,  4, 4, ExpandRgb,     3, 1, 3, 0, 0, 1, 0xFFu)           \
    X(RGB8Snorm_E,          72,  4, 4, ExpandRgb,     3, 1, 3, 0, 1, 1, 0x7Fu)           \
    X(RGB8Uint_E,           73,  4, 4, ExpandRgb,     3, 1, 3, 0, 0, 0, 1u)              \
    X(RGB8Sint_E,           74,  4, 4, ExpandRgb,     3, 1, 3, 0, 1, 0, 1u)              \
    X(RGB8Srgb_E,           71,  4, 4, ExpandRgb,     3, 1, 3, 0, 0, 1, 0xFFu)           \
    X(BGR8Unorm_E,          70,  4, 4, ExpandRgb,     3, 1, 3, 1, 0, 1, 0xFFu)           \
    X(BGR8Snorm_E,          72,  4, 4, ExpandRgb,     3, 1, 3, 1, 1, 1, 0x7Fu)           \
    X(BGR8Uint_E,           73,  4, 4, ExpandRgb,     3, 1, 3, 1, 0, 0, 1u)              \
    X(BGR8Sint_E,           74,  4, 4, ExpandRgb,     3, 1, 3, 1, 1, 0, 1u)              \
    X(BGR8Srgb_E,           71,  4, 4, ExpandRgb,     3, 1, 3, 1, 0, 1, 0xFFu)           \
    /* B8G8R8A8_SNORM / _UINT / _SINT: R and B exchanged in RGBA8.        */             \
    X(BGRA8Snorm_E,         72,  4, 4, SwapRb32,      4, 1, 4, 1, 1, 1, 0u)              \
    X(BGRA8Uint_E,          73,  4, 4, SwapRb32,      4, 1, 4, 1, 0, 0, 0u)              \
    X(BGRA8Sint_E,          74,  4, 4, SwapRb32,      4, 1, 4, 1, 1, 0, 0u)              \
    /* B5G6R5_UNORM_PACK16 (B in 11-15) -> B5G6R5Unorm (40, B in 0-4).    */             \
    X(B5G6R5Unorm_E,        40,  2, 3, Swap565,       2, 0, 3, 1, 0, 1, 0u)              \
    /* B5G5R5A1_UNORM_PACK16 -> A1BGR5Unorm (41, = R5G5B5A1).             */             \
    X(B5G5R5A1Unorm_E,      41,  2, 4, Swap5551,      2, 0, 4, 1, 0, 1, 0u)              \
    /* B4G4R4A4_UNORM_PACK16 -> ABGR4Unorm (42, = R4G4B4A4).              */             \
    X(B4G4R4A4Unorm_E,      42,  2, 4, Swap4444,      2, 0, 4, 1, 0, 1, 0u)              \
    /* A2R10G10B10_UINT_PACK32 (B in 0-9) -> RGB10A2Uint (91, R in 0-9).  */             \
    X(A2R10G10B10Uint_E,    91,  4, 4, Swap2101010,   4, 0, 4, 1, 0, 0, 0u)              \
    /* Signed 2:10:10:10 -> RGBA16Snorm (112) / RGBA16Sint (114).         */             \
    X(A2B10G10R10Snorm_E,  112,  8, 4, Signed2101010, 4, 0, 4, 0, 1, 1, 0u)              \
    X(A2B10G10R10Sint_E,   114,  8, 4, Signed2101010, 4, 0, 4, 0, 1, 0, 0u)              \
    X(A2R10G10B10Snorm_E,  112,  8, 4, Signed2101010, 4, 0, 4, 1, 1, 1, 0u)              \
    X(A2R10G10B10Sint_E,   114,  8, 4, Signed2101010, 4, 0, 4, 1, 1, 0, 0u)              \
    /* R16G16B16_*: three halves -> RGBA16 (110 unorm, 112 snorm,         */             \
    /* 113 uint, 114 sint, 115 float).                                    */             \
    X(RGB16Unorm_E,        110,  8, 4, ExpandRgb,     6, 2, 3, 0, 0, 1, 0xFFFFu)         \
    X(RGB16Snorm_E,        112,  8, 4, ExpandRgb,     6, 2, 3, 0, 1, 1, 0x7FFFu)         \
    X(RGB16Uint_E,         113,  8, 4, ExpandRgb,     6, 2, 3, 0, 0, 0, 1u)              \
    X(RGB16Sint_E,         114,  8, 4, ExpandRgb,     6, 2, 3, 0, 1, 0, 1u)              \
    X(RGB16Float_E,        115,  8, 4, ExpandRgb,     6, 2, 3, 0, 1, 0, 0x3C00u)         \
    /* R32G32B32_*: three words -> RGBA32 (123 uint, 124 sint, 125 float).*/             \
    X(RGB32Uint_E,         123, 16, 4, ExpandRgb,    12, 4, 3, 0, 0, 0, 1u)              \
    X(RGB32Sint_E,         124, 16, 4, ExpandRgb,    12, 4, 3, 0, 1, 0, 1u)              \
    X(RGB32Float_E,        125, 16, 4, ExpandRgb,    12, 4, 3, 0, 1, 0, 0x3F800000u)     \
    /* *_USCALED / *_SSCALED: integers read as floats. 8-bit and 10-bit   */             \
    /* values are exact in half (R16Float 25, RG16Float 65, RGBA16Float   */             \
    /* 115); 16-bit values need float (R32Float 55, RG32Float 105,        */             \
    /* RGBA32Float 125).                                                  */             \
    X(R8Uscaled_E,          25,  2, 1, Scaled,        1, 1, 1, 0, 0, 0, 0u)              \
    X(R8Sscaled_E,          25,  2, 1, Scaled,        1, 1, 1, 0, 1, 0, 0u)              \
    X(RG8Uscaled_E,         65,  4, 2, Scaled,        2, 1, 2, 0, 0, 0, 0u)              \
    X(RG8Sscaled_E,         65,  4, 2, Scaled,        2, 1, 2, 0, 1, 0, 0u)              \
    X(RGB8Uscaled_E,       115,  8, 4, Scaled,        3, 1, 3, 0, 0, 0, 0x3C00u)         \
    X(RGB8Sscaled_E,       115,  8, 4, Scaled,        3, 1, 3, 0, 1, 0, 0x3C00u)         \
    X(BGR8Uscaled_E,       115,  8, 4, Scaled,        3, 1, 3, 1, 0, 0, 0x3C00u)         \
    X(BGR8Sscaled_E,       115,  8, 4, Scaled,        3, 1, 3, 1, 1, 0, 0x3C00u)         \
    X(RGBA8Uscaled_E,      115,  8, 4, Scaled,        4, 1, 4, 0, 0, 0, 0u)              \
    X(RGBA8Sscaled_E,      115,  8, 4, Scaled,        4, 1, 4, 0, 1, 0, 0u)              \
    X(BGRA8Uscaled_E,      115,  8, 4, Scaled,        4, 1, 4, 1, 0, 0, 0u)              \
    X(BGRA8Sscaled_E,      115,  8, 4, Scaled,        4, 1, 4, 1, 1, 0, 0u)              \
    X(A2R10G10B10Uscaled_E,115,  8, 4, Scaled,        4, 0, 4, 1, 0, 0, 0u)              \
    X(A2R10G10B10Sscaled_E,115,  8, 4, Scaled,        4, 0, 4, 1, 1, 0, 0u)              \
    X(A2B10G10R10Uscaled_E,115,  8, 4, Scaled,        4, 0, 4, 0, 0, 0, 0u)              \
    X(A2B10G10R10Sscaled_E,115,  8, 4, Scaled,        4, 0, 4, 0, 1, 0, 0u)              \
    X(R16Uscaled_E,         55,  4, 1, Scaled,        2, 2, 1, 0, 0, 0, 0u)              \
    X(R16Sscaled_E,         55,  4, 1, Scaled,        2, 2, 1, 0, 1, 0, 0u)              \
    X(RG16Uscaled_E,       105,  8, 2, Scaled,        4, 2, 2, 0, 0, 0, 0u)              \
    X(RG16Sscaled_E,       105,  8, 2, Scaled,        4, 2, 2, 0, 1, 0, 0u)              \
    X(RGB16Uscaled_E,      125, 16, 4, Scaled,        6, 2, 3, 0, 0, 0, 0x3F800000u)     \
    X(RGB16Sscaled_E,      125, 16, 4, Scaled,        6, 2, 3, 0, 1, 0, 0x3F800000u)     \
    X(RGBA16Uscaled_E,     125, 16, 4, Scaled,        8, 2, 4, 0, 0, 0, 0u)              \
    X(RGBA16Sscaled_E,     125, 16, 4, Scaled,        8, 2, 4, 0, 1, 0, 0u)
// clang-format on
