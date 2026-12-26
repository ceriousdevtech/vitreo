// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_vulkan_recording.cpp
/// @brief Recording Vulkan command buffers from many guest threads: what a
/// frame costs, and that sets, pools and command buffers keep their documented
/// lifetimes while another thread submits and retires.
///
/// FrameCost has the shape of an engine that records its draws in parallel and
/// builds a new descriptor set for each: every thread resets its descriptor
/// pool, begins its command buffers and, for each draw, allocates a set,
/// writes it, binds it with a dynamic offset, binds vertex buffers and draws.
/// The main thread submits the previous frame and waits for the one before it
/// at the same time, and one more thread does what loading does meanwhile. It
/// checks the pixels, and with
///   VITREO_VULKAN_RECORD_BENCH=<frames>
/// prints the CPU time per draw and per call (8 threads, 5,000 draws a frame);
/// otherwise it runs a few small frames as a test. The benchmark loads nothing
/// unless VITREO_VULKAN_RECORD_LOADS=<loads per frame> says so, and submits
/// once a frame, or VITREO_VULKAN_RECORD_SUBMITS=<submissions> times more: an
/// engine hands its frame over in dozens of pieces, while it records the next.

#include "vulkan_guest.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <thread>

#include <mach/mach_time.h>
#include <pthread.h>
#include <time.h>

namespace vitreo::test {
namespace {

using VM = VulkanManager;

[[nodiscard]] u64 thread_cpu_ns() { return clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID); }
[[nodiscard]] u64 wall_ns() { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

/// Persistent guest threads that run one job per frame.
class Crew {
public:
    Crew(u32 count, std::function<void(u32 thread, u32 frame)> job) : m_job(std::move(job)) {
        for (u32 t = 0; t < count; ++t) {
            m_threads.emplace_back([this, t] {
                pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
                for (u32 seen = 0;;) {
                    m_frame.wait(seen);
                    seen = m_frame.load();
                    if (m_stop) return;
                    m_job(t, seen - 1);
                    if (m_running.fetch_sub(1) == 1) m_running.notify_all();
                }
            });
        }
    }
    ~Crew() {
        m_stop = true;
        m_frame.fetch_add(1);
        m_frame.notify_all();
        for (auto& thread : m_threads) thread.join();
    }
    void start() {
        m_running = static_cast<u32>(m_threads.size());
        m_frame.fetch_add(1);
        m_frame.notify_all();
    }
    void finish() {
        for (u32 left = m_running.load(); left != 0; left = m_running.load()) m_running.wait(left);
    }

private:
    std::function<void(u32, u32)> m_job;
    std::atomic<u32> m_frame{0};
    std::atomic<u32> m_running{0};
    std::atomic<bool> m_stop{false};
    std::vector<std::thread> m_threads;
};

// -----------------------------------------------------------------------------
// The frame
// -----------------------------------------------------------------------------

enum Call : u32 {
    kResetPool, kBegin, kAllocate, kUpdate, kBindSets, kBindVertex, kBindIndex, kBindPipeline, kPush,
    kDraw, kBarrier, kBeginPass, kEndPass, kViewport, kEnd, kCallKinds
};
constexpr const char* kCallNames[kCallKinds] = {
    "ResetDescriptorPool", "BeginCommandBuffer", "AllocateDescriptorSets", "UpdateDescriptorSets",
    "CmdBindDescriptorSets", "CmdBindVertexBuffers", "CmdBindIndexBuffer", "CmdBindPipeline",
    "CmdPushConstants", "CmdDrawIndexed", "CmdPipelineBarrier", "CmdBeginRenderPass",
    "CmdEndRenderPass", "CmdSetViewport/Scissor", "EndCommandBuffer"};

struct CallTimes {
    std::array<u64, kCallKinds> ticks{};
    std::array<u64, kCallKinds> calls{};
};

struct FrameShape {
    u32 threads{8};
    u32 draws{625};  ///< per thread
    u32 commands{2};  ///< command buffers per thread
    u32 draws_per_pass{50};
    /// Different texture views (four times as many) and constant buffers the
    /// draws go through: an engine's sets name thousands of objects.
    u32 spread{1024};
    /// Different vertex and index buffers.
    u32 meshes{1024};
};

constexpr u32 kSize = 32;
constexpr u32 kInFlight = 3;
constexpr u32 kSlice = 256;
constexpr u64 kMeshBytes = 0x800;

constexpr const char* kVertexShader = R"(
#version 450
layout(location = 0) in vec2 corner;
layout(location = 1) in vec4 tint;
layout(set = 0, binding = 0) uniform Draw { vec4 rect; vec4 colour; } draw;
layout(location = 0) out vec4 v_colour;
void main() {
    gl_Position = vec4(draw.rect.xy + corner * draw.rect.zw, 0.0, 1.0);
    v_colour = draw.colour * tint;
}
)";
constexpr const char* kFragmentShader = R"(
#version 450
layout(location = 0) in vec4 v_colour;
layout(set = 0, binding = 1) readonly buffer Scale { vec4 scale[]; };
layout(set = 0, binding = 2) uniform texture2D images[4];
layout(set = 0, binding = 3) uniform sampler nearest;
layout(set = 0, binding = 4) uniform Material { vec4 factor; } material;
layout(push_constant) uniform P { vec4 factor; } p;
layout(location = 0) out vec4 o;
void main() {
    vec4 t = texture(sampler2D(images[0], nearest), vec2(0.5)) * texture(sampler2D(images[3], nearest), vec2(0.5));
    o = v_colour * scale[0] * t * material.factor * p.factor;
}
)";

