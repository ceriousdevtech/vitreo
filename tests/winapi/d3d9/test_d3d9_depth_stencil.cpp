// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_d3d9_depth_stencil.cpp
/// @brief IDirect3DDevice9::Clear's planes and area, the texture behind each
///        depth stencil surface, and the stencil render states.
///
/// The expected values are Learn's: IDirect3DDevice9::Clear and
/// SetDepthStencilSurface, D3DRENDERSTATETYPE (D3DRS_STENCIL*,
/// D3DRS_TWOSIDEDSTENCILMODE, D3DRS_FILLMODE), and d3d9types.h's D3DSTENCILOP
/// and D3DCMPFUNC.

#include "d3d9_test_fixture.hpp"

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::d3d9_test;

namespace {

using ::vitreo::graphics::BackendCompare;
using ::vitreo::graphics::BackendFillMode;
using ::vitreo::graphics::BackendStencilOperation;
using ::vitreo::graphics::PixelFormat;

constexpr u32 kFmtA8R8G8B8 = 21;
constexpr u32 kFmtD24S8 = 75;
constexpr u32 kFmtD24X8 = 77;
constexpr u32 kFmtD16 = 80;

class D3D9DepthStencilTest : public D3D9ManagerTest {
protected:
    void SetUp() override {
        D3D9ManagerTest::SetUp();
        backend_.record.swap_chain_color_targets = true;
    }

    u32 depth_surface(u32 device, u32 width, u32 height, u32 format) {
        EXPECT_EQ(invoke(D3D9InterfaceId::Device, 29,
                         {device, width, height, format, 0, 0, 0,
                          static_cast<u32>(SCRATCH_ADDR + 0x10), 0}),
                  D3D_OK);
        return memory_.read_u32(SCRATCH_ADDR + 0x10).value();
    }
    u32 render_target(u32 device, u32 width, u32 height) {
        EXPECT_EQ(invoke(D3D9InterfaceId::Device, 28,
                         {device, width, height, kFmtA8R8G8B8, 0, 0, 0,
                          static_cast<u32>(SCRATCH_ADDR + 0x14), 0}),
                  D3D_OK);
        return memory_.read_u32(SCRATCH_ADDR + 0x14).value();
    }
    u32 back_buffer(u32 device) {
        EXPECT_EQ(invoke(D3D9InterfaceId::Device, 38,
                         {device, 0, static_cast<u32>(SCRATCH_ADDR + 0x18)}),
                  D3D_OK);
        return memory_.read_u32(SCRATCH_ADDR + 0x18).value();
    }
    void bind(u32 device, u32 target, u32 depth) {
        ASSERT_EQ(invoke(D3D9InterfaceId::Device, 37, {device, 0, target}), D3D_OK);
        ASSERT_EQ(invoke(D3D9InterfaceId::Device, 39, {device, depth}), D3D_OK);
    }
    void state(u32 device, u32 which, u32 value) {
        ASSERT_EQ(invoke(D3D9InterfaceId::Device, 57, {device, which, value}), D3D_OK);
    }
    u32 clear(u32 device, u32 flags, float depth, u32 stencil, u32 color = 0) {
        return invoke(D3D9InterfaceId::Device, 43,
                      {device, 0, 0, flags, color, test_f32_bits(depth), stencil});
    }
    void draw(u32 device) {
        ASSERT_EQ(invoke(D3D9InterfaceId::Device, 81, {device, 4, 0, 1}), D3D_OK);
    }
    const BackendRecord::DepthClear& last_clear() { return backend_.record.depth_clears.back(); }
};

TEST_F(D3D9DepthStencilTest, ClearReachesTheBoundSurfaceWhateverIsDrawnNext) {
    // Two surfaces cleared one after the other, before either is drawn with:
    // a shadow map's clear between the scene's clear and its first draw.
    const auto [factory, device] = create_device();
    const u32 target = render_target(device, 64, 64);
    const u32 scene = depth_surface(device, 64, 64, kFmtD24S8);
    const u32 shadow = depth_surface(device, 64, 64, kFmtD24S8);
    ASSERT_NE(bind_triangle_stream(device), 0u);
    state(device, 7 /* D3DRS_ZENABLE */, 1);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 41, {device}), D3D_OK);

    bind(device, target, scene);
    ASSERT_EQ(clear(device, 2 | 4, 1.0f, 0x80), D3D_OK);
    bind(device, target, shadow);
    ASSERT_EQ(clear(device, 2, 0.25f, 0), D3D_OK);
    draw(device);
    const void* const shadow_texture = backend_.record.last_standalone_depth_target;
    EXPECT_FALSE(backend_.record.last_standalone_cleared_depth);
    bind(device, target, scene);
    draw(device);
    const void* const scene_texture = backend_.record.last_standalone_depth_target;
    EXPECT_FALSE(backend_.record.last_standalone_cleared_depth);

    ASSERT_NE(scene_texture, shadow_texture);
    ASSERT_EQ(backend_.record.depth_clears.size(), 2u);
    const auto& first = backend_.record.depth_clears[0];
    EXPECT_EQ(first.texture, scene_texture);
    EXPECT_TRUE(first.depth && first.stencil);
    EXPECT_FLOAT_EQ(first.depth_value, 1.0f);
    EXPECT_EQ(first.stencil_value, 0x80u);
    const auto& second = backend_.record.depth_clears[1];
    EXPECT_EQ(second.texture, shadow_texture);
    EXPECT_TRUE(second.depth);
    EXPECT_FALSE(second.stencil);
    EXPECT_FLOAT_EQ(second.depth_value, 0.25f);
}

