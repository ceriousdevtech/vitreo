// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_vulkan_draw_state.cpp
/// @brief What a draw takes over from the draw before it. Recording makes only
/// what changed again, so every kind of state is changed alone between two
/// draws of one pixel, by 64-bit and by 32-bit guest code, in primary and in
/// secondary command buffers; and objects a recording uses go away between
/// two of its draws.

#include "vulkan_guest.hpp"

#include <graphics/metal/metal_submit_queue.hpp>

#include <functional>
#include <future>
#include <map>
#include <thread>

namespace {

using namespace vitreo;
using namespace vitreo::test;
using VM = VulkanManager;

constexpr u32 kSide = 16;
constexpr u32 kWhite = 0xFFFFFFFFu, kClear = 0;

constexpr const char* kVertexShader = R"(
#version 450
layout(location = 0) in vec2 corner;
layout(location = 1) in vec4 tint;
layout(set = 0, binding = 0) uniform Draw { vec4 colour; } draw;
layout(location = 0) out vec4 v_colour;
void main() {
    gl_Position = vec4(corner * 2.0 - 1.0, 0.0, 1.0);
    v_colour = draw.colour * tint;
}
)";
constexpr const char* kFragmentShader = R"(
#version 450
layout(location = 0) in vec4 v_colour;
layout(push_constant) uniform P { vec4 factor; } p;
layout(location = 0) out vec4 o;
void main() { o = v_colour * p.factor; }
)";
/// Another pipeline's: its colour is its own.
constexpr const char* kOtherFragmentShader = R"(
#version 450
layout(location = 0) in vec4 v_colour;
layout(location = 0) out vec4 o;
void main() { o = vec4(0.2, 0.0, 1.0, 1.0); }
)";

/// An argument: 64 bits wide for both kinds of guest (a non-dispatchable
/// handle, a VkDeviceSize), or as wide as the guest's own.
struct Arg {
    u64 value;
    bool wide;
};
Arg word(u64 value) { return {value, false}; }
Arg wide(u64 value) { return {value, true}; }

/// Calls vulkan-1.dll as compiled x64 code or as compiled x86 code does.
class Caller {
public:
    Caller(VulkanGuest& guest, bool x64) : m_guest(guest), m_x64(x64), m_marshaler(guest.memory) {
        if (x64) return;
        EXPECT_TRUE(guest.memory.map_region(kStack, 0x1000, MemoryProtection::ReadWrite).is_ok());
        m_cpu.init_protected_mode();
        m_marshaler.attach_cpu(m_cpu);
        m_cpu.set_sp(kStack + 0x800);
    }
    template <class Method>
    void operator()(Method method, std::initializer_list<Arg> args) {
        if (m_x64) {
            // GuestThread::call takes the values alone.
            std::array<u64, 11> v{};
            std::ranges::transform(args, v.begin(), &Arg::value);
            m_guest.main().call(method, {v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8], v[9], v[10]});
            return;
        }
        GuestAddr at = kStack + 0x804;
        for (const Arg& arg : args) {
            EXPECT_TRUE(arg.wide || arg.value >> 32 == 0);
            EXPECT_TRUE(m_guest.memory.write_u32(at, static_cast<u32>(arg.value)).is_ok());
            at += 4;
            if (!arg.wide) continue;
            EXPECT_TRUE(m_guest.memory.write_u32(at, static_cast<u32>(arg.value >> 32)).is_ok());
            at += 4;
        }
        (m_guest.manager.*method)(m_marshaler);
    }

private:
    static constexpr GuestAddr kStack = 0x800000;
    VulkanGuest& m_guest;
    bool m_x64;
    cpu::CpuState m_cpu{};
    Marshaler m_marshaler;
};

/// Draws of single pixels: the viewport says which.
class Scene {
public:
    // Vertices: a quad's four corners, four times over, each with its tint;
    // then a list of six.
    static constexpr u32 kPlain = 0, kCyan = 4, kMagenta = 8, kList = 12;
    static constexpr u64 kBlueTints = 0x400;     // in `tints`
    static constexpr u64 kCyanIndices = 0x100, kWideIndices = 0x200;
    static constexpr u32 kRedOffset = 0x100;

