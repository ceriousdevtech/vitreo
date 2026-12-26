// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_vulkan_tessellation.cpp
/// @brief Pipelines with tessellation stages, from their creation to their
/// pixels and queries, for x64 and x86 guest code.
///
/// Expected values come from the Vulkan spec: "Tessellation" (Tessellator
/// Patch Discard, Tessellator Spacing, Triangle / Quad / Isoline Tessellation,
/// Tessellation Primitive Ordering, Tessellator Vertex Winding Order, Point
/// Mode), "Programmable Primitive Shading" (a draw's incomplete patches),
/// "Built-In Variables", "Polygon Rasterization" (a pixel on an edge two
/// triangles share belongs to one of them: a tessellated surface without
/// cracks covers each pixel once) and "Pipeline Statistics Queries".

#include "vulkan_guest.hpp"

#include <array>
#include <bit>
#include <cmath>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace vitreo::test {
namespace {

using VM = VulkanManager;
using S = ::vitreo::graphics::ShaderStage;
using Handle = GuestCaller::Handle;

constexpr u32 kSide = 32;
constexpr u32 kPushBytes = 48;
constexpr u32 kBlendOne = 1;  // VK_BLEND_FACTOR_ONE

/// What every shader here may read: the levels a control shader sets, and
/// four words.
struct Push {
    std::array<float, 4> outer{1, 1, 1, 1};
    std::array<float, 2> inner{1, 1};
    std::array<u32, 2> pad{};
    std::array<u32, 4> words{};
};
static_assert(sizeof(Push) == kPushBytes);
#define PUSH "layout(push_constant) uniform P { vec4 outer; vec2 inner; uvec4 words; } p;\n"

struct PipelineSpec {
    std::string vs, tcs, tes, gs, fs;
    u32 patch{3};
    u32 topology{vk::topology_patch_list};
    std::optional<u32> origin{};
    bool add{false};      ///< blends ONE + ONE
    bool discard{false};  ///< rasterizerDiscardEnable
    bool state{true};     ///< pTessellationState names a structure
    u32 state_flags{0};
    bool restart{false};
    /// VkSpecializationInfo of the control stage: constant 0.
    std::optional<u32> constant{};
};

/// One target and the memory a tessellated draw reads.
class Scene {
public:
    static constexpr u64 kVertexBytes = 0x4000, kIndexBytes = 0x1000, kArgumentBytes = 0x1000;

    explicit Scene(bool wide, bool tessellation = true, bool robust = false)
        : v(0, {tessellation ? vk::PhysicalDeviceFeatures_tessellationShader : vk::PhysicalDeviceFeatures_geometryShader,
                robust ? vk::PhysicalDeviceFeatures_robustBufferAccess : vk::PhysicalDeviceFeatures_geometryShader,
                vk::PhysicalDeviceFeatures_geometryShader,
                vk::PhysicalDeviceFeatures_shaderTessellationAndGeometryPointSize,
                vk::PhysicalDeviceFeatures_pipelineStatisticsQuery, vk::PhysicalDeviceFeatures_occlusionQueryPrecise,
                vk::PhysicalDeviceFeatures_multiDrawIndirect, vk::PhysicalDeviceFeatures_drawIndirectFirstInstance,
                vk::PhysicalDeviceFeatures_shaderClipDistance}),
          c(v, wide), g(v.main()) {
        host_memory = v.host_memory(0x10000, mapped);
        vertices = v.buffer(kVertexBytes, vk::buffer_vertex_usage | vk::buffer_transfer_dst, host_memory, 0);
        indices = v.buffer(kIndexBytes, vk::buffer_index_usage, host_memory, kVertexBytes);
        arguments = v.buffer(kArgumentBytes, vk::buffer_indirect, host_memory, 0x5000);
        m_readback = v.buffer(kSide * kSide * 4, vk::buffer_transfer_dst, host_memory, 0x8000);
        const u64 device_memory = v.allocate(1ull << 20, 0);
        u64 view = 0;
        m_target = v.image(kSide, vk::image_color_attachment | vk::image_transfer_src, device_memory, 0, view);
        pass = v.color_pass(kSide, view, vk::layout_transfer_src, framebuffer);
        layout = v.pipeline_layout({}, vk::shader_stage_all_graphics, kPushBytes);
        m_pool = v.command_pool(2);
    }

    template <class T>
    void write(GuestAddr at, const std::vector<T>& data) {
        EXPECT_TRUE(v.memory.write_bytes(at, reinterpret_cast<const Byte*>(data.data()), data.size() * sizeof(T)).is_ok());
    }
    void points(const std::vector<std::array<float, 4>>& data) { write(mapped, data); }
    GuestAddr index_data() const { return mapped + kVertexBytes; }
    GuestAddr argument_data() const { return mapped + 0x5000; }

    u64 module(const std::string& glsl, S stage) {
        const auto [at, fresh] = m_modules.try_emplace(glsl, 0);
        if (fresh) at->second = v.shader(glsl.c_str(), stage);
        return at->second;
    }

    /// vkCreateGraphicsPipelines, its structures as the guest's own code lays
    /// them out; the VkResult, and the pipeline in @p out.
    u32 create(const PipelineSpec& spec, u64& out) {
        const bool w = c.wide();
        const usize mark = c.mark();
        const GuestAddr entry = c.scratch(8), stages = c.scratch(5 * vk::PipelineShaderStageCreateInfo_size(w));
        std::memcpy(c.host(entry), "main", 5);
        const GuestAddr special = c.scratch(0x20), map_entry = c.scratch(0x10), constant = c.scratch(8);
        u32 count = 0;
        const auto stage = [&](u32 bit, const std::string& source, S kind) {
            if (source.empty()) return;
            const GuestAddr at = stages + count++ * vk::PipelineShaderStageCreateInfo_size(w);
            c.put32(at, vk::PipelineShaderStageCreateInfo_type);
            c.put32(at + vk::PipelineShaderStageCreateInfo_stage(w), bit);
            c.put64(at + vk::PipelineShaderStageCreateInfo_module(w), module(source, kind));
            c.pointer(at + vk::PipelineShaderStageCreateInfo_pName(w), entry);
            if (bit == vk::shader_stage_tess_control && spec.constant) {
                c.put32(special + vk::SpecializationInfo_mapEntryCount(w), 1);
                c.pointer(special + vk::SpecializationInfo_pMapEntries(w), map_entry);
                c.pointer(special + vk::SpecializationInfo_dataSize(w), 4);
                c.pointer(special + vk::SpecializationInfo_pData(w), constant);
                c.pointer(map_entry + vk::SpecializationMapEntry_size_member(w), 4);
                c.put32(constant, *spec.constant);
                c.pointer(at + vk::PipelineShaderStageCreateInfo_pSpecializationInfo(w), special);
            }
        };
        // The order of pStages says nothing.
        stage(vk::shader_stage_fragment, spec.fs, S::Fragment);
        stage(vk::shader_stage_tess_eval, spec.tes, S::Domain);
        stage(vk::shader_stage_vertex, spec.vs, S::Vertex);
        stage(vk::shader_stage_tess_control, spec.tcs, S::Hull);
        stage(vk::shader_stage_geometry, spec.gs, S::Geometry);
        const GuestAddr vi = c.scratch(0x40), vib = c.scratch(0x10), via = c.scratch(0x10), ia = c.scratch(0x20);
        c.put32(vi, vk::VertexInputStateCreateInfo_type);
        c.put32(vi + vk::PipelineVertexInputStateCreateInfo_vertexBindingDescriptionCount(w), 1);
        c.pointer(vi + vk::PipelineVertexInputStateCreateInfo_pVertexBindingDescriptions(w), vib);
        c.put32(vi + vk::PipelineVertexInputStateCreateInfo_vertexAttributeDescriptionCount(w), 1);
        c.pointer(vi + vk::PipelineVertexInputStateCreateInfo_pVertexAttributeDescriptions(w), via);
        c.put32(vib + vk::VertexInputBindingDescription_stride(w), 16);
        c.put32(via + vk::VertexInputAttributeDescription_format(w), vk::vkformat_r32g32b32a32_sfloat);
        c.put32(ia, vk::InputAssemblyStateCreateInfo_type);
        c.put32(ia + vk::PipelineInputAssemblyStateCreateInfo_topology(w), spec.topology);
        c.put32(ia + vk::PipelineInputAssemblyStateCreateInfo_primitiveRestartEnable(w), spec.restart ? 1 : 0);
        const GuestAddr ts = c.scratch(0x20), origin = c.scratch(0x20);
        c.put32(ts, vk::TessellationStateCreateInfo_type);
        c.put32(ts + vk::PipelineTessellationStateCreateInfo_flags(w), spec.state_flags);
        c.put32(ts + vk::PipelineTessellationStateCreateInfo_patchControlPoints(w), spec.patch);
        if (spec.origin) {
            c.put32(origin, vk::TessellationDomainOriginStateCreateInfo_type);
            c.put32(origin + vk::PipelineTessellationDomainOriginStateCreateInfo_domainOrigin(w), *spec.origin);
            c.pointer(ts + vk::PipelineTessellationStateCreateInfo_pNext(w), origin);
        }
        const GuestAddr vp = c.scratch(0x40), rs = c.scratch(0x60), ms = c.scratch(0x40), cb = c.scratch(0x40);
        const GuestAddr cba = c.scratch(0x30), viewport = c.scratch(0x20), scissor = c.scratch(0x10), info = c.scratch(0xA0);
        c.putf(viewport + 8, kSide);
        c.putf(viewport + 12, kSide);
        c.putf(viewport + 20, 1.0f);
        c.put32(scissor + 8, kSide);
        c.put32(scissor + 12, kSide);
        c.put32(vp, vk::ViewportStateCreateInfo_type);
        c.put32(vp + vk::PipelineViewportStateCreateInfo_viewportCount(w), 1);
        c.pointer(vp + vk::PipelineViewportStateCreateInfo_pViewports(w), viewport);
        c.put32(vp + vk::PipelineViewportStateCreateInfo_scissorCount(w), 1);
        c.pointer(vp + vk::PipelineViewportStateCreateInfo_pScissors(w), scissor);
        c.put32(rs, vk::RasterizationStateCreateInfo_type);
        c.put32(rs + vk::PipelineRasterizationStateCreateInfo_rasterizerDiscardEnable(w), spec.discard ? 1 : 0);
        c.put32(rs + vk::PipelineRasterizationStateCreateInfo_cullMode(w), vk::cull_none);
        c.putf(rs + vk::PipelineRasterizationStateCreateInfo_lineWidth(w), 1.0f);  // frontFace: counter-clockwise
        c.put32(ms, vk::MultisampleStateCreateInfo_type);
        c.put32(ms + vk::PipelineMultisampleStateCreateInfo_rasterizationSamples(w), vk::sample_1);
        c.put32(cb, vk::ColorBlendStateCreateInfo_type);
        c.put32(cb + vk::PipelineColorBlendStateCreateInfo_attachmentCount(w), 1);
        c.pointer(cb + vk::PipelineColorBlendStateCreateInfo_pAttachments(w), cba);
        c.put32(cba + vk::PipelineColorBlendAttachmentState_colorWriteMask(w), 0xF);
        if (spec.add) {
            c.put32(cba + vk::PipelineColorBlendAttachmentState_blendEnable(w), 1);
            for (const vk::Offset factor : {vk::PipelineColorBlendAttachmentState_srcColorBlendFactor,
                                            vk::PipelineColorBlendAttachmentState_dstColorBlendFactor,
                                            vk::PipelineColorBlendAttachmentState_srcAlphaBlendFactor,
                                            vk::PipelineColorBlendAttachmentState_dstAlphaBlendFactor}) {
                c.put32(cba + factor(w), kBlendOne);
            }
        }
        c.put32(info, vk::GraphicsPipelineCreateInfo_type);
        c.put32(info + vk::GraphicsPipelineCreateInfo_stageCount(w), count);
        c.pointer(info + vk::GraphicsPipelineCreateInfo_pStages(w), stages);
        c.pointer(info + vk::GraphicsPipelineCreateInfo_pVertexInputState(w), vi);
        c.pointer(info + vk::GraphicsPipelineCreateInfo_pInputAssemblyState(w), ia);
        c.pointer(info + vk::GraphicsPipelineCreateInfo_pTessellationState(w), spec.state ? ts : 0);
        c.pointer(info + vk::GraphicsPipelineCreateInfo_pViewportState(w), vp);
        c.pointer(info + vk::GraphicsPipelineCreateInfo_pRasterizationState(w), rs);
        c.pointer(info + vk::GraphicsPipelineCreateInfo_pMultisampleState(w), ms);
        c.pointer(info + vk::GraphicsPipelineCreateInfo_pColorBlendState(w), cb);
        c.put64(info + vk::GraphicsPipelineCreateInfo_layout(w), layout);
        c.put64(info + vk::GraphicsPipelineCreateInfo_renderPass(w), pass);
        c.put32(info + vk::GraphicsPipelineCreateInfo_basePipelineIndex(w), ~0u);
        const GuestAddr made = c.scratch(8);
        const u32 result = c.call(&VM::impl_vkCreateGraphicsPipelines, {v.device, Handle{0}, u64{1}, info, u64{0}, made});
        std::memcpy(&out, c.host(made), 8);
        c.rewind(mark);
        return result;
    }
    u64 pipeline(const PipelineSpec& spec) {
        u64 made = 0;
        EXPECT_EQ(create(spec, made), 0u);
        return made;
    }

