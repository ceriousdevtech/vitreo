// Media/codec pixel formats, conversion and scaling. Expected values come
// from the format layouts (Learn "Video Subtype GUIDs", "Recommended 8-Bit
// YUV Formats", "10-bit and 16-bit YUV Video Formats", "Uncompressed RGB
// Video Subtypes", TN2162 for v216 / v410) and the ITU-R BT.601-7 / BT.709-6
// / BT.2020-2 equations, computed here independently of the converter; never
// from running it.

#include "media/codec/pixel_convert.hpp"
#include "media/codec/pixel_scale.hpp"

#include <gtest/gtest.h>

#include <cmath>
#include <cstring>
#include <vector>

namespace vitreo::media {
namespace {

using F = PixelFormat;

struct Buf {
    std::vector<u8> bytes;
    PixelImage img;
};

Buf make_buf(F f, u32 w, u32 h, bool bottom_up = false, u32 pad = 0) {
    Buf b;
    const i64 pitch = static_cast<i64>(pixel_min_pitch(f, w) + pad);
    u64 total = 0;
    EXPECT_TRUE(pixel_layout(f, w, h, bottom_up ? -pitch : pitch, nullptr, b.img, &total)) << pixel_format_info(f).name;
    b.bytes.assign(total, 0xCD);
    EXPECT_TRUE(pixel_layout(f, w, h, bottom_up ? -pitch : pitch, b.bytes.data(), b.img, nullptr));
    return b;
}

// ---- test card ---------------------------------------------------------------

constexpr u32 kW = 128, kH = 56;

// Studio-range 8-bit Y'CbCr bar codes (exact at every bit depth: code << (n-8)).
constexpr u8 kYuvBars[8][3] = {{16, 128, 128}, {235, 128, 128}, {81, 90, 240}, {145, 54, 34},
                               {41, 240, 110}, {170, 166, 16}, {210, 16, 146}, {106, 202, 222}};
// RGB cube corners: exact in every RGB format (5, 6, 8, 10 bits, binary16).
constexpr u8 kRgbBars[8][3] = {{0, 0, 0}, {1, 1, 1}, {1, 0, 0}, {0, 1, 0}, {0, 0, 1}, {1, 1, 0}, {0, 1, 1}, {1, 0, 1}};
constexpr u8 kLumaBars[8] = {0, 255, 64, 128, 32, 200, 17, 99};

bool is_luma(F f) { return f == F::L8 || f == F::L16 || f == F::D16; }

/// The card in f's domain: bars (rows 0..23, 16 px each), a horizontal luma
/// ramp (rows 24..39), a vertical one (rows 40..55); alpha 1 / 0 per bar.
PlanarFrame card(F f) {
    const auto& info = pixel_format_info(f);
    PlanarFrame c;
    c.reset(kW, kH, !info.yuv);
    for (u32 y = 0; y < kH; ++y) {
        for (u32 x = 0; x < kW; ++x) {
            const usize i = static_cast<usize>(y) * kW + x;
            const u32 bar = x / 16;
            float v0, v1, v2, a = 1.0f;
            if (is_luma(f)) {
                v0 = (y < 24 ? kLumaBars[bar] : (y < 40 ? x : 4 * (y - 40))) / 255.0f, v1 = 0, v2 = 0;
            } else if (info.yuv) {
                u32 yc = kYuvBars[bar][0], cb = kYuvBars[bar][1], cr = kYuvBars[bar][2];
                if (y >= 24) cb = 128, cr = 128, yc = y < 40 ? 16 + x : 16 + 4 * (y - 40);
                v0 = (yc - 16.0f) / 219.0f, v1 = (cb - 128.0f) / 224.0f, v2 = (cr - 128.0f) / 224.0f;
            } else {
                v0 = kRgbBars[bar][0], v1 = kRgbBars[bar][1], v2 = kRgbBars[bar][2];
                if (y >= 24) {
                    // R ramp in 1/31 steps (exact at 5 bits and up), G/B flat at 1.
                    const u32 k = y < 40 ? x / 4 : (y - 40) * 2;
                    v0 = static_cast<float>(k % 32) / 31.0f, v1 = 1, v2 = 1;
                }
            }
            if (info.alpha && y < 24) a = (bar % 2) ? 0.0f : 1.0f;
            c.c[0][i] = v0, c.c[1][i] = v1, c.c[2][i] = v2, c.c[3][i] = a;
        }
    }
    return c;
}

/// One code value of channel ch in f, in normalised units.
double code_step(F f, u32 ch) {
    const auto& info = pixel_format_info(f);
    if (ch == 3) return 1.0;  // alpha is compared exactly (values 0 / 1)
    if (is_luma(f)) return 1.0 / 255.0;
    if (info.yuv) return ch == 0 ? 1.0 / 219.0 : 1.0 / 224.0;  // one 8-bit step
    if (f == F::A16B16G16R16F) return 1.0 / 1024.0;
    if (f == F::RGB565 && ch == 1) return 1.0 / 63.0;
    return 1.0 / ((1u << info.bits) - 1);
}

TEST(PixelConvert, EveryFormatRoundTripsThroughI444) {
    for (u32 fi = 0; fi < static_cast<u32>(F::Count); ++fi) {
        const F f = static_cast<F>(fi);
        if (f == F::RGB8) continue;  // PixelConvert.Rgb8PaletteNearest
        const auto& info = pixel_format_info(f);
        SCOPED_TRACE(info.name);
        Buf b = make_buf(f, kW, kH, false, 32);
        const PlanarFrame c = card(f);
        ColorSpec spec;
        ASSERT_TRUE(pack_image(c, spec, nullptr, false, b.img));
        PlanarFrame back;
        ASSERT_TRUE(unpack_image(b.img, spec, nullptr, false, back));
        ASSERT_EQ(back.width, kW);
        ASSERT_EQ(back.height, kH);
        ASSERT_EQ(back.rgb, !info.yuv);
        // Y41T / Y42T keep the transparency bit in the luma LSB.
        const bool lsb_alpha = f == F::Y41T || f == F::Y42T;
        double worst_flat = 0, worst_ramp = 0;
        for (u32 y = 0; y < kH; ++y) {
            for (u32 x = 0; x < kW; ++x) {
                const bool flat = y >= 6 && y < 18 && (x % 16) >= 5 && (x % 16) < 11;
                const bool ramp = (y >= 32 && y < 40) || y >= 44;  // YVU9's 4-row chroma reaches 8 rows
                if (!flat && !ramp) continue;
                const usize i = static_cast<usize>(y) * kW + x;
                for (u32 ch = 0; ch < 4; ++ch) {
                    if (ch == 3 && !info.alpha) {
                        EXPECT_EQ(back.c[3][i], 1.0f);
                        continue;
                    }
                    if (ch == 3 && !flat) continue;
                    if (is_luma(f) && ch > 0 && ch < 3) continue;
                    double d = std::fabs(back.c[ch][i] - c.c[ch][i]) / code_step(f, ch);
                    if (lsb_alpha && ch == 0) d = std::max(0.0, d - 1.0);
                    (flat ? worst_flat : worst_ramp) = std::max(flat ? worst_flat : worst_ramp, d);
                }
            }
        }
        EXPECT_LT(worst_flat, 0.01) << "flat colours exact";
        EXPECT_LE(worst_ramp, 1.01) << "ramps within one code value";
    }
}

TEST(PixelConvert, LayoutsFollowLearn) {
    PixelImage im;
    u64 total = 0;
    std::vector<u8> mem(1);
    // NV12 176x144 pitch 192: UV plane after 144 rows, same pitch, 72 rows.
    ASSERT_TRUE(pixel_layout(F::NV12, 176, 144, 192, mem.data(), im, &total));
    EXPECT_EQ(im.plane[1] - im.plane[0], 192 * 144);
    EXPECT_EQ(im.pitch[1], 192);
    EXPECT_EQ(total, 192u * 144 * 3 / 2);
    // YV12: V then U at half pitch.
    ASSERT_TRUE(pixel_layout(F::YV12, 176, 144, 256, mem.data(), im, &total));
    EXPECT_EQ(im.pitch[1], 128);
    EXPECT_EQ(im.plane[2] - im.plane[1], 128 * 72);
    EXPECT_EQ(total, 256u * 144 + 2u * 128 * 72);
    // YVU9: quarter pitch, quarter rows.
    ASSERT_TRUE(pixel_layout(F::YVU9, 176, 144, 176, mem.data(), im, &total));
    EXPECT_EQ(im.pitch[1], 44);
    EXPECT_EQ(total, 176u * 144 + 2u * 44 * 36);
    // Bottom-up RGB32: plane 0 is the last row in memory.
    ASSERT_TRUE(pixel_layout(F::RGB32, 4, 3, -16, mem.data(), im, &total));
    EXPECT_EQ(im.plane[0] - mem.data(), 32);
    EXPECT_FALSE(pixel_layout(F::NV12, 4, 4, -4, mem.data(), im, &total));  // planar is never bottom-up
    EXPECT_EQ(pixel_min_pitch(F::Y41P, 176), 12u * 22);
    EXPECT_EQ(pixel_min_pitch(F::Y210, 175), 8u * 88);
    EXPECT_FALSE(pixel_layout(F::RGB24, 10, 2, 29, mem.data(), im, &total));  // pitch below 3 * w
}

/// BT.601 / BT.709 / BT.2020 Y'CbCr of R'G'B' per the standards' equations.
void ycbcr(double r, double g, double b, double kr, double kb, bool full, u32& y, u32& cb, u32& cr) {
    const double kg = 1 - kr - kb;
    const double ey = kr * r + kg * g + kb * b;
    const double ecb = (b - ey) / (2 * (1 - kb)), ecr = (r - ey) / (2 * (1 - kr));
    if (full) {
        y = static_cast<u32>(std::lround(255 * ey));
        cb = static_cast<u32>(std::lround(255 * ecb + 128));
        cr = static_cast<u32>(std::lround(255 * ecr + 128));
    } else {
        y = static_cast<u32>(std::lround(219 * ey + 16));
        cb = static_cast<u32>(std::lround(224 * ecb + 128));
        cr = static_cast<u32>(std::lround(224 * ecr + 128));
    }
}

TEST(PixelConvert, MatricesAndRangesFollowBt601Bt709Bt2020) {
    struct M {
        ColorSpec::Matrix m;
        double kr, kb;
    };
    const M mats[] = {{ColorSpec::Matrix::BT601, 0.299, 0.114},
                      {ColorSpec::Matrix::BT709, 0.2126, 0.0722},
                      {ColorSpec::Matrix::BT2020, 0.2627, 0.0593}};
    // Colour bars (white, yellow, cyan, green, magenta, red, blue, black) at
    // level 192: an even code, so no full-range chroma lands on a .5 tie.
    constexpr double L = 192.0 / 255.0;
    const double bars[8][3] = {{L, L, L}, {L, L, 0}, {0, L, L}, {0, L, 0}, {L, 0, L}, {L, 0, 0}, {0, 0, L}, {0, 0, 0}};
    for (const auto& mm : mats) {
        for (const bool full : {false, true}) {
            SCOPED_TRACE(testing::Message() << "matrix " << static_cast<int>(mm.m) << " full " << full);
            Buf in = make_buf(F::RGB32, 8, 1), out = make_buf(F::AYUV, 8, 1);
            for (u32 i = 0; i < 8; ++i) {
                const u8 r = static_cast<u8>(std::lround(bars[i][0] * 255)), g = static_cast<u8>(std::lround(bars[i][1] * 255)),
                         b = static_cast<u8>(std::lround(bars[i][2] * 255));
                u8* q = in.img.plane[0] + 4 * i;
                q[0] = b, q[1] = g, q[2] = r, q[3] = 0;
            }
            ConvertParams p;
            p.out.matrix = mm.m;
            p.out.full_range = full;
            ASSERT_TRUE(convert_image(in.img, out.img, p));
            for (u32 i = 0; i < 8; ++i) {
                const u8* q = in.img.plane[0] + 4 * i;
                u32 y, cb, cr;
                ycbcr(q[2] / 255.0, q[1] / 255.0, q[0] / 255.0, mm.kr, mm.kb, full, y, cb, cr);
                const u8* o = out.img.plane[0] + 4 * i;  // V U Y A
                EXPECT_NEAR(o[2], y, 0.0) << "bar " << i;
                EXPECT_NEAR(o[1], cb, 0.0) << "bar " << i;
                EXPECT_NEAR(o[0], cr, 0.0) << "bar " << i;
                EXPECT_EQ(o[3], 255);
            }
            // And back: AYUV -> RGB32 recovers the bars within one code value.
            Buf rgb = make_buf(F::RGB32, 8, 1);
            ConvertParams q;
            q.in = p.out;
            ASSERT_TRUE(convert_image(out.img, rgb.img, q));
            for (u32 k = 0; k < 8; ++k)
                for (u32 c = 0; c < 3; ++c) EXPECT_NEAR(rgb.img.plane[0][4 * k + c], in.img.plane[0][4 * k + c], 1.0);
        }
    }
    // 10-bit studio range scales the 8-bit levels by 4 (P010 black / white).
    Buf rgb = make_buf(F::RGB32, 2, 2), p10 = make_buf(F::P010, 2, 2);
    for (u32 i = 0; i < 4; ++i) std::memset(rgb.img.plane[0] + (i / 2) * rgb.img.pitch[0] + 4 * (i % 2), i % 2 ? 0xFF : 0, 4);
    ConvertParams p;
    ASSERT_TRUE(convert_image(rgb.img, p10.img, p));
    auto rd = [](const u8* q) { return static_cast<u32>(q[0] | (q[1] << 8)); };
    EXPECT_EQ(rd(p10.img.plane[0]) >> 6, 64u);
    EXPECT_EQ(rd(p10.img.plane[0] + 2) >> 6, 940u);
    EXPECT_EQ(rd(p10.img.plane[1]) >> 6, 512u);
}

u32 px(const Buf& b, u32 x, u32 y) {
    const u8* q = b.img.plane[0] + static_cast<i64>(y) * b.img.pitch[0] + 4 * x;
    return static_cast<u32>(q[0]) | (static_cast<u32>(q[1]) << 8) | (static_cast<u32>(q[2]) << 16) |
           (static_cast<u32>(q[3]) << 24);
}
void set_px(Buf& b, u32 x, u32 y, u32 v) {
    u8* q = b.img.plane[0] + static_cast<i64>(y) * b.img.pitch[0] + 4 * x;
    std::memcpy(q, &v, 4);
}

TEST(PixelConvert, RotateMirrorCropBorder) {
    // 4x3 ARGB32 with a distinct colour per pixel (values on the cube corners
    // so no rounding is involved).
    const u32 colours[12] = {0xFF000000, 0xFFFF0000, 0xFF00FF00, 0xFF0000FF, 0xFFFFFF00, 0xFF00FFFF,
                             0xFFFF00FF, 0xFFFFFFFF, 0x00FF0000, 0x0000FF00, 0x000000FF, 0x00FFFFFF};
    Buf in = make_buf(F::ARGB32, 4, 3);
    for (u32 i = 0; i < 12; ++i) set_px(in, i % 4, i / 4, colours[i]);
    auto src = [&](u32 x, u32 y) { return colours[y * 4 + x]; };
    // Clockwise 90: output (x, y) of 3x4 comes from source (y, H-1-x).
    {
        Buf out = make_buf(F::ARGB32, 3, 4);
        ConvertParams p;
        p.rotation = 90;
        ASSERT_TRUE(convert_image(in.img, out.img, p));
        for (u32 y = 0; y < 4; ++y)
            for (u32 x = 0; x < 3; ++x) EXPECT_EQ(px(out, x, y), src(y, 2 - x)) << x << "," << y;
    }
    // 180 and 270.
    {
        Buf out = make_buf(F::ARGB32, 4, 3);
        ConvertParams p;
        p.rotation = 180;
        ASSERT_TRUE(convert_image(in.img, out.img, p));
        for (u32 y = 0; y < 3; ++y)
            for (u32 x = 0; x < 4; ++x) EXPECT_EQ(px(out, x, y), src(3 - x, 2 - y));
        Buf out2 = make_buf(F::ARGB32, 3, 4);
        p.rotation = 270;
        ASSERT_TRUE(convert_image(in.img, out2.img, p));
        for (u32 y = 0; y < 4; ++y)
            for (u32 x = 0; x < 3; ++x) EXPECT_EQ(px(out2, x, y), src(3 - y, x));
    }
    // Mirrors.
    {
        Buf out = make_buf(F::ARGB32, 4, 3);
        ConvertParams p;
        p.mirror_h = true;
        ASSERT_TRUE(convert_image(in.img, out.img, p));
        for (u32 y = 0; y < 3; ++y)
            for (u32 x = 0; x < 4; ++x) EXPECT_EQ(px(out, x, y), src(3 - x, y));
        p.mirror_h = false;
        p.mirror_v = true;
        ASSERT_TRUE(convert_image(in.img, out.img, p));
        for (u32 y = 0; y < 3; ++y)
            for (u32 x = 0; x < 4; ++x) EXPECT_EQ(px(out, x, y), src(x, 2 - y));
    }
    // Crop {1,1,3,3} placed at {2,1,4,3} of a 6x4 output; the rest is the border colour.
    {
        Buf out = make_buf(F::ARGB32, 6, 4);
        ConvertParams p;
        p.src_rect = {1, 1, 3, 3};
        p.dst_rect = {2, 1, 4, 3};
        p.border_argb = 0x80102030;
        ASSERT_TRUE(convert_image(in.img, out.img, p));
        for (u32 y = 0; y < 4; ++y) {
            for (u32 x = 0; x < 6; ++x) {
                const bool inside = x >= 2 && x < 4 && y >= 1 && y < 3;
                EXPECT_EQ(px(out, x, y), inside ? src(x - 1, y) : 0x80102030u) << x << "," << y;
            }
        }
    }
    // Rejected arguments.
    {
        Buf out = make_buf(F::ARGB32, 4, 3);
        ConvertParams p;
        p.rotation = 45;
        EXPECT_FALSE(convert_image(in.img, out.img, p));
        p.rotation = 0;
        p.src_rect = {0, 0, 5, 3};
        EXPECT_FALSE(convert_image(in.img, out.img, p));
        p.src_rect = {2, 0, 2, 3};
        EXPECT_FALSE(convert_image(in.img, out.img, p));
    }
}

TEST(PixelConvert, Rgb8PaletteNearest) {
    PixelPalette pal{};
    for (u32 i = 0; i < 256; ++i) pal[i] = 0xFF000000u | (i << 16) | (i << 8) | i;  // grey ramp
    pal[3] = 0x00FF0000;  // red (B | G << 8 | R << 16)
    pal[5] = 0x000000FF;  // blue
    Buf in = make_buf(F::RGB32, 4, 1);
    set_px(in, 0, 0, 0x00FE0101);  // nearly red -> 3
    set_px(in, 1, 0, 0x00797979);  // grey 121 -> 121
    set_px(in, 2, 0, 0x000203FD);  // nearly blue -> 5
    set_px(in, 3, 0, 0x00000000);  // black -> 0
    Buf out = make_buf(F::RGB8, 4, 1);
    ConvertParams p;
    p.palette_out = &pal;
    ASSERT_TRUE(convert_image(in.img, out.img, p));
    EXPECT_EQ(out.img.plane[0][0], 3);
    EXPECT_EQ(out.img.plane[0][1], 121);
    EXPECT_EQ(out.img.plane[0][2], 5);
    EXPECT_EQ(out.img.plane[0][3], 0);
    // RGB8 input looks each index up.
    Buf rgb = make_buf(F::RGB32, 4, 1);
    ConvertParams q;
    q.palette_in = &pal;
    ASSERT_TRUE(convert_image(out.img, rgb.img, q));
    EXPECT_EQ(px(rgb, 0, 0) & 0xFFFFFF, 0xFF0000u);
    EXPECT_EQ(px(rgb, 1, 0) & 0xFFFFFF, 0x797979u);
    EXPECT_EQ(px(rgb, 2, 0) & 0xFFFFFF, 0x0000FFu);
    // Without a palette RGB8 is refused both ways.
    EXPECT_FALSE(convert_image(out.img, rgb.img, ConvertParams{}));
    EXPECT_FALSE(convert_image(in.img, out.img, ConvertParams{}));
}

TEST(PixelConvert, SameGridCopiesChromaWithoutResampling) {
    // NV12 -> I420 / YV12 keeps every chroma sample (no up/down filter).
    Buf nv = make_buf(F::NV12, 16, 8);
    u32 seed = 7;
    for (auto& b : nv.bytes) b = static_cast<u8>(16 + ((seed = seed * 1103515245 + 12345) >> 16) % 220);
    for (const F f : {F::I420, F::YV12}) {
        Buf o = make_buf(f, 16, 8);
        ASSERT_TRUE(convert_image(nv.img, o.img, ConvertParams{}));
        const u8* up = f == F::YV12 ? o.img.plane[2] : o.img.plane[1];
        const u8* vp = f == F::YV12 ? o.img.plane[1] : o.img.plane[2];
        for (u32 y = 0; y < 4; ++y)
            for (u32 x = 0; x < 8; ++x) {
                EXPECT_EQ(up[y * o.img.pitch[1] + x], nv.img.plane[1][y * nv.img.pitch[1] + 2 * x]);
                EXPECT_EQ(vp[y * o.img.pitch[1] + x], nv.img.plane[1][y * nv.img.pitch[1] + 2 * x + 1]);
            }
        for (u32 y = 0; y < 8; ++y)
            EXPECT_EQ(std::memcmp(o.img.plane[0] + y * o.img.pitch[0], nv.img.plane[0] + y * nv.img.pitch[0], 16), 0);
    }
}

TEST(PixelConvert, ChromaSitingPositions) {
    // A 4:2:2 line with chroma 128, 228 (Cb) up-sampled: co-sited puts 228 on
    // pixel 2 and 178 (the mean) on pixels 1 and 3; the last pixel repeats.
    Buf in = make_buf(F::YUY2, 4, 1);
    const u8 line[8] = {100, 128, 100, 128, 100, 228, 100, 128};
    std::memcpy(in.img.plane[0], line, 8);
    PlanarFrame f;
    ColorSpec cos;
    cos.chroma_siting = 0x4 | 0x1;  // MFVideoChromaSubsampling_MPEG2
    ASSERT_TRUE(unpack_image(in.img, cos, nullptr, false, f));
    const double c0 = 0, c1 = 100.0 / 224;
    EXPECT_NEAR(f.c[1][0], c0, 1e-6);
    EXPECT_NEAR(f.c[1][1], (c0 + c1) / 2, 1e-6);
    EXPECT_NEAR(f.c[1][2], c1, 1e-6);
    EXPECT_NEAR(f.c[1][3], c1, 1e-6);
    // Midway siting (MPEG-1, 0x1): pixel x sits at (x + 0.5) / 2 - 0.5.
    ColorSpec mid;
    mid.chroma_siting = 0x1;
    ASSERT_TRUE(unpack_image(in.img, mid, nullptr, false, f));
    EXPECT_NEAR(f.c[1][0], c0, 1e-6);
    EXPECT_NEAR(f.c[1][1], 0.75 * c0 + 0.25 * c1, 1e-6);
    EXPECT_NEAR(f.c[1][2], 0.25 * c0 + 0.75 * c1, 1e-6);
    EXPECT_NEAR(f.c[1][3], c1, 1e-6);
}

TEST(PixelConvert, VImagePathEqualsPortablePath) {
    const u32 w = 64, h = 36;
    for (const F inf : {F::NV12, F::I420, F::IYUV, F::YV12, F::YUY2, F::UYVY}) {
        for (const F outf : {F::RGB32, F::ARGB32}) {
            for (const auto m : {ColorSpec::Matrix::BT601, ColorSpec::Matrix::BT709, ColorSpec::Matrix::BT2020}) {
                for (const u32 siting : {0u, 0x7u}) {
                    for (const bool bottom_up : {false, true}) {
                        SCOPED_TRACE(testing::Message() << pixel_format_info(inf).name << "->" << pixel_format_info(outf).name
                                                        << " m" << static_cast<int>(m) << " s" << siting << " bu" << bottom_up);
                        Buf in = make_buf(inf, w, h, false, 16);
                        u32 seed = 99;
                        for (auto& b : in.bytes) b = static_cast<u8>(((seed = seed * 1664525 + 1013904223) >> 24));
                        Buf a = make_buf(outf, w, h, bottom_up, 8), b = make_buf(outf, w, h, bottom_up, 8);
                        ConvertParams p;
                        p.in.matrix = m;
                        p.in.chroma_siting = siting;
                        ASSERT_TRUE(vimage_convert(in.img, a.img, p));
                        ASSERT_TRUE(convert_image_portable(in.img, b.img, p));
                        int worst = 0;
                        for (u32 y = 0; y < h; ++y) {
                            const u8* ra = a.img.plane[0] + static_cast<i64>(y) * a.img.pitch[0];
                            const u8* rb = b.img.plane[0] + static_cast<i64>(y) * b.img.pitch[0];
                            for (u32 x = 0; x < 4 * w; ++x) worst = std::max(worst, std::abs(ra[x] - rb[x]));
                        }
                        EXPECT_LE(worst, 1);
                    }
                }
            }
        }
    }
    // No fast path: full range, scaling, rotation, other formats.
    Buf in = make_buf(F::NV12, 16, 16), out = make_buf(F::RGB32, 16, 16), big = make_buf(F::RGB32, 32, 32);
    ConvertParams p;
    p.in.full_range = true;
    EXPECT_FALSE(vimage_convert(in.img, out.img, p));
    EXPECT_FALSE(vimage_convert(in.img, big.img, ConvertParams{}));
    ConvertParams r;
    r.rotation = 90;
    EXPECT_FALSE(vimage_convert(in.img, out.img, r));
    Buf rgb24 = make_buf(F::RGB24, 16, 16);
    EXPECT_FALSE(vimage_convert(in.img, rgb24.img, ConvertParams{}));
}

TEST(PixelScale, LanczosPreservesFlatFieldsAndDc) {
    for (const auto& sz : std::vector<std::array<u32, 4>>{{100, 60, 37, 23}, {37, 23, 100, 60}, {176, 144, 352, 288},
                                                         {64, 64, 64, 32}}) {
        std::vector<float> src(static_cast<usize>(sz[0]) * sz[1], 0.375f), dst(static_cast<usize>(sz[2]) * sz[3]);
        lanczos3_scale(src.data(), sz[0], sz[1], dst.data(), sz[2], sz[3]);
        for (const float v : dst) ASSERT_NEAR(v, 0.375f, 1e-5f);
    }
    // A smooth signal keeps its mean (DC) when scaled.
    const u32 sw = 120, dw = 50;
    std::vector<float> src(sw), dst(dw);
    double mean_in = 0;
    for (u32 i = 0; i < sw; ++i) {
        src[i] = 0.5f + 0.25f * static_cast<float>(std::sin(2 * M_PI * i / sw));
        mean_in += src[i];
    }
    lanczos3_scale(src.data(), sw, 1, dst.data(), dw, 1);
    double mean_out = 0;
    for (const float v : dst) mean_out += v;
    EXPECT_NEAR(mean_out / dw, mean_in / sw, 2e-3);
    // Up-scaling a linear ramp keeps it linear away from the edges.
    std::vector<float> ramp(32), up(64);
    for (u32 i = 0; i < 32; ++i) ramp[i] = static_cast<float>(i);
    lanczos3_scale(ramp.data(), 32, 1, up.data(), 64, 1);
    // (Lanczos-3 reproduces a line to within its 2 % ripple at a 2x ratio.)
    for (u32 o = 8; o < 56; ++o) EXPECT_NEAR(up[o], (o + 0.5) / 2 - 0.5, 0.03) << o;
}

}  // namespace
}  // namespace vitreo::media