    explicit Scene(bool x64) : v(0), call(v, x64), g(v.main()) {
        geometry_memory = v.host_memory(0x4000, m_geometry);
        corners = v.buffer(0x400, vk::buffer_vertex_usage, geometry_memory, 0);
        tints = v.buffer(0x800, vk::buffer_vertex_usage, geometry_memory, 0x800);
        yellow_tints = v.buffer(0x400, vk::buffer_vertex_usage, geometry_memory, 0x1000);
        index_memory = v.host_memory(0x4000, m_indices);
        indices = v.buffer(0x400, vk::buffer_index_usage, index_memory, 0);
        arguments = v.buffer(0x400, vk::buffer_indirect, geometry_memory, 0x2000);
        const u64 uniform_memory = v.host_memory(0x4000, m_uniforms);
        const u64 uniforms = v.buffer(0x1000, vk::buffer_uniform_usage, uniform_memory, 0);
        fill();
        const u32 stages = vk::shader_stage_vertex | vk::shader_stage_fragment;
        const GuestBinding bindings[] = {{0, vk::descriptor_uniform_buffer_dynamic, 1, stages}};
        const u64 set_layout = v.set_layout(bindings);
        layout = v.pipeline_layout({set_layout}, vk::shader_stage_fragment, 16);
        const u64 device_memory = v.allocate(1ull << 20, 0);
        u64 view = 0;
        m_target = v.image(kSide, vk::image_color_attachment | vk::image_transfer_src, device_memory, 0, view);
        pass = v.color_pass(kSide, view, vk::layout_transfer_src, framebuffer);
        discarding_pass = v.color_pass(kSide, view, vk::layout_transfer_src, discarding_framebuffer, 0,
                                       vk::attachment_load_discard);
        m_vs = v.shader(kVertexShader, ::vitreo::graphics::ShaderStage::Vertex);
        m_fs = v.shader(kFragmentShader, ::vitreo::graphics::ShaderStage::Fragment);
        pipeline = make_pipeline();
        other_pipeline = v.graphics_pipeline(
            m_vs, v.shader(kOtherFragmentShader, ::vitreo::graphics::ShaderStage::Fragment), layout, pass);
        const u64 pool = v.descriptor_pool(2, {{vk::descriptor_uniform_buffer_dynamic, 2}});
        for (u32 i = 0; i < 2; ++i) {
            const usize mark = g.mark();
            const GuestAddr info = g.scratch(0x30), layouts = g.scratch(8), out = g.scratch(8);
            g.put64(layouts, set_layout);
            g.put32(info, vk::DescriptorSetAllocateInfo_type);
            g.put64(info + at64(vk::DescriptorSetAllocateInfo_descriptorPool), pool);
            g.put32(info + at64(vk::DescriptorSetAllocateInfo_descriptorSetCount), 1);
            g.put64(info + at64(vk::DescriptorSetAllocateInfo_pSetLayouts), layouts);
            EXPECT_EQ(g.call(&VM::impl_vkAllocateDescriptorSets, {v.device, info, out}), 0u);
            sets[i] = g.get64(out);
            g.rewind(mark);
            write_set(sets[i], uniforms, i * 0x200);
        }
        m_readback = v.buffer(kSide * kSide * 4, vk::buffer_transfer_dst, v.host_memory(0x4000, m_pixels), 0);
        m_pool = v.command_pool(2);
        this->uniforms = uniforms;
    }

    u64 make_pipeline() { return v.graphics_pipeline(m_vs, m_fs, layout, pass); }
    u64 command(bool secondary = false) { return v.command_buffers(g, m_pool, 1, secondary)[0]; }

    void write_set(u64 set, u64 buffer, u64 offset) {
        const usize mark = g.mark();
        const GuestAddr info = g.scratch(0x20), write = g.scratch(at64(vk::WriteDescriptorSet_size));
        g.put64(info, buffer);
        g.put64(info + at64(vk::DescriptorBufferInfo_offset), offset);
        g.put64(info + at64(vk::DescriptorBufferInfo_range), 16);
        g.put32(write, vk::WriteDescriptorSet_type);
        g.put64(write + at64(vk::WriteDescriptorSet_dstSet), set);
        g.put32(write + at64(vk::WriteDescriptorSet_descriptorCount), 1);
        g.put32(write + at64(vk::WriteDescriptorSet_descriptorType), vk::descriptor_uniform_buffer_dynamic);
        g.put64(write + at64(vk::WriteDescriptorSet_pBufferInfo), info);
        g.call(&VM::impl_vkUpdateDescriptorSets, {v.device, 1, write, 0, 0});
        g.rewind(mark);
    }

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
    /// A pass that loads with VK_ATTACHMENT_LOAD_OP_DONT_CARE, over the
    /// target's first @p width columns.
    void begin_discarding_pass(u64 cmd, u32 width) {
        const usize mark = g.mark();
        const GuestAddr info = g.scratch(0x50);
        g.put32(info, vk::RenderPassBeginInfo_type);
        g.put64(info + at64(vk::RenderPassBeginInfo_renderPass), discarding_pass);
        g.put64(info + at64(vk::RenderPassBeginInfo_framebuffer), discarding_framebuffer);
        g.put32(info + at64(vk::RenderPassBeginInfo_renderArea) + 8, width);
        g.put32(info + at64(vk::RenderPassBeginInfo_renderArea) + 12, kSide);
        g.call(&VM::impl_vkCmdBeginRenderPass, {cmd, info, vk::subpass_inline});
        g.rewind(mark);
    }
    void end_pass(u64 cmd) { g.call(&VM::impl_vkCmdEndRenderPass, {cmd}); }
    u32 end(u64 cmd) { return g.call(&VM::impl_vkEndCommandBuffer, {cmd}); }
    u32 begin_secondary(u64 cmd) {
        const usize mark = g.mark();
        const GuestAddr info = g.scratch(0x20), inherit = g.scratch(0x40);
        g.put32(info, vk::CommandBufferBeginInfo_type);
        g.put32(info + at64(vk::CommandBufferBeginInfo_flags), vk::command_render_pass_continue);
        g.put64(info + at64(vk::CommandBufferBeginInfo_pInheritanceInfo), inherit);
        g.put32(inherit, vk::CommandBufferInheritanceInfo_type);
        g.put64(inherit + at64(vk::CommandBufferInheritanceInfo_renderPass), pass);
        const u32 result = g.call(&VM::impl_vkBeginCommandBuffer, {cmd, info});
        g.rewind(mark);
        return result;
    }

