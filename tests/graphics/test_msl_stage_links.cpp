// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_msl_stage_links.cpp
/// @brief Stage inputs and outputs passed component by component.

#include <gtest/gtest.h>

#include "graphics/contracts/backend_device.hpp"
#include "graphics/metal/metal_device.hpp"
#include "graphics/shaders/msl_stage_links.hpp"

#include <array>
#include <bit>
#include <cstring>
#include <string>
#include <vector>

using namespace vitreo;
using namespace vitreo::graphics;

namespace {

usize count(const std::string& text, std::string_view what) {
    usize n = 0;
    for (usize at = text.find(what); at != std::string::npos; at = text.find(what, at + 1)) ++n;
    return n;
}

/// The one pixel of a full-screen triangle drawn with the two stages.
std::array<u32, 4> draw(const std::string& vertex, const std::string& fragment) {
    auto& device = MetalDevice::instance();
    BackendTexture2DDesc target_desc{};
    target_desc.width = target_desc.height = 1;
    target_desc.pixel_format = PixelFormat::RGBA32Uint;
    target_desc.render_target = true;
    auto target = device.create_texture_2d(target_desc, nullptr, 0);
    BackendPipelineDesc desc{};
    desc.vertex_shader_msl = vertex;
    desc.fragment_shader_msl = fragment;
    desc.vertex_entry_point = "main0";
    desc.fragment_entry_point = "main0";
    desc.color_format = PixelFormat::RGBA32Uint;
    auto pipeline = device.create_pipeline(desc);
    std::array<u32, 4> pixel{0xDEADu, 0xDEADu, 0xDEADu, 0xDEADu};
    if (target == nullptr || pipeline == nullptr || !pipeline->valid()) {
        ADD_FAILURE() << "no pipeline\n" << msl_with_scalar_stage_links(vertex) << "\n"
                      << msl_with_scalar_stage_links(fragment);
        return pixel;
    }
    BackendRenderPassDesc pass_desc{};
    pass_desc.color_targets[0] = target.get();
    auto pass = device.create_render_pass_standalone(pass_desc);
    BackendDrawCall call{};
    call.pipeline = pipeline.get();
    call.topology = BackendPrimitiveTopology::TriangleList;
    call.vertex_count = 3;
    call.viewport = {0, 0, 1, 1, 0, 1};
    EXPECT_TRUE(pass != nullptr && pass->draw(call) && pass->end());
    EXPECT_TRUE(target->readback(0, pixel.data(), sizeof(pixel)));
    return pixel;
}

constexpr const char* kHeader = "#include <metal_stdlib>\nusing namespace metal;\n";

const std::string kVertex = std::string(kHeader) + R"(
struct main0_out
{
    float4 TEXCOORD0 [[user(locn0)]]; // a comment; with a semicolon
    int4 INDEX0 [[user(locn1)]];
    float2 TEXCOORD1 [[user(locn2_1)]];
    float4 gl_Position [[position, invariant]];
    float gl_ClipDistance [[clip_distance]] [2];
};
vertex main0_out main0(uint id [[vertex_id]])
{
    main0_out out = {};
    const float2 p[3] = { float2(-1.0, -1.0), float2(3.0, -1.0), float2(-1.0, 3.0) };
    out.gl_Position = float4(p[id], 0.0, 1.0);
    out.gl_ClipDistance[0] = 1.0;
    out.gl_ClipDistance[1] = 1.0;
    out.TEXCOORD0 = float4(p[id], 7.0, 9.0);
    out.INDEX0 = int4(-1, 2, -3, 4);
    if (id == 0u)
    {
        out.TEXCOORD1 = float2(5.0, 6.0);
        return out;
    }
    out.TEXCOORD1 = float2(5.0, 6.0);
#define VITREO_RETURN return out
    if (id == 1u) VITREO_RETURN;
    return out;
}
)";

}  // namespace

TEST(MslStageLinks, TextWithoutLocationsIsUnchanged) {
    const std::string text = std::string(kHeader) +
        "struct V { float4 p [[position]]; float4 c [[user(color0)]]; };\n"
        "vertex V main0(uint id [[vertex_id]]) { V o; return o; }\n";
    EXPECT_FALSE(msl_has_stage_links(text));
    EXPECT_EQ(msl_with_scalar_stage_links(text), text);
    // A struct no entry point hands over.
    const std::string unused = std::string(kHeader) + "struct A { float4 a [[user(locn0)]]; };\nkernel void main0() {}\n";
    EXPECT_EQ(msl_with_scalar_stage_links(unused), unused);
}

