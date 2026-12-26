// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_spirv_tessellation_stage.cpp
/// @brief What the tessellation rewrites read of the two stages, the memory
/// they plan, and that every form translates to Metal. The pixels are
/// test_vulkan_tessellation.cpp's.
///
/// Expected values come from the SPIR-V execution modes and the Vulkan spec's
/// rules for a pipeline's two stages (VUID-VkGraphicsPipelineCreateInfo-
/// pStages-00732 to -00735) and its "Shader Interfaces".

#include <gtest/gtest.h>

#include "graphics/contracts/backend_device.hpp"
#include "graphics/metal/metal_device.hpp"
#include "graphics/shaders/glsl_to_spirv.hpp"
#include "graphics/shaders/spirv_geometry_stage.hpp"
#include "graphics/shaders/spirv_tessellation_stage.hpp"
#include "graphics/shaders/spirv_to_msl.hpp"

#include <string>
#include <vector>

using namespace vitreo::graphics;
using vitreo::u32;

namespace {

std::vector<u32> glsl(const std::string& source, ShaderStage stage) {
    glsl_compiler_init();
    GlslCompileOptions options{};
    options.vulkan_semantics = true;
    std::vector<u32> spirv;
    EXPECT_TRUE(compile_glsl_to_spirv(source.c_str(), stage, options, spirv)) << source;
    return spirv;
}

const std::string kControl = R"(#version 450
layout(vertices = 3) out;
layout(location = 0) in vec4 v_colour[];
layout(location = 4) in mat2 v_matrix[];
layout(location = 1) out vec4 c_colour[];
layout(location = 2) out vec4 c_unread[];
layout(location = 7) patch out vec2 c_patch[2];
void main() {
    gl_out[gl_InvocationID].gl_Position = gl_in[gl_InvocationID].gl_Position;
    c_colour[gl_InvocationID] = v_colour[gl_InvocationID] * v_matrix[gl_InvocationID][1][0];
    c_unread[gl_InvocationID] = vec4(1.0);
    barrier();
    if (gl_InvocationID == 0) {
        c_patch[0] = c_colour[1].xy;
        c_patch[1] = c_colour[2].xy;
        gl_TessLevelOuter = float[4](2.0, 2.0, 2.0, 0.0);
        gl_TessLevelInner[0] = 2.0;
    }
}
)";

std::string evaluation(const std::string& modes) {
    return "#version 450\nlayout(" + modes + R"() in;
layout(location = 1) in vec4 c_colour[];
layout(location = 7) patch in vec2 c_patch[2];
layout(location = 3) out vec4 t_colour;
void main() {
    gl_Position = gl_in[0].gl_Position * gl_TessCoord.x + gl_in[1].gl_Position * gl_TessCoord.y;
    t_colour = c_colour[2] + vec4(c_patch[1], gl_TessLevelOuter[0], float(gl_PrimitiveID));
}
)";
}

/// The set of a tessellated draw's buffers, as slots from 0 on.
MslCompileOptions table_options(u32 set) {
    MslCompileOptions options{};
    options.argument_buffers = true;
    MslVulkanSet& table = options.vulkan_vertex_pull;
    table.active = true;
    table.metal_buffer_index = BACKEND_DESCRIPTOR_TABLE_BUFFER_BASE + set;
    for (u32 binding = kGsBindingRecordsIn; binding <= kTessBindingPoints; ++binding) {
        table.bindings.push_back({binding, 1, MslVulkanBindingKind::Buffer, binding - kGsBindingRecordsIn, 0});
    }
    table.buffer_size_slot = static_cast<u32>(table.bindings.size());
    table.slot_count = table.buffer_size_slot + 1;
    options.vulkan_vertex_pull_set = set;
    return options;
}

} // namespace

TEST(SpirvTessellationStage, ReflectsModesAndWhatEachStageReads) {
    std::string failure;
    const auto control = reflect_tessellation_stage(glsl(kControl, ShaderStage::Hull), "main", TessellationStage::Control,
                                                    failure);
    ASSERT_TRUE(control) << failure;
    EXPECT_EQ(control->modes.output_vertices, 3u);
    EXPECT_FALSE(control->modes.domain);
    EXPECT_EQ(control->inputs.vertex_locations, (std::vector<u32>{0, 4, 5}));  // a matrix takes one a column
    EXPECT_TRUE(control->inputs.position);
    EXPECT_FALSE(control->inputs.misc);
    // Of its own outputs it reads one back.
    EXPECT_EQ(control->outputs.vertex_locations, (std::vector<u32>{1}));
    EXPECT_FALSE(control->outputs.position);

    const auto stage = reflect_tessellation_stage(
        glsl(evaluation("triangles, fractional_odd_spacing, cw"), ShaderStage::Domain), "main",
        TessellationStage::Evaluation, failure);
    ASSERT_TRUE(stage) << failure;
    EXPECT_EQ(stage->modes.domain, TessDomain::Triangles);
    EXPECT_EQ(stage->modes.spacing, TessSpacing::FractionalOdd);
    EXPECT_EQ(stage->modes.clockwise, true);
    EXPECT_FALSE(stage->modes.point_mode);
    EXPECT_EQ(stage->inputs.vertex_locations, (std::vector<u32>{1}));
    EXPECT_EQ(stage->inputs.patch_locations, (std::vector<u32>{8}));  // c_patch[1] alone, of an array from 7 on
    EXPECT_TRUE(stage->inputs.levels);
    EXPECT_EQ(stage->output_location_end, 4u);
    // An entry point of another stage.
    EXPECT_FALSE(reflect_tessellation_stage(glsl(kControl, ShaderStage::Hull), "main", TessellationStage::Evaluation,
                                            failure));
}

