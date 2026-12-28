/// @file test_d3d9_surface_transfer.cpp
/// @brief Shader integer/bool constants and surface transfers.
///        Part of the D3D9 frontend contract tests (see test_d3d9.cpp).

#include "d3d9_test_fixture.hpp"
#include "winapi/graphics/gdi32/gdi32.hpp"

#include <memory>

#include <array>
#include <vector>

using namespace vitreo;
using namespace vitreo::winapi;
using vitreo::winapi::d3d9_test::D3D9ManagerTest;

// =============================================================================
// Shader integer/bool constants + surface transfers
// =============================================================================

TEST_F(D3D9ManagerTest, VertexShaderConstantIRoundTrips) {
    // Learn: Set/GetVertexShaderConstantI store four ints per register.
    const auto [factory, device] = create_device();
    ASSERT_NE(device, 0u);

    const std::array<i32, 4> values{7, -3, 0x12345678, 42};
    ASSERT_TRUE(memory_
                    .write_bytes(SCRATCH_ADDR,
                                 reinterpret_cast<const Byte*>(values.data()),
                                 sizeof(values))
                    .is_ok());
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, 96,
                     {device, 0, static_cast<u32>(SCRATCH_ADDR), 1}),
              D3D_OK);

    ASSERT_TRUE(memory_.write_u32(SCRATCH_ADDR + 0x20, 0).is_ok());
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, 97,
                     {device, 0, static_cast<u32>(SCRATCH_ADDR + 0x20), 1}),
              D3D_OK);
    for (usize i = 0; i < values.size(); ++i) {
        i32 got = 0;
        ASSERT_TRUE(memory_
                        .read_bytes(SCRATCH_ADDR + 0x20 + i * 4,
                                    reinterpret_cast<Byte*>(&got), sizeof(got))
                        .is_ok());
        EXPECT_EQ(got, values[i]) << "lane " << i;
    }

    // Out-of-range register bank is INVALIDCALL.
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, 96,
                     {device, 16, static_cast<u32>(SCRATCH_ADDR), 1}),
              D3DERR_INVALIDCALL);
}

TEST_F(D3D9ManagerTest, VertexShaderConstantBRoundTrips) {
    // Learn: Set/GetVertexShaderConstantB -- BOOL is a 32-bit Windows value.
    const auto [factory, device] = create_device();
    ASSERT_NE(device, 0u);

    ASSERT_TRUE(memory_.write_u32(SCRATCH_ADDR, 1).is_ok());
    ASSERT_TRUE(memory_.write_u32(SCRATCH_ADDR + 4, 0).is_ok());
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, 98,
                     {device, 0, static_cast<u32>(SCRATCH_ADDR), 2}),
              D3D_OK);
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, 99,
                     {device, 0, static_cast<u32>(SCRATCH_ADDR + 0x40), 2}),
              D3D_OK);
    EXPECT_EQ(memory_.read_u32(SCRATCH_ADDR + 0x40).value(), 1u);
    EXPECT_EQ(memory_.read_u32(SCRATCH_ADDR + 0x44).value(), 0u);
}

TEST_F(D3D9ManagerTest, UpdateSurfaceCopiesSystemMemToDefault) {
    // Learn: UpdateSurface -- SYSTEMMEM → DEFAULT, same format, no stretch.
    const auto [factory, device] = create_device();
    ASSERT_NE(device, 0u);

    constexpr u32 D3DFMT_A8R8G8B8 = 21;
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, 36,
                     {device, 4, 4, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM,
                      static_cast<u32>(SCRATCH_ADDR), 0}),
              D3D_OK);
    const u32 src = memory_.read_u32(SCRATCH_ADDR).value();
    ASSERT_NE(src, 0u);
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, 36,
                     {device, 4, 4, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT,
                      static_cast<u32>(SCRATCH_ADDR + 4), 0}),
              D3D_OK);
    const u32 dst = memory_.read_u32(SCRATCH_ADDR + 4).value();
    ASSERT_NE(dst, 0u);

    // LockRect(pLockedRect, pRect, Flags) → slot 13 on Surface.
    EXPECT_EQ(invoke(D3D9InterfaceId::Surface, 13,
                     {src, static_cast<u32>(SCRATCH_ADDR + 0x20), 0, 0}),
              D3D_OK);
    const u32 pitch = memory_.read_u32(SCRATCH_ADDR + 0x20).value();
    const u32 bits = memory_.read_u32(SCRATCH_ADDR + 0x24).value();
    ASSERT_NE(bits, 0u);
    ASSERT_GE(pitch, 16u);
    const u32 pixel = 0xFF224466u; // AARRGGBB stored as BGRA bytes
    for (u32 y = 0; y < 4; ++y) {
        for (u32 x = 0; x < 4; ++x) {
            ASSERT_TRUE(memory_
                            .write_u32(bits + y * pitch + x * 4, pixel)
                            .is_ok());
        }
    }
    EXPECT_EQ(invoke(D3D9InterfaceId::Surface, 14, {src}), D3D_OK);

    EXPECT_EQ(invoke(D3D9InterfaceId::Device, 30, {device, src, 0, dst, 0}),
              D3D_OK);

    EXPECT_EQ(invoke(D3D9InterfaceId::Surface, 13,
                     {dst, static_cast<u32>(SCRATCH_ADDR + 0x30), 0, 0}),
              D3D_OK);
    const u32 dst_pitch = memory_.read_u32(SCRATCH_ADDR + 0x30).value();
    const u32 dst_bits = memory_.read_u32(SCRATCH_ADDR + 0x34).value();
    EXPECT_EQ(memory_.read_u32(dst_bits).value(), pixel);
    EXPECT_EQ(memory_.read_u32(dst_bits + dst_pitch + 4).value(), pixel);
    EXPECT_EQ(invoke(D3D9InterfaceId::Surface, 14, {dst}), D3D_OK);
}

