// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_indirect_args.cpp
/// @brief GPU-sourced draw and dispatch arguments, end to end on real Metal.
///
/// The whole point of an indirect call is that the CPU never learns the counts:
/// the GPU wrote them and the GPU consumes them. A test that only checks "the
/// call returned true" cannot tell a working implementation from one that
/// quietly used the CPU-side counts it was handed.
///
/// So every test here sets the CPU-side counts to values that DISAGREE with the
/// argument buffer, and asserts the result matches the buffer. If the
/// implementation ever falls back to the struct fields, these fail.

#include <gtest/gtest.h>

#include "graphics/common/frame_profile.hpp"
#include "graphics/common/gpu_busy.hpp"
#include "graphics/contracts/backend_device.hpp"
#include "graphics/metal/metal_device.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <span>
#include <utility>
#include <vector>

using namespace vitreo::graphics;

namespace {

/// D3D12_DISPATCH_ARGUMENTS / MTLDispatchThreadgroupsIndirectArguments.
struct DispatchArgs {
    std::uint32_t x, y, z;
};

/// D3D12_DRAW_ARGUMENTS / MTLDrawPrimitivesIndirectArguments.
struct DrawArgs {
    std::uint32_t vertex_count;
    std::uint32_t instance_count;
    std::uint32_t start_vertex;
    std::uint32_t start_instance;
};

[[nodiscard]] std::unique_ptr<BackendBuffer> make_args_buffer(
    GraphicsBackendDevice& device, const void* data, std::size_t size) {
    BackendBufferDesc desc{};
    desc.byte_width = size;
    // An indirect-argument buffer is written by the GPU in real use, which in
    // D3D means a UAV. Nothing here depends on that: Metal reads the argument
    // block off any buffer.
    desc.unordered_access = true;
    return device.create_buffer(desc, data);
}

} // namespace

// The dispatch writes one texel per thread at thread_position_in_grid, with one
// thread per threadgroup, so the written region is exactly the threadgroup
// count. The CPU-side counts say 4x4; the buffer says 2x1. A 2x1 written region
// proves the buffer won.
TEST(IndirectArgs, DispatchTakesItsGroupCountFromTheBufferNotTheCall) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";

    BackendTexture2DDesc td{};
    td.width = td.height = 4;
    td.mip_levels = td.array_size = 1;
    td.pixel_format = PixelFormat::RGBA8Unorm;
    td.unordered_access = true;
    td.render_target = true; // so the untouched texels have a known value
    auto texture = device.create_texture_2d(td, nullptr, 0);
    ASSERT_NE(texture, nullptr);
    ASSERT_TRUE(texture->valid());
    ASSERT_TRUE(texture->clear_render_target({0.0f, 0.0f, 0.0f, 1.0f}));

    BackendComputePipelineDesc pd{};
    pd.compute_entry_point = "main0";
    pd.compute_shader_msl = R"(
        #include <metal_stdlib>
        using namespace metal;
        kernel void main0(
            texture2d<float, access::write> u0 [[texture(8)]],
            uint3 id [[thread_position_in_grid]]) {
            if (id.x < u0.get_width() && id.y < u0.get_height()) {
                u0.write(float4(1.0, 0.0, 0.0, 1.0), id.xy);
            }
        }
    )";
    auto pipeline = device.create_compute_pipeline(pd);
    ASSERT_NE(pipeline, nullptr);
    ASSERT_TRUE(pipeline->valid());

    const DispatchArgs args{2, 1, 1};
    auto args_buffer = make_args_buffer(device, &args, sizeof(args));
    ASSERT_NE(args_buffer, nullptr);
    ASSERT_TRUE(args_buffer->valid());

    BackendDispatchCall call{};
    call.pipeline = pipeline.get();
    // Deliberately wrong. If these are used, the whole 4x4 texture turns red.
    call.group_count_x = 4;
    call.group_count_y = 4;
    call.group_count_z = 1;
    call.threads_per_group_x = 1;
    call.threads_per_group_y = 1;
    call.threads_per_group_z = 1;
    call.textures[8] = texture.get();
    call.indirect.buffer = args_buffer.get();
    call.indirect.offset = 0;
    ASSERT_TRUE(device.dispatch(call));

    std::vector<std::uint8_t> pixels(4u * 4u * 4u, 0);
    ASSERT_TRUE(texture->readback(0, pixels.data(), 16));
    for (unsigned y = 0; y < 4; ++y) {
        for (unsigned x = 0; x < 4; ++x) {
            const std::size_t i = (y * 4u + x) * 4u;
            const bool written = x < 2 && y < 1;
            EXPECT_EQ(pixels[i], written ? 255u : 0u)
                << "texel (" << x << "," << y << ") red channel";
        }
    }
}

// Same shape for the graphics pipeline: the buffer says draw zero vertices, the
// call struct says three. A target still holding its clear colour proves the
// vertex count came from the buffer.
TEST(IndirectArgs, DrawTakesItsVertexCountFromTheBufferNotTheCall) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";

    BackendPipelineDesc pdesc{};
    pdesc.vertex_shader_msl = R"(
        #include <metal_stdlib>
        using namespace metal;
        struct main0_in { float2 position [[attribute(0)]]; };
        struct main0_out { float4 position [[position]]; };
        vertex main0_out main0(main0_in in [[stage_in]]) {
            main0_out out = {};
            out.position = float4(in.position, 0.0, 1.0);
            return out;
        }
    )";
    pdesc.fragment_shader_msl = R"(
        #include <metal_stdlib>
        using namespace metal;
        fragment float4 main0() { return float4(0.0, 1.0, 0.0, 1.0); }
    )";
    pdesc.vertex_entry_point = "main0";
    pdesc.fragment_entry_point = "main0";
    pdesc.vertex_attributes = {{0, 0, BackendVertexFormat::Float2, 0}};
    pdesc.vertex_stride = pdesc.vertex_buffer_strides[0] = 8;
    pdesc.color_format = PixelFormat::BGRA8Unorm;
    pdesc.cache_key = 0x494e4449524543ull;
    auto pipeline = device.create_pipeline(pdesc);
    ASSERT_NE(pipeline, nullptr);
    ASSERT_TRUE(pipeline->valid());

    // A full-target triangle: three vertices covering the whole 4x4 target.
    const float positions[]{-1, -1, 3, -1, -1, 3};
    BackendBufferDesc vb{};
    vb.byte_width = sizeof(positions);
    vb.vertex_buffer = true;
    auto vertices = device.create_buffer(vb, positions);
    ASSERT_NE(vertices, nullptr);

    // Green everywhere when the buffer asks for the triangle, red everywhere
    // when it asks for nothing -- whatever the call struct says. The last case
    // is the one the D3D11 frontend produces: its Draw*Indirect passes ZERO
    // counts, and the backend used to reject that as a bad draw, silently
    // dropping every indirect draw.
    const std::pair<std::uint32_t, std::uint32_t> cases[] = {
        {3u, 3u}, {0u, 3u}, {3u, 0u}};
    for (const auto& [buffer_vertex_count, call_vertex_count] : cases) {
        BackendTexture2DDesc td{};
        td.width = td.height = 4;
        td.mip_levels = td.array_size = 1;
        td.pixel_format = PixelFormat::BGRA8Unorm;
        td.render_target = true;
        auto target = device.create_texture_2d(td, nullptr, 0);
        ASSERT_NE(target, nullptr);

        const DrawArgs args{buffer_vertex_count, 1, 0, 0};
        auto args_buffer = make_args_buffer(device, &args, sizeof(args));
        ASSERT_NE(args_buffer, nullptr);

        // Clear to red first, then preserve: a target still red after the pass
        // is a target the draw never touched.
        ASSERT_TRUE(target->clear_render_target({1.0f, 0.0f, 0.0f, 1.0f}));
        BackendRenderPassDesc pass_desc{};
        pass_desc.color_targets[0] = target.get();
        pass_desc.color_formats[0] = PixelFormat::BGRA8Unorm;
        pass_desc.preserve_color_contents = true;
        auto pass = device.create_render_pass_standalone(pass_desc);
        ASSERT_NE(pass, nullptr);

        BackendDrawCall call{};
        call.pipeline = pipeline.get();
        call.topology = BackendPrimitiveTopology::TriangleList;
        call.vertex_count = call_vertex_count;  // ignored: the buffer decides
        call.instance_count = call_vertex_count == 0 ? 0u : 1u;
        call.vertex_buffer = vertices.get();
        call.vertex_buffers[0] = vertices.get();
        call.viewport = {0, 0, 4, 4, 0, 1};
        call.indirect.buffer = args_buffer.get();
        call.indirect.offset = 0;
        ASSERT_TRUE(pass->draw(call));
        ASSERT_TRUE(pass->end());

        std::array<std::uint8_t, 64> pixels{};
        ASSERT_TRUE(target->readback(0, pixels.data(), 16));
        const bool drew = buffer_vertex_count != 0;
        for (std::size_t p = 0; p < 16; ++p) {
            // BGRA8: [0]=B, [1]=G, [2]=R.
            EXPECT_EQ(pixels[p * 4 + 1], drew ? 255u : 0u)
                << "pixel " << p << " green, buffer count "
                << buffer_vertex_count;
            EXPECT_EQ(pixels[p * 4 + 2], drew ? 0u : 255u)
                << "pixel " << p << " red, buffer count "
                << buffer_vertex_count;
        }
    }
}