TEST_F(D3D9DepthStencilTest, ClearTouchesOnlyThePlanesItsFlagsName) {
    const auto [factory, device] = create_device(true);
    ASSERT_EQ(clear(device, 4 /* D3DCLEAR_STENCIL */, 0.5f, 7), D3D_OK);
    ASSERT_EQ(backend_.record.depth_clears.size(), 1u);
    EXPECT_FALSE(last_clear().depth);
    EXPECT_TRUE(last_clear().stencil);
    EXPECT_EQ(last_clear().stencil_value, 7u);
    EXPECT_EQ(last_clear().texture, backend_.record.swap_chain_depth_target);

    ASSERT_EQ(clear(device, 2 /* D3DCLEAR_ZBUFFER */, 0.5f, 7), D3D_OK);
    ASSERT_EQ(backend_.record.depth_clears.size(), 2u);
    EXPECT_TRUE(last_clear().depth);
    EXPECT_FALSE(last_clear().stencil);

    ASSERT_EQ(clear(device, 1 /* D3DCLEAR_TARGET */, 0.5f, 7), D3D_OK);
    EXPECT_EQ(backend_.record.depth_clears.size(), 2u);
}

TEST_F(D3D9DepthStencilTest, AFormatWithoutStencilBitsHasNoStencilToClearOrTest) {
    const auto [factory, device] = create_device();
    const u32 target = render_target(device, 64, 64);
    ASSERT_NE(bind_triangle_stream(device), 0u);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 41, {device}), D3D_OK);
    state(device, 7, 1);
    state(device, 52 /* D3DRS_STENCILENABLE */, 1);
    state(device, 56 /* D3DRS_STENCILFUNC */, 1 /* D3DCMP_NEVER */);
    for (const u32 format : {kFmtD16, kFmtD24X8}) {
        const usize before = backend_.record.depth_clears.size();
        bind(device, target, depth_surface(device, 64, 64, format));
        ASSERT_EQ(clear(device, 2 | 4, 1.0f, 1), D3D_OK);
        ASSERT_EQ(backend_.record.depth_clears.size(), before + 1) << format;
        EXPECT_TRUE(last_clear().depth);
        EXPECT_FALSE(last_clear().stencil) << format;
        draw(device);
        EXPECT_FALSE(backend_.record.draw_calls.back().stencil_test_enabled) << format;
        // The pipeline names the attachment's own format.
        EXPECT_EQ(backend_.record.last_pipeline_desc.depth_format,
                  backend_.record.last_standalone_depth_format)
            << format;
    }
}