    u64 command(bool secondary = false) { return v.command_buffers(g, m_pool, 1, secondary)[0]; }
    void begin_pass(u64 cmd, u32 contents = vk::subpass_inline) {
        const usize mark = g.mark();
        const GuestAddr info = g.scratch(0x50), clear = g.scratch(16);
        g.put32(info, vk::RenderPassBeginInfo_type);
        g.put64(info + at64(vk::RenderPassBeginInfo_renderPass), pass);
        g.put64(info + at64(vk::RenderPassBeginInfo_framebuffer), framebuffer);
        g.put32(info + at64(vk::RenderPassBeginInfo_renderArea) + 8, kSide);
        g.put32(info + at64(vk::RenderPassBeginInfo_renderArea) + 12, kSide);
        g.put32(info + at64(vk::RenderPassBeginInfo_clearValueCount), 1);
        g.put64(info + at64(vk::RenderPassBeginInfo_pClearValues), clear);
        g.call(&VM::impl_vkCmdBeginRenderPass, {cmd, info, contents});
        g.rewind(mark);
    }
    void end_pass(u64 cmd) { g.call(&VM::impl_vkCmdEndRenderPass, {cmd}); }
    u32 end(u64 cmd) { return g.call(&VM::impl_vkEndCommandBuffer, {cmd}); }
    void bind(u64 cmd, u64 which) { c.call(&VM::impl_vkCmdBindPipeline, {cmd, u64{vk::bind_graphics}, Handle{which}}); }
    void bind_vertices(u64 cmd, u64 buffer, u64 offset) {
        const usize mark = c.mark();
        const GuestAddr handle = c.scratch(8), at = c.scratch(8);
        c.put64(handle, buffer);
        c.put64(at, offset);
        c.call(&VM::impl_vkCmdBindVertexBuffers, {cmd, u64{0}, u64{1}, handle, at});
        c.rewind(mark);
    }
    void bind_indices(u64 cmd, u64 offset, u32 type) {
        c.call(&VM::impl_vkCmdBindIndexBuffer, {cmd, Handle{indices}, Handle{offset}, u64{type}});
    }
    void push(u64 cmd, const Push& values, u64 pipeline_layout = 0) {
        const usize mark = c.mark();
        const GuestAddr data = c.scratch(kPushBytes);
        std::memcpy(c.host(data), &values, kPushBytes);
        c.call(&VM::impl_vkCmdPushConstants, {cmd, Handle{pipeline_layout ? pipeline_layout : layout},
                                              u64{vk::shader_stage_all_graphics}, u64{0}, u64{kPushBytes}, data});
        c.rewind(mark);
    }
    void draw(u64 cmd, u32 count, u32 instances = 1, u32 first = 0, u32 first_instance = 0) {
        c.call(&VM::impl_vkCmdDraw, {cmd, u64{count}, u64{instances}, u64{first}, u64{first_instance}});
    }

    /// Submits @p cmd and returns the target's pixels.
    std::vector<u32> run(u64 cmd) {
        const u64 copy = command();
        EXPECT_EQ(v.begin(g, copy), 0u);
        v.full_barrier(g, copy);
        const usize mark = g.mark();
        const GuestAddr region = g.scratch(0x40);
        g.put32(region + at64(vk::BufferImageCopy_imageSubresource), vk::aspect_color);
        g.put32(region + at64(vk::BufferImageCopy_imageSubresource) + at64(vk::ImageSubresourceLayers_layerCount), 1);
        g.put32(region + at64(vk::BufferImageCopy_imageExtent), kSide);
        g.put32(region + at64(vk::BufferImageCopy_imageExtent) + 4, kSide);
        g.put32(region + at64(vk::BufferImageCopy_imageExtent) + 8, 1);
        g.call(&VM::impl_vkCmdCopyImageToBuffer, {copy, m_target, vk::layout_transfer_src, m_readback, 1, region});
        g.rewind(mark);
        EXPECT_EQ(end(copy), 0u);
        const u64 list[] = {cmd, copy};
        EXPECT_EQ(v.submit(g, list, 0), 0u);
        EXPECT_EQ(v.wait_idle(g), 0u);
        std::vector<u32> pixels(kSide * kSide);
        EXPECT_TRUE(v.memory.read_bytes(mapped + 0x8000, reinterpret_cast<Byte*>(pixels.data()), pixels.size() * 4).is_ok());
        return pixels;
    }
    /// One pass of what @p record records, vertex buffer bound.
    std::vector<u32> render(const std::function<void(u64)>& record) {
        const u64 cmd = command();
        EXPECT_EQ(v.begin(g, cmd), 0u);
        begin_pass(cmd);
        bind_vertices(cmd, vertices, 0);
        record(cmd);
        end_pass(cmd);
        EXPECT_EQ(end(cmd), 0u);
        return run(cmd);
    }
    std::vector<u32> render(u64 which, const Push& values, u32 count) {
        return render([&](u64 cmd) {
            bind(cmd, which);
            push(cmd, values);
            draw(cmd, count);
        });
    }

    VulkanGuest v;
    GuestCaller c;
    GuestThread& g;
    u64 host_memory{0}, vertices{0}, indices{0}, arguments{0};
    GuestAddr mapped{0};
    u64 layout{0}, pass{0}, framebuffer{0};

private:
    std::map<std::string, u64> m_modules;
    u64 m_target{0}, m_readback{0}, m_pool{0};
};

// ---- Shaders ------------------------------------------------------------

/// The control point is its Position.
const std::string kVertex = R"(#version 450
layout(location = 0) in vec4 point;
void main() { gl_Position = point; }
)";

/// @p points control points through; the pushed levels, and patches after
/// the first of a pair add to all but the edge they share.
std::string control(u32 points, const std::string& patch_levels = "") {
    return "#version 450\nlayout(vertices = " + std::to_string(points) + ") out;\n" PUSH R"(
void main() {
    gl_out[gl_InvocationID].gl_Position = gl_in[gl_InvocationID].gl_Position;
    if (gl_InvocationID == 0) {
        gl_TessLevelOuter[0] = p.outer.x;
        gl_TessLevelOuter[1] = p.outer.y;
        gl_TessLevelOuter[2] = p.outer.z;
        gl_TessLevelOuter[3] = p.outer.w;
        gl_TessLevelInner[0] = p.inner.x;
        gl_TessLevelInner[1] = p.inner.y;
)" + patch_levels + "    }\n}\n";
}

std::string evaluation(const std::string& modes, const std::string& body, const std::string& globals = "") {
    return "#version 450\nlayout(" + modes + ") in;\n" PUSH + globals + "void main() {\n" + body + "}\n";
}

/// A patch's surface, computed so that the two patches of a shared edge get
/// the same bits there (`precise`, sums in either order), and moved by a
/// function of the place: an edge two patches divide alike stays closed.
const std::string kTriangleSurface = R"(
    vec3 t = gl_TessCoord;
    precise vec4 at = gl_in[0].gl_Position * t.x + (gl_in[1].gl_Position * t.y + gl_in[2].gl_Position * t.z);
    precise float y = at.y + uintBitsToFloat(p.words.y) * sin(at.x * 3.0);
    gl_Position = vec4(at.x, y, 0.0, 1.0);
)";
const std::string kQuadSurface = R"(
    float u = gl_TessCoord.x, v = gl_TessCoord.y;
    precise vec4 at = (gl_in[0].gl_Position * (1.0 - u) + gl_in[1].gl_Position * u) * (1.0 - v) +
                      (gl_in[3].gl_Position * (1.0 - u) + gl_in[2].gl_Position * u) * v;
    precise float y = at.y + uintBitsToFloat(p.words.y) * sin(at.x * 3.0);
    gl_Position = vec4(at.x, y, 0.0, 1.0);
)";

/// Counts: red front faces, green back faces, alpha both.
const std::string kCount = R"(#version 450
layout(location = 0) out vec4 o;
void main() { o = vec4(gl_FrontFacing ? 1.0 : 0.0, gl_FrontFacing ? 0.0 : 1.0, 0.0, 1.0) / 255.0; }
)";
constexpr u32 kFrontOnce = 0x01000001u, kBackOnce = 0x01000100u;

/// Two triangle patches that share the edge between their second and third
/// points, wound alike, past the target's borders.
const std::vector<std::array<float, 4>> kTrianglePair{{-1.5f, -1.5f, 0, 1}, {1.5f, -1.5f, 0, 1}, {-1.5f, 1.5f, 0, 1},
                                                      {1.5f, 1.5f, 0, 1},   {-1.5f, 1.5f, 0, 1}, {1.5f, -1.5f, 0, 1}};