// Learn (DrawIndexedInstancedIndirect / DispatchIndirect): the offset is
// DWORD-aligned. Metal requires the same. A misaligned offset is a caller
// error, and the correct response is to refuse the call -- not to round the
// offset, which would silently execute a different argument block.
TEST(IndirectArgs, MisalignedArgumentOffsetIsRefusedRatherThanRounded) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";

    BackendComputePipelineDesc pd{};
    pd.compute_entry_point = "main0";
    pd.compute_shader_msl = R"(
        #include <metal_stdlib>
        using namespace metal;
        kernel void main0(device uint* out [[buffer(14)]],
                          uint3 id [[thread_position_in_grid]]) {
            out[0] = 1;
        }
    )";
    auto pipeline = device.create_compute_pipeline(pd);
    ASSERT_NE(pipeline, nullptr);
    ASSERT_TRUE(pipeline->valid());

    const std::array<DispatchArgs, 2> args{DispatchArgs{1, 1, 1},
                                           DispatchArgs{1, 1, 1}};
    auto args_buffer = make_args_buffer(device, args.data(), sizeof(args));
    ASSERT_NE(args_buffer, nullptr);

    BackendDispatchCall call{};
    call.pipeline = pipeline.get();
    call.threads_per_group_x = 1;
    call.threads_per_group_y = 1;
    call.threads_per_group_z = 1;
    call.indirect.buffer = args_buffer.get();

    call.indirect.offset = 12; // the second block: aligned, in range
    EXPECT_TRUE(device.dispatch(call));

    call.indirect.offset = 2; // not DWORD aligned
    EXPECT_FALSE(device.dispatch(call));
}

// A direct dispatch still rejects a zero group count, but an indirect one must
// not: zero is a value the GPU is entitled to have written, and Metal treats it
// as a dispatch of no threadgroups. Rejecting it would turn a legal
// "nothing to do this frame" into a dropped call.
TEST(IndirectArgs, ZeroGroupCountIsRejectedOnlyForADirectDispatch) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";

    BackendComputePipelineDesc pd{};
    pd.compute_entry_point = "main0";
    pd.compute_shader_msl = R"(
        #include <metal_stdlib>
        using namespace metal;
        kernel void main0(device uint* out [[buffer(14)]],
                          uint3 id [[thread_position_in_grid]]) {
            out[0] = 1;
        }
    )";
    auto pipeline = device.create_compute_pipeline(pd);
    ASSERT_NE(pipeline, nullptr);

    BackendDispatchCall call{};
    call.pipeline = pipeline.get();
    call.group_count_x = 0;
    call.group_count_y = 0;
    call.group_count_z = 0;
    call.threads_per_group_x = 1;
    call.threads_per_group_y = 1;
    call.threads_per_group_z = 1;
    EXPECT_FALSE(device.dispatch(call)) << "direct dispatch of zero groups";

    const DispatchArgs args{0, 0, 0};
    auto args_buffer = make_args_buffer(device, &args, sizeof(args));
    ASSERT_NE(args_buffer, nullptr);
    call.indirect.buffer = args_buffer.get();
    call.indirect.offset = 0;
    EXPECT_TRUE(device.dispatch(call))
        << "indirect dispatch whose buffer happens to hold zero";
}