TEST_F(D3D9DepthStencilTest, ARectangleOfTheBackBufferIsAllThatIsCleared) {
    const auto [factory, device] = create_device(true);
    const std::array<u32, 8> rects{16, 32, 48, 96, 600, 400, 700, 500};
    for (usize i = 0; i < rects.size(); ++i) {
        ASSERT_TRUE(memory_.write_u32(SCRATCH_ADDR + 0x40 + 4 * i, rects[i]).is_ok());
    }
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 43,
                     {device, 2, static_cast<u32>(SCRATCH_ADDR + 0x40), 1 | 2 | 4,
                      0x80112233u, test_f32_bits(0.5f), 3}),
              D3D_OK);
    EXPECT_EQ(backend_.record.back_buffer_clears, 0u);
    // D3DRECT is x1, y1, x2, y2; the second one is clipped to 640x480.
    const std::array<unsigned, 4> first{16, 32, 32, 64};
    const std::array<unsigned, 4> second{600, 400, 40, 80};
    ASSERT_EQ(backend_.record.color_fills.size(), 2u);
    EXPECT_EQ(backend_.record.color_fills[0].texture,
              backend_.record.swap_chain_color_target);
    EXPECT_EQ(backend_.record.color_fills[0].rect, first);
    EXPECT_EQ(backend_.record.color_fills[1].rect, second);
    // One fill per rectangle and plane.
    ASSERT_EQ(backend_.record.depth_clears.size(), 4u);
    for (usize i = 0; i < 4; ++i) {
        const auto& c = backend_.record.depth_clears[i];
        EXPECT_EQ(c.texture, backend_.record.swap_chain_depth_target);
        EXPECT_EQ(c.rect, i < 2 ? first : second);
        EXPECT_EQ(c.stencil, i % 2 == 1);
        if (c.stencil) {
            EXPECT_EQ(c.stencil_value, 3u);
        } else {
            EXPECT_FLOAT_EQ(c.depth_value, 0.5f);
        }
    }
}

TEST_F(D3D9DepthStencilTest, TheAutomaticDepthStencilIsOneTextureForEveryTarget) {
    const auto [factory, device] = create_device(true);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 40,
                     {device, static_cast<u32>(SCRATCH_ADDR)}),
              D3D_OK);
    const u32 automatic = memory_.read_u32(SCRATCH_ADDR).value();
    ASSERT_NE(bind_triangle_stream(device), 0u);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 41, {device}), D3D_OK);
    const u32 back = back_buffer(device);

    // The back buffer uses the swap chain's own pass.
    draw(device);
    EXPECT_EQ(backend_.record.standalone_passes, 0u);
    // Off screen, the same texture: depth drawn there is what the back
    // buffer's draws are tested against.
    bind(device, render_target(device, 640, 480), automatic);
    draw(device);
    EXPECT_EQ(backend_.record.last_standalone_depth_target,
              backend_.record.swap_chain_depth_target);
    ASSERT_EQ(clear(device, 2 | 4, 0.75f, 1), D3D_OK);
    EXPECT_EQ(last_clear().texture, backend_.record.swap_chain_depth_target);

    // No depth stencil surface and back: the device owns the automatic one.
    EXPECT_NE(invoke(D3D9InterfaceId::Surface, 2, {automatic}), 0u);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 39, {device, 0}), D3D_OK);
    bind(device, back, automatic);
    ASSERT_EQ(clear(device, 2, 0.5f, 0), D3D_OK);
    EXPECT_EQ(last_clear().texture, backend_.record.swap_chain_depth_target);
}

TEST_F(D3D9DepthStencilTest, ASurfaceLargerThanTheTargetIsAttachedItself) {
    // Learn, SetDepthStencilSurface: the depth stencil surface may be larger
    // than the render target. The common part is shared with other targets.
    const auto [factory, device] = create_device();
    const u32 large = render_target(device, 128, 64);
    const u32 small = render_target(device, 32, 16);
    const u32 depth = depth_surface(device, 128, 64, kFmtD24S8);
    ASSERT_NE(bind_triangle_stream(device), 0u);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 41, {device}), D3D_OK);
    state(device, 7, 1);
    bind(device, large, depth);
    draw(device);
    const void* const texture = backend_.record.last_standalone_depth_target;
    ASSERT_NE(texture, nullptr);
    bind(device, small, depth);
    draw(device);
    EXPECT_EQ(backend_.record.last_standalone_depth_target, texture);
    // Clear covers the viewport, which the target bounds.
    ASSERT_EQ(clear(device, 2, 0.5f, 0), D3D_OK);
    EXPECT_EQ(last_clear().texture, texture);
    EXPECT_EQ(last_clear().rect, (std::array<unsigned, 4>{0, 0, 32, 16}));
}