TEST(MslStageLinks, OutputsAreDeclaredComponentByComponent) {
    const std::string text = msl_with_scalar_stage_links(kVertex);
    for (const char* name : {"[[user(locn0_0)]]", "[[user(locn0_3)]]", "[[user(locn1_2)]]",
                             "[[user(locn2_1)]]", "[[user(locn2_2)]]"}) {
        EXPECT_NE(text.find(name), std::string::npos) << name << "\n" << text;
    }
    EXPECT_EQ(text.find("[[user(locn2_0)]]"), std::string::npos) << text;
    EXPECT_NE(text.find("vertex vitreo_link_main0_out main0("), std::string::npos) << text;
    EXPECT_EQ(count(text, "return vitreo_to_link_main0_out(out);"), 2u) << text;
    EXPECT_NE(text.find("#define VITREO_RETURN return vitreo_to_link_main0_out(out)\n"), std::string::npos) << text;
}

TEST(MslStageLinks, InputsKeepTheirInterpolation) {
    const std::string text = msl_with_scalar_stage_links(std::string(kHeader) + R"(
struct main0_in { float3 a [[user(locn3), centroid_perspective]]; int b [[user(locn4), flat]]; };
fragment float4 main0(main0_in in [[stage_in]], bool front [[front_facing]]) { return float4(in.a, in.b); }
)");
    EXPECT_EQ(count(text, ", centroid_perspective]]"), 4u) << text;  // the struct's own, and three
    EXPECT_NE(text.find("[[user(locn3_2), centroid_perspective]]"), std::string::npos) << text;
    EXPECT_NE(text.find("[[user(locn4_0), flat]]"), std::string::npos) << text;
}

TEST(MslStageLinks, ValuesArriveUnchanged) {
    if (!MetalDevice::instance().available()) GTEST_SKIP() << "no Metal device";
    // The pixel's centre is the clip-space origin: x and y interpolate to 0.
    const std::string fragment = std::string(kHeader) + R"(
struct main0_in
{
    float4 TEXCOORD0 [[user(locn0), center_no_perspective]];
    int4 INDEX0 [[user(locn1), flat]];
    float2 TEXCOORD1 [[user(locn2_1), flat]];
    float4 gl_FragCoord [[position]];
};
fragment uint4 main0(main0_in in [[stage_in]])
{
    in.TEXCOORD0.w += 1.0;
    return uint4(as_type<uint>(in.TEXCOORD0.z + in.TEXCOORD0.x), as_type<uint>(in.TEXCOORD0.w),
                 uint(in.INDEX0.z), uint(in.TEXCOORD1.y * 10.0 + in.gl_FragCoord.x * 2.0));
}
)";
    const auto pixel = draw(kVertex, fragment);
    EXPECT_EQ(std::bit_cast<float>(pixel[0]), 7.0f);
    EXPECT_EQ(std::bit_cast<float>(pixel[1]), 10.0f);
    EXPECT_EQ(pixel[2], static_cast<u32>(-3));
    EXPECT_EQ(pixel[3], 61u);
}

TEST(MslStageLinks, InterpolantsAreEvaluatedWhereTheShaderAsks) {
    if (!MetalDevice::instance().available()) GTEST_SKIP() << "no Metal device";
    // TEXCOORD0.xy runs from -1 to 3 over the triangle, 2 per pixel.
    const std::string fragment = std::string(kHeader) + R"(
struct main0_in
{
    interpolant<float4, interpolation::no_perspective> TEXCOORD0 [[user(locn0)]];
    int4 INDEX0 [[user(locn1)]];
};
fragment uint4 main0(main0_in in [[stage_in]])
{
    const float4 centre = in.TEXCOORD0.interpolate_at_center();
    const float4 corner = in.TEXCOORD0.interpolate_at_offset(float2(0.75, 0.25));
    return uint4(uint(int(corner.x * 100.0)), uint(int(corner.y * 100.0)), uint(centre.z), uint(in.INDEX0.w));
}
)";
    const auto pixel = draw(kVertex, fragment);
    EXPECT_NEAR(static_cast<i32>(pixel[0]), 50, 1);
    EXPECT_NEAR(static_cast<i32>(pixel[1]), 50, 1);  // clip space points up
    EXPECT_EQ(pixel[2], 7u);
    EXPECT_EQ(pixel[3], 4u);
}

TEST(MslStageLinks, AnInputTheVertexStageLacksReadsZero) {
    if (!MetalDevice::instance().available()) GTEST_SKIP() << "no Metal device";
    const std::string fragment = std::string(kHeader) + R"(
struct main0_in { float4 a [[user(locn9)]]; float4 b [[user(locn0), flat]]; };
fragment uint4 main0(main0_in in [[stage_in]]) { return uint4(as_type<uint2>(in.a.xw), uint(in.b.z), 1u); }
)";
    const auto pixel = draw(kVertex, fragment);
    EXPECT_EQ(pixel, (std::array<u32, 4>{0u, 0u, 7u, 1u}));
}
