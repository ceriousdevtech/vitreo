// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_compute_fence.cpp
/// @brief D3D sync without _t inside divergent control flow reaches Metal as
///        a fence that Metal actually compiles.
///
/// HLSL GroupMemoryBarrier()/DeviceMemoryBarrier() are fences, legal in
/// divergent flow. SPIRV-Cross would emit threadgroup_barrier (a rendezvous,
/// undefined when threads diverge); spirv_to_msl emits the MSL 3.2
/// atomic_thread_fence instead. The DXBC tests check the text; this checks
/// the Metal compiler accepts it through the backend's own pipeline path.

#include <gtest/gtest.h>

#include "graphics/contracts/backend_device.hpp"
#include "graphics/metal/metal_device.hpp"
#include "graphics/shaders/dxbc_to_spirv.hpp"
#include "graphics/shaders/dxbc_to_spirv_sm4.hpp"
#include "graphics/shaders/dxbc_workgroup_progress.hpp"
#include "graphics/shaders/spirv_dispatch_base.hpp"
#include "graphics/shaders/spirv_to_msl.hpp"
#include "graphics/shaders/compile_profile.hpp"
#include "ordered_workgroup_shader.h"

#include <array>
#include <atomic>
#include <cstring>
#include <string>
#include <vector>

using namespace vitreo;
using namespace vitreo::graphics;

TEST(ComputeFence, IdenticalFunctionsCompileOnceAcrossComputePipelineObjects) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    BackendComputePipelineDesc desc{};
    desc.compute_shader_msl = R"msl(
        #include <metal_stdlib>
        using namespace metal;
        kernel void compute_cache_first(device uint* value [[buffer(0)]]) {
            value[0] = 13u;
        }
        kernel void compute_cache_second(device uint* value [[buffer(0)]]) {
            value[0] = 29u;
        }
    )msl";
    static std::atomic<u32> nonce{0};
    desc.compute_shader_msl += "\n// cache regression invocation " +
                              std::to_string(nonce.fetch_add(1));
    const auto compiled = [] {
        return compile_profile::totals().count[compile_profile::MetalLibrary].load();
    };
    const u64 before = compiled();
    std::vector<std::unique_ptr<BackendComputePipeline>> pipelines;
    for (const char* entry : {"compute_cache_first", "compute_cache_first",
                               "compute_cache_second", "compute_cache_second"}) {
        desc.compute_entry_point = entry;
        auto pipeline = device.create_compute_pipeline(desc);
        ASSERT_TRUE(pipeline && pipeline->valid()) << last_pipeline_failure();
        pipelines.push_back(std::move(pipeline));
    }
    EXPECT_EQ(compiled() - before, 2u);
    BackendBufferDesc buffer_desc{};
    buffer_desc.byte_width = sizeof(u32);
    buffer_desc.unordered_access = true;
    const u32 zero = 0;
    for (usize index = 0; index < pipelines.size(); ++index) {
        auto output = device.create_buffer(buffer_desc, &zero);
        ASSERT_TRUE(output && output->valid());
        BackendDispatchCall call{};
        call.pipeline = pipelines[index].get();
        call.group_count_x = call.group_count_y = call.group_count_z = 1;
        call.threads_per_group_x = call.threads_per_group_y = call.threads_per_group_z = 1;
        call.buffers[0] = output.get();
        ASSERT_TRUE(device.dispatch(call));
        ASSERT_TRUE(device.wait_idle());
        u32 value = 0;
        ASSERT_TRUE(output->read(0, &value, sizeof(value)));
        EXPECT_EQ(value, index < 2 ? 13u : 29u);
    }
}

TEST(ComputeFence, DivergentSyncWithoutRendezvousCompilesOnMetal) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    if (!msl_memory_fence_available()) GTEST_SKIP() << "needs MSL 3.2";

    DxbcContainer container{};
    container.shader_model_major = 5;
    container.stage = ShaderStage::Compute;
    const std::vector<u32> words = {
        0x00050050u, 0u,                          // cs_5_0, length patched
        0x0400009Bu, 2u, 1u, 1u,                  // dcl_thread_group 2,1,1
        0x0401189Cu, 0x0011E000u, 0u, 0x5555u,   // dcl_uav_typed_glc u0
        0x0304001Fu, 0x00004001u, 1u,             // if_nz l(1)
        0x010010BEu,                              //   sync_g
        0x01000015u,                              // endif
        0x0304001Fu, 0x00004001u, 1u,             // if_nz l(1)
        0x010050BEu,                              //   sync_uglobal_g
        0x01000015u,                              // endif
        0x0100003Eu,                              // ret
    };
    for (u32 word : words) {
        const auto* bytes = reinterpret_cast<const u8*>(&word);
        container.bytecode.insert(container.bytecode.end(), bytes, bytes + 4);
    }
    const u32 total = static_cast<u32>(words.size());
    std::memcpy(container.bytecode.data() + 4, &total, sizeof(total));

    const auto spirv = translate_dxbc_to_spirv(container);
    ASSERT_TRUE(spirv.valid()) << spirv.failure;
    const auto msl = compile_spirv_to_msl(
        spirv.spirv.data(), spirv.spirv.size(), ShaderStage::Compute);
    ASSERT_TRUE(msl.valid());
    const std::string text = msl.msl_text();
    EXPECT_NE(text.find("thread_scope_threadgroup"), std::string::npos) << text;
    EXPECT_NE(text.find("thread_scope_device"), std::string::npos) << text;
    EXPECT_EQ(text.find("threadgroup_barrier"), std::string::npos) << text;

    BackendComputePipelineDesc pd{};
    pd.compute_entry_point = "main0";  // SPIRV-Cross renames `main`
    pd.compute_shader_msl = text;
    auto pipeline = device.create_compute_pipeline(pd);
    ASSERT_TRUE(pipeline && pipeline->valid()) << text;
}