TEST_F(D3D9DepthStencilTest, StencilStatesReachTheDraw) {
    const auto [factory, device] = create_device(true);
    ASSERT_NE(bind_triangle_stream(device), 0u);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 41, {device}), D3D_OK);
    draw(device);
    EXPECT_FALSE(backend_.record.draw_calls.back().stencil_test_enabled);

    // The stencil test does not need the depth test.
    state(device, 7 /* D3DRS_ZENABLE */, 0);
    state(device, 52 /* STENCILENABLE */, 1);
    state(device, 53 /* STENCILFAIL */, 2 /* ZERO */);
    state(device, 54 /* STENCILZFAIL */, 4 /* INCRSAT */);
    state(device, 55 /* STENCILPASS */, 3 /* REPLACE */);
    state(device, 56 /* STENCILFUNC */, 3 /* EQUAL */);
    state(device, 57 /* STENCILREF */, 0x80);
    state(device, 58 /* STENCILMASK */, 0xF0);
    state(device, 59 /* STENCILWRITEMASK */, 0x0F);
    state(device, 186 /* CCW_STENCILFAIL */, 5 /* DECRSAT */);
    state(device, 187 /* CCW_STENCILZFAIL */, 6 /* INVERT */);
    state(device, 188 /* CCW_STENCILPASS */, 7 /* INCR */);
    state(device, 189 /* CCW_STENCILFUNC */, 6 /* NOTEQUAL */);
    draw(device);
    {
        const auto& call = backend_.record.draw_calls.back();
        EXPECT_FALSE(call.depth_test_enabled);
        ASSERT_TRUE(call.stencil_test_enabled);
        EXPECT_EQ(call.stencil_reference, 0x80u);
        EXPECT_EQ(call.stencil_read_mask, 0xF0u);
        EXPECT_EQ(call.stencil_write_mask, 0x0Fu);
        for (const auto* face : {&call.front_stencil, &call.back_stencil}) {
            EXPECT_EQ(face->stencil_fail, BackendStencilOperation::Zero);
            EXPECT_EQ(face->depth_fail, BackendStencilOperation::IncrementClamp);
            EXPECT_EQ(face->pass, BackendStencilOperation::Replace);
            EXPECT_EQ(face->compare, BackendCompare::Equal);
        }
    }
    state(device, 185 /* TWOSIDEDSTENCILMODE */, 1);
    draw(device);
    {
        const auto& call = backend_.record.draw_calls.back();
        const auto& clockwise =
            call.front_counter_clockwise ? call.back_stencil : call.front_stencil;
        const auto& counter =
            call.front_counter_clockwise ? call.front_stencil : call.back_stencil;
        EXPECT_EQ(clockwise.pass, BackendStencilOperation::Replace);
        EXPECT_EQ(clockwise.compare, BackendCompare::Equal);
        EXPECT_EQ(counter.stencil_fail, BackendStencilOperation::DecrementClamp);
        EXPECT_EQ(counter.depth_fail, BackendStencilOperation::Invert);
        EXPECT_EQ(counter.pass, BackendStencilOperation::IncrementWrap);
        EXPECT_EQ(counter.compare, BackendCompare::NotEqual);
    }
    state(device, 188, 8 /* DECR */);
    state(device, 55, 1 /* KEEP */);
    draw(device);
    EXPECT_EQ(backend_.record.draw_calls.back().back_stencil.pass,
              BackendStencilOperation::DecrementWrap);
    EXPECT_EQ(backend_.record.draw_calls.back().front_stencil.pass,
              BackendStencilOperation::Keep);

    // No depth stencil surface: no test.
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 39, {device, 0}), D3D_OK);
    draw(device);
    EXPECT_FALSE(backend_.record.draw_calls.back().stencil_test_enabled);
}