TEST_F(D3D9ManagerTest, UpdateSurfaceCopiesCompressedBlockRectangles) {
    const auto [factory, device] = create_device();
    for (u32 format : {0x31545844u, 0x35545844u}) {
        const u32 block_bytes = format == 0x31545844u ? 8u : 16u;
        // DXT offscreen plain surfaces do not exist (CheckDeviceFormat and
        // CreateOffscreenPlainSurface refuse them on Windows); a SYSTEMMEM
        // texture level is the compressed source surface.
        ASSERT_EQ(invoke(D3D9InterfaceId::Device, 23,
                         {device, 16, 16, 1, 0, format, D3DPOOL_SYSTEMMEM,
                          static_cast<u32>(SCRATCH_ADDR + 0x40), 0}), D3D_OK);
        ASSERT_EQ(invoke(D3D9InterfaceId::Texture, 18,
                         {memory_.read_u32(SCRATCH_ADDR + 0x40).value(), 0,
                          static_cast<u32>(SCRATCH_ADDR)}), D3D_OK);
        const u32 src = memory_.read_u32(SCRATCH_ADDR).value();
        ASSERT_EQ(invoke(D3D9InterfaceId::Device, 23,
                         {device, 16, 16, 1, 0, format, D3DPOOL_DEFAULT,
                          static_cast<u32>(SCRATCH_ADDR + 4), 0}), D3D_OK);
        const u32 texture = memory_.read_u32(SCRATCH_ADDR + 4).value();
        ASSERT_EQ(invoke(D3D9InterfaceId::Texture, 18,
                         {texture, 0, static_cast<u32>(SCRATCH_ADDR + 8)}), D3D_OK);
        const u32 dst = memory_.read_u32(SCRATCH_ADDR + 8).value();
        ASSERT_EQ(invoke(D3D9InterfaceId::Surface, 13,
                         {src, static_cast<u32>(SCRATCH_ADDR + 0x20), 0, 0}), D3D_OK);
        const u32 bits = memory_.read_u32(SCRATCH_ADDR + 0x24).value();
        std::vector<u8> pixels(16u * block_bytes);
        for (usize k = 0; k < pixels.size(); ++k) pixels[k] = static_cast<u8>(k + 1);
        ASSERT_TRUE(memory_.write_bytes(bits, pixels.data(), pixels.size()).is_ok());
        ASSERT_EQ(invoke(D3D9InterfaceId::Surface, 14, {src}), D3D_OK);
        const std::array<i32, 4> rect{4, 4, 12, 12};
        const std::array<i32, 2> point{4, 0};
        ASSERT_TRUE(memory_.write_bytes(SCRATCH_ADDR + 0x40,
                    reinterpret_cast<const Byte*>(rect.data()), sizeof(rect)).is_ok());
        ASSERT_TRUE(memory_.write_bytes(SCRATCH_ADDR + 0x50,
                    reinterpret_cast<const Byte*>(point.data()), sizeof(point)).is_ok());
        ASSERT_EQ(invoke(D3D9InterfaceId::Device, 30,
                         {device, src, static_cast<u32>(SCRATCH_ADDR + 0x40), dst,
                          static_cast<u32>(SCRATCH_ADDR + 0x50)}), D3D_OK);
        const auto& uploaded = backend_.record.last_texture_update;
        ASSERT_EQ(uploaded.size(), pixels.size());
        for (u32 y = 0; y < 2; ++y)
            for (u32 x = 0; x < 2 * block_bytes; ++x)
                EXPECT_EQ(uploaded[y * 4 * block_bytes + block_bytes + x],
                          pixels[(y + 1) * 4 * block_bytes + block_bytes + x]);
        EXPECT_EQ(uploaded[0], 0u);
        const auto before = uploaded;
        ASSERT_TRUE(memory_.write_u32(SCRATCH_ADDR + 0x40, 1).is_ok());
        EXPECT_EQ(invoke(D3D9InterfaceId::Device, 30,
                         {device, src, static_cast<u32>(SCRATCH_ADDR + 0x40), dst,
                          static_cast<u32>(SCRATCH_ADDR + 0x50)}), D3DERR_INVALIDCALL);
        EXPECT_EQ(backend_.record.last_texture_update, before);
    }
}

