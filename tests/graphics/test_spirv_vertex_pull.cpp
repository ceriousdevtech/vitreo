// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_spirv_vertex_pull.cpp
/// @brief Vulkan vertex input through the SPIR-V vertex-pull pass, on the GPU.
///
/// Vulkan spec "Fixed-Function Vertex Processing" and "Format Definition":
/// every attribute reads its format at offset + index * stride of its binding,
/// missing components read (0, 0, 0, 1), and with robustBufferAccess a fetch
/// past the bound range reads (0, 0, 0, 1) too.

#include <gtest/gtest.h>

#include "graphics/contracts/backend_device.hpp"
#include "graphics/contracts/backend_render_pass.hpp"
#include "graphics/metal/metal_device.hpp"
#include "graphics/shaders/glsl_to_spirv.hpp"
#include "graphics/shaders/spirv_to_msl.hpp"
#include "graphics/shaders/spirv_vertex_pull.hpp"

#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <random>
#include <string>
#include <vector>

using namespace vitreo::graphics;
using vitreo::u32;
using vitreo::u8;
using vitreo::u16;
using vitreo::u64;
using vitreo::usize;

namespace {

u16 half(float value) {
    __fp16 h = static_cast<__fp16>(value);
    u16 bits;
    std::memcpy(&bits, &h, 2);
    return bits;
}

/// An unsigned 11- or 10-bit float from exponent and mantissa fields.
u32 small_float_bits(u32 exponent, u32 mantissa, u32 mantissa_bits) { return (exponent << mantissa_bits) | mantissa; }

/// What a draw reads through binding 0 of a layout: `bytes` from byte `start`
/// on (a vertex buffer offset need not be a multiple of 4).
struct PullRun {
    std::vector<u8> memory;
    u32 start{0};
    u32 bytes{0};
    u32 first_vertex{0};
    u32 vertices{1};
};

/// Runs `source`, which stores `slots` uvec4 a vertex from `values[gl_VertexIndex
/// - first * slots]` on, over `run`. Empty (with a test failure) when a step
/// fails.
std::vector<std::array<u32, 4>> run_pull(const std::string& source, const VertexPullLayout& layout, const PullRun& run,
                                         u32 slots) {
    auto& device = MetalDevice::instance();
    glsl_compiler_init();
    GlslCompileOptions gopts{};
    gopts.vulkan_semantics = true;
    std::vector<u32> spirv;
    if (!compile_glsl_to_spirv(source.c_str(), ShaderStage::Vertex, gopts, spirv)) {
        ADD_FAILURE() << "glsl";
        return {};
    }
    const auto pulled = apply_vertex_pull(spirv, "main", layout);
    if (!pulled.valid() || pulled.used_bindings.size() != 1) {
        ADD_FAILURE() << pulled.failure;
        return {};
    }
    MslCompileOptions mopts{};
    mopts.argument_buffers = true;
    mopts.disable_rasterization = true;
    auto& out_set = mopts.vulkan_sets[0];
    out_set.active = true;
    out_set.metal_buffer_index = BACKEND_DESCRIPTOR_TABLE_BUFFER_BASE;
    out_set.slot_count = 2;
    out_set.buffer_size_slot = 1;
    out_set.bindings = {{0, 1, MslVulkanBindingKind::Buffer, 0, 0}};
    auto& pull = mopts.vulkan_vertex_pull;
    pull.active = true;
    pull.metal_buffer_index = BACKEND_DESCRIPTOR_TABLE_BUFFER_BASE + 4;
    pull.slot_count = 3;
    pull.buffer_size_slot = 2;
    pull.bindings = {{0, 1, MslVulkanBindingKind::Buffer, 0, 0},
                     {layout.params_binding, 1, MslVulkanBindingKind::Buffer, 1, 0}};
    std::string entry;
    const auto shader =
        compile_spirv_to_msl(pulled.words.data(), pulled.words.size(), ShaderStage::Vertex, mopts, "main", &entry);
    if (!shader.valid()) {
        ADD_FAILURE() << shader.failure;
        return {};
    }
    BackendPipelineDesc pd{};
    pd.vertex_shader_msl = shader.msl_text();
    pd.vertex_entry_point = entry;
    pd.rasterization_enabled = false;
    pd.attachmentless = true;
    // As the Vulkan layer compiles its vertex stages.
    pd.vertex_math_mode = BackendMathMode::Safe;
    pd.preserve_invariance = true;
    auto pipeline = device.create_pipeline(pd);
    if (!pipeline || !pipeline->valid()) {
        ADD_FAILURE() << shader.msl_text();
        return {};
    }
    const auto heap_of = [&](usize size, const void* data, usize n) {
        BackendHeapDesc desc{};
        desc.size = size;
        desc.cpu_visible = desc.buffers_only = true;
        auto heap = device.create_heap(desc);
        if (heap && n) std::memcpy(heap->host_pointer(), data, n);
        return heap;
    };
    const usize out_bytes = usize{run.vertices} * slots * 16;
    auto vertex_heap = heap_of(run.memory.size(), run.memory.data(), run.memory.size());
    const auto slot = vertex_pull_slot(pulled.used_bindings[0], run.start, run.bytes, 0);
    const u32 params_words[2] = {slot.bias, slot.indices};
    auto params_heap = heap_of(4096, params_words, sizeof(params_words));
    auto out_heap = heap_of(out_bytes, nullptr, 0);
    const auto sizes_of = [&](std::vector<u32> sizes) {
        BackendBufferDesc desc{};
        desc.byte_width = sizes.size() * 4;
        desc.constant_buffer = true;
        return device.create_buffer(desc, sizes.data());
    };
    auto out_sizes = sizes_of({static_cast<u32>(out_bytes), 0});
    auto pull_sizes = sizes_of({static_cast<u32>(run.memory.size()), 8, 0});
    auto out_table = device.create_descriptor_table({2, BackendDescriptorClass::Buffer});
    auto pull_table = device.create_descriptor_table({3, BackendDescriptorClass::Buffer});
    BackendRenderPassDesc pass{};
    pass.attachmentless_width = pass.attachmentless_height = 1;
    auto render_pass = device.create_render_pass_standalone(pass);
    BackendDrawCall call{};
    call.pipeline = pipeline.get();
    call.topology = BackendPrimitiveTopology::PointList;
    call.vertex_count = run.vertices;
    call.first_vertex = run.first_vertex;
    call.instance_count = 1;
    call.vertex_descriptor_tables[0] = out_table.get();
    call.vertex_descriptor_tables[4] = pull_table.get();
    if (!vertex_heap || !params_heap || !out_heap || !out_table->set_buffer(0, out_heap->buffer(), 0) ||
        !out_table->set_buffer(1, out_sizes.get(), 0) ||
        !pull_table->set_buffer(0, vertex_heap->buffer(), run.start & ~3u) ||
        !pull_table->set_buffer(1, params_heap->buffer(), 0) || !pull_table->set_buffer(2, pull_sizes.get(), 0) ||
        !render_pass || !render_pass->valid() || !render_pass->draw(call) || !render_pass->end() ||
        !device.wait_idle()) {
        ADD_FAILURE() << "draw";
        return {};
    }
    std::vector<std::array<u32, 4>> out(usize{run.vertices} * slots);
    std::memcpy(out.data(), out_heap->host_pointer(), out_bytes);
    return out;
}

} // namespace