TEST_F(D3D9DepthStencilTest, WireframeFillReachesTheDraw) {
    const auto [factory, device] = create_device();
    ASSERT_NE(bind_triangle_stream(device), 0u);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 41, {device}), D3D_OK);
    draw(device);
    EXPECT_EQ(backend_.record.draw_calls.back().fill_mode, BackendFillMode::Fill);
    state(device, 8 /* D3DRS_FILLMODE */, 2 /* D3DFILL_WIREFRAME */);
    draw(device);
    EXPECT_EQ(backend_.record.draw_calls.back().fill_mode, BackendFillMode::Lines);
    state(device, 8, 3 /* D3DFILL_SOLID */);
    draw(device);
    EXPECT_EQ(backend_.record.draw_calls.back().fill_mode, BackendFillMode::Fill);
}

TEST_F(D3D9DepthStencilTest, AShaderReadsTheDepthDrawnIntoATexturesLevel) {
    // Learn, IDirect3DTexture9::GetSurfaceLevel: the surface is the texture's
    // level. A depth texture bound as the depth stencil and then sampled is
    // one Metal texture, read through a comparison (LESSEQUAL) sampler.
    const auto [factory, device] = create_device();
    const u32 target = render_target(device, 64, 64);
    ASSERT_NE(bind_triangle_stream(device), 0u);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 41, {device}), D3D_OK);
    state(device, 7 /* D3DRS_ZENABLE */, 1);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 65, {device, 0, 0}), D3D_OK);
    // ps_3_0: dcl_2d s0; dcl_texcoord0 v0; texldp r0, v0, s0; mov oC0, r0
    write_shader_bytecode(SHADER_ADDR,
                          {0xFFFF0300u, 0x0200001Fu, 0x90000000u, 0xA00F0800u, 0x0200001Fu,
                           0x80000005u, 0x900F0000u, 0x03010042u, 0x800F0000u, 0x90E40000u,
                           0xA0E40800u, 0x02000001u, 0x800F0800u, 0x80E40000u, 0x0000FFFFu});
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 106,
                     {device, static_cast<u32>(SHADER_ADDR), static_cast<u32>(SCRATCH_ADDR + 0x820)}),
              D3D_OK);
    const u32 shader = memory_.read_u32(SCRATCH_ADDR + 0x820).value();
    const ::vitreo::graphics::BackendPipeline* compared = nullptr;
    for (const u32 format : {kFmtD16, kFmtD24X8, kFmtD24S8}) {
        ASSERT_EQ(invoke(D3D9InterfaceId::Device, 23,
                         {device, 64, 64, 1, 2 /* D3DUSAGE_DEPTHSTENCIL */, format, 0,
                          static_cast<u32>(SCRATCH_ADDR + 0x500), 0}),
                  D3D_OK);
        const u32 texture = memory_.read_u32(SCRATCH_ADDR + 0x500).value();
        ASSERT_EQ(invoke(D3D9InterfaceId::Texture, 18,
                         {texture, 0, static_cast<u32>(SCRATCH_ADDR + 0x504)}),
                  D3D_OK);
        const u32 level = memory_.read_u32(SCRATCH_ADDR + 0x504).value();
        ASSERT_EQ(invoke(D3D9InterfaceId::Device, 65, {device, 0, 0}), D3D_OK);
        ASSERT_EQ(invoke(D3D9InterfaceId::Device, 107, {device, 0}), D3D_OK);
        bind(device, target, level);
        ASSERT_EQ(clear(device, 2, 1.0f, 0), D3D_OK);
        const void* const cleared = last_clear().texture;
        draw(device);
        const void* const drawn = backend_.record.last_standalone_depth_target;
        EXPECT_EQ(cleared, drawn) << format;

        bind(device, target, 0);
        ASSERT_EQ(invoke(D3D9InterfaceId::Device, 65, {device, 0, texture}), D3D_OK);
        ASSERT_EQ(invoke(D3D9InterfaceId::Device, 107, {device, shader}), D3D_OK);
        draw(device);
        const auto& call = backend_.record.draw_calls.back();
        EXPECT_EQ(static_cast<const void*>(call.textures[0]), drawn) << format;
        EXPECT_TRUE(call.samplers[0].comparison_enabled) << format;
        EXPECT_EQ(call.samplers[0].comparison, BackendCompare::LessEqual) << format;
        // One pipeline for the three formats: made at the first.
        if (format == kFmtD16) {
            compared = call.pipeline;
            const std::string& msl = backend_.record.last_pipeline_desc.fragment_shader_msl;
            EXPECT_NE(msl.find("tex0.sample_compare("), std::string::npos) << msl;
        }
        EXPECT_EQ(call.pipeline, compared) << format;
    }
    // The same shader and an ordinary texture: another pipeline, no comparison.
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 23,
                     {device, 4, 4, 1, 0, 21, 1, static_cast<u32>(SCRATCH_ADDR + 0x500), 0}),
              D3D_OK);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 65,
                     {device, 0, memory_.read_u32(SCRATCH_ADDR + 0x500).value()}),
              D3D_OK);
    draw(device);
    EXPECT_FALSE(backend_.record.draw_calls.back().samplers[0].comparison_enabled);
    const std::string& msl = backend_.record.last_pipeline_desc.fragment_shader_msl;
    EXPECT_NE(msl.find("tex0.sample("), std::string::npos) << msl;
}