TEST_F(D3D9ManagerTest, ColorFillWritesDefaultOffscreenSurface) {
    const auto [factory, device] = create_device();
    ASSERT_NE(device, 0u);

    constexpr u32 D3DFMT_A8R8G8B8 = 21;
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, 36,
                     {device, 2, 2, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT,
                      static_cast<u32>(SCRATCH_ADDR), 0}),
              D3D_OK);
    const u32 surface = memory_.read_u32(SCRATCH_ADDR).value();
    ASSERT_NE(surface, 0u);

    constexpr u32 fill = 0x80AABBCC;
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, 35, {device, surface, 0, fill}),
              D3D_OK);

    EXPECT_EQ(invoke(D3D9InterfaceId::Surface, 13,
                     {surface, static_cast<u32>(SCRATCH_ADDR + 0x20), 0, 0}),
              D3D_OK);
    const u32 bits = memory_.read_u32(SCRATCH_ADDR + 0x24).value();
    // A8R8G8B8 lock memory is BGRA bytes; the D3DCOLOR dword layout matches.
    EXPECT_EQ(memory_.read_u32(bits).value(), fill);
    EXPECT_EQ(invoke(D3D9InterfaceId::Surface, 14, {surface}), D3D_OK);
}

TEST_F(D3D9ManagerTest, ColorFillWritesR5G6B5OffscreenSurface) {
    // Learn: ColorFill supports D3DFMT_R5G6B5 (REF/SW list). Previously the
    // CPU path only packed A8R8G8B8/X8R8G8B8 and returned E_NOTIMPL here.
    const auto [factory, device] = create_device();
    ASSERT_NE(device, 0u);

    constexpr u32 D3DFMT_R5G6B5 = 23;
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, 36,
                     {device, 2, 2, D3DFMT_R5G6B5, D3DPOOL_DEFAULT,
                      static_cast<u32>(SCRATCH_ADDR), 0}),
              D3D_OK);
    const u32 surface = memory_.read_u32(SCRATCH_ADDR).value();
    ASSERT_NE(surface, 0u);

    constexpr u32 fill = 0x80AABBCC; // A8R8G8B8 D3DCOLOR
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, 35, {device, surface, 0, fill}),
              D3D_OK);

    EXPECT_EQ(invoke(D3D9InterfaceId::Surface, 13,
                     {surface, static_cast<u32>(SCRATCH_ADDR + 0x20), 0, 0}),
              D3D_OK);
    const u32 bits = memory_.read_u32(SCRATCH_ADDR + 0x24).value();
    // R=0xAA→5, G=0xBB→6, B=0xCC→5 → 0xADD9 little-endian.
    constexpr u16 expected = static_cast<u16>(((0xAAu >> 3) << 11) |
                                              ((0xBBu >> 2) << 5) |
                                              (0xCCu >> 3));
    EXPECT_EQ(memory_.read_u16(bits).value(), expected);
    EXPECT_EQ(invoke(D3D9InterfaceId::Surface, 14, {surface}), D3D_OK);
}

TEST_F(D3D9ManagerTest, GetRenderTargetDataReadsCreateRenderTarget) {
    // Learn: GetRenderTargetData -- DEFAULT RT → SYSTEMMEM, same size/format.
    // CreateRenderTarget must resolve a colour backend so ColorFill +
    // readback succeed (not E_NOTIMPL / empty guest pixels).
    const auto [factory, device] = create_device();
    ASSERT_NE(device, 0u);

    constexpr u32 D3DFMT_A8R8G8B8 = 21;
    constexpr u32 D3DPOOL_SYSTEMMEM = 2;
    // CreateRenderTarget(Width, Height, Format, MultiSample, Quality,
    //                    Lockable, ppSurface, pSharedHandle)
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, 28,
                     {device, 4, 4, D3DFMT_A8R8G8B8, 0, 0, 0,
                      static_cast<u32>(SCRATCH_ADDR), 0}),
              D3D_OK);
    const u32 rt = memory_.read_u32(SCRATCH_ADDR).value();
    ASSERT_NE(rt, 0u);
    EXPECT_TRUE(backend_.record.last_texture_desc.render_target);

    EXPECT_EQ(invoke(D3D9InterfaceId::Device, 36,
                     {device, 4, 4, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM,
                      static_cast<u32>(SCRATCH_ADDR + 4), 0}),
              D3D_OK);
    const u32 dest = memory_.read_u32(SCRATCH_ADDR + 4).value();
    ASSERT_NE(dest, 0u);

    constexpr u32 fill = 0xFF4060A0; // A8R8G8B8
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, 35, {device, rt, 0, fill}),
              D3D_OK);
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, 32, {device, rt, dest}),
              D3D_OK);

    EXPECT_EQ(invoke(D3D9InterfaceId::Surface, 13,
                     {dest, static_cast<u32>(SCRATCH_ADDR + 0x20), 0, 0}),
              D3D_OK);
    const u32 bits = memory_.read_u32(SCRATCH_ADDR + 0x24).value();
    // BGRA memory for A8R8G8B8: B=A0 G=60 R=40 A=FF
    EXPECT_EQ(memory_.read_u32(bits).value(), 0xFF4060A0u);
    EXPECT_EQ(invoke(D3D9InterfaceId::Surface, 14, {dest}), D3D_OK);
}

