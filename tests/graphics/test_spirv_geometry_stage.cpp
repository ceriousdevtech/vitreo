// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_spirv_geometry_stage.cpp
/// @brief The geometry-shader emulation's three SPIR-V rewrites, run on the GPU.
///
/// Expected values come from the Vulkan spec: "Geometry Shading" (one
/// invocation per input primitive and Invocations count, InvocationId and
/// PrimitiveId -- the primitive's number within its instance), "Geometry
/// Shader Primitive Ordering" (input primitive, then invocation, then
/// emission), "Triangle Strips" (triangle i = vertices i, i + 1 + i % 2,
/// i + 2 - i % 2), "Line Strips", "Layer" (the render target array layer the
/// geometry shader selects), and the vertex shader built-ins VertexIndex /
/// InstanceIndex.

#include <gtest/gtest.h>

#include "graphics/contracts/backend_device.hpp"
#include "graphics/contracts/backend_render_pass.hpp"
#include "graphics/metal/metal_device.hpp"
#include "graphics/shaders/glsl_to_spirv.hpp"
#include "graphics/shaders/spirv_geometry_stage.hpp"
#include "graphics/shaders/spirv_to_msl.hpp"
#include "graphics/shaders/spirv_vertex_pull.hpp"

#include <array>
#include <cstring>
#include <vector>

using namespace vitreo::graphics;
using vitreo::u32;
using vitreo::u8;
using vitreo::usize;

namespace {

std::vector<u32> glsl(const char* source, ShaderStage stage) {
    glsl_compiler_init();
    GlslCompileOptions options{};
    options.vulkan_semantics = true;
    std::vector<u32> spirv;
    EXPECT_TRUE(compile_glsl_to_spirv(source, stage, options, spirv)) << source;
    return spirv;
}

constexpr auto kVertex = R"(
#version 450
layout(location = 0) in vec2 position;
layout(location = 1) in vec4 colour;
layout(location = 0) out vec4 v_colour;
layout(location = 1) flat out uint v_tag;
void main() {
    gl_Position = vec4(position, 0.0, 1.0);
    v_colour = colour;
    v_tag = uint(gl_VertexIndex) * 10u + uint(gl_InstanceIndex);
}
)";

constexpr auto kGeometry = R"(
#version 450
layout(triangles, invocations = 2) in;
layout(triangle_strip, max_vertices = 4) out;
layout(location = 0) in vec4 v_colour[];
layout(location = 1) flat in uint v_tag[];
layout(location = 0) out vec4 g_colour;
layout(location = 2) flat out uint g_info;
void main() {
    for (int i = 0; i < 3; ++i) {
        gl_Position = gl_in[i].gl_Position;
        g_colour = v_colour[i];
        g_info = v_tag[i] + uint(gl_InvocationID) * 1000u + uint(gl_PrimitiveIDIn) * 100000u;
        gl_Layer = gl_InvocationID;
        EmitVertex();
    }
    EndPrimitive();
}
)";

constexpr auto kFragment = R"(
#version 450
layout(location = 0) in vec4 g_colour;
layout(location = 0) out vec4 o_colour;
void main() { o_colour = g_colour; }
)";

/// A table of buffer slots at descriptor set 4 for the kernels' bindings.
struct Table {
    MslVulkanSet set;
    std::vector<u32> bindings;
};
Table table_of(std::vector<u32> bindings) {
    Table t;
    t.set.active = true;
    t.set.metal_buffer_index = BACKEND_DESCRIPTOR_TABLE_BUFFER_BASE + 4;
    t.set.slot_count = static_cast<u32>(bindings.size()) + 1;
    t.set.buffer_size_slot = static_cast<u32>(bindings.size());
    for (u32 i = 0; i < bindings.size(); ++i) {
        t.set.bindings.push_back({bindings[i], 1, MslVulkanBindingKind::Buffer, i, 0});
    }
    t.bindings = std::move(bindings);
    return t;
}

MslCompileOptions options_for(const Table& table) {
    MslCompileOptions options{};
    options.argument_buffers = true;
    options.vulkan_vertex_pull = table.set;
    options.vulkan_vertex_pull_set = 4;
    return options;
}

} // namespace