    // The state commands, each through `call`.
    void bind_pipeline(u64 cmd, u64 which) {
        call(&VM::impl_vkCmdBindPipeline, {word(cmd), word(vk::bind_graphics), wide(which)});
    }
    void bind_set(u64 cmd, u64 set, u32 offset) {
        const Mark mark(g);
        const GuestAddr list = g.scratch(8), offsets = g.scratch(4);
        g.put64(list, set);
        g.put32(offsets, offset);
        call(&VM::impl_vkCmdBindDescriptorSets, {word(cmd), word(vk::bind_graphics), wide(layout), word(0), word(1),
                                                 word(list), word(1), word(offsets)});
    }
    void bind_vertices(u64 cmd, u32 first, std::initializer_list<std::pair<u64, u64>> buffers) {
        const Mark mark(g);
        const GuestAddr handles = g.scratch(32), offsets = g.scratch(32);
        u32 count = 0;
        for (const auto& [buffer, offset] : buffers) {
            g.put64(handles + count * 8, buffer);
            g.put64(offsets + count++ * 8, offset);
        }
        call(&VM::impl_vkCmdBindVertexBuffers, {word(cmd), word(first), word(count), word(handles), word(offsets)});
    }
    void bind_indices(u64 cmd, u64 offset, u32 type) {
        call(&VM::impl_vkCmdBindIndexBuffer, {word(cmd), wide(indices), wide(offset), word(type)});
    }
    void push(u64 cmd, std::array<float, 4> factor) {
        const Mark mark(g);
        const GuestAddr data = g.scratch(16);
        for (u32 i = 0; i < 4; ++i) g.putf(data + i * 4, factor[i]);
        call(&VM::impl_vkCmdPushConstants,
             {word(cmd), wide(layout), word(vk::shader_stage_fragment), word(0), word(16), word(data)});
    }
    void viewport(u64 cmd, u32 pixel) {
        const Mark mark(g);
        const GuestAddr data = g.scratch(24);
        g.putf(data, static_cast<float>(pixel % kSide));
        g.putf(data + 4, static_cast<float>(pixel / kSide));
        g.putf(data + 8, 1.0f);
        g.putf(data + 12, 1.0f);
        g.putf(data + 20, 1.0f);
        call(&VM::impl_vkCmdSetViewport, {word(cmd), word(0), word(1), word(data)});
    }
    void scissor(u64 cmd, u32 side) {
        const Mark mark(g);
        const GuestAddr data = g.scratch(16);
        g.put32(data + 8, side);
        g.put32(data + 12, side);
        call(&VM::impl_vkCmdSetScissor, {word(cmd), word(0), word(1), word(data)});
    }
    void draw_indexed(u64 cmd) {
        call(&VM::impl_vkCmdDrawIndexed, {word(cmd), word(6), word(1), word(0), word(0), word(0)});
    }
    void clear_pixel(u64 cmd, u32 pixel) {
        const usize mark = g.mark();
        const GuestAddr attachment = g.scratch(0x20), rect = g.scratch(0x20);
        g.put32(attachment, vk::aspect_color);
        g.putf(attachment + 8 + 4, 1.0f);   // green
        g.putf(attachment + 8 + 12, 1.0f);
        g.put32(rect, pixel % kSide);
        g.put32(rect + 4, pixel / kSide);
        g.put32(rect + 8, 1);
        g.put32(rect + 12, 1);
        g.put32(rect + 20, 1);
        g.call(&VM::impl_vkCmdClearAttachments, {cmd, 1, attachment, 1, rect});
        g.rewind(mark);
    }

    /// Everything a white pixel needs.
    void bind_all(u64 cmd) {
        bind_pipeline(cmd, pipeline);
        bind_set(cmd, sets[0], 0);
        bind_vertices(cmd, 0, {{corners, 0}, {tints, 0}});
        bind_indices(cmd, 0, vk::index_type_uint16);
        push(cmd, {1, 1, 1, 1});
        scissor(cmd, kSide);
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
        EXPECT_TRUE(v.memory.read_bytes(m_pixels, reinterpret_cast<Byte*>(pixels.data()), pixels.size() * 4).is_ok());
        return pixels;
    }

    VulkanGuest v;
    Caller call;
    GuestThread& g;
    u64 geometry_memory{0}, index_memory{0};
    u64 corners{0}, tints{0}, yellow_tints{0}, indices{0}, arguments{0}, uniforms{0};
    u64 layout{0}, pass{0}, framebuffer{0}, pipeline{0}, other_pipeline{0};
    u64 discarding_pass{0}, discarding_framebuffer{0};
    std::array<u64, 2> sets{};

private:
    struct Mark {
        explicit Mark(GuestThread& thread) : g(thread), at(thread.mark()) {}
        ~Mark() { g.rewind(at); }
        GuestThread& g;
        usize at;
    };

    void fill() {
        const auto write = [&](GuestAddr at, const auto& data) {
            EXPECT_TRUE(v.memory.write_bytes(at, reinterpret_cast<const Byte*>(data.data()),
                                             data.size() * sizeof(data[0])).is_ok());
        };
        using Colour = std::array<float, 4>;
        constexpr Colour white{1, 1, 1, 1}, blue{0, 0, 1, 1}, yellow{1, 1, 0, 1}, cyan{0, 1, 1, 1}, magenta{1, 0, 1, 1};
        std::vector<std::array<float, 2>> corner;
        for (u32 quad = 0; quad < 3; ++quad) corner.insert(corner.end(), {{0, 0}, {1, 0}, {0, 1}, {1, 1}});
        corner.insert(corner.end(), {{0, 0}, {1, 0}, {0, 1}, {0, 1}, {1, 0}, {1, 1}});
        write(m_geometry, corner);
        const auto tint = [&](GuestAddr at, Colour a, Colour b, Colour c, Colour list) {
            std::vector<Colour> all;
            for (const Colour& quad : {a, b, c}) all.insert(all.end(), 4, quad);
            all.insert(all.end(), 6, list);
            write(at, all);
        };
        tint(m_geometry + 0x800, white, cyan, magenta, yellow);
        tint(m_geometry + 0x800 + kBlueTints, blue, blue, blue, blue);
        tint(m_geometry + 0x1000, yellow, yellow, yellow, yellow);
        write(m_indices, std::vector<u16>{0, 1, 2, 2, 1, 3});
        write(m_indices + kCyanIndices, std::vector<u16>{4, 5, 6, 6, 5, 7});
        write(m_indices + kWideIndices, std::vector<u32>{8, 9, 10, 10, 9, 11});
        // vkCmdDrawIndexedIndirect of the cyan quad, then vkCmdDrawIndirect of the list.
        write(m_geometry + 0x2000, std::vector<u32>{6, 1, 0, 4, 0, 0, 0, 0});
        write(m_geometry + 0x2020, std::vector<u32>{6, 1, kList, 0});
        write(m_uniforms, std::vector<Colour>{white});
        write(m_uniforms + kRedOffset, std::vector<Colour>{{1, 0, 0, 1}});
        write(m_uniforms + 0x200, std::vector<Colour>{{0, 1, 0, 1}});
    }