TEST_F(D3D9ManagerTest, GetRenderTargetDataCopiesEveryRenderTargetFormat) {
    // The formats d3d9_format_caps.cpp lists as render targets whose texels
    // Metal stores as D3DFORMAT lays them out. The fake texture reads back
    // the bytes 1, 2, 3 ...
    const auto [factory, device] = create_device();
    ASSERT_NE(device, 0u);
    const std::array<std::pair<u32, u32>, 12> formats{{
        {28 /* A8 */, 1}, {31 /* A2B10G10R10 */, 4}, {34 /* G16R16 */, 4}, {36 /* A16B16G16R16 */, 8},
        {50 /* L8 */, 1}, {81 /* L16 */, 2}, {111 /* R16F */, 2}, {112 /* G16R16F */, 4},
        {113 /* A16B16G16R16F */, 8}, {114 /* R32F */, 4}, {115 /* G32R32F */, 8},
        {116 /* A32B32G32R32F */, 16},
    }};
    for (const auto& [format, bytes] : formats) {
        ASSERT_EQ(invoke(D3D9InterfaceId::Device, 28,
                         {device, 4, 2, format, 0, 0, 0, static_cast<u32>(SCRATCH_ADDR), 0}),
                  D3D_OK)
            << format;
        const u32 rt = memory_.read_u32(SCRATCH_ADDR).value();
        // A system-memory texture's level: L8 and L16 are no offscreen plain
        // surfaces on the RTX 4080 (d3d9_format_probe32).
        ASSERT_EQ(invoke(D3D9InterfaceId::Device, 23,
                         {device, 4, 2, 1, 0, format, 2 /* D3DPOOL_SYSTEMMEM */,
                          static_cast<u32>(SCRATCH_ADDR + 4), 0}),
                  D3D_OK)
            << format;
        ASSERT_EQ(invoke(D3D9InterfaceId::Texture, 18,
                         {memory_.read_u32(SCRATCH_ADDR + 4).value(), 0,
                          static_cast<u32>(SCRATCH_ADDR + 8)}),
                  D3D_OK);
        const u32 dest = memory_.read_u32(SCRATCH_ADDR + 8).value();
        ASSERT_EQ(invoke(D3D9InterfaceId::Device, 32, {device, rt, dest}), D3D_OK) << format;
        ASSERT_EQ(invoke(D3D9InterfaceId::Surface, 13,
                         {dest, static_cast<u32>(SCRATCH_ADDR + 0x20), 0, 0}),
                  D3D_OK);
        const u32 pitch = memory_.read_u32(SCRATCH_ADDR + 0x20).value();
        const u32 bits = memory_.read_u32(SCRATCH_ADDR + 0x24).value();
        for (u32 y = 0; y < 2; ++y) {
            for (u32 x = 0; x < 4 * bytes; ++x) {
                ASSERT_EQ(memory_.read_u8(bits + y * pitch + x).value(),
                          static_cast<u8>(y * 4 * bytes + x + 1))
                    << format << " row " << y << " byte " << x;
            }
        }
        EXPECT_EQ(invoke(D3D9InterfaceId::Surface, 14, {dest}), D3D_OK);
    }
}

TEST_F(D3D9ManagerTest, GetRenderTargetDataPacksR5G6B5FromBackend) {
    // Backend readback is always BGRA8; GetRenderTargetData packs into
    // SYSTEMMEM D3DFMT_R5G6B5 (same format as the RT).
    const auto [factory, device] = create_device();
    ASSERT_NE(device, 0u);

    constexpr u32 D3DFMT_R5G6B5 = 23;
    constexpr u32 D3DPOOL_SYSTEMMEM = 2;
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, 28,
                     {device, 2, 2, D3DFMT_R5G6B5, 0, 0, 0,
                      static_cast<u32>(SCRATCH_ADDR), 0}),
              D3D_OK);
    const u32 rt = memory_.read_u32(SCRATCH_ADDR).value();
    ASSERT_NE(rt, 0u);

    EXPECT_EQ(invoke(D3D9InterfaceId::Device, 36,
                     {device, 2, 2, D3DFMT_R5G6B5, D3DPOOL_SYSTEMMEM,
                      static_cast<u32>(SCRATCH_ADDR + 4), 0}),
              D3D_OK);
    const u32 dest = memory_.read_u32(SCRATCH_ADDR + 4).value();
    ASSERT_NE(dest, 0u);

    constexpr u32 fill = 0x80AABBCC;
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, 35, {device, rt, 0, fill}),
              D3D_OK);
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, 32, {device, rt, dest}),
              D3D_OK);

    EXPECT_EQ(invoke(D3D9InterfaceId::Surface, 13,
                     {dest, static_cast<u32>(SCRATCH_ADDR + 0x20), 0, 0}),
              D3D_OK);
    const u32 bits = memory_.read_u32(SCRATCH_ADDR + 0x24).value();
    constexpr u16 expected = static_cast<u16>(((0xAAu >> 3) << 11) |
                                              ((0xBBu >> 2) << 5) |
                                              (0xCCu >> 3));
    EXPECT_EQ(memory_.read_u16(bits).value(), expected);
    EXPECT_EQ(invoke(D3D9InterfaceId::Surface, 14, {dest}), D3D_OK);
}

