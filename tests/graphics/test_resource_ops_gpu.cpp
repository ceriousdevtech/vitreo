// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_resource_ops_gpu.cpp
/// @brief The Metal primitives behind D3D11's resource operations store the
///        bytes Windows stores.
///
/// Expected bytes are lines of
/// tools/oracle_probe/d3d11_a06_resource_ops_probe.expected (WARP): a UAV
/// clear writes its texel verbatim into a texture that is not a render target
/// (the old render-pass clear left those untouched); a copy between members
/// of one format family, or between BC1 and R32G32_UINT, moves bytes, not
/// converted colours; GenerateMips on a view leaves the levels outside it; a
/// GPU -> CPU readback recorded on the timeline returns the level.

#include <gtest/gtest.h>

#include "graphics/contracts/backend_device.hpp"
#include "graphics/contracts/format_emulated.hpp"
#include "graphics/metal/metal_device.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <vector>

using namespace vitreo;
using namespace vitreo::graphics;

namespace {

std::unique_ptr<BackendTexture2D> texture(PixelFormat format, unsigned width,
                                          unsigned height, bool rt, bool uav,
                                          unsigned mips = 1,
                                          const void* data = nullptr,
                                          unsigned pitch = 0) {
    BackendTexture2DDesc td{};
    td.width = width;
    td.height = height;
    td.mip_levels = mips;
    td.array_size = 1;
    td.pixel_format = format;
    td.shader_resource = true;
    td.render_target = rt;
    td.unordered_access = uav;
    return MetalDevice::instance().create_texture_2d(td, data, pitch);
}

std::vector<u8> read(BackendTexture2D& t, unsigned mip, unsigned bytes,
                     unsigned rows = 1) {
    std::vector<u8> out(static_cast<usize>(bytes) * rows, 0xEE);
    EXPECT_TRUE(t.readback_slice(mip, 0, out.data(), bytes));
    return out;
}

}  // namespace

TEST(ResourceOpsGpu, FillTexelsStoresTheTexelVerbatim) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    // a06: UAV UAV R10G10B10A2_UNORM Uint u0 -> 78c20bc0 (a UAV-only
    // texture: the compute path through an R32Uint view).
    auto uav = texture(PixelFormat::RGB10A2Unorm, 2, 1, false, true);
    ASSERT_TRUE(uav);
    const std::array<u8, 4> packed{0x78, 0xC2, 0x0B, 0xC0};
    ASSERT_TRUE(uav->fill_texels(packed.data(), 4, 0, 0, 1, 0, 0, 2, 1));
    EXPECT_EQ(read(*uav, 0, 8),
              (std::vector<u8>{0x78, 0xC2, 0x0B, 0xC0, 0x78, 0xC2, 0x0B,
                               0xC0}));
    // R11G11B10 Float f1 -> cb05c0ff; one texel of two.
    auto small = texture(PixelFormat::RG11B10Float, 2, 1, false, true);
    ASSERT_TRUE(small);
    const std::array<u8, 4> nan_blue{0xCB, 0x05, 0xC0, 0xFF};
    ASSERT_TRUE(small->fill_texels(nan_blue.data(), 4, 0, 0, 1, 1, 0, 1, 1));
    EXPECT_EQ(read(*small, 0, 8),
              (std::vector<u8>{0, 0, 0, 0, 0xCB, 0x05, 0xC0, 0xFF}));
    // A render target without shader write: the blit path (ClearView rect).
    auto rt = texture(PixelFormat::RGBA8Unorm, 4, 1, true, false);
    ASSERT_TRUE(rt);
    const std::array<u8, 4> red{0xFF, 0x80, 0x40, 0xFF};
    ASSERT_TRUE(rt->fill_texels(red.data(), 4, 0, 0, 1, 1, 0, 2, 1));
    EXPECT_EQ(read(*rt, 0, 16),
              (std::vector<u8>{0, 0, 0, 0, 0xFF, 0x80, 0x40, 0xFF, 0xFF,
                               0x80, 0x40, 0xFF, 0, 0, 0, 0}));
    // The texel must be exactly one storage texel.
    EXPECT_FALSE(rt->fill_texels(red.data(), 2, 0, 0, 1, 0, 0, 1, 1));
}

