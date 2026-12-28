// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_centroid_inputs_gpu.cpp
/// @brief Centroid inputs of a pixel shader that runs at one sample a pixel.
///
/// D3D11.3 3.5.5: a centroid input is taken at the pixel's centre when all
/// samples of the pixel are covered, which is every drawn pixel when there is
/// one sample. MslCompileOptions::single_sample declares such inputs as plain
/// ones; the picture, derivatives included, is the one of the general text.

#include <gtest/gtest.h>

#include "graphics/contracts/backend_device.hpp"
#include "graphics/metal/metal_device.hpp"
#include "graphics/shaders/dxbc_parser.hpp"
#include "graphics/shaders/dxbc_to_spirv.hpp"
#include "graphics/shaders/spirv_to_msl.hpp"

#include <cstring>
#include <string>
#include <vector>

using namespace vitreo;
using namespace vitreo::graphics;

namespace {

// D3D10_SB_INTERPOLATION_MODE
constexpr u32 kLinear = 2, kLinearCentroid = 3, kNoPerspectiveCentroid = 5, kSample = 6;

/// ps_5_0: o0 = (v0.xy, ddx(v0.x), ddy(v0.y)) with v0 interpolated by @p mode.
std::string pixel_text(u32 mode, bool single_sample) {
    std::vector<u32> words = {
        0x00000050u, 0u, 0x0100086Au,
        0x03000062u | (mode << 11), 0x001010F2u, 0u,         // dcl_input_ps v0.xyzw
        0x03000065u, 0x001020F2u, 0u,                        // dcl_output o0.xyzw
        0x02000068u, 1u,                                     // dcl_temps 1
        0x0500000Bu, 0x00100042u, 0u, 0x00101006u, 0u,       // deriv_rtx r0.z, v0.x
        0x0500000Cu, 0x00100082u, 0u, 0x00101556u, 0u,       // deriv_rty r0.w, v0.y
        0x05000036u, 0x00102032u, 0u, 0x00101046u, 0u,       // mov o0.xy, v0.xy
        0x05000036u, 0x001020C2u, 0u, 0x00100E46u, 0u,       // mov o0.zw, r0.zw
        0x0100003Eu,
    };
    words[1] = static_cast<u32>(words.size());
    DxbcContainer container{};
    container.shader_model_major = 5;
    container.stage = ShaderStage::Fragment;
    container.input_signature.push_back({"TEXCOORD", 0, 0, 0xFu, 3u});
    container.output_signature.push_back({"SV_TARGET", 0, 0, 0xFu, 3u, 64u});
    container.bytecode.resize(words.size() * 4u);
    std::memcpy(container.bytecode.data(), words.data(), container.bytecode.size());
    const auto spirv = translate_dxbc_to_spirv(container);
    EXPECT_TRUE(spirv.valid()) << spirv.failure;
    if (!spirv.valid()) return {};
    MslCompileOptions options{};
    options.argument_buffers = false;
    options.single_sample = single_sample;
    const auto msl = compile_spirv_to_msl(spirv.spirv.data(), spirv.spirv.size(),
                                          ShaderStage::Fragment, options);
    EXPECT_TRUE(msl.valid());
    return msl.valid() ? std::string(msl.msl_text()) : std::string{};
}

constexpr u32 kSize = 64;
constexpr u32 kCells = 37;  // edges fall anywhere in a pixel

/// Two triangles a cell, each with a plane of its own, w from 1 to 3.
constexpr const char* kMesh = R"(
#include <metal_stdlib>
using namespace metal;
struct main0_out { float4 uv [[user(locn0)]]; float4 position [[position]]; };
vertex main0_out main0(uint id [[vertex_id]])
{
    const uint triangle = id / 3u, cell = triangle / 2u, corner = (triangle & 1u) * 3u + id % 3u;
    const uint2 at = uint2(cell % 37u, cell / 37u) +
                     uint2(corner == 1u || corner == 3u || corner == 4u,
                           corner == 2u || corner == 4u || corner == 5u);
    const float2 p = float2(at) / 37.0;
    const float w = 1.0 + p.x + p.y;
    main0_out out;
    out.position = float4((p.x * 2.0 - 1.0 + 0.011 * p.y) * w, (1.0 - 2.0 * p.y + 0.013 * p.x) * w, 0.5 * w, w);
    const float k = float(triangle % 11u) - 5.0;
    out.uv = float4(p.x * k + p.y * 3.7, p.y * (k + 0.5) - p.x * 1.9, k, 1.0);
    return out;
}
)";