TEST(SpirvGeometryStage, ReflectsModesAndInterface) {
    const auto gs = glsl(kGeometry, ShaderStage::Geometry);
    std::string failure;
    const auto info = reflect_geometry_stage(gs, "main", failure);
    ASSERT_TRUE(info) << failure;
    EXPECT_EQ(info->input, GsInputPrimitive::Triangles);
    EXPECT_EQ(info->input_vertices(), 3u);
    EXPECT_EQ(info->output, GsOutputPrimitive::TriangleStrip);
    EXPECT_EQ(info->max_vertices, 4u);
    EXPECT_EQ(info->invocations, 2u);
    EXPECT_EQ(info->location_end, 3u);  // inputs 0-1, outputs 0 and 2
    EXPECT_TRUE(info->writes_layer);
    EXPECT_FALSE(info->writes_viewport_index);
    EXPECT_FALSE(info->writes_primitive_id);
    // n - 2 triangles of a strip of n vertices.
    EXPECT_EQ(info->indices_per_invocation(), 6u);
    EXPECT_EQ(gs_indices_per_invocation(GsOutputPrimitive::LineStrip, 5), 8u);
    EXPECT_EQ(gs_indices_per_invocation(GsOutputPrimitive::Points, 5), 5u);

    const auto vs = glsl(kVertex, ShaderStage::Vertex);
    const auto end = vertex_output_location_end(vs, "main", failure);
    ASSERT_TRUE(end) << failure;
    EXPECT_EQ(*end, 2u);
}

TEST(SpirvGeometryStage, RefusesWhatTheDeviceDoesNotOffer) {
    // Multiple vertex streams need geometryStreams (VK_EXT_transform_feedback).
    const auto streams = glsl(R"(
#version 450
layout(points) in;
layout(points, max_vertices = 1) out;
layout(stream = 1, location = 0) out float s;
void main() { s = 1.0; EmitStreamVertex(1); }
)", ShaderStage::Geometry);
    std::string failure;
    EXPECT_FALSE(reflect_geometry_stage(streams, "main", failure));
    EXPECT_FALSE(failure.empty());
    // A geometry entry point is required.
    const auto vs = glsl(kVertex, ShaderStage::Vertex);
    EXPECT_FALSE(reflect_geometry_stage(vs, "main", failure));
}

TEST(SpirvGeometryStage, FragmentPrimitiveIdBecomesAFlatInput) {
    const auto fs = glsl(R"(
#version 450
layout(location = 0) in vec4 a;
layout(location = 3) in vec2 b[2];
layout(location = 0) out vec4 o;
void main() { o = a + vec4(b[1], float(gl_PrimitiveID), 0.0); }
)", ShaderStage::Fragment);
    const auto use = fragment_primitive_id_use(fs, "main");
    ASSERT_TRUE(use);
    EXPECT_TRUE(use->reads);
    EXPECT_EQ(use->free_location, 5u);  // b takes Locations 3 and 4
    const auto rewritten = rewrite_fragment_primitive_id(fs, "main", use->free_location);
    ASSERT_TRUE(rewritten.valid()) << rewritten.failure;
    MslCompileOptions options{};
    std::string entry;
    const auto msl = compile_spirv_to_msl(rewritten.words.data(), rewritten.words.size(), ShaderStage::Fragment,
                                          options, "main", &entry);
    ASSERT_TRUE(msl.valid()) << msl.failure;
    const std::string text = msl.msl_text();
    EXPECT_EQ(text.find("primitive_id"), std::string::npos) << text;
    EXPECT_NE(text.find("user(locn5)"), std::string::npos) << text;
}