TEST_F(D3D9ManagerTest, GetRenderTargetDataPacksA1R5G5B5FromBackend) {
    // Backend readback is always BGRA8; GetRenderTargetData packs into
    // SYSTEMMEM D3DFMT_A1R5G5B5 (1-bit alpha from A8 threshold).
    const auto [factory, device] = create_device();
    ASSERT_NE(device, 0u);

    constexpr u32 D3DFMT_A1R5G5B5 = 25;
    constexpr u32 D3DPOOL_SYSTEMMEM = 2;
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, 28,
                     {device, 2, 2, D3DFMT_A1R5G5B5, 0, 0, 0,
                      static_cast<u32>(SCRATCH_ADDR), 0}),
              D3D_OK);
    const u32 rt = memory_.read_u32(SCRATCH_ADDR).value();
    ASSERT_NE(rt, 0u);

    EXPECT_EQ(invoke(D3D9InterfaceId::Device, 36,
                     {device, 2, 2, D3DFMT_A1R5G5B5, D3DPOOL_SYSTEMMEM,
                      static_cast<u32>(SCRATCH_ADDR + 4), 0}),
              D3D_OK);
    const u32 dest = memory_.read_u32(SCRATCH_ADDR + 4).value();
    ASSERT_NE(dest, 0u);

    // A>=0x80 → alpha bit set; RGB each >> 3 into 5-bit channels.
    constexpr u32 fill_opaque = 0x80AABBCC;
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, 35, {device, rt, 0, fill_opaque}),
              D3D_OK);
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, 32, {device, rt, dest}),
              D3D_OK);

    EXPECT_EQ(invoke(D3D9InterfaceId::Surface, 13,
                     {dest, static_cast<u32>(SCRATCH_ADDR + 0x20), 0, 0}),
              D3D_OK);
    const u32 bits = memory_.read_u32(SCRATCH_ADDR + 0x24).value();
    constexpr u16 expected_opaque = static_cast<u16>(
        0x8000u | ((0xAAu >> 3) << 10) | ((0xBBu >> 3) << 5) | (0xCCu >> 3));
    EXPECT_EQ(memory_.read_u16(bits).value(), expected_opaque);
    EXPECT_EQ(invoke(D3D9InterfaceId::Surface, 14, {dest}), D3D_OK);

    // A<0x80 → alpha bit clear.
    constexpr u32 fill_clear = 0x40AABBCC;
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, 35, {device, rt, 0, fill_clear}),
              D3D_OK);
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, 32, {device, rt, dest}),
              D3D_OK);
    EXPECT_EQ(invoke(D3D9InterfaceId::Surface, 13,
                     {dest, static_cast<u32>(SCRATCH_ADDR + 0x20), 0, 0}),
              D3D_OK);
    constexpr u16 expected_clear = static_cast<u16>(
        ((0xAAu >> 3) << 10) | ((0xBBu >> 3) << 5) | (0xCCu >> 3));
    EXPECT_EQ(memory_.read_u16(bits).value(), expected_clear);
    EXPECT_EQ(invoke(D3D9InterfaceId::Surface, 14, {dest}), D3D_OK);
}