TEST(SpirvTessellationStage, EitherStageMayNameAMode) {
    TessellationModes a, b;
    a.output_vertices = 4;
    EXPECT_FALSE(merge_tessellation_modes(a, b));  // no domain
    a.domain = TessDomain::Quads;
    auto merged = merge_tessellation_modes(a, b);
    ASSERT_TRUE(merged);
    EXPECT_EQ(merged->domain, TessDomain::Quads);
    EXPECT_EQ(merged->spacing, TessSpacing::Equal);
    EXPECT_EQ(merged->clockwise, false);
    EXPECT_EQ(merged->output_vertices, 4u);
    b.domain = TessDomain::Triangles;
    EXPECT_FALSE(merge_tessellation_modes(a, b));  // they disagree
    b.domain = TessDomain::Quads;
    b.spacing = TessSpacing::FractionalEven;
    b.clockwise = true;
    b.point_mode = true;
    merged = merge_tessellation_modes(a, b);
    ASSERT_TRUE(merged);
    EXPECT_EQ(merged->spacing, TessSpacing::FractionalEven);
    EXPECT_EQ(merged->clockwise, true);
    EXPECT_TRUE(merged->point_mode);
    b.output_vertices = 3;
    EXPECT_FALSE(merge_tessellation_modes(a, b));
    a.output_vertices = b.output_vertices = 0;
    EXPECT_FALSE(merge_tessellation_modes(a, b));  // no output patch size
}

TEST(SpirvTessellationStage, EveryFormTranslates) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    const auto tcs = glsl(kControl, ShaderStage::Hull);
    struct Form {
        const char* modes;
        TessellationForm form;
        ShaderStage stage;
    };
    for (const Form& f : {Form{"triangles", TessellationForm::Patch, ShaderStage::Domain},
                          Form{"quads, fractional_even_spacing", TessellationForm::Patch, ShaderStage::Domain},
                          Form{"triangles, point_mode", TessellationForm::Vertex, ShaderStage::Vertex},
                          Form{"isolines", TessellationForm::Vertex, ShaderStage::Vertex},
                          Form{"quads, cw", TessellationForm::Kernel, ShaderStage::Compute}}) {
        SCOPED_TRACE(f.modes);
        const auto tes = glsl(evaluation(f.modes), ShaderStage::Domain);
        std::string failure;
        const auto control = reflect_tessellation_stage(tcs, "main", TessellationStage::Control, failure);
        const auto stage = reflect_tessellation_stage(tes, "main", TessellationStage::Evaluation, failure);
        ASSERT_TRUE(control && stage) << failure;
        const auto modes = merge_tessellation_modes(control->modes, stage->modes);
        ASSERT_TRUE(modes);
        const auto layout = plan_tessellation(*control, *stage, *modes, 3, f.form);
        // Three vertices of Location 1 and Position, the one per-patch
        // Location read, the levels; unread outputs have no memory.
        EXPECT_EQ(layout.vertex_outputs.locations, (std::vector<u32>{1}));
        EXPECT_EQ(layout.patch_slots(), 3u * 2 + 1 + 2);
        const auto kernel = rewrite_tessellation_control_as_kernel(tcs, "main", 4, layout);
        ASSERT_TRUE(kernel.valid()) << kernel.failure;
        BackendComputePipelineDesc compute;
        auto msl = compile_spirv_to_msl(kernel.words.data(), kernel.words.size(), ShaderStage::Compute, table_options(4),
                                        "main", &compute.compute_entry_point);
        ASSERT_TRUE(msl.valid()) << msl.failure;
        compute.compute_shader_msl = msl.msl_text();
        auto pipeline = device.create_compute_pipeline(compute);
        EXPECT_TRUE(pipeline && pipeline->valid()) << compute.compute_shader_msl;

        const auto rewritten = f.form == TessellationForm::Kernel
                                   ? rewrite_tessellation_evaluation_as_kernel(tes, "main", 4, layout, 4)
                                   : rewrite_tessellation_evaluation(tes, "main", 4, layout, 4u);
        ASSERT_TRUE(rewritten.valid()) << rewritten.failure;
        std::string entry;
        msl = compile_spirv_to_msl(rewritten.words.data(), rewritten.words.size(), f.stage, table_options(4), "main", &entry);
        ASSERT_TRUE(msl.valid()) << msl.failure;
        const std::string text = msl.msl_text();
        // A post-tessellation vertex function is one with this attribute.
        EXPECT_EQ(text.find("[[ patch(") != std::string::npos, f.form == TessellationForm::Patch) << text;
        if (f.form != TessellationForm::Kernel) EXPECT_NE(text.find("user(locn4)"), std::string::npos) << text;
    }
}