// D3D11's pixel stage can write through unordered-access views bound by
// OMSetRenderTargetsAndUnorderedAccessViews. Those bindings were recorded by the
// frontend and then dropped: BackendDrawCall had no u# arrays at all, so the
// draw reached Metal with the UAV missing and the shader's writes went nowhere.
//
// This is the backend half: prove a fragment shader's write through a u# texture
// lands in memory, at the slot it was bound to. The slot is deliberately not 0 --
// an implementation that ignored the index would still pass at slot 0.
TEST(FragmentUnorderedAccess, PixelShaderWriteThroughUavSlotReachesMemory) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";

    constexpr unsigned UAV_SLOT = 3;
    // The MSL index the backend binds a u# texture at, which is what the shader
    // must declare. Taken from the contract, never spelled as a literal.
    const unsigned uav_texture_index = BACKEND_UAV_TEXTURE_BASE + UAV_SLOT;

    BackendPipelineDesc pdesc{};
    pdesc.vertex_shader_msl = R"(
        #include <metal_stdlib>
        using namespace metal;
        struct main0_in { float2 position [[attribute(0)]]; };
        struct main0_out { float4 position [[position]]; };
        vertex main0_out main0(main0_in in [[stage_in]]) {
            main0_out out = {};
            out.position = float4(in.position, 0.0, 1.0);
            return out;
        }
    )";
    pdesc.fragment_shader_msl =
        std::string(R"(
        #include <metal_stdlib>
        using namespace metal;
        fragment float4 main0(
            float4 pos [[position]],
            texture2d<float, access::write> u [[texture()") +
        std::to_string(uav_texture_index) + R"()]]) {
            u.write(float4(1.0, 0.0, 0.0, 1.0), uint2(pos.xy));
            return float4(0.0, 0.0, 1.0, 1.0);
        }
    )";
    pdesc.vertex_entry_point = "main0";
    pdesc.fragment_entry_point = "main0";
    pdesc.vertex_attributes = {{0, 0, BackendVertexFormat::Float2, 0}};
    pdesc.vertex_stride = pdesc.vertex_buffer_strides[0] = 8;
    pdesc.color_format = PixelFormat::BGRA8Unorm;
    pdesc.cache_key = 0x5541565f50530001ull;
    auto pipeline = device.create_pipeline(pdesc);
    ASSERT_NE(pipeline, nullptr);
    ASSERT_TRUE(pipeline->valid()) << pdesc.fragment_shader_msl;

    const float positions[]{-1, -1, 3, -1, -1, 3};
    BackendBufferDesc vb{};
    vb.byte_width = sizeof(positions);
    vb.vertex_buffer = true;
    auto vertices = device.create_buffer(vb, positions);
    ASSERT_NE(vertices, nullptr);

    BackendTexture2DDesc td{};
    td.width = td.height = 4;
    td.mip_levels = td.array_size = 1;
    td.pixel_format = PixelFormat::BGRA8Unorm;
    td.render_target = true;
    auto target = device.create_texture_2d(td, nullptr, 0);
    ASSERT_NE(target, nullptr);

    BackendTexture2DDesc ud{};
    ud.width = ud.height = 4;
    ud.mip_levels = ud.array_size = 1;
    ud.pixel_format = PixelFormat::RGBA8Unorm;
    ud.unordered_access = true;
    ud.render_target = true;  // so the untouched state is known
    auto uav = device.create_texture_2d(ud, nullptr, 0);
    ASSERT_NE(uav, nullptr);
    ASSERT_TRUE(uav->clear_render_target({0.0f, 0.0f, 0.0f, 1.0f}));

    BackendRenderPassDesc pass_desc{};
    pass_desc.color_targets[0] = target.get();
    pass_desc.color_formats[0] = PixelFormat::BGRA8Unorm;
    auto pass = device.create_render_pass_standalone(pass_desc);
    ASSERT_NE(pass, nullptr);

    BackendDrawCall call{};
    call.pipeline = pipeline.get();
    call.topology = BackendPrimitiveTopology::TriangleList;
    call.vertex_count = 3;
    call.vertex_buffer = vertices.get();
    call.vertex_buffers[0] = vertices.get();
    call.viewport = {0, 0, 4, 4, 0, 1};
    call.fragment_uav_textures[UAV_SLOT] = uav.get();
    call.fragment_uav_texture_views[UAV_SLOT].dimension =
        BackendTextureViewDimension::Texture2D;
    call.fragment_uav_texture_views[UAV_SLOT].mip_levels = 1;
    call.fragment_uav_texture_views[UAV_SLOT].array_size = 1;
    ASSERT_TRUE(pass->draw(call));
    ASSERT_TRUE(pass->end());

    std::vector<std::uint8_t> pixels(4u * 4u * 4u, 0);
    ASSERT_TRUE(uav->readback(0, pixels.data(), 16));
    for (std::size_t i = 0; i < pixels.size(); i += 4) {
        EXPECT_EQ(pixels[i], 255u)
            << "texel " << (i / 4) << " red channel: the fragment shader's UAV "
            << "write did not reach memory";
    }
}

// A nonzero offset in a large argument allocation, with independent records
// at a padded stride. The third record is consumed by the run's fast suffix.
TEST(IndirectArgs, IndexedClampScansOnlyIssuedRecords) {
    namespace fp = frame_profile;
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    if (!device.supports_relocated_capture()) GTEST_SKIP() << "no relocation";

    using Words = std::array<std::uint32_t, 5>;
    constexpr std::uint32_t kRecordBytes = sizeof(Words);
    const char* bench = std::getenv("VITREO_METAL_CLAMP_BENCH");
    const int frames = bench ? std::clamp(std::atoi(bench), 1, 64) : 0;
    const char* scattered_env = std::getenv("VITREO_METAL_CLAMP_SCATTER");
    const auto scattered = frames && scattered_env
        ? static_cast<std::size_t>(std::clamp(std::atoi(scattered_env), 1500, 3000)) : 0u;
    const std::size_t bytes = (frames ? 64u : 8u) * 1024u * 1024u;
    auto args = make_args_buffer(device, nullptr, bytes);
    ASSERT_TRUE(args && args->valid());

    BackendBufferDesc ib_desc{};
    ib_desc.byte_width = 12;
    ib_desc.index_buffer = true;
    constexpr std::uint16_t indices[]{0, 0, 0, 1, 2, 3};
    auto index = device.create_buffer(ib_desc, indices);
    ASSERT_TRUE(index && index->valid());

    BackendPipelineDesc pd{};
    pd.vertex_shader_msl = R"(
        #include <metal_stdlib>
        using namespace metal;
        struct Out { float4 position [[position]]; uint column [[flat]]; };
        vertex Out main0(uint vid [[vertex_id]], uint instance [[instance_id]]) {
            const float2 p[] = {float2(-1,-1), float2(3,-1), float2(-1,3)};
            return {vid < 3 ? float4(p[vid], 0, 1) : float4(0), instance};
        }
    )";
    pd.fragment_shader_msl = R"(
        #include <metal_stdlib>
        using namespace metal;
        struct In { float4 position [[position]]; uint column [[flat]]; };
        fragment float4 main0(In in [[stage_in]]) {
            if (uint(in.position.x) != in.column) discard_fragment();
            return float4(0, 1, 0, 1);
        }
    )";
    pd.vertex_entry_point = pd.fragment_entry_point = "main0";
    pd.color_format = PixelFormat::BGRA8Unorm;
    auto pipeline = device.create_pipeline(pd);
    ASSERT_TRUE(pipeline && pipeline->valid());

    BackendTexture2DDesc td{};
    td.width = td.height = 4;
    td.pixel_format = PixelFormat::BGRA8Unorm;
    td.render_target = true;
    auto target = device.create_texture_2d(td, nullptr, 0);
    ASSERT_TRUE(target && target->valid());
    BackendRenderPassDesc pass_desc{};
    pass_desc.color_targets[0] = target.get();
    pass_desc.color_formats[0] = PixelFormat::BGRA8Unorm;
    pass_desc.preserve_color_contents = true;

    BackendDrawCall draw{};
    draw.pipeline = pipeline.get();
    draw.index_buffer = index.get();
    draw.topology = BackendPrimitiveTopology::TriangleList;
    draw.viewport = {0, 0, 4, 4, 0, 1};
    draw.indirect.buffer = args.get();
    constexpr std::uint32_t kRun = 3;
    constexpr Words kFirst{3, 1, 3, UINT32_MAX, 0};
    constexpr Words kReject{3, 1, UINT32_MAX, UINT32_MAX, 1};
    constexpr Words kLast{3, 1, 3, UINT32_MAX, 2};
    constexpr Words kAdjacent{3, 1, 3, UINT32_MAX, 3};
    const auto append = [&](BackendCommandList& list, std::size_t offset,
                            std::uint32_t stride, std::uint32_t count) {
        const auto first = list.operation_count();
        ASSERT_TRUE(list.begin_relocated_capture());
        auto pass = device.create_render_pass_standalone(pass_desc);
        ASSERT_TRUE(pass && pass->valid());
        draw.indirect.offset = offset;
        ASSERT_TRUE(pass->draw(draw));
        ASSERT_TRUE(pass->end());
        ASSERT_EQ(list.relocated_capture_failure(), nullptr);
        ASSERT_TRUE(list.end_capture());
        for (std::uint32_t i = 1; i < count; ++i) {
            ASSERT_TRUE(list.extend_relocated_indirect_draw(first, list.operation_count(), stride));
        }
    };
    const auto emit = [&](std::size_t offset, std::uint32_t stride, std::uint32_t count) {
        auto list = device.create_command_list();
        ASSERT_TRUE(list);
        append(*list, offset, stride, count);
        ASSERT_TRUE(list->close());
        ASSERT_TRUE(device.splice_command_list(list.get(), 0, list->operation_count()));
    };
    const auto emit_scattered = [&](std::span<const std::size_t> offsets) {
        auto list = device.create_command_list();
        ASSERT_TRUE(list && list->begin_relocated_capture());
        auto pass = device.create_render_pass_standalone(pass_desc);
        ASSERT_TRUE(pass && pass->valid());
        for (const auto at : offsets) {
            draw.indirect.offset = at;
            ASSERT_TRUE(pass->draw(draw));
        }
        ASSERT_TRUE(pass->end());
        ASSERT_EQ(list->relocated_capture_failure(), nullptr);
        ASSERT_TRUE(list->end_capture());
        ASSERT_TRUE(list->close());
        ASSERT_TRUE(device.splice_command_list(list.get(), 0, list->operation_count()));
    };
    const auto read = [&](std::uint32_t columns) {
        std::array<std::uint8_t, 64> pixels{};
        ASSERT_TRUE(target->readback(0, pixels.data(), 16));
        for (std::size_t p = 0; p < 16; ++p) {
            EXPECT_EQ(pixels[p * 4u + 0u], 0u) << p;
            EXPECT_EQ(pixels[p * 4u + 1u], (columns & (1u << (p % 4u))) ? 255u : 0u) << p;
            EXPECT_EQ(pixels[p * 4u + 2u], 0u) << p;
            EXPECT_EQ(pixels[p * 4u + 3u], 255u) << p;
        }
    };
    const auto seed = [&](std::uint32_t stride) {
        std::vector<std::uint8_t> block(3u * stride + kRecordBytes);
        const std::array<Words, 4> records{kFirst, kReject, kLast, kAdjacent};
        for (std::uint32_t i = 0; i < records.size(); ++i) {
            std::memcpy(block.data() + i * stride, records[i].data(), kRecordBytes);
        }
        return make_args_buffer(device, block.data(), block.size());
    };
    const auto metric = [](const fp::Snapshot& measured, fp::Counter counter) {
        return measured.counters[static_cast<vitreo::usize>(counter)];
    };

    struct RestoreProfiling {
        const bool profile{fp::enabled()};
        const bool busy{gpu_busy_wanted()};
        ~RestoreProfiling() {
            set_gpu_busy_wanted(busy);
            fp::set_enabled_for_testing(profile);
        }
    } restore;
    fp::set_enabled_for_testing(true);
    set_gpu_busy_wanted(true);
    if (!frames) {
        for (std::uint32_t stride : {kRecordBytes, 32u, 256u}) {
            SCOPED_TRACE(stride);
            const auto offset = bytes - 3u * stride - kRecordBytes;
            auto staging = seed(stride);
            ASSERT_TRUE(staging);
            ASSERT_TRUE(target->clear_render_target({0, 0, 0, 1}));
            ASSERT_TRUE(device.copy_buffer_region(args.get(), offset, staging.get(), 0,
                                                  3u * stride + kRecordBytes));
            ASSERT_TRUE(device.wait_idle());
            (void)fp::take();
            emit(offset, stride, kRun);
            ASSERT_TRUE(device.wait_idle());
            const auto measured = fp::take();
            EXPECT_EQ(metric(measured, fp::Counter::IndexClampDispatches), 1u);
            EXPECT_EQ(metric(measured, fp::Counter::IndexClampRecords), kRun);
            EXPECT_GE(metric(measured, fp::Counter::IndexClampBackingBytes), bytes);
            EXPECT_EQ(metric(measured, fp::Counter::IndexClampIssuedBytes), kRecordBytes * kRun);
            EXPECT_EQ(metric(measured, fp::Counter::IndexClampCacheHits), kRun);
            read(0b0101);
            Words untouched{};
            ASSERT_TRUE(args->read(offset + stride, untouched.data(), kRecordBytes));
            EXPECT_EQ(untouched, kReject);
            ASSERT_TRUE(args->read(offset + 3u * stride, untouched.data(), kRecordBytes));
            EXPECT_EQ(untouched, kAdjacent);

            // GPU writes into the formerly rejected record at the same offset.
            // Replaying it must use the new complete five-word payload.
            const Words replacement{3, 1, 3, UINT32_MAX, 1};
            auto update = make_args_buffer(device, replacement.data(), kRecordBytes);
            ASSERT_TRUE(update);
            ASSERT_TRUE(device.copy_buffer_region(args.get(), offset + stride, update.get(), 0,
                                                  kRecordBytes));
            (void)fp::take();
            emit(offset + stride, stride, 1u);
            ASSERT_TRUE(device.wait_idle());
            EXPECT_EQ(metric(fp::take(), fp::Counter::IndexClampRecords), 1u);
            read(0b0111);
        }

        // Gather different DWORD phases in draw order, including a repeated
        // offset. Updating one record on the GPU invalidates the old shadow.
        constexpr std::array<std::size_t, 13> mixed_offsets{
            64, 640, 136, 284, 408, 852, 184, 336, 524, 900, 700, 104, 640};
        // Keep the records independent even though their offsets are not a
        // progression, and put an unissued draw after the highest offset.
        constexpr std::size_t kCanaryOffset = 960;
        std::array<std::uint8_t, kCanaryOffset + kRecordBytes> mixed_args{};
        for (const auto offset : mixed_offsets) {
            const auto& record = offset == mixed_offsets.front() ? kFirst
                : offset == mixed_offsets[mixed_offsets.size() - 2u] ? kLast : kReject;
            std::memcpy(mixed_args.data() + offset, record.data(), kRecordBytes);
        }
        std::memcpy(mixed_args.data() + kCanaryOffset, kAdjacent.data(), kRecordBytes);
        auto mixed_stage = make_args_buffer(device, mixed_args.data(), mixed_args.size());
        ASSERT_TRUE(mixed_stage);
        ASSERT_TRUE(target->clear_render_target({0, 0, 0, 1}));
        ASSERT_TRUE(device.copy_buffer_region(args.get(), 0, mixed_stage.get(), 0, mixed_args.size()));
        ASSERT_TRUE(device.wait_idle());
        (void)fp::take();
        emit_scattered(mixed_offsets);
        ASSERT_TRUE(device.wait_idle());
        const auto gather = fp::take();
        EXPECT_EQ(metric(gather, fp::Counter::IndexClampDispatches), 1u);
        EXPECT_EQ(metric(gather, fp::Counter::IndexClampRecords), mixed_offsets.size() - 1u);
        EXPECT_EQ(metric(gather, fp::Counter::IndexClampCacheHits), mixed_offsets.size());
        read(0b0101);
        Words canary{};
        ASSERT_TRUE(args->read(kCanaryOffset, canary.data(), kRecordBytes));
        EXPECT_EQ(canary, kAdjacent);
        const Words new_draw{3, 1, 3, UINT32_MAX, 1};
        auto new_stage = make_args_buffer(device, new_draw.data(), kRecordBytes);
        ASSERT_TRUE(new_stage);
        ASSERT_TRUE(device.copy_buffer_region(args.get(), mixed_offsets[1], new_stage.get(), 0,
                                              kRecordBytes));
        emit_scattered(mixed_offsets);
        ASSERT_TRUE(device.wait_idle());
        EXPECT_EQ(metric(fp::take(), fp::Counter::IndexClampRecords), mixed_offsets.size() - 1u);
        read(0b0111);

        // D3D11 and D3D12 begin and end a pass around every draw and rely on
        // the encoder continuing it. The shadows of every draw the continued
        // encoder holds are built before it opens: one render encoder, not a
        // close-clamp-reopen per draw. Alternate index buffers so each draw
        // is its own clamp run.
        {
            auto index_b = device.create_buffer(ib_desc, indices);
            ASSERT_TRUE(index_b && index_b->valid());
            constexpr std::uint32_t kPassDraws = 24u;
            std::vector<std::size_t> pass_offsets;
            std::vector<std::uint8_t> pass_args(kPassDraws * 32u);
            for (std::uint32_t i = 0; i < kPassDraws; ++i) {
                const std::size_t at = static_cast<std::size_t>(i) * 32u;
                const Words& record = i == 0 ? kFirst : i + 1 == kPassDraws ? kLast : kReject;
                std::memcpy(pass_args.data() + at, record.data(), kRecordBytes);
                pass_offsets.push_back(at);
            }
            auto pass_stage = make_args_buffer(device, pass_args.data(), pass_args.size());
            ASSERT_TRUE(pass_stage);
            ASSERT_TRUE(target->clear_render_target({0, 0, 0, 1}));
            ASSERT_TRUE(device.copy_buffer_region(args.get(), 0, pass_stage.get(), 0,
                                                  pass_args.size()));
            ASSERT_TRUE(device.wait_idle());
            (void)fp::take();
            // One occlusion counter across the passes, as inside a query:
            // the recorder does not fold passes counting into one, so every
            // BeginPass reaches the encoder, which continues them.
            auto occlusion = device.create_occlusion_counter();
            ASSERT_TRUE(occlusion);
            pass_desc.occlusion_counter = occlusion.get();
            auto list = device.create_command_list();
            ASSERT_TRUE(list && list->begin_relocated_capture());
            for (std::uint32_t i = 0; i < kPassDraws; ++i) {
                auto pass = device.create_render_pass_standalone(pass_desc);
                ASSERT_TRUE(pass && pass->valid());
                draw.index_buffer = (i % 2u) != 0 ? index_b.get() : index.get();
                draw.indirect.offset = pass_offsets[i];
                ASSERT_TRUE(pass->draw(draw));
                ASSERT_TRUE(pass->end());
            }
            draw.index_buffer = index.get();
            pass_desc.occlusion_counter = nullptr;
            ASSERT_EQ(list->relocated_capture_failure(), nullptr);
            ASSERT_TRUE(list->end_capture());
            ASSERT_TRUE(list->close());
            ASSERT_TRUE(device.splice_command_list(list.get(), 0, list->operation_count()));
            ASSERT_TRUE(device.wait_idle());
            const auto per_draw = fp::take();
            EXPECT_EQ(metric(per_draw, fp::Counter::IndexClampRecords), kPassDraws);
            EXPECT_EQ(metric(per_draw, fp::Counter::IndexClampCacheHits), kPassDraws);
            // Each pass reaches the encoder as its own BeginPass (the shape
            // under test) and continues the first one's encoder.
            EXPECT_EQ(metric(per_draw, fp::Counter::PassesBegun), kPassDraws);
            EXPECT_EQ(metric(per_draw, fp::Counter::PassesMerged), kPassDraws - 1u);
            EXPECT_EQ(metric(per_draw, fp::Counter::RenderEncoders), 1u);
            read(0b0101);

            // The same passes recorded straight to the queue, as the D3D12
            // replay does: consecutive draws travel as delta-recorded
            // DrawRuns, whose records the preclamp decodes too.
            ASSERT_TRUE(target->clear_render_target({0, 0, 0, 1}));
            ASSERT_TRUE(device.wait_idle());
            (void)fp::take();
            pass_desc.occlusion_counter = occlusion.get();
            for (std::uint32_t i = 0; i < kPassDraws; ++i) {
                auto pass = device.create_render_pass_standalone(pass_desc);
                ASSERT_TRUE(pass && pass->valid());
                draw.index_buffer = (i % 2u) != 0 ? index_b.get() : index.get();
                draw.indirect.offset = pass_offsets[i];
                ASSERT_TRUE(pass->draw(draw));
                ASSERT_TRUE(pass->end());
            }
            draw.index_buffer = index.get();
            pass_desc.occlusion_counter = nullptr;
            ASSERT_TRUE(device.wait_idle());
            const auto immediate = fp::take();
            EXPECT_EQ(metric(immediate, fp::Counter::PassesBegun), kPassDraws);
            EXPECT_EQ(metric(immediate, fp::Counter::IndexClampRecords), kPassDraws);
            EXPECT_EQ(metric(immediate, fp::Counter::IndexClampCacheHits), kPassDraws);
            EXPECT_EQ(metric(immediate, fp::Counter::RenderEncoders), 1u);
            read(0b0101);

            // Many draws in one pass recorded straight to the queue: they
            // travel as DrawRuns inside one BeginPass. The preclamp at the
            // BeginPass decodes them all.
            ASSERT_TRUE(target->clear_render_target({0, 0, 0, 1}));
            ASSERT_TRUE(device.wait_idle());
            (void)fp::take();
            {
                auto pass = device.create_render_pass_standalone(pass_desc);
                ASSERT_TRUE(pass && pass->valid());
                for (std::uint32_t i = 0; i < kPassDraws; ++i) {
                    draw.index_buffer = (i % 2u) != 0 ? index_b.get() : index.get();
                    draw.indirect.offset = pass_offsets[i];
                    ASSERT_TRUE(pass->draw(draw));
                }
                ASSERT_TRUE(pass->end());
            }
            draw.index_buffer = index.get();
            ASSERT_TRUE(device.wait_idle());
            const auto one_pass = fp::take();
            EXPECT_EQ(metric(one_pass, fp::Counter::IndexClampRecords), kPassDraws);
            EXPECT_EQ(metric(one_pass, fp::Counter::IndexClampCacheHits), kPassDraws);
            EXPECT_EQ(metric(one_pass, fp::Counter::RenderEncoders), 1u);
            read(0b0101);

            // An ordering barrier between two continued passes stops the
            // preclamp scan, while the encoder carries on through it. The
            // draws after it are preclamped at one boundary of their own,
            // not each at a close-clamp-reopen.
            ASSERT_TRUE(target->clear_render_target({0, 0, 0, 1}));
            ASSERT_TRUE(device.wait_idle());
            (void)fp::take();
            pass_desc.occlusion_counter = occlusion.get();
            for (std::uint32_t i = 0; i < kPassDraws; ++i) {
                if (i == kPassDraws / 2u) device.ordering_barrier();
                auto pass = device.create_render_pass_standalone(pass_desc);
                ASSERT_TRUE(pass && pass->valid());
                draw.index_buffer = (i % 2u) != 0 ? index_b.get() : index.get();
                draw.indirect.offset = pass_offsets[i];
                ASSERT_TRUE(pass->draw(draw));
                ASSERT_TRUE(pass->end());
            }
            draw.index_buffer = index.get();
            pass_desc.occlusion_counter = nullptr;
            ASSERT_TRUE(device.wait_idle());
            const auto barrier = fp::take();
            EXPECT_EQ(metric(barrier, fp::Counter::IndexClampRecords), kPassDraws);
            EXPECT_EQ(metric(barrier, fp::Counter::IndexClampCacheHits), kPassDraws);
            EXPECT_LE(metric(barrier, fp::Counter::RenderEncoders), 2u);
            read(0b0101);
        }

        // Shadows outlive the command buffer they were built in. Each pass
        // here continues the last and its draw binds the colour target, so
        // after the first write every draw restarts the encoder; past
        // kMaxEncodersPerCommit (256)
        // encoders the queue commits mid-pass. The shadows built before the
        // pass opened stay leased to the new command buffer: one clamp
        // build, not one per draw after the commit.
        {
            constexpr std::uint32_t kRestartDraws = 300u;
            constexpr std::uint32_t kStep = 32u;
            std::vector<std::uint8_t> restart_args(kRestartDraws * kStep);
            for (std::uint32_t i = 0; i < kRestartDraws; ++i) {
                const Words& record = i == 0 ? kFirst : i + 1 == kRestartDraws ? kLast : kReject;
                std::memcpy(restart_args.data() + i * kStep, record.data(), kRecordBytes);
            }
            auto restart_stage = make_args_buffer(device, restart_args.data(), restart_args.size());
            ASSERT_TRUE(restart_stage);
            ASSERT_TRUE(target->clear_render_target({0, 0, 0, 1}));
            ASSERT_TRUE(device.copy_buffer_region(args.get(), 0, restart_stage.get(), 0,
                                                  restart_args.size()));
            ASSERT_TRUE(device.wait_idle());
            (void)fp::take();
            draw.textures[0] = target.get();
            auto occlusion = device.create_occlusion_counter();
            ASSERT_TRUE(occlusion);
            pass_desc.occlusion_counter = occlusion.get();
            for (std::uint32_t i = 0; i < kRestartDraws; ++i) {
                auto pass = device.create_render_pass_standalone(pass_desc);
                ASSERT_TRUE(pass && pass->valid());
                draw.indirect.offset = static_cast<std::size_t>(i) * kStep;
                ASSERT_TRUE(pass->draw(draw));
                ASSERT_TRUE(pass->end());
            }
            pass_desc.occlusion_counter = nullptr;
            draw.textures[0] = nullptr;
            ASSERT_TRUE(device.wait_idle());
            const auto restarted = fp::take();
            EXPECT_GE(metric(restarted, fp::Counter::RenderEncoders), 257u);
            EXPECT_EQ(metric(restarted, fp::Counter::IndexClampDispatches), 1u);
            EXPECT_EQ(metric(restarted, fp::Counter::IndexClampRecords), kRestartDraws);
            EXPECT_EQ(metric(restarted, fp::Counter::IndexClampCacheHits), kRestartDraws);
            read(0b0101);
        }

        // Two disjoint runs together exceed one 64 KiB scratch slab.
        // Preserve the first slice until both runs have consumed it.
        constexpr std::uint32_t kStressRecords = 1700u;
        constexpr std::uint32_t kStressStride = 32u;
        constexpr std::uint32_t kStressSpan = kStressRecords * kStressStride;
        constexpr std::uint32_t kSecondStressRun = kStressSpan + kStressStride;
        std::vector<std::uint8_t> stress(kSecondStressRun + kStressSpan);
        std::memcpy(stress.data() + (kStressRecords - 1u) * kStressStride, kFirst.data(), kRecordBytes);
        std::memcpy(stress.data() + kSecondStressRun + (kStressRecords - 1u) * kStressStride,
                    kLast.data(), kRecordBytes);
        auto stress_stage = make_args_buffer(device, stress.data(), stress.size());
        ASSERT_TRUE(stress_stage);
        ASSERT_TRUE(target->clear_render_target({0, 0, 0, 1}));
        ASSERT_TRUE(device.copy_buffer_region(args.get(), 0, stress_stage.get(), 0, stress.size()));
        ASSERT_TRUE(device.wait_idle());
        (void)fp::take();
        auto list = device.create_command_list();
        ASSERT_TRUE(list);
        append(*list, 0u, kStressStride, kStressRecords);
        append(*list, kSecondStressRun, kStressStride, kStressRecords);
        ASSERT_TRUE(list->close());
        ASSERT_TRUE(device.splice_command_list(list.get(), 0, list->operation_count()));
        ASSERT_TRUE(device.wait_idle());
        const auto stress_profile = fp::take();
        EXPECT_EQ(metric(stress_profile, fp::Counter::IndexClampDispatches), 2u);
        EXPECT_EQ(metric(stress_profile, fp::Counter::IndexClampRecords), 2u * kStressRecords);
        read(0b0101);

        // The frontend may certify an engine-owned producer's physical span.
        // A known in-bounds record then draws unchanged without a clamp.
        const auto first_kept = (kStressRecords - 1u) * kStressStride;
        draw.indirect_index_span_proven = true;
        ASSERT_TRUE(target->clear_render_target({0, 0, 0, 1}));
        ASSERT_TRUE(device.wait_idle());
        (void)fp::take();
        emit(first_kept, kStressStride, 1u);
        ASSERT_TRUE(device.wait_idle());
        EXPECT_EQ(metric(fp::take(), fp::Counter::IndexClampDispatches), 0u);
        read(0b0001);
        draw.indirect_index_span_proven = false;

        // Bind the argument buffer itself as a UAV on every draw, so each
        // draw may rewrite the record the next one reads and its shadow
        // expires (a UAV of another buffer would not expire it). Closing the
        // render encoders crosses the command-buffer commit cap.
        draw.fragment_uav_buffers[0] = args.get();
        draw.indirect.offset = first_kept;
        ASSERT_TRUE(target->clear_render_target({0, 0, 0, 1}));
        ASSERT_TRUE(device.wait_idle());
        (void)fp::take();
        auto pass = device.create_render_pass_standalone(pass_desc);
        ASSERT_TRUE(pass && pass->valid());
        constexpr std::uint32_t kEncoderStressDraws = 272u;
        for (std::uint32_t i = 0; i < kEncoderStressDraws; ++i) ASSERT_TRUE(pass->draw(draw));
        ASSERT_TRUE(pass->end());
        ASSERT_TRUE(device.wait_idle());
        const auto encoder_profile = fp::take();
        EXPECT_EQ(metric(encoder_profile, fp::Counter::IndexClampDispatches), kEncoderStressDraws);
        EXPECT_GE(metric(encoder_profile, fp::Counter::RenderEncoders), kEncoderStressDraws);
        read(0b0001);
    } else {
        constexpr auto stride = kRecordBytes;
        const auto offset = bytes - 3u * stride - kRecordBytes;
        std::vector<std::size_t> scatter_offsets;
        std::size_t sentinel = 0;
        ASSERT_TRUE(target->clear_render_target({0, 0, 0, 1}));
        if (scattered != 0) {
            std::vector<std::uint8_t> source(bytes);
            for (std::size_t i = 0; i < scattered; ++i) {
                // An odd multiplier permutes the power-of-two record bank.
                // Alternate banks and leave a canary record beside each draw.
                const auto slot = ((i * 526139u) & 0x7ffffu) * 4u + (i % 2u) * 2u;
                const auto at = (slot + 1u) * stride;
                const Words& word = i == 0 ? kFirst : i + 1 == scattered ? kLast : kReject;
                std::memcpy(source.data() + at, word.data(), kRecordBytes);
                std::memcpy(source.data() + at + stride, kAdjacent.data(), kRecordBytes);
                scatter_offsets.push_back(at);
            }
            sentinel = scatter_offsets.back() + stride;
            auto staging = make_args_buffer(device, source.data(), source.size());
            ASSERT_TRUE(staging);
            ASSERT_TRUE(device.copy_buffer_region(args.get(), 0, staging.get(), 0, bytes));
        } else {
            auto staging = seed(stride);
            ASSERT_TRUE(staging);
            ASSERT_TRUE(device.copy_buffer_region(args.get(), offset, staging.get(), 0,
                                                   3u * stride + kRecordBytes));
        }
        const auto submit = [&] {
            if (scattered == 0) {
                emit(offset, stride, kRun);
                return;
            }
            emit_scattered(scatter_offsets);
        };
        submit();
        ASSERT_TRUE(device.wait_idle());
        read(0b0101);
        (void)fp::take();
        std::uint64_t wall_ns = 0;
        double gpu_ms = 0;
        for (int i = 0; i < frames; ++i) {
            reset_gpu_busy_for_testing();
            const auto start = fp::now_ns();
            submit();
            ASSERT_TRUE(device.wait_idle());
            wall_ns += fp::now_ns() - start;
            gpu_ms += recent_gpu_busy(gpu_busy_clock_s()).busy_ms;
        }
        const auto totals = fp::take();
        read(0b0101);
        if (scattered != 0) {
            Words untouched{};
            ASSERT_TRUE(args->read(scatter_offsets[1], untouched.data(), kRecordBytes));
            EXPECT_EQ(untouched, kReject);
            ASSERT_TRUE(args->read(sentinel, untouched.data(), kRecordBytes));
            EXPECT_EQ(untouched, kAdjacent);
        }
        const auto records = metric(totals, fp::Counter::IndexClampRecords);
        EXPECT_EQ(records, static_cast<std::uint64_t>(frames) * (scattered ? scattered : kRun));
        EXPECT_EQ(metric(totals, fp::Counter::IndexClampDispatches), frames);
        std::printf("[metal-index-clamp-bench] frames=%d wall=%.3f encode=%.3f gpu=%.3f "
                    "dispatches=%llu records=%llu backing-bytes=%llu issued-bytes=%llu\n",
                    frames, double(wall_ns) / 1e6 / frames,
                    double(totals.times[static_cast<vitreo::usize>(fp::Time::Encode)]) / 1e6 / frames,
                    gpu_ms / frames,
                    metric(totals, fp::Counter::IndexClampDispatches),
                    records, metric(totals, fp::Counter::IndexClampBackingBytes),
                    metric(totals, fp::Counter::IndexClampIssuedBytes));
    }
}