    GuestAddr m_geometry{0}, m_indices{0}, m_uniforms{0}, m_pixels{0};
    u64 m_vs{0}, m_fs{0}, m_target{0}, m_readback{0}, m_pool{0};
};

/// Records a draw, one change, and a draw of the same pixel, for every kind
/// of change; returns what the pixels must be.
std::map<u32, u32> record_every_change(Scene& s, u64 cmd) {
    std::map<u32, u32> expected;
    u32 pixel = 0;
    const auto changed = [&](u32 colour, const std::function<void()>& change, const std::function<void()>& back) {
        s.viewport(cmd, pixel);
        s.draw_indexed(cmd);
        change();
        s.draw_indexed(cmd);
        back();
        expected[pixel++] = colour;
        // And back: the next pixel is white first.
        s.viewport(cmd, pixel);
        s.draw_indexed(cmd);
        expected[pixel++] = kWhite;
    };
    s.bind_all(cmd);
    changed(0xFFFF0033u, [&] { s.bind_pipeline(cmd, s.other_pipeline); }, [&] { s.bind_pipeline(cmd, s.pipeline); });
    changed(0xFF0000FFu, [&] { s.bind_set(cmd, s.sets[0], Scene::kRedOffset); }, [&] { s.bind_set(cmd, s.sets[0], 0); });
    changed(0xFF00FF00u, [&] { s.bind_set(cmd, s.sets[1], 0); }, [&] { s.bind_set(cmd, s.sets[0], 0); });
    changed(0xFFFF0000u, [&] { s.bind_vertices(cmd, 1, {{s.tints, Scene::kBlueTints}}); },
            [&] { s.bind_vertices(cmd, 1, {{s.tints, 0}}); });
    changed(0xFF00FFFFu, [&] { s.bind_vertices(cmd, 0, {{s.corners, 0}, {s.yellow_tints, 0}}); },
            [&] { s.bind_vertices(cmd, 0, {{s.corners, 0}, {s.tints, 0}}); });
    changed(0xFFFFFF00u, [&] { s.bind_indices(cmd, Scene::kCyanIndices, vk::index_type_uint16); },
            [&] { s.bind_indices(cmd, 0, vk::index_type_uint16); });
    changed(0xFFFF00FFu, [&] { s.bind_indices(cmd, Scene::kWideIndices, vk::index_type_uint32); },
            [&] { s.bind_indices(cmd, 0, vk::index_type_uint16); });
    changed(0xFF003300u, [&] { s.push(cmd, {0, 0.2f, 0, 1}); }, [&] { s.push(cmd, {1, 1, 1, 1}); });
    // A scissor that leaves nothing: the draw is skipped, whatever else changed.
    changed(kWhite, [&] { s.scissor(cmd, 0), s.push(cmd, {0, 0, 0, 1}); },
            [&] { s.scissor(cmd, kSide), s.push(cmd, {1, 1, 1, 1}); });
    // The same buffers bound again.
    changed(kWhite, [&] { s.bind_vertices(cmd, 0, {{s.corners, 0}, {s.tints, 0}}); }, [] {});
    // Draws of the other kinds in between.
    const auto other_draw = [&](u32 colour, const std::function<void()>& draw) {
        s.viewport(cmd, pixel);
        draw();
        expected[pixel++] = colour;
        s.viewport(cmd, pixel);
        s.draw_indexed(cmd);
        expected[pixel++] = kWhite;
    };
    other_draw(0xFF00FFFFu, [&] { s.call(&VM::impl_vkCmdDraw, {word(cmd), word(6), word(1), word(Scene::kList), word(0)}); });
    other_draw(0xFFFFFF00u, [&] {
        s.call(&VM::impl_vkCmdDrawIndexedIndirect, {word(cmd), wide(s.arguments), wide(0), word(1), word(20)});
    });
    other_draw(0xFF00FFFFu, [&] {
        s.call(&VM::impl_vkCmdDrawIndirect, {word(cmd), wide(s.arguments), wide(0x20), word(1), word(16)});
    });
    other_draw(kClear, [&] { s.call(&VM::impl_vkCmdDrawIndexed, {word(cmd), word(0), word(1), word(0), word(0), word(0)}); });
    // A clear between two draws of one pass keeps its place.
    s.viewport(cmd, pixel);
    s.draw_indexed(cmd);
    s.clear_pixel(cmd, pixel);
    expected[pixel++] = 0xFF00FF00u;
    s.viewport(cmd, pixel);
    s.clear_pixel(cmd, pixel);
    s.draw_indexed(cmd);
    expected[pixel++] = kWhite;
    expected[pixel] = kClear;
    return expected;
}

void check(const std::vector<u32>& pixels, const std::map<u32, u32>& expected) {
    for (const auto& [pixel, colour] : expected) {
        EXPECT_EQ(pixels[pixel], colour) << "pixel " << pixel << std::hex << ": " << pixels[pixel] << " not " << colour;
    }
}