/// Four quad patches around a point off the centre.
std::vector<std::array<float, 4>> quad_ring() {
    constexpr float grid[3][3][2] = {{{-1.5f, -1.5f}, {0.2f, -1.4f}, {1.5f, -1.5f}},
                                     {{-1.4f, -0.3f}, {0.13f, 0.21f}, {1.4f, -0.1f}},
                                     {{-1.5f, 1.5f}, {-0.3f, 1.4f}, {1.5f, 1.5f}}};
    std::vector<std::array<float, 4>> out;
    for (u32 y = 0; y < 2; ++y) {
        for (u32 x = 0; x < 2; ++x) {
            for (const auto [dx, dy] : {std::pair{0u, 0u}, {1u, 0u}, {1u, 1u}, {0u, 1u}}) {
                out.push_back({grid[y + dy][x + dx][0], grid[y + dy][x + dx][1], 0, 1});
            }
        }
    }
    return out;
}

void expect_all(const std::vector<u32>& pixels, u32 value) {
    u32 wrong = 0;
    for (u32 i = 0; i < pixels.size(); ++i) {
        if (pixels[i] == value) continue;
        if (wrong++ < 4) {
            ADD_FAILURE() << "pixel " << i % kSide << ", " << i / kSide << std::hex << ": " << pixels[i] << " not " << value;
        }
    }
    EXPECT_EQ(wrong, 0u);
}
/// Every pixel @p expected names has its value, every other is 0.
void expect_only(const std::vector<u32>& pixels, const std::map<u32, u32>& expected) {
    u32 wrong = 0;
    for (u32 i = 0; i < pixels.size(); ++i) {
        const auto found = expected.find(i);
        const u32 value = found == expected.end() ? 0 : found->second;
        if (pixels[i] == value) continue;
        if (wrong++ < 8) {
            ADD_FAILURE() << "pixel " << i % kSide << ", " << i / kSide << std::hex << ": " << pixels[i] << " not " << value;
        }
    }
    EXPECT_EQ(wrong, 0u);
}

class VulkanTessellation : public ::testing::TestWithParam<bool> {
protected:
    void SetUp() override {
        if (!::vitreo::graphics::MetalDevice::instance().available()) GTEST_SKIP() << "no Metal device";
    }
};
INSTANTIATE_TEST_SUITE_P(Guests, VulkanTessellation, ::testing::Bool(),
                         [](const auto& guest) { return guest.param ? "X64" : "X86"; });

// ---- Domains, spacings, orders ------------------------------------------

TEST_P(VulkanTessellation, NeighbouringPatchesCoverEachPixelOnce) {
    Scene s(GetParam());
    // Levels: outer, inner; the second patch's own are larger. A level of 1
    // beside a larger one puts the first inner ring right behind an edge that
    // is divided another way: such a patch is left flat, as a bend would fold
    // it.
    const std::array<u32, 4> bent{0, std::bit_cast<u32>(0.03f), 0, 0};
    const std::vector<Push> levels{{{1, 1, 1, 1}, {1, 1}},
                                   {{2.5f, 4.5f, 2.5f, 4.5f}, {3.4f, 2.6f}, {}, bent},
                                   {{7.3f, 1, 7.3f, 1}, {1, 9.5f}},
                                   {{64, 33.5f, 64, 33.5f}, {64, 64}, {}, bent},
                                   {{100, 0.25f, 100, 0.25f}, {0, -3}}};  // clamped to 64 and to 1 (or 2)
    for (const bool quads : {false, true}) {
        s.points(quads ? quad_ring() : kTrianglePair);
        const std::string more = quads ? "if (gl_PrimitiveID % 2 == 1) { gl_TessLevelInner[0] += 2.3; }\n"
                                       : "if (gl_PrimitiveID == 1) { gl_TessLevelOuter[1] += 1.7; "
                                         "gl_TessLevelOuter[2] += 3.1; gl_TessLevelInner[0] += 2.3; }\n";
        for (const char* const spacing : {"equal_spacing", "fractional_even_spacing", "fractional_odd_spacing"}) {
            for (const bool clockwise : {false, true}) {
                const std::string modes =
                    std::string(quads ? "quads, " : "triangles, ") + spacing + (clockwise ? ", cw" : ", ccw");
                PipelineSpec spec{kVertex, control(quads ? 4 : 3, more),
                                  evaluation(modes, quads ? kQuadSurface : kTriangleSurface), "", kCount, quads ? 4u : 3u};
                spec.add = true;
                const u64 pipeline = s.pipeline(spec);
                ASSERT_NE(pipeline, 0u) << modes;
                for (usize i = 0; i < levels.size(); ++i) {
                    SCOPED_TRACE(modes + " levels " + std::to_string(i));
                    // The patches' (u, v) are oriented as the framebuffer's
                    // (x, y): with the origin upper left, counter-clockwise
                    // triangles are front faces (frontFace is
                    // counter-clockwise).
                    expect_all(s.render(pipeline, levels[i], quads ? 16 : 6), clockwise ? kBackOnce : kFrontOnce);
                }
            }
        }
    }
}

TEST_P(VulkanTessellation, ALowerLeftOriginTurnsTheVertexOrder) {
    Scene s(GetParam());
    for (const bool quads : {false, true}) {
        s.points(quads ? quad_ring() : kTrianglePair);
        for (const u32 origin : {vk::tessellation_domain_origin_upper_left, vk::tessellation_domain_origin_lower_left}) {
            for (const bool clockwise : {false, true}) {
                PipelineSpec spec{kVertex, control(quads ? 4 : 3),
                                  evaluation(std::string(quads ? "quads" : "triangles") + (clockwise ? ", cw" : ", ccw"),
                                             quads ? kQuadSurface : kTriangleSurface),
                                  "", kCount, quads ? 4u : 3u};
                spec.origin = origin;
                spec.add = true;
                const bool front = clockwise == (origin == vk::tessellation_domain_origin_lower_left);
                SCOPED_TRACE(origin * 4 + quads * 2 + clockwise);
                expect_all(s.render(s.pipeline(spec), {{3, 3, 3, 3}, {3, 3}}, quads ? 16 : 6),
                           front ? kFrontOnce : kBackOnce);
            }
        }
    }
}

/// Pixel (4 + 24 x, 4 + 24 y) for x, y in [0, 1].
const std::string kPlace = R"(
vec4 place(vec2 at) { return vec4((4.5 + 24.0 * at) / 16.0 - 1.0, 0.0, 1.0); }
)";
u32 pixel_at(u32 x, u32 y) { return (4 + y) * kSide + 4 + x; }

TEST_P(VulkanTessellation, PointModeMakesEachVertexOnce) {
    Scene s(GetParam());
    s.points({{0, 0, 0, 1}, {0, 0, 0, 1}, {0, 0, 0, 1}, {0, 0, 0, 1}});
    const std::string body = "    gl_Position = place(gl_TessCoord.xy);\n    gl_PointSize = 1.0;\n";
    PipelineSpec quads{kVertex, control(4), evaluation("quads, equal_spacing, point_mode", body, kPlace), "", kCount, 4};
    quads.add = true;
    std::map<u32, u32> expected;
    for (u32 y = 0; y <= 4; ++y) {
        for (u32 x = 0; x <= 4; ++x) expected[pixel_at(6 * x, 6 * y)] = kFrontOnce;
    }
    expect_only(s.render(s.pipeline(quads), {{4, 4, 4, 4}, {4, 4}}, 4), expected);
    PipelineSpec triangles{kVertex, control(3), evaluation("triangles, equal_spacing, point_mode", body, kPlace), "",
                           kCount, 3};
    triangles.add = true;
    // Outer edges in 4; the first inner triangle's corners where the
    // perpendiculars at 1/4 of two edges meet, (2/3, 1/6, 1/6), its edges in
    // 2; then the centre.
    expected.clear();
    for (const auto [x, y] : std::initializer_list<std::pair<u32, u32>>{
             {0, 0}, {6, 0}, {12, 0}, {18, 0}, {24, 0}, {0, 6}, {0, 12}, {0, 18}, {0, 24}, {18, 6}, {12, 12}, {6, 18},
             {4, 4}, {16, 4}, {4, 16}, {10, 4}, {4, 10}, {10, 10}, {8, 8}}) {
        expected[pixel_at(x, y)] = kFrontOnce;
    }
    expect_only(s.render(s.pipeline(triangles), {{4, 4, 4, 0}, {4, 0}}, 3), expected);
}

TEST_P(VulkanTessellation, IsolinesLeaveOutTheLastLine) {
    Scene s(GetParam());
    s.points({{0, 0, 0, 1}});
    // The first outer level says how many lines, always equally spaced.
    for (const char* const spacing : {"equal_spacing", "fractional_odd_spacing"}) {
        PipelineSpec spec{kVertex, control(1),
                          evaluation(std::string("isolines, ") + spacing,
                                     "    gl_Position = vec4(gl_TessCoord.x * 3.0 - 1.5, place(gl_TessCoord.yy).y, 0.0, 1.0);\n",
                                     kPlace),
                          "", kCount, 1};
        const auto pixels = s.render(s.pipeline(spec), {{3.2f, 3, 0, 0}, {0, 0}}, 1);
        std::map<u32, u32> expected;
        for (const u32 y : {0u, 6u, 12u, 18u}) {
            for (u32 x = 0; x < kSide; ++x) expected[(4 + y) * kSide + x] = kFrontOnce;
        }
        SCOPED_TRACE(spacing);
        expect_only(pixels, expected);
    }
}

TEST_P(VulkanTessellation, APatchWithoutARelevantOuterLevelIsDiscarded) {
    Scene s(GetParam());
    constexpr float kNaN = std::numeric_limits<float>::quiet_NaN();
    struct Case {
        std::array<float, 4> outer;
        std::array<bool, 3> drawn;  // triangles, quads, isolines
    };
    const Case cases[] = {{{1, 1, 1, 1}, {true, true, true}},     {{0, 1, 1, 1}, {false, false, false}},
                          {{1, -2, 1, 1}, {false, false, false}}, {{1, 1, kNaN, 1}, {false, false, true}},
                          {{1, 1, 1, 0}, {true, false, true}},    {{1, 1, 0, kNaN}, {false, false, true}},
                          {{kNaN, 1, 1, 1}, {false, false, false}}};
    const std::string full = "    gl_Position = vec4(gl_TessCoord.xy * 4.0 - 1.0, 0.0, 1.0);\n";
    const std::string line = "    gl_Position = vec4(gl_TessCoord.x * 3.0 - 1.5, 1.0 / 32.0, 0.0, 1.0);\n";
    s.points({{0, 0, 0, 1}});
    const char* const domains[] = {"triangles", "quads", "isolines"};
    for (const bool points : {false, true}) {  // Metal's tessellator, and the compute one
        for (u32 d = 0; d < 3; ++d) {
            const std::string modes = std::string(domains[d]) + (points ? ", point_mode" : "");
            const std::string body =
                points ? "    gl_Position = vec4(1.0 / 32.0, 1.0 / 32.0, 0.0, 1.0);\n    gl_PointSize = 1.0;\n"
                       : d == 2 ? line : full;
            const u64 pipeline = s.pipeline({kVertex, control(1), evaluation(modes, body), "", kCount, 1});
            for (const Case& c : cases) {
                // Inner levels never discard.
                const auto pixels = s.render(pipeline, {c.outer, {0, -1}}, 1);
                const bool drawn = pixels[16 * kSide + 16] != 0;
                EXPECT_EQ(drawn, c.drawn[d]) << modes << " " << c.outer[0] << " " << c.outer[1] << " " << c.outer[2]
                                             << " " << c.outer[3];
            }
        }
    }
}