TEST(SpirvVertexPull, EveryFormatFamilyDecodesAndOutOfRangeReadsZeroOne) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    constexpr auto source = R"(
#version 450
layout(location = 0) in vec4 unorm8;
layout(location = 1) in vec2 snorm16;
layout(location = 2) in uvec4 uint8;
layout(location = 3) in vec4 bgra8;
layout(location = 4) in vec4 packed1010102;
layout(location = 5) in vec3 small_floats;
layout(location = 6) in vec4 halves;
layout(location = 7) in vec4 rgb32;
layout(location = 8) in ivec2 sint16;
layout(location = 9) in vec4 sscaled8;
layout(location = 10) in float per_instance;
layout(location = 11) in uvec2 unaligned_bytes;
layout(std430, set = 0, binding = 0) buffer Out { vec4 values[]; } results;
void main() {
    uint at = uint(gl_VertexIndex) * 12u;
    results.values[at + 0u] = unorm8;
    results.values[at + 1u] = vec4(snorm16, 0.0, 0.0);
    results.values[at + 2u] = vec4(uint8);
    results.values[at + 3u] = bgra8;
    results.values[at + 4u] = packed1010102;
    results.values[at + 5u] = vec4(small_floats, 0.0);
    results.values[at + 6u] = halves;
    results.values[at + 7u] = rgb32;
    results.values[at + 8u] = vec4(sint16, 0.0, 0.0);
    results.values[at + 9u] = sscaled8;
    results.values[at + 10u] = vec4(per_instance);
    results.values[at + 11u] = vec4(unaligned_bytes, 0.0, 0.0);
    gl_Position = vec4(0.0);
}
)";
    glsl_compiler_init();
    GlslCompileOptions gopts{};
    gopts.vulkan_semantics = true;
    std::vector<u32> spirv;
    ASSERT_TRUE(compile_glsl_to_spirv(source, ShaderStage::Vertex, gopts, spirv));

    using K = VertexComponentKind;
    VertexPullLayout layout;
    layout.bindings = {{0, 64, false}, {1, 4, true}, {2, 2, false}};
    layout.attributes = {
        {0, 0, 0, {VertexPacking::Components, K::Unorm, 4, 8}},
        {1, 0, 4, {VertexPacking::Components, K::Snorm, 2, 16}},
        {2, 0, 8, {VertexPacking::Components, K::Uint, 4, 8}},
        {3, 0, 12, {VertexPacking::Components, K::Unorm, 4, 8, true}},
        {4, 0, 16, {VertexPacking::Packed2101010, K::Unorm, 4, 0}},
        {5, 0, 20, {VertexPacking::Packed11_11_10, K::Float, 3, 0}},
        {6, 0, 24, {VertexPacking::Components, K::Float, 4, 16}},
        {7, 0, 32, {VertexPacking::Components, K::Float, 3, 32}},
        {8, 0, 44, {VertexPacking::Components, K::Sint, 2, 16}},
        {9, 0, 48, {VertexPacking::Components, K::Sscaled, 4, 8}},
        {10, 1, 0, {VertexPacking::Components, K::Float, 1, 32}},
        {11, 2, 0, {VertexPacking::Components, K::Uint, 2, 8}},
    };
    const auto pulled = apply_vertex_pull(spirv, "main", layout);
    ASSERT_TRUE(pulled.valid()) << pulled.failure;
    ASSERT_EQ(pulled.used_bindings.size(), 3u);

    MslCompileOptions mopts{};
    mopts.argument_buffers = true;
    mopts.disable_rasterization = true;
    auto& out_set = mopts.vulkan_sets[0];
    out_set.active = true;
    out_set.metal_buffer_index = BACKEND_DESCRIPTOR_TABLE_BUFFER_BASE;
    out_set.slot_count = 2;
    out_set.buffer_size_slot = 1;
    out_set.bindings = {{0, 1, MslVulkanBindingKind::Buffer, 0, 0}};
    auto& pull = mopts.vulkan_vertex_pull;
    pull.active = true;
    pull.metal_buffer_index = BACKEND_DESCRIPTOR_TABLE_BUFFER_BASE + 4;
    pull.slot_count = 5;
    pull.buffer_size_slot = 4;
    pull.bindings = {{0, 1, MslVulkanBindingKind::Buffer, 0, 0},
                     {1, 1, MslVulkanBindingKind::Buffer, 1, 0},
                     {2, 1, MslVulkanBindingKind::Buffer, 2, 0},
                     {layout.params_binding, 1, MslVulkanBindingKind::Buffer, 3, 0}};
    std::string entry;
    const auto shader = compile_spirv_to_msl(pulled.words.data(), pulled.words.size(), ShaderStage::Vertex, mopts,
                                             "main", &entry);
    ASSERT_TRUE(shader.valid()) << shader.failure;

    BackendPipelineDesc pd{};
    pd.vertex_shader_msl = shader.msl_text();
    pd.vertex_entry_point = entry;
    pd.rasterization_enabled = false;
    pd.attachmentless = true;
    auto pipeline = device.create_pipeline(pd);
    ASSERT_TRUE(pipeline && pipeline->valid()) << shader.msl_text();

    // Vertex data: two vertices of 64 bytes; the bound range holds exactly two.
    std::vector<u8> vertices(128, 0);
    const auto put = [&](usize at, const void* data, usize n) { std::memcpy(vertices.data() + at, data, n); };
    for (u32 v = 0; v < 2; ++v) {
        const usize base = v * 64u;
        const u8 unorm[4] = {0, 51, 102, 255};
        put(base + 0, unorm, 4);
        const short snorm[2] = {32767, static_cast<short>(-32768)};
        put(base + 4, snorm, 4);
        const u8 uints[4] = {1, 2, 3, static_cast<u8>(200 + v)};
        put(base + 8, uints, 4);
        const u8 bgra[4] = {255, 0, 51, 102};  // B, G, R, A
        put(base + 12, bgra, 4);
        const u32 packed = 1023u | (512u << 10) | (0u << 20) | (3u << 30);
        put(base + 16, &packed, 4);
        // 1.0 (e=15, m=0), 0.5 (e=14, m=0), 2.0 (e=16, m=0 in the 10-bit field).
        const u32 floats = small_float_bits(15, 0, 6) | (small_float_bits(14, 0, 6) << 11) | (small_float_bits(16, 0, 5) << 22);
        put(base + 20, &floats, 4);
        const u16 halves[4] = {half(1.5f), half(-2.0f), half(0.25f), half(8.0f)};
        put(base + 24, halves, 8);
        const float rgb[3] = {3.0f, 4.0f, 5.0f + static_cast<float>(v)};
        put(base + 32, rgb, 12);
        const short sints[2] = {-5, 7};
        put(base + 44, sints, 4);
        const signed char scaled[4] = {-128, -1, 0, 127};
        put(base + 48, scaled, 4);
    }
    const float instance_value = 42.0f;
    const auto heap_with = [&](const void* data, usize n) {
        BackendHeapDesc desc{};
        desc.size = 4096;
        desc.cpu_visible = desc.buffers_only = true;
        auto heap = device.create_heap(desc);
        if (heap && data) std::memcpy(heap->host_pointer(), data, n);
        return heap;
    };
    auto vertex_heap = heap_with(vertices.data(), vertices.size());
    auto instance_heap = heap_with(&instance_value, 4);
    // Binding 2 starts 3 bytes past a word boundary: bound at the word below
    // with bias 3, its range ending after vertex 1 (bytes 3..6).
    const u8 unaligned[8] = {0xEE, 0xEE, 0xEE, 10, 11, 20, 21, 0xEE};
    auto byte_heap = heap_with(unaligned, sizeof(unaligned));
    // Per binding: bias, indices its range holds (128, 4 and 4 bytes).
    const auto& uses = pulled.used_bindings;
    const u32 params_words[6] = {0, uses[0].indices(128), 0, uses[1].indices(4), 3, uses[2].indices(4)};
    auto params_heap = heap_with(params_words, sizeof(params_words));
    auto out_heap = heap_with(nullptr, 0);
    ASSERT_TRUE(vertex_heap && instance_heap && out_heap && byte_heap && params_heap);
    std::memset(out_heap->host_pointer(), 0xFF, 4096);
    const auto sizes_buffer = [&](std::vector<u32> sizes) {
        BackendBufferDesc desc{};
        desc.byte_width = sizes.size() * 4;
        desc.constant_buffer = true;
        return device.create_buffer(desc, sizes.data());
    };
    auto out_sizes = sizes_buffer({4096, 0});
    auto pull_sizes = sizes_buffer({128, 4, 8, 24, 0});
    auto out_table = device.create_descriptor_table({2, BackendDescriptorClass::Buffer});
    auto pull_table = device.create_descriptor_table({5, BackendDescriptorClass::Buffer});
    ASSERT_TRUE(out_table && pull_table && out_sizes && pull_sizes);
    ASSERT_TRUE(out_table->set_buffer(0, out_heap->buffer(), 0));
    ASSERT_TRUE(out_table->set_buffer(1, out_sizes.get(), 0));
    ASSERT_TRUE(pull_table->set_buffer(0, vertex_heap->buffer(), 0));
    ASSERT_TRUE(pull_table->set_buffer(1, instance_heap->buffer(), 0));
    ASSERT_TRUE(pull_table->set_buffer(2, byte_heap->buffer(), 0));
    ASSERT_TRUE(pull_table->set_buffer(3, params_heap->buffer(), 0));
    ASSERT_TRUE(pull_table->set_buffer(4, pull_sizes.get(), 0));

    BackendRenderPassDesc pass{};
    pass.attachmentless_width = pass.attachmentless_height = 1;
    auto render_pass = device.create_render_pass_standalone(pass);
    ASSERT_TRUE(render_pass && render_pass->valid());
    BackendDrawCall call{};
    call.pipeline = pipeline.get();
    call.topology = BackendPrimitiveTopology::PointList;
    call.vertex_count = 3;  // vertex 2 lies past the bound range
    call.instance_count = 1;
    call.vertex_descriptor_tables[0] = out_table.get();
    call.vertex_descriptor_tables[4] = pull_table.get();
    ASSERT_TRUE(render_pass->draw(call));
    ASSERT_TRUE(render_pass->end());
    ASSERT_TRUE(device.wait_idle());

    const float* out = static_cast<const float*>(out_heap->host_pointer());
    const auto vec = [&](u32 vertex, u32 slot) {
        const float* v = out + (vertex * 12u + slot) * 4u;
        return std::array<float, 4>{v[0], v[1], v[2], v[3]};
    };
    const auto near = [](std::array<float, 4> a, std::array<float, 4> b) {
        for (int i = 0; i < 4; ++i) {
            if (std::fabs(a[i] - b[i]) > 1e-3f) return false;
        }
        return true;
    };
    for (u32 v = 0; v < 2; ++v) {
        EXPECT_TRUE(near(vec(v, 0), {0.0f, 0.2f, 0.4f, 1.0f})) << "unorm8 v" << v;
        EXPECT_TRUE(near(vec(v, 1), {1.0f, -1.0f, 0.0f, 0.0f})) << "snorm16 (-32768 clamps to -1)";
        EXPECT_TRUE(near(vec(v, 2), {1.0f, 2.0f, 3.0f, static_cast<float>(200 + v)})) << "uint8";
        EXPECT_TRUE(near(vec(v, 3), {0.2f, 0.0f, 1.0f, 0.4f})) << "bgra8 swaps R and B";
        EXPECT_TRUE(near(vec(v, 4), {1.0f, 512.0f / 1023.0f, 0.0f, 1.0f})) << "2:10:10:10";
        EXPECT_TRUE(near(vec(v, 5), {1.0f, 0.5f, 2.0f, 0.0f})) << "11/11/10 float";
        EXPECT_TRUE(near(vec(v, 6), {1.5f, -2.0f, 0.25f, 8.0f})) << "half";
        EXPECT_TRUE(near(vec(v, 7), {3.0f, 4.0f, 5.0f + static_cast<float>(v), 1.0f})) << "rgb32 + w = 1";
        EXPECT_TRUE(near(vec(v, 8), {-5.0f, 7.0f, 0.0f, 0.0f})) << "sint16";
        EXPECT_TRUE(near(vec(v, 9), {-128.0f, -1.0f, 0.0f, 127.0f})) << "sscaled8";
        EXPECT_TRUE(near(vec(v, 10), {42.0f, 42.0f, 42.0f, 42.0f})) << "per-instance";
        EXPECT_TRUE(near(vec(v, 11), {10.0f + 10.0f * v, 11.0f + 10.0f * v, 0.0f, 0.0f})) << "unaligned base";
    }
    // Vertex 2: every per-vertex attribute is out of range.
    EXPECT_TRUE(near(vec(2, 0), {0.0f, 0.0f, 0.0f, 1.0f}));
    EXPECT_TRUE(near(vec(2, 2), {0.0f, 0.0f, 0.0f, 1.0f}));
    EXPECT_TRUE(near(vec(2, 7), {0.0f, 0.0f, 0.0f, 1.0f}));
    EXPECT_TRUE(near(vec(2, 11), {0.0f, 0.0f, 0.0f, 0.0f})) << "past the unaligned binding's range (xy only)";
    EXPECT_TRUE(near(vec(2, 10), {42.0f, 42.0f, 42.0f, 42.0f})) << "the instance attribute is in range";
}

