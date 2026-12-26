// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_spirv_depth_bounds.cpp
/// @brief The depth bounds test's fragment-shader rewrite.
///
/// Vulkan spec "Depth Bounds Test": each sample's stored depth Za is tested
/// against [minDepthBounds, maxDepthBounds] and a failing sample loses its
/// coverage. The rewritten shader reads Za per sample from its copy of the
/// depth attachment (a depth 2D array image, multisampled with more than one
/// sample), discards a fragment whose every sample failed, and ANDs the
/// passing samples into SampleMask -- with the shader's own SampleMask when
/// it writes one. The translations must build as Metal pipelines.

#include <gtest/gtest.h>

#include "graphics/contracts/backend_device.hpp"
#include "graphics/metal/metal_device.hpp"
#include "graphics/shaders/glsl_to_spirv.hpp"
#include "graphics/shaders/spirv_depth_bounds.hpp"
#include "graphics/shaders/spirv_to_msl.hpp"

#include <string>
#include <vector>

using namespace vitreo::graphics;
using vitreo::u32;

namespace {

std::vector<u32> fragment(const char* source) {
    glsl_compiler_init();
    GlslCompileOptions options{};
    options.vulkan_semantics = true;
    std::vector<u32> spirv;
    EXPECT_TRUE(compile_glsl_to_spirv(source, ShaderStage::Fragment, options, spirv)) << source;
    return spirv;
}

/// The rewritten shader as MSL, its set a table of (texture, buffer, size).
std::string translate(const std::vector<u32>& words, u32 set, std::string& entry) {
    MslCompileOptions options{};
    options.argument_buffers = true;
    auto& table = options.vulkan_sets[set];
    table.active = true;
    table.metal_buffer_index = BACKEND_DESCRIPTOR_TABLE_BUFFER_BASE + set;
    table.slot_count = 3;
    table.buffer_size_slot = 2;
    table.bindings = {{0, 1, MslVulkanBindingKind::Texture, 0, 0}, {1, 1, MslVulkanBindingKind::Buffer, 1, 0}};
    const auto msl = compile_spirv_to_msl(words.data(), words.size(), ShaderStage::Fragment, options, "main", &entry);
    EXPECT_TRUE(msl.valid()) << msl.failure;
    return msl.valid() ? msl.msl_text() : std::string{};
}

bool builds(const std::string& msl, const std::string& entry, unsigned samples) {
    auto& device = MetalDevice::instance();
    BackendPipelineDesc desc{};
    desc.vertex_shader_msl = R"(
#include <metal_stdlib>
using namespace metal;
vertex float4 v(uint id [[vertex_id]]) { return float4(float(id & 1u), float(id >> 1u), 0.5, 1.0); }
)";
    desc.vertex_entry_point = "v";
    desc.fragment_shader_msl = msl;
    desc.fragment_entry_point = entry;
    desc.color_format = PixelFormat::RGBA8Unorm;
    desc.depth_attachment = true;
    desc.depth_format = PixelFormat::D32Float;
    desc.sample_count = samples;
    auto pipeline = device.create_pipeline(desc);
    return pipeline && pipeline->valid();
}

} // namespace

TEST(SpirvDepthBounds, OneSampleDiscardsOutsideTheBounds) {
    const auto fs = fragment(R"(
#version 450
layout(location = 0) out vec4 o;
void main() { o = vec4(gl_FragCoord.xy, 0.0, 1.0); }
)");
    const auto rewritten = apply_depth_bounds_fragment(fs, "main", 3, 1);
    ASSERT_TRUE(rewritten.valid()) << rewritten.failure;
    std::string entry;
    const auto msl = translate(rewritten.words, 3, entry);
    // Za from the copy's layer the fragment is in, then the shader's own code.
    EXPECT_NE(msl.find("depth2d_array<float>"), std::string::npos) << msl;
    EXPECT_NE(msl.find("render_target_array_index"), std::string::npos) << msl;
    EXPECT_NE(msl.find("discard_fragment"), std::string::npos) << msl;
    EXPECT_EQ(msl.find("sample_mask"), std::string::npos) << "one sample: discard alone";
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    EXPECT_TRUE(builds(msl, entry, 1)) << msl;
}

TEST(SpirvDepthBounds, SamplesMaskTheirCoverageAndCombineWithTheShadersMask) {
    // Without a SampleMask of its own: the shader writes the passing samples.
    const auto plain = fragment(R"(
#version 450
layout(location = 0) out vec4 o;
void main() { o = vec4(1.0); }
)");
    auto rewritten = apply_depth_bounds_fragment(plain, "main", 2, 4);
    ASSERT_TRUE(rewritten.valid()) << rewritten.failure;
    std::string entry;
    auto msl = translate(rewritten.words, 2, entry);
    EXPECT_NE(msl.find("depth2d_ms_array<float>"), std::string::npos) << msl;
    EXPECT_NE(msl.find("sample_mask"), std::string::npos) << msl;
    auto& device = MetalDevice::instance();
    const bool metal = device.available();
    if (metal) EXPECT_TRUE(builds(msl, entry, 4)) << msl;

    // With one: its value ANDed with the passing samples after it runs.
    const auto masked = fragment(R"(
#version 450
layout(location = 0) out vec4 o;
void main() { o = vec4(1.0); gl_SampleMask[0] = 5; }
)");
    rewritten = apply_depth_bounds_fragment(masked, "main", 2, 4);
    ASSERT_TRUE(rewritten.valid()) << rewritten.failure;
    msl = translate(rewritten.words, 2, entry);
    EXPECT_NE(msl.find("sample_mask"), std::string::npos) << msl;
    EXPECT_NE(msl.find(" & "), std::string::npos) << msl;
    if (metal) EXPECT_TRUE(builds(msl, entry, 4)) << msl;

    // Refusals: a sample count outside 1-32, a missing entry point.
    EXPECT_FALSE(apply_depth_bounds_fragment(plain, "main", 2, 0).valid());
    EXPECT_FALSE(apply_depth_bounds_fragment(plain, "other", 2, 1).valid());
}