namespace {

/// A list of indexed indirect draws shaped like UE's D3D12 mesh draws:
/// consecutive argument records (20 bytes apart) in one buffer, each draw
/// binding the index buffer at its own offset, so each has its own index
/// limit. Expected images follow from the clamp contract alone: an index
/// past the bound buffer reads 0, so a primitive wholly past the end is
/// degenerate, and every other record draws its column.
struct ClampScene {
    using Words = std::array<std::uint32_t, 5>;
    static constexpr std::uint32_t kRecordBytes = sizeof(Words);
    static constexpr std::uint32_t kDraws = 24;
    static constexpr std::uint32_t kIndices = 64;
    /// Index i holds i % 3: any three consecutive indices are a rotation of
    /// (0, 1, 2), the screen-covering triangle with its winding.
    static constexpr std::uint64_t index_offset(std::uint32_t draw) { return 4u * draw; }
    static constexpr std::uint32_t limit(std::uint32_t draw) { return kIndices - 2u * draw; }

    MetalDevice& device = MetalDevice::instance();
    std::unique_ptr<BackendBuffer> args;
    std::unique_ptr<BackendBuffer> index;
    std::unique_ptr<BackendPipeline> pipeline;
    std::unique_ptr<BackendTexture2D> target;
    BackendRenderPassDesc pass_desc{};
    std::string fragment_msl;
    /// Where draw 0's record starts in `args`.
    std::size_t base{0};
    [[nodiscard]] std::size_t record_offset(std::uint32_t i) const {
        return base + static_cast<std::size_t>(i) * kRecordBytes;
    }