TEST_F(D3D9DepthStencilTest, AShaderReadsAllSixteenSamplers) {
    // Learn, "ps_3_0 Registers": sixteen samplers, s0..s15.
    const auto [factory, device] = create_device();
    ASSERT_NE(bind_triangle_stream(device), 0u);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 41, {device}), D3D_OK);
    std::vector<u32> code{0xFFFF0300u, 0x0200001Fu, 0x80000005u, 0x900F0000u};
    for (u32 s = 0; s < 16; ++s) {
        code.insert(code.end(), {0x0200001Fu, 0x90000000u, 0xA00F0800u | s});
    }
    for (u32 s = 0; s < 16; ++s) {  // texld r1, v0, s#; add r0, r0, r1
        code.insert(code.end(), {0x03000042u, 0x800F0001u, 0x90E40000u, 0xA0E40800u | s,
                                 0x03000002u, 0x800F0000u, 0x80E40000u, 0x80E40001u});
    }
    code.insert(code.end(), {0x02000001u, 0x800F0800u, 0x80E40000u, 0x0000FFFFu});
    for (usize i = 0; i < code.size(); ++i) {
        ASSERT_TRUE(memory_.write_u32(SHADER_ADDR + i * 4, code[i]).ok());
    }
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 106,
                     {device, static_cast<u32>(SHADER_ADDR), static_cast<u32>(SCRATCH_ADDR + 0x820)}),
              D3D_OK);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 107,
                     {device, memory_.read_u32(SCRATCH_ADDR + 0x820).value()}),
              D3D_OK);
    for (u32 s = 0; s < 16; ++s) {
        ASSERT_EQ(invoke(D3D9InterfaceId::Device, 23,
                         {device, 4u + s, 4, 1, 0, 21, 1, static_cast<u32>(SCRATCH_ADDR + 0x500), 0}),
                  D3D_OK);
        ASSERT_EQ(invoke(D3D9InterfaceId::Device, 65,
                         {device, s, memory_.read_u32(SCRATCH_ADDR + 0x500).value()}),
                  D3D_OK);
        // D3DSAMP_ADDRESSU: CLAMP for the odd ones, WRAP otherwise.
        ASSERT_EQ(invoke(D3D9InterfaceId::Device, 69, {device, s, 1, (s & 1) != 0 ? 3u : 1u}),
                  D3D_OK);
    }
    draw(device);
    const auto& call = backend_.record.draw_calls.back();
    const auto& upper = backend_.record.last_upper_textures;
    for (u32 s = 0; s < 16; ++s) {
        const auto* const texture = s < 8 ? call.textures[s] : upper.textures[s - 8];
        ASSERT_NE(texture, nullptr) << s;
        EXPECT_EQ(texture->desc().width, 4u + s) << s;
        EXPECT_EQ((s < 8 ? call.samplers[s] : upper.samplers[s - 8]).address_u,
                  (s & 1) != 0 ? ::vitreo::graphics::BackendAddressMode::Clamp
                               : ::vitreo::graphics::BackendAddressMode::Wrap)
            << s;
    }
    // A shader without them names none.
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 107, {device, 0}), D3D_OK);
    draw(device);
    EXPECT_EQ(backend_.record.draw_calls.back().upper_fragment_textures, nullptr);
}

