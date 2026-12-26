// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_metal_surface_texture.mm
/// @brief GraphicsBackendDevice::create_texture_2d_over_surface on the real
///        Metal backend: NV12 / P010 planes that ARE an IOSurface's planes,
///        at a coded size inside the surface's allocation, and the refusals.
///
/// Surfaces are CVPixelBuffers made here with extended pixels (the shape
/// VideoToolbox returns: tests/media/test_vt_surface.mm) and filled on the CPU.

#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>

#include <gtest/gtest.h>

#include "graphics/contracts/backend_device.hpp"
#include "graphics/metal/metal_device.hpp"
#include "graphics/metal/metal_submit_queue.hpp"

#include <chrono>
#include <functional>
#include <thread>
#include <memory>
#include <vector>

using namespace vitreo;
using namespace vitreo::graphics;

namespace {

using Fill = std::function<u16(u32 plane, u32 x, u32 y, u32 c)>;  // c: 0 luma / Cb, 1 Cr

u16 fill_y_eq_x_plus_y(u32 plane, u32 x, u32 y, u32 c) {
    return plane == 0 ? static_cast<u16>((x + y) & 0xFF) : static_cast<u16>((x * 3 + y * 5 + c * 7) & 0xFF);
}
u16 fill_zero(u32, u32, u32, u32) { return 0; }

struct PixelBuffer {
    CVPixelBufferRef pb{nullptr};
    ~PixelBuffer() { if (pb) CVPixelBufferRelease(pb); }
};

// A 4:2:0 biplanar buffer of w x h with extended pixels to the right / bottom;
// every byte of the allocation's rows (extension included) filled from fill.
std::shared_ptr<PixelBuffer> make_pixel_buffer(OSType format, u32 w, u32 h, u32 ext_right, u32 ext_bottom,
                                               const Fill& fill) {
    auto out = std::make_shared<PixelBuffer>();
    NSDictionary* attrs = @{
        (id)kCVPixelBufferIOSurfacePropertiesKey : @{},
        (id)kCVPixelBufferMetalCompatibilityKey : @YES,
        (id)kCVPixelBufferExtendedPixelsRightKey : @(ext_right),
        (id)kCVPixelBufferExtendedPixelsBottomKey : @(ext_bottom),
    };
    if (CVPixelBufferCreate(kCFAllocatorDefault, w, h, format, (__bridge CFDictionaryRef)attrs, &out->pb) !=
        kCVReturnSuccess)
        return nullptr;
    const bool ten = format == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange;
    CVPixelBufferLockBaseAddress(out->pb, 0);
    for (u32 p = 0; p < 2; ++p) {
        auto* base = static_cast<u8*>(CVPixelBufferGetBaseAddressOfPlane(out->pb, p));
        const usize bpr = CVPixelBufferGetBytesPerRowOfPlane(out->pb, p);
        const u32 rows = p ? (h + ext_bottom) / 2 : h + ext_bottom;
        const u32 cols = p ? (w + ext_right) / 2 : w + ext_right;
        for (u32 y = 0; y < rows; ++y)
            for (u32 x = 0; x < cols; ++x)
                for (u32 c = 0; c < (p ? 2u : 1u); ++c) {
                    const u16 v = fill(p, x, y, c);
                    const usize at = y * bpr + (usize{x} * (p ? 2u : 1u) + c) * (ten ? 2u : 1u);
                    if (ten) {
                        const u16 hi = static_cast<u16>(v << 8);  // value in the high bits
                        base[at] = static_cast<u8>(hi & 0xFF);
                        base[at + 1] = static_cast<u8>(hi >> 8);
                    } else {
                        base[at] = static_cast<u8>(v);
                    }
                }
    }
    CVPixelBufferUnlockBaseAddress(out->pb, 0);
    return out;
}

BackendTexture2DDesc planar_desc(PixelFormat f, u32 w, u32 h) {
    BackendTexture2DDesc d{};
    d.width = w;
    d.height = h;
    d.pixel_format = f;
    d.shader_resource = true;
    return d;
}

IOSurfaceRef surface_of(const PixelBuffer& b) { return CVPixelBufferGetIOSurface(b.pb); }

// The texture's contiguous layout (Learn DXGI_FORMAT NV12: Y rows, then CbCr rows at the same pitch).
std::vector<u8> read_all(BackendTexture2D& t, u32 bytes_per_sample) {
    const u32 pitch = t.desc().width * bytes_per_sample;
    std::vector<u8> out(usize{pitch} * (t.desc().height + t.desc().height / 2));
    EXPECT_TRUE(t.readback(0, out.data(), pitch));
    return out;
}

GraphicsBackendDevice& device() { return MetalDevice::instance(); }

TEST(MetalSurfaceTexture, Nv12PlanesAliasTheSurface) {
    // 192x144 NV12 over a 176x144 buffer with 16 extended columns (H.264 176x144's shape).
    auto pb = make_pixel_buffer(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, 176, 144, 16, 0, fill_y_eq_x_plus_y);
    ASSERT_NE(pb, nullptr);
    auto tex = device().create_texture_2d_over_surface(planar_desc(PixelFormat::NV12, 192, 144), surface_of(*pb), pb);
    ASSERT_NE(tex, nullptr);
    EXPECT_EQ(tex->surface_id(), u64{IOSurfaceGetID(surface_of(*pb))});
    EXPECT_EQ(tex->desc().width, 192u);
    EXPECT_EQ(tex->shared_handle(), 0u);  // not a Vitreo shared texture
    const auto bytes = read_all(*tex, 1);
    EXPECT_EQ(bytes[100 * 192 + 40], (40 + 100) & 0xFF);
    EXPECT_EQ(bytes[20 * 192 + 191], fill_y_eq_x_plus_y(0, 191, 20, 0));  // an extended column
    const usize chroma = usize{192} * 144;
    EXPECT_EQ(bytes[chroma + 10 * 192 + 2 * 10 + 0], fill_y_eq_x_plus_y(1, 10, 10, 0));
    EXPECT_EQ(bytes[chroma + 10 * 192 + 2 * 10 + 1], fill_y_eq_x_plus_y(1, 10, 10, 1));
    EXPECT_EQ(bytes[chroma + 71 * 192 + 2 * 95 + 1], fill_y_eq_x_plus_y(1, 95, 71, 1));
    // The chroma plane is a view of its own.
    EXPECT_NE(tex->view_plane(PixelFormat::RG8Unorm), nullptr);
}

TEST(MetalSurfaceTexture, WritesThroughTheSurfaceAreSeenByTheTexture) {
    auto pb = make_pixel_buffer(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, 64, 32, 0, 0, fill_zero);
    auto tex = device().create_texture_2d_over_surface(planar_desc(PixelFormat::NV12, 64, 32), surface_of(*pb), pb);
    ASSERT_NE(tex, nullptr);
    CVPixelBufferLockBaseAddress(pb->pb, 0);
    static_cast<u8*>(CVPixelBufferGetBaseAddressOfPlane(pb->pb, 0))[5 * CVPixelBufferGetBytesPerRowOfPlane(pb->pb, 0) + 7] = 201;
    CVPixelBufferUnlockBaseAddress(pb->pb, 0);
    EXPECT_EQ(read_all(*tex, 1)[5 * 64 + 7], 201);  // no copy was taken at creation
}

TEST(MetalSurfaceTexture, CodedHeightBeyondThePlaneExtentInsideTheAllocation) {
    auto pb = make_pixel_buffer(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, 1920, 1080, 0, 8, fill_y_eq_x_plus_y);
    ASSERT_NE(pb, nullptr);
    auto tex = device().create_texture_2d_over_surface(planar_desc(PixelFormat::NV12, 1920, 1088), surface_of(*pb), pb);
    ASSERT_NE(tex, nullptr);
    const auto bytes = read_all(*tex, 1);
    EXPECT_EQ(bytes[usize{1087} * 1920 + 33], fill_y_eq_x_plus_y(0, 33, 1087, 0));  // an extended row
    EXPECT_EQ(bytes[usize{1920} * 1088 + usize{543} * 1920 + 2 * 5 + 1], fill_y_eq_x_plus_y(1, 5, 543, 1));
}

TEST(MetalSurfaceTexture, RefusesSurfaceSmallerThanTheCodedSize) {
    auto pb = make_pixel_buffer(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, 1920, 1080, 0, 0, fill_zero);
    ASSERT_NE(pb, nullptr);
    EXPECT_EQ(device().create_texture_2d_over_surface(planar_desc(PixelFormat::NV12, 1920, 1104), surface_of(*pb), pb),
              nullptr);
    EXPECT_EQ(device().create_texture_2d_over_surface(planar_desc(PixelFormat::NV12, 2048, 1080), surface_of(*pb), pb),
              nullptr);
}

TEST(MetalSurfaceTexture, RefusesWrongFormatAndPlaneCountAndShape) {
    auto nv12 = make_pixel_buffer(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, 64, 32, 0, 0, fill_zero);
    // P010 description over a '420v' surface.
    EXPECT_EQ(device().create_texture_2d_over_surface(planar_desc(PixelFormat::P010, 64, 32), surface_of(*nv12), nv12),
              nullptr);
    // A non-planar description.
    EXPECT_EQ(device().create_texture_2d_over_surface(planar_desc(PixelFormat::BGRA8Unorm, 64, 32), surface_of(*nv12), nv12),
              nullptr);
    // Odd width.
    EXPECT_EQ(device().create_texture_2d_over_surface(planar_desc(PixelFormat::NV12, 63, 32), surface_of(*nv12), nv12),
              nullptr);
    // Usage the zero-copy form cannot carry.
    auto rt = planar_desc(PixelFormat::NV12, 64, 32);
    rt.render_target = true;
    EXPECT_EQ(device().create_texture_2d_over_surface(rt, surface_of(*nv12), nv12), nullptr);
    auto shared = planar_desc(PixelFormat::NV12, 64, 32);
    shared.shareable = true;
    EXPECT_EQ(device().create_texture_2d_over_surface(shared, surface_of(*nv12), nv12), nullptr);
    // A one-plane BGRA surface.
    CVPixelBufferRef bgra = nullptr;
    NSDictionary* attrs = @{(id)kCVPixelBufferIOSurfacePropertiesKey : @{}};
    ASSERT_EQ(CVPixelBufferCreate(kCFAllocatorDefault, 64, 32, kCVPixelFormatType_32BGRA, (__bridge CFDictionaryRef)attrs,
                                  &bgra),
              kCVReturnSuccess);
    EXPECT_EQ(device().create_texture_2d_over_surface(planar_desc(PixelFormat::NV12, 64, 32),
                                                      CVPixelBufferGetIOSurface(bgra), nullptr),
              nullptr);
    CVPixelBufferRelease(bgra);
    EXPECT_EQ(device().create_texture_2d_over_surface(planar_desc(PixelFormat::NV12, 64, 32), nullptr, nullptr), nullptr);
}

TEST(MetalSurfaceTexture, P010OverX420) {
    auto pb = make_pixel_buffer(kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange, 176, 144, 0, 0, fill_y_eq_x_plus_y);
    ASSERT_NE(pb, nullptr);
    auto tex = device().create_texture_2d_over_surface(planar_desc(PixelFormat::P010, 176, 144), surface_of(*pb), pb);
    ASSERT_NE(tex, nullptr);
    const auto bytes = read_all(*tex, 2);
    const usize pitch = 176 * 2;
    // 16-bit little-endian samples, the value in the high 10 bits: the high byte is the 8-bit value.
    EXPECT_EQ(bytes[100 * pitch + 2 * 40 + 1], (40 + 100) & 0xFF);
    EXPECT_EQ(bytes[100 * pitch + 2 * 40 + 0], 0);
    const usize chroma = pitch * 144;
    EXPECT_EQ(bytes[chroma + 30 * pitch + 4 * 20 + 3], fill_y_eq_x_plus_y(1, 20, 30, 1));
    EXPECT_NE(tex->view_plane(PixelFormat::RG16Unorm), nullptr);
}

TEST(MetalSurfaceTexture, KeepAliveLivesAsLongAsTheTextureAndItsQueuedWork) {
    std::weak_ptr<PixelBuffer> w;
    u32 surface_id = 0;
    {
        auto pb = make_pixel_buffer(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, 64, 32, 0, 0, fill_zero);
        w = pb;
        surface_id = IOSurfaceGetID(surface_of(*pb));
        auto tex = device().create_texture_2d_over_surface(planar_desc(PixelFormat::NV12, 64, 32), surface_of(*pb),
                                                           std::shared_ptr<const void>(pb));
        ASSERT_NE(tex, nullptr);
        pb.reset();
        EXPECT_FALSE(w.expired());  // the texture keeps the picture
        EXPECT_EQ(tex->surface_id(), u64{surface_id});
        // A write queued on the texture, not yet on the GPU.
        std::vector<u8> bytes(64 * 48, 0x40);
        ASSERT_TRUE(tex->update_slice(0, 0, bytes.data(), 64));
    }
    // The owner (a decoded picture, whose surface its decoder reuses) stays
    // until the GPU has run everything recorded before the texture went.
    MetalSubmitQueue::instance().drain();
    for (int i = 0; i < 200 && !w.expired(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    EXPECT_TRUE(w.expired());
}

}  // namespace