TEST(ComputeFence, OrderedWorkgroupsSeeEarlierWritesAndRebasedIDs) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    const auto shader = parse_dxbc(kOrderedWorkgroupShader, sizeof(kOrderedWorkgroupShader));
    ASSERT_TRUE(shader.valid());
    DxbcTranslationOptions translation_options{};
    translation_options.ordered_legacy_workgroups = true;
    const auto spirv = translate_dxbc_to_spirv(shader, translation_options);
    ASSERT_TRUE(spirv.valid()) << spirv.failure;
    ASSERT_TRUE(spirv.requires_ordered_workgroups);
    constexpr u32 base_offset = (kPushBlockBytes + kDispatchBasePaddedBytes - 1) &
                                ~(kDispatchBasePaddedBytes - 1);
    const auto rebased = apply_dispatch_base(spirv.spirv, base_offset);
    ASSERT_TRUE(rebased.valid()) << rebased.failure;
    MslCompileOptions options{};
    options.argument_buffers = false;
    const auto msl = compile_spirv_to_msl(
        rebased.words.data(), rebased.words.size(), ShaderStage::Compute, options);
    ASSERT_TRUE(msl.valid());
    BackendComputePipelineDesc pipeline_desc{};
    pipeline_desc.compute_entry_point = "main0";
    pipeline_desc.compute_shader_msl = msl.msl_text();
    auto pipeline = device.create_compute_pipeline(pipeline_desc);
    ASSERT_TRUE(pipeline && pipeline->valid());
    std::array<u32, 3> result{};
    BackendBufferDesc desc{};
    desc.byte_width = sizeof(result);
    desc.unordered_access = true;
    auto buffer = device.create_buffer(desc, result.data());
    ASSERT_TRUE(buffer && buffer->valid());
    std::array<u8, base_offset + kDispatchBasePaddedBytes> push{};
    BackendDispatchCall call{};
    call.pipeline = pipeline.get();
    call.group_count_x = 4;
    call.group_count_y = 3;
    call.group_count_z = 1;
    call.threads_per_group_x = msl.workgroup_size_x;
    call.threads_per_group_y = msl.workgroup_size_y;
    call.threads_per_group_z = msl.workgroup_size_z;
    call.buffers[BACKEND_UAV_BUFFER_BASE] = buffer.get();
    call.constants = push.data();
    call.constants_size = sizeof(push);
    call.ordered_workgroup_base_offset = base_offset;
    ASSERT_TRUE(device.dispatch(call));
    ASSERT_TRUE(device.wait_idle());
    ASSERT_TRUE(buffer->read(0, result.data(), sizeof(result)));
    // The x86 and x64 D3D11 WARP oracle preserved each group's contribution.
    // tools/oracle_probe/d3d11_ordered_workgroup_probe.expected.
    EXPECT_EQ(result, (std::array<u32, 3>{0, 78, 0xfff}));
}

TEST(ComputeFence, OrderedWorkgroupsRequireLockRelease) {
    using namespace dxbc_spirv_detail;
    auto shader = parse_dxbc(kOrderedWorkgroupShader, sizeof(kOrderedWorkgroupShader));
    ASSERT_TRUE(shader.valid());
    ASSERT_TRUE(prove_ordered_workgroup_progress(shader));
    DxbcDecoder decoder(shader.bytecode.data(), shader.bytecode.size());
    decoder.skip_tokens(2);
    while (decoder.has_tokens(1)) {
        const usize start = decoder.position();
        const u32 token = decoder.read_token();
        const u32 length = (token >> 24) & 0x7fu;
        ASSERT_GT(length, 0u);
        if ((token & 0x7ffu) == static_cast<u32>(Sm4Opcode::IMM_ATOMIC_EXCH)) {
            // An atomic add of zero has the same operand layout, but leaves
            // the lock held and would strand subsequent workgroups.
            const u32 replacement =
                (token & ~0x7ffu) | static_cast<u32>(Sm4Opcode::IMM_ATOMIC_IADD);
            std::memcpy(shader.bytecode.data() + start * sizeof(u32),
                        &replacement, sizeof(replacement));
            EXPECT_FALSE(prove_ordered_workgroup_progress(shader));
            return;
        }
        decoder.skip_tokens(length - 1);
    }
    FAIL() << "Windows shader fixture did not contain its lock release";
}