std::vector<u32> picture(const std::string& fragment) {
    auto& device = MetalDevice::instance();
    BackendTexture2DDesc target_desc{};
    target_desc.width = target_desc.height = kSize;
    target_desc.pixel_format = PixelFormat::RGBA32Float;
    target_desc.render_target = true;
    auto target = device.create_texture_2d(target_desc, nullptr, 0);
    BackendPipelineDesc desc{};
    desc.vertex_shader_msl = kMesh;
    desc.fragment_shader_msl = fragment;
    desc.vertex_entry_point = desc.fragment_entry_point = "main0";
    desc.color_format = PixelFormat::RGBA32Float;
    auto pipeline = device.create_pipeline(desc);
    std::vector<u32> pixels(kSize * kSize * 4u);
    if (target == nullptr || pipeline == nullptr || !pipeline->valid()) {
        ADD_FAILURE() << "no pipeline\n" << fragment;
        return pixels;
    }
    BackendRenderPassDesc pass_desc{};
    pass_desc.color_targets[0] = target.get();
    auto pass = device.create_render_pass_standalone(pass_desc);
    BackendDrawCall call{};
    call.pipeline = pipeline.get();
    call.topology = BackendPrimitiveTopology::TriangleList;
    call.vertex_count = kCells * kCells * 6u;
    call.viewport = {0, 0, static_cast<float>(kSize), static_cast<float>(kSize), 0, 1};
    EXPECT_TRUE(pass != nullptr && pass->draw(call) && pass->end());
    EXPECT_TRUE(target->readback(0, pixels.data(), kSize * 16u));
    return pixels;
}

}  // namespace

TEST(CentroidInputs, ArePlainOnesAtOneSampleAPixel) {
    EXPECT_NE(pixel_text(kLinearCentroid, false).find("centroid_perspective"), std::string::npos);
    EXPECT_NE(pixel_text(kNoPerspectiveCentroid, false).find("centroid_no_perspective"),
              std::string::npos);
    EXPECT_EQ(pixel_text(kLinearCentroid, true), pixel_text(kLinear, false));
    const std::string flat_screen = pixel_text(kNoPerspectiveCentroid, true);
    EXPECT_EQ(flat_screen.find("centroid"), std::string::npos) << flat_screen;
    EXPECT_NE(flat_screen.find("center_no_perspective"), std::string::npos) << flat_screen;
    // `sample` asks for a run at each sample; the option leaves it alone.
    EXPECT_EQ(pixel_text(kSample, true), pixel_text(kSample, false));
}

TEST(CentroidInputs, GiveTheSamePictureAtOneSampleAPixel) {
    if (!MetalDevice::instance().available()) GTEST_SKIP() << "no Metal device";
    for (const u32 mode : {kLinearCentroid, kNoPerspectiveCentroid}) {
        const auto general = picture(pixel_text(mode, false));
        const auto plain = picture(pixel_text(mode, true));
        ASSERT_EQ(general.size(), plain.size());
        u32 drawn = 0, wrong = 0;
        for (usize i = 0; i < general.size(); ++i) {
            drawn += general[i] != 0u;
            wrong += general[i] != plain[i];
        }
        EXPECT_GT(drawn, general.size() / 2u) << "mode " << mode;
        EXPECT_EQ(wrong, 0u) << "mode " << mode;
    }
}
