// SPDX-License-Identifier: LGPL-2.1-only

/// @file yuv_convert.hpp
/// @brief Writes a decoded 4:2:0 biplanar picture into the memory layout of
/// a Media Foundation video subtype. Layouts: Learn "Recommended 8-Bit YUV
/// Formats for Video Rendering" (NV12; YV12 = Y, V, U planes with half-pitch
/// chroma; IYUV / I420 = Y, U, V; YUY2 = Y0 U Y1 V; AYUV = V U Y A bytes)
/// and "10-bit and 16-bit YUV Video Formats" (P010 = NV12 with 16-bit
/// little-endian samples, value in bits 15..6; Y210 = YUY2 with 16-bit
/// samples; Y410 = 32-bit U 0-9, Y 10-19, V 20-29, A 30-31).
///
/// Chroma is taken at the nearest 4:2:0 sample: horizontally for 4:4:4
/// targets and vertically (row replication) for the 4:2:2 targets.

#pragma once

#include "media/contracts/video_decoder.hpp"

namespace vitreo::media::codec {

enum class YuvTarget : u8 { Nv12, Yv12, Iyuv, Yuy2, P010, Ayuv, Y210, Y410 };

/// Bytes per row of the luma (or packed) plane at width w with no padding.
[[nodiscard]] u64 yuv_min_pitch(YuvTarget t, u32 w);
/// Bytes of a whole picture of w x h at pitch (plane offsets as yuv_write).
[[nodiscard]] u64 yuv_image_bytes(YuvTarget t, u64 pitch, u32 h);

/// Writes w x h luma samples (w, h no larger than the source). dst is
/// scanline 0 and row r starts at dst + r * pitch (pitch negative for a
/// bottom-up buffer, as IMF2DBuffer::Lock2D reports it). Planar layouts
/// continue the same way: the first chroma plane starts at
/// dst + plane_rows * pitch, with chroma pitch = pitch (NV12, P010) or
/// pitch / 2 (YV12, IYUV). Returns false when w or h exceed the source, w or
/// h is 0, or |pitch| is below yuv_min_pitch.
[[nodiscard]] bool yuv_write(const DecodedImage& src, u32 w, u32 h, YuvTarget t, u8* dst, i64 pitch,
                             u32 plane_rows);

}  // namespace vitreo::media::codec
