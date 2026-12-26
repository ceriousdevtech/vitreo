// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_vulkan_vertex_fetch.cpp
/// @brief Two pipelines that read one vertex buffer through different
/// attribute sets compute the same Position from it.

#include "vulkan_guest.hpp"

#include <cmath>
#include <random>
#include <string>
#include <vector>

namespace vitreo::test {
namespace {

using VM = VulkanManager;
using S = ::vitreo::graphics::ShaderStage;

constexpr u32 kSide = 128;
constexpr u32 kGrid = 40;  // quads a side
constexpr u32 kCompareEqual = 2, kCompareLessOrEqual = 3;  // VkCompareOp

/// One interleaved vertex: where each attribute lies in it.
struct VertexShape {
    const char* name;
    u32 stride, position_format, normal, uv, colour;
};
constexpr VertexShape kShapes[] = {
    {"float positions", 24, vk::vkformat_r32g32b32_sfloat, 12, 16, 20},
    {"16-bit positions", 20, vk::vkformat_r16g16b16a16_snorm, 8, 12, 16},
    {"16-bit positions, stride 22", 22, vk::vkformat_r16g16b16a16_snorm, 8, 12, 16},
    {"half positions, stride 22", 22, vk::vkformat_r16g16b16a16_sfloat, 8, 12, 16},
};

/// How a pipeline names the attributes: all in one binding, or each in a
/// binding of its own whose buffer offset is the attribute's.
enum class Streams { Interleaved, Separate };

std::string position_of(const std::string& body) {
    return "#version 450\nlayout(location = 0) in vec3 position;\n" + body + R"(
    // A rotated, perspective view of the unit cube.
    const mat4 view = mat4(0.8137977, 0.2961981, 0.4412101, 0.4409696,
                           -0.0523360, 0.8791839, -0.3696438, -0.3694442,
                           -0.5788331, 0.3730081, 0.7255731, 0.7251777,
                           0.0131000, -0.0271000, 1.3119000, 1.5117000);
    gl_Position = view * vec4(position * vec3(1.3, 1.3, 0.4), 1.0);
}
)";
}

} // namespace