    bool init() {
        args = make_args_buffer(device, nullptr, 4096);
        BackendBufferDesc ib_desc{};
        ib_desc.byte_width = kIndices * sizeof(std::uint16_t);
        ib_desc.index_buffer = true;
        std::array<std::uint16_t, kIndices> indices{};
        for (std::uint32_t i = 0; i < kIndices; ++i) indices[i] = static_cast<std::uint16_t>(i % 3u);
        index = device.create_buffer(ib_desc, indices.data());
        pipeline = make_pipeline("");
        BackendTexture2DDesc td{};
        td.width = td.height = 4;
        td.pixel_format = PixelFormat::BGRA8Unorm;
        td.render_target = true;
        target = device.create_texture_2d(td, nullptr, 0);
        pass_desc.color_targets[0] = target.get();
        pass_desc.color_formats[0] = PixelFormat::BGRA8Unorm;
        pass_desc.preserve_color_contents = true;
        return args && args->valid() && index && index->valid() && pipeline && pipeline->valid() &&
               target && target->valid();
    }

    /// Green where the column is the draw's instance; @p uav_body, when not
    /// empty, runs for those fragments with `device uint* uav` bound at u0.
    std::unique_ptr<BackendPipeline> make_pipeline(const std::string& uav_body,
                                                   bool through_table = false) {
        BackendPipelineDesc pd{};
        pd.vertex_shader_msl = R"(
            #include <metal_stdlib>
            using namespace metal;
            struct Out { float4 position [[position]]; uint column [[flat]]; };
            vertex Out main0(uint vid [[vertex_id]], uint instance [[instance_id]]) {
                const float2 p[] = {float2(-1,-1), float2(3,-1), float2(-1,3)};
                return {vid < 3 ? float4(p[vid], 0, 1) : float4(0), instance};
            }
        )";
        // u0 bound flat, or slot 0 of the u# descriptor table.
        const std::string uav_param = uav_body.empty() ? std::string()
            : through_table
                ? ", constant Uavs& uavs [[buffer(" +
                      std::to_string(BACKEND_DESCRIPTOR_TABLE_BUFFER_BASE + BACKEND_DESCRIPTOR_SET_UAV) + ")]]"
                : ", device uint* uav [[buffer(" + std::to_string(BACKEND_UAV_BUFFER_BASE) + ")]]";
        fragment_msl = "#include <metal_stdlib>\nusing namespace metal;\n"
                       "struct In { float4 position [[position]]; uint column [[flat]]; };\n"
                       "struct Uavs { device uint* u [[id(0)]]; };\n"
                       "fragment float4 main0(In in [[stage_in]]" + uav_param + ") {\n"
                       "    if (uint(in.position.x) != in.column) discard_fragment();\n" +
                       (through_table ? "    device uint* uav = uavs.u;\n" : "") +
                       uav_body + "\n    return float4(0, 1, 0, 1);\n}\n";
        pd.fragment_shader_msl = fragment_msl.c_str();
        pd.vertex_entry_point = pd.fragment_entry_point = "main0";
        pd.color_format = PixelFormat::BGRA8Unorm;
        return device.create_pipeline(pd);
    }

