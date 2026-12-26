// SPDX-License-Identifier: LGPL-2.1-only

/// @file vimage_pixel_convert.mm
/// @brief vImage fast path of media::convert_image: 8-bit studio-range
/// 4:2:0 (NV12, I420, IYUV, YV12) and 4:2:2 (YUY2, UYVY) to RGB32 / ARGB32
/// at the same size with no crop, rotation or mirror. The chroma is
/// up-sampled by the portable code (media::chroma_upsample_u8, the
/// positions MF_MT_VIDEO_CHROMA_SITING gives, kept at 16 bits), then
/// vImageConvert_444AYpCbCr16ToARGB8888 applies the BT.601 / BT.709 /
/// BT.2020 matrix ("faithfully rounded", Conversion.h), so the result equals
/// convert_image_portable within one code value (PixelConvert.
/// VImagePathEqualsPortablePath). vImage's own 4:2:0 / 4:2:2 entry points
/// are not used: Conversion.h says they assume centred chroma siting only.

#include "media/codec/pixel_convert.hpp"

#include <Accelerate/Accelerate.h>

#include <vector>

namespace vitreo::media {

namespace {

bool fast_input(PixelFormat f) {
    switch (f) {
        case PixelFormat::NV12: case PixelFormat::I420: case PixelFormat::IYUV: case PixelFormat::YV12:
        case PixelFormat::YUY2: case PixelFormat::UYVY: return true;
        default: return false;
    }
}

bool whole(const PixelRect& r, u32 w, u32 h) {
    return (r.left == 0 && r.top == 0 && r.right == 0 && r.bottom == 0) ||
           (r == PixelRect{0, 0, static_cast<i32>(w), static_cast<i32>(h)});
}

}  // namespace

bool vimage_convert(const PixelImage& in, const PixelImage& out, const ConvertParams& p) {
    if (!fast_input(in.format)) return false;
    if (out.format != PixelFormat::RGB32 && out.format != PixelFormat::ARGB32) return false;
    if (in.width != out.width || in.height != out.height || in.width == 0 || in.height == 0) return false;
    if (p.rotation != 0 || p.mirror_h || p.mirror_v || p.in.full_range) return false;
    if (!whole(p.src_rect, in.width, in.height) || !whole(p.dst_rect, out.width, out.height)) return false;
    const auto& info = pixel_format_info(in.format);
    for (u32 i = 0; i < info.planes; ++i)
        if (!in.plane[i]) return false;
    if (!out.plane[0]) return false;

    const u32 w = in.width, h = in.height;
    const usize pitch16 = static_cast<usize>(w) * 4;  // u16s a row: A Y' Cb Cr
    std::vector<u16> ayuv(pitch16 * h);
    const u32 cw = (w + info.chroma_div_x - 1) / info.chroma_div_x;
    const u32 ch = (h + info.chroma_div_y - 1) / info.chroma_div_y;
    const u32 siting = p.in.chroma_siting;
    const bool il = p.interlaced;
    switch (in.format) {
        case PixelFormat::NV12:
            chroma_upsample_u8(in.plane[1], cw, ch, in.pitch[1], 2, ayuv.data() + 2, w, h, pitch16, 4, 2, 2, siting, il);
            chroma_upsample_u8(in.plane[1] + 1, cw, ch, in.pitch[1], 2, ayuv.data() + 3, w, h, pitch16, 4, 2, 2, siting,
                               il);
            break;
        case PixelFormat::I420: case PixelFormat::IYUV: case PixelFormat::YV12: {
            const bool v_first = in.format == PixelFormat::YV12;
            const u8* up = v_first ? in.plane[2] : in.plane[1];
            const u8* vp = v_first ? in.plane[1] : in.plane[2];
            const i64 upi = v_first ? in.pitch[2] : in.pitch[1], vpi = v_first ? in.pitch[1] : in.pitch[2];
            chroma_upsample_u8(up, cw, ch, upi, 1, ayuv.data() + 2, w, h, pitch16, 4, 2, 2, siting, il);
            chroma_upsample_u8(vp, cw, ch, vpi, 1, ayuv.data() + 3, w, h, pitch16, 4, 2, 2, siting, il);
            break;
        }
        default: {
            const bool uyvy = in.format == PixelFormat::UYVY;
            chroma_upsample_u8(in.plane[0] + (uyvy ? 0 : 1), cw, ch, in.pitch[0], 4, ayuv.data() + 2, w, h, pitch16, 4,
                               2, 1, siting, il);
            chroma_upsample_u8(in.plane[0] + (uyvy ? 2 : 3), cw, ch, in.pitch[0], 4, ayuv.data() + 3, w, h, pitch16, 4,
                               2, 1, siting, il);
            break;
        }
    }
    const bool packed = in.format == PixelFormat::YUY2 || in.format == PixelFormat::UYVY;
    const u32 yoff = in.format == PixelFormat::UYVY ? 1 : 0;
    for (u32 y = 0; y < h; ++y) {
        const u8* r = in.plane[0] + static_cast<i64>(y) * in.pitch[0];
        u16* d = ayuv.data() + static_cast<usize>(y) * pitch16;
        for (u32 x = 0; x < w; ++x) {
            d[4 * x] = 0xFFFF;
            d[4 * x + 1] = static_cast<u16>((packed ? r[2 * x + yoff] : r[x]) << 8);
        }
    }

    float kr = 0.299f, kb = 0.114f;
    if (p.in.matrix == ColorSpec::Matrix::BT709) kr = 0.2126f, kb = 0.0722f;
    else if (p.in.matrix == ColorSpec::Matrix::BT2020) kr = 0.2627f, kb = 0.0593f;
    else if (p.in.matrix == ColorSpec::Matrix::SMPTE240M) kr = 0.212f, kb = 0.087f;
    const float kg = 1.0f - kr - kb;
    // Conversion.h: R = Yp*Y + Cr_R*Cr, G = Yp*Y + Cb_G*Cb + Cr_G*Cr, B = Yp*Y + Cb_B*Cb
    // over the normalised signals the pixel range defines (the G terms are
    // negative, as in kvImage_YpCbCrToARGBMatrix_ITU_R_601_4).
    const vImage_YpCbCrToARGBMatrix m{1.0f, 2.0f * (1.0f - kr), -2.0f * (1.0f - kr) * kr / kg,
                                      -2.0f * (1.0f - kb) * kb / kg, 2.0f * (1.0f - kb)};
    // Studio range at 16 bits: the 8-bit levels times 256.
    const vImage_YpCbCrPixelRange range{16 * 256, 128 * 256, 235 * 256, 240 * 256, 65535, 0, 65535, 0};
    vImage_YpCbCrToARGB conv;
    if (vImageConvert_YpCbCrToARGB_GenerateConversion(&m, &range, &conv, kvImage444AYpCbCr16, kvImageARGB8888,
                                                      kvImageNoFlags) != kvImageNoError)
        return false;
    vImage_Buffer src{ayuv.data(), h, w, pitch16 * sizeof(u16)};
    // The output may be bottom-up (negative pitch): convert row by row then.
    const uint8_t bgra[4] = {3, 2, 1, 0};
    if (out.pitch[0] > 0) {
        vImage_Buffer dst{out.plane[0], h, w, static_cast<size_t>(out.pitch[0])};
        if (vImageConvert_444AYpCbCr16ToARGB8888(&src, &dst, &conv, bgra, kvImageNoFlags) != kvImageNoError) return false;
    } else {
        for (u32 y = 0; y < h; ++y) {
            vImage_Buffer s1{ayuv.data() + static_cast<usize>(y) * pitch16, 1, w, pitch16 * sizeof(u16)};
            vImage_Buffer d1{out.plane[0] + static_cast<i64>(y) * out.pitch[0], 1, w, static_cast<size_t>(4) * w};
            if (vImageConvert_444AYpCbCr16ToARGB8888(&s1, &d1, &conv, bgra, kvImageDoNotTile) != kvImageNoError)
                return false;
        }
    }
    // Opaque alpha (the inputs carry none; RGB32's fourth byte is written 0xFF like the portable path).
    for (u32 y = 0; y < h; ++y) {
        u8* r = out.plane[0] + static_cast<i64>(y) * out.pitch[0];
        for (u32 x = 0; x < w; ++x) r[4 * x + 3] = 0xFF;
    }
    return true;
}

}  // namespace vitreo::media