// ---- Interfaces ---------------------------------------------------------

TEST_P(VulkanTessellation, ControlOutputsReachOtherInvocationsAndTheEvaluationShader) {
    Scene s(GetParam());
    std::vector<std::array<float, 4>> points;
    for (u32 i = 0; i < 10; ++i) points.push_back({static_cast<float>(i + 1), 0, 0, 1});
    s.points(points);
    const std::string vs = R"(#version 450
layout(location = 0) in vec4 point;
layout(location = 1, component = 1) out float v_value;
layout(location = 5) flat out uvec2 v_ids;
void main() {
    gl_Position = point;
    v_value = point.x * 2.0;
    v_ids = uvec2(gl_VertexIndex, gl_InstanceIndex);
}
)";
    // Five points in, four out. After the barrier each invocation reads its
    // neighbour's output, and the last the levels the first wrote.
    const std::string tcs = R"(#version 450
layout(vertices = 4) out;
layout(location = 1, component = 1) in float v_value[];
layout(location = 5) flat in uvec2 v_ids[];
layout(location = 0) out vec4 c_own[];
layout(location = 2) out float c_next[];
layout(location = 3) patch out vec4 c_sum;
layout(location = 4) patch out uint c_ids[2];
layout(location = 6) patch out Block { float level; mat2 m; } c_block;
void main() {
    c_own[gl_InvocationID] = vec4(v_value[gl_InvocationID], v_value[4], gl_in[gl_InvocationID].gl_Position.x, 0.0);
    gl_out[gl_InvocationID].gl_Position = gl_in[gl_InvocationID + 1].gl_Position;
    if (gl_InvocationID == 0) gl_TessLevelOuter = float[4](1.0, 1.0, 1.0, 1.0);
    barrier();
    c_next[gl_InvocationID] = c_own[(gl_InvocationID + 1) % 4].x * 10.0;
    if (gl_InvocationID == 0) {
        c_sum = c_own[0] + c_own[1] + c_own[2] + c_own[3];
        c_ids[0] = uint(gl_PatchVerticesIn);
        c_ids[1] = v_ids[0].x;
        gl_TessLevelInner[0] = gl_TessLevelOuter[2] + 1.0;
        gl_TessLevelInner[1] = 1.0;
    }
    if (gl_InvocationID == 3) {
        c_block.level = gl_TessLevelOuter[3] + 6.0;
        c_block.m = mat2(1.0, 2.0, 3.0, gl_out[2].gl_Position.x);
    }
}
)";
    const std::string tes = R"(#version 450
layout(quads) in;
layout(location = 0) in vec4 c_own[];
layout(location = 2) in float c_next[];
layout(location = 3) patch in vec4 c_sum;
layout(location = 4) patch in uint c_ids[2];
layout(location = 6) patch in Block { float level; mat2 m; } c_block;
layout(location = 0) flat out uvec4 t_a;
layout(location = 1) flat out uvec4 t_b;
layout(location = 2) flat out uvec4 t_c;
void main() {
    t_a = uvec4(c_sum.xyz, uint(c_next[3]));
    t_b = uvec4(c_own[2].x, c_ids[0], c_ids[1], uint(gl_PatchVerticesIn));
    t_c = uvec4(uint(c_block.level), uint(c_block.m[1][1]), uint(gl_TessLevelInner[0] * 10.0 + gl_TessLevelOuter[1]),
                uint(gl_in[3].gl_Position.x));
    gl_Position = vec4(gl_TessCoord.x * 2.0 - 1.0, float(gl_PrimitiveID) + gl_TessCoord.y - 1.0, 0.0, 1.0);
}
)";
    const std::string fs = R"(#version 450
layout(location = 0) flat in uvec4 t_a;
layout(location = 1) flat in uvec4 t_b;
layout(location = 2) flat in uvec4 t_c;
layout(location = 0) out vec4 o;
void main() {
    uint column = uint(gl_FragCoord.x) / 8u;
    o = vec4(column == 0u ? t_a : column == 1u ? t_b : column == 2u ? t_c : uvec4(gl_PrimitiveID + 1)) / 255.0;
}
)";
    const auto pixels = s.render(s.pipeline({vs, tcs, tes, "", fs, 5}), {}, 10);
    const auto value = [](u32 r, u32 g, u32 b, u32 a) { return r | g << 8 | b << 16 | a << 24; };
    for (u32 patch = 0; patch < 2; ++patch) {
        SCOPED_TRACE(patch);
        const u32 n = patch * 5, row = (patch * 16 + 8) * kSide;
        // v_value of point i is 2 (i + 1).
        const auto v = [&](u32 i) { return 2 * (n + i + 1); };
        EXPECT_EQ(pixels[row + 4], value(v(0) + v(1) + v(2) + v(3), 4 * v(4), (v(0) + v(1) + v(2) + v(3)) / 2, v(0) * 10));
        EXPECT_EQ(pixels[row + 12], value(v(2), 5, n, 4));
        EXPECT_EQ(pixels[row + 20], value(7, n + 4, 21, n + 5));
        EXPECT_EQ(pixels[row + 28], value(patch + 1, patch + 1, patch + 1, patch + 1));
    }
}

/// An interface variable read or written as one value: a structure with an
/// array in it, one vertex's array, every vertex's arrays at once.
TEST_P(VulkanTessellation, WholeArraysAndStructuresAreValues) {
    Scene s(GetParam());
    const std::string item = "struct Item { vec4 a; float b[2]; };\n";
    const std::string vs = "#version 450\n" + item + R"(layout(location = 0) out Item v_item;
void main() {
    float i = float(gl_VertexIndex);
    v_item = Item(vec4(i, i + 1.0, 0.0, 0.0), float[2](i + 2.0, i + 3.0));
}
)";
    const std::string tcs = "#version 450\nlayout(vertices = 3) out;\n" + item + R"(layout(location = 0) in Item v_item[];
layout(location = 0) out Item c_item[];
layout(location = 3) out float c_pair[][2];
layout(location = 5) patch out vec4 c_got;
void main() {
    Item mine = v_item[gl_InvocationID];
    c_item[gl_InvocationID] = mine;
    c_pair[gl_InvocationID] = mine.b;
    barrier();
    if (gl_InvocationID == 0) {
        float all[3][2] = c_pair;
        Item last = c_item[2];
        float sum = 0.0;
        for (int i = 0; i < 3; ++i) sum += all[i][0] + all[i][1] * 10.0;
        c_got = vec4(sum, last.a.y, last.b[1], 0.0);
        gl_TessLevelOuter = float[4](1.0, 1.0, 1.0, 1.0);
        gl_TessLevelInner = float[2](1.0, 1.0);
    }
}
)";
    const std::string tes = "#version 450\nlayout(quads) in;\n" + item + R"(layout(location = 0) in Item c_item[];
layout(location = 3) in float c_pair[][2];
layout(location = 5) patch in vec4 c_got;
layout(location = 0) flat out uvec4 t_got;
void main() {
    Item one = c_item[1];
    float pair[2] = c_pair[2];
    t_got = uvec4(c_got.xyz, one.a.x * 50.0 + one.b[0] * 10.0 + pair[1]);
    gl_Position = vec4(gl_TessCoord.xy * 2.0 - 1.0, 0.0, 1.0);
}
)";
    const std::string gs = R"(#version 450
layout(triangles) in;
layout(triangle_strip, max_vertices = 3) out;
layout(location = 0) flat in uvec4 t_got[];
layout(location = 0) flat out uvec4 g_got;
void main() {
    for (int i = 0; i < 3; ++i) { gl_Position = gl_in[i].gl_Position; g_got = t_got[i]; EmitVertex(); }
}
)";
    const std::string fs = R"(#version 450
layout(location = 0) flat in uvec4 got;
layout(location = 0) out vec4 o;
void main() { o = vec4(got) / 255.0; }
)";
    // Vertex i holds i, i + 1 and the pair i + 2, i + 3.
    const u32 expected = ((2 + 3 + 4) + 10 * (3 + 4 + 5)) | 3u << 8 | 5u << 16 | u32{50 + 3 * 10 + 5} << 24;
    for (const std::string& geometry : {std::string(), gs}) {
        SCOPED_TRACE(geometry.empty() ? "tessellator" : "geometry shader");
        const auto pixels = s.render(s.pipeline({vs, tcs, tes, geometry, fs, 3}), {}, 3);
        EXPECT_EQ(std::count(pixels.begin(), pixels.end(), expected), static_cast<std::ptrdiff_t>(pixels.size()));
    }
}

TEST_P(VulkanTessellation, ClipDistancesOfTheEvaluationShaderClip) {
    Scene s(GetParam());
    s.points({{0, 0, 0, 1}});
    const std::string body = "    gl_Position = vec4(gl_TessCoord.xy * 2.0 - 1.0, 0.0, 1.0);\n"
                             "    gl_ClipDistance[0] = gl_Position.x;\n    gl_ClipDistance[1] = 0.5 - gl_Position.y;\n";
    const std::string block = "out gl_PerVertex { vec4 gl_Position; float gl_ClipDistance[2]; };\n";
    PipelineSpec spec{kVertex, control(1), evaluation("quads", body, block), "", kCount, 1};
    spec.add = true;
    const auto pixels = s.render(s.pipeline(spec), {{5, 5, 5, 5}, {5, 5}}, 1);
    std::map<u32, u32> expected;
    for (u32 y = 0; y < 24; ++y) {
        for (u32 x = 16; x < kSide; ++x) expected[y * kSide + x] = kFrontOnce;
    }
    expect_only(pixels, expected);
}

TEST_P(VulkanTessellation, SpecializationConstantsReachTheControlShader) {
    Scene s(GetParam());
    s.points({{0, 0, 0, 1}});
    const std::string tcs = R"(#version 450
layout(vertices = 1) out;
layout(constant_id = 0) const uint kPoints = 1;
void main() {
    gl_TessLevelOuter = float[4](float(kPoints), 1.0, float(kPoints), 1.0);
    gl_TessLevelInner = float[2](1.0, 1.0);
}
)";
    const std::string body = "    gl_Position = place(gl_TessCoord.xy);\n    gl_PointSize = 1.0;\n";
    PipelineSpec spec{kVertex, tcs, evaluation("quads, equal_spacing, point_mode", body, kPlace), "", kCount, 1};
    for (const u32 count : {2u, 4u}) {
        spec.constant = count;
        const auto pixels = s.render(s.pipeline(spec), {}, 1);
        for (u32 i = 0; i <= count; ++i) EXPECT_NE(pixels[pixel_at(0, 24 / count * i)], 0u) << count << " " << i;
        EXPECT_EQ(pixels[pixel_at(0, 6)] != 0, count == 4);
    }
}

// ---- Draws --------------------------------------------------------------

/// How the stages after the control shader run: Metal's tessellator, the
/// compute one before a vertex function, and before a geometry shader.
enum class Route { Patch, Points, Lines, Geometry };
constexpr Route kRoutes[] = {Route::Patch, Route::Points, Route::Lines, Route::Geometry};