    /// Draw @p i's record: the first draws column 0 and the last column 2,
    /// each ending exactly at its own limit; draw 5 starts at its limit
    /// (wholly past the end); the rest start at UINT32_MAX.
    static Words record(std::uint32_t i) {
        if (i == 0) return {3, 1, limit(0) - 3u, 0, 0};
        if (i + 1 == kDraws) return {3, 1, limit(kDraws - 1u) - 3u, 0, 2};
        if (i == 5) return {3, 1, limit(5), 0, 1};
        return {3, 1, UINT32_MAX, 0, 3};
    }

    bool seed() {
        std::vector<std::uint8_t> block(kDraws * kRecordBytes);
        for (std::uint32_t i = 0; i < kDraws; ++i) {
            const Words words = record(i);
            std::memcpy(block.data() + i * kRecordBytes, words.data(), kRecordBytes);
        }
        auto staging = make_args_buffer(device, block.data(), block.size());
        return staging && target->clear_render_target({0, 0, 0, 1}) &&
               device.copy_buffer_region(args.get(), base, staging.get(), 0, block.size()) &&
               device.wait_idle();
    }

    BackendDrawCall draw_call(std::uint32_t i) const {
        BackendDrawCall draw{};
        draw.pipeline = pipeline.get();
        draw.index_buffer = index.get();
        draw.index_buffer_offset = index_offset(i);
        draw.topology = BackendPrimitiveTopology::TriangleList;
        draw.viewport = {0, 0, 4, 4, 0, 1};
        draw.indirect.buffer = args.get();
        draw.indirect.offset = record_offset(i);
        return draw;
    }

    void expect_columns(std::uint32_t columns) {
        std::array<std::uint8_t, 64> pixels{};
        ASSERT_TRUE(target->readback(0, pixels.data(), 16));
        for (std::size_t p = 0; p < 16; ++p) {
            EXPECT_EQ(pixels[p * 4u + 1u], (columns & (1u << (p % 4u))) ? 255u : 0u) << p;
            EXPECT_EQ(pixels[p * 4u + 3u], 255u) << p;
        }
    }
};

std::uint64_t clamp_metric(const frame_profile::Snapshot& measured, frame_profile::Counter counter) {
    return measured.counters[static_cast<vitreo::usize>(counter)];
}

struct RestoreClampProfiling {
    const bool profile{frame_profile::enabled()};
    RestoreClampProfiling() { frame_profile::set_enabled_for_testing(true); }
    ~RestoreClampProfiling() { frame_profile::set_enabled_for_testing(profile); }
};

}  // namespace

// UE's D3D12 root signature binds a pixel u# table on nearly every draw. A
// draw that writes buffers other than an argument buffer cannot change an
// argument record, so it neither stops the preclamp scan nor stales the
// shadows built ahead: the continued encoder stays one encoder, and every
// record -- each with its own index limit -- is built before it opens.
TEST(IndirectArgs, IndexClampShadowsSurviveWritesToOtherBuffers) {
    namespace fp = frame_profile;
    ClampScene scene;
    if (!scene.device.available()) GTEST_SKIP() << "no Metal device";
    if (!scene.device.supports_relocated_capture()) GTEST_SKIP() << "no relocation";
    ASSERT_TRUE(scene.init());
    RestoreClampProfiling restore;

    BackendBufferDesc ud{};
    ud.byte_width = 256;
    ud.shader_resource = true;
    ud.unordered_access = true;
    auto other = scene.device.create_buffer(ud, nullptr);
    ASSERT_TRUE(other && other->valid());
    std::unique_ptr<BackendDescriptorTable> uav_table;
    if (scene.device.supports_descriptor_tables()) {
        uav_table = scene.device.create_descriptor_table({1, BackendDescriptorClass::Buffer});
        ASSERT_TRUE(uav_table && uav_table->set_buffer(0, other.get(), 0));
    }
    auto occlusion = scene.device.create_occlusion_counter();
    ASSERT_TRUE(occlusion);

    enum class Shape { RelocatedPassPerDraw, ImmediatePassPerDraw, ImmediateOnePass };
    for (const bool table : {false, true}) {
        if (table && !uav_table) continue;
        for (const Shape shape : {Shape::RelocatedPassPerDraw, Shape::ImmediatePassPerDraw,
                                  Shape::ImmediateOnePass}) {
            SCOPED_TRACE(::testing::Message() << "table=" << table << " shape=" << static_cast<int>(shape));
            ASSERT_TRUE(scene.seed());
            (void)fp::take();
            const auto bound = [&](std::uint32_t i) {
                BackendDrawCall draw = scene.draw_call(i);
                if (table) draw.fragment_descriptor_tables[BACKEND_DESCRIPTOR_SET_UAV] = uav_table.get();
                else draw.fragment_uav_buffers[0] = other.get();
                return draw;
            };
            if (shape == Shape::ImmediateOnePass) {
                auto pass = scene.device.create_render_pass_standalone(scene.pass_desc);
                ASSERT_TRUE(pass && pass->valid());
                for (std::uint32_t i = 0; i < ClampScene::kDraws; ++i) ASSERT_TRUE(pass->draw(bound(i)));
                ASSERT_TRUE(pass->end());
            } else {
                // One occlusion counter across the passes, as inside a query:
                // every BeginPass reaches the encoder, which continues them.
                scene.pass_desc.occlusion_counter = occlusion.get();
                std::unique_ptr<BackendCommandList> list;
                if (shape == Shape::RelocatedPassPerDraw) {
                    list = scene.device.create_command_list();
                    ASSERT_TRUE(list && list->begin_relocated_capture());
                }
                for (std::uint32_t i = 0; i < ClampScene::kDraws; ++i) {
                    auto pass = scene.device.create_render_pass_standalone(scene.pass_desc);
                    ASSERT_TRUE(pass && pass->valid());
                    ASSERT_TRUE(pass->draw(bound(i)));
                    ASSERT_TRUE(pass->end());
                }
                scene.pass_desc.occlusion_counter = nullptr;
                if (list) {
                    ASSERT_EQ(list->relocated_capture_failure(), nullptr);
                    ASSERT_TRUE(list->end_capture());
                    ASSERT_TRUE(list->close());
                    ASSERT_TRUE(scene.device.splice_command_list(list.get(), 0, list->operation_count()));
                }
            }
            ASSERT_TRUE(scene.device.wait_idle());
            const auto measured = fp::take();
            const auto dispatches = clamp_metric(measured, fp::Counter::IndexClampDispatches);
            const auto encoders = clamp_metric(measured, fp::Counter::RenderEncoders);
            std::printf("[index-clamp] other-buffer writes table=%d shape=%d: dispatches=%llu "
                        "encoders=%llu\n", table, static_cast<int>(shape),
                        static_cast<unsigned long long>(dispatches),
                        static_cast<unsigned long long>(encoders));
            EXPECT_LE(dispatches, 2u);
            EXPECT_GE(dispatches, 1u);
            EXPECT_EQ(clamp_metric(measured, fp::Counter::IndexClampRecords), ClampScene::kDraws);
            EXPECT_EQ(clamp_metric(measured, fp::Counter::IndexClampCacheHits), ClampScene::kDraws);
            EXPECT_EQ(encoders, 1u);
            scene.expect_columns(0b0101);
        }
    }
}

