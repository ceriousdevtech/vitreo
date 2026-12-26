// SPDX-License-Identifier: LGPL-2.1-only

/// @file pixel_convert.hpp
/// @brief Conversion between any two pixel_formats.hpp formats: unpack to a
/// 4:4:4 float intermediate (Y'CbCr or R'G'B', with alpha), colour matrix,
/// crop, rotation, mirror, Lanczos-3 scale, border fill, pack.
///
/// The formulas (no value is taken from Windows):
/// - Matrices: ITU-R BT.601-7 (Kr 0.299, Kb 0.114), BT.709-6 (0.2126,
///   0.0722), BT.2020-2 (0.2627, 0.0593), SMPTE 240M (0.212, 0.087):
///   Y' = Kr R' + Kg G' + Kb B',
///   Cb = (B' - Y') / (2 (1 - Kb)), Cr = (R' - Y') / (2 (1 - Kr)).
/// - Quantisation at n bits: studio range Y = (219 Y' + 16) 2^(n-8),
///   C = (224 C + 128) 2^(n-8) (BT.601 / BT.709 / BT.2020 tables); full
///   range Y = (2^n - 1) Y', C = (2^n - 1) C + 2^(n-1) (BT.2100 "full").
///   RGB is always full range. L8 / L16 / D16 are full-range luma.
/// - Chroma siting (MF_MT_VIDEO_CHROMA_SITING, MFVideoChromaSubsampling):
///   Horizontally_Cosited (4) puts a chroma sample on every div-th luma
///   sample, otherwise it sits midway between them; Vertically_Cosited (2)
///   likewise vertically. 0 (unknown) is the MPEG-2 default (horizontally
///   co-sited, vertically midway). Up-sampling interpolates linearly between
///   the two nearest chroma samples; down-sampling is the tent filter of
///   width div centred on the chroma sample. Interlaced pictures resample
///   chroma within each field.
/// - Rounding to nearest, clamping to the code range.

#pragma once

#include "media/codec/pixel_formats.hpp"

#include <array>
#include <vector>

namespace vitreo::media {

struct ColorSpec {
    enum class Matrix : u8 { BT601, BT709, BT2020, SMPTE240M };
    Matrix matrix = Matrix::BT601;
    bool full_range = false;  ///< YUV formats only
    u32 chroma_siting = 0;    ///< MFVideoChromaSubsampling flags; 0 = MPEG-2 default
};

/// Palette entries as MF_MT_PALETTE stores them (MFARGB: blue, green, red,
/// alpha bytes), read as little-endian u32: B | G << 8 | R << 16 | A << 24.
using PixelPalette = std::array<u32, 256>;

struct ConvertParams {
    ColorSpec in, out;
    PixelRect src_rect;  ///< in input pixels; all zero = the whole input
    PixelRect dst_rect;  ///< in output pixels; all zero = the whole output
    u32 rotation = 0;    ///< clockwise degrees applied to the source rectangle: 0, 90, 180, 270
    bool mirror_h = false, mirror_v = false;  ///< applied after the rotation
    u32 border_argb = 0xFF000000u;            ///< A << 24 | R << 16 | G << 8 | B, outside dst_rect
    const PixelPalette* palette_in = nullptr;   ///< RGB8 input
    const PixelPalette* palette_out = nullptr;  ///< RGB8 output (nearest entry)
    bool interlaced = false;  ///< chroma resampled per field
};

/// 4:4:4 intermediate. rgb: c[0..2] = R', G', B' in 0..1; otherwise Y' in
/// 0..1 and Cb, Cr in -0.5..0.5. c[3] = alpha 0..1. Planes are width x height.
struct PlanarFrame {
    u32 width = 0, height = 0;
    bool rgb = false;
    std::array<std::vector<float>, 4> c;
    void reset(u32 w, u32 h, bool is_rgb);
};

[[nodiscard]] bool unpack_image(const PixelImage& in, const ColorSpec& spec, const PixelPalette* palette,
                                bool interlaced, PlanarFrame& out);
/// The frame must be width x height of out and in out's domain (rgb or not).
[[nodiscard]] bool pack_image(const PlanarFrame& f, const ColorSpec& spec, const PixelPalette* palette,
                              bool interlaced, const PixelImage& out);
void frame_to_rgb(PlanarFrame& f, ColorSpec::Matrix m);
void frame_to_yuv(PlanarFrame& f, ColorSpec::Matrix m);

/// Converts in into out. Returns false for an unknown format, a missing
/// plane, an empty or out-of-picture source rectangle, an empty destination
/// rectangle, a rotation other than 0/90/180/270, or RGB8 without a palette.
/// On Apple builds a vImage fast path (media/apple) runs first where it
/// exists; its result equals convert_image_portable within one code value.
[[nodiscard]] bool convert_image(const PixelImage& in, const PixelImage& out, const ConvertParams& p);
[[nodiscard]] bool convert_image_portable(const PixelImage& in, const PixelImage& out, const ConvertParams& p);

/// The fast path (media/apple/vimage_pixel_convert.mm on Apple builds):
/// returns false when it has none for these arguments.
[[nodiscard]] bool vimage_convert(const PixelImage& in, const PixelImage& out, const ConvertParams& p);

/// 8-bit chroma up-sampling at the positions unpack_image uses (shared with
/// the fast path): src is cw x ch, src_step bytes between samples and
/// src_pitch between rows; dst is w x h u16 samples (the 8-bit code times
/// 256, rounded) dst_step u16s apart, dst_pitch u16s a row.
void chroma_upsample_u8(const u8* src, u32 cw, u32 ch, i64 src_pitch, u32 src_step, u16* dst, u32 w, u32 h,
                        usize dst_pitch, u32 dst_step, u32 div_x, u32 div_y, u32 siting, bool interlaced);

}  // namespace vitreo::media