TEST(ResourceOpsGpu, VolumeFillCoversOnlyTheWWindow) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    // a06: UAV 3D view W 1..2 (4 slices) -> cc cc 07 07 07 07 cc cc.
    BackendTexture3DDesc vd{};
    vd.width = 2;
    vd.height = 1;
    vd.depth = 4;
    vd.pixel_format = PixelFormat::R32Uint;
    vd.unordered_access = true;
    std::vector<u8> cc(2 * 4 * 4, 0xCC);
    auto volume = device.create_texture_3d(vd, cc.data(), 8, 8);
    ASSERT_TRUE(volume);
    const u32 seven = 7;
    ASSERT_TRUE(volume->fill_texels(&seven, 4, 0, 0, 0, 1, 2, 1, 2));
    for (unsigned w = 0; w < 4; ++w) {
        std::array<u32, 2> row{};
        ASSERT_TRUE(volume->readback_w_slice(0, w, row.data(), 8));
        const u32 expected = (w == 1 || w == 2) ? 7u : 0xCCCCCCCCu;
        EXPECT_EQ(row[0], expected) << "W " << w;
        EXPECT_EQ(row[1], expected) << "W " << w;
    }
}

TEST(ResourceOpsGpu, ElementCopiesMoveBytesBetweenFormats) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    // a06: CPY family CopyResource RGBA8_SRGB -> RGBA8_UNORM keeps bytes.
    const std::array<u8, 8> bytes{0x05, 0x12, 0x1F, 0x2C,
                                  0x39, 0x46, 0x53, 0x60};
    auto srgb = texture(PixelFormat::RGBA8Unorm_sRGB, 2, 1, false, false, 1,
                        bytes.data(), 8);
    auto uint = texture(PixelFormat::RGBA8Uint, 2, 1, false, false);
    ASSERT_TRUE(srgb && uint);
    BackendTextureLocation to{};
    BackendTextureLocation from{};
    to.texture_2d = uint.get();
    from.texture_2d = srgb.get();
    ASSERT_TRUE(device.copy_texture_elements(to, from, 2, 1, 1));
    EXPECT_EQ(read(*uint, 0, 8), std::vector<u8>(bytes.begin(), bytes.end()));

    // a06: CPY region BC1 16x16 -> R32G32_UINT 4x4: one block, one texel.
    std::vector<u8> blocks(128);
    for (usize i = 0; i < blocks.size(); ++i) {
        blocks[i] = static_cast<u8>(0x05 + 13 * i);
    }
    auto bc1 = texture(PixelFormat::BC1_RGBA, 16, 16, false, false, 1,
                       blocks.data(), 32);
    auto rg32 = texture(PixelFormat::RG32Uint, 4, 4, false, false);
    ASSERT_TRUE(bc1 && rg32);
    to.texture_2d = rg32.get();
    from.texture_2d = bc1.get();
    ASSERT_TRUE(device.copy_texture_elements(to, from, 16, 16, 1));
    EXPECT_EQ(read(*rg32, 0, 32, 4), blocks);

    // One texture into itself, overlapping: as if read whole first.
    const std::array<u8, 16> row{1, 2, 3, 4, 5, 6, 7, 8,
                                 9, 10, 11, 12, 13, 14, 15, 16};
    auto self = texture(PixelFormat::RGBA8Unorm, 4, 1, false, false, 1,
                        row.data(), 16);
    ASSERT_TRUE(self);
    to.texture_2d = from.texture_2d = self.get();
    to.x = 1;
    ASSERT_TRUE(device.copy_texture_elements(to, from, 3, 1, 1));
    EXPECT_EQ(read(*self, 0, 16),
              (std::vector<u8>{1, 2, 3, 4, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10,
                               11, 12}));
}