class VulkanDrawState : public ::testing::TestWithParam<bool> {
protected:
    void SetUp() override {
        if (!::vitreo::graphics::MetalDevice::instance().available()) GTEST_SKIP() << "no Metal device";
    }
};
INSTANTIATE_TEST_SUITE_P(Guests, VulkanDrawState, ::testing::Bool(),
                         [](const auto& guest) { return guest.param ? "X64" : "X86"; });

TEST_P(VulkanDrawState, EachChangeAloneReachesTheNextDraw) {
    Scene s(GetParam());
    const u64 cmd = s.command();
    // Twice: the second recording starts from what the first one left.
    for (u32 round = 0; round < 2; ++round) {
        SCOPED_TRACE(round);
        ASSERT_EQ(s.v.begin(s.g, cmd), 0u);
        s.begin_pass(cmd);
        const auto expected = record_every_change(s, cmd);
        s.end_pass(cmd);
        ASSERT_EQ(s.end(cmd), 0u);
        check(s.run(cmd), expected);
    }
}

/// Vulkan spec "Fragment Output Interface": components of the attachment the
/// output does not have get undefined values; the others are the shader's.
TEST_P(VulkanDrawState, AFragmentOutputMayHaveFewerComponentsThanItsAttachment) {
    Scene s(GetParam());
    const u64 vs = s.v.shader(kVertexShader, ::vitreo::graphics::ShaderStage::Vertex);
    const auto pipeline = [&](const char* type, const char* value) {
        const std::string source = std::string("#version 450\nlayout(location = 0) in vec4 v_colour;\n") +
                                   "layout(location = 0) out " + type + " o;\nvoid main() { o = " + value + "; }\n";
        return s.v.graphics_pipeline(vs, s.v.shader(source.c_str(), ::vitreo::graphics::ShaderStage::Fragment), s.layout,
                                     s.pass);
    };
    const u64 one = pipeline("float", "v_colour.x * 0.2"), three = pipeline("vec3", "v_colour.xyz * vec3(0.2, 0.4, 0.6)");
    const u64 cmd = s.command();
    ASSERT_EQ(s.v.begin(s.g, cmd), 0u);
    s.begin_pass(cmd);
    s.bind_all(cmd);
    s.bind_pipeline(cmd, one);
    s.viewport(cmd, 0);
    s.draw_indexed(cmd);
    s.bind_pipeline(cmd, three);
    s.viewport(cmd, 1);
    s.draw_indexed(cmd);
    s.end_pass(cmd);
    ASSERT_EQ(s.end(cmd), 0u);
    const auto pixels = s.run(cmd);
    EXPECT_EQ(pixels[0] & 0xFFu, 0x33u);
    EXPECT_EQ(pixels[1] & 0xFFFFFFu, 0x996633u);
}

/// The queue's threads change fences, queries and the states of command
/// buffers whenever a submission begins or ends. No command being recorded
/// waits for that, on any thread.
TEST_P(VulkanDrawState, RecordingDoesNotWaitForTheQueue) {
    Scene s(GetParam());
    const u64 cmd = s.command();
    const usize mark = s.g.mark();
    const GuestAddr info = s.g.scratch(0x40), barrier = s.g.scratch(0x20), list = s.g.scratch(16);
    s.g.put32(info, vk::EventCreateInfo_type);
    const u64 event = s.v.create(&VM::impl_vkCreateEvent, info);
    const auto query_pool = [&](u32 type) {
        s.g.put32(info, vk::QueryPoolCreateInfo_type);
        s.g.put32(info + at64(vk::QueryPoolCreateInfo_queryType), type);
        s.g.put32(info + at64(vk::QueryPoolCreateInfo_queryCount), 2);
        return s.v.create(&VM::impl_vkCreateQueryPool, info);
    };
    const u64 samples = query_pool(vk::query_type_occlusion), times = query_pool(vk::query_type_timestamp);
    GuestAddr bytes = 0;
    const u64 memory = s.v.host_memory(0x4000, bytes);
    const u64 scratch = s.v.buffer(0x1000, vk::buffer_transfer_src | vk::buffer_transfer_dst, memory, 0);
    const u64 kernel = s.v.compute_pipeline(
        s.v.shader("#version 450\nlayout(local_size_x = 1) in;\nvoid main() {}\n", ::vitreo::graphics::ShaderStage::Compute),
        s.layout);
    s.g.put32(barrier, vk::MemoryBarrier_type);
    s.g.put32(barrier + at64(vk::MemoryBarrier_srcAccessMask), vk::access_memory_write);
    s.g.put32(barrier + at64(vk::MemoryBarrier_dstAccessMask), vk::access_memory_read | vk::access_memory_write);
    s.g.put64(list, event);
    const GuestAddr region = s.g.scratch(24), word_at = s.g.scratch(4);
    s.g.put64(region + 8, 0x100);
    s.g.put64(region + 16, 0x100);
    s.g.put32(word_at, 0x12345678);
    ASSERT_EQ(s.v.begin(s.g, cmd), 0u);

    std::map<u32, u32> expected;
    std::promise<void> recorded;
    std::thread recorder;
    bool in_time = false;
    {
        const auto queue = s.v.manager.hold_queue_for_test();
        recorder = std::thread([&] {
            s.call(&VM::impl_vkCmdSetDeviceMask, {word(cmd), word(1)});
            s.call(&VM::impl_vkCmdResetQueryPool, {word(cmd), wide(samples), word(0), word(2)});
            s.call(&VM::impl_vkCmdResetQueryPool, {word(cmd), wide(times), word(0), word(2)});
            s.call(&VM::impl_vkCmdWriteTimestamp, {word(cmd), word(vk::stage_top), wide(times), word(0)});
            s.call(&VM::impl_vkCmdFillBuffer, {word(cmd), wide(scratch), wide(0), wide(0x100), word(0xABABABAB)});
            s.call(&VM::impl_vkCmdUpdateBuffer, {word(cmd), wide(scratch), wide(0x80), wide(4), word(word_at)});
            s.call(&VM::impl_vkCmdPipelineBarrier, {word(cmd), word(vk::stage_all), word(vk::stage_all), word(0), word(1),
                                                    word(barrier), word(0), word(0), word(0), word(0)});
            s.call(&VM::impl_vkCmdCopyBuffer, {word(cmd), wide(scratch), wide(scratch), word(1), word(region)});
            s.call(&VM::impl_vkCmdSetEvent, {word(cmd), wide(event), word(vk::stage_all)});
            s.call(&VM::impl_vkCmdWaitEvents, {word(cmd), word(1), word(list), word(vk::stage_all), word(vk::stage_all),
                                               word(1), word(barrier), word(0), word(0), word(0), word(0)});
            s.call(&VM::impl_vkCmdBindPipeline, {word(cmd), word(vk::bind_compute), wide(kernel)});
            s.call(&VM::impl_vkCmdDispatch, {word(cmd), word(1), word(1), word(1)});
            s.write_set(s.sets[1], s.uniforms, 0x200);
            s.begin_pass(cmd);
            s.call(&VM::impl_vkCmdBeginQuery, {word(cmd), wide(samples), word(0), word(0)});
            expected = record_every_change(s, cmd);
            s.call(&VM::impl_vkCmdEndQuery, {word(cmd), wide(samples), word(0)});
            s.end_pass(cmd);
            s.call(&VM::impl_vkCmdWriteTimestamp, {word(cmd), word(vk::stage_bottom), wide(times), word(1)});
            s.call(&VM::impl_vkCmdCopyQueryPoolResults,
                   {word(cmd), wide(samples), word(0), word(1), wide(scratch), wide(0x200), wide(8), word(vk::query_result_64)});
            recorded.set_value();
        });
        in_time = recorded.get_future().wait_for(std::chrono::seconds(20)) == std::future_status::ready;
    }
    recorder.join();
    EXPECT_TRUE(in_time) << "a command waited for the queue";
    ASSERT_EQ(s.end(cmd), 0u);
    check(s.run(cmd), expected);
    const auto word_of = [&](GuestAddr at) { return s.v.memory.read_u32(bytes + at).value_or(0); };
    EXPECT_EQ(word_of(0x100), 0xABABABABu);
    EXPECT_EQ(word_of(0x180), 0x12345678u);
    EXPECT_GT(word_of(0x200), 0u);
    EXPECT_EQ(s.g.call(&VM::impl_vkGetEventStatus, {s.v.device, event}), static_cast<u32>(vk::event_set));
    s.g.rewind(mark);
}

