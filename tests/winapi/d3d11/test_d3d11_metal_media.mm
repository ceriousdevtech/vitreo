// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_d3d11_metal_media.mm
/// @brief D3D11Manager's Media Foundation members through D3D11MediaBridge, on
///        the real Metal backend: an NV12 texture whose planes are an IOSurface
///        (GetDesc, views, CopyResource + Map read it), the contiguous-layout
///        transfers IMFDXGIBuffer uses, the surface copy into an ordinary
///        (shared) texture, the surface's lifetime, and the guest-visible
///        refusal of D3D11_BIND_DECODER that stays until M7.

#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>

#include "d3d11_test_metal_fixture.hpp"

#include "winapi/graphics/d3d11/d3d11_media_bridge.hpp"

#include <chrono>
#include <memory>
#include <thread>

namespace vitreo::winapi::d3d11_test {
namespace {

constexpr u32 kNv12 = 103;
constexpr u32 kBindSrv = 0x8, kBindDecoder = 0x200;
constexpr u32 kUsageStaging = 3, kCpuRead = 0x20000, kCpuWrite = 0x10000;
constexpr u32 kMiscShared = 0x2;

struct PixelBuffer {
    CVPixelBufferRef pb{nullptr};
    ~PixelBuffer() { if (pb) CVPixelBufferRelease(pb); }
};

u8 luma_pattern(u32 x, u32 y) { return static_cast<u8>((x + y) & 0xFF); }
u8 chroma_pattern(u32 x, u32 y, u32 c) { return static_cast<u8>((x * 3 + y * 5 + c * 7) & 0xFF); }

// 176x144 NV12 with 16 extended columns: H.264 176x144's decoded shape.
std::shared_ptr<PixelBuffer> make_nv12(u32 w, u32 h, u32 ext_right) {
    auto out = std::make_shared<PixelBuffer>();
    NSDictionary* attrs = @{
        (id)kCVPixelBufferIOSurfacePropertiesKey : @{},
        (id)kCVPixelBufferExtendedPixelsRightKey : @(ext_right),
    };
    if (CVPixelBufferCreate(kCFAllocatorDefault, w, h, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
                            (__bridge CFDictionaryRef)attrs, &out->pb) != kCVReturnSuccess)
        return nullptr;
    CVPixelBufferLockBaseAddress(out->pb, 0);
    auto* y = static_cast<u8*>(CVPixelBufferGetBaseAddressOfPlane(out->pb, 0));
    auto* c = static_cast<u8*>(CVPixelBufferGetBaseAddressOfPlane(out->pb, 1));
    const usize by = CVPixelBufferGetBytesPerRowOfPlane(out->pb, 0);
    const usize bc = CVPixelBufferGetBytesPerRowOfPlane(out->pb, 1);
    for (u32 r = 0; r < h; ++r)
        for (u32 x = 0; x < w + ext_right; ++x) y[r * by + x] = luma_pattern(x, r);
    for (u32 r = 0; r < h / 2; ++r)
        for (u32 x = 0; x < (w + ext_right) / 2; ++x)
            for (u32 k = 0; k < 2; ++k) c[r * bc + 2 * x + k] = chroma_pattern(x, r, k);
    CVPixelBufferUnlockBaseAddress(out->pb, 0);
    return out;
}

class D3D11MetalMedia : public D3D11MetalTest {
protected:
    u64 texture_call(GuestAddr tex, usize slot, std::initializer_list<u64> args) {
        set_arg(0, tex);
        usize index = 1;
        for (const u64 a : args) set_arg(index++, a);
        d3d11.impl_Texture2DMethod(marshaler, slot);
        return cpu.gpr.rax;
    }
    std::array<u32, 11> get_desc(GuestAddr tex) {
        const GuestAddr out = put(std::array<u32, 11>{}.data(), 44);
        (void)texture_call(tex, 10, {out});
        std::array<u32, 11> d{};
        for (usize i = 0; i < d.size(); ++i) d[i] = memory.read_u32(out + i * 4).value();
        return d;
    }
    u32 create_texture_2d_hr(u32 w, u32 h, u32 format, u32 bind, u32 usage = 0, u32 cpu_access = 0,
                             GuestAddr* tex = nullptr) {
        const std::array<u32, 11> desc{w, h, 1, 1, format, 1, 0, usage, bind, cpu_access, 0};
        const GuestAddr out = out_slot();
        const u32 hr = static_cast<u32>(device_call(5, {put(desc), 0, out}));
        if (tex) *tex = memory.read_u64(out).value();
        return hr;
    }
    // CopyResource into an NV12 STAGING texture, Map(READ): the contiguous bytes.
    std::vector<u8> read_via_map(GuestAddr tex, u32 w, u32 h) {
        GuestAddr staging = 0;
        EXPECT_EQ(create_texture_2d_hr(w, h, kNv12, 0, kUsageStaging, kCpuRead, &staging), 0u);
        (void)context_call(47, {staging, tex});
        const GuestAddr mapped = put(std::array<u64, 2>{}.data(), 16);
        EXPECT_EQ(context_call(14, {staging, 0, 1 /*READ*/, 0, mapped}), 0u);
        const GuestAddr data = memory.read_u64(mapped).value();
        const u32 pitch = memory.read_u32(mapped + 8).value();
        std::vector<u8> out(usize{w} * (h + h / 2));
        for (u32 r = 0; r < h + h / 2; ++r)
            EXPECT_TRUE(memory.read_bytes(data + usize{r} * pitch, reinterpret_cast<Byte*>(out.data() + usize{r} * w), w).is_ok());
        (void)context_call(15, {staging, 0});
        (void)texture_call(staging, 2, {});
        return out;
    }
    u32 create_srv(GuestAddr tex, u32 format) {
        // D3D11_SHADER_RESOURCE_VIEW_DESC: Format, ViewDimension TEXTURE2D (4), MostDetailedMip, MipLevels.
        const std::array<u32, 6> desc{format, 4, 0, 1, 0, 0};
        const GuestAddr out = out_slot();
        const u32 hr = static_cast<u32>(device_call(7, {tex, put(desc), out}));
        const GuestAddr view = memory.read_u64(out).value();
        if (view != 0) {
            set_arg(0, view);
            d3d11.impl_ShaderResourceViewMethod(marshaler, 2);
        }
        return hr;
    }
    D3D11MediaBridge bridge{d3d11};
};

TEST_F(D3D11MetalMedia, TextureOverSurfaceReportsItsDescAndSamples) {
    auto pb = make_nv12(176, 144, 16);
    ASSERT_NE(pb, nullptr);
    GuestAddr tex = 0;
    const MfTextureDesc want{192, 144, 1, 1, kNv12, 0, kBindDecoder | kBindSrv, 0, 0};
    ASSERT_EQ(bridge.create_texture_over_surface(device, want, CVPixelBufferGetIOSurface(pb->pb), pb, tex), 0u);
    ASSERT_NE(tex, 0u);
    MfTextureDesc got{};
    ASSERT_TRUE(bridge.texture_desc(tex, got));
    EXPECT_EQ(got, want);
    const auto d = get_desc(tex);
    EXPECT_EQ(d[0], 192u);
    EXPECT_EQ(d[4], kNv12);
    EXPECT_EQ(d[8], 0x208u);  // GetDesc shows BIND_DECODER | SHADER_RESOURCE
    EXPECT_EQ(bridge.texture_device(tex), device);
    EXPECT_EQ(bridge.device_of(device), device);
    EXPECT_EQ(bridge.device_of(context), 0u);
    EXPECT_EQ(bridge.texture_of(tex), tex);
    EXPECT_EQ(bridge.texture_of(tex + 0x20), tex);  // IDXGIResource facet
    EXPECT_EQ(bridge.texture_of(tex + 0x30), tex);  // IDXGISurface facet
    EXPECT_EQ(bridge.texture_of(device), 0u);
    EXPECT_EQ(bridge.texture_surface_id(tex), u64{IOSurfaceGetID(CVPixelBufferGetIOSurface(pb->pb))});
    EXPECT_EQ(create_srv(tex, 61 /*R8_UNORM*/), 0u);    // luma view
    EXPECT_EQ(create_srv(tex, 49 /*R8G8_UNORM*/), 0u);  // chroma view
    const auto bytes = read_via_map(tex, 192, 144);
    EXPECT_EQ(bytes[100 * 192 + 40], luma_pattern(40, 100));
    EXPECT_EQ(bytes[20 * 192 + 190], luma_pattern(190, 20));  // a padding column the decoder wrote
    EXPECT_EQ(bytes[192 * 144 + 10 * 192 + 2 * 10 + 1], chroma_pattern(10, 10, 1));
    (void)texture_call(tex, 2, {});
}

TEST_F(D3D11MetalMedia, SurfaceKeepAliveIsSwappableAndTheSurfaceStays) {
    // A decoder keeps a texture over a recycled surface between pictures; the
    // picture it keeps is replaced, the surface stays.
    auto pb = make_nv12(176, 144, 16);
    ASSERT_NE(pb, nullptr);
    IOSurfaceRef surface = CVPixelBufferGetIOSurface(pb->pb);
    std::shared_ptr<const void> picture = std::make_shared<int>(1);
    GuestAddr tex = 0;
    ASSERT_EQ(bridge.create_texture_over_surface(device, MfTextureDesc{192, 144, 1, 1, kNv12, 0, kBindSrv, 0, 0}, surface,
                                                 picture, tex),
              0u);
    EXPECT_EQ(picture.use_count(), 2);
    ASSERT_EQ(bridge.set_surface_keep_alive(tex, nullptr), 0u);
    // Released once the work queued so far has executed.
    std::weak_ptr<const void> weak = picture;
    picture.reset();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!weak.expired() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    EXPECT_TRUE(weak.expired());
    // The texture still aliases the surface (it holds the surface itself).
    EXPECT_EQ(bridge.texture_surface_id(tex), u64{IOSurfaceGetID(surface)});
    EXPECT_EQ(read_via_map(tex, 192, 144)[100 * 192 + 40], luma_pattern(40, 100));
    // A new owner is kept until the texture goes.
    auto next = std::make_shared<int>(2);
    ASSERT_EQ(bridge.set_surface_keep_alive(tex, next), 0u);
    EXPECT_EQ(next.use_count(), 2);
    // A texture of its own storage has no surface owner.
    GuestAddr plain = 0;
    ASSERT_EQ(bridge.create_texture(device, MfTextureDesc{176, 144, 1, 1, kNv12, 0, kBindSrv, 0, 0}, plain), 0u);
    EXPECT_EQ(bridge.set_surface_keep_alive(plain, next), 0x80070057u);
    EXPECT_EQ(bridge.set_surface_keep_alive(0, nullptr), 0x80070057u);
    (void)texture_call(plain, 2, {});
    (void)texture_call(tex, 2, {});
}

TEST_F(D3D11MetalMedia, ReadAndWriteSubresourceUseTheContiguousLayout) {
    GuestAddr tex = 0;
    ASSERT_EQ(bridge.create_texture(device, MfTextureDesc{176, 144, 1, 1, kNv12, 0, kBindSrv, 0, 0}, tex), 0u);
    std::vector<u8> image(176 * 216);
    for (usize i = 0; i < image.size(); ++i) image[i] = static_cast<u8>(i * 7 + 3);
    const GuestAddr src = put(image.data(), image.size());
    ASSERT_EQ(bridge.write_subresource(tex, 0, src, 176), 0u);
    EXPECT_EQ(read_via_map(tex, 176, 144), image);
    const GuestAddr dst = put(std::vector<u8>(192 * 216).data(), 192 * 216);
    ASSERT_EQ(bridge.read_subresource(tex, 0, dst, 192), 0u);
    std::vector<u8> back(192 * 216);
    ASSERT_TRUE(memory.read_bytes(dst, reinterpret_cast<Byte*>(back.data()), back.size()).is_ok());
    for (u32 r = 0; r < 216; ++r)
        EXPECT_EQ(std::memcmp(back.data() + r * 192, image.data() + r * 176, 176), 0) << "row " << r;
    EXPECT_EQ(bridge.read_subresource(tex, 1, dst, 192), 0x80070057u);  // one subresource
    EXPECT_EQ(bridge.read_subresource(tex, 0, dst, 100), 0x80070057u);  // pitch below a row
    // A STAGING texture's CPU memory, read and written the same way.
    GuestAddr staging = 0;
    ASSERT_EQ(bridge.create_texture(device, MfTextureDesc{176, 144, 1, 1, kNv12, kUsageStaging, 0, kCpuRead | kCpuWrite, 0},
                                    staging),
              0u);
    ASSERT_EQ(bridge.write_subresource(staging, 0, src, 176), 0u);
    ASSERT_EQ(bridge.read_subresource(staging, 0, dst, 192), 0u);
    ASSERT_TRUE(memory.read_bytes(dst, reinterpret_cast<Byte*>(back.data()), back.size()).is_ok());
    EXPECT_EQ(std::memcmp(back.data() + 50 * 192, image.data() + 50 * 176, 176), 0);
    (void)texture_call(staging, 2, {});
    (void)texture_call(tex, 2, {});
}

TEST_F(D3D11MetalMedia, CopySurfaceIntoASharedTexture) {
    auto pb = make_nv12(176, 144, 16);
    GuestAddr tex = 0;
    ASSERT_EQ(bridge.create_texture(device, MfTextureDesc{192, 144, 1, 1, kNv12, 0, kBindSrv, 0, kMiscShared}, tex), 0u);
    EXPECT_EQ(get_desc(tex)[10], kMiscShared);
    // The zero-copy form refuses what only a copy can carry.
    GuestAddr refused = 0;
    EXPECT_EQ(bridge.create_texture_over_surface(device, MfTextureDesc{192, 144, 1, 1, kNv12, 0, kBindSrv, 0, kMiscShared},
                                                 CVPixelBufferGetIOSurface(pb->pb), pb, refused),
              0x80070057u);
    EXPECT_EQ(refused, 0u);
    ASSERT_EQ(bridge.copy_surface_into(CVPixelBufferGetIOSurface(pb->pb), pb, tex), 0u);
    EXPECT_EQ(bridge.texture_surface_id(tex), 0u);  // a copy, not an alias
    const auto bytes = read_via_map(tex, 192, 144);
    EXPECT_EQ(bytes[77 * 192 + 33], luma_pattern(33, 77));
    EXPECT_EQ(bytes[192 * 144 + 71 * 192 + 2 * 95], chroma_pattern(95, 71, 0));
    // Into a STAGING texture too (CopyResource's GPU -> staging path).
    GuestAddr staging = 0;
    ASSERT_EQ(bridge.create_texture(device, MfTextureDesc{192, 144, 1, 1, kNv12, kUsageStaging, 0, kCpuRead, 0}, staging), 0u);
    ASSERT_EQ(bridge.copy_surface_into(CVPixelBufferGetIOSurface(pb->pb), pb, staging), 0u);
    const GuestAddr dst = put(std::vector<u8>(192 * 216).data(), 192 * 216);
    ASSERT_EQ(bridge.read_subresource(staging, 0, dst, 192), 0u);
    EXPECT_EQ(memory.read_u8(dst + 100 * 192 + 40).value(), luma_pattern(40, 100));
    (void)texture_call(staging, 2, {});
    (void)texture_call(tex, 2, {});
}

TEST_F(D3D11MetalMedia, TextureKeepsItsSurfaceUntilTheLastRelease) {
    std::weak_ptr<PixelBuffer> w;
    GuestAddr tex = 0;
    {
        auto pb = make_nv12(176, 144, 16);
        w = pb;
        ASSERT_EQ(bridge.create_texture_over_surface(device, MfTextureDesc{192, 144, 1, 1, kNv12, 0, kBindDecoder, 0, 0},
                                                     CVPixelBufferGetIOSurface(pb->pb), pb, tex),
                  0u);
    }
    EXPECT_FALSE(w.expired());
    (void)texture_call(tex, 1, {});  // AddRef: 2
    (void)texture_call(tex, 2, {});
    EXPECT_FALSE(w.expired());
    (void)texture_call(tex, 2, {});  // the last reference
    // The picture goes once the GPU has run what was recorded before
    // (ID3D11DeviceContext::Flush hands it over).
    (void)context_call(111, {});
    for (int i = 0; i < 400 && !w.expired(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    EXPECT_TRUE(w.expired());
}

TEST_F(D3D11MetalMedia, GuestCreateTexture2DStillRefusesBindDecoder) {
    // Guest-visible D3D11 unchanged while the gate is off
    // (mf_dxgi_probe: "CreateTexture2D NV12 176x144 DECODER -> 80070057").
    EXPECT_EQ(create_texture_2d_hr(176, 144, kNv12, kBindDecoder), 0x80070057u);
    EXPECT_EQ(create_texture_2d_hr(176, 144, kNv12, kBindDecoder | kBindSrv), 0x80070057u);
    // The bridge path takes it.
    GuestAddr tex = 0;
    EXPECT_EQ(bridge.create_texture(device, MfTextureDesc{176, 144, 1, 1, kNv12, 0, kBindDecoder, 0, 0}, tex), 0u);
    if (tex) (void)texture_call(tex, 2, {});
}

}  // namespace
}  // namespace vitreo::winapi::d3d11_test