TEST(ResourceOpsGpu, MipWindowLeavesLevelsOutsideTheView) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    // a06: GEN view mips 0..1 -> mip1 regenerated, mip2 kept (22222222).
    BackendTexture2DDesc td{};
    td.width = td.height = 4;
    td.mip_levels = 3;
    td.array_size = 1;
    td.pixel_format = PixelFormat::RGBA8Unorm;
    td.shader_resource = true;
    td.render_target = true;
    auto t = device.create_texture_2d(td, nullptr, 0);
    ASSERT_TRUE(t);
    std::vector<u8> m0(64);
    for (usize i = 0; i < 16; ++i) {
        m0[i * 4 + 0] = 200;
        m0[i * 4 + 1] = 100;
        m0[i * 4 + 2] = 50;
        m0[i * 4 + 3] = 255;
    }
    const std::vector<u8> m1(16, 0x11);
    const std::vector<u8> m2(4, 0x22);
    ASSERT_TRUE(t->update_slice(0, 0, m0.data(), 16));
    ASSERT_TRUE(t->update_slice(1, 0, m1.data(), 8));
    ASSERT_TRUE(t->update_slice(2, 0, m2.data(), 4));
    ASSERT_TRUE(device.generate_mips_window(t.get(), 0, 2, 0, 1));
    EXPECT_EQ(read(*t, 1, 8, 2),
              (std::vector<u8>{200, 100, 50, 255, 200, 100, 50, 255, 200,
                               100, 50, 255, 200, 100, 50, 255}));
    EXPECT_EQ(read(*t, 2, 4), m2);
}

TEST(ResourceOpsGpu, AsyncReadbackReturnsTheLevelOnceExecuted) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    const std::array<u8, 16> row{1, 2, 3, 4, 5, 6, 7, 8,
                                 9, 10, 11, 12, 13, 14, 15, 16};
    auto t = texture(PixelFormat::RGBA8Unorm, 4, 1, false, false, 1,
                     row.data(), 16);
    ASSERT_TRUE(t);
    auto readback = t->readback_slice_async(0, 0);
    ASSERT_TRUE(readback);
    ASSERT_TRUE(readback->wait());
    EXPECT_TRUE(readback->ready());
    std::array<u8, 16> out{};
    ASSERT_TRUE(readback->read(out.data(), 16));
    EXPECT_EQ(out, row);
}

// Vulkan's core formats include ETC2/EAC and ASTC with non-square blocks
// (VK_FORMAT_ASTC_10x8_*: 10x8 texels per 16-byte block). Upload and readback
// must address whole blocks of the format's own extent, partial edge blocks
// included: a 25x17 ASTC 10x8 level is 3x3 blocks.
TEST(ResourceOpsGpu, NonSquareAndEtcBlocksRoundTripBytes) {
    if (!MetalDevice::instance().available()) GTEST_SKIP() << "no Metal device";
    struct Case { PixelFormat format; unsigned width, height, columns, rows, block; };
    const Case cases[] = {
        {PixelFormat::ASTC_10x8_LDR, 25, 17, 3, 3, 16},
        {PixelFormat::ASTC_5x4_sRGB, 10, 8, 2, 2, 16},
        {PixelFormat::ASTC_12x12_LDR, 12, 13, 1, 2, 16},
        {PixelFormat::ETC2_RGB8, 8, 8, 2, 2, 8},
        {PixelFormat::EAC_RG11Unorm, 5, 4, 2, 1, 16},
    };
    for (const auto& c : cases) {
        EXPECT_EQ(block_columns(c.format, c.width), c.columns);
        EXPECT_EQ(block_rows(c.format, c.height), c.rows);
        EXPECT_EQ(compressed_block_bytes(c.format), c.block);
        const unsigned pitch = c.columns * c.block;
        std::vector<vitreo::u8> bytes(static_cast<size_t>(pitch) * c.rows);
        for (size_t i = 0; i < bytes.size(); ++i) bytes[i] = static_cast<vitreo::u8>(i * 37u + 11u);
        auto tex = texture(c.format, c.width, c.height, false, false, 1, bytes.data(), pitch);
        ASSERT_TRUE(tex && tex->valid()) << static_cast<unsigned>(c.format);
        std::vector<vitreo::u8> seen(bytes.size(), 0);
        ASSERT_TRUE(tex->readback(0, seen.data(), pitch)) << static_cast<unsigned>(c.format);
        EXPECT_EQ(seen, bytes) << static_cast<unsigned>(c.format);
    }
}