TEST_F(D3D9ManagerTest, GetRenderTargetDataPacksX1R5G5B5FromBackend) {
    // X1R5G5B5: high bit is don't-care / opaque (written as 1) even when
    // source A8 is zero.
    const auto [factory, device] = create_device();
    ASSERT_NE(device, 0u);

    constexpr u32 D3DFMT_X1R5G5B5 = 24;
    constexpr u32 D3DPOOL_SYSTEMMEM = 2;
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, 28,
                     {device, 2, 2, D3DFMT_X1R5G5B5, 0, 0, 0,
                      static_cast<u32>(SCRATCH_ADDR), 0}),
              D3D_OK);
    const u32 rt = memory_.read_u32(SCRATCH_ADDR).value();
    ASSERT_NE(rt, 0u);

    EXPECT_EQ(invoke(D3D9InterfaceId::Device, 36,
                     {device, 2, 2, D3DFMT_X1R5G5B5, D3DPOOL_SYSTEMMEM,
                      static_cast<u32>(SCRATCH_ADDR + 4), 0}),
              D3D_OK);
    const u32 dest = memory_.read_u32(SCRATCH_ADDR + 4).value();
    ASSERT_NE(dest, 0u);

    constexpr u32 fill = 0x00AABBCC;
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, 35, {device, rt, 0, fill}),
              D3D_OK);
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, 32, {device, rt, dest}),
              D3D_OK);

    EXPECT_EQ(invoke(D3D9InterfaceId::Surface, 13,
                     {dest, static_cast<u32>(SCRATCH_ADDR + 0x20), 0, 0}),
              D3D_OK);
    const u32 bits = memory_.read_u32(SCRATCH_ADDR + 0x24).value();
    constexpr u16 expected = static_cast<u16>(
        0x8000u | ((0xAAu >> 3) << 10) | ((0xBBu >> 3) << 5) | (0xCCu >> 3));
    EXPECT_EQ(memory_.read_u16(bits).value(), expected);
    EXPECT_EQ(invoke(D3D9InterfaceId::Surface, 14, {dest}), D3D_OK);
}

TEST_F(D3D9ManagerTest, GetRenderTargetDataReadsRtTextureLevel) {
    // Learn: source may be a level of a DEFAULT render-target texture.
    const auto [factory, device] = create_device();
    ASSERT_NE(device, 0u);

    constexpr u32 D3DFMT_A8R8G8B8 = 21;
    constexpr u32 D3DUSAGE_RENDERTARGET = 0x1;
    constexpr u32 D3DPOOL_SYSTEMMEM = 2;
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, 23,
                     {device, 4, 4, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8,
                      D3DPOOL_DEFAULT, static_cast<u32>(SCRATCH_ADDR), 0}),
              D3D_OK);
    const u32 tex = memory_.read_u32(SCRATCH_ADDR).value();
    ASSERT_NE(tex, 0u);

    EXPECT_EQ(invoke(D3D9InterfaceId::Texture, 18,
                     {tex, 0, static_cast<u32>(SCRATCH_ADDR + 0x10)}),
              D3D_OK);
    const u32 rt = memory_.read_u32(SCRATCH_ADDR + 0x10).value();
    ASSERT_NE(rt, 0u);

    EXPECT_EQ(invoke(D3D9InterfaceId::Device, 36,
                     {device, 4, 4, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM,
                      static_cast<u32>(SCRATCH_ADDR + 4), 0}),
              D3D_OK);
    const u32 dest = memory_.read_u32(SCRATCH_ADDR + 4).value();
    ASSERT_NE(dest, 0u);

    constexpr u32 fill = 0xFF112233;
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, 35, {device, rt, 0, fill}),
              D3D_OK);
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, 32, {device, rt, dest}),
              D3D_OK);

    EXPECT_EQ(invoke(D3D9InterfaceId::Surface, 13,
                     {dest, static_cast<u32>(SCRATCH_ADDR + 0x20), 0, 0}),
              D3D_OK);
    const u32 bits = memory_.read_u32(SCRATCH_ADDR + 0x24).value();
    EXPECT_EQ(memory_.read_u32(bits).value(), 0xFF112233u);
    EXPECT_EQ(invoke(D3D9InterfaceId::Surface, 14, {dest}), D3D_OK);
}

// IDirect3DSurface9::GetDC / ReleaseDC. Expected values from an RTX 4080
// (tools/oracle_probe/d3d9_getdc_probe{32,64}.winoracle-gpu.expected).
class D3D9SurfaceDcTest : public D3D9ManagerTest {
protected:
    void SetUp() override {
        D3D9ManagerTest::SetUp();
        ASSERT_TRUE(memory_.map_region(GdiManager::GDI_DIB_SCRATCH_BASE,
                                       GdiManager::GDI_DIB_SCRATCH_SIZE,
                                       MemoryProtection::ReadWrite).is_ok());
        gdi_ = std::make_unique<GdiManager>(gdi_handles_);
        gdi_->set_guest_memory(&memory_);
        mgr_.set_gdi_manager(gdi_.get());
    }

    u32 offscreen(u32 device, u32 format, u32 pool) {
        EXPECT_EQ(invoke(D3D9InterfaceId::Device, 36,
                         {device, 16, 16, format, pool,
                          static_cast<u32>(SCRATCH_ADDR), 0}),
                  D3D_OK);
        return memory_.read_u32(SCRATCH_ADDR).value();
    }

    /// LockRect the whole surface; returns pBits (pitch at +0x20).
    u32 lock(u32 surface) {
        EXPECT_EQ(invoke(D3D9InterfaceId::Surface, 13,
                         {surface, static_cast<u32>(SCRATCH_ADDR + 0x20), 0, 0}),
                  D3D_OK);
        return memory_.read_u32(SCRATCH_ADDR + 0x24).value();
    }