/// The colour draw `draw` of thread `thread` in frame `frame` writes.
[[nodiscard]] u32 draw_colour(u32 frame, u32 thread, u32 draw) {
    const u32 mixed = (frame * 131 + thread * 31 + draw + 1) * 2654435761u;
    return 0xFF000000u | (mixed >> 8);
}

class FrameScene {
public:
    FrameScene(VulkanGuest& guest, FrameShape shape) : m_guest(guest), m_shape(shape) {
        VulkanGuest& v = guest;
        const u64 frame_bytes = u64{shape.threads} * shape.draws * kSlice;
        m_uniforms = v.host_memory(frame_bytes * kInFlight, m_uniform_at);
        m_uniform_buffer = v.buffer(frame_bytes * kInFlight, vk::buffer_uniform_usage, m_uniforms, 0);
        m_geometry = v.host_memory(0x4000, m_geometry_at);
        // All of the same bytes.
        for (u32 i = 0; i < m_shape.meshes; ++i) {
            m_meshes.push_back({{v.buffer(0x1000, vk::buffer_vertex_usage, m_geometry, 0),
                                 v.buffer(0x1000, vk::buffer_vertex_usage, m_geometry, 0x1000)},
                                v.buffer(0x1000, vk::buffer_index_usage, m_geometry, 0x2000)});
        }
        const float corners[8] = {0, 0, 1, 0, 0, 1, 1, 1};
        const u16 indices[6] = {0, 1, 2, 2, 1, 3};
        const std::vector<float> ones(0x100, 1.0f);
        // Each twice: the draws go from one mesh to the other and back.
        for (const u64 mesh : {u64{0}, kMeshBytes}) {
            write(m_geometry_at + mesh, corners, sizeof(corners));
            write(m_geometry_at + 0x1000 + mesh, ones.data(), 0x400);
            write(m_geometry_at + 0x2000 + mesh, indices, sizeof(indices));
        }
        write(m_geometry_at + 0x3000, ones.data(), 0x400);
        const u64 device_memory = v.allocate(4ull << 20, 0);
        for (u32 i = 0; i < 4; ++i) {
            m_images[i] = v.image(4, vk::image_sampled | vk::image_transfer_dst, device_memory, i * 0x10000ull, m_views[i]);
        }
        for (u32 i = 0; i < shape.spread; ++i) {
            for (u32 k = 0; k < 4; ++k) m_texture_views.push_back(i == 0 ? m_views[k] : v.image_view(m_images[k]));
            m_materials.push_back(v.buffer(0x1000, vk::buffer_uniform_usage | vk::buffer_storage_usage, m_geometry, 0x3000));
        }
        m_sampler = v.sampler();
        const u32 stages = vk::shader_stage_vertex | vk::shader_stage_fragment;
        const GuestBinding bindings[] = {
            {0, vk::descriptor_uniform_buffer_dynamic, 1, stages},
            {1, vk::descriptor_storage_buffer, 1, vk::shader_stage_fragment},
            {2, vk::descriptor_sampled_image, 4, vk::shader_stage_fragment},
            {3, vk::descriptor_sampler, 1, vk::shader_stage_fragment},
            {4, vk::descriptor_uniform_buffer, 1, vk::shader_stage_fragment},
        };
        m_set_layout = v.set_layout(bindings);
        m_layout = v.pipeline_layout({m_set_layout}, vk::shader_stage_fragment, 16);
        const u64 vs = v.shader(kVertexShader, ::vitreo::graphics::ShaderStage::Vertex);
        const u64 fs = v.shader(kFragmentShader, ::vitreo::graphics::ShaderStage::Fragment);
        m_threads.resize(shape.threads);
        m_readback = v.host_memory(u64{shape.threads} * kSize * kSize * 4, m_readback_at);
        m_readback_buffer = v.buffer(u64{shape.threads} * kSize * kSize * 4, vk::buffer_transfer_dst, m_readback, 0);
        for (u32 t = 0; t < shape.threads; ++t) {
            PerThread& p = m_threads[t];
            p.target = v.image(kSize, vk::image_color_attachment | vk::image_transfer_src, device_memory,
                               0x100000ull + t * 0x10000ull, p.view);
            u64 depth_view = 0;
            v.image(kSize, vk::image_depth_attachment, device_memory, 0x200000ull + t * 0x10000ull, depth_view,
                    vk::vkformat_d32_sfloat);
            p.pass = v.color_pass(kSize, p.view, vk::layout_transfer_src, p.framebuffer, depth_view);
            if (t == 0) {
                for (u64& pipeline : m_pipelines) pipeline = v.graphics_pipeline(vs, fs, m_layout, p.pass, true);
            }
            for (u32 slot = 0; slot < kInFlight; ++slot) {
                p.sets[slot] = v.descriptor_pool(shape.draws, {{vk::descriptor_uniform_buffer_dynamic, shape.draws},
                                                               {vk::descriptor_storage_buffer, shape.draws},
                                                               {vk::descriptor_sampled_image, shape.draws * 4},
                                                               {vk::descriptor_sampler, shape.draws},
                                                               {vk::descriptor_uniform_buffer, shape.draws}});
                p.commands[slot] = v.command_buffers(v.command_pool(2), shape.commands);
            }
            lay_out(p, v.worker(t));
        }
        for (u64& fence : m_fences) fence = v.fence(false);
        clear_images();
        const usize mark = v.main().mark();
        const GuestAddr queries = v.main().scratch(0x40);
        v.main().put32(queries, vk::QueryPoolCreateInfo_type);
        v.main().put32(queries + at64(vk::QueryPoolCreateInfo_queryType), vk::query_type_timestamp);
        v.main().put32(queries + at64(vk::QueryPoolCreateInfo_queryCount), kQueries);
        m_queries = v.create(&VM::impl_vkCreateQueryPool, queries);
        v.main().rewind(mark);
        m_load_pool = v.command_pool(0);
        m_load_command = v.command_buffers(m_load_pool, 1)[0];
    }