TEST_P(VulkanDrawState, SecondaryDrawsKeepTheStateTheyWereRecordedWith) {
    Scene s(GetParam());
    const u64 cmd = s.command(), secondary = s.command(true), first = s.command(true);
    // Another secondary before it leaves other state in the primary.
    ASSERT_EQ(s.begin_secondary(first), 0u);
    s.bind_all(first);
    s.bind_pipeline(first, s.other_pipeline);
    s.bind_set(first, s.sets[1], 0);
    s.bind_vertices(first, 1, {{s.yellow_tints, 0}});
    s.viewport(first, kSide * kSide - 1);
    s.draw_indexed(first);
    ASSERT_EQ(s.end(first), 0u);
    ASSERT_EQ(s.begin_secondary(secondary), 0u);
    auto expected = record_every_change(s, secondary);
    ASSERT_EQ(s.end(secondary), 0u);
    expected[kSide * kSide - 1] = 0xFFFF0033u;
    ASSERT_EQ(s.v.begin(s.g, cmd), 0u);
    s.begin_pass(cmd, vk::subpass_secondary);
    const GuestAddr list = s.g.scratch(16);
    s.g.put64(list, first);
    s.g.put64(list + 8, secondary);
    s.g.call(&VM::impl_vkCmdExecuteCommands, {cmd, 2, list});
    s.end_pass(cmd);
    ASSERT_EQ(s.end(cmd), 0u);
    check(s.run(cmd), expected);
}

TEST_P(VulkanDrawState, StateSetInOnePassHoldsInTheNext) {
    Scene s(GetParam());
    const u64 cmd = s.command();
    ASSERT_EQ(s.v.begin(s.g, cmd), 0u);
    s.begin_pass(cmd);
    s.bind_all(cmd);
    s.viewport(cmd, 0);
    s.draw_indexed(cmd);
    s.end_pass(cmd);
    s.begin_pass(cmd);  // clears
    s.viewport(cmd, 1);
    s.draw_indexed(cmd);
    s.end_pass(cmd);
    ASSERT_EQ(s.end(cmd), 0u);
    check(s.run(cmd), {{0, kClear}, {1, kWhite}, {2, kClear}});
}