TEST(SpirvVertexPull, SmallComponentsReadTheSameFromEveryByteAddress) {
    // Spec "Vertex Input Address Calculation": a component's address is a
    // multiple of its own size only, so 8- and 16-bit components start
    // anywhere in a word, through the vertex buffer's offset or through the
    // stride. The value must not depend on it, not even in its last bit: two
    // pipelines may read one position from two layouts and compare depth for
    // equality.
    if (!MetalDevice::instance().available()) GTEST_SKIP() << "no Metal device";
    using K = VertexComponentKind;
    constexpr u32 kVertices = 512;
    const auto format = [](K kind, u32 components, u32 bits, bool swap = false) {
        return VertexAttributeFormat{VertexPacking::Components, kind, static_cast<u8>(components),
                                     static_cast<u8>(bits), swap};
    };
    struct Case {
        const char* type;
        VertexAttributeFormat format;
    };
    const Case bytes[] = {{"vec4", format(K::Unorm, 4, 8)},   {"vec4", format(K::Snorm, 4, 8)},
                          {"vec4", format(K::Unorm, 4, 8, true)}, {"uvec4", format(K::Uint, 4, 8)},
                          {"ivec4", format(K::Sint, 3, 8)},   {"vec4", format(K::Unorm, 3, 8)},
                          {"vec4", format(K::Snorm, 2, 8)},   {"float", format(K::Unorm, 1, 8)},
                          {"vec4", format(K::Uscaled, 4, 8)}};
    const Case halves[] = {{"vec4", format(K::Unorm, 4, 16)}, {"vec4", format(K::Snorm, 4, 16)},
                           {"vec4", format(K::Float, 4, 16)}, {"uvec4", format(K::Uint, 2, 16)},
                           {"vec4", format(K::Float, 3, 16)}, {"vec4", format(K::Snorm, 2, 16)},
                           {"vec4", format(K::Sscaled, 2, 16)}, {"float", format(K::Float, 1, 16)}};
    std::mt19937 random(12345);
    const auto check = [&](std::span<const Case> cases, u32 size, std::vector<std::pair<u32, u32>> placements) {
        const u32 slots = static_cast<u32>(cases.size());
        std::string source = "#version 450\n", body;
        VertexPullLayout layout;
        u32 stride = 0;
        for (u32 i = 0; i < slots; ++i) {
            const std::string type = cases[i].type, n = std::to_string(i);
            source += "layout(location = " + n + ") in " + type + " a" + n + ";\n";
            const std::string wide = type == "float" ? "vec4(a" + n + ")" : "a" + n;
            body += "    o.values[at + " + n + "u] = " +
                    (type == "uvec4" ? wide : type == "ivec4" ? "uvec4(" + wide + ")" : "floatBitsToUint(" + wide + ")") + ";\n";
            layout.attributes.push_back({i, 0, stride, cases[i].format});
            stride += (cases[i].format.bytes() + 3) & ~3u;
        }
        source += "layout(std430, set = 0, binding = 0) buffer Out { uvec4 values[]; } o;\nvoid main() {\n"
                  "    uint at = uint(gl_VertexIndex) * " + std::to_string(slots) + "u;\n" + body +
                  "    gl_Position = vec4(0.0);\n}\n";
        // One vertex after another without padding; every 16-bit value that
        // is not a NaN, with the ends of each range first.
        std::vector<u8> data(usize{kVertices} * stride);
        for (usize at = 0; at < data.size(); at += 2) {
            constexpr u16 kEnds[] = {0x0000, 0xFFFF, 0x7FFF, 0x8000, 0x8001, 0x7F80, 0x0180, 0x3C00};
            u16 value = at < 16 * usize{stride} ? kEnds[(at / 2 + at / stride) % 8] : static_cast<u16>(random());
            if (size == 2 && (value & 0x7C00) == 0x7C00) value &= 0xFBFF;
            std::memcpy(data.data() + at, &value, 2);
        }
        std::vector<std::array<u32, 4>> expected;
        for (const auto& [start, extra] : placements) {
            SCOPED_TRACE(testing::Message() << size << "-byte components from byte " << start << ", stride " << stride + extra);
            layout.bindings = {{0, stride + extra, false}};
            PullRun run;
            run.start = start;
            run.vertices = kVertices + 1;  // The last one lies past the range.
            run.bytes = kVertices * (stride + extra);
            run.memory.assign(start + run.bytes + 64, 0xEE);
            for (u32 v = 0; v < kVertices; ++v) {
                std::memcpy(run.memory.data() + start + usize{v} * (stride + extra), data.data() + usize{v} * stride, stride);
            }
            const auto got = run_pull(source, layout, run, slots);
            ASSERT_EQ(got.size(), usize{kVertices + 1} * slots);
            if (expected.empty()) expected = got;
            u32 differing = 0;
            for (usize i = 0; i < got.size(); ++i) {
                if (got[i] != expected[i] && ++differing <= 5) {
                    ADD_FAILURE() << "vertex " << i / slots << " attribute " << i % slots;
                }
            }
        }
        // The values themselves.
        u32 wrong = 0;
        for (u32 v = 0; v < kVertices; ++v) {
            for (u32 i = 0; i < slots; ++i) {
                const auto& f = cases[i].format;
                const bool one = std::string(cases[i].type) == "float";
                for (u32 c = 0; c < 4; ++c) {
                    const u32 from = one ? 0 : f.swap_rb && c < 3 ? 2 - c : c;
                    const u32 bits = expected[usize{v} * slots + i][c];
                    float value;
                    std::memcpy(&value, &bits, 4);
                    u32 raw = 0;
                    if (from < f.components) {
                        std::memcpy(&raw, data.data() + usize{v} * stride + layout.attributes[i].offset + from * size, size);
                    }
                    const float largest = size == 1 ? 127.0f : 32767.0f;
                    const float as_signed = size == 1 ? static_cast<float>(static_cast<signed char>(raw))
                                                      : static_cast<float>(static_cast<short>(raw));
                    bool right = false;
                    if (from >= f.components) {
                        const bool integer = f.kind == K::Uint || f.kind == K::Sint;
                        right = integer ? bits == (c == 3 ? 1u : 0u) : value == (c == 3 ? 1.0f : 0.0f);
                    } else if (f.kind == K::Uint) {
                        right = bits == raw;
                    } else if (f.kind == K::Sint) {
                        right = bits == static_cast<u32>(static_cast<int>(as_signed));
                    } else if (f.kind == K::Uscaled) {
                        right = value == static_cast<float>(raw);
                    } else if (f.kind == K::Sscaled) {
                        right = value == as_signed;
                    } else if (f.kind == K::Float) {
                        __fp16 h;
                        const u16 low = static_cast<u16>(raw);
                        std::memcpy(&h, &low, 2);
                        right = value == static_cast<float>(h);
                    } else {
                        const float exact = f.kind == K::Unorm ? static_cast<float>(raw) / (2.0f * largest + 1.0f)
                                                               : std::max(as_signed / largest, -1.0f);
                        // 0, 1 and -1 are exact (spec "Fixed-Point Data Conversions").
                        const bool end = exact == 0.0f || std::fabs(exact) == 1.0f;
                        right = end ? value == exact : std::fabs(value - exact) <= 2.4e-7f * std::fabs(exact);
                    }
                    if (!right && ++wrong <= 5) {
                        ADD_FAILURE() << size << "-byte attribute " << i << " component " << c << " raw " << raw << " reads "
                                      << value << " (0x" << std::hex << bits << std::dec << ")";
                    }
                }
            }
        }
        // The vertex past the range.
        for (u32 i = 0; i < slots; ++i) {
            const bool integer = cases[i].format.kind == K::Uint || cases[i].format.kind == K::Sint;
            const bool one = std::string(cases[i].type) == "float";
            const std::array<u32, 4> outside{0, 0, 0, one ? 0u : integer ? 1u : 0x3F800000u};
            EXPECT_EQ(expected[usize{kVertices} * slots + i], outside) << "attribute " << i;
        }
    };
    check(bytes, 1, {{0, 0}, {1, 0}, {2, 0}, {3, 0}, {0, 1}, {1, 3}, {3, 6}});
    check(halves, 2, {{0, 0}, {2, 0}, {0, 2}, {2, 6}});
}