    /// What a loading thread does while the others record: memory allocated,
    /// mapped, filled and freed again, and a recording thrown away with its
    /// pool.
    void load(u32 loads) {
        GuestThread& g = m_guest.worker(m_shape.threads);
        const u64 device = m_guest.device;
        for (u32 i = 0; i < loads; ++i) {
            constexpr u64 kBytes = 4ull << 20;
            const usize mark = g.mark();
            const GuestAddr info = g.scratch(0x40), out = g.scratch(16), begin = g.scratch(0x40);
            g.put32(info, vk::MemoryAllocateInfo_type);
            g.put64(info + at64(vk::MemoryAllocateInfo_allocationSize), kBytes);
            g.put32(info + at64(vk::MemoryAllocateInfo_memoryTypeIndex), 1);
            bool ok = g.call(&VM::impl_vkAllocateMemory, {device, info, 0, out}) == 0;
            const u64 memory = g.get64(out);
            ok &= g.call(&VM::impl_vkMapMemory, {device, memory, 0, kBytes, 0, out}) == 0;
            const u32 word = i + 1;
            ok &= m_guest.memory.write_bytes(g.get64(out) + kBytes - 4, reinterpret_cast<const Byte*>(&word), 4).is_ok();
            g.call(&VM::impl_vkUnmapMemory, {device, memory});
            g.put32(begin, vk::CommandBufferBeginInfo_type);
            ok &= g.call(&VM::impl_vkBeginCommandBuffer, {m_load_command, begin}) == 0;
            for (u32 fill = 0; fill < 200; ++fill) {
                g.call(&VM::impl_vkCmdFillBuffer, {m_load_command, m_readback_buffer, 0, 256, fill});
            }
            ok &= g.call(&VM::impl_vkEndCommandBuffer, {m_load_command}) == 0;
            ok &= g.call(&VM::impl_vkResetCommandPool, {device, m_load_pool, 0}) == 0;
            g.call(&VM::impl_vkFreeMemory, {device, memory, 0});
            g.rewind(mark);
            if (!ok) m_load_failed = true;
        }
    }