/// Patches of two control points, each a 4 x 4 cell: the column its
/// PrimitiveId, the row words.x + 2 * DrawIndex + the instance of the draw.
/// The colour is its two vertices' VertexIndex + 1, InstanceIndex + 1, and
/// 16 * PrimitiveId + DrawIndex + 1.
PipelineSpec cells(Route route) {
    const std::string vs = R"(#version 450
#extension GL_ARB_shader_draw_parameters : require
layout(location = 0) in vec4 point;
layout(location = 0) flat out uvec4 v_ids;
layout(location = 1) out float v_x;
void main() {
    v_ids = uvec4(gl_VertexIndex, gl_InstanceIndex, gl_InstanceIndex - gl_BaseInstanceARB, gl_DrawIDARB);
    v_x = point.x;
    gl_Position = vec4(0.0, 0.0, 0.0, 1.0);
}
)";
    // The vertex buffer's x is the VertexIndex too: a wrong fetch shows.
    const std::string tcs = R"(#version 450
layout(vertices = 1) out;
layout(location = 0) flat in uvec4 v_ids[];
layout(location = 1) in float v_x[];
layout(location = 0) patch out uvec4 c_colour;
layout(location = 1) patch out uvec2 c_cell;
)" PUSH R"(void main() {
    c_colour = uvec4(v_ids[0].x, uint(v_x[1]), v_ids[0].y, uint(gl_PrimitiveID) * 16u + v_ids[1].w) + 1u;
    c_cell = uvec2(gl_PrimitiveID, p.words.x + 2u * v_ids[0].w + v_ids[1].z);
    gl_TessLevelOuter = float[4](1.0, 1.0, 1.0, 1.0);
    gl_TessLevelInner = float[2](1.0, 1.0);
}
)";
    // The patch and geometry forms fill the cell; points and lines show in
    // its second row and column.
    const std::string globals = R"(
layout(location = 0) patch in uvec4 c_colour;
layout(location = 1) patch in uvec2 c_cell;
layout(location = 0) flat out uvec4 t_colour;
vec4 at(vec2 pixel) { return vec4((vec2(c_cell) * 4.0 + pixel) / 16.0 - 1.0, 0.0, 1.0); }
)";
    const std::string gs = R"(#version 450
layout(triangles) in;
layout(triangle_strip, max_vertices = 3) out;
layout(location = 0) flat in uvec4 t_colour[];
layout(location = 0) flat out uvec4 g_colour;
void main() {
    for (int i = 0; i < 3; ++i) {
        gl_Position = gl_in[i].gl_Position;
        g_colour = t_colour[i];
        EmitVertex();
    }
}
)";
    const std::string fs = R"(#version 450
layout(location = 0) flat in uvec4 colour;
layout(location = 0) out vec4 o;
void main() { o = vec4(colour) / 255.0; }
)";
    PipelineSpec spec{vs, tcs, "", "", fs, 2};
    const std::string fill = "    t_colour = c_colour;\n    gl_Position = at(gl_TessCoord.xy * 4.0);\n";
    switch (route) {
    case Route::Patch: spec.tes = evaluation("quads", fill, globals); break;
    case Route::Geometry:
        spec.tes = evaluation("quads", fill, globals);
        spec.gs = gs;
        break;
    case Route::Points:
        spec.tes = evaluation("quads, point_mode", "    t_colour = c_colour;\n    gl_Position = at(vec2(1.5));\n"
                                                   "    gl_PointSize = 1.0;\n", globals);
        break;
    case Route::Lines:
        spec.tes = evaluation("isolines", "    t_colour = c_colour;\n    gl_Position = at(vec2(gl_TessCoord.x * 4.0, 1.5));\n",
                              globals);
        break;
    }
    return spec;
}

/// What one draw of a cell pipeline must show: cells[row * 8 + column].
using Cells = std::map<u32, u32>;
void add_draw(Cells& expected, u32 row, u32 draw, const std::vector<u32>& vertices, u32 instances, u32 first_instance) {
    for (u32 instance = 0; instance < instances; ++instance) {
        for (u32 patch = 0; patch < vertices.size() / 2; ++patch) {
            expected[(row + 2 * draw + instance) * 8 + patch] =
                (vertices[2 * patch] + 1) | (vertices[2 * patch + 1] + 1) << 8 | (first_instance + instance + 1) << 16 |
                (patch * 16 + draw + 1) << 24;
        }
    }
}
void expect_cells(const std::vector<u32>& pixels, const Cells& expected) {
    for (u32 cell = 0; cell < 64; ++cell) {
        const auto found = expected.find(cell);
        const u32 at = (cell / 8 * 4 + 1) * kSide + cell % 8 * 4 + 1;
        EXPECT_EQ(pixels[at], found == expected.end() ? 0 : found->second)
            << "row " << cell / 8 << " column " << cell % 8 << std::hex << ": " << pixels[at];
    }
}
std::vector<u32> range(u32 first, u32 count) {
    std::vector<u32> out(count);
    for (u32 i = 0; i < count; ++i) out[i] = first + i;
    return out;
}

TEST_P(VulkanTessellation, EveryDrawCommandNumbersVerticesInstancesPatchesAndDraws) {
    Scene s(GetParam());
    std::vector<std::array<float, 4>> points;
    for (u32 i = 0; i < 200; ++i) points.push_back({static_cast<float>(i), 0, 0, 1});
    s.points(points);
    std::vector<u16> narrow(64);
    std::vector<u32> wide(64);
    for (u32 i = 0; i < 64; ++i) narrow[i] = static_cast<u16>(63 - i), wide[i] = (i * 7) % 64;
    s.write(s.index_data(), narrow);
    s.write(s.index_data() + 0x800, wide);
    // VkDrawIndirectCommand and VkDrawIndexedIndirectCommand, 32 bytes apart;
    // each kind's third is past its count.
    s.write(s.argument_data(), std::vector<u32>{5, 2, 9, 3, 0, 0, 0, 0,  0, 1, 0, 0, 0, 0, 0, 0,  6, 1, 40, 7, 0, 0, 0, 0});
    s.write(s.argument_data() + 0x100, std::vector<u32>{4, 1, 3, 20, 1, 0, 0, 0,  7, 2, 8, ~0u - 1, 0, 0, 0, 0,
                                                        6, 1, 0, 0, 9, 0, 0, 0});
    s.write(s.argument_data() + 0x200, std::vector<u32>{2, 7});  // draw counts
    const auto indexed = [](const auto& indices, u32 first, u32 count, u32 offset) {
        std::vector<u32> out;
        for (u32 i = 0; i < count; ++i) out.push_back(static_cast<u32>(indices[first + i]) + offset);
        return out;
    };
    const Handle arguments{s.arguments};
    for (const Route route : kRoutes) {
        SCOPED_TRACE(static_cast<u32>(route));
        const u64 pipeline = s.pipeline(cells(route));
        ASSERT_NE(pipeline, 0u);
        const auto show = [&](const Cells& expected, const std::function<void(u64)>& record) {
            expect_cells(s.render([&](u64 cmd) {
                             s.bind(cmd, pipeline);
                             s.push(cmd, {});
                             record(cmd);
                         }), expected);
        };
        Cells expected;
        // vkCmdDraw: 7 vertices are 3 patches and one left over; an empty
        // draw, and one with less than a patch, draw nothing.
        add_draw(expected, 0, 0, range(3, 7), 2, 5);
        add_draw(expected, 4, 0, range(0, 2), 1, 0);
        show(expected, [&](u64 cmd) {
            s.draw(cmd, 7, 2, 3, 5);
            s.push(cmd, {{}, {}, {}, {4}});
            s.draw(cmd, 0);
            s.draw(cmd, 4, 0);
            s.draw(cmd, 1);
            s.draw(cmd, 2);
        });
        // vkCmdDrawIndexed: 16 and 32 bit indices, firstIndex, vertexOffset.
        expected.clear();
        add_draw(expected, 0, 0, indexed(narrow, 2, 5, 100), 1, 1);
        add_draw(expected, 1, 0, indexed(wide, 4 + 9, 8, 0), 3, 0);
        show(expected, [&](u64 cmd) {
            s.bind_indices(cmd, 0, vk::index_type_uint16);
            s.c.call(&VM::impl_vkCmdDrawIndexed, {cmd, u64{5}, u64{1}, u64{2}, u64{100}, u64{1}});
            s.push(cmd, {{}, {}, {}, {1}});
            s.bind_indices(cmd, 0x800 + 16, vk::index_type_uint32);
            s.c.call(&VM::impl_vkCmdDrawIndexed, {cmd, u64{8}, u64{3}, u64{9}, u64{0}, u64{0}});
        });
        // vkCmdDrawIndirect of all three, then of the third alone.
        expected.clear();
        add_draw(expected, 0, 0, range(9, 5), 2, 3);
        add_draw(expected, 0, 2, range(40, 6), 1, 7);
        add_draw(expected, 7, 0, range(40, 6), 1, 7);
        show(expected, [&](u64 cmd) {
            s.c.call(&VM::impl_vkCmdDrawIndirect, {cmd, arguments, Handle{0}, u64{3}, u64{32}});
            s.push(cmd, {{}, {}, {}, {7}});
            s.c.call(&VM::impl_vkCmdDrawIndirect, {cmd, arguments, Handle{64}, u64{1}, u64{0}});
        });
        // vkCmdDrawIndexedIndirect: vertexOffset is signed.
        expected.clear();
        add_draw(expected, 0, 0, indexed(narrow, 3, 4, 20), 1, 1);
        add_draw(expected, 0, 1, indexed(narrow, 8, 7, ~0u - 1), 2, 0);
        show(expected, [&](u64 cmd) {
            s.bind_indices(cmd, 0, vk::index_type_uint16);
            s.c.call(&VM::impl_vkCmdDrawIndexedIndirect, {cmd, arguments, Handle{0x100}, u64{2}, u64{32}});
        });
        // The counts in a buffer: 2 of at most 3, then 7 of at most 1.
        expected.clear();
        add_draw(expected, 0, 0, range(9, 5), 2, 3);
        add_draw(expected, 4, 0, indexed(narrow, 3, 4, 20), 1, 1);
        show(expected, [&](u64 cmd) {
            s.c.call(&VM::impl_vkCmdDrawIndirectCount,
                     {cmd, arguments, Handle{0}, arguments, Handle{0x200}, u64{3}, u64{32}});
            s.push(cmd, {{}, {}, {}, {4}});
            s.bind_indices(cmd, 0, vk::index_type_uint16);
            s.c.call(&VM::impl_vkCmdDrawIndexedIndirectCount,
                     {cmd, arguments, Handle{0x100}, arguments, Handle{0x204}, u64{1}, u64{32}});
        });
    }
}

/// Every vertex covers the pixel (VertexIndex, words.x) in its attribute.
std::string pixel_vertex(const std::string& position) {
    return "#version 450\nlayout(location = 0) in vec4 point;\nlayout(location = 0) out vec4 v;\n" PUSH
           "void main() {\n    vec2 pixel = vec2(gl_VertexIndex, p.words.x);\n    v = point;\n"
           "    gl_PointSize = 1.0;\n    gl_Position = " + position + ";\n}\n";
}
/// A point's pixel as two triangles.
const std::string kPixelQuad = R"(#version 450
layout(points) in;
layout(triangle_strip, max_vertices = 4) out;
layout(location = 0) in vec4 v[];
layout(location = 0) out vec4 g;
void main() {
    for (int i = 0; i < 4; ++i) {
        gl_Position = vec4((gl_in[0].gl_Position.xy + vec2(i & 1, i >> 1)) / 16.0 - 1.0, 0.0, 1.0);
        g = v[0];
        EmitVertex();
    }
}
)";
const std::string kAttributeColour = R"(#version 450
layout(location = 0) in vec4 v;
layout(location = 0) out vec4 o;
void main() { o = v; }
)";