TEST(VulkanVertexFetch, ADepthPrepassAndAnEqualTestedPassAgreeOnEveryPixel) {
    if (!::vitreo::graphics::MetalDevice::instance().available()) GTEST_SKIP() << "no Metal device";
    for (const bool robust : {false, true}) {
        VulkanGuest v(0, {robust ? vk::PhysicalDeviceFeatures_robustBufferAccess
                                 : vk::PhysicalDeviceFeatures_geometryShader});
        GuestThread& g = v.main();
        GuestAddr mapped = 0;
        const u64 host = v.host_memory(0x80000, mapped);
        constexpr u64 kReadback = 0x60000;
        const u64 vertices = v.buffer(kReadback, vk::buffer_vertex_usage, host, 0);
        const u64 readback = v.buffer(kSide * kSide * 4, vk::buffer_transfer_dst, host, kReadback);
        const u64 device_memory = v.allocate(4ull << 20, 0);
        u64 view = 0, depth_view = 0, framebuffer = 0;
        const u64 target =
            v.image(kSide, vk::image_color_attachment | vk::image_transfer_src, device_memory, 0, view);
        v.image(kSide, vk::image_depth_attachment, device_memory, 0x100000, depth_view, vk::vkformat_d32_sfloat);
        const u64 pass = v.color_pass(kSide, view, vk::layout_transfer_src, framebuffer, depth_view);
        const u64 layout = v.pipeline_layout({}, vk::shader_stage_fragment, 0);
        const u64 pool = v.command_pool(2);
        const u64 depth_vs = v.shader(position_of("void main() {").c_str(), S::Vertex);
        const u64 colour_vs = v.shader(position_of(R"(layout(location = 1) in vec3 normal;
layout(location = 2) in vec2 uv;
layout(location = 3) in vec4 colour;
layout(location = 0) out vec4 v_shade;
void main() {
    vec3 n = normalize(normal + 0.001);
    v_shade = vec4(n * 0.5 + 0.5, 1.0) * colour + vec4(uv, uv.yx) * 0.1;)").c_str(), S::Vertex);
        const u64 depth_fs = v.shader("#version 450\nlayout(location = 0) out vec4 o;\n"
                                      "void main() { o = vec4(1.0, 0.0, 0.0, 1.0); }\n", S::Fragment);
        const u64 colour_fs = v.shader("#version 450\nlayout(location = 0) in vec4 v_shade;\n"
                                       "layout(location = 0) out vec4 o;\n"
                                       "void main() { o = vec4(0.0, 1.0, v_shade.x + v_shade.w, 1.0); }\n", S::Fragment);
        for (const VertexShape& shape : kShapes) {
            // A grid of small triangles, its points moved off it in x, y and z.
            std::mt19937 random(7);
            std::uniform_real_distribution<float> move(-0.45f, 0.45f);
            std::vector<std::array<float, 3>> grid((kGrid + 1) * (kGrid + 1));
            for (u32 i = 0; i < grid.size(); ++i) {
                const auto along = [&](u32 n) { return (static_cast<float>(n) + move(random)) * 1.9f / kGrid - 0.95f; };
                grid[i] = {along(i % (kGrid + 1)), along(i / (kGrid + 1)), move(random) * 2.0f};
            }
            std::vector<Byte> data(usize{kGrid} * kGrid * 6 * shape.stride);
            ASSERT_LE(data.size(), kReadback);
            for (u32 i = 0; i < kGrid * kGrid * 6; ++i) {
                constexpr u32 corner[6][2] = {{0, 0}, {1, 0}, {0, 1}, {0, 1}, {1, 0}, {1, 1}};
                const u32 x = i / 6 % kGrid + corner[i % 6][0], y = i / 6 / kGrid + corner[i % 6][1];
                const auto& point = grid[y * (kGrid + 1) + x];
                Byte* const at = data.data() + usize{i} * shape.stride;
                if (shape.position_format == vk::vkformat_r32g32b32_sfloat) {
                    std::memcpy(at, point.data(), 12);
                } else {
                    for (u32 c = 0; c < 3; ++c) {
                        const auto snorm = static_cast<vitreo::i16>(std::lround(point[c] * 32767.0f));
                        const auto half = static_cast<__fp16>(point[c]);
                        if (shape.position_format == vk::vkformat_r16g16b16a16_snorm) std::memcpy(at + 2 * c, &snorm, 2);
                        else std::memcpy(at + 2 * c, &half, 2);
                    }
                }
                const u32 words[3] = {static_cast<u32>(random()), static_cast<u32>(random()) & 0x3BFF3BFF,
                                      static_cast<u32>(random())};
                std::memcpy(at + shape.normal, &words[0], 4);
                std::memcpy(at + shape.uv, &words[1], 4);
                std::memcpy(at + shape.colour, &words[2], 4);
            }
            ASSERT_TRUE(v.memory.write_bytes(mapped, data.data(), data.size()).is_ok());
            const u32 formats[4] = {shape.position_format, vk::vkformat_r8g8b8a8_snorm, vk::vkformat_r16g16_sfloat,
                                    vk::vkformat_r8g8b8a8_unorm};
            const u32 offsets[4] = {0, shape.normal, shape.uv, shape.colour};
            const auto input = [&](Streams streams, u32 attributes) {
                GuestVertexInput out{{}, {}};
                for (u32 i = 0; i < attributes; ++i) {
                    const bool own = streams == Streams::Separate;
                    if (own || i == 0) out.bindings.push_back({i, shape.stride});
                    out.attributes.push_back({i, own ? i : 0, formats[i], own ? 0 : offsets[i]});
                }
                return out;
            };
            for (const Streams before : {Streams::Interleaved, Streams::Separate}) {
                for (const Streams after : {Streams::Interleaved, Streams::Separate}) {
                    SCOPED_TRACE(testing::Message()
                                 << shape.name << (robust ? ", robust" : "") << ", prepass "
                                 << (before == Streams::Separate ? "separate" : "interleaved") << ", colour "
                                 << (after == Streams::Separate ? "separate" : "interleaved"));
                    const u64 pipelines[2] = {
                        v.graphics_pipeline(depth_vs, depth_fs, layout, pass, true, input(before, 1), kCompareLessOrEqual),
                        v.graphics_pipeline(colour_vs, colour_fs, layout, pass, true, input(after, 4), kCompareEqual)};
                    ASSERT_TRUE(pipelines[0] && pipelines[1]);
                    const u64 cmd = v.command_buffers(g, pool, 1, false)[0];
                    ASSERT_EQ(v.begin(g, cmd), 0u);
                    const usize mark = g.mark();
                    const GuestAddr info = g.scratch(0x50), clear = g.scratch(32), viewport = g.scratch(0x20);
                    const GuestAddr scissor = g.scratch(0x10), buffers = g.scratch(32), starts = g.scratch(32);
                    g.put32(info, vk::RenderPassBeginInfo_type);
                    g.put64(info + at64(vk::RenderPassBeginInfo_renderPass), pass);
                    g.put64(info + at64(vk::RenderPassBeginInfo_framebuffer), framebuffer);
                    g.put32(info + at64(vk::RenderPassBeginInfo_renderArea) + 8, kSide);
                    g.put32(info + at64(vk::RenderPassBeginInfo_renderArea) + 12, kSide);
                    g.put32(info + at64(vk::RenderPassBeginInfo_clearValueCount), 2);
                    g.put64(info + at64(vk::RenderPassBeginInfo_pClearValues), clear);
                    g.putf(clear + 16, 1.0f);
                    g.putf(viewport + 8, kSide);
                    g.putf(viewport + 12, kSide);
                    g.putf(viewport + 20, 1.0f);
                    g.put32(scissor + 8, kSide);
                    g.put32(scissor + 12, kSide);
                    g.call(&VM::impl_vkCmdBeginRenderPass, {cmd, info, vk::subpass_inline});
                    g.call(&VM::impl_vkCmdSetViewport, {cmd, 0, 1, viewport});
                    g.call(&VM::impl_vkCmdSetScissor, {cmd, 0, 1, scissor});
                    for (u32 i = 0; i < 2; ++i) {
                        const bool own = (i ? after : before) == Streams::Separate;
                        const u32 bindings = i && own ? 4 : 1;
                        for (u32 b = 0; b < bindings; ++b) {
                            g.put64(buffers + 8 * b, vertices);
                            g.put64(starts + 8 * b, own ? offsets[b] : 0);
                        }
                        g.call(&VM::impl_vkCmdBindPipeline, {cmd, vk::bind_graphics, pipelines[i]});
                        g.call(&VM::impl_vkCmdBindVertexBuffers, {cmd, 0, bindings, buffers, starts});
                        g.call(&VM::impl_vkCmdDraw, {cmd, kGrid * kGrid * 6, 1, 0, 0});
                    }
                    g.call(&VM::impl_vkCmdEndRenderPass, {cmd});
                    v.full_barrier(g, cmd);
                    const GuestAddr region = g.scratch(0x40);
                    g.put32(region + at64(vk::BufferImageCopy_imageSubresource), vk::aspect_color);
                    g.put32(region + at64(vk::BufferImageCopy_imageSubresource) +
                                at64(vk::ImageSubresourceLayers_layerCount), 1);
                    g.put32(region + at64(vk::BufferImageCopy_imageExtent), kSide);
                    g.put32(region + at64(vk::BufferImageCopy_imageExtent) + 4, kSide);
                    g.put32(region + at64(vk::BufferImageCopy_imageExtent) + 8, 1);
                    g.call(&VM::impl_vkCmdCopyImageToBuffer,
                           {cmd, target, vk::layout_transfer_src, readback, 1, region});
                    ASSERT_EQ(g.call(&VM::impl_vkEndCommandBuffer, {cmd}), 0u);
                    g.rewind(mark);
                    const u64 list[] = {cmd};
                    ASSERT_EQ(v.submit(g, list, 0), 0u);
                    ASSERT_EQ(v.wait_idle(g), 0u);
                    std::vector<u32> pixels(kSide * kSide);
                    ASSERT_TRUE(v.memory.read_bytes(mapped + kReadback, reinterpret_cast<Byte*>(pixels.data()),
                                                    pixels.size() * 4).is_ok());
                    u32 prepass_only = 0, both = 0;
                    for (const u32 pixel : pixels) {
                        prepass_only += (pixel & 0xFFFF) == 0x00FF;
                        both += (pixel & 0xFFFF) == 0xFF00;
                    }
                    EXPECT_EQ(prepass_only, 0u) << "pixels the EQUAL test refused, of " << both + prepass_only;
                    EXPECT_GT(both, kSide * kSide / 5) << "the grid covers a good part of the target";
                }
            }
        }
    }
}

} // namespace vitreo::test