    /// Thread `t` records frame `frame` into slot `frame % kInFlight`.
    template <bool Timed>
    void record(u32 t, u32 frame) {
        PerThread& p = m_threads[t];
        GuestThread& g = m_guest.worker(t);
        const u32 slot = frame % kInFlight;
        const u64 device = m_guest.device;
        CallTimes& times = p.times;
        const auto call = [&](Call kind, auto method, std::initializer_list<u64> args) {
            if constexpr (Timed) {
                g.load(args);
                const u64 start = mach_absolute_time();
                const u32 result = g.call(method, {});
                times.ticks[kind] += mach_absolute_time() - start;
                ++times.calls[kind];
                return result;
            } else {
                return g.call(method, args);
            }
        };
        bool ok = call(kResetPool, &VM::impl_vkResetDescriptorPool, {device, p.sets[slot], 0}) == 0;
        g.put64(p.allocate + at64(vk::DescriptorSetAllocateInfo_descriptorPool), p.sets[slot]);
        const u32 per_command = m_shape.draws / m_shape.commands;
        for (u32 c = 0; c < m_shape.commands; ++c) {
            const u64 command = p.commands[slot][c];
            ok &= call(kBegin, &VM::impl_vkBeginCommandBuffer, {command, p.begin}) == 0;
            const u32 first = c * per_command;
            const u32 last = c + 1 == m_shape.commands ? m_shape.draws : first + per_command;
            for (u32 draw = first; draw < last; ++draw) {
                if ((draw - first) % m_shape.draws_per_pass == 0) {
                    if (draw != first) call(kEndPass, &VM::impl_vkCmdEndRenderPass, {command});
                    call(kBarrier, &VM::impl_vkCmdPipelineBarrier,
                         {command, vk::stage_all, vk::stage_all, 0, 1, p.barrier, 0, 0, 0, 0});
                    call(kBeginPass, &VM::impl_vkCmdBeginRenderPass, {command, p.begin_pass, vk::subpass_inline});
                    call(kViewport, &VM::impl_vkCmdSetViewport, {command, 0, 1, p.viewport});
                    call(kViewport, &VM::impl_vkCmdSetScissor, {command, 0, 1, p.scissor});
                    call(kPush, &VM::impl_vkCmdPushConstants,
                         {command, m_layout, vk::shader_stage_fragment, 0, 16, p.push});
                }
                const u64 uniform = (u64{slot} * m_shape.threads + t) * m_shape.draws * kSlice + u64{draw} * kSlice;
                write_uniform(uniform, frame, t, draw);
                ok &= call(kAllocate, &VM::impl_vkAllocateDescriptorSets, {device, p.allocate, p.set}) == 0;
                describe(p, uniform, (draw * 7 + t * 131) % m_shape.spread);
                call(kUpdate, &VM::impl_vkUpdateDescriptorSets, {device, kWrites, p.writes, 0, 0});
                if (draw % 4 == 0 || draw == first) {
                    call(kBindPipeline, &VM::impl_vkCmdBindPipeline,
                         {command, vk::bind_graphics, m_pipelines[(draw / 4) % m_pipelines.size()]});
                }
                call(kBindSets, &VM::impl_vkCmdBindDescriptorSets,
                     {command, vk::bind_graphics, m_layout, 0, 1, p.set, 1, p.dynamic});
                if (draw % 2 == 0 || draw == first) {
                    const u32 mesh = draw / 2 % 2;
                    const Mesh& named = m_meshes[(draw * 5 + t * 97) % m_meshes.size()];
                    std::memcpy(p.vertex_buffers_host, named.vertices.data(), sizeof(named.vertices));
                    call(kBindVertex, &VM::impl_vkCmdBindVertexBuffers,
                         {command, 0, 2, p.vertex_buffers, p.vertex_offsets + mesh * 16});
                    call(kBindIndex, &VM::impl_vkCmdBindIndexBuffer, {command, named.indices, mesh * kMeshBytes, 0});
                }
                call(kDraw, &VM::impl_vkCmdDrawIndexed, {command, 6, 1, 0, 0, 0});
            }
            call(kEndPass, &VM::impl_vkCmdEndRenderPass, {command});
            ok &= call(kEnd, &VM::impl_vkEndCommandBuffer, {command}) == 0;
        }
        if (!ok) p.failed = true;
    }

    /// Submits what every thread recorded for `frame`.
    u32 submit(u32 frame) {
        const u32 slot = frame % kInFlight;
        std::vector<u64> commands;
        for (const PerThread& p : m_threads) {
            commands.insert(commands.end(), p.commands[slot].begin(), p.commands[slot].end());
        }
        return m_guest.submit(m_guest.main(), commands, m_fences[slot]);
    }
    /// A piece of a frame that leaves the queue something to do when it has
    /// run: the queries it resets.
    [[nodiscard]] bool submit_piece() {
        GuestThread& g = m_guest.main();
        if (m_piece == 0) {
            m_piece = m_guest.command_buffers(m_guest.command_pool(0), 1)[0];
            const usize mark = g.mark();
            const GuestAddr info = g.scratch(0x40);
            g.put32(info, vk::CommandBufferBeginInfo_type);
            g.put32(info + at64(vk::CommandBufferBeginInfo_flags), vk::command_simultaneous);
            EXPECT_EQ(g.call(&VM::impl_vkBeginCommandBuffer, {m_piece, info}), 0u);
            g.call(&VM::impl_vkCmdResetQueryPool, {m_piece, m_queries, 0, kQueries});
            EXPECT_EQ(g.call(&VM::impl_vkEndCommandBuffer, {m_piece}), 0u);
            g.rewind(mark);
        }
        const u64 list[] = {m_piece};
        return m_guest.submit(g, list, 0) == 0;
    }
    /// Waits for `frame` and makes its slot's fence ready to signal again.
    void retire(u32 frame) {
        const u64 fence = m_fences[frame % kInFlight];
        EXPECT_EQ(m_guest.wait(m_guest.main(), fence), 0u);
        EXPECT_EQ(m_guest.reset(m_guest.main(), fence), 0u);
    }

