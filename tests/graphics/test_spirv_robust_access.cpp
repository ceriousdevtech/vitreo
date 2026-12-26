// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_spirv_robust_access.cpp
/// @brief Vulkan robustBufferAccess index clamping, checked on the GPU.
///
/// The contract (Vulkan spec, "Robust Buffer Access"): an out-of-bounds access
/// through a uniform, storage or push-constant block must not touch memory
/// outside the descriptor's range; a store may land anywhere inside the range.
/// The pass clamps each index to the last element, so an out-of-range store
/// must land on that element and every byte past the range must survive.

#include <gtest/gtest.h>

#include "graphics/contracts/backend_device.hpp"
#include "graphics/metal/metal_device.hpp"
#include "graphics/shaders/glsl_to_spirv.hpp"
#include "graphics/shaders/spirv_robust_access.hpp"
#include "graphics/shaders/spirv_to_msl.hpp"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

using namespace vitreo::graphics;
using vitreo::u32;
using vitreo::usize;

namespace {

std::vector<u32> compile_compute(const char* source) {
    glsl_compiler_init();
    GlslCompileOptions options{};
    options.vulkan_semantics = true;
    std::vector<u32> spirv;
    EXPECT_TRUE(compile_glsl_to_spirv(source, ShaderStage::Compute, options, spirv));
    return spirv;
}

} // namespace

TEST(SpirvRobustAccess, RejectsAModuleThatIsNotSpirv) {
    constexpr u32 garbage[] = {1, 2, 3, 4, 5, 6};
    const auto result = apply_robust_buffer_access(garbage);
    EXPECT_FALSE(result.valid());
    EXPECT_FALSE(result.failure.empty());
}

TEST(SpirvRobustAccess, LeavesWorkgroupArraysUnchanged) {
    // Only descriptor-bound buffers and push constants are in the guarantee.
    const auto spirv = compile_compute(R"(
#version 450
layout(local_size_x = 4) in;
shared uint scratch[4];
void main() { scratch[gl_LocalInvocationID.x + 9u] = 1u; }
)");
    ASSERT_FALSE(spirv.empty());
    const auto result = apply_robust_buffer_access(spirv);
    ASSERT_TRUE(result.valid()) << result.failure;
    EXPECT_EQ(result.clamped_indices, 0u);
    EXPECT_EQ(result.words, spirv);
}

TEST(SpirvRobustAccess, OutOfRangeStoresStayInsideTheDescriptorRange) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    // values[] is a runtime array bounded by the binding's range; fixed[] has
    // a static length and is indexed through a push constant.
    const auto spirv = compile_compute(R"(
#version 450
layout(local_size_x = 8) in;
layout(std430, set = 0, binding = 0) buffer Runtime { uint head; uint values[]; } runtime;
layout(std430, set = 0, binding = 1) buffer Fixed { uint slots[4]; } slot_block;
layout(push_constant) uniform Push { uint index; } push;
void main() {
    uint i = gl_GlobalInvocationID.x;
    runtime.values[i * 2u] = 100u + i;
    if (i == 0u) slot_block.slots[push.index] = 77u;
}
)");
    ASSERT_FALSE(spirv.empty());
    const auto robust = apply_robust_buffer_access(spirv);
    ASSERT_TRUE(robust.valid()) << robust.failure;
    EXPECT_EQ(robust.clamped_indices, 2u);

    std::string entry;
    const auto shader = compile_spirv_to_msl(robust.words.data(), robust.words.size(),
                                             ShaderStage::Compute, {}, "main", &entry);
    ASSERT_TRUE(shader.valid()) << shader.failure;
    BackendComputePipelineDesc desc{};
    desc.compute_shader_msl = shader.msl_text();
    desc.compute_entry_point = entry;
    auto pipeline = device.create_compute_pipeline(desc);
    ASSERT_TRUE(pipeline && pipeline->valid()) << shader.msl_text();
    if (std::getenv("VITREO_TEST_DUMP_MSL")) std::fprintf(stderr, "%s\n", shader.msl_text());

    BackendHeapDesc memory{};
    memory.size = 4096;
    memory.cpu_visible = memory.buffers_only = true;
    auto runtime_heap = device.create_heap(memory);
    auto fixed_heap = device.create_heap(memory);
    ASSERT_TRUE(runtime_heap && runtime_heap->buffer() && fixed_heap && fixed_heap->buffer());
    constexpr u32 sentinel = 0xA5A5A5A5u;
    std::array<u32, 32> runtime_words{}, fixed_words{};
    runtime_words.fill(sentinel);
    fixed_words.fill(sentinel);
    std::memcpy(runtime_heap->host_pointer(), runtime_words.data(), sizeof(runtime_words));
    std::memcpy(fixed_heap->host_pointer(), fixed_words.data(), sizeof(fixed_words));

    // The runtime binding's range is head + 4 values = 20 bytes; the Metal
    // buffer behind it is far larger, as a VkBuffer's allocation is.
    std::array<u32, 32> sizes{};
    BackendDispatchCall call{};
    call.pipeline = pipeline.get();
    call.group_count_x = call.group_count_y = call.group_count_z = 1;
    call.threads_per_group_x = 8;  // local_size_x
    for (const auto& binding : shader.bindings) {
        ASSERT_LT(binding.mtl_index, sizes.size());
        const bool is_runtime = binding.binding == 0;
        call.buffers[binding.mtl_index] = is_runtime ? runtime_heap->buffer() : fixed_heap->buffer();
        sizes[binding.mtl_index] = is_runtime ? 20u : 16u;
    }
    // The table the Vulkan frontend binds: one byte range per Metal index.
    BackendBufferDesc size_desc{};
    size_desc.byte_width = sizeof(sizes);
    size_desc.constant_buffer = true;
    auto size_table = device.create_buffer(size_desc, sizes.data());
    ASSERT_TRUE(size_table && size_table->valid());
    call.buffers[MslCompileOptions::default_buffer_size_buffer_index] = size_table.get();
    const u32 push_index = 9;  // fixed[] has four elements.
    call.constants = &push_index;
    call.constants_size = sizeof(push_index);
    ASSERT_TRUE(device.dispatch(call));
    ASSERT_TRUE(device.wait_idle());
    std::memcpy(runtime_words.data(), runtime_heap->host_pointer(), sizeof(runtime_words));
    std::memcpy(fixed_words.data(), fixed_heap->host_pointer(), sizeof(fixed_words));

    // values[0] and values[2] are in range; values[4..14] clamp to values[3].
    EXPECT_EQ(runtime_words[0], sentinel);  // head is never written.
    EXPECT_EQ(runtime_words[1], 100u);
    EXPECT_EQ(runtime_words[2], sentinel);
    EXPECT_EQ(runtime_words[3], 101u);
    EXPECT_GE(runtime_words[4], 102u);
    EXPECT_LE(runtime_words[4], 107u);
    for (usize i = 5; i < runtime_words.size(); ++i) EXPECT_EQ(runtime_words[i], sentinel) << "word " << i;

    EXPECT_EQ(fixed_words[3], 77u);
    for (usize i = 0; i < fixed_words.size(); ++i) {
        if (i != 3) EXPECT_EQ(fixed_words[i], sentinel) << "word " << i;
    }
}
