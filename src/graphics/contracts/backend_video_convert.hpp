// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file backend_video_convert.hpp
/// @brief One video picture converted between video texture layouts on the
/// GPU (GraphicsBackendDevice::convert_video_planes): the Video Processor
/// MFT's D3D11 mode, owned by the D3D11 / Metal owners.
///
/// The rules are those of the system-memory converter
/// (media/codec/pixel_convert.hpp), so a GPU
/// output equals the CPU one wherever no scaling is involved:
/// - Matrices BT.601 / BT.709 / BT.2020 / SMPTE 240M (Kr, Kb of the ITU-R
///   recommendations); studio-range Y = (219 Y' + 16) 2^(n-8),
///   C = (224 C + 128) 2^(n-8); full-range Y = (2^n - 1) Y',
///   C = (2^n - 1) C + 2^(n-1); RGB is always full range.
/// - Chroma siting as MFVideoChromaSubsampling (Horizontally_Cosited 4,
///   Vertically_Cosited 2, 0 = MPEG-2: horizontally co-sited, vertically
///   midway); up-sampling linear between the two nearest chroma samples,
///   down-sampling the tent of width 2 centred on the chroma sample.
/// - Geometry: the source rectangle, rotated clockwise by `rotation`, then
///   mirrored, fills the destination rectangle; every destination pixel
///   outside it takes the border colour. The scaling filter is bilinear (the
///   CPU path's is Lanczos-3; Windows' is not documented).
/// Layouts (Learn DXGI_FORMAT, "Direct3D 11 video resource formats"):
/// NV12 / P010 are a luma plane and an interleaved CbCr plane at half size
/// (P010: 10 bits in the high bits of 16); AYUV is one R8G8B8A8 texel per
/// pixel holding (V, U, Y, A); YUY2 one R8G8B8A8 texel per pixel pair
/// holding (Y0, U, Y1, V), so its storage is half as wide as the picture.

#include <vitreo/common.hpp>

namespace vitreo::graphics {

class BackendTexture2D;

enum class VideoLayout : u8 {
    Rgb,   ///< B8G8R8A8 / B8G8R8X8 / R10G10B10A2 / R16G16B16A16_FLOAT storage
    Nv12,
    P010,
    Ayuv,
    Yuy2,
};

struct VideoConvertSide {
    BackendTexture2D* texture{nullptr};
    unsigned mip{0};
    unsigned slice{0};
    VideoLayout layout{VideoLayout::Rgb};
    /// The picture's size at `mip` in pixels (a YUY2 texture's storage is
    /// half as wide).
    u32 width{0}, height{0};
    /// left, top, right, bottom in picture pixels.
    i32 rect[4]{};
    /// 0 BT.601, 1 BT.709, 2 BT.2020, 3 SMPTE 240M (YUV layouts).
    u8 matrix{0};
    bool full_range{false};
    u32 chroma_siting{0};
    /// RGB: alpha is not stored (B8G8R8X8): read as 1, written as 1.
    bool opaque{false};
    /// RGB: bits per colour channel (8, 10) or 0 for half floats.
    u32 rgb_bits{8};
};

struct VideoConvertDesc {
    VideoConvertSide src, dst;
    u32 rotation{0};  ///< clockwise degrees: 0, 90, 180, 270
    bool mirror_h{false}, mirror_v{false};
    u32 border_argb{0xFF000000u};  ///< A << 24 | R << 16 | G << 8 | B
};

}  // namespace vitreo::graphics