    /// The pixels the last pass of `frame` left in every thread's target.
    void check_pixels(u32 frame) {
        VulkanGuest& v = m_guest;
        GuestThread& g = v.main();
        const u64 command = v.command_buffers(v.command_pool(0), 1)[0];
        ASSERT_EQ(v.begin(g, command), 0u);
        v.full_barrier(g, command);
        const usize mark = g.mark();
        const GuestAddr region = g.scratch(0x40);
        g.put32(region + at64(vk::BufferImageCopy_imageSubresource), vk::aspect_color);
        g.put32(region + at64(vk::BufferImageCopy_imageSubresource) + at64(vk::ImageSubresourceLayers_layerCount), 1);
        g.put32(region + at64(vk::BufferImageCopy_imageExtent), kSize);
        g.put32(region + at64(vk::BufferImageCopy_imageExtent) + 4, kSize);
        g.put32(region + at64(vk::BufferImageCopy_imageExtent) + 8, 1);
        for (u32 t = 0; t < m_shape.threads; ++t) {
            g.put64(region + at64(vk::BufferImageCopy_bufferOffset), u64{t} * kSize * kSize * 4);
            g.call(&VM::impl_vkCmdCopyImageToBuffer,
                   {command, m_threads[t].target, vk::layout_transfer_src, m_readback_buffer, 1, region});
        }
        g.rewind(mark);
        ASSERT_EQ(g.call(&VM::impl_vkEndCommandBuffer, {command}), 0u);
        const u64 list[] = {command};
        ASSERT_EQ(v.submit(g, list, 0), 0u);
        ASSERT_EQ(v.wait_idle(g), 0u);
        const u32 per_command = m_shape.draws / m_shape.commands;
        const u32 first = (m_shape.commands - 1) * per_command;
        const u32 passes = (m_shape.draws - first - 1) / m_shape.draws_per_pass;
        const u32 pass_start = first + passes * m_shape.draws_per_pass;
        const Byte* pixels = v.memory.host_ptr(m_readback_at, usize{m_shape.threads} * kSize * kSize * 4);
        ASSERT_NE(pixels, nullptr);
        u32 wrong = 0;
        for (u32 t = 0; t < m_shape.threads; ++t) {
            std::vector<u32> expected(kSize * kSize, 0);
            for (u32 draw = pass_start; draw < m_shape.draws; ++draw) {
                expected[draw % (kSize * kSize)] = draw_colour(frame, t, draw);
            }
            for (u32 i = 0; i < kSize * kSize; ++i) {
                u32 pixel = 0;
                std::memcpy(&pixel, pixels + (usize{t} * kSize * kSize + i) * 4, 4);
                if (pixel != expected[i] && wrong++ < 8) {
                    ADD_FAILURE() << "thread " << t << " pixel " << i << ": " << std::hex << pixel << " not " << expected[i];
                }
            }
        }
        EXPECT_EQ(wrong, 0u);
    }

    [[nodiscard]] bool failed() const {
        return m_load_failed || std::ranges::any_of(m_threads, [](const PerThread& p) { return p.failed; });
    }
    [[nodiscard]] CallTimes times() const {
        CallTimes all{};
        for (const PerThread& p : m_threads) {
            for (u32 k = 0; k < kCallKinds; ++k) {
                all.ticks[k] += p.times.ticks[k];
                all.calls[k] += p.times.calls[k];
            }
        }
        return all;
    }

private:
    static constexpr u32 kWrites = 5;
    static constexpr u32 kQueries = 512;

    struct PerThread {
        std::array<u64, kInFlight> sets{};
        std::array<std::vector<u64>, kInFlight> commands{};
        u64 target{0}, view{0}, pass{0}, framebuffer{0};
        GuestAddr begin{0}, allocate{0}, layouts{0}, set{0}, writes{0}, infos{0}, dynamic{0}, vertex_buffers{0},
            vertex_offsets{0}, begin_pass{0}, viewport{0}, scissor{0}, push{0}, barrier{0};
        // The same, for what changes from draw to draw.
        Byte *set_host{nullptr}, *writes_host{nullptr}, *infos_host{nullptr}, *dynamic_host{nullptr},
            *vertex_buffers_host{nullptr};
        CallTimes times{};
        bool failed{false};
        std::array<u8, 128> apart{};  // no two threads' times on one line
    };

    void write(GuestAddr at, const void* data, usize bytes) {
        EXPECT_TRUE(m_guest.memory.write_bytes(at, static_cast<const Byte*>(data), bytes).is_ok());
    }
    void write_uniform(u64 offset, u32 frame, u32 thread, u32 draw) {
        if (m_uniform_host == nullptr) [[unlikely]] return;
        const u32 pixel = draw % (kSize * kSize), colour = draw_colour(frame, thread, draw);
        const float unit = 2.0f / kSize;
        const float values[8] = {-1.0f + unit * static_cast<float>(pixel % kSize),
                                 -1.0f + unit * static_cast<float>(pixel / kSize), unit, unit,
                                 static_cast<float>(colour & 0xFF) / 255.0f, static_cast<float>(colour >> 8 & 0xFF) / 255.0f,
                                 static_cast<float>(colour >> 16 & 0xFF) / 255.0f, 1.0f};
        std::memcpy(m_uniform_host + offset, values, sizeof(values));
    }