TEST(SpirvVertexPull, AnIndexReadsItsBindingOnlyWhenEveryAttributeLiesInTheRange) {
    // Spec "Robust Buffer Access": a vertex input read outside the bound range
    // may give (0, 0, 0, x), x being 0 or 1, and the invocation's other reads
    // through the same binding may count as outside with it; a read inside the
    // range gives the memory. The index is what the shader compares, so that
    // index * stride cannot wrap back into the range.
    if (!MetalDevice::instance().available()) GTEST_SKIP() << "no Metal device";
    const std::string source = R"(#version 450
#extension GL_ARB_shader_draw_parameters : require
layout(location = 0) in vec3 position;
layout(location = 1) in vec4 colour;
layout(std430, set = 0, binding = 0) buffer Out { uvec4 values[]; } o;
void main() {
    uint at = uint(gl_VertexIndex - gl_BaseVertexARB) * 2u;
    o.values[at] = uvec4(floatBitsToUint(position), 7u);
    o.values[at + 1u] = uvec4(colour * 255.0 + 0.5);
    gl_Position = vec4(0.0);
}
)";
    using K = VertexComponentKind;
    VertexPullLayout layout;
    layout.attributes = {{0, 0, 0, {VertexPacking::Components, K::Float, 3, 32}},
                         {1, 0, 12, {VertexPacking::Components, K::Unorm, 4, 8}}};
    using Row = std::array<u32, 4>;
    PullRun run;
    run.memory.resize(4096);
    for (u32 v = 0; v < 256; ++v) {
        const float x = static_cast<float>(v * 3 + 1), position[3] = {x, x + 1.0f, x + 2.0f};
        const u8 colour[4] = {static_cast<u8>(v), 20, 30, 40};
        std::memcpy(run.memory.data() + v * 16, position, 12);
        std::memcpy(run.memory.data() + v * 16 + 12, colour, 4);
    }
    // `inside`: which indices from `first` on the range holds.
    const auto expect = [&](u32 stride, u32 bytes, u32 first, const std::vector<bool>& inside) {
        SCOPED_TRACE(testing::Message() << "stride " << stride << ", " << bytes << " bytes, from vertex " << first);
        layout.bindings = {{0, stride, false}};
        run.bytes = bytes;
        run.first_vertex = first;
        run.vertices = static_cast<u32>(inside.size());
        const auto got = run_pull(source, layout, run, 2);
        ASSERT_EQ(got.size(), inside.size() * 2);
        for (u32 i = 0; i < inside.size(); ++i) {
            Row position{0, 0, 0, 7}, colour{0, 0, 0, 255};
            if (inside[i]) {
                const u8* const at = run.memory.data() + usize{first + i} * stride;
                std::memcpy(position.data(), at, 12);
                for (u32 c = 0; c < 4; ++c) colour[c] = at[12 + c];
            }
            EXPECT_EQ(got[2 * i], position) << "position of index " << i;
            EXPECT_EQ(got[2 * i + 1], colour) << "colour of index " << i;
        }
    };
    expect(16, 48, 0, {true, true, true, false, false});
    // The range cuts the last vertex: its position fits (whole or in part),
    // its colour does not. The vertex before it is untouched.
    expect(16, 47, 0, {true, true, false, false});
    expect(16, 44, 0, {true, true, false, false});
    expect(16, 33, 0, {true, true, false, false});
    expect(32, 80, 0, {true, true, true, false});  // The last vertex needs no whole stride.
    // The colour ends past the stride (offset 12 + 4 bytes, stride 8): the
    // last index that fits has its end at the range's, 3 * 8 + 16.
    expect(8, 40, 0, {true, true, true, true, false, false});
    expect(8, 39, 0, {true, true, true, false, false, false});
    expect(16, 16, 0, {true, false});
    expect(16, 15, 0, {false, false});             // The range holds nothing.
    expect(16, 1, 0, {false, false});
    expect(0, 16, 0, {true, true, true});          // Stride 0: every index reads the first element.
    expect(0, 15, 0, {false, false});
    expect(16, 4096, 0x10000000u, {false, false});  // Index * 16 wraps to 0.
    expect(16, 4096, 254, {true, true, false});
}