TEST_P(VulkanTessellation, AGeometryStageDrawsAfterTheKernelsThatExpandIt) {
    // A draw with a geometry shader and no tessellation: every command, each
    // on a row of its own. The rasterized pass reads what compute kernels
    // wrote for it, an indirect draw's the longest ones.
    Scene s(GetParam(), false);
    std::vector<std::array<float, 4>> points;
    for (u32 i = 0; i < kSide; ++i) points.push_back({static_cast<float>(i + 1) / 255.0f, 0.2f, 0.4f, 1.0f});
    s.points(points);
    std::vector<u16> indices(kSide);
    for (u32 i = 0; i < kSide; ++i) indices[i] = static_cast<u16>(kSide - 1 - i);
    s.write(s.index_data(), indices);
    s.write(s.argument_data(), std::vector<u32>{kSide, 1, 0, 0});            // VkDrawIndirectCommand
    s.write(s.argument_data() + 0x100, std::vector<u32>{kSide, 1, 0, 0, 0});  // VkDrawIndexedIndirectCommand
    s.write(s.argument_data() + 0x200, std::vector<u32>{1});                 // a draw count
    PipelineSpec spec{pixel_vertex("vec4(pixel, 0.0, 1.0)"), "", "", kPixelQuad, kAttributeColour};
    spec.topology = vk::topology_point_list;
    const u64 pipeline = s.pipeline(spec);
    ASSERT_NE(pipeline, 0u);
    const Handle arguments{s.arguments};
    for (u32 round = 0; round < 4; ++round) {
        SCOPED_TRACE(round);
        const auto pixels = s.render([&](u64 cmd) {
            s.bind(cmd, pipeline);
            s.bind_indices(cmd, 0, vk::index_type_uint16);
            for (u32 row = 0; row < 10; ++row) {
                s.push(cmd, {{}, {}, {}, {row}});
                switch ((row + round) % 5) {
                case 0: s.draw(cmd, kSide); break;
                case 1:
                    s.c.call(&VM::impl_vkCmdDrawIndexed, {cmd, u64{kSide}, u64{1}, u64{0}, u64{0}, u64{0}});
                    break;
                case 2: s.c.call(&VM::impl_vkCmdDrawIndirect, {cmd, arguments, Handle{0}, u64{1}, u64{16}}); break;
                case 3:
                    s.c.call(&VM::impl_vkCmdDrawIndexedIndirect, {cmd, arguments, Handle{0x100}, u64{1}, u64{20}});
                    break;
                default:
                    s.c.call(&VM::impl_vkCmdDrawIndirectCount,
                             {cmd, arguments, Handle{0}, arguments, Handle{0x200}, u64{1}, u64{16}});
                }
            }
        });
        std::map<u32, u32> expected;
        for (u32 row = 0; row < 10; ++row) {
            for (u32 i = 0; i < kSide; ++i) expected[row * kSide + i] = (i + 1) | 51u << 8 | 102u << 16 | 255u << 24;
        }
        expect_only(pixels, expected);
    }
}

TEST_P(VulkanTessellation, AVertexPastItsRangeReadsTheFixedValueOnEveryRoute) {
    // Spec "Robust Buffer Access": a vertex input read outside the bound range
    // may give (0, 0, 0, 1). A vertex buffer binding is never null here and
    // never empty (VUID-vkCmdBindVertexBuffers-pBuffers-04001, -pOffsets-00626:
    // the offset is less than the size), but its bytes may hold no whole
    // vertex. The buffer ends where its memory does.
    Scene s(GetParam(), true, true);
    constexpr u64 kBytes = 0x4000;
    GuestAddr at = 0;
    const u64 memory = s.v.host_memory(kBytes, at);
    const u64 tail = s.v.buffer(kBytes, vk::buffer_vertex_usage, memory, 0);
    s.write(s.index_data(), std::vector<u16>{3, 1, 0, 2});
    s.write(s.argument_data(), std::vector<u32>{4, 1, 0, 0});            // VkDrawIndirectCommand
    s.write(s.argument_data() + 0x100, std::vector<u32>{4, 1, 0, 0, 0});  // VkDrawIndexedIndirectCommand
    s.write(s.argument_data() + 0x200, std::vector<u32>{1});             // a draw count

    const std::string tcs = R"(#version 450
layout(vertices = 1) out;
layout(location = 0) in vec4 v[];
layout(location = 0) patch out vec4 c;
void main() {
    gl_out[gl_InvocationID].gl_Position = gl_in[gl_InvocationID].gl_Position;
    c = v[0];
    gl_TessLevelOuter = float[4](1.0, 1.0, 1.0, 1.0);
    gl_TessLevelInner = float[2](1.0, 1.0);
}
)";
    const auto tes = [](const char* modes, const char* corner) {
        return evaluation(modes, std::string("    v = c;\n    gl_PointSize = 1.0;\n    gl_Position = "
                                             "vec4((gl_in[0].gl_Position.xy + ") + corner + ") / 16.0 - 1.0, 0.0, 1.0);\n",
                          "layout(location = 0) patch in vec4 c;\nlayout(location = 0) out vec4 v;\n");
    };
    const std::string triangle_gs = R"(#version 450
layout(triangles) in;
layout(triangle_strip, max_vertices = 3) out;
layout(location = 0) in vec4 v[];
layout(location = 0) out vec4 g;
void main() {
    for (int i = 0; i < 3; ++i) {
        gl_Position = gl_in[i].gl_Position;
        g = v[i];
        EmitVertex();
    }
}
)";
    const std::string& fs = kAttributeColour;
    const std::string through = pixel_vertex("vec4(pixel, 0.0, 1.0)");
    PipelineSpec plain{pixel_vertex("vec4((pixel + 0.5) / 16.0 - 1.0, 0.0, 1.0)"), "", "", "", fs};
    PipelineSpec geometry{through, "", "", kPixelQuad, kAttributeColour};
    plain.topology = geometry.topology = vk::topology_point_list;
    const std::pair<const char*, PipelineSpec> routes[] = {
        {"vertex stage alone", plain},
        {"geometry stage", geometry},
        {"Metal's tessellator", {through, tcs, tes("quads", "gl_TessCoord.xy"), "", fs, 1}},
        {"compute tessellator", {through, tcs, tes("quads, point_mode", "vec2(0.5)"), "", fs, 1}},
        {"tessellation and geometry stage", {through, tcs, tes("quads", "gl_TessCoord.xy"), triangle_gs, fs, 1}},
    };
    const Handle arguments{s.arguments};
    for (const auto& [name, spec] : routes) {
        const u64 pipeline = s.pipeline(spec);
        ASSERT_NE(pipeline, 0u) << name;
        // {bytes the range has, whole vertices in them}
        for (const auto [bytes, whole] : {std::pair{4u, 0u}, {12u, 0u}, {36u, 2u}, {48u, 3u}, {64u, 4u}}) {
            SCOPED_TRACE(testing::Message() << name << ", " << bytes << " bytes");
            std::vector<float> data(kBytes / 4, 0.75f);
            for (u32 word = 0; word < bytes / 4; ++word) {
                const u32 values[4] = {word / 4 + 1, 20, 30, 40};
                data[(kBytes - bytes) / 4 + word] = static_cast<float>(values[word % 4]) / 255.0f;
            }
            s.write(at, data);
            const auto pixels = s.render([&](u64 cmd) {
                s.bind(cmd, pipeline);
                s.bind_vertices(cmd, tail, kBytes - bytes);
                s.bind_indices(cmd, 0, vk::index_type_uint16);
                s.push(cmd, {{}, {}, {}, {0}});
                s.draw(cmd, 4);
                s.push(cmd, {{}, {}, {}, {1}});
                s.c.call(&VM::impl_vkCmdDrawIndexed, {cmd, u64{4}, u64{1}, u64{0}, u64{0}, u64{0}});
                s.push(cmd, {{}, {}, {}, {2}});
                s.c.call(&VM::impl_vkCmdDrawIndirect, {cmd, arguments, Handle{0}, u64{1}, u64{16}});
                s.push(cmd, {{}, {}, {}, {3}});
                s.c.call(&VM::impl_vkCmdDrawIndexedIndirect, {cmd, arguments, Handle{0x100}, u64{1}, u64{20}});
                s.push(cmd, {{}, {}, {}, {4}});
                s.c.call(&VM::impl_vkCmdDrawIndirectCount,
                         {cmd, arguments, Handle{0}, arguments, Handle{0x200}, u64{1}, u64{16}});
            });
            std::map<u32, u32> expected;
            for (u32 row = 0; row < 5; ++row) {
                for (u32 i = 0; i < 4; ++i) {
                    expected[row * kSide + i] = i < whole ? (i + 1) | 20u << 8 | 30u << 16 | 40u << 24 : 0xFF000000u;
                }
            }
            expect_only(pixels, expected);
        }
    }
}

TEST_P(VulkanTessellation, ManyDrawsOfAPassKeepTheirOwnData) {
    Scene s(GetParam());
    // Each patch covers one pixel, and each draw binds its own vertices and
    // levels; ordinary draws, a clear and other routes lie between them.
    std::vector<std::array<float, 4>> points;
    for (u32 i = 0; i < kSide * kSide; ++i) {
        points.push_back({static_cast<float>(i % kSide), static_cast<float>(i / kSide), 0, 1});
    }
    s.points(points);
    const std::string fs = R"(#version 450
layout(location = 0) out vec4 o;
)" PUSH "void main() { o = vec4(p.words) / 255.0; }\n";
    const auto tes = [](const char* modes, const char* at) {
        return evaluation(modes, std::string("    gl_Position = vec4((gl_in[0].gl_Position.xy + ") + at +
                                     ") / 16.0 - 1.0, 0.0, 1.0);\n    gl_PointSize = 1.0;\n");
    };
    PipelineSpec native{kVertex, control(1), tes("quads", "gl_TessCoord.xy"), "", fs, 1};
    native.add = true;
    PipelineSpec software = native;
    software.tes = tes("quads, point_mode", "vec2(0.5)");
    PipelineSpec plain{R"(#version 450
layout(location = 0) in vec4 point;
void main() { gl_Position = vec4((point.xy + 0.5) / 16.0 - 1.0, 0.0, 1.0); gl_PointSize = 1.0; }
)", "", "", "", fs};
    plain.topology = vk::topology_point_list;
    plain.add = true;
    const u64 pipelines[] = {s.pipeline(native), s.pipeline(software), s.pipeline(plain)};
    const u64 cmd = s.command();
    // Recorded twice: the second starts from the memory the first one left.
    for (u32 round = 0; round < 2; ++round) {
        ASSERT_EQ(s.v.begin(s.g, cmd), 0u);
        s.begin_pass(cmd);
        std::map<u32, u32> expected;
        for (u32 i = 0; i < 600; ++i) {
            const u32 which = i % 7 == 3 ? 1 : i % 5 == 4 ? 2 : 0;
            const u32 pixel = (i * 37 + round) % (kSide * kSide);
            const float level = static_cast<float>(1 + i % 3);
            s.bind(cmd, pipelines[which]);
            s.bind_vertices(cmd, s.vertices, pixel * 16);
            // One point of a quad patch at level n is drawn (n + 1)^2 times
            // in point mode: keep its value once.
            const Push values{{level, level, level, level}, {level, level}, {}, {1 + i % 200, 2, 3, 4}};
            s.push(cmd, values);
            s.draw(cmd, 1);
            const u32 times = which != 1 ? 1 : (1 + i % 3 + 1) * (1 + i % 3 + 1);
            const auto channel = [&](u32 value, u32 shift) { return std::min(255u, value * times) << shift; };
            expected[pixel] = channel(1 + i % 200, 0) | channel(2, 8) | channel(3, 16) | channel(4, 24);
        }
        s.end_pass(cmd);
        ASSERT_EQ(s.end(cmd), 0u);
        SCOPED_TRACE(round);
        expect_only(s.run(cmd), expected);
    }
}

