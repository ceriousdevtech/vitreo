// The EVR's picture geometry and composition (portable). Expected values from
// Learn MFVideoAspectRatioMode / SetVideoPosition / SetBorderColor /
// MapOutputCoordinateToInputStream, worked by hand below.
#include <gtest/gtest.h>

#include <cstdlib>
#include <vector>

#include "winapi/media/evr/evr_compose.hpp"

using namespace vitreo;
using namespace vitreo::winapi;

namespace {

constexpr EvrNormRect kFull{0, 0, 1, 1};

TEST(EvrCompose, LayoutForEveryAspectMode) {
    // None: the source stretched over the destination.
    auto lay = evr_layout(176, 144, 1, 1, kFull, {0, 0, 320, 240}, kMFVideoARMode_None);
    EXPECT_EQ(lay.video, (EvrRect{0, 0, 320, 240}));
    EXPECT_FALSE(lay.nonlinear);
    // PreservePicture, 176x144 PAR 12:11 = a 4:3 picture: fills 320x240.
    lay = evr_layout(176, 144, 12, 11, kFull, {0, 0, 320, 240}, kMFVideoARMode_PreservePicture);
    EXPECT_EQ(lay.video, (EvrRect{0, 0, 320, 240}));
    EXPECT_NEAR(lay.picture_ar, 4.0f / 3.0f, 1e-5f);
    // 176x144 square pixels = 11:9 into 320x240 (wider): pillarbox,
    // width 240 x 11/9 = 293.3 -> 293, left (320 - 293) / 2 = 13.
    lay = evr_layout(176, 144, 1, 1, kFull, {0, 0, 320, 240}, kMFVideoARMode_PreservePicture);
    EXPECT_EQ(lay.video, (EvrRect{13, 0, 306, 240}));
    // Into 320x400 (taller): letterbox, height 320 x 9/11 = 261.8 -> 262,
    // top (400 - 262) / 2 = 69.
    lay = evr_layout(176, 144, 1, 1, kFull, {0, 0, 320, 400}, kMFVideoARMode_PreservePicture);
    EXPECT_EQ(lay.video, (EvrRect{0, 69, 320, 331}));
    // PreservePixel on square display pixels: PreservePicture's geometry.
    lay = evr_layout(176, 144, 1, 1, kFull, {0, 0, 320, 240}, kMFVideoARMode_PreservePixel);
    EXPECT_EQ(lay.video, (EvrRect{13, 0, 306, 240}));
    lay = evr_layout(176, 144, 1, 1, kFull, {0, 0, 320, 240},
                     kMFVideoARMode_PreservePicture | kMFVideoARMode_PreservePixel);
    EXPECT_EQ(lay.video, (EvrRect{13, 0, 306, 240}));
    // NonLinearStretch: the whole destination, a non-linear column map.
    lay = evr_layout(176, 144, 1, 1, kFull, {0, 0, 320, 240}, kMFVideoARMode_NonLinearStretch);
    EXPECT_EQ(lay.video, (EvrRect{0, 0, 320, 240}));
    EXPECT_TRUE(lay.nonlinear);
    // ... and none when the aspect ratios already agree.
    lay = evr_layout(160, 120, 1, 1, kFull, {0, 0, 320, 240}, kMFVideoARMode_NonLinearStretch);
    EXPECT_FALSE(lay.nonlinear);
    // A destination away from the origin (the probe's 10,20,170,140):
    // 160x120 is 4:3 > 11:9, width 120 x 11/9 = 146.7 -> 147, left 10 + 6.
    lay = evr_layout(176, 144, 1, 1, kFull, {10, 20, 170, 140}, kMFVideoARMode_PreservePicture);
    EXPECT_EQ(lay.video, (EvrRect{16, 20, 163, 140}));
    // The picture is the source rectangle: its middle half of 176x144 is
    // 88x72, still 11:9.
    lay = evr_layout(176, 144, 1, 1, {0.25f, 0.25f, 0.75f, 0.75f}, {0, 0, 320, 240}, kMFVideoARMode_PreservePicture);
    EXPECT_EQ(lay.video, (EvrRect{13, 0, 306, 240}));
    // No type yet (0x0) or an empty destination: video = dest.
    lay = evr_layout(0, 0, 1, 1, kFull, {0, 0, 320, 240}, kMFVideoARMode_PreservePicture);
    EXPECT_EQ(lay.video, (EvrRect{0, 0, 320, 240}));
    lay = evr_layout(176, 144, 1, 1, kFull, {0, 0, 0, 0}, kMFVideoARMode_PreservePicture);
    EXPECT_TRUE(lay.video.empty());
}

TEST(EvrCompose, BorderAndSourceRect) {
    // A 2x2 RGB32 frame (B, G, R, X): red, green / blue, white.
    const u8 px[16] = {0, 0, 255, 0, 0, 255, 0, 0, 255, 0, 0, 0, 255, 255, 255, 0};
    // Square picture into 4x2 with PreservePicture: video columns 1..2.
    auto lay = evr_layout(2, 2, 1, 1, kFull, {0, 0, 4, 2}, kMFVideoARMode_PreservePicture);
    ASSERT_EQ(lay.video, (EvrRect{1, 0, 3, 2}));
    std::vector<u8> out;
    i32 w = 0, h = 0;
    evr_compose(px, 2, 2, 8, kFull, lay, 0x00332211u /* COLORREF bb=33 gg=22 rr=11 */, out, w, h);
    ASSERT_EQ(w, 4);
    ASSERT_EQ(h, 2);
    const auto at = [&](i32 x, i32 y) { return &out[(static_cast<usize>(y) * 4u + static_cast<usize>(x)) * 4u]; };
    for (i32 y = 0; y < 2; ++y) {
        for (i32 x : {0, 3}) {
            EXPECT_EQ(at(x, y)[0], 0x11);
            EXPECT_EQ(at(x, y)[1], 0x22);
            EXPECT_EQ(at(x, y)[2], 0x33);
            EXPECT_EQ(at(x, y)[3], 255);
        }
    }
    // One output pixel per source pixel: exact colours, R G B A order.
    EXPECT_EQ((std::vector<u8>(at(1, 0), at(1, 0) + 4)), (std::vector<u8>{255, 0, 0, 255}));
    EXPECT_EQ((std::vector<u8>(at(2, 0), at(2, 0) + 4)), (std::vector<u8>{0, 255, 0, 255}));
    EXPECT_EQ((std::vector<u8>(at(1, 1), at(1, 1) + 4)), (std::vector<u8>{0, 0, 255, 255}));
    EXPECT_EQ((std::vector<u8>(at(2, 1), at(2, 1) + 4)), (std::vector<u8>{255, 255, 255, 255}));
    // A source rectangle selecting the bottom-right pixel fills the video.
    const EvrNormRect br{0.5f, 0.5f, 1, 1};
    lay = evr_layout(2, 2, 1, 1, br, {0, 0, 2, 2}, kMFVideoARMode_None);
    evr_compose(px, 2, 2, 8, br, lay, 0, out, w, h);
    for (usize i = 0; i < out.size(); i += 4) {
        EXPECT_EQ(out[i], 255);
        EXPECT_EQ(out[i + 1], 255);
        EXPECT_EQ(out[i + 2], 255);
    }
    // No frame: the border alone.
    evr_compose(nullptr, 0, 0, 0, kFull, evr_layout(2, 2, 1, 1, kFull, {0, 0, 3, 1}, 0), 0x000000FFu, out, w, h);
    ASSERT_EQ(out.size(), 12u);
    EXPECT_EQ(out[0], 255);
    EXPECT_EQ(out[1], 0);
}

TEST(EvrCompose, PositionMapperInverse) {
    // Pillarboxed 11:9 in 320x240: video 13..306.
    const auto lay = evr_layout(176, 144, 1, 1, kFull, {0, 0, 320, 240}, kMFVideoARMode_PreservePicture);
    float x = -1, y = -1;
    ASSERT_TRUE(evr_map_position(lay, kFull, 0.5f, 0.5f, x, y));
    EXPECT_NEAR(x, (160.0f - 13.0f) / 293.0f, 1e-5f);
    EXPECT_NEAR(y, 0.5f, 1e-5f);
    ASSERT_TRUE(evr_map_position(lay, kFull, 13.0f / 320.0f, 0, x, y));
    EXPECT_NEAR(x, 0.0f, 1e-5f);
    EXPECT_NEAR(y, 0.0f, 1e-5f);
    // In the pillar: outside [0, 1].
    ASSERT_TRUE(evr_map_position(lay, kFull, 0.0f, 1.0f, x, y));
    EXPECT_LT(x, 0.0f);
    EXPECT_NEAR(y, 1.0f, 1e-5f);
    // Through a source rectangle: the output's middle is the source's middle.
    const EvrNormRect half{0.25f, 0.25f, 0.75f, 0.75f};
    const auto lay2 = evr_layout(176, 144, 1, 1, half, {0, 0, 176, 144}, kMFVideoARMode_None);
    ASSERT_TRUE(evr_map_position(lay2, half, 0.5f, 0.5f, x, y));
    EXPECT_NEAR(x, 0.5f, 1e-5f);
    EXPECT_NEAR(y, 0.5f, 1e-5f);
    ASSERT_TRUE(evr_map_position(lay2, half, 0.0f, 0.0f, x, y));
    EXPECT_NEAR(x, 0.25f, 1e-5f);
    // Non-linear: the centre maps to the centre, the map is monotonic and
    // reaches the edges at the edges.
    const auto nl = evr_layout(176, 144, 1, 1, kFull, {0, 0, 320, 240}, kMFVideoARMode_NonLinearStretch);
    ASSERT_TRUE(nl.nonlinear);
    float prev = -1;
    for (int i = 0; i <= 32; ++i) {
        ASSERT_TRUE(evr_map_position(nl, kFull, static_cast<float>(i) / 32.0f, 0.5f, x, y));
        EXPECT_GT(x, prev);
        prev = x;
    }
    ASSERT_TRUE(evr_map_position(nl, kFull, 0.5f, 0.5f, x, y));
    EXPECT_NEAR(x, 0.5f, 1e-5f);
    ASSERT_TRUE(evr_map_position(nl, kFull, 0.0f, 0.5f, x, y));
    EXPECT_NEAR(x, 0.0f, 1e-5f);
    ASSERT_TRUE(evr_map_position(nl, kFull, 1.0f, 0.5f, x, y));
    EXPECT_NEAR(x, 1.0f, 1e-5f);
    // No video area: false.
    EXPECT_FALSE(evr_map_position(evr_layout(176, 144, 1, 1, kFull, {0, 0, 0, 0}, 0), kFull, 0.5f, 0.5f, x, y));
}


// ---- IMFVideoProcessor deinterlacing and noise filtering (dxva2api.h
// DXVA2_DeinterlaceTech_*, DXVA2_NoiseFilterTech_MosquitoNoise) ----------

std::vector<u8> grey_picture(i32 w, i32 h, u8 (*value)(i32 x, i32 y)) {
    std::vector<u8> px(static_cast<usize>(w) * static_cast<usize>(h) * 4);
    for (i32 y = 0; y < h; ++y)
        for (i32 x = 0; x < w; ++x) {
            u8* q = px.data() + (static_cast<usize>(y) * static_cast<usize>(w) + static_cast<usize>(x)) * 4;
            q[0] = q[1] = q[2] = value(x, y);
            q[3] = 0xff;
        }
    return px;
}
u8 at(const std::vector<u8>& px, i32 w, i32 x, i32 y) {
    return px[(static_cast<usize>(y) * static_cast<usize>(w) + static_cast<usize>(x)) * 4];
}

TEST(EvrVideoProcessing, BobVerticalStretchKeepsTheFirstFieldAndInterpolatesTheOther) {
    // Top field rows 0, 2, 4, 6 = 0, 40, 80, 120; bottom field rows = 255 (a
    // second, different moment).
    auto px = grey_picture(4, 8, [](i32, i32 y) -> u8 { return (y & 1) ? 255 : static_cast<u8>(20 * y); });
    evr_deinterlace(px, 4, 8, kDXVA2_DeinterlaceTech_BOBVerticalStretch, false);
    for (i32 y = 0; y < 8; y += 2) EXPECT_EQ(at(px, 4, 1, y), 20 * y) << y;
    EXPECT_EQ(at(px, 4, 1, 1), 20);   // (0 + 40) / 2
    EXPECT_EQ(at(px, 4, 1, 5), 100);  // (80 + 120) / 2
    EXPECT_EQ(at(px, 4, 1, 7), 120);  // the last row repeats its neighbour
    EXPECT_EQ(px[3], 0xff);           // alpha untouched
    // Bottom field first: the odd rows stay, the even ones are rebuilt.
    auto b = grey_picture(4, 8, [](i32, i32 y) -> u8 { return (y & 1) ? static_cast<u8>(20 * y) : 7; });
    evr_deinterlace(b, 4, 8, kDXVA2_DeinterlaceTech_BOBVerticalStretch, true);
    EXPECT_EQ(at(b, 4, 0, 0), 20);  // the first row repeats row 1
    EXPECT_EQ(at(b, 4, 0, 2), 40);  // (20 + 60) / 2
    EXPECT_EQ(at(b, 4, 0, 3), 60);
}

TEST(EvrVideoProcessing, LineReplicateCopiesTheRowAbove) {
    auto px = grey_picture(2, 4, [](i32, i32 y) -> u8 { return (y & 1) ? 255 : static_cast<u8>(10 + y); });
    evr_deinterlace(px, 2, 4, kDXVA2_DeinterlaceTech_BOBLineReplicate, false);
    EXPECT_EQ(at(px, 2, 0, 1), 10);
    EXPECT_EQ(at(px, 2, 0, 3), 12);
}

TEST(EvrVideoProcessing, PixelAdaptiveWeavesStillAreasAndInterpolatesMovingOnes) {
    // Left half still (both fields carry the same vertical ramp), right half
    // moving (the bottom field differs from its top neighbours: combing).
    auto px = grey_picture(8, 8, [](i32 x, i32 y) -> u8 {
        if (x < 4) return static_cast<u8>(10 * y);
        return (y & 1) ? 250 : 20;
    });
    const auto still = px;
    evr_deinterlace(px, 8, 8, kDXVA2_DeinterlaceTech_PixelAdaptive, false);
    for (i32 y = 0; y < 8; ++y)
        for (i32 x = 0; x < 4; ++x) EXPECT_EQ(at(px, 8, x, y), at(still, 8, x, y)) << x << "," << y;
    EXPECT_EQ(at(px, 8, 6, 3), 20);  // interpolated from rows 2 and 4
    EXPECT_EQ(at(px, 8, 6, 2), 20);  // the kept field never changes
}

TEST(EvrVideoProcessing, NoDeinterlaceTechniqueLeavesTheFrameWoven) {
    auto px = grey_picture(2, 4, [](i32, i32 y) -> u8 { return (y & 1) ? 255 : 0; });
    const auto before = px;
    evr_deinterlace(px, 2, 4, 0, false);
    EXPECT_EQ(px, before);
}

TEST(EvrVideoProcessing, MosquitoNoiseFilterSmoothsFlatAreasAndKeepsEdges) {
    // Flat 100 with +-4 ringing on the left, a hard edge to 220 at x = 8.
    auto px = grey_picture(16, 8, [](i32 x, i32 y) -> u8 {
        if (x >= 8) return 220;
        return static_cast<u8>(((x + y) & 1) ? 104 : 96);
    });
    auto off = px;
    evr_noise_filter(off, 16, 8, 0.0, 0.0);
    EXPECT_EQ(off, px);  // level 0: no filtering
    evr_noise_filter(px, 16, 8, 0.87, 0.87);
    const int ripple = std::abs(static_cast<int>(at(px, 16, 3, 3)) - 100);
    EXPECT_LT(ripple, 2);                // ringing reduced from 4
    EXPECT_EQ(at(px, 16, 8, 3), 220);    // the edge's other side keeps its value
    EXPECT_EQ(at(px, 16, 12, 3), 220);
    EXPECT_LT(std::abs(static_cast<int>(at(px, 16, 7, 3)) - 100), 5);  // no bleed across the edge
}

} // namespace