TEST(SpirvVertexPull, ABindingsSlotNamesMemoryTheShaderMayRead) {
    const VertexPullBindingUse use{3, 16, 12};
    EXPECT_EQ(use.indices(0), 0u);
    EXPECT_EQ(use.indices(11), 0u);
    EXPECT_EQ(use.indices(12), 1u);
    EXPECT_EQ(use.indices(27), 1u);
    EXPECT_EQ(use.indices(28), 2u);
    EXPECT_EQ((VertexPullBindingUse{0, 0, 12}.indices(12)), ~0u) << "stride 0 reads one element for every index";
    EXPECT_EQ((VertexPullBindingUse{0, 0, 12}.indices(11)), 0u);
    EXPECT_EQ((VertexPullBindingUse{0, 1, 1}.indices(u64{1} << 40)), ~0u);
    const VertexPullBindingUse uses[] = {{4, 16, 12}, {1, 4, 4}};
    EXPECT_EQ(vertex_pull_param_words(uses), 10u);
    EXPECT_EQ(vertex_pull_param_words({}), 0u);

    // A slot names either a range with a whole first element, or the draw's
    // own readable bytes, never a shorter range.
    constexpr u64 kReadable = 0x7000;
    for (const u32 stride : {0u, 1u, 6u, 16u}) {
        for (const u32 extent : {1u, 4u, 12u, 16u, 28u}) {
            for (u64 bytes = 0; bytes < 64; ++bytes) {
                for (u64 address = 0x1000; address < 0x1004; ++address) {
                    const auto slot = vertex_pull_slot({0, stride, extent}, address, bytes, kReadable);
                    ASSERT_EQ(slot.bias, address & 3);
                    ASSERT_EQ(slot.indices != 0, bytes >= extent) << bytes << " of " << extent;
                    ASSERT_EQ(slot.address, bytes >= extent ? 0x1000 : kReadable) << bytes << " of " << extent;
                }
            }
        }
    }
    // Without robustBufferAccess (extent 0) the binding's own address stays.
    EXPECT_EQ(vertex_pull_slot({0, 16, 0}, 0x1000, 1, kReadable).address, 0x1000u);
}