TEST_P(VulkanTessellation, KernelsRunAfterWhatThePassWaitsFor) {
    Scene s(GetParam());
    s.points(std::vector<std::array<float, 4>>(3, {9, 9, 0, 1}));  // off the target
    const PipelineSpec spec{kVertex, control(3), evaluation("triangles", kTriangleSurface), "", kCount, 3};
    const u64 pipeline = s.pipeline(spec);
    const u64 cmd = s.command();
    ASSERT_EQ(s.v.begin(s.g, cmd), 0u);
    const auto update = [&](const std::vector<std::array<float, 4>>& data) {
        const usize mark = s.c.mark();
        const GuestAddr from = s.c.scratch(data.size() * 16);
        std::memcpy(s.c.host(from), data.data(), data.size() * 16);
        s.c.call(&VM::impl_vkCmdUpdateBuffer, {cmd, Handle{s.vertices}, Handle{0}, Handle{data.size() * 16}, from});
        s.c.rewind(mark);
        s.v.full_barrier(s.g, cmd);
    };
    const auto pass = [&] {
        s.begin_pass(cmd);
        s.bind(cmd, pipeline);
        s.bind_vertices(cmd, s.vertices, 0);
        s.push(cmd, {{2, 2, 2, 2}, {2, 2}});
        s.draw(cmd, 3);
        s.end_pass(cmd);
        s.v.full_barrier(s.g, cmd);
    };
    // A pass that shows nothing, one that shows all, and what follows it
    // does not reach back into it.
    update({{9, 9, 0, 1}, {9, 8, 0, 1}, {8, 9, 0, 1}});
    pass();
    update({{-1.5f, -1.5f, 0, 1}, {4.5f, -1.5f, 0, 1}, {-1.5f, 4.5f, 0, 1}});
    pass();
    update({{9, 9, 0, 1}, {9, 8, 0, 1}, {8, 9, 0, 1}});
    ASSERT_EQ(s.end(cmd), 0u);
    expect_all(s.run(cmd), kFrontOnce);
}

TEST_P(VulkanTessellation, SecondaryCommandBuffersDrawPatches) {
    Scene s(GetParam());
    std::vector<std::array<float, 4>> points;
    for (u32 i = 0; i < 64; ++i) points.push_back({static_cast<float>(i), 0, 0, 1});
    s.points(points);
    Cells expected;
    std::vector<u64> secondaries;
    for (u32 i = 0; i < 4; ++i) {
        const u64 secondary = s.command(true);
        const usize mark = s.g.mark();
        const GuestAddr info = s.g.scratch(0x20), inherit = s.g.scratch(0x40);
        s.g.put32(info, vk::CommandBufferBeginInfo_type);
        s.g.put32(info + at64(vk::CommandBufferBeginInfo_flags), vk::command_render_pass_continue);
        s.g.put64(info + at64(vk::CommandBufferBeginInfo_pInheritanceInfo), inherit);
        s.g.put32(inherit, vk::CommandBufferInheritanceInfo_type);
        s.g.put64(inherit + at64(vk::CommandBufferInheritanceInfo_renderPass), s.pass);
        ASSERT_EQ(s.g.call(&VM::impl_vkBeginCommandBuffer, {secondary, info}), 0u);
        s.g.rewind(mark);
        s.bind(secondary, s.pipeline(cells(kRoutes[i])));
        s.bind_vertices(secondary, s.vertices, 0);
        s.push(secondary, {{}, {}, {}, {2 * i}});
        s.draw(secondary, 6, 2, i, i);
        ASSERT_EQ(s.end(secondary), 0u);
        secondaries.push_back(secondary);
        add_draw(expected, 2 * i, 0, range(i, 6), 2, i);
    }
    const u64 cmd = s.command();
    ASSERT_EQ(s.v.begin(s.g, cmd), 0u);
    s.begin_pass(cmd, vk::subpass_secondary);
    const usize mark = s.g.mark();
    const GuestAddr list = s.g.scratch(32);
    for (u32 i = 0; i < 4; ++i) s.g.put64(list + 8 * i, secondaries[i]);
    s.g.call(&VM::impl_vkCmdExecuteCommands, {cmd, 4, list});
    s.g.rewind(mark);
    s.end_pass(cmd);
    ASSERT_EQ(s.end(cmd), 0u);
    expect_cells(s.run(cmd), expected);
}

// ---- Queries ------------------------------------------------------------

TEST_P(VulkanTessellation, QueriesCountPatchesEvaluationsAndSamples) {
    Scene s(GetParam());
    s.points(quad_ring());
    constexpr u32 counted = vk::statistic_ia_vertices | vk::statistic_ia_primitives | vk::statistic_gs_invocations |
                            vk::statistic_gs_primitives | vk::statistic_clipping_invocations |
                            vk::statistic_tcs_patches | vk::statistic_tes_invocations;
    const auto pool = [&](u32 type, u32 statistics) {
        const usize mark = s.g.mark();
        const GuestAddr info = s.g.scratch(0x20);
        s.g.put32(info, vk::QueryPoolCreateInfo_type);
        s.g.put32(info + at64(vk::QueryPoolCreateInfo_queryType), type);
        s.g.put32(info + at64(vk::QueryPoolCreateInfo_queryCount), 1);
        s.g.put32(info + at64(vk::QueryPoolCreateInfo_pipelineStatistics), statistics);
        const u64 handle = s.v.create(&VM::impl_vkCreateQueryPool, info);
        s.g.rewind(mark);
        return handle;
    };
    const u64 statistics = pool(vk::query_type_statistics, counted), occlusion = pool(vk::query_type_occlusion, 0);
    const auto results = [&](u64 which, u32 count) {
        const usize mark = s.g.mark();
        const GuestAddr out = s.g.scratch(count * 8);
        EXPECT_EQ(s.g.call(&VM::impl_vkGetQueryPoolResults, {s.v.device, which, 0, 1, count * 8, out, count * 8,
                                                             vk::query_result_64 | vk::query_result_wait}), 0u);
        std::vector<u64> values(count);
        for (u32 i = 0; i < count; ++i) values[i] = s.g.get64(out + 8 * i);
        s.g.rewind(mark);
        return values;
    };
    const std::string gs = R"(#version 450
layout(triangles) in;
layout(triangle_strip, max_vertices = 3) out;
void main() {
    for (int i = 0; i < 3; ++i) { gl_Position = gl_in[i].gl_Position; EmitVertex(); }
}
)";
    for (const bool geometry : {false, true}) {
        for (const bool discard : {false, true}) {
            SCOPED_TRACE(std::string(geometry ? "geometry" : "no geometry") + (discard ? ", discard" : ""));
            PipelineSpec spec{kVertex, control(4), evaluation("quads", kQuadSurface), geometry ? gs : "",
                              discard ? "" : kCount, 4};
            spec.discard = discard;
            const u64 pipeline = s.pipeline(spec);
            const u64 cmd = s.command();
            ASSERT_EQ(s.v.begin(s.g, cmd), 0u);
            for (const u64 which : {statistics, occlusion}) {
                s.g.call(&VM::impl_vkCmdResetQueryPool, {cmd, which, 0, 1});
            }
            s.begin_pass(cmd);
            s.bind_vertices(cmd, s.vertices, 0);
            s.bind(cmd, pipeline);
            s.push(cmd, {{2, 2, 2, 2}, {2, 2}});
            s.g.call(&VM::impl_vkCmdBeginQuery, {cmd, statistics, 0, 0});
            s.g.call(&VM::impl_vkCmdBeginQuery, {cmd, occlusion, 0, vk::query_control_precise});
            s.draw(cmd, 18);  // four patches and two vertices
            s.push(cmd, {{0, 2, 2, 2}, {2, 2}});
            s.draw(cmd, 4);   // a discarded patch
            s.g.call(&VM::impl_vkCmdEndQuery, {cmd, occlusion, 0});
            s.g.call(&VM::impl_vkCmdEndQuery, {cmd, statistics, 0});
            s.end_pass(cmd);
            ASSERT_EQ(s.end(cmd), 0u);
            (void)s.run(cmd);
            // A quad at level 2: 9 vertices, 8 triangles.
            const u64 made = 4 * 8;
            EXPECT_EQ(results(statistics, 7), (std::vector<u64>{22, 5, geometry ? made : 0, geometry ? made : 0,
                                                                discard ? 0 : made, 5, 4 * 9}));
            EXPECT_EQ(results(occlusion, 1)[0], discard ? 0 : kSide * kSide);
        }
    }
}

// ---- Resources ----------------------------------------------------------