// The single/dual-channel sRGB, BGR10A2 and A1BGR5 formats are plain texels.
TEST(ResourceOpsGpu, AddedUncompressedFormatsRoundTripTexels) {
    if (!MetalDevice::instance().available()) GTEST_SKIP() << "no Metal device";
    struct Case { PixelFormat format; unsigned bytes; };
    for (const Case c : {Case{PixelFormat::R8Unorm_sRGB, 1}, Case{PixelFormat::RG8Unorm_sRGB, 2},
                         Case{PixelFormat::BGR10A2Unorm, 4}, Case{PixelFormat::A1BGR5Unorm, 2}}) {
        EXPECT_EQ(format_table(c.format).bytes_per_pixel, c.bytes);
        EXPECT_EQ(bytes_per_pixel(format_table(c.format).mtl_pixel_format), c.bytes);
        const unsigned width = 4, height = 2, pitch = width * c.bytes;
        std::vector<vitreo::u8> texels(static_cast<size_t>(pitch) * height);
        for (size_t i = 0; i < texels.size(); ++i) texels[i] = static_cast<vitreo::u8>(0x5Au ^ (i * 29u));
        auto tex = texture(c.format, width, height, false, false, 1, texels.data(), pitch);
        ASSERT_TRUE(tex && tex->valid()) << static_cast<unsigned>(c.format);
        std::vector<vitreo::u8> seen(texels.size(), 0);
        ASSERT_TRUE(tex->readback(0, seen.data(), pitch));
        EXPECT_EQ(seen, texels) << static_cast<unsigned>(c.format);
    }
}

namespace {

struct EmulatedCase {
    PixelFormat format;
    std::vector<u8> guest;   // one guest texel
    std::vector<u8> stored;  // the storage texel it decodes to (empty: unchecked)
};

u16 half_bits(float value) {
    __fp16 h = static_cast<__fp16>(value);
    u16 bits = 0;
    std::memcpy(&bits, &h, sizeof(bits));
    return bits;
}

std::vector<u8> le16(std::initializer_list<u16> values) {
    std::vector<u8> out;
    for (const u16 v : values) {
        out.push_back(static_cast<u8>(v));
        out.push_back(static_cast<u8>(v >> 8));
    }
    return out;
}

} // namespace