// Vulkan's written descriptor sets: a set holding one storage buffer counts as
// written, every buffer in it, to the end of the VkDeviceMemory it lives in --
// which can hold the argument records too. A Vulkan draw's writes reach a later
// indirect read only through a barrier (writes_ordered_by_barriers), so they
// split no pass; the barrier itself does stale what was built before it.
TEST(IndirectArgs, IndexClampLeavesBarrierOrderedWritesToTheBarrier) {
    namespace fp = frame_profile;
    ClampScene scene;
    if (!scene.device.available()) GTEST_SKIP() << "no Metal device";
    if (!scene.device.supports_descriptor_tables()) GTEST_SKIP() << "no descriptor tables";
    ASSERT_TRUE(scene.init());
    RestoreClampProfiling restore;
    BackendDescriptorTableDesc desc{1, BackendDescriptorClass::Buffer};
    desc.shader_writes = true;
    auto table = scene.device.create_descriptor_table(desc);
    ASSERT_TRUE(table && table->set_buffer(0, scene.args.get(), 0));

    for (const bool ordered : {false, true}) {
        for (const bool barrier : {false, true}) {
            SCOPED_TRACE(::testing::Message() << "ordered=" << ordered << " barrier=" << barrier);
            ASSERT_TRUE(scene.seed());
            (void)fp::take();
            for (std::uint32_t i = 0; i < ClampScene::kDraws; ++i) {
                if (barrier && i == ClampScene::kDraws / 2u) scene.device.attachment_barrier(nullptr);
                auto pass = scene.device.create_render_pass_standalone(scene.pass_desc);
                ASSERT_TRUE(pass && pass->valid());
                BackendDrawCall draw = scene.draw_call(i);
                draw.fragment_descriptor_tables[0] = table.get();
                draw.writes_ordered_by_barriers = ordered;
                ASSERT_TRUE(pass->draw(draw));
                ASSERT_TRUE(pass->end());
            }
            ASSERT_TRUE(scene.device.wait_idle());
            const auto measured = fp::take();
            const auto encoders = clamp_metric(measured, fp::Counter::RenderEncoders);
            const auto dispatches = clamp_metric(measured, fp::Counter::IndexClampDispatches);
            std::printf("[index-clamp] written set ordered=%d barrier=%d: dispatches=%llu encoders=%llu\n", ordered,
                        barrier, static_cast<unsigned long long>(dispatches),
                        static_cast<unsigned long long>(encoders));
            if (ordered) {
                EXPECT_EQ(encoders, barrier ? 2u : 1u);
                EXPECT_EQ(dispatches, barrier ? 2u : 1u);
            } else {
                EXPECT_GE(encoders, ClampScene::kDraws - 1u);
            }
            scene.expect_columns(0b0101);
        }
    }
}

// A replayable list (a Vulkan command buffer without ONE_TIME_SUBMIT, a D3D11
// command list) joins the stream as its operations would have been recorded
// there: its leading clear is the first pass's load action and its passes stay
// one encoder, on every execution.
TEST(IndirectArgs, ReplayedListsFoldTheirClearsAndPasses) {
    namespace fp = frame_profile;
    ClampScene scene;
    if (!scene.device.available()) GTEST_SKIP() << "no Metal device";
    ASSERT_TRUE(scene.init());
    RestoreClampProfiling restore;
    ASSERT_TRUE(scene.seed());
    auto list = scene.device.create_command_list();
    ASSERT_TRUE(list && list->begin_capture());
    ASSERT_TRUE(scene.target->clear_render_target({0, 0, 0, 1}));
    for (std::uint32_t i = 0; i < ClampScene::kDraws; ++i) {
        auto pass = scene.device.create_render_pass_standalone(scene.pass_desc);
        ASSERT_TRUE(pass && pass->valid());
        ASSERT_TRUE(pass->draw(scene.draw_call(i)));
        ASSERT_TRUE(pass->end());
    }
    ASSERT_TRUE(list->end_capture());
    ASSERT_TRUE(list->close());
    for (int run = 0; run < 3; ++run) {
        SCOPED_TRACE(run);
        // Not what the list draws: its own clear must take it away.
        ASSERT_TRUE(scene.target->clear_render_target({0, 1, 0, 1}));
        ASSERT_TRUE(scene.device.wait_idle());
        (void)fp::take();
        ASSERT_TRUE(run == 2 ? scene.device.submit_command_list_once(list.get())
                             : scene.device.submit_command_list(list.get()));
        ASSERT_TRUE(scene.device.wait_idle());
        EXPECT_EQ(clamp_metric(fp::take(), fp::Counter::RenderEncoders), 1u);
        scene.expect_columns(0b0101);
    }
    EXPECT_EQ(list->operation_count(), 0u) << "submit_command_list_once empties the list";
}

// A draw whose u# buffer IS the argument buffer rewrites the next draw's
// record (rejected -> accepted at column 3). That draw must read the new
// record, clamped, never a shadow built before the write. The rest of a
// delta-recorded run after it is built once, from the draw that missed --
// not one encoder split per remaining draw.
TEST(IndirectArgs, IndexClampRebuildsARecordAnEarlierDrawRewrote) {
    namespace fp = frame_profile;
    ClampScene scene;
    if (!scene.device.available()) GTEST_SKIP() << "no Metal device";
    if (!scene.device.supports_relocated_capture()) GTEST_SKIP() << "no relocation";
    ASSERT_TRUE(scene.init());
    RestoreClampProfiling restore;

    constexpr std::uint32_t kWriter = 8;
    constexpr std::uint32_t kRewritten = kWriter + 1u;
    // Column 3, ending exactly at the rewritten draw's own limit.
    const std::string body = "    uav[0] = 3u; uav[1] = 1u; uav[2] = " +
                             std::to_string(ClampScene::limit(kRewritten) - 3u) +
                             "u; uav[3] = 0u; uav[4] = 3u;";
    auto writer = scene.make_pipeline(body);
    ASSERT_TRUE(writer && writer->valid());
    auto occlusion = scene.device.create_occlusion_counter();
    ASSERT_TRUE(occlusion);
    const auto call = [&](std::uint32_t i) {
        BackendDrawCall draw = scene.draw_call(i);
        if (i == kWriter) {
            // Its own record draws column 0 (already drawn by draw 0) at its
            // own limit.
            draw.indirect.offset = 0;
            draw.index_buffer_offset = ClampScene::index_offset(0);
            draw.pipeline = writer.get();
            draw.fragment_uav_buffers[0] = scene.args.get();
            draw.fragment_uav_buffer_offsets[0] = kRewritten * ClampScene::kRecordBytes;
        }
        return draw;
    };

    for (const bool relocated : {false, true}) {
        SCOPED_TRACE(relocated ? "relocated passes" : "delta-recorded run");
        ASSERT_TRUE(scene.seed());
        (void)fp::take();
        if (!relocated) {
            // One pass: the draws travel as one DrawRun; the miss is mid-run.
            auto pass = scene.device.create_render_pass_standalone(scene.pass_desc);
            ASSERT_TRUE(pass && pass->valid());
            for (std::uint32_t i = 0; i < ClampScene::kDraws; ++i) ASSERT_TRUE(pass->draw(call(i)));
            ASSERT_TRUE(pass->end());
        } else {
            scene.pass_desc.occlusion_counter = occlusion.get();
            auto list = scene.device.create_command_list();
            ASSERT_TRUE(list && list->begin_relocated_capture());
            for (std::uint32_t i = 0; i < ClampScene::kDraws; ++i) {
                auto pass = scene.device.create_render_pass_standalone(scene.pass_desc);
                ASSERT_TRUE(pass && pass->valid());
                ASSERT_TRUE(pass->draw(call(i)));
                ASSERT_TRUE(pass->end());
            }
            scene.pass_desc.occlusion_counter = nullptr;
            ASSERT_EQ(list->relocated_capture_failure(), nullptr);
            ASSERT_TRUE(list->end_capture());
            ASSERT_TRUE(list->close());
            ASSERT_TRUE(scene.device.splice_command_list(list.get(), 0, list->operation_count()));
        }
        ASSERT_TRUE(scene.device.wait_idle());
        const auto measured = fp::take();
        const auto dispatches = clamp_metric(measured, fp::Counter::IndexClampDispatches);
        const auto encoders = clamp_metric(measured, fp::Counter::RenderEncoders);
        std::printf("[index-clamp] rewritten record relocated=%d: dispatches=%llu encoders=%llu\n",
                    relocated, static_cast<unsigned long long>(dispatches),
                    static_cast<unsigned long long>(encoders));
        // Draw kRewritten draws column 3 from the record the writer stored.
        scene.expect_columns(0b1101);
        // Before the writer: one build. From the rewritten draw on: one more,
        // at the one boundary the write needs.
        EXPECT_EQ(dispatches, 2u);
        EXPECT_EQ(clamp_metric(measured, fp::Counter::IndexClampRecords), ClampScene::kDraws);
        EXPECT_EQ(encoders, 2u);
        ClampScene::Words stored{};
        ASSERT_TRUE(scene.args->read(kRewritten * ClampScene::kRecordBytes, stored.data(),
                                     ClampScene::kRecordBytes));
        EXPECT_EQ(stored, (ClampScene::Words{3, 1, ClampScene::limit(kRewritten) - 3u, 0, 3}));
    }
}