    /// The new set's writes: its uniforms at `uniform`, and the textures and
    /// constant buffers at `pick`.
    void describe(PerThread& p, u64 uniform, u32 pick) {
        constexpr usize write = at64(vk::WriteDescriptorSet_size), info = at64(vk::DescriptorBufferInfo_size),
                        image = at64(vk::DescriptorImageInfo_size);
        const auto put = [](Byte* at, auto value) { std::memcpy(at, &value, sizeof(value)); };
        for (u32 w = 0; w < kWrites; ++w) {
            std::memcpy(p.writes_host + w * write + at64(vk::WriteDescriptorSet_dstSet), p.set_host, sizeof(u64));
        }
        put(p.infos_host + at64(vk::DescriptorBufferInfo_offset), uniform & ~u64{0xFFFF});
        put(p.dynamic_host, static_cast<u32>(uniform & 0xFFFF));
        for (u32 i = 1; i < 3; ++i) put(p.infos_host + i * info, m_materials[(pick * i) % m_materials.size()]);
        for (u32 k = 0; k < 4; ++k) {
            put(p.infos_host + 3 * info + k * image + at64(vk::DescriptorImageInfo_imageView),
                m_texture_views[(pick * 4 + k * 5) % m_texture_views.size()]);
        }
    }

    /// The structures a thread's calls read, written once as an engine keeps them.
    void lay_out(PerThread& p, GuestThread& g) {
        m_uniform_host = const_cast<Byte*>(m_guest.memory.host_ptr(
            m_uniform_at, usize{m_shape.threads} * m_shape.draws * kSlice * kInFlight));
        EXPECT_NE(m_uniform_host, nullptr);
        p.begin = g.scratch(0x20);
        g.put32(p.begin, vk::CommandBufferBeginInfo_type);
        g.put32(p.begin + at64(vk::CommandBufferBeginInfo_flags), vk::command_one_time);
        p.layouts = g.scratch(8);
        g.put64(p.layouts, m_set_layout);
        p.allocate = g.scratch(0x30);
        g.put32(p.allocate, vk::DescriptorSetAllocateInfo_type);
        g.put32(p.allocate + at64(vk::DescriptorSetAllocateInfo_descriptorSetCount), 1);
        g.put64(p.allocate + at64(vk::DescriptorSetAllocateInfo_pSetLayouts), p.layouts);
        p.set = g.scratch(8);
        p.dynamic = g.scratch(4);
        // Infos: dynamic uniform, storage, material uniform; then 4 images, 1 sampler.
        constexpr GuestAddr info = at64(vk::DescriptorBufferInfo_size), image = at64(vk::DescriptorImageInfo_size);
        p.infos = g.scratch(3 * info + 5 * image);
        g.put64(p.infos, m_uniform_buffer);
        g.put64(p.infos + at64(vk::DescriptorBufferInfo_range), 32);
        for (u32 i = 1; i < 3; ++i) {
            g.put64(p.infos + i * info, m_materials[0]);
            g.put64(p.infos + i * info + at64(vk::DescriptorBufferInfo_range), 256);
        }
        const GuestAddr images = p.infos + 3 * info;
        for (u32 i = 0; i < 4; ++i) {
            g.put64(images + i * image + at64(vk::DescriptorImageInfo_imageView), m_views[i]);
            g.put32(images + i * image + at64(vk::DescriptorImageInfo_imageLayout), vk::layout_general);
        }
        g.put64(images + 4 * image, m_sampler);
        p.writes = g.scratch(kWrites * at64(vk::WriteDescriptorSet_size));
        const auto fill = [&](u32 index, u32 binding, u32 type, u32 count, vk::Offset pointer, GuestAddr value) {
            const GuestAddr at = p.writes + index * at64(vk::WriteDescriptorSet_size);
            g.put32(at, vk::WriteDescriptorSet_type);
            g.put32(at + at64(vk::WriteDescriptorSet_dstBinding), binding);
            g.put32(at + at64(vk::WriteDescriptorSet_descriptorCount), count);
            g.put32(at + at64(vk::WriteDescriptorSet_descriptorType), type);
            g.put64(at + pointer.x64, value);
        };
        fill(0, 0, vk::descriptor_uniform_buffer_dynamic, 1, vk::WriteDescriptorSet_pBufferInfo, p.infos);
        fill(1, 1, vk::descriptor_storage_buffer, 1, vk::WriteDescriptorSet_pBufferInfo, p.infos + info);
        fill(2, 2, vk::descriptor_sampled_image, 4, vk::WriteDescriptorSet_pImageInfo, images);
        fill(3, 3, vk::descriptor_sampler, 1, vk::WriteDescriptorSet_pImageInfo, images + 4 * image);
        fill(4, 4, vk::descriptor_uniform_buffer, 1, vk::WriteDescriptorSet_pBufferInfo, p.infos + 2 * info);
        p.set_host = g.host(p.set);
        p.dynamic_host = g.host(p.dynamic);
        p.infos_host = g.host(p.infos);
        p.writes_host = g.host(p.writes);
        p.vertex_buffers = g.scratch(16);
        p.vertex_offsets = g.scratch(32);  // of the one mesh, then the other
        g.put64(p.vertex_offsets + 16, kMeshBytes);
        g.put64(p.vertex_offsets + 24, kMeshBytes);
        p.vertex_buffers_host = g.host(p.vertex_buffers);
        p.viewport = g.scratch(24);
        g.putf(p.viewport + 8, kSize);
        g.putf(p.viewport + 12, kSize);
        g.putf(p.viewport + 20, 1.0f);
        p.scissor = g.scratch(16);
        g.put32(p.scissor + 8, kSize);
        g.put32(p.scissor + 12, kSize);
        p.push = g.scratch(16);
        for (u32 i = 0; i < 4; ++i) g.putf(p.push + i * 4, 1.0f);
        p.barrier = g.scratch(0x20);
        g.put32(p.barrier, vk::MemoryBarrier_type);
        g.put32(p.barrier + at64(vk::MemoryBarrier_srcAccessMask), vk::access_memory_write);
        g.put32(p.barrier + at64(vk::MemoryBarrier_dstAccessMask), vk::access_memory_read | vk::access_memory_write);
        const GuestAddr clear = g.scratch(32);  // the colour, then the depth
        g.putf(clear + 16, 1.0f);
        p.begin_pass = g.scratch(0x50);
        g.put32(p.begin_pass, vk::RenderPassBeginInfo_type);
        g.put64(p.begin_pass + at64(vk::RenderPassBeginInfo_renderPass), p.pass);
        g.put64(p.begin_pass + at64(vk::RenderPassBeginInfo_framebuffer), p.framebuffer);
        g.put32(p.begin_pass + at64(vk::RenderPassBeginInfo_renderArea) + 8, kSize);
        g.put32(p.begin_pass + at64(vk::RenderPassBeginInfo_renderArea) + 12, kSize);
        g.put32(p.begin_pass + at64(vk::RenderPassBeginInfo_clearValueCount), 2);
        g.put64(p.begin_pass + at64(vk::RenderPassBeginInfo_pClearValues), clear);
    }