TEST(SpirvVertexPull, EveryNormalizedValueIsWithinOneUlpOfTheQuotient) {
    // Spec "Conversion From Normalized Fixed-Point to Floating-Point": c / (2^b
    // - 1), and max(c / (2^(b - 1) - 1), -1) for signed values. The quotient
    // is checked to be the one a shader's own divide gives, which is correctly
    // rounded. Every 8-, 10- and 16-bit value, read by word and from bytes.
    if (!MetalDevice::instance().available()) GTEST_SKIP() << "no Metal device";
    using K = VertexComponentKind;
    const std::string source = R"(#version 450
layout(location = 0) in vec2 unorm16;
layout(location = 1) in vec2 snorm16;
layout(location = 2) in vec4 unorm8;
layout(location = 3) in vec4 snorm8;
layout(location = 4) in vec4 unorm10;
layout(location = 5) in vec4 snorm10;
layout(std430, set = 0, binding = 0) buffer Out { uvec4 values[]; } o;
void main() {
    uint at = uint(gl_VertexIndex) * 10u;
    uint word = uint(gl_VertexIndex) | (65535u - uint(gl_VertexIndex)) << 16;
    int bits = int(word);
    uvec4 u8 = (uvec4(word) >> uvec4(0u, 8u, 16u, 24u)) & 255u;
    ivec4 s8 = (ivec4(bits) << ivec4(24, 16, 8, 0)) >> 24;
    uvec4 u10 = uvec4(word & 1023u, word >> 10 & 1023u, word >> 20 & 1023u, word >> 30);
    ivec4 s10 = ivec4(bits << 22 >> 22, bits << 12 >> 22, bits << 2 >> 22, bits >> 30);
    o.values[at + 5u] = floatBitsToUint(vec4(vec2(uvec2(word & 65535u, word >> 16)) / 65535.0,
                                             max(vec2(ivec2(bits << 16 >> 16, bits >> 16)) / 32767.0, vec2(-1.0))));
    o.values[at + 6u] = floatBitsToUint(vec4(u8) / 255.0);
    o.values[at + 7u] = floatBitsToUint(max(vec4(s8) / 127.0, vec4(-1.0)));
    o.values[at + 8u] = floatBitsToUint(vec4(u10) / vec4(1023.0, 1023.0, 1023.0, 3.0));
    o.values[at + 9u] = floatBitsToUint(max(vec4(s10) / vec4(511.0, 511.0, 511.0, 1.0), vec4(-1.0)));
    o.values[at] = floatBitsToUint(vec4(unorm16, snorm16));
    o.values[at + 1u] = floatBitsToUint(unorm8);
    o.values[at + 2u] = floatBitsToUint(snorm8);
    o.values[at + 3u] = floatBitsToUint(unorm10);
    o.values[at + 4u] = floatBitsToUint(snorm10);
    gl_Position = vec4(0.0);
}
)";
    const auto ordered = [](u32 bits) {
        return bits & 0x80000000u ? -static_cast<vitreo::i64>(bits & 0x7FFFFFFFu) : static_cast<vitreo::i64>(bits);
    };
    struct Worst {
        vitreo::i64 ulp{0};
        u32 values{0}, inexact{0}, ends{0};
    };
    std::array<Worst, 3> worst;  // 8, 10 (and 2) and 16 bits
    // The stride decides how small components are fetched: by word at 4, from
    // bytes at 6. Packed words need their own alignment and stay out there.
    for (const u32 stride : {4u, 6u}) {
        for (const u32 start : {0u, 2u}) {
            if (stride == 4 && start) continue;
            SCOPED_TRACE(testing::Message() << "stride " << stride << " from byte " << start);
            const bool words = stride == 4;
            VertexPullLayout layout;
            layout.bindings = {{0, stride, false}};
            layout.attributes = {{0, 0, 0, {VertexPacking::Components, K::Unorm, 2, 16}},
                                 {1, 0, 0, {VertexPacking::Components, K::Snorm, 2, 16}},
                                 {2, 0, 0, {VertexPacking::Components, K::Unorm, 4, 8}},
                                 {3, 0, 0, {VertexPacking::Components, K::Snorm, 4, 8}},
                                 {4, 0, 0, {VertexPacking::Packed2101010, K::Unorm, 4, 0}},
                                 {5, 0, 0, {VertexPacking::Packed2101010, K::Snorm, 4, 0}}};
            PullRun run;
            run.start = start;
            run.vertices = 65536;
            run.bytes = 65536 * stride;
            run.memory.resize(start + run.bytes + 16);
            for (u32 v = 0; v < 65536; ++v) {
                const u32 word = v | (65535u - v) << 16;
                std::memcpy(run.memory.data() + start + usize{v} * stride, &word, 4);
            }
            const auto got = run_pull(source, layout, run, 10);
            ASSERT_EQ(got.size(), 65536u * 10);
            u32 wrong = 0, divides = 0;
            const auto check = [&](Worst& w, u32 bits, u32 divided, u32 raw, u32 width, bool is_signed) {
                const vitreo::i32 value = is_signed ? static_cast<vitreo::i32>(raw << (32 - width)) >> (32 - width)
                                                    : static_cast<vitreo::i32>(raw);
                const float most = static_cast<float>((1u << (is_signed ? width - 1 : width)) - 1u);
                const float quotient = std::max(static_cast<float>(value) / most, -1.0f);
                u32 exact;
                std::memcpy(&exact, &quotient, 4);
                divides += divided != exact;
                const vitreo::i64 off = std::abs(ordered(bits) - ordered(exact));
                const bool end = quotient == 0.0f || std::fabs(quotient) == 1.0f;
                ++w.values;
                w.inexact += off != 0;
                w.ends += end;
                w.ulp = std::max(w.ulp, off);
                if ((end ? off != 0 : off > 1) && ++wrong <= 5) {
                    ADD_FAILURE() << width << (is_signed ? "-bit signed " : "-bit unsigned ") << value << " is " << off
                                  << " ulp off";
                }
            };
            for (u32 v = 0; v < 65536; ++v) {
                const u32 word = v | (65535u - v) << 16;
                const auto* const row = &got[usize{v} * 10];
                for (u32 c = 0; c < 2; ++c) {
                    check(worst[2], row[0][c], row[5][c], word >> (16 * c) & 0xFFFF, 16, false);
                    check(worst[2], row[0][2 + c], row[5][2 + c], word >> (16 * c) & 0xFFFF, 16, true);
                }
                for (u32 c = 0; c < 4; ++c) {
                    check(worst[0], row[1][c], row[6][c], word >> (8 * c) & 0xFF, 8, false);
                    check(worst[0], row[2][c], row[7][c], word >> (8 * c) & 0xFF, 8, true);
                    if (!words) continue;
                    const u32 width = c == 3 ? 2 : 10;
                    check(worst[1], row[3][c], row[8][c], word >> (10 * c) & ((1u << width) - 1), width, false);
                    check(worst[1], row[4][c], row[9][c], word >> (10 * c) & ((1u << width) - 1), width, true);
                }
            }
            EXPECT_EQ(divides, 0u) << "the shader's own divide is not the correctly rounded quotient";
        }
    }
    const char* const names[] = {"8-bit", "10- and 2-bit", "16-bit"};
    for (u32 i = 0; i < 3; ++i) {
        std::printf("[ normalized ] %s: largest difference from the correctly rounded quotient %lld ulp, %u of %u reads differ\n",
                    names[i], static_cast<long long>(worst[i].ulp), worst[i].inexact, worst[i].values);
        EXPECT_GT(worst[i].ends, 0u);
    }
}