    HandleTable gdi_handles_;
    std::unique_ptr<GdiManager> gdi_;
};

TEST_F(D3D9SurfaceDcTest, GdiDrawsOverTheSurfacePixelsAndLocksItMeanwhile) {
    constexpr u32 D3DFMT_X8R8G8B8 = 22;
    const auto [factory, device] = create_device();
    const u32 surface = offscreen(device, D3DFMT_X8R8G8B8, D3DPOOL_SYSTEMMEM);
    u32 bits = lock(surface);
    const u32 pitch = memory_.read_u32(SCRATCH_ADDR + 0x20).value();
    for (u32 y = 0; y < 16; ++y) {
        for (u32 x = 0; x < 16; ++x) {
            ASSERT_TRUE(memory_.write_u32(bits + y * pitch + x * 4, 0xAA112233u).is_ok());
        }
    }
    ASSERT_EQ(invoke(D3D9InterfaceId::Surface, 14, {surface}), D3D_OK);

    const auto hdc_out = static_cast<u32>(SCRATCH_ADDR + 0x40);
    ASSERT_EQ(invoke(D3D9InterfaceId::Surface, 15, {surface, hdc_out}), D3D_OK);
    const u32 hdc = memory_.read_u32(hdc_out).value();
    ASSERT_NE(hdc, 0u);
    // The DC starts with the surface's pixels (COLORREF 0x00BBGGRR).
    EXPECT_EQ(gdi_->get_pixel(hdc, 3, 3), 0x00332211u);
    // One DC at a time, and the surface is locked while it is out.
    ASSERT_TRUE(memory_.write_u32(SCRATCH_ADDR + 0x44, 0x1u).is_ok());
    EXPECT_EQ(invoke(D3D9InterfaceId::Surface, 15,
                     {surface, static_cast<u32>(SCRATCH_ADDR + 0x44)}),
              D3DERR_INVALIDCALL);
    EXPECT_EQ(memory_.read_u32(SCRATCH_ADDR + 0x44).value(), 0x1u);
    EXPECT_EQ(invoke(D3D9InterfaceId::Surface, 13,
                     {surface, static_cast<u32>(SCRATCH_ADDR + 0x20), 0, 0}),
              D3DERR_INVALIDCALL);

    ASSERT_TRUE(gdi_->fill_rect_gdi(hdc, 0, 0, 8, 16, 0x00C08040u));  // RGB(40,80,C0)
    (void)gdi_->set_pixel(hdc, 15, 15, 0x00030201u);                     // RGB(1,2,3)

    EXPECT_EQ(invoke(D3D9InterfaceId::Surface, 16, {surface, 0x12345u}),
              D3DERR_INVALIDCALL);
    EXPECT_EQ(invoke(D3D9InterfaceId::Surface, 16, {surface, 0}), D3DERR_INVALIDCALL);
    EXPECT_EQ(invoke(D3D9InterfaceId::Surface, 16, {surface, hdc}), D3D_OK);
    EXPECT_EQ(invoke(D3D9InterfaceId::Surface, 16, {surface, hdc}), D3DERR_INVALIDCALL);

    bits = lock(surface);
    // GDI writes zero the X byte; pixels it did not touch keep theirs.
    EXPECT_EQ(memory_.read_u32(bits + 3 * pitch + 2 * 4).value(), 0x004080C0u);
    EXPECT_EQ(memory_.read_u32(bits + 3 * pitch + 12 * 4).value(), 0xAA112233u);
    EXPECT_EQ(memory_.read_u32(bits + 15 * pitch + 15 * 4).value(), 0x00010203u);
    // GetDC on a locked surface refuses.
    ASSERT_TRUE(memory_.write_u32(hdc_out, 0x1u).is_ok());
    EXPECT_EQ(invoke(D3D9InterfaceId::Surface, 15, {surface, hdc_out}),
              D3DERR_INVALIDCALL);
    EXPECT_EQ(memory_.read_u32(hdc_out).value(), 0x1u);
    ASSERT_EQ(invoke(D3D9InterfaceId::Surface, 14, {surface}), D3D_OK);
}