    /// White textures, in the layout the sets name.
    void clear_images() {
        VulkanGuest& v = m_guest;
        GuestThread& g = v.main();
        const u64 command = v.command_buffers(v.command_pool(0), 1)[0];
        ASSERT_EQ(v.begin(g, command), 0u);
        const usize mark = g.mark();
        const GuestAddr barrier = g.scratch(0x50), white = g.scratch(16), range = g.scratch(24);
        for (u32 i = 0; i < 4; ++i) g.putf(white + i * 4, 1.0f);
        const auto fill_range = [&](GuestAddr at) {
            g.put32(at + at64(vk::ImageSubresourceRange_aspectMask), vk::aspect_color);
            g.put32(at + at64(vk::ImageSubresourceRange_levelCount), 1);
            g.put32(at + at64(vk::ImageSubresourceRange_layerCount), 1);
        };
        fill_range(range);
        fill_range(barrier + at64(vk::ImageMemoryBarrier_subresourceRange));
        g.put32(barrier, vk::ImageMemoryBarrier_type);
        g.put32(barrier + at64(vk::ImageMemoryBarrier_dstAccessMask), vk::access_transfer_write);
        g.put32(barrier + at64(vk::ImageMemoryBarrier_newLayout), vk::layout_general);
        g.put32(barrier + at64(vk::ImageMemoryBarrier_srcQueueFamilyIndex), vk::queue_ignored);
        g.put32(barrier + at64(vk::ImageMemoryBarrier_dstQueueFamilyIndex), vk::queue_ignored);
        for (const u64 image : m_images) {
            g.put64(barrier + at64(vk::ImageMemoryBarrier_image), image);
            g.call(&VM::impl_vkCmdPipelineBarrier,
                   {command, vk::stage_top, vk::stage_transfer, 0, 0, 0, 0, 0, 1, barrier});
            g.call(&VM::impl_vkCmdClearColorImage, {command, image, vk::layout_general, white, 1, range});
        }
        g.rewind(mark);
        v.full_barrier(g, command);
        ASSERT_EQ(g.call(&VM::impl_vkEndCommandBuffer, {command}), 0u);
        const u64 list[] = {command};
        ASSERT_EQ(v.submit(g, list, 0), 0u);
        ASSERT_EQ(v.wait_idle(g), 0u);
    }

    VulkanGuest& m_guest;
    FrameShape m_shape;
    std::vector<PerThread> m_threads;
    std::array<u64, 4> m_images{}, m_views{};
    std::vector<u64> m_texture_views, m_materials;
    std::array<u64, 2> m_pipelines{};
    std::array<u64, kInFlight> m_fences{};
    u64 m_load_pool{0}, m_load_command{0}, m_queries{0}, m_piece{0};
    bool m_load_failed{false};
    u64 m_uniforms{0}, m_uniform_buffer{0}, m_geometry{0};
    struct Mesh {
        std::array<u64, 2> vertices;  ///< The corners' buffer, the tints'.
        u64 indices;
    };
    std::vector<Mesh> m_meshes;
    u64 m_sampler{0}, m_set_layout{0}, m_layout{0}, m_readback{0}, m_readback_buffer{0};
    GuestAddr m_uniform_at{0}, m_geometry_at{0}, m_readback_at{0};
    Byte* m_uniform_host{nullptr};
};

[[nodiscard]] double median(std::vector<double> values) {
    if (values.empty()) return 0;
    const auto middle = values.begin() + static_cast<std::ptrdiff_t>(values.size() / 2);
    std::nth_element(values.begin(), middle, values.end());
    return *middle;
}