TEST_P(VulkanDrawState, LoadOpDontCareSkipsTheLoadOfAWholeAttachmentOnly) {
    // The first pass draws pixel 15; the second loads with DONT_CARE.
    Scene s(GetParam());
    auto& stream = ::vitreo::graphics::MetalSubmitQueue::instance();
    constexpr u32 kGreen = 0xFF00FF00u;
    enum class Second { Whole, Part, ClearFirst, Interrupted };
    for (const Second kind : {Second::Whole, Second::Part, Second::ClearFirst, Second::Interrupted}) {
        SCOPED_TRACE(static_cast<int>(kind));
        const u64 cmd = s.command();
        ASSERT_EQ(s.v.begin(s.g, cmd), 0u);
        s.begin_pass(cmd);
        s.bind_all(cmd);
        s.viewport(cmd, kSide - 1);
        s.draw_indexed(cmd);
        s.end_pass(cmd);
        s.v.full_barrier(s.g, cmd);
        s.begin_discarding_pass(cmd, kind == Second::Part ? kSide / 2 : kSide);
        // Contents an attachment clear defined are loaded by the first draw.
        if (kind == Second::ClearFirst) s.clear_pixel(cmd, 3);
        s.viewport(cmd, 0);
        s.draw_indexed(cmd);
        // The clear takes passes of its own between the two draws.
        if (kind == Second::Interrupted) s.clear_pixel(cmd, 3);
        s.viewport(cmd, 1);
        s.draw_indexed(cmd);
        s.end_pass(cmd);
        ASSERT_EQ(s.end(cmd), 0u);
        const u64 before = stream.loads_discarded();
        const auto pixels = s.run(cmd);
        const bool skipped = kind == Second::Whole || kind == Second::Interrupted;
        EXPECT_EQ(stream.loads_discarded() - before, skipped ? 1u : 0u);
        std::map<u32, u32> expected{{0, kWhite}, {1, kWhite}};
        // Outside the render area nothing changes.
        if (kind == Second::Part) expected[kSide - 1] = kWhite;
        if (kind == Second::ClearFirst || kind == Second::Interrupted) expected[3] = kGreen;
        check(pixels, expected);
    }
}

TEST_P(VulkanDrawState, ObjectsDestroyedBetweenDraws) {
    Scene s(GetParam());
    const auto recording = [&](const std::function<void(u64)>& between) {
        const u64 cmd = s.command();
        EXPECT_EQ(s.v.begin(s.g, cmd), 0u);
        s.begin_pass(cmd);
        s.bind_all(cmd);
        s.viewport(cmd, 0);
        s.draw_indexed(cmd);
        between(cmd);
        s.viewport(cmd, 1);
        s.draw_indexed(cmd);
        s.end_pass(cmd);
        return std::pair{cmd, s.end(cmd)};
    };
    // Others' objects: nothing of this recording changes.
    const u64 unused = s.make_pipeline(), spare = s.v.allocate(0x4000, 1);
    const auto [kept, result] = recording([&](u64) {
        s.g.call(&VM::impl_vkDestroyPipeline, {s.v.device, unused, 0});
        s.g.call(&VM::impl_vkFreeMemory, {s.v.device, spare, 0});
    });
    ASSERT_EQ(result, 0u);
    check(s.run(kept), {{0, kWhite}, {1, kWhite}, {2, kClear}});
    // A set written after it was bound, a pipeline and memory the next draw
    // needs: it is refused, and with it the command buffer.
    EXPECT_NE(recording([&](u64) { s.write_set(s.sets[0], s.uniforms, 0); }).second, 0u);
    const u64 doomed = s.make_pipeline();
    EXPECT_NE(recording([&](u64 cmd) {
                  s.bind_pipeline(cmd, doomed);
                  s.draw_indexed(cmd);
                  s.g.call(&VM::impl_vkDestroyPipeline, {s.v.device, doomed, 0});
              }).second, 0u);
    EXPECT_NE(recording([&](u64) { s.g.call(&VM::impl_vkFreeMemory, {s.v.device, s.index_memory, 0}); }).second, 0u);
    EXPECT_NE(recording([&](u64) { s.g.call(&VM::impl_vkFreeMemory, {s.v.device, s.geometry_memory, 0}); }).second, 0u);
}

TEST_P(VulkanDrawState, BindCommandsRefuseWhatTheyCannotRead) {
    Scene s(GetParam());
    constexpr GuestAddr kNowhere = 0x7F000000;
    const auto refused = [&](const std::function<void(u64)>& bind) {
        const u64 cmd = s.command();
        EXPECT_EQ(s.v.begin(s.g, cmd), 0u);
        s.bind_all(cmd);
        bind(cmd);
        return s.end(cmd) != 0;
    };
    const GuestAddr list = s.g.scratch(32), offsets = s.g.scratch(32);
    s.g.put64(list, s.corners);
    s.g.put64(list + 8, s.tints);
    EXPECT_FALSE(refused([](u64) {}));
    const auto vertices = [&](GuestAddr handles, GuestAddr starts, u32 first, u32 count) {
        return refused([&](u64 cmd) {
            s.call(&VM::impl_vkCmdBindVertexBuffers, {word(cmd), word(first), word(count), word(handles), word(starts)});
        });
    };
    EXPECT_FALSE(vertices(list, offsets, 0, 2));
    EXPECT_TRUE(vertices(kNowhere, offsets, 0, 2));
    EXPECT_TRUE(vertices(list, kNowhere, 0, 2));
    EXPECT_TRUE(vertices(list, offsets, 31, 2));
    s.g.put64(offsets + 8, 0x800);  // at the buffer's end
    EXPECT_TRUE(vertices(list, offsets, 0, 2));
    s.g.put64(offsets + 8, 0);
    const GuestAddr set = s.g.scratch(8), dynamic = s.g.scratch(8);
    s.g.put64(set, s.sets[0]);
    const auto bind_sets = [&](GuestAddr handles, u32 count, GuestAddr values) {
        return refused([&](u64 cmd) {
            s.call(&VM::impl_vkCmdBindDescriptorSets, {word(cmd), word(vk::bind_graphics), wide(s.layout), word(0), word(1),
                                                       word(handles), word(count), word(values)});
        });
    };
    EXPECT_FALSE(bind_sets(set, 1, dynamic));
    EXPECT_TRUE(bind_sets(kNowhere, 1, dynamic));
    EXPECT_TRUE(bind_sets(set, 1, kNowhere));
    EXPECT_TRUE(bind_sets(set, 0, dynamic));   // one offset too few
    EXPECT_TRUE(bind_sets(set, 2, dynamic));   // and too many
    s.g.put32(dynamic, 4);                     // not aligned
    EXPECT_TRUE(bind_sets(set, 1, dynamic));
    s.g.put32(dynamic, 0x1000);                // past the buffer
    EXPECT_TRUE(bind_sets(set, 1, dynamic));
    s.g.put64(set, s.pipeline);                // no set
    s.g.put32(dynamic, 0);
    EXPECT_TRUE(bind_sets(set, 1, dynamic));
}