TEST_F(D3D9SurfaceDcTest, R5G6B5DrawsInTheSurfaceFormat) {
    constexpr u32 D3DFMT_R5G6B5 = 23;
    const auto [factory, device] = create_device();
    const u32 surface = offscreen(device, D3DFMT_R5G6B5, D3DPOOL_SYSTEMMEM);
    u32 bits = lock(surface);
    const u32 pitch = memory_.read_u32(SCRATCH_ADDR + 0x20).value();
    for (u32 y = 0; y < 16; ++y) {
        for (u32 x = 0; x < 16; ++x) {
            ASSERT_TRUE(memory_.write_u16(bits + y * pitch + x * 2, 0x1234u).is_ok());
        }
    }
    ASSERT_EQ(invoke(D3D9InterfaceId::Surface, 14, {surface}), D3D_OK);
    const auto hdc_out = static_cast<u32>(SCRATCH_ADDR + 0x40);
    ASSERT_EQ(invoke(D3D9InterfaceId::Surface, 15, {surface, hdc_out}), D3D_OK);
    const u32 hdc = memory_.read_u32(hdc_out).value();
    // Reads expand by bit replication; writes truncate.
    EXPECT_EQ(gdi_->get_pixel(hdc, 1, 1), 0x00A54510u);
    (void)gdi_->set_pixel(hdc, 0, 0, 0x00C58A47u);  // RGB(47,8A,C5)
    ASSERT_EQ(invoke(D3D9InterfaceId::Surface, 16, {surface, hdc}), D3D_OK);
    bits = lock(surface);
    EXPECT_EQ(memory_.read_u16(bits).value(), 0x4458u);
    EXPECT_EQ(memory_.read_u16(bits + 2).value(), 0x1234u);
    ASSERT_EQ(invoke(D3D9InterfaceId::Surface, 14, {surface}), D3D_OK);
}

TEST_F(D3D9SurfaceDcTest, GetDcRefusesScratchUnlockableAndNonGdiFormats) {
    constexpr u32 D3DFMT_X8R8G8B8 = 22;
    constexpr u32 D3DFMT_A4R4G4B4 = 26;
    constexpr u32 D3DFMT_L8 = 50;
    const auto [factory, device] = create_device();
    const auto hdc_out = static_cast<u32>(SCRATCH_ADDR + 0x40);
    const auto refuses = [&](u32 surface) {
        ASSERT_TRUE(memory_.write_u32(hdc_out, 0x1u).is_ok());
        EXPECT_EQ(invoke(D3D9InterfaceId::Surface, 15, {surface, hdc_out}),
                  D3DERR_INVALIDCALL);
        EXPECT_EQ(memory_.read_u32(hdc_out).value(), 0x1u);
    };
    refuses(offscreen(device, D3DFMT_X8R8G8B8, D3DPOOL_SCRATCH));
    refuses(offscreen(device, D3DFMT_A4R4G4B4, D3DPOOL_SYSTEMMEM));
    refuses(offscreen(device, D3DFMT_L8, D3DPOOL_SCRATCH));
    // A non-lockable render target refuses; a lockable one lends a DC.
    for (const u32 lockable : {0u, 1u}) {
        ASSERT_EQ(invoke(D3D9InterfaceId::Device, 28,
                         {device, 16, 16, D3DFMT_X8R8G8B8, 0, 0, lockable,
                          static_cast<u32>(SCRATCH_ADDR), 0}),
                  D3D_OK);
        const u32 target = memory_.read_u32(SCRATCH_ADDR).value();
        if (lockable == 0) {
            refuses(target);
        } else {
            ASSERT_EQ(invoke(D3D9InterfaceId::Surface, 15, {target, hdc_out}), D3D_OK);
            EXPECT_EQ(invoke(D3D9InterfaceId::Surface, 16,
                             {target, memory_.read_u32(hdc_out).value()}),
                      D3D_OK);
        }
    }
    // A DEFAULT, non-dynamic texture level is not CPU-lockable.
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 23,
                     {device, 16, 16, 1, 0, D3DFMT_X8R8G8B8, D3DPOOL_DEFAULT,
                      static_cast<u32>(SCRATCH_ADDR), 0}),
              D3D_OK);
    const u32 texture = memory_.read_u32(SCRATCH_ADDR).value();
    ASSERT_EQ(invoke(D3D9InterfaceId::Texture, 18,
                     {texture, 0, static_cast<u32>(SCRATCH_ADDR + 4)}),
              D3D_OK);
    refuses(memory_.read_u32(SCRATCH_ADDR + 4).value());
}

TEST_F(D3D9ManagerTest, StaleReleaseKeepsIUnknownVtable) {
    // IUnknown::Release is `mov ecx,[this]; call [ecx+8]`. Zeroing the object
    // header on destroy made a stale Release GP at address 8.
    const auto [factory, device] = create_device();
    ASSERT_NE(device, 0u);

    EXPECT_EQ(invoke(D3D9InterfaceId::Device, 23,
                     {device, 8, 8, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT,
                      static_cast<u32>(SCRATCH_ADDR), 0}),
              D3D_OK);
    const u32 texture = memory_.read_u32(SCRATCH_ADDR).value();
    ASSERT_NE(texture, 0u);
    const u32 vtable = memory_.read_u32(texture).value();
    ASSERT_NE(vtable, 0u);

    EXPECT_EQ(invoke(D3D9InterfaceId::Texture, 2, {texture}), 0u);
    EXPECT_EQ(memory_.read_u32(texture).value(), vtable);
    EXPECT_EQ(invoke(D3D9InterfaceId::Texture, 2, {texture}), 0u);
    EXPECT_EQ(invoke(D3D9InterfaceId::Texture, 1, {texture}), 0u);
}