TEST(SpirvVertexPull, PullSetAloneTranslatesWithoutOtherDescriptorSets) {
    // A pipeline layout with no descriptor sets: the pull table is the only
    // argument buffer of the vertex function.
    constexpr auto source = R"(
#version 450
layout(location = 0) in vec2 position;
layout(location = 1) in vec4 colour;
layout(location = 0) out vec4 v_colour;
void main() { gl_Position = vec4(position, 0.0, 1.0); v_colour = colour; }
)";
    glsl_compiler_init();
    GlslCompileOptions gopts{};
    gopts.vulkan_semantics = true;
    std::vector<u32> spirv;
    ASSERT_TRUE(compile_glsl_to_spirv(source, ShaderStage::Vertex, gopts, spirv));
    VertexPullLayout layout;
    layout.bindings = {{0, 12, false}};
    layout.attributes = {{0, 0, 0, {VertexPacking::Components, VertexComponentKind::Float, 2, 32}},
                         {1, 0, 8, {VertexPacking::Components, VertexComponentKind::Unorm, 4, 8}}};
    const auto pulled = apply_vertex_pull(spirv, "main", layout);
    ASSERT_TRUE(pulled.valid()) << pulled.failure;
    MslCompileOptions mopts{};
    mopts.argument_buffers = true;
    mopts.texture_1d_as_2d = true;
    mopts.flip_vertex_y = true;
    auto& pull = mopts.vulkan_vertex_pull;
    pull.active = true;
    pull.metal_buffer_index = BACKEND_VERTEX_BUFFER_BASE;
    pull.slot_count = 3;
    pull.buffer_size_slot = 2;
    pull.bindings = {{0, 1, MslVulkanBindingKind::Buffer, 0, 0},
                     {layout.params_binding, 1, MslVulkanBindingKind::Buffer, 1, 0}};
    std::string entry;
    const auto shader = compile_spirv_to_msl(pulled.words.data(), pulled.words.size(), ShaderStage::Vertex, mopts,
                                             "main", &entry);
    ASSERT_TRUE(shader.valid()) << shader.failure;
    EXPECT_FALSE(std::string(shader.msl_text()).empty());
}