TEST_P(VulkanTessellation, DescriptorSetsReachBothStages) {
    Scene s(GetParam());
    s.points({{0, 0, 0, 1}});
    // Set 0: a uniform buffer with a dynamic offset for both stages; set 1:
    // a storage buffer for the evaluation shader.
    const u32 stages = vk::shader_stage_tess_control | vk::shader_stage_tess_eval;
    const GuestBinding uniform[] = {{2, vk::descriptor_uniform_buffer_dynamic, 1, stages}};
    const GuestBinding storage[] = {{0, vk::descriptor_storage_buffer, 1, vk::shader_stage_tess_eval}};
    const u64 layouts[] = {s.v.set_layout(uniform), s.v.set_layout(storage)};
    s.layout = s.v.pipeline_layout({layouts[0], layouts[1]}, vk::shader_stage_all_graphics, kPushBytes);
    const u64 pool = s.v.descriptor_pool(2, {{vk::descriptor_uniform_buffer_dynamic, 1}, {vk::descriptor_storage_buffer, 1}});
    GuestAddr data = 0;
    const u64 memory = s.v.host_memory(0x4000, data);
    const u64 buffer = s.v.buffer(0x1000, vk::buffer_uniform_usage | vk::buffer_storage_usage, memory, 0);
    s.write(data, std::vector<float>{1, 0, 0, 0});            // level 1, an offset of the colour
    s.write(data + 0x100, std::vector<float>{4, 1, 0, 0});    // level 4
    s.write(data + 0x800, std::vector<u32>{0x10, 0x20, 0x30, 0xFF, 0x40, 0x50, 0x60, 0xFF});
    u64 sets[2]{};
    for (u32 i = 0; i < 2; ++i) {
        const usize mark = s.g.mark();
        const GuestAddr info = s.g.scratch(0x30), list = s.g.scratch(8), out = s.g.scratch(8);
        s.g.put64(list, layouts[i]);
        s.g.put32(info, vk::DescriptorSetAllocateInfo_type);
        s.g.put64(info + at64(vk::DescriptorSetAllocateInfo_descriptorPool), pool);
        s.g.put32(info + at64(vk::DescriptorSetAllocateInfo_descriptorSetCount), 1);
        s.g.put64(info + at64(vk::DescriptorSetAllocateInfo_pSetLayouts), list);
        ASSERT_EQ(s.g.call(&VM::impl_vkAllocateDescriptorSets, {s.v.device, info, out}), 0u);
        sets[i] = s.g.get64(out);
        const GuestAddr place = s.g.scratch(0x20), write = s.g.scratch(at64(vk::WriteDescriptorSet_size));
        s.g.put64(place, buffer);
        s.g.put64(place + at64(vk::DescriptorBufferInfo_offset), i ? 0x800 : 0);
        s.g.put64(place + at64(vk::DescriptorBufferInfo_range), i ? 32 : 16);
        s.g.put32(write, vk::WriteDescriptorSet_type);
        s.g.put64(write + at64(vk::WriteDescriptorSet_dstSet), sets[i]);
        s.g.put32(write + at64(vk::WriteDescriptorSet_dstBinding), i ? 0 : 2);
        s.g.put32(write + at64(vk::WriteDescriptorSet_descriptorCount), 1);
        s.g.put32(write + at64(vk::WriteDescriptorSet_descriptorType),
                  i ? vk::descriptor_storage_buffer : vk::descriptor_uniform_buffer_dynamic);
        s.g.put64(write + at64(vk::WriteDescriptorSet_pBufferInfo), place);
        s.g.call(&VM::impl_vkUpdateDescriptorSets, {s.v.device, 1, write, 0, 0});
        s.g.rewind(mark);
    }
    const std::string tcs = R"(#version 450
layout(vertices = 1) out;
layout(set = 0, binding = 2) uniform U { vec4 levels; } u;
void main() {
    gl_TessLevelOuter = float[4](u.levels.x, u.levels.x, u.levels.x, u.levels.x);
    gl_TessLevelInner = float[2](u.levels.x, u.levels.x);
}
)";
    const std::string globals = kPlace + R"(
layout(set = 0, binding = 2) uniform U { vec4 levels; } u;
layout(set = 1, binding = 0) readonly buffer B { uvec4 colours[]; } b;
layout(location = 0) flat out uvec4 colour;
)";
    const std::string fs = R"(#version 450
layout(location = 0) flat in uvec4 colour;
layout(location = 0) out vec4 o;
void main() { o = vec4(colour) / 255.0; }
)";
    for (const bool points : {false, true}) {
        const std::string body = "    colour = b.colours[uint(u.levels.y)];\n    gl_PointSize = 1.0;\n" +
                                 std::string(points ? "    gl_Position = place(gl_TessCoord.xy);\n"
                                                    : "    gl_Position = vec4(gl_TessCoord.xy * 2.0 - 1.0, 0.0, 1.0);\n");
        const u64 pipeline = s.pipeline({kVertex, tcs, evaluation(points ? "quads, point_mode" : "quads", body, globals),
                                         "", fs, 1});
        for (const u32 offset : {0u, 0x100u}) {
            SCOPED_TRACE(offset + points);
            const auto pixels = s.render([&](u64 cmd) {
                s.bind(cmd, pipeline);
                s.push(cmd, {});
                const usize mark = s.c.mark();
                const GuestAddr list = s.c.scratch(16), offsets = s.c.scratch(4);
                s.c.put64(list, sets[0]);
                s.c.put64(list + 8, sets[1]);
                s.c.put32(offsets, offset);
                s.c.call(&VM::impl_vkCmdBindDescriptorSets, {cmd, u64{vk::bind_graphics}, Handle{s.layout}, u64{0},
                                                             u64{2}, list, u64{1}, offsets});
                s.c.rewind(mark);
                s.draw(cmd, 1);
            });
            const u32 colour = offset ? 0xFF605040u : 0xFF302010u;
            if (!points) {
                expect_all(pixels, colour);
                continue;
            }
            EXPECT_EQ(pixels[pixel_at(0, 0)], colour);
            EXPECT_EQ(pixels[pixel_at(6, 0)], offset ? colour : 0u);  // level 4 alone has a vertex there
        }
    }
}

// ---- Creation -----------------------------------------------------------

TEST_P(VulkanTessellation, TheDeviceReportsTheFeatureAndItsLimits) {
    Scene s(GetParam());
    const bool w = s.c.wide();
    const usize mark = s.c.mark();
    const GuestAddr instance_info = s.c.scratch(0x40), out = s.c.scratch(16), count = s.c.scratch(4);
    s.c.put32(instance_info, vk::InstanceCreateInfo_type);
    ASSERT_EQ(s.c.call(&VM::impl_vkCreateInstance, {instance_info, u64{0}, out}), 0u);
    u64 instance = 0, physical = 0;
    std::memcpy(&instance, s.c.host(out), w ? 8 : 4);
    s.c.put32(count, 1);
    ASSERT_EQ(s.c.call(&VM::impl_vkEnumeratePhysicalDevices, {instance, count, out}), 0u);
    std::memcpy(&physical, s.c.host(out), w ? 8 : 4);
    const auto read = [&](GuestAddr at) {
        u32 value = 0;
        std::memcpy(&value, s.c.host(at), 4);
        return value;
    };
    const GuestAddr features = s.c.scratch(vk::PhysicalDeviceFeatures_size(w)), properties = s.c.scratch(0x400);
    s.c.call(&VM::impl_vkGetPhysicalDeviceFeatures, {physical, features});
    EXPECT_EQ(read(features + vk::PhysicalDeviceFeatures_tessellationShader(w)), 1u);
    s.c.call(&VM::impl_vkGetPhysicalDeviceProperties, {physical, properties});
    const GuestAddr limits = properties + vk::PhysicalDeviceProperties_limits(w);
    // "Required Limits" with tessellationShader; no level or patch size is
    // allowed past the first two.
    EXPECT_GE(read(limits + vk::PhysicalDeviceLimits_maxTessellationGenerationLevel(w)), 64u);
    EXPECT_GE(read(limits + vk::PhysicalDeviceLimits_maxTessellationPatchSize(w)), 32u);
    EXPECT_GE(read(limits + vk::PhysicalDeviceLimits_maxTessellationControlPerVertexInputComponents(w)), 64u);
    EXPECT_GE(read(limits + vk::PhysicalDeviceLimits_maxTessellationControlPerVertexOutputComponents(w)), 64u);
    EXPECT_GE(read(limits + vk::PhysicalDeviceLimits_maxTessellationControlPerPatchOutputComponents(w)), 120u);
    EXPECT_GE(read(limits + vk::PhysicalDeviceLimits_maxTessellationControlTotalOutputComponents(w)), 2048u);
    EXPECT_GE(read(limits + vk::PhysicalDeviceLimits_maxTessellationEvaluationInputComponents(w)), 64u);
    EXPECT_GE(read(limits + vk::PhysicalDeviceLimits_maxTessellationEvaluationOutputComponents(w)), 64u);
    s.c.rewind(mark);
}

TEST_P(VulkanTessellation, TheLargestPatchDraws) {
    Scene s(GetParam());
    std::vector<std::array<float, 4>> points;
    for (u32 i = 0; i < 64; ++i) points.push_back({static_cast<float>(i), 0, 0, 1});
    s.points(points);
    const std::string tes = evaluation("quads", R"(
    uint sum = 0u;
    for (int i = 0; i < gl_in.length(); ++i) sum += uint(gl_in[i].gl_Position.x);
    colour = uvec4(sum & 255u, sum >> 8, gl_PatchVerticesIn, 255);
    gl_Position = vec4(gl_TessCoord.x * 2.0 - 1.0, float(gl_PrimitiveID) + gl_TessCoord.y - 1.0, 0.0, 1.0);
)", "layout(location = 0) flat out uvec4 colour;\n");
    const std::string fs = R"(#version 450
layout(location = 0) flat in uvec4 colour;
layout(location = 0) out vec4 o;
void main() { o = vec4(colour) / 255.0; }
)";
    const auto pixels = s.render(s.pipeline({kVertex, control(32), tes, "", fs, 32}), {}, 64);
    const u32 sums[] = {31 * 32 / 2, (32 + 63) * 32 / 2};
    for (u32 patch = 0; patch < 2; ++patch) {
        EXPECT_EQ(pixels[(patch * 16 + 8) * kSide + 8], sums[patch] | 32u << 16 | 0xFF000000u) << patch;
    }
}

TEST_P(VulkanTessellation, RefusesWhatThePipelineMayNotSay) {
    Scene s(GetParam());
    const PipelineSpec good{kVertex, control(3), evaluation("triangles", kTriangleSurface), "", kCount, 3};
    u64 made = 0;
    EXPECT_EQ(s.create(good, made), 0u);
    const auto refused = [&](const char* rule, const std::function<void(PipelineSpec&)>& change) {
        PipelineSpec spec = good;
        change(spec);
        made = 1;
        EXPECT_EQ(s.create(spec, made), vk::validation_failed) << rule;
        EXPECT_EQ(made, 0u) << rule;
    };
    refused("pStages-00729", [](PipelineSpec& p) { p.tes.clear(); });
    refused("pStages-00730", [](PipelineSpec& p) { p.tcs.clear(); });
    refused("pStages-09022", [](PipelineSpec& p) { p.state = false; });
    refused("flags-zerobitmask", [](PipelineSpec& p) { p.state_flags = 1; });
    refused("patchControlPoints-01214", [](PipelineSpec& p) { p.patch = 0; });
    refused("patchControlPoints-01214", [](PipelineSpec& p) { p.patch = 33; });
    refused("domainOrigin-parameter", [](PipelineSpec& p) { p.origin = 2; });
    refused("pStages-08888", [](PipelineSpec& p) { p.topology = vk::topology_triangle_list; });
    refused("topology-08889", [](PipelineSpec& p) { p.tcs.clear(), p.tes.clear(); });
    refused("topology-06253", [](PipelineSpec& p) { p.restart = true; });
    // A geometry shader that takes something else than the tessellator makes.
    refused("pStages-00736", [](PipelineSpec& p) {
        p.gs = "#version 450\nlayout(lines) in;\nlayout(points, max_vertices = 1) out;\n"
               "void main() { gl_Position = gl_in[0].gl_Position; EmitVertex(); }\n";
    });
    // VUID-VkPipelineShaderStageCreateInfo-stage-00705: only with the feature enabled.
    Scene without(GetParam(), false);
    made = 1;
    EXPECT_EQ(without.create(good, made), vk::validation_failed);
    EXPECT_EQ(made, 0u);
}

} // namespace
} // namespace vitreo::test