TEST_F(D3D9DepthStencilTest, DepthBiasReachesTrianglesAsADepth) {
    // Learn, "Depth Bias (Direct3D 9)": offset = m * SLOPESCALEDEPTHBIAS +
    // DEPTHBIAS, "not applied to any line and point primitive". The constant
    // part is the vertex shader's last uniform, over MaxZ - MinZ.
    const auto [factory, device] = create_device();
    ASSERT_NE(bind_triangle_stream(device), 0u);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 41, {device}), D3D_OK);
    draw(device);
    const usize unbiased = backend_.record.draw_vertex_constants.back().size();
    EXPECT_EQ(backend_.record.last_pipeline_desc.vertex_shader_msl.find("depth_bias"),
              std::string::npos);

    const auto bits = [](float value) {
        u32 b = 0;
        std::memcpy(&b, &value, 4);
        return b;
    };
    state(device, 195 /* D3DRS_DEPTHBIAS */, bits(-0.25f));
    state(device, 175 /* D3DRS_SLOPESCALEDEPTHBIAS */, bits(2.0f));
    const std::array<u32, 6> viewport{0, 0, 640, 480, bits(0.25f), bits(0.75f)};
    for (u32 i = 0; i < viewport.size(); ++i) {
        ASSERT_TRUE(memory_.write_u32(SCRATCH_ADDR + 0x40 + i * 4, viewport[i]).is_ok());
    }
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 47 /* SetViewport */,
                     {device, static_cast<u32>(SCRATCH_ADDR + 0x40)}),
              D3D_OK);
    draw(device);
    const std::vector<u8>& constants = backend_.record.draw_vertex_constants.back();
    ASSERT_EQ(constants.size(), unbiased + 16);
    float bias = 0.0f;
    std::memcpy(&bias, constants.data() + unbiased, 4);
    EXPECT_FLOAT_EQ(bias, -0.5f);
    EXPECT_NE(backend_.record.last_pipeline_desc.vertex_shader_msl.find("cb.depth_bias.x"),
              std::string::npos);
    EXPECT_FLOAT_EQ(backend_.record.draw_calls.back().depth_bias_slope_scale, 2.0f);
    EXPECT_FLOAT_EQ(backend_.record.draw_calls.back().depth_bias, 0.0f);

    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 81, {device, 2 /* D3DPT_LINELIST */, 0, 1}), D3D_OK);
    EXPECT_EQ(backend_.record.draw_vertex_constants.back().size(), unbiased);
    EXPECT_FLOAT_EQ(backend_.record.draw_calls.back().depth_bias_slope_scale, 0.0f);
}

TEST_F(D3D9DepthStencilTest, ResetLetsGoOfABoundSurfaceTheApplicationHolds) {
    // Learn, IDirect3DDevice9::Reset: afterwards the automatic depth stencil
    // is bound again; a surface the application made is the application's.
    const auto [factory, device] = create_device(true);
    const u32 own = depth_surface(device, 640, 480, kFmtD24S8);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 39, {device, own}), D3D_OK);
    write_present_parameters(320, 240, true);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 16,
                     {device, static_cast<u32>(PRESENT_ADDR)}),
              D3D_OK);
    // The binding's reference is gone, the application's is the last.
    EXPECT_EQ(invoke(D3D9InterfaceId::Surface, 2, {own}), 0u);
    ASSERT_EQ(clear(device, 2, 0.5f, 0), D3D_OK);
    EXPECT_EQ(last_clear().texture, backend_.record.swap_chain_depth_target);
}

}  // namespace