// Every emulated format (format_emulated_list.hpp) round-trips its guest texels
// through a buffer -> texture -> buffer copy, and decodes to the storage texel
// its codec defines (Vulkan spec, "Format Definition", for each guest layout).
TEST(ResourceOpsGpu, EmulatedFormatsDecodeAndRoundTripThroughBufferCopies) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    std::vector<EmulatedCase> cases = {
        // R4G4: R = 0xA (x17 = 0xAA), G = 0x3 (0x33).
        {PixelFormat::R4G4Unorm_E, {0xA3}, {0xAA, 0x33}},
        {PixelFormat::RGB8Unorm_E, {0x10, 0x20, 0x30}, {0x10, 0x20, 0x30, 0xFF}},
        {PixelFormat::BGR8Unorm_E, {0x10, 0x20, 0x30}, {0x30, 0x20, 0x10, 0xFF}},
        {PixelFormat::RGB8Snorm_E, {0x81, 0x7F, 0x00}, {0x81, 0x7F, 0x00, 0x7F}},
        {PixelFormat::RGB8Uint_E, {1, 2, 3}, {1, 2, 3, 1}},
        {PixelFormat::BGR8Sint_E, {0xFF, 2, 0x80}, {0x80, 2, 0xFF, 1}},
        {PixelFormat::RGB8Srgb_E, {9, 8, 7}, {9, 8, 7, 0xFF}},
        {PixelFormat::BGRA8Uint_E, {1, 2, 3, 4}, {3, 2, 1, 4}},
        {PixelFormat::BGRA8Snorm_E, {0x81, 2, 3, 0x7F}, {3, 2, 0x81, 0x7F}},
        // B5G6R5 0xF81F (B=31, G=0, R=31) -> same bits; 0x001F (R=31) -> 0xF800.
        {PixelFormat::B5G6R5Unorm_E, le16({0x001F}), le16({0xF800})},
        // B5G5R5A1: B in 11-15. 0xF801 (B=31, A=1) -> R5G5B5A1 B in 1-5: 0x003F.
        {PixelFormat::B5G5R5A1Unorm_E, le16({0xF801}), le16({0x003F})},
        // B4G4R4A4: B in 12-15. 0xF00A -> R4G4B4A4: 0x00FA.
        {PixelFormat::B4G4R4A4Unorm_E, le16({0xF00A}), le16({0x00FA})},
        // A2R10G10B10_UINT B=5, G=6, R=7, A=2 -> A2B10G10R10 R=7 in 0-9.
        {PixelFormat::A2R10G10B10Uint_E, {0x05, 0x18, 0x70, 0x80}, {0x07, 0x18, 0x50, 0x80}},
        // A2B10G10R10_SNORM 0x400805FF: R=511, G=-511 (0x201), B=0, A=1 -> snorm16 (32767, -32767, 0, 32767).
        {PixelFormat::A2B10G10R10Snorm_E, {0xFF, 0x05, 0x08, 0x40}, le16({0x7FFF, 0x8001, 0x0000, 0x7FFF})},
        {PixelFormat::A2B10G10R10Sint_E, {0xFF, 0x05, 0x08, 0x40}, le16({0x01FF, 0xFE01, 0x0000, 0x0001})},
        {PixelFormat::A2R10G10B10Snorm_E, {0xFF, 0x05, 0x08, 0x40}, le16({0x0000, 0x8001, 0x7FFF, 0x7FFF})},
        {PixelFormat::RGB16Unorm_E, le16({1, 2, 3}), le16({1, 2, 3, 0xFFFF})},
        {PixelFormat::RGB16Float_E, le16({0x3C00, 0x4000, 0xC000}), le16({0x3C00, 0x4000, 0xC000, 0x3C00})},
        {PixelFormat::RGB32Uint_E, {1, 0, 0, 0, 2, 0, 0, 0, 3, 0, 0, 0}, {1, 0, 0, 0, 2, 0, 0, 0, 3, 0, 0, 0, 1, 0, 0, 0}},
        {PixelFormat::RGB32Float_E, {0, 0, 0x80, 0x3F, 0, 0, 0, 0x40, 0, 0, 0x40, 0x40}, {}},
        {PixelFormat::R8Uscaled_E, {200}, le16({half_bits(200.0f)})},
        {PixelFormat::R8Sscaled_E, {0x9C}, le16({half_bits(-100.0f)})},
        {PixelFormat::RGB8Uscaled_E, {1, 2, 3}, le16({half_bits(1), half_bits(2), half_bits(3), 0x3C00})},
        {PixelFormat::BGRA8Sscaled_E, {0xFF, 2, 3, 4}, le16({half_bits(3), half_bits(2), half_bits(-1), half_bits(4)})},
        {PixelFormat::A2B10G10R10Uscaled_E, {0xFF, 0x03, 0x00, 0xC0}, le16({half_bits(1023), half_bits(0), half_bits(0), half_bits(3)})},
        {PixelFormat::A2R10G10B10Sscaled_E, {0xFF, 0x03, 0x00, 0xC0}, {}},
        {PixelFormat::R16Uscaled_E, le16({65535}), {}},
        {PixelFormat::RG16Sscaled_E, le16({0x8000, 0x7FFF}), {}},
        {PixelFormat::RGB16Uscaled_E, le16({1, 2, 65535}), {}},
        {PixelFormat::RGBA16Sscaled_E, le16({0xFFFF, 2, 3, 0x8000}), {}},
    };
    // Every row of the list must be exercised by at least one case.
    for (u32 f = static_cast<u32>(PixelFormat::R4G4Unorm_E); f < static_cast<u32>(PixelFormat::Count); ++f) {
        const bool covered = std::any_of(cases.begin(), cases.end(),
            [&](const EmulatedCase& c) { return static_cast<u32>(c.format) == f; });
        if (!covered) {
            // Fill uncovered rows with a round-trip-only texel of their size.
            const auto e = emulated_format(static_cast<PixelFormat>(f));
            std::vector<u8> texel(e.guest_bytes);
            for (usize i = 0; i < texel.size(); ++i) texel[i] = static_cast<u8>(i + 1);
            cases.push_back({static_cast<PixelFormat>(f), texel, {}});
        }
    }
    for (const auto& c : cases) {
        const auto e = emulated_format(c.format);
        ASSERT_NE(e.codec, EmulatedCodec::None);
        ASSERT_EQ(c.guest.size(), e.guest_bytes) << static_cast<unsigned>(c.format);
        constexpr unsigned width = 3, height = 2;
        BackendHeapDesc memory{};
        memory.size = 4096;
        memory.cpu_visible = memory.buffers_only = true;
        auto upload = device.create_heap(memory);
        auto download = device.create_heap(memory);
        ASSERT_TRUE(upload && download);
        const u64 row = 64;
        auto* in = static_cast<u8*>(upload->host_pointer());
        for (unsigned y = 0; y < height; ++y) {
            for (unsigned x = 0; x < width; ++x) {
                std::memcpy(in + y * row + x * e.guest_bytes, c.guest.data(), c.guest.size());
            }
        }
        auto tex = texture(c.format, width, height, false, false);
        ASSERT_TRUE(tex && tex->valid()) << static_cast<unsigned>(c.format);
        ASSERT_TRUE(device.copy_texture_buffer_region(tex.get(), 0, 0, 0, 0, width, height,
                                                      upload->buffer(), 0, row, true));
        std::memset(download->host_pointer(), 0xEE, 4096);
        ASSERT_TRUE(device.copy_texture_buffer_region(tex.get(), 0, 0, 0, 0, width, height,
                                                      download->buffer(), 8, row, false));
        ASSERT_TRUE(device.wait_idle());
        if (!c.stored.empty()) {
            ASSERT_EQ(c.stored.size(), e.store_bytes) << static_cast<unsigned>(c.format);
            std::vector<u8> stored(static_cast<usize>(e.store_bytes) * width * height, 0);
            ASSERT_TRUE(tex->readback(0, stored.data(), e.store_bytes * width));
            for (unsigned i = 0; i < width * height; ++i) {
                EXPECT_TRUE(std::equal(c.stored.begin(), c.stored.end(), stored.begin() + i * e.store_bytes))
                    << "format " << static_cast<unsigned>(c.format) << " texel " << i;
            }
        }
        const auto* out = static_cast<const u8*>(download->host_pointer()) + 8;
        for (unsigned y = 0; y < height; ++y) {
            for (unsigned x = 0; x < width; ++x) {
                EXPECT_TRUE(std::equal(c.guest.begin(), c.guest.end(), out + y * row + x * e.guest_bytes))
                    << "format " << static_cast<unsigned>(c.format) << " texel " << x << "," << y;
            }
        }
    }
}