/// VUID-vkCmdBindVertexBuffers-pOffsets-00626, -pBuffers-00627, -00628;
/// VUID-vkCmdBindIndexBuffer-offset-00431, -00432, -buffer-00433, -00434.
TEST_P(VulkanDrawState, AVertexOrIndexBufferIsCheckedWhenItIsBound) {
    Scene s(GetParam());
    GuestThread& g = s.g;
    const auto valid = [&](const std::function<void(u64)>& record) {
        const u64 cmd = s.command();
        EXPECT_EQ(s.v.begin(g, cmd), 0u);
        s.bind_all(cmd);
        record(cmd);
        return s.end(cmd) == 0;
    };
    const auto vertices = [&](u64 cmd, u64 buffer, u64 offset) { s.bind_vertices(cmd, 1, {{buffer, offset}}); };
    const auto as_indices = [&](u64 cmd, u64 buffer, u64 offset, u32 type) {
        s.call(&VM::impl_vkCmdBindIndexBuffer, {word(cmd), wide(buffer), wide(offset), word(type)});
    };
    const auto binds_vertices = [&](u64 buffer, u64 offset) {
        return valid([&](u64 cmd) { vertices(cmd, buffer, offset); });
    };
    const auto binds_indices = [&](u64 buffer, u64 offset, u32 type = vk::index_type_uint16) {
        return valid([&](u64 cmd) { as_indices(cmd, buffer, offset, type); });
    };
    GuestAddr mapped = 0;
    const u64 memory = s.v.host_memory(0x4000, mapped);
    const u64 both = s.v.buffer(0x100, vk::buffer_vertex_usage | vk::buffer_index_usage, memory, 0x100);
    EXPECT_TRUE(binds_vertices(both, 0));
    EXPECT_TRUE(binds_indices(both, 0));
    EXPECT_TRUE(binds_vertices(both, 0xFF));
    EXPECT_FALSE(binds_vertices(both, 0x100));
    EXPECT_FALSE(binds_vertices(both, ~u64{0}));
    EXPECT_TRUE(binds_indices(both, 0xFE));
    EXPECT_FALSE(binds_indices(both, 0x100));
    EXPECT_FALSE(binds_indices(both, 0xFF)) << "not aligned";
    EXPECT_FALSE(binds_indices(both, 0xFE, vk::index_type_uint32)) << "not aligned";
    EXPECT_FALSE(binds_indices(both, 0, 7)) << "no such type";
    EXPECT_FALSE(binds_vertices(s.indices, 0)) << "not its usage";
    EXPECT_FALSE(binds_indices(s.tints, 0)) << "not its usage";
    for (const u64 other : {u64{0}, s.pipeline, s.uniforms, both + (u64{1} << 24), ~u64{0}}) {
        EXPECT_FALSE(binds_vertices(other, 0)) << other;
        EXPECT_FALSE(binds_indices(other, 0)) << other;
    }

    // Without memory; then with it.
    const usize mark = g.mark();
    const GuestAddr info = g.scratch(0x40);
    g.put32(info, 12);  // VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO
    g.put64(info + 24, 0x100);
    g.put32(info + 32, vk::buffer_vertex_usage | vk::buffer_index_usage);
    const u64 late = s.v.create(&VM::impl_vkCreateBuffer, info);
    g.rewind(mark);
    EXPECT_FALSE(binds_vertices(late, 0));
    EXPECT_FALSE(binds_indices(late, 0));
    EXPECT_EQ(g.call(&VM::impl_vkBindBufferMemory, {s.v.device, late, memory, 0x300}), 0u);
    EXPECT_TRUE(binds_vertices(late, 0));
    EXPECT_TRUE(binds_indices(late, 0));

    // Destroyed, also between two times the same is bound.
    const usize left = s.v.manager.buffer_count() - 1;
    EXPECT_FALSE(valid([&](u64 cmd) {
        vertices(cmd, late, 0);
        vertices(cmd, late, 0);
        g.call(&VM::impl_vkDestroyBuffer, {s.v.device, late, 0});
        EXPECT_EQ(s.v.manager.buffer_count(), left);
        vertices(cmd, late, 0);
    }));
    EXPECT_FALSE(binds_vertices(late, 0));
    EXPECT_FALSE(binds_indices(late, 0));

    // Its memory is gone: what draws with it is refused.
    const auto draws = [&](const std::function<void(u64)>& record) {
        return valid([&](u64 cmd) {
            record(cmd);
            s.begin_pass(cmd);
            s.viewport(cmd, 0);
            s.draw_indexed(cmd);
            s.end_pass(cmd);
        });
    };
    EXPECT_TRUE(draws([&](u64 cmd) { vertices(cmd, both, 0); }));
    EXPECT_TRUE(draws([&](u64 cmd) { as_indices(cmd, both, 0, vk::index_type_uint16); }));
    g.call(&VM::impl_vkFreeMemory, {s.v.device, memory, 0});
    EXPECT_FALSE(draws([&](u64 cmd) { vertices(cmd, both, 0); }));
    EXPECT_FALSE(draws([&](u64 cmd) { as_indices(cmd, both, 0, vk::index_type_uint16); }));
    EXPECT_TRUE(draws([](u64) {}));
}

} // namespace