TEST(SpirvGeometryStage, ThreePassesExpandOrderAndLayerTriangles) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    const auto vs = glsl(kVertex, ShaderStage::Vertex);
    const auto gs = glsl(kGeometry, ShaderStage::Geometry);
    const auto fs = glsl(kFragment, ShaderStage::Fragment);
    std::string failure;
    const auto info = reflect_geometry_stage(gs, "main", failure);
    ASSERT_TRUE(info) << failure;
    const auto vs_end = vertex_output_location_end(vs, "main", failure);
    ASSERT_TRUE(vs_end) << failure;
    GeometryKernelLayout layout{4, {std::max(*vs_end, info->location_end)}};
    const u32 record_words = layout.records.words();

    // Pass A: the pulled vertex shader as a kernel.
    VertexPullLayout pull;
    pull.bindings = {{0, 24, false}};
    pull.attributes = {{0, 0, 0, {VertexPacking::Components, VertexComponentKind::Float, 2, 32}},
                       {1, 0, 8, {VertexPacking::Components, VertexComponentKind::Float, 4, 32}}};
    pull.descriptor_set = 4;
    const auto pulled = apply_vertex_pull(vs, "main", pull);
    ASSERT_TRUE(pulled.valid()) << pulled.failure;
    const auto a = rewrite_vertex_as_capture_kernel(pulled.words, "main", layout);
    ASSERT_TRUE(a.valid()) << a.failure;
    const auto b = rewrite_geometry_as_kernel(gs, "main", layout);
    ASSERT_TRUE(b.valid()) << b.failure;
    const auto c = rewrite_geometry_as_passthrough_vertex(gs, "main", layout, std::nullopt);
    ASSERT_TRUE(c.valid()) << c.failure;

    const auto table_a = table_of({0, pull.params_binding, kGsBindingRecordsIn, kGsBindingParams, kGsBindingAssembly,
                                   kGsBindingIndexData});
    const auto table_b = table_of({kGsBindingRecordsIn, kGsBindingParams, kGsBindingAssembly, kGsBindingRecordsOut,
                                   kGsBindingIndicesOut, kGsBindingStatistics});
    const auto table_c = table_of({kGsBindingRecordsOut});
    std::string entry_a, entry_b, entry_c, entry_f;
    const auto msl_a = compile_spirv_to_msl(a.words.data(), a.words.size(), ShaderStage::Compute,
                                            options_for(table_a), "main", &entry_a);
    ASSERT_TRUE(msl_a.valid()) << msl_a.failure;
    const auto msl_b = compile_spirv_to_msl(b.words.data(), b.words.size(), ShaderStage::Compute,
                                            options_for(table_b), "main", &entry_b);
    ASSERT_TRUE(msl_b.valid()) << msl_b.failure;
    auto options_c = options_for(table_c);
    options_c.flip_vertex_y = true;
    const auto msl_c = compile_spirv_to_msl(c.words.data(), c.words.size(), ShaderStage::Vertex, options_c, "main",
                                            &entry_c);
    ASSERT_TRUE(msl_c.valid()) << msl_c.failure;
    const auto msl_f = compile_spirv_to_msl(fs.data(), fs.size(), ShaderStage::Fragment, MslCompileOptions{}, "main",
                                            &entry_f);
    ASSERT_TRUE(msl_f.valid()) << msl_f.failure;

    BackendComputePipelineDesc desc_a, desc_b;
    desc_a.compute_shader_msl = msl_a.msl_text();
    desc_a.compute_entry_point = entry_a;
    desc_b.compute_shader_msl = msl_b.msl_text();
    desc_b.compute_entry_point = entry_b;
    auto kernel_a = device.create_compute_pipeline(desc_a);
    auto kernel_b = device.create_compute_pipeline(desc_b);
    ASSERT_TRUE(kernel_a && kernel_a->valid()) << msl_a.msl_text();
    ASSERT_TRUE(kernel_b && kernel_b->valid()) << msl_b.msl_text();
    BackendPipelineDesc desc_c{};
    desc_c.vertex_shader_msl = msl_c.msl_text();
    desc_c.vertex_entry_point = entry_c;
    desc_c.fragment_shader_msl = msl_f.msl_text();
    desc_c.fragment_entry_point = entry_f;
    desc_c.color_format = PixelFormat::RGBA8Unorm;
    desc_c.input_primitive_class = BackendPrimitiveClass::Triangle;
    auto pipeline_c = device.create_pipeline(desc_c);
    ASSERT_TRUE(pipeline_c && pipeline_c->valid()) << msl_c.msl_text();

    // One triangle covering the target's centre, drawn twice (2 instances).
    const auto heap_with = [&](const void* data, usize n, usize size = 4096) {
        BackendHeapDesc d{};
        d.size = size;
        d.cpu_visible = d.buffers_only = true;
        auto heap = device.create_heap(d);
        if (heap) {
            std::memset(heap->host_pointer(), 0xCD, size);
            if (data) std::memcpy(heap->host_pointer(), data, n);
        }
        return heap;
    };
    const float vertices[3][6] = {{-1, -1, 1, 0, 0, 1}, {3, -1, 0, 1, 0, 1}, {-1, 3, 0, 0, 1, 1}};
    const u32 pull_params[2] = {0, pulled.used_bindings[0].indices(sizeof(vertices))};
    constexpr u32 positions = 3, instances = 2, primitives = 1;
    std::array<u32, kGsHeadWords + 3> assembly{};
    assembly[kGsHeadPositions] = positions;
    assembly[kGsHeadInstances] = instances;
    assembly[kGsHeadPrimitives] = primitives;
    assembly[kGsHeadWords + 0] = 0;
    assembly[kGsHeadWords + 1] = 1;
    assembly[kGsHeadWords + 2] = 2;
    const u32 threads_a = positions * instances;
    const u32 threads_b = instances * primitives * info->invocations;
    std::array<u32, kGsParamWords> params_a{}, params_b{};
    params_a[kGsParamThreads] = threads_a;
    params_b[kGsParamThreads] = threads_b;
    const u32 per_invocation = info->indices_per_invocation();
    auto vertex_heap = heap_with(vertices, sizeof(vertices));
    auto pull_params_heap = heap_with(pull_params, sizeof(pull_params));
    auto records_in = heap_with(nullptr, 0, 1 << 16);
    auto params_a_heap = heap_with(params_a.data(), sizeof(params_a));
    auto params_b_heap = heap_with(params_b.data(), sizeof(params_b));
    auto assembly_heap = heap_with(assembly.data(), sizeof(assembly));
    auto records_out = heap_with(nullptr, 0, 1 << 16);
    auto indices_out = heap_with(nullptr, 0);
    auto statistics = heap_with(nullptr, 0);
    ASSERT_TRUE(vertex_heap && pull_params_heap && records_in && params_a_heap && params_b_heap && assembly_heap &&
                records_out && indices_out && statistics);
    // Record 0 of the output is the dead vertex: x = 2w lies outside the
    // clip volume.
    auto* dead = static_cast<float*>(records_out->host_pointer()) + layout.records.position_slot() * 4;
    dead[0] = 2.0f, dead[1] = 0.0f, dead[2] = 0.0f, dead[3] = 1.0f;
    BackendBufferDesc sizes_desc{};
    sizes_desc.byte_width = 64;
    sizes_desc.constant_buffer = true;
    const std::array<u32, 16> sizes{};
    auto sizes_buffer = device.create_buffer(sizes_desc, sizes.data());
    const auto make_table = [&](const Table& t, std::vector<BackendHeap*> heaps) {
        auto table = device.create_descriptor_table({static_cast<unsigned>(t.bindings.size() + 1),
                                                     BackendDescriptorClass::Buffer});
        for (usize i = 0; i < heaps.size(); ++i) EXPECT_TRUE(table->set_buffer(static_cast<unsigned>(i), heaps[i]->buffer(), 0));
        EXPECT_TRUE(table->set_buffer(static_cast<unsigned>(heaps.size()), sizes_buffer.get(), 0));
        return table;
    };
    auto tab_a = make_table(table_a, {vertex_heap.get(), pull_params_heap.get(), records_in.get(), params_a_heap.get(),
                                      assembly_heap.get(), params_a_heap.get()});
    auto tab_b = make_table(table_b, {records_in.get(), params_b_heap.get(), assembly_heap.get(), records_out.get(),
                                      indices_out.get(), statistics.get()});
    auto tab_c = make_table(table_c, {records_out.get()});

    BackendDispatchCall dispatch{};
    dispatch.pipeline = kernel_a.get();
    dispatch.threads_per_group_x = kGsKernelLocalSize;
    dispatch.group_count_x = 1;
    dispatch.group_count_y = dispatch.group_count_z = 1;
    dispatch.descriptor_tables[4] = tab_a.get();
    ASSERT_TRUE(device.dispatch(dispatch));
    dispatch.pipeline = kernel_b.get();
    dispatch.descriptor_tables[4] = tab_b.get();
    ASSERT_TRUE(device.dispatch(dispatch));
    ASSERT_TRUE(device.wait_idle());

    // Thread g = (instance * primitives + primitive) * invocations + invocation
    // owns vertices [1 + 4g, 5 + 4g) and index slots [6g, 6g + 6).
    const auto* words_out = static_cast<const u32*>(records_out->host_pointer());
    const auto* index_words = static_cast<const u32*>(indices_out->host_pointer());
    for (u32 g = 0; g < threads_b; ++g) {
        const u32 instance = g / 2, invocation = g % 2;
        const u32 base = 1 + 4 * g;
        // Strip of 3: one triangle (v0, v1, v2), then dead slots.
        EXPECT_EQ(index_words[6 * g + 0], base + 0) << g;
        EXPECT_EQ(index_words[6 * g + 1], base + 1) << g;
        EXPECT_EQ(index_words[6 * g + 2], base + 2) << g;
        for (u32 i = 3; i < 6; ++i) EXPECT_EQ(index_words[6 * g + i], 0u) << g << " slot " << i;
        for (u32 k = 0; k < 3; ++k) {
            const u32* record = words_out + (base + k) * record_words;
            // g_info at Location 2: VertexIndex * 10 + InstanceIndex, plus
            // InvocationId * 1000 and PrimitiveId (0) * 100000.
            EXPECT_EQ(record[2 * 4], k * 10 + instance + invocation * 1000) << g << " vertex " << k;
            // gl_Layer = InvocationId.
            EXPECT_EQ(record[layout.records.misc_slot() * 4 + 1], invocation) << g;
            float position[4];
            std::memcpy(position, record + layout.records.position_slot() * 4, sizeof(position));
            EXPECT_EQ(position[0], vertices[k][0]);
            EXPECT_EQ(position[1], vertices[k][1]);
            EXPECT_EQ(position[3], 1.0f);
        }
    }

    // Pass C into two layers: invocation 0 draws layer 0, invocation 1 layer 1.
    BackendTexture2DDesc td{};
    td.width = td.height = 4;
    td.array_size = 2;
    td.pixel_format = PixelFormat::RGBA8Unorm;
    td.render_target = true;
    auto target = device.create_texture_2d(td, nullptr, 0);
    ASSERT_TRUE(target && target->valid());
    BackendRenderPassDesc pass{};
    pass.color_targets[0] = target.get();
    pass.color_array_sizes[0] = 2;
    auto render_pass = device.create_render_pass_standalone(pass);
    ASSERT_TRUE(render_pass && render_pass->valid());
    BackendDrawCall call{};
    call.pipeline = pipeline_c.get();
    call.topology = BackendPrimitiveTopology::TriangleList;
    call.index_buffer = indices_out->buffer();
    call.index_32bit = true;
    call.index_count = threads_b * per_invocation;
    call.instance_count = 1;
    call.vertex_descriptor_tables[4] = tab_c.get();
    call.viewport = {0, 0, 4, 4, 0, 1};
    ASSERT_TRUE(render_pass->draw(call));
    ASSERT_TRUE(render_pass->end());
    ASSERT_TRUE(device.wait_idle());
    for (u32 layer = 0; layer < 2; ++layer) {
        std::array<u8, 4 * 4 * 4> pixels{};
        ASSERT_TRUE(target->readback_slice(0, layer, pixels.data(), 16));
        // The triangle covers every pixel; the vertex colours interpolate
        // over it, so each pixel has full alpha and some colour.
        for (u32 p = 0; p < 16; ++p) {
            EXPECT_EQ(pixels[p * 4 + 3], 255) << "layer " << layer << " pixel " << p;
        }
    }
}