TEST(SpirvVertexPull, MatrixArrayAndComponentInputsTakeTheirSpecLocations) {
    // Vulkan spec "Vertex Input Description": a 32-bit matrix takes one
    // Location per column, an array one per element (all at the array's
    // Component), and a scalar or vector input reads the attribute's
    // components from its Component on. An integer input whose signedness
    // differs from the format's reads the format's value bit for bit. The
    // pull buffers take the set the shader does not use (here 7).
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    constexpr auto source = R"(
#version 450
layout(location = 0) in mat4 transform;              // locations 0..3
layout(location = 4, component = 0) in vec2 lo;     // location 4, xy
layout(location = 4, component = 2) in vec2 hi;     // location 4, zw
layout(location = 5, component = 1) in float arr[2]; // locations 5, 6 at y
layout(location = 7) in ivec2 signed_of_uint;       // R32G32_UINT
layout(std430, set = 0, binding = 0) buffer Out { vec4 values[]; } results;
void main() {
    uint at = uint(gl_VertexIndex) * 8u;
    results.values[at + 0u] = transform[0];
    results.values[at + 1u] = transform[1];
    results.values[at + 2u] = transform[2];
    results.values[at + 3u] = transform[3];
    results.values[at + 4u] = vec4(lo, hi);
    results.values[at + 5u] = vec4(arr[0], arr[1], 0.0, 0.0);
    results.values[at + 6u] = vec4(signed_of_uint, 0.0, 0.0);
    results.values[at + 7u] = vec4(1.0);
    gl_Position = vec4(0.0);
}
)";
    glsl_compiler_init();
    GlslCompileOptions gopts{};
    gopts.vulkan_semantics = true;
    std::vector<u32> spirv;
    ASSERT_TRUE(compile_glsl_to_spirv(source, ShaderStage::Vertex, gopts, spirv));
    const auto free_set = vertex_pull_free_set(spirv, MSL_VULKAN_DESCRIPTOR_SET_COUNT);
    ASSERT_TRUE(free_set.has_value());
    EXPECT_EQ(*free_set, 7u) << "the highest set the shader declares nothing in";

    using K = VertexComponentKind;
    VertexPullLayout layout;
    layout.descriptor_set = *free_set;
    // One binding, 112-byte stride: 4 columns of vec4 (64 bytes), the packed
    // location 4 (16), the array elements' vec2 attributes (8 + 8), and two
    // uints (8), padded.
    layout.bindings = {{0, 112, false}};
    const VertexAttributeFormat f4{VertexPacking::Components, K::Float, 4, 32};
    layout.attributes = {
        {0, 0, 0, f4}, {1, 0, 16, f4}, {2, 0, 32, f4}, {3, 0, 48, f4}, {4, 0, 64, f4},
        {5, 0, 80, {VertexPacking::Components, K::Float, 2, 32}},
        {6, 0, 88, {VertexPacking::Components, K::Float, 2, 32}},
        {7, 0, 96, {VertexPacking::Components, K::Uint, 2, 32}},
    };
    const auto pulled = apply_vertex_pull(spirv, "main", layout);
    ASSERT_TRUE(pulled.valid()) << pulled.failure;
    ASSERT_EQ(pulled.used_bindings.size(), 1u);

    MslCompileOptions mopts{};
    mopts.argument_buffers = true;
    mopts.disable_rasterization = true;
    auto& out_set = mopts.vulkan_sets[0];
    out_set.active = true;
    out_set.metal_buffer_index = BACKEND_DESCRIPTOR_TABLE_BUFFER_BASE;
    out_set.slot_count = 2;
    out_set.buffer_size_slot = 1;
    out_set.bindings = {{0, 1, MslVulkanBindingKind::Buffer, 0, 0}};
    auto& pull = mopts.vulkan_vertex_pull;
    pull.active = true;
    // Table 4 of the draw, as the first test binds its pull table.
    pull.metal_buffer_index = BACKEND_DESCRIPTOR_TABLE_BUFFER_BASE + 4;
    pull.slot_count = 3;
    pull.buffer_size_slot = 2;
    pull.bindings = {{0, 1, MslVulkanBindingKind::Buffer, 0, 0},
                     {layout.params_binding, 1, MslVulkanBindingKind::Buffer, 1, 0}};
    mopts.vulkan_vertex_pull_set = *free_set;
    std::string entry;
    const auto shader = compile_spirv_to_msl(pulled.words.data(), pulled.words.size(), ShaderStage::Vertex, mopts,
                                             "main", &entry);
    ASSERT_TRUE(shader.valid()) << shader.failure;
    BackendPipelineDesc pd{};
    pd.vertex_shader_msl = shader.msl_text();
    pd.vertex_entry_point = entry;
    pd.rasterization_enabled = false;
    pd.attachmentless = true;
    auto pipeline = device.create_pipeline(pd);
    ASSERT_TRUE(pipeline && pipeline->valid()) << shader.msl_text();

    std::vector<u8> vertices(224, 0);
    for (u32 v = 0; v < 2; ++v) {
        float* f = reinterpret_cast<float*>(vertices.data() + v * 112u);
        for (u32 i = 0; i < 20; ++i) f[i] = static_cast<float>(100 * v + i);  // columns + location 4
        f[20] = 50.0f + v; f[21] = 51.0f + v;                                // location 5
        f[22] = 60.0f + v; f[23] = 61.0f + v;                                // location 6
        u32* u = reinterpret_cast<u32*>(vertices.data() + v * 112u + 96u);
        u[0] = 0xFFFFFFFFu;  // reads -1 through the ivec2
        u[1] = 7u + v;
    }
    const auto heap_with = [&](const void* data, usize n) {
        BackendHeapDesc desc{};
        desc.size = 4096;
        desc.cpu_visible = desc.buffers_only = true;
        auto heap = device.create_heap(desc);
        if (heap && data) std::memcpy(heap->host_pointer(), data, n);
        return heap;
    };
    auto vertex_heap = heap_with(vertices.data(), vertices.size());
    const u32 params_words[2] = {0, pulled.used_bindings[0].indices(224)};
    auto params_heap = heap_with(params_words, sizeof(params_words));
    auto out_heap = heap_with(nullptr, 0);
    ASSERT_TRUE(vertex_heap && params_heap && out_heap);
    std::memset(out_heap->host_pointer(), 0, 4096);
    const auto sizes_buffer = [&](std::vector<u32> sizes) {
        BackendBufferDesc desc{};
        desc.byte_width = sizes.size() * 4;
        desc.constant_buffer = true;
        return device.create_buffer(desc, sizes.data());
    };
    auto out_sizes = sizes_buffer({4096, 0});
    auto pull_sizes = sizes_buffer({224, 8, 0});
    auto out_table = device.create_descriptor_table({2, BackendDescriptorClass::Buffer});
    auto pull_table = device.create_descriptor_table({3, BackendDescriptorClass::Buffer});
    ASSERT_TRUE(out_table && pull_table && out_sizes && pull_sizes);
    ASSERT_TRUE(out_table->set_buffer(0, out_heap->buffer(), 0));
    ASSERT_TRUE(out_table->set_buffer(1, out_sizes.get(), 0));
    ASSERT_TRUE(pull_table->set_buffer(0, vertex_heap->buffer(), 0));
    ASSERT_TRUE(pull_table->set_buffer(1, params_heap->buffer(), 0));
    ASSERT_TRUE(pull_table->set_buffer(2, pull_sizes.get(), 0));

    BackendRenderPassDesc pass{};
    pass.attachmentless_width = pass.attachmentless_height = 1;
    auto render_pass = device.create_render_pass_standalone(pass);
    ASSERT_TRUE(render_pass && render_pass->valid());
    BackendDrawCall call{};
    call.pipeline = pipeline.get();
    call.topology = BackendPrimitiveTopology::PointList;
    call.vertex_count = 2;
    call.instance_count = 1;
    call.vertex_descriptor_tables[0] = out_table.get();
    call.vertex_descriptor_tables[4] = pull_table.get();
    ASSERT_TRUE(render_pass->draw(call));
    ASSERT_TRUE(render_pass->end());
    ASSERT_TRUE(device.wait_idle());

    const float* out = static_cast<const float*>(out_heap->host_pointer());
    const auto vec = [&](u32 vertex, u32 slot) {
        const float* p = out + (vertex * 8u + slot) * 4u;
        return std::array<float, 4>{p[0], p[1], p[2], p[3]};
    };
    for (u32 v = 0; v < 2; ++v) {
        SCOPED_TRACE(v);
        const float b = 100.0f * static_cast<float>(v);
        for (u32 c = 0; c < 4; ++c) {
            const float first = b + 4.0f * static_cast<float>(c);
            EXPECT_EQ(vec(v, c), (std::array<float, 4>{first, first + 1, first + 2, first + 3}))
                << "column " << c << " from location " << c;
        }
        EXPECT_EQ(vec(v, 4), (std::array<float, 4>{b + 16, b + 17, b + 18, b + 19}))
            << "Component 0 reads xy, Component 2 reads zw of one location";
        EXPECT_EQ(vec(v, 5), (std::array<float, 4>{51.0f + v, 61.0f + v, 0.0f, 0.0f}))
            << "each array element at the array's Component (y) of consecutive locations";
        EXPECT_EQ(vec(v, 6), (std::array<float, 4>{-1.0f, 7.0f + v, 0.0f, 0.0f}))
            << "an int input of a UINT format takes its bits";
        EXPECT_EQ(vec(v, 7), (std::array<float, 4>{1.0f, 1.0f, 1.0f, 1.0f}));
    }
}

TEST(SpirvVertexPull, InputsWithoutAMatchingAttributeAreRefused) {
    // VUID-VkGraphicsPipelineCreateInfo-Input-07904 / -08733: a location
    // with no attribute, or a float input from an integer format, is refused.
    constexpr auto source = R"(
#version 450
layout(location = 0) in vec4 a;
void main() { gl_Position = a; }
)";
    glsl_compiler_init();
    GlslCompileOptions gopts{};
    gopts.vulkan_semantics = true;
    std::vector<u32> spirv;
    ASSERT_TRUE(compile_glsl_to_spirv(source, ShaderStage::Vertex, gopts, spirv));
    VertexPullLayout layout;
    layout.bindings = {{0, 16, false}};
    layout.attributes = {{0, 0, 0, {VertexPacking::Components, VertexComponentKind::Uint, 4, 32}}};
    EXPECT_FALSE(apply_vertex_pull(spirv, "main", layout).valid()) << "a float input from a UINT format";
    layout.attributes = {{1, 0, 0, {VertexPacking::Components, VertexComponentKind::Float, 4, 32}}};
    EXPECT_FALSE(apply_vertex_pull(spirv, "main", layout).valid()) << "location 0 has no attribute";
    layout.attributes = {{0, 0, 0, {VertexPacking::Components, VertexComponentKind::Float, 4, 32}}};
    EXPECT_TRUE(apply_vertex_pull(spirv, "main", layout).valid());
}