// A D3D12 buffer is a window of its heap's one MTLBuffer, so a UAV and the
// argument records can share an MTLBuffer. Only a write that can reach the
// records' bytes may stale their shadows: a u# view of a disjoint window
// (below the records, its length given) or a flat u0 bound past them leaves
// one build and one encoder; a u# view over the next draw's record is a
// rewrite that draw must see.
TEST(IndirectArgs, IndexClampMatchesWritesByByteRange) {
    namespace fp = frame_profile;
    ClampScene scene;
    if (!scene.device.available()) GTEST_SKIP() << "no Metal device";
    if (!scene.device.supports_descriptor_tables()) GTEST_SKIP() << "no Tier-2 argument buffers";
    ASSERT_TRUE(scene.init());
    RestoreClampProfiling restore;
    // The records live at [1024, 1504) of the 4 KiB buffer.
    scene.base = 1024;
    constexpr std::uint64_t kRecordsEnd = 1024u + ClampScene::kDraws * ClampScene::kRecordBytes;

    const auto run = [&](const char* label, const auto& call, bool one_pass) {
        SCOPED_TRACE(label);
        if (!scene.seed()) {
            ADD_FAILURE() << "seed";
            return fp::Snapshot{};
        }
        (void)fp::take();
        auto occlusion = scene.device.create_occlusion_counter();
        if (!one_pass) scene.pass_desc.occlusion_counter = occlusion.get();
        auto pass = scene.device.create_render_pass_standalone(scene.pass_desc);
        for (std::uint32_t i = 0; i < ClampScene::kDraws; ++i) {
            if (!one_pass && i != 0) {
                EXPECT_TRUE(pass->end());
                pass = scene.device.create_render_pass_standalone(scene.pass_desc);
            }
            EXPECT_TRUE(pass && pass->valid() && pass->draw(call(i)));
        }
        EXPECT_TRUE(pass->end());
        scene.pass_desc.occlusion_counter = nullptr;
        EXPECT_TRUE(scene.device.wait_idle());
        auto measured = fp::take();
        std::printf("[index-clamp] %s: dispatches=%llu encoders=%llu\n", label,
                    static_cast<unsigned long long>(clamp_metric(measured, fp::Counter::IndexClampDispatches)),
                    static_cast<unsigned long long>(clamp_metric(measured, fp::Counter::RenderEncoders)));
        return measured;
    };

    // A u# view of [0, 1024): the bytes below the records, its length given
    // as D3D12's NumElements gives it.
    auto below = scene.device.create_descriptor_table({1, BackendDescriptorClass::Buffer});
    ASSERT_TRUE(below && below->set_buffer(0, scene.args.get(), 0));
    below->set_buffer_extent(0, 1024);
    for (const bool one_pass : {true, false}) {
        const auto measured = run(one_pass ? "disjoint table window, one pass"
                                           : "disjoint table window, pass per draw",
                                  [&](std::uint32_t i) {
                                      BackendDrawCall draw = scene.draw_call(i);
                                      draw.fragment_descriptor_tables[BACKEND_DESCRIPTOR_SET_UAV] = below.get();
                                      return draw;
                                  },
                                  one_pass);
        EXPECT_EQ(clamp_metric(measured, fp::Counter::IndexClampDispatches), 1u);
        EXPECT_EQ(clamp_metric(measured, fp::Counter::RenderEncoders), 1u);
        EXPECT_EQ(clamp_metric(measured, fp::Counter::IndexClampCacheHits), ClampScene::kDraws);
        scene.expect_columns(0b0101);
    }

    // A flat u0 bound past the records: a view reaches no byte below its
    // offset.
    {
        const auto measured = run("flat u0 past the records", [&](std::uint32_t i) {
            BackendDrawCall draw = scene.draw_call(i);
            draw.fragment_uav_buffers[0] = scene.args.get();
            draw.fragment_uav_buffer_offsets[0] = kRecordsEnd;
            return draw;
        }, true);
        EXPECT_EQ(clamp_metric(measured, fp::Counter::IndexClampDispatches), 1u);
        EXPECT_EQ(clamp_metric(measured, fp::Counter::RenderEncoders), 1u);
        scene.expect_columns(0b0101);
    }

    // A u# view of exactly the next draw's record, written by draw 8: draw 9
    // must read what was written (column 3), not a shadow built before.
    constexpr std::uint32_t kWriter = 8;
    constexpr std::uint32_t kRewritten = kWriter + 1u;
    auto over = scene.device.create_descriptor_table({1, BackendDescriptorClass::Buffer});
    ASSERT_TRUE(over && over->set_buffer(0, scene.args.get(), scene.record_offset(kRewritten)));
    over->set_buffer_extent(0, ClampScene::kRecordBytes);
    const std::string body = "    uav[0] = 3u; uav[1] = 1u; uav[2] = " +
                             std::to_string(ClampScene::limit(kRewritten) - 3u) +
                             "u; uav[3] = 0u; uav[4] = 3u;";
    auto writer = scene.make_pipeline(body, /*through_table=*/true);
    ASSERT_TRUE(writer && writer->valid());
    for (const bool one_pass : {true, false}) {
        const auto measured = run(one_pass ? "overlapping table window, one pass"
                                           : "overlapping table window, pass per draw",
                                  [&](std::uint32_t i) {
                                      BackendDrawCall draw = scene.draw_call(i);
                                      // Every draw binds the window; only
                                      // the writer's shader writes it.
                                      draw.fragment_descriptor_tables[BACKEND_DESCRIPTOR_SET_UAV] = over.get();
                                      if (i == kWriter) {
                                          draw.pipeline = writer.get();
                                          draw.indirect.offset = scene.record_offset(0);
                                          draw.index_buffer_offset = ClampScene::index_offset(0);
                                      }
                                      return draw;
                                  },
                                  one_pass);
        scene.expect_columns(0b1101);
        ClampScene::Words stored{};
        ASSERT_TRUE(scene.args->read(scene.record_offset(kRewritten), stored.data(), ClampScene::kRecordBytes));
        EXPECT_EQ(stored, (ClampScene::Words{3, 1, ClampScene::limit(kRewritten) - 3u, 0, 3}));
        // Every draw binds the window, so each may rewrite record 9: draws
        // 0..8 are built before the pass, and record 9 after draw 0's
        // write (the binding, not the shader, is what is known). The draws
        // after 9 read records no window reaches: they are built with it.
        EXPECT_EQ(clamp_metric(measured, fp::Counter::IndexClampDispatches), 2u);
        EXPECT_EQ(clamp_metric(measured, fp::Counter::RenderEncoders), 2u);
    }
}

// A refused set_buffer leaves the slot as it was (BackendDescriptorTable::
// set_buffer: "Failure leaves the slot and output unchanged"). Here the slot
// keeps its view of the next draw's record, while the refused bind named the
// same MTLBuffer at an offset no address can hold. A write window recorded
// for the refused bind must not stand for what the slot still binds: draw 9
// reads the record draw 8 wrote through the slot (column 3), never a shadow
// built before that write.
TEST(IndirectArgs, IndexClampKeepsTheWriteWindowOfWhatASlotStillBinds) {
    namespace fp = frame_profile;
    ClampScene scene;
    if (!scene.device.available()) GTEST_SKIP() << "no Metal device";
    if (!scene.device.supports_descriptor_tables()) GTEST_SKIP() << "no Tier-2 argument buffers";
    ASSERT_TRUE(scene.init());
    RestoreClampProfiling restore;
    scene.base = 1024;

    constexpr std::uint32_t kWriter = 8;
    constexpr std::uint32_t kRewritten = kWriter + 1u;
    auto slot = scene.device.create_descriptor_table({1, BackendDescriptorClass::Buffer});
    ASSERT_TRUE(slot && slot->set_buffer(0, scene.args.get(), scene.record_offset(kRewritten)));
    slot->set_buffer_extent(0, ClampScene::kRecordBytes);
    // An offset past any 64-bit GPU address from this buffer: refused.
    constexpr std::uint64_t kUnaddressable = ~std::uint64_t{0} - (std::uint64_t{1} << 30);
    ASSERT_FALSE(slot->set_buffer(0, scene.args.get(), kUnaddressable));

    const std::string body = "    uav[0] = 3u; uav[1] = 1u; uav[2] = " +
                             std::to_string(ClampScene::limit(kRewritten) - 3u) +
                             "u; uav[3] = 0u; uav[4] = 3u;";
    auto writer = scene.make_pipeline(body, /*through_table=*/true);
    ASSERT_TRUE(writer && writer->valid());
    ASSERT_TRUE(scene.seed());
    (void)fp::take();
    auto pass = scene.device.create_render_pass_standalone(scene.pass_desc);
    ASSERT_TRUE(pass && pass->valid());
    for (std::uint32_t i = 0; i < ClampScene::kDraws; ++i) {
        BackendDrawCall draw = scene.draw_call(i);
        draw.fragment_descriptor_tables[BACKEND_DESCRIPTOR_SET_UAV] = slot.get();
        if (i == kWriter) {
            // Its own record draws column 0 (as draw 0) at its own limit.
            draw.pipeline = writer.get();
            draw.indirect.offset = scene.record_offset(0);
            draw.index_buffer_offset = ClampScene::index_offset(0);
        }
        ASSERT_TRUE(pass->draw(draw));
    }
    ASSERT_TRUE(pass->end());
    ASSERT_TRUE(scene.device.wait_idle());
    (void)fp::take();

    ClampScene::Words stored{};
    ASSERT_TRUE(scene.args->read(scene.record_offset(kRewritten), stored.data(), ClampScene::kRecordBytes));
    EXPECT_EQ(stored, (ClampScene::Words{3, 1, ClampScene::limit(kRewritten) - 3u, 0, 3}))
        << "the slot still binds the next draw's record";
    scene.expect_columns(0b1101);
}
