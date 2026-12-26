// SPDX-License-Identifier: LGPL-2.1-only
//
// A decoded picture exposes the IOSurface VideoToolbox wrote it into, and
// that surface's memory holds the coded extent (host fact measured, plan
// decision 2): VT returns a CVPixelBuffer of the display size whose extended
// pixels (CVPixelBufferGetExtendedPixels) reach the coded size, picture at
// the origin. Pictures are CPU-locked (CVPixelBufferLockBaseAddress) only
// when their pixels are read.
//
// Apple sources: CoreVideo CVPixelBufferGetIOSurface,
// CVPixelBufferGetExtendedPixels, CVPixelBufferLockBaseAddress; IOSurface
// IOSurfaceGetID, IOSurfaceGetPlaneCount, IOSurfaceGetPixelFormat,
// IOSurfaceGetBaseAddressOfPlane, IOSurfaceGetAllocSize.

#include "media/mf_test_media.hpp"

#include "media/apple/vt_video_decoder.hpp"
#include "media/contracts/video_decoder.hpp"

#import <CoreVideo/CoreVideo.h>
#import <IOSurface/IOSurface.h>

#include <gtest/gtest.h>

using namespace vitreo;
using namespace vitreo::media;
using vitreo::mediatest::cached;
using vitreo::mediatest::EsStream;

namespace {

constexpr i64 kFrameHns = 333333;

std::vector<DecodedPicture> decode_first_pictures(const std::string& name, usize n) {
    const EsStream& s = cached(name);
    auto d = create_video_decoder(name.rfind("hevc", 0) == 0 ? VideoCodec::Hevc : VideoCodec::H264);
    std::vector<DecodedPicture> out;
    for (usize i = 0; i < s.aus.size() && out.size() < n; ++i) {
        VideoInput in;
        in.annexb = std::span<const u8>(s.bytes.data() + s.aus[i].offset, s.aus[i].size);
        in.pts = s.aus[i].pts;
        in.dts = s.aus[i].dts;
        in.duration = kFrameHns;
        in.has_pts = in.has_dts = in.has_duration = true;
        in.index = i;
        EXPECT_EQ(d->decode(in), DecodeStatus::Accepted);
        while (d->output_due() && out.size() < n)
            if (auto p = d->next_output(true)) out.push_back(std::move(*p));
    }
    d->drain();
    while (d->output_due() && out.size() < n)
        if (auto p = d->next_output(true)) out.push_back(std::move(*p));
    return out;
}

TEST(VtSurface, CodedExtentLivesInTheSurface) {
    // Decision 2: 176x144 H.264 codes 192x144, 1920x1080 codes 1920x1088,
    // HEVC 176x144 codes 176x144; VT's surface memory holds the coded extent.
    struct Case { const char* stream; u32 coded_w, coded_h; } cases[] = {
        {"h264_a", 192, 144}, {"h264_1080", 1920, 1088}, {"hevc_a", 176, 144}, {"hevc_1080", 1920, 1088}};
    for (const auto& c : cases) {
        SCOPED_TRACE(c.stream);
        auto pics = decode_first_pictures(c.stream, 1);
        ASSERT_EQ(pics.size(), 1u);
        const DecodedImage& img = *pics[0].image;
        ASSERT_NE(img.native_surface(), nullptr);
        auto surf = static_cast<IOSurfaceRef>(img.native_surface());
        EXPECT_EQ(img.surface_id(), u64{IOSurfaceGetID(surf)});
        EXPECT_NE(img.surface_id(), 0u);
        EXPECT_EQ(pics[0].format.coded_width, c.coded_w);
        EXPECT_EQ(pics[0].format.coded_height, c.coded_h);
        EXPECT_EQ(img.surface_extent_width(), c.coded_w);
        EXPECT_EQ(img.surface_extent_height(), c.coded_h);
        // The allocation really holds the coded extent: plane 1 starts past
        // coded_h rows of plane 0, and the allocation ends past plane 1's
        // coded_h / 2 rows.
        ASSERT_EQ(IOSurfaceGetPlaneCount(surf), 2u);
        const auto base = reinterpret_cast<uintptr_t>(IOSurfaceGetBaseAddress(surf));
        const auto off1 = reinterpret_cast<uintptr_t>(IOSurfaceGetBaseAddressOfPlane(surf, 1)) - base;
        const usize bpr0 = IOSurfaceGetBytesPerRowOfPlane(surf, 0);
        const usize bpr1 = IOSurfaceGetBytesPerRowOfPlane(surf, 1);
        EXPECT_GE(bpr0, usize{c.coded_w});
        EXPECT_GE(off1, bpr0 * (c.coded_h - 1) + c.coded_w);
        EXPECT_GE(IOSurfaceGetAllocSize(surf), off1 + bpr1 * (c.coded_h / 2 - 1) + c.coded_w);
    }
}

TEST(VtSurface, NoCpuLockWithoutPlaneAccess) {
    const u64 before = apple::vt_cpu_locks();
    auto pics = decode_first_pictures("h264_a", 4);
    ASSERT_EQ(pics.size(), 4u);
    for (const auto& p : pics) {
        EXPECT_NE(p.image->native_surface(), nullptr);
        (void)p.image->width();
        (void)p.image->bytes_per_sample();
        (void)p.image->surface_extent_width();
    }
    EXPECT_EQ(apple::vt_cpu_locks(), before);
    const u8* y = pics[0].image->plane(0);
    EXPECT_NE(y, nullptr);
    EXPECT_EQ(apple::vt_cpu_locks(), before + 1);
    (void)pics[0].image->plane(1);
    (void)pics[0].image->pitch(0);
    EXPECT_EQ(apple::vt_cpu_locks(), before + 1);  // one lock per image
    // The lazily locked plane reads the same picture the eager lock did.
    EXPECT_EQ(mediatest::read_barcode(y, pics[0].image->pitch(0), pics[0].image->width(), false), 0);
}

TEST(VtSurface, Main10SurfaceIsX420) {
    auto pics = decode_first_pictures("hevc_main10", 1);
    ASSERT_EQ(pics.size(), 1u);
    EXPECT_EQ(pics[0].image->bytes_per_sample(), 2);
    ASSERT_NE(pics[0].image->native_surface(), nullptr);
    const OSType f = IOSurfaceGetPixelFormat(static_cast<IOSurfaceRef>(pics[0].image->native_surface()));
    EXPECT_TRUE(f == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange ||
                f == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange);
    EXPECT_EQ(pics[0].image->surface_extent_width(), 176u);
    EXPECT_EQ(pics[0].image->surface_extent_height(), 144u);
}

TEST(VtSurface, SurfaceOutlivesTheDecoder) {
    std::shared_ptr<const DecodedImage> img;
    {
        auto pics = decode_first_pictures("hevc_a", 1);
        ASSERT_EQ(pics.size(), 1u);
        img = pics[0].image;
    }
    ASSERT_NE(img->native_surface(), nullptr);
    EXPECT_EQ(IOSurfaceGetID(static_cast<IOSurfaceRef>(img->native_surface())), img->surface_id());
    EXPECT_EQ(mediatest::read_barcode(img->plane(0), img->pitch(0), img->width(), false), 0);
}

}  // namespace