[[nodiscard]] u32 env_or(const char* name, u32 fallback) {
    const char* text = std::getenv(name);
    return text != nullptr && *text != '\0' ? static_cast<u32>(std::strtoul(text, nullptr, 10)) : fallback;
}

TEST(VulkanRecording, FrameCost) {
    if (!::vitreo::graphics::MetalDevice::instance().available()) GTEST_SKIP() << "no Metal device";
    const u32 frames = env_or("VITREO_VULKAN_RECORD_BENCH", 0);
    FrameShape shape{};
    if (frames == 0) {
        shape = {.threads = 4, .draws = 60, .commands = 2, .draws_per_pass = 20, .spread = 16, .meshes = 16};
    } else {
        shape.threads = env_or("VITREO_VULKAN_RECORD_THREADS", 8);
        shape.draws = env_or("VITREO_VULKAN_RECORD_DRAWS", 5000) / shape.threads;
        shape.meshes = env_or("VITREO_VULKAN_RECORD_MESHES", shape.meshes);
    }
    const u32 loads = env_or("VITREO_VULKAN_RECORD_LOADS", frames == 0 ? 2 : 0);
    const u32 pieces = env_or("VITREO_VULKAN_RECORD_SUBMITS", frames == 0 ? 4 : 0);
    VulkanGuest guest(shape.threads + 1);
    FrameScene scene(guest, shape);
    ASSERT_FALSE(::testing::Test::HasFailure());

    // The first half measures each thread's CPU time without a clock read per
    // call, the second half where it goes.
    const u32 total = frames == 0 ? 9 : 2 * frames, warm = frames == 0 ? 0 : std::min(frames / 4, 30u);
    std::vector<std::atomic<u64>> cpu(total);
    // The last thread to finish recording ends the phase: with the time threads
    // sleep on each other's locks, which their CPU time does not show.
    std::vector<std::atomic<u64>> recorded_at(total);
    std::vector<double> record_ms, phase_ms, wall_ms, submit_ms;
    {
        Crew crew(shape.threads + (loads != 0 ? 1 : 0), [&](u32 t, u32 frame) {
            if (t == shape.threads) return scene.load(loads);
            const u64 start = thread_cpu_ns();
            if (frame < total / 2) scene.record<false>(t, frame);
            else scene.record<true>(t, frame);
            cpu[frame].fetch_add(thread_cpu_ns() - start);
            const u64 now = wall_ns();
            for (u64 last = recorded_at[frame].load(); last < now && !recorded_at[frame].compare_exchange_weak(last, now);) {}
        });
        pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
        for (u32 frame = 0; frame < total; ++frame) {
            const u64 start = wall_ns();
            crew.start();
            const u64 cpu_start = thread_cpu_ns();
            if (frame >= 1) ASSERT_EQ(scene.submit(frame - 1), 0u);
            const u64 submitted = thread_cpu_ns() - cpu_start;
            for (u32 piece = 0; piece < pieces; ++piece) {
                ASSERT_TRUE(scene.submit_piece());
                for (const u64 until = wall_ns() + 20000; wall_ns() < until;) {}
            }
            // The next frame records into the slot of frame - 2.
            if (frame >= 2) scene.retire(frame - 2);
            crew.finish();
            if (frame >= warm && frame < total / 2) {
                wall_ms.push_back(static_cast<double>(wall_ns() - start) / 1e6);
                phase_ms.push_back(static_cast<double>(recorded_at[frame].load() - start) / 1e6);
                record_ms.push_back(static_cast<double>(cpu[frame].load()) / 1e6);
                submit_ms.push_back(static_cast<double>(submitted) / 1e6);
            }
        }
    }
    ASSERT_EQ(scene.submit(total - 1), 0u);
    ASSERT_EQ(guest.wait_idle(guest.main()), 0u);
    EXPECT_FALSE(scene.failed());
    scene.check_pixels(total - 1);
    if (frames == 0) return;

    const double draws = shape.threads * shape.draws;
    const double cpu_ms = median(record_ms);
    std::printf("[ vulkan  ] %u threads, %.0f draws+sets/frame: recording CPU %.3f ms/frame = %.0f ns/draw; "
                "recording phase %.3f ms; whole frame %.3f ms; vkQueueSubmit CPU %.3f ms\n",
                shape.threads, draws, cpu_ms, cpu_ms * 1e6 / draws, median(phase_ms), median(wall_ms),
                median(submit_ms));
    mach_timebase_info_data_t base{};
    mach_timebase_info(&base);
    const CallTimes times = scene.times();
    double sum = 0;
    for (u32 k = 0; k < kCallKinds; ++k) {
        const double ns = static_cast<double>(times.ticks[k]) * base.numer / base.denom;
        const double per_draw = ns / (draws * (total - total / 2));
        sum += per_draw;
        std::printf("[ vulkan  ]   %-24s %7.0f ns/call  %6.1f ns/draw\n", kCallNames[k],
                    times.calls[k] != 0 ? ns / static_cast<double>(times.calls[k]) : 0.0, per_draw);
    }
    std::printf("[ vulkan  ]   %-24s %23.1f ns/draw\n", "all calls", sum);
}

}  // namespace
}  // namespace vitreo::test
