// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_d3d12_frame_bench.cpp
/// @brief A synthetic deferred SM5 frame through d3d12.dll on the GPU: where
/// the CPU time of a steady-state D3D12 frame goes.
///
/// The frame has the shape of a game engine's SM5 deferred renderer, the
/// workload the D3D12 path is slow on: a depth prepass, a four-target base
/// pass recorded on four lists, shadow cascades (one depth slice each), a
/// point light's cube faces through a vertex shader that selects the slice and
/// through a geometry shader, full-screen lighting, a compute post chain and a
/// UI pass. Each draw does what the engine's D3D12 RHI does per draw: copy its
/// material's descriptors into a ring in one large shader-visible heap, set
/// that table and a root CBV into a per-frame upload ring, set the vertex and
/// index buffers, and change pipeline every few draws. Copy-queue uploads are
/// waited on by the direct queue; frames are kept two in flight.
///
/// The phases come from VITREO_D3D12_PROFILE's counters (frame_profile.hpp):
/// guest time in record calls, ExecuteCommandLists (replay), the Metal worker's
/// encode, CPU waits, and the GPU's busy time.
///
/// Run as a benchmark with VITREO_D3D12_FRAME_BENCH=<frames>; otherwise it
/// runs two small frames as a smoke test. Shaders: tests/oracle_data/
/// d3d12_frame_bench (compiled by fxc).
///
/// UnrealFrame / UnrealFrameThreaded (VITREO_D3D12_UE_BENCH=<frames>) are the
/// replay calibration bench: hand-assembled SM 5.0 shaders, every draw's tile
/// checked against a closed form (see the UnrealFrame section below).
/// UnrealFrameSm51 / UnrealFrameThreadedSm51 are the same frame in SM 5.1,
/// whose descriptor tables are read as heap windows.

#include "winapi/graphics/d3d12/d3d12.hpp"
#include "winapi/graphics/d3d12/d3d12_internal.hpp"
#include "winapi/graphics/d3d12/d3d12_root_signature.hpp"
#include "winapi/core/marshaler.hpp"
#include "core/memory/guest_memory.hpp"
#include "graphics/common/frame_profile.hpp"
#include "graphics/common/gpu_busy.hpp"
#include "graphics/metal/metal_device.hpp"

#include "../../oracle_data/d3d12_frame_bench/d3d12_frame_bench_shaders.h"
#include "d3d12_sm5_tokens.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace vitreo::winapi {
namespace {

using namespace d3d12;
namespace fp = ::vitreo::graphics::frame_profile;

constexpr GuestAddr kData = 0x40000;
constexpr usize kDataSize = 0x80000;
constexpr GuestAddr kStack = kData + kDataSize - 0x1000;
constexpr GuestAddr kIid = kData + 0x100;
constexpr GuestAddr kOut = kData + 0x200;
constexpr GuestAddr kOut2 = kData + 0x240;
constexpr GuestAddr kDesc = kData + 0x400;
constexpr GuestAddr kDesc2 = kData + 0x800;
constexpr GuestAddr kArray = kData + 0xC00;
constexpr GuestAddr kScratch = kData + 0x1000;   // per-call structures
constexpr GuestAddr kBlob = kData + 0x4000;
constexpr GuestAddr kShader = kData + 0x8000;
constexpr GuestAddr kNames = kData + 0x10000;

/// Guest threads beyond the main one (the multithreaded bench): each has
/// its own CPU state, stack and scratch in its own region.
constexpr GuestAddr kThreadRegion = 0x200000;
constexpr usize kThreadRegionSize = 0x20000;
constexpr u32 kMaxThreads = 16;

/// One guest thread's call frame and its recording cursors: the descriptor
/// ring and upload-ring slices the lists it records allocate from.
struct Ctx {
    cpu::CpuState cpu;
    GuestAddr stack{kStack};
    GuestAddr scratch{kScratch};
    GuestAddr iid{kIid}, out{kOut}, out2{kOut2}, desc{kDesc}, desc2{kDesc2}, array{kArray},
        blob{kBlob}, shader{kShader}, names{kNames};
    u32 ring{0}, ring_start{0}, ring_end{0};
    u64 cb_cursor{0};
    u64 list_reset_ns{0};
};
thread_local Ctx* t_ctx = nullptr;

/// x64 calls through the exports and vtables (as test_d3d12_metal.cpp).
class Guest {
public:
    Guest() {
        EXPECT_TRUE(memory.map_region(kData, kDataSize, MemoryProtection::ReadWrite)
                        .is_ok());
        EXPECT_TRUE(memory.map_region(kThreadRegion, kThreadRegionSize * kMaxThreads,
                                      MemoryProtection::ReadWrite)
                        .is_ok());
        main_ctx.cpu.mode = cpu::CpuMode::Long;
        for (u32 t = 0; t < kMaxThreads; ++t) {
            thread_ctx[t].cpu.mode = cpu::CpuMode::Long;
            Ctx& c = thread_ctx[t];
            const GuestAddr base = kThreadRegion + t * kThreadRegionSize;
            c.scratch = base;
            c.desc = base + 0x1000;
            c.desc2 = base + 0x1400;
            c.array = base + 0x1800;
            c.iid = base + 0x1900;
            c.out = base + 0x1A00;
            c.out2 = base + 0x1A40;
            c.blob = base + 0x2000;
            c.shader = base + 0x4000;   // 0x12000 bytes of bytecode
            c.names = base + 0x16000;
            c.stack = base + kThreadRegionSize - 0x1000;
        }
        manager = std::make_unique<D3D12Manager>(memory, true,
                                                 ::vitreo::graphics::MetalDevice::instance());
        exports = create_d3d12_thunks(*manager);
        for (const auto& entry : exports.entries) by_name[entry.name] = &entry;
        D3D12Manager::MethodThunks thunks{};
        GuestAddr next = 0x70000000;
        const auto fill = [&](const char* interface_name, auto& table) {
            for (usize slot = 0; slot < table.size(); ++slot) {
                table[slot] = next;
                by_thunk[next] = by_name[d3d12_method_export_name(interface_name, slot)];
                next += 0x10;
            }
        };
        for (usize table = 0; table < INTERFACE_TABLE_COUNT; ++table) {
            thunks.tables[table].resize(INTERFACE_TABLES[table].method_count);
            fill(INTERFACE_TABLES[table].export_name, thunks.tables[table]);
        }
        fill("Blob", thunks.blob);
        fill("RootSignatureDeserializer", thunks.root_signature_deserializer);
        fill("VersionedRootSignatureDeserializer",
             thunks.versioned_root_signature_deserializer);
        manager->set_method_thunks(thunks);
    }

    void w32(GuestAddr at, u32 v) { (void)memory.write_u32(at, v); }
    void w64(GuestAddr at, u64 v) { (void)memory.write_u64(at, v); }
    void wf(GuestAddr at, float v) {
        u32 bits = 0;
        std::memcpy(&bits, &v, 4);
        w32(at, bits);
    }
    void zero(GuestAddr at, usize bytes) {
        static const std::vector<u8> z(0x4000, 0);
        (void)memory.write_bytes(at, z.data(), bytes);
    }
    [[nodiscard]] u64 r64(GuestAddr at) const { return memory.read_u64(at).value(); }

    /// One call: args in RCX, RDX, R8, R9 (and XMM0-3), then the stack.
    /// The calling thread's frame (the main one unless it is a worker).
    Ctx& ctx() { return t_ctx != nullptr ? *t_ctx : main_ctx; }

    u64 invoke(const ExportEntry* entry, std::initializer_list<u64> args) {
        Ctx& c = ctx();
        cpu::CpuState& cpu = c.cpu;
        cpu.gpr.rsp = c.stack;
        u64* regs[] = {&cpu.gpr.rcx, &cpu.gpr.rdx, &cpu.gpr.r8, &cpu.gpr.r9};
        usize i = 0;
        for (const u64 value : args) {
            if (i < 4) {
                *regs[i] = value;
                cpu.sse.xmm[i].u64_[0] = value;
            } else {
                (void)memory.write_u64(c.stack + 0x28 + (i - 4) * 8, value);
            }
            ++i;
        }
        Marshaler m(memory);
        m.attach_cpu(cpu);
        call_export(*entry, m);
        return cpu.gpr.rax;
    }
    u64 call(const std::string& name, std::initializer_list<u64> args) {
        return invoke(by_name.at(name), args);
    }
    /// COM method @p slot of @p object (this first).
    template <typename... A>
    u64 com(GuestAddr object, usize slot, A... args) {
        const u64 vtable = r64(object);
        const u64 thunk = r64(vtable + slot * 8);
        return invoke(by_thunk.at(thunk), {object, static_cast<u64>(args)...});
    }
    GuestAddr iid(const Guid& value) {
        (void)memory.write_bytes(ctx().iid, reinterpret_cast<const Byte*>(&value), sizeof(value));
        return ctx().iid;
    }
    GuestAddr made(u64 hr) {
        EXPECT_EQ(hr, S_OK);
        return hr == S_OK ? r64(ctx().out) : 0;
    }

    GuestMemory memory;
    Ctx main_ctx;
    Ctx thread_ctx[kMaxThreads];
    std::unique_ptr<D3D12Manager> manager;
    DllExports exports;
    std::unordered_map<std::string, const ExportEntry*> by_name;
    std::unordered_map<u64, const ExportEntry*> by_thunk;
};

/// The frame's sizes; a smoke run scales the draw counts down.
struct Shape {
    u32 width{1600};
    u32 height{900};
    u32 prepass_draws{1500};
    u32 base_draws{1500};          // over four lists
    u32 cascade_draws{300};        // per cascade, four cascades
    u32 vs_layer_draws{100};       // cube faces, vertex shader selects
    u32 gs_layer_draws{50};        // cube faces, geometry shader
    u32 lights{50};
    u32 post_dispatches{20};
    u32 ui_draws{300};
    u32 pso_run{4};                // draws between pipeline changes
    u32 materials{64};
    /// Live resources besides the frame's own: an engine keeps thousands
    /// (streamed meshes, textures, pooled buffers), and any per-draw walk of
    /// the object table pays for them.
    u32 extra_buffers{8000};
    u32 timestamps_per_frame{0}; // optional serial same-work query-cost probe
    bool resolve_each_timestamp{false};
    bool measure_list_reset{false};
};

constexpr u32 kSrvsPerMaterial = 12;
constexpr u32 kOnlineHeapSize = 500000;   // the engine's default online heap
constexpr u32 kIndicesPerDraw = 360;
constexpr u32 kVertices = 65536;

class FrameBench {
public:
    explicit FrameBench(const Shape& shape) : s(shape) {}
    ~FrameBench() { stop_workers(); }
    FrameBench(const FrameBench&) = delete;
    FrameBench& operator=(const FrameBench&) = delete;

    void build() {
        dev = g.made(g.call("D3D12CreateDevice", {0, D3D_FEATURE_LEVEL_11_0,
                                                  g.iid(IID_ID3D12DEVICE), g.ctx().out}));
        ASSERT_NE(dev, 0u);
        increment = static_cast<u32>(g.com(dev, DeviceSlot::GetDescriptorHandleIncrementSize,
                                           D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV));
        rtv_increment = static_cast<u32>(g.com(dev, DeviceSlot::GetDescriptorHandleIncrementSize,
                                               D3D12_DESCRIPTOR_HEAP_TYPE_RTV));
        dsv_increment = static_cast<u32>(g.com(dev, DeviceSlot::GetDescriptorHandleIncrementSize,
                                               D3D12_DESCRIPTOR_HEAP_TYPE_DSV));
        sampler_increment = static_cast<u32>(g.com(
            dev, DeviceSlot::GetDescriptorHandleIncrementSize,
            D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER));
        direct = queue(D3D12_COMMAND_LIST_TYPE_DIRECT);
        copy = queue(D3D12_COMMAND_LIST_TYPE_COPY);
        frame_fence = fence();
        copy_fence = fence();
        probe_fence = fence();
        make_roots();
        make_pipelines();
        make_resources();
        make_descriptors();
        if (s.timestamps_per_frame != 0) {
            const auto& q = layout::D3D12_QUERY_HEAP_DESC[1];
            g.zero(g.ctx().desc, q.size);
            g.w32(g.ctx().desc + q.Type, D3D12_QUERY_HEAP_TYPE_TIMESTAMP);
            g.w32(g.ctx().desc + q.Count, s.timestamps_per_frame * kFramesInFlight);
            timestamp_heap = g.made(g.com(dev, DeviceSlot::CreateQueryHeap,
                g.ctx().desc, g.iid(IID_ID3D12QUERYHEAP), g.ctx().out));
            ASSERT_NE(timestamp_heap, 0u);
            timestamp_readback = buffer(u64{s.timestamps_per_frame} * kFramesInFlight * sizeof(u64),
                D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
        }
        for (u32 f = 0; f < kFramesInFlight; ++f) {
            for (u32 l = 0; l < kLists; ++l) {
                allocators[f][l] = allocator(D3D12_COMMAND_LIST_TYPE_DIRECT);
            }
            copy_allocators[f] = allocator(D3D12_COMMAND_LIST_TYPE_COPY);
        }
        for (u32 f = 0; f < kFramesInFlight; ++f) {
            for (u32 l = 0; l < kLists; ++l) {
                frame_lists[f][l] =
                    command_list(D3D12_COMMAND_LIST_TYPE_DIRECT, allocators[0][l]);
                ASSERT_EQ(g.com(frame_lists[f][l], GraphicsCommandListSlot::Close), S_OK);
            }
        }
        lists = frame_lists[0];
        copy_list = command_list(D3D12_COMMAND_LIST_TYPE_COPY, copy_allocators[0]);
        ASSERT_EQ(g.com(copy_list, GraphicsCommandListSlot::Close), S_OK);
    }

    /// Record and submit frame @p n (1-based), then wait for frame n - 2.
    void frame(u64 n) {
        const u32 f = static_cast<u32>(n % kFramesInFlight);
        // The GPU is past frame n - kFramesInFlight: its allocators are free.
        if (n > kFramesInFlight) wait(n - kFramesInFlight);
        timestamp_draws = timestamp_written = 0;
        timestamp_base = f * s.timestamps_per_frame;
        Ctx& c = g.ctx();
        c.ring = c.ring_start =
            static_cast<u32>((n % kFramesInFlight) * (kOnlineHeapSize / kFramesInFlight));
        c.ring_end = c.ring + kOnlineHeapSize / kFramesInFlight;
        c.cb_cursor = static_cast<u32>(f * kUploadPerFrame);
        for (u32 l = 0; l < kLists; ++l) {
            ASSERT_EQ(g.com(allocators[f][l], 8 /* Reset */), S_OK);
            ASSERT_EQ(g.com(lists[l], GraphicsCommandListSlot::Reset, allocators[f][l], 0u),
                      S_OK);
        }
        copy_upload(n);

        prepass(lists[0]);
        for (u32 l = 0; l < 4; ++l) base_pass(lists[1 + l], l);
        shadows(lists[5]);
        lighting_and_post(lists[6]);
        ui(lists[7]);
        if (s.timestamps_per_frame != 0) {
            ASSERT_EQ(timestamp_written, s.timestamps_per_frame);
            if (!s.resolve_each_timestamp) {
                (void)g.com(lists[7], GraphicsCommandListSlot::ResolveQueryData,
                    timestamp_heap, D3D12_QUERY_TYPE_TIMESTAMP, timestamp_base,
                    s.timestamps_per_frame, timestamp_readback, u64{timestamp_base} * sizeof(u64));
            }
        }
        for (u32 l = 0; l < kLists; ++l) {
            ASSERT_EQ(g.com(lists[l], GraphicsCommandListSlot::Close), S_OK);
        }
        execute(direct, {lists[0]});
        execute(direct, {lists[1], lists[2], lists[3], lists[4]});
        execute(direct, {lists[5]});
        execute(direct, {lists[6]});
        execute(direct, {lists[7]});
        (void)g.com(direct, CommandQueueSlot::Signal, frame_fence, n);
    }

    void wait(u64 value) {
        ASSERT_EQ(g.com(frame_fence, FenceSlot::SetEventOnCompletion, value, 0u), S_OK);
    }
    /// The setup and readback probes signal a fence of their own: a probe
    /// value on the frame fence would satisfy every later frame's wait
    /// before that frame's work has run (ExecuteCommandLists only submits).
    void wait_probe(u64 value) {
        ASSERT_EQ(g.com(probe_fence, FenceSlot::SetEventOnCompletion, value, 0u), S_OK);
    }

    void check_timestamps(u64 frame) {
        if (s.timestamps_per_frame == 0) return;
        ASSERT_EQ(g.com(timestamp_readback, ResourceSlot::Map, 0u, 0u, g.ctx().out2), S_OK);
        const GuestAddr data = g.r64(g.ctx().out2) +
            (frame % kFramesInFlight) * s.timestamps_per_frame * sizeof(u64);
        u64 previous = 0;
        for (u32 i = 0; i < s.timestamps_per_frame; ++i) {
            const u64 value = g.r64(data + i * sizeof(u64));
            EXPECT_GT(value, 0u);
            EXPECT_GE(value, previous);
            previous = value;
        }
        (void)g.com(timestamp_readback, ResourceSlot::Unmap, 0u, 0u);
    }

    // ---- the multithreaded frame (VITREO_D3D12_FRAME_BENCH_THREADS) -------
    //
    // As an engine that records in parallel does it: the eight lists of a frame
    // are recorded on worker threads, each list with its own allocator and its
    // own slices of the descriptor and upload rings; the main thread submits
    // each group the moment its lists are closed, and the workers record frame
    // n + 1 while frame n executes.

    void start_workers(u32 threads) {
        workers_stop = false;
        for (u32 t = 0; t < threads && t < kMaxThreads; ++t) {
            workers.emplace_back([this, t] { worker(t); });
        }
    }
    void stop_workers() {
        {
            std::lock_guard<std::mutex> lock(task_mutex);
            workers_stop = true;
        }
        task_cv.notify_all();
        for (auto& worker_thread : workers) worker_thread.join();
        workers.clear();
    }

    /// Frames @p first .. @p last on the workers.
    void frames_threaded(u64 first, u64 last) {
        const auto allow = [&](u64 m) {
            // Frame m's allocators were last used by frame m - kFramesInFlight.
            if (m > kFramesInFlight) wait(m - kFramesInFlight);
            publish(m);
        };
        allow(first);
        for (u64 n = first; n <= last; ++n) {
            if (n < last) allow(n + 1);
            copy_upload(n);
            GuestAddr* frame = frame_lists[n % kFramesInFlight];
            wait_closed(n, {0});
            execute(direct, {frame[0]});
            wait_closed(n, {1, 2, 3, 4});
            execute(direct, {frame[1], frame[2], frame[3], frame[4]});
            wait_closed(n, {5});
            execute(direct, {frame[5]});
            wait_closed(n, {6});
            execute(direct, {frame[6]});
            wait_closed(n, {7});
            execute(direct, {frame[7]});
            (void)g.com(direct, CommandQueueSlot::Signal, frame_fence, n);
        }
    }

    /// Slot (0, 0) of the lit scene colour after the frame, read back.
    u32 probe_pixel() {
        const GuestAddr list = lists[0];
        ASSERT_RESULT(g.com(allocators[0][0], 8));
        ASSERT_RESULT(g.com(list, GraphicsCommandListSlot::Reset, allocators[0][0], 0u));
        transition(list, scene_color, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                   D3D12_RESOURCE_STATE_COPY_SOURCE);
        const auto& l = layout::D3D12_TEXTURE_COPY_LOCATION[1];
        g.zero(g.ctx().desc, l.size);
        g.zero(g.ctx().desc2, l.size);
        g.w64(g.ctx().desc + l.pResource, readback);
        g.w32(g.ctx().desc + l.Type, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT);
        g.w32(g.ctx().desc + l.PlacedFootprint_Footprint_Format, DXGI_FORMAT_R16G16B16A16_FLOAT);
        g.w32(g.ctx().desc + l.PlacedFootprint_Footprint_Width, 32);
        g.w32(g.ctx().desc + l.PlacedFootprint_Footprint_Height, 1);
        g.w32(g.ctx().desc + l.PlacedFootprint_Footprint_Depth, 1);
        g.w32(g.ctx().desc + l.PlacedFootprint_Footprint_RowPitch, 256);
        g.w64(g.ctx().desc2 + l.pResource, scene_color);
        g.w32(g.ctx().desc2 + l.Type, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX);
        const auto& box = layout::D3D12_BOX[1];
        g.zero(scr(), box.size);
        g.w32(scr() + box.right, 32);
        g.w32(scr() + box.bottom, 1);
        g.w32(scr() + box.back, 1);
        (void)g.com(list, GraphicsCommandListSlot::CopyTextureRegion, g.ctx().desc, 0u, 0u, 0u,
                    g.ctx().desc2, scr());
        transition(list, scene_color, D3D12_RESOURCE_STATE_COPY_SOURCE,
                   D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        ASSERT_RESULT(g.com(list, GraphicsCommandListSlot::Close));
        execute(direct, {list});
        ++probe_value;
        (void)g.com(direct, CommandQueueSlot::Signal, probe_fence, probe_value);
        wait_probe(probe_value);
        EXPECT_EQ(g.com(readback, ResourceSlot::Map, 0u, 0u, g.ctx().out2), S_OK);
        const GuestAddr host = g.r64(g.ctx().out2);
        u32 word = 0;
        for (u32 k = 0; k < 64; ++k) word |= g.memory.read_u32(host + k * 4).value();
        (void)g.com(readback, ResourceSlot::Unmap, 0u, 0u);
        return word;
    }

    u64 probe_value{1ull << 40};

    D3D12Manager& manager() { return *g.manager; }

    u64 list_reset_ns() const {
        u64 total = 0;
        for (const auto& ctx : g.thread_ctx) total += ctx.list_reset_ns;
        return total;
    }

    // Call after the measured frame and all its worker tasks have finished.
    usize frame_command_count(u64 frame) {
        usize total = 0;
        for (const GuestAddr list : frame_lists[frame % kFramesInFlight]) {
            const auto* object = manager().frontend().find<CommandList>(
                list, Kind::CommandList);
            EXPECT_NE(object, nullptr);
            if (object != nullptr) total += object->recording->commands.size();
        }
        return total;
    }

    /// One round of what a streaming / precaching thread does beside the
    /// frame, on guest thread frame @p t: a new pipeline state, a buffer
    /// and its views into the shader-visible heap's spare slots (the ones
    /// no frame's ring uses), descriptor copies into them, then the
    /// releases. Every call is free-threaded on Windows.
    void churn(u32 t, u32 round) {
        t_ctx = &g.thread_ctx[t];
        PsoDesc d;
        d.vs = g_bench_vs_depth;
        d.vs_size = sizeof(g_bench_vs_depth);
        d.elements = 1;
        d.depth = d.depth_write = true;
        d.depth_bias = static_cast<i32>(1000 + round);  // a pipeline no frame uses
        const GuestAddr pso = pipeline(d);
        EXPECT_NE(pso, 0u);
        const GuestAddr extra_buffer =
            buffer(65536, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON);
        const u64 spare = online.cpu + u64{kSpareSlot} * increment;
        for (u32 k = 0; k < 16; ++k) {
            // A raw buffer SRV, then a material texture copied over it.
            const auto& l = layout::D3D12_SHADER_RESOURCE_VIEW_DESC[1];
            g.zero(g.ctx().desc, l.size);
            g.w32(g.ctx().desc + l.Format, DXGI_FORMAT_R32_TYPELESS);
            g.w32(g.ctx().desc + l.ViewDimension, D3D12_SRV_DIMENSION_BUFFER);
            g.w32(g.ctx().desc + l.Shader4ComponentMapping,
                  D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
            g.w32(g.ctx().desc + l.Buffer_NumElements, 16384);
            g.w32(g.ctx().desc + l.Buffer_Flags, D3D12_BUFFER_SRV_FLAG_RAW);
            (void)g.com(dev, DeviceSlot::CreateShaderResourceView, extra_buffer,
                        g.ctx().desc, spare + (k % kSpareSlots) * u64{increment});
            (void)g.com(dev, DeviceSlot::CopyDescriptorsSimple, 1u,
                        spare + ((k + 1) % kSpareSlots) * u64{increment},
                        offline.cpu + (k % s.materials) * kSrvsPerMaterial * u64{increment},
                        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        }
        {
            // A MINIMUM_ sampler into the sampler heap's spare slots (the
            // frames use the first four): the first one in the process makes
            // the backend rebuild its pipelines at their next draw, while
            // the frames draw.
            const auto& sl = layout::D3D12_SAMPLER_DESC[1];
            g.zero(g.ctx().desc, sl.size);
            g.w32(g.ctx().desc + sl.Filter, D3D12_FILTER_MINIMUM_MIN_MAG_MIP_LINEAR);
            g.w32(g.ctx().desc + sl.AddressU, D3D12_TEXTURE_ADDRESS_MODE_CLAMP);
            g.w32(g.ctx().desc + sl.AddressV, D3D12_TEXTURE_ADDRESS_MODE_CLAMP);
            g.w32(g.ctx().desc + sl.AddressW, D3D12_TEXTURE_ADDRESS_MODE_CLAMP);
            g.w32(g.ctx().desc + sl.MaxAnisotropy, 1);
            g.w32(g.ctx().desc + sl.ComparisonFunc, D3D12_COMPARISON_FUNC_NEVER);
            g.wf(g.ctx().desc + sl.MaxLOD, 1000.0f);
            (void)g.com(dev, DeviceSlot::CreateSampler, g.ctx().desc,
                        samplers.cpu + (8 + round % 32) * u64{sampler_increment});
        }
        EXPECT_EQ(g.com(extra_buffer, 2 /* Release */), 0u);
        EXPECT_EQ(g.com(pso, 2 /* Release */), 0u);
        t_ctx = nullptr;
    }

private:
    /// Shader-visible heap slots past every frame's ring (churn).
    static constexpr u32 kSpareSlots = 64;
    static constexpr u32 kSpareSlot = kOnlineHeapSize + 0;
    static constexpr u32 kFramesInFlight = 3;
    static constexpr u32 kLists = 8;
    static constexpr u64 kUploadPerFrame = 4u << 20;

    // Helpers that may not use ASSERT (they return values).
    static void ASSERT_RESULT(u64 hr) { EXPECT_EQ(hr, S_OK); }

    /// The calling thread's scratch for per-call structures.
    GuestAddr scr() { return g.ctx().scratch; }

    /// Streaming uploads on the copy queue, waited on by the direct queue.
    void copy_upload(u64 n) {
        const u32 f = static_cast<u32>(n % kFramesInFlight);
        ASSERT_RESULT(g.com(copy_allocators[f], 8));
        ASSERT_RESULT(g.com(copy_list, GraphicsCommandListSlot::Reset, copy_allocators[f], 0u));
        (void)g.com(copy_list, GraphicsCommandListSlot::CopyBufferRegion, streamed,
                    u64{(n % 4) * 65536}, upload, u64{kUploadPerFrame * kFramesInFlight},
                    u64{65536});
        ASSERT_RESULT(g.com(copy_list, GraphicsCommandListSlot::Close));
        execute(copy, {copy_list});
        (void)g.com(copy, CommandQueueSlot::Signal, copy_fence, n);
        (void)g.com(direct, CommandQueueSlot::Wait, copy_fence, n);
    }

    struct Task {
        u64 frame{0};
        u32 list{0};
    };
    void publish(u64 n) {
        {
            std::lock_guard<std::mutex> lock(task_mutex);
            for (u32 l = 0; l < kLists; ++l) tasks.push_back({n, l});
        }
        task_cv.notify_all();
    }
    void wait_closed(u64 n, std::initializer_list<u32> which) {
        std::unique_lock<std::mutex> lock(done_mutex);
        done_cv.wait(lock, [&] {
            for (const u32 l : which) {
                if (closed[n % kFramesInFlight][l] != n) return false;
            }
            return true;
        });
    }
    void worker(u32 t) {
        t_ctx = &g.thread_ctx[t];
        for (;;) {
            Task task;
            {
                std::unique_lock<std::mutex> lock(task_mutex);
                task_cv.wait(lock, [&] { return workers_stop || !tasks.empty(); });
                if (tasks.empty()) break;
                task = tasks.front();
                tasks.erase(tasks.begin());
            }
            record_list(task.frame, task.list);
            {
                std::lock_guard<std::mutex> lock(done_mutex);
                closed[task.frame % kFramesInFlight][task.list] = task.frame;
            }
            done_cv.notify_all();
        }
        t_ctx = nullptr;
    }
    /// List @p l of frame @p n, from Reset to Close, on the calling worker.
    void record_list(u64 n, u32 l) {
        const u32 f = static_cast<u32>(n % kFramesInFlight);
        Ctx& c = g.ctx();
        const u32 per_frame = kOnlineHeapSize / kFramesInFlight;
        const u32 per_list = per_frame / kLists;
        c.ring = c.ring_start = f * per_frame + l * per_list;
        c.ring_end = c.ring_start + per_list;
        c.cb_cursor = f * kUploadPerFrame + l * (kUploadPerFrame / kLists);
        const GuestAddr list = frame_lists[f][l];
        ASSERT_RESULT(g.com(allocators[f][l], 8 /* Reset */));
        const u64 reset_start = s.measure_list_reset ? fp::now_ns() : 0;
        const u64 reset_result = g.com(list, GraphicsCommandListSlot::Reset, allocators[f][l], 0u);
        if (s.measure_list_reset) c.list_reset_ns += fp::now_ns() - reset_start;
        ASSERT_RESULT(reset_result);
        if (l == 0) {
            prepass(list);
        } else if (l <= 4) {
            base_pass(list, l - 1);
        } else if (l == 5) {
            shadows(list);
        } else if (l == 6) {
            lighting_and_post(list);
        } else {
            ui(list);
        }
        ASSERT_RESULT(g.com(list, GraphicsCommandListSlot::Close));
    }

    GuestAddr queue(u32 type) {
        const auto& l = layout::D3D12_COMMAND_QUEUE_DESC[1];
        g.zero(g.ctx().desc, l.size);
        g.w32(g.ctx().desc + l.Type, type);
        return g.made(g.com(dev, DeviceSlot::CreateCommandQueue, g.ctx().desc,
                            g.iid(IID_ID3D12COMMANDQUEUE), g.ctx().out));
    }
    GuestAddr fence() {
        return g.made(g.com(dev, DeviceSlot::CreateFence, u64{0}, 0u,
                            g.iid(IID_ID3D12FENCE), g.ctx().out));
    }
    GuestAddr allocator(u32 type) {
        return g.made(g.com(dev, DeviceSlot::CreateCommandAllocator, type,
                            g.iid(IID_ID3D12COMMANDALLOCATOR), g.ctx().out));
    }
    GuestAddr command_list(u32 type, GuestAddr alloc) {
        return g.made(g.com(dev, DeviceSlot::CreateCommandList, 0u, type, alloc, 0u,
                            g.iid(IID_ID3D12GRAPHICSCOMMANDLIST), g.ctx().out));
    }
    void execute(GuestAddr q, std::initializer_list<GuestAddr> which) {
        usize i = 0;
        for (const GuestAddr list : which) g.w64(g.ctx().array + 8 * i++, list);
        (void)g.com(q, CommandQueueSlot::ExecuteCommandLists, static_cast<u32>(i), g.ctx().array);
    }

    GuestAddr root(const RootSignatureDesc& rs) {
        std::vector<u8> blob;
        std::string error;
        EXPECT_EQ(serialize_root_signature(rs, ROOT_SIGNATURE_VERSION_1_0, blob, error), S_OK)
            << error;
        (void)g.memory.write_bytes(g.ctx().blob, blob.data(), blob.size());
        return g.made(g.com(dev, DeviceSlot::CreateRootSignature, 0u, g.ctx().blob, blob.size(),
                            g.iid(IID_ID3D12ROOTSIGNATURE), g.ctx().out));
    }

    void make_roots() {
        const auto table = [](u32 type, u32 count, u32 visibility) {
            RootParameter p;
            p.parameter_type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            p.shader_visibility = visibility;
            RootDescriptorRange r;
            r.range_type = type;
            r.num_descriptors = count;
            p.ranges.push_back(r);
            return p;
        };
        const auto cbv = [](u32 reg, u32 visibility) {
            RootParameter p;
            p.parameter_type = D3D12_ROOT_PARAMETER_TYPE_CBV;
            p.shader_register = reg;
            p.shader_visibility = visibility;
            return p;
        };
        RootSignatureDesc rs;
        rs.flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
        RootParameter constants;
        constants.parameter_type = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        constants.shader_register = 3;
        constants.num_32bit_values = 32;  // PassConstants: 8 float4
        constants.shader_visibility = D3D12_SHADER_VISIBILITY_ALL;
        rs.parameters = {
            table(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, kSrvsPerMaterial, D3D12_SHADER_VISIBILITY_PIXEL),
            table(D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 4, D3D12_SHADER_VISIBILITY_PIXEL),
            cbv(0, D3D12_SHADER_VISIBILITY_ALL),
            cbv(1, D3D12_SHADER_VISIBILITY_ALL),
            cbv(2, D3D12_SHADER_VISIBILITY_PIXEL),
            constants,
            table(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, D3D12_SHADER_VISIBILITY_VERTEX),
            table(D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, D3D12_SHADER_VISIBILITY_VERTEX),
        };
        graphics_root = root(rs);
        RootSignatureDesc cs;
        RootParameter cs_constants = constants;
        cs.parameters = {table(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, D3D12_SHADER_VISIBILITY_ALL),
                         table(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, D3D12_SHADER_VISIBILITY_ALL),
                         cs_constants};
        compute_root = root(cs);
    }

    struct PsoDesc {
        const unsigned char* vs{nullptr};
        usize vs_size{0};
        const unsigned char* ps{nullptr};
        usize ps_size{0};
        const unsigned char* gs{nullptr};
        usize gs_size{0};
        u32 elements{0};        // 1: position, 2: position + attributes, 3: UI
        u32 targets{0};
        u32 target_format{DXGI_FORMAT_R16G16B16A16_FLOAT};
        bool depth{false};
        bool depth_write{false};
        u32 depth_func{D3D12_COMPARISON_FUNC_GREATER_EQUAL};
        bool blend{false};
        u32 cull{D3D12_CULL_MODE_BACK};
        i32 depth_bias{0};
    };

    GuestAddr pipeline(const PsoDesc& d) {
        GuestAddr at = g.ctx().shader;
        const auto put = [&](const unsigned char* bytes, usize size) {
            const GuestAddr here = at;
            (void)g.memory.write_bytes(here, bytes, size);
            at += (size + 255) & ~usize{255};
            return here;
        };
        const auto& gl = layout::D3D12_GRAPHICS_PIPELINE_STATE_DESC[1];
        const auto& ie = layout::D3D12_INPUT_ELEMENT_DESC[1];
        const auto& bl = layout::D3D12_RENDER_TARGET_BLEND_DESC[1];
        g.zero(g.ctx().desc, gl.size);
        g.w64(g.ctx().desc + gl.pRootSignature, graphics_root);
        g.w64(g.ctx().desc + gl.VS_pShaderBytecode, put(d.vs, d.vs_size));
        g.w64(g.ctx().desc + gl.VS_BytecodeLength, d.vs_size);
        if (d.ps != nullptr) {
            g.w64(g.ctx().desc + gl.PS_pShaderBytecode, put(d.ps, d.ps_size));
            g.w64(g.ctx().desc + gl.PS_BytecodeLength, d.ps_size);
        }
        if (d.gs != nullptr) {
            g.w64(g.ctx().desc + gl.GS_pShaderBytecode, put(d.gs, d.gs_size));
            g.w64(g.ctx().desc + gl.GS_BytecodeLength, d.gs_size);
        }
        for (u32 t = 0; t < 8; ++t) {
            const GuestAddr rt = g.ctx().desc + gl.BlendState_RenderTarget + t * bl.size;
            (void)g.memory.write_u8(rt + bl.RenderTargetWriteMask, 0xF);
            if (d.blend && t < d.targets) {
                g.w32(rt + bl.BlendEnable, 1);
                g.w32(rt + bl.SrcBlend, D3D12_BLEND_ONE);
                g.w32(rt + bl.DestBlend, D3D12_BLEND_ONE);
                g.w32(rt + bl.BlendOp, D3D12_BLEND_OP_ADD);
                g.w32(rt + bl.SrcBlendAlpha, D3D12_BLEND_ONE);
                g.w32(rt + bl.DestBlendAlpha, D3D12_BLEND_ONE);
                g.w32(rt + bl.BlendOpAlpha, D3D12_BLEND_OP_ADD);
            }
        }
        g.w32(g.ctx().desc + gl.SampleMask, 0xFFFFFFFFu);
        g.w32(g.ctx().desc + gl.RasterizerState_FillMode, D3D12_FILL_MODE_SOLID);
        g.w32(g.ctx().desc + gl.RasterizerState_CullMode, d.cull);
        g.w32(g.ctx().desc + gl.RasterizerState_DepthBias, static_cast<u32>(d.depth_bias));
        g.w32(g.ctx().desc + gl.RasterizerState_DepthClipEnable, 1);
        g.w32(g.ctx().desc + gl.DepthStencilState_DepthEnable, d.depth ? 1u : 0u);
        g.w32(g.ctx().desc + gl.DepthStencilState_DepthWriteMask,
              d.depth_write ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO);
        g.w32(g.ctx().desc + gl.DepthStencilState_DepthFunc, d.depth_func);
        // The input layout: semantic names in guest memory.
        static const char* kSemantic = "ATTRIBUTE";
        (void)g.memory.write_bytes(g.ctx().names, reinterpret_cast<const u8*>(kSemantic), 10);
        struct Element {
            u32 index, format, slot, offset;
        };
        std::vector<Element> elements;
        if (d.elements >= 1 && d.elements <= 2) {
            elements.push_back({0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0});
        }
        if (d.elements == 2) {
            elements.push_back({1, DXGI_FORMAT_R32G32B32_FLOAT, 1, 0});
            elements.push_back({2, DXGI_FORMAT_R32G32_FLOAT, 1, 12});
            elements.push_back({3, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 20});
        }
        if (d.elements == 3) {
            elements.push_back({0, DXGI_FORMAT_R32G32_FLOAT, 0, 0});
            elements.push_back({1, DXGI_FORMAT_R32G32_FLOAT, 0, 8});
        }
        const GuestAddr layout_at = scr() + 0x800;
        for (usize e = 0; e < elements.size(); ++e) {
            const GuestAddr el = layout_at + e * ie.size;
            g.zero(el, ie.size);
            g.w64(el + ie.SemanticName, g.ctx().names);
            g.w32(el + ie.SemanticIndex, elements[e].index);
            g.w32(el + ie.Format, elements[e].format);
            g.w32(el + ie.InputSlot, elements[e].slot);
            g.w32(el + ie.AlignedByteOffset, elements[e].offset);
            g.w32(el + ie.InputSlotClass, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA);
        }
        if (!elements.empty()) {
            g.w64(g.ctx().desc + gl.InputLayout_pInputElementDescs, layout_at);
            g.w32(g.ctx().desc + gl.InputLayout_NumElements, static_cast<u32>(elements.size()));
        }
        g.w32(g.ctx().desc + gl.PrimitiveTopologyType, D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE);
        g.w32(g.ctx().desc + gl.NumRenderTargets, d.targets);
        for (u32 t = 0; t < d.targets; ++t) {
            g.w32(g.ctx().desc + gl.RTVFormats + t * 4, d.target_format);
        }
        if (d.depth) g.w32(g.ctx().desc + gl.DSVFormat, DXGI_FORMAT_D32_FLOAT);
        g.w32(g.ctx().desc + gl.SampleDesc_Count, 1);
        return g.made(g.com(dev, DeviceSlot::CreateGraphicsPipelineState, g.ctx().desc,
                            g.iid(IID_ID3D12PIPELINESTATE), g.ctx().out));
    }

    void make_pipelines() {
        // Prepass and shadow depth: four "materials" each (depth bias and
        // cull variants), as masked and two-sided materials make them.
        for (u32 v = 0; v < 4; ++v) {
            PsoDesc d;
            d.vs = g_bench_vs_depth;
            d.vs_size = sizeof(g_bench_vs_depth);
            d.elements = 1;
            d.depth = d.depth_write = true;
            d.cull = v % 2 == 0 ? D3D12_CULL_MODE_BACK : D3D12_CULL_MODE_NONE;
            d.depth_bias = static_cast<i32>(v * 3);
            depth_psos.push_back(pipeline(d));
        }
        for (u32 v = 0; v < 24; ++v) {
            PsoDesc d;
            d.vs = g_bench_vs_base;
            d.vs_size = sizeof(g_bench_vs_base);
            d.ps = g_bench_ps_base;
            d.ps_size = sizeof(g_bench_ps_base);
            d.elements = 2;
            d.targets = 4;
            d.depth = true;
            d.depth_write = false;
            d.cull = v % 3 == 0 ? D3D12_CULL_MODE_NONE : D3D12_CULL_MODE_BACK;
            d.depth_bias = static_cast<i32>(v);  // distinct pipelines
            base_psos.push_back(pipeline(d));
        }
        {
            PsoDesc d;
            d.vs = g_bench_vs_layer;
            d.vs_size = sizeof(g_bench_vs_layer);
            d.elements = 1;
            d.depth = d.depth_write = true;
            layer_pso = pipeline(d);
            d.vs = g_bench_vs_layered;
            d.vs_size = sizeof(g_bench_vs_layered);
            d.gs = g_bench_gs_layered;
            d.gs_size = sizeof(g_bench_gs_layered);
            gs_pso = pipeline(d);
        }
        {
            PsoDesc d;
            d.vs = g_bench_vs_fullscreen;
            d.vs_size = sizeof(g_bench_vs_fullscreen);
            d.ps = g_bench_ps_light;
            d.ps_size = sizeof(g_bench_ps_light);
            d.targets = 1;
            d.blend = true;
            d.cull = D3D12_CULL_MODE_NONE;
            light_pso = pipeline(d);
        }
        {
            PsoDesc d;
            d.vs = g_bench_vs_ui;
            d.vs_size = sizeof(g_bench_vs_ui);
            d.ps = g_bench_ps_ui;
            d.ps_size = sizeof(g_bench_ps_ui);
            d.elements = 3;
            d.targets = 1;
            d.blend = true;
            d.cull = D3D12_CULL_MODE_NONE;
            ui_pso = pipeline(d);
        }
        {
            const auto& cl = layout::D3D12_COMPUTE_PIPELINE_STATE_DESC[1];
            g.zero(g.ctx().desc, cl.size);
            (void)g.memory.write_bytes(g.ctx().shader, g_bench_cs_post, sizeof(g_bench_cs_post));
            g.w64(g.ctx().desc + cl.pRootSignature, compute_root);
            g.w64(g.ctx().desc + cl.CS_pShaderBytecode, g.ctx().shader);
            g.w64(g.ctx().desc + cl.CS_BytecodeLength, sizeof(g_bench_cs_post));
            post_pso = g.made(g.com(dev, DeviceSlot::CreateComputePipelineState, g.ctx().desc,
                                    g.iid(IID_ID3D12PIPELINESTATE), g.ctx().out));
        }
    }

    GuestAddr texture(u32 width, u32 height, u32 slices, u32 format, u32 flags,
                      u32 state, u32 heap_type = D3D12_HEAP_TYPE_DEFAULT) {
        const auto& hp = layout::D3D12_HEAP_PROPERTIES[1];
        const auto& rd = layout::D3D12_RESOURCE_DESC[1];
        g.zero(g.ctx().desc, hp.size);
        g.zero(g.ctx().desc2, rd.size);
        g.w32(g.ctx().desc + hp.Type, heap_type);
        g.w32(g.ctx().desc2 + rd.Dimension, D3D12_RESOURCE_DIMENSION_TEXTURE2D);
        g.w64(g.ctx().desc2 + rd.Width, width);
        g.w32(g.ctx().desc2 + rd.Height, height);
        (void)g.memory.write_u16(g.ctx().desc2 + rd.DepthOrArraySize, static_cast<u16>(slices));
        (void)g.memory.write_u16(g.ctx().desc2 + rd.MipLevels, 1);
        g.w32(g.ctx().desc2 + rd.Format, format);
        g.w32(g.ctx().desc2 + rd.SampleDesc_Count, 1);
        g.w32(g.ctx().desc2 + rd.Layout, D3D12_TEXTURE_LAYOUT_UNKNOWN);
        g.w32(g.ctx().desc2 + rd.Flags, flags);
        return g.made(g.com(dev, DeviceSlot::CreateCommittedResource, g.ctx().desc, 0u, g.ctx().desc2,
                            state, 0u, g.iid(IID_ID3D12RESOURCE), g.ctx().out));
    }
    GuestAddr buffer(u64 bytes, u32 heap_type, u32 state, u32 flags = 0) {
        const auto& hp = layout::D3D12_HEAP_PROPERTIES[1];
        const auto& rd = layout::D3D12_RESOURCE_DESC[1];
        g.zero(g.ctx().desc, hp.size);
        g.zero(g.ctx().desc2, rd.size);
        g.w32(g.ctx().desc + hp.Type, heap_type);
        g.w32(g.ctx().desc2 + rd.Dimension, D3D12_RESOURCE_DIMENSION_BUFFER);
        g.w64(g.ctx().desc2 + rd.Width, bytes);
        g.w32(g.ctx().desc2 + rd.Height, 1);
        (void)g.memory.write_u16(g.ctx().desc2 + rd.DepthOrArraySize, 1);
        (void)g.memory.write_u16(g.ctx().desc2 + rd.MipLevels, 1);
        g.w32(g.ctx().desc2 + rd.SampleDesc_Count, 1);
        g.w32(g.ctx().desc2 + rd.Layout, D3D12_TEXTURE_LAYOUT_ROW_MAJOR);
        g.w32(g.ctx().desc2 + rd.Flags, flags);
        return g.made(g.com(dev, DeviceSlot::CreateCommittedResource, g.ctx().desc, 0u, g.ctx().desc2,
                            state, 0u, g.iid(IID_ID3D12RESOURCE), g.ctx().out));
    }
    u64 va(GuestAddr resource) { return g.com(resource, ResourceSlot::GetGPUVirtualAddress); }

    void make_resources() {
        const u32 rt = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        for (auto& gb : gbuffer) {
            gb = texture(s.width, s.height, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, rt,
                         D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        }
        scene_color = texture(s.width, s.height, 1, DXGI_FORMAT_R16G16B16A16_FLOAT,
                              rt | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                              D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        post[0] = texture(s.width / 2, s.height / 2, 1, DXGI_FORMAT_R16G16B16A16_FLOAT,
                          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                          D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        post[1] = texture(s.width / 2, s.height / 2, 1, DXGI_FORMAT_R16G16B16A16_FLOAT,
                          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                          D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        depth = texture(s.width, s.height, 1, DXGI_FORMAT_R32_TYPELESS,
                        D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL,
                        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        shadow = texture(1024, 1024, 4, DXGI_FORMAT_R32_TYPELESS,
                         D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL,
                         D3D12_RESOURCE_STATE_DEPTH_WRITE);
        cube = texture(512, 512, 6, DXGI_FORMAT_R32_TYPELESS,
                       D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL,
                       D3D12_RESOURCE_STATE_DEPTH_WRITE);
        for (u32 m = 0; m < kTextures; ++m) {
            material_textures[m] = texture(64, 64, 1, DXGI_FORMAT_R8G8B8A8_UNORM, 0,
                                           D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        }
        positions = buffer(kVertices * 12u, D3D12_HEAP_TYPE_DEFAULT,
                           D3D12_RESOURCE_STATE_COPY_DEST);
        attributes = buffer(kVertices * 36u, D3D12_HEAP_TYPE_DEFAULT,
                            D3D12_RESOURCE_STATE_COPY_DEST);
        indices = buffer(1u << 20, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST);
        materials_cb = buffer(64u * 1024u, D3D12_HEAP_TYPE_DEFAULT,
                              D3D12_RESOURCE_STATE_COPY_DEST);
        // Per-frame constants (view + one Primitive block a draw), three
        // frames of it, plus the copy queue's source.
        upload = buffer(kUploadPerFrame * kFramesInFlight + 65536, D3D12_HEAP_TYPE_UPLOAD,
                        D3D12_RESOURCE_STATE_GENERIC_READ);
        streamed = buffer(4u * 65536u, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON);
        readback = buffer(4096, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
        for (u32 k = 0; k < s.extra_buffers; ++k) {
            extra.push_back(buffer(4096, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON));
        }
        ASSERT_EQ(g.com(upload, ResourceSlot::Map, 0u, 0u, g.ctx().out2), S_OK);
        upload_host = g.r64(g.ctx().out2);
        upload_va = va(upload);
        positions_va = va(positions);
        attributes_va = va(attributes);
        indices_va = va(indices);
        materials_va = va(materials_cb);
        fill_geometry();
    }

    /// Every constant block of the upload ring: identity matrices, then
    /// parameters (View: view_params[0] = 0.5, [1] = (1, 1, 0, 0); Primitive:
    /// the same words). Meshes: 200 small clockwise triangles each at z = 0.5,
    /// mesh 0's first one over the top-left pixel; indices 0..359 per mesh.
    void fill_geometry() {
        std::vector<u8> block(256, 0);
        const auto put_f = [&](std::vector<u8>& to, usize at, float v) {
            std::memcpy(to.data() + at, &v, 4);
        };
        for (u32 k = 0; k < 4; ++k) put_f(block, (k * 4 + k) * 4, 1.0f);
        for (u32 k = 0; k < 4; ++k) put_f(block, 64 + k * 4, 0.5f);
        put_f(block, 80, 1.0f);
        put_f(block, 84, 1.0f);
        const u64 ring_bytes = kUploadPerFrame * kFramesInFlight + 65536;
        for (u64 at = 0; at + 256 <= ring_bytes; at += 256) {
            (void)g.memory.write_bytes(upload_host + at, block.data(), block.size());
        }
        const u64 pos_bytes = kVertices * 12u;
        const u64 attr_bytes = kVertices * 36u;
        const u64 index_bytes = 97u * 1024u;
        const u64 material_bytes = 64u * 1024u;
        const GuestAddr staging =
            buffer(pos_bytes + attr_bytes + index_bytes + material_bytes,
                   D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        ASSERT_EQ(g.com(staging, ResourceSlot::Map, 0u, 0u, g.ctx().out2), S_OK);
        const GuestAddr host = g.r64(g.ctx().out2);
        std::vector<float> pos(kVertices * 3);
        std::vector<float> attr(kVertices * 9);
        u32 seed = 12345;
        const auto rnd = [&]() {
            seed = seed * 1664525u + 1013904223u;
            return static_cast<float>(seed >> 8) / 16777216.0f;
        };
        for (u32 v = 0; v < kVertices; v += 3) {
            float cx = rnd() * 1.9f - 0.95f;
            float cy = rnd() * 1.9f - 0.95f;
            if (v == 0) {
                cx = -1.0f;
                cy = 1.0f;
            }
            const float size = 0.06f;
            const float tri[3][2] = {{cx, cy}, {cx + size, cy}, {cx, cy - size}};
            for (u32 k = 0; k < 3 && v + k < kVertices; ++k) {
                pos[(v + k) * 3 + 0] = tri[k][0];
                pos[(v + k) * 3 + 1] = tri[k][1];
                pos[(v + k) * 3 + 2] = 0.5f;
                float* a = &attr[(v + k) * 9];
                a[0] = 0; a[1] = 0; a[2] = 1;      // normal
                a[3] = 0.5f; a[4] = 0.5f;          // uv
                a[5] = 1; a[6] = 0; a[7] = 0; a[8] = 1;  // tangent
            }
        }
        std::vector<u16> idx(index_bytes / 2, 0);
        for (u32 m = 0; m < 97; ++m) {
            for (u32 i = 0; i < kIndicesPerDraw; ++i) idx[m * 512 + i] = static_cast<u16>(i);
        }
        std::vector<float> mats(material_bytes / 4, 0.25f);
        (void)g.memory.write_bytes(host, reinterpret_cast<const u8*>(pos.data()), pos_bytes);
        (void)g.memory.write_bytes(host + pos_bytes, reinterpret_cast<const u8*>(attr.data()),
                                   attr_bytes);
        (void)g.memory.write_bytes(host + pos_bytes + attr_bytes,
                                   reinterpret_cast<const u8*>(idx.data()), index_bytes);
        (void)g.memory.write_bytes(host + pos_bytes + attr_bytes + index_bytes,
                                   reinterpret_cast<const u8*>(mats.data()), material_bytes);
        const GuestAddr alloc = allocator(D3D12_COMMAND_LIST_TYPE_DIRECT);
        const GuestAddr list = command_list(D3D12_COMMAND_LIST_TYPE_DIRECT, alloc);
        (void)g.com(list, GraphicsCommandListSlot::CopyBufferRegion, positions, u64{0}, staging,
                    u64{0}, pos_bytes);
        (void)g.com(list, GraphicsCommandListSlot::CopyBufferRegion, attributes, u64{0},
                    staging, pos_bytes, attr_bytes);
        (void)g.com(list, GraphicsCommandListSlot::CopyBufferRegion, indices, u64{0}, staging,
                    pos_bytes + attr_bytes, index_bytes);
        (void)g.com(list, GraphicsCommandListSlot::CopyBufferRegion, materials_cb, u64{0},
                    staging, pos_bytes + attr_bytes + index_bytes, material_bytes);
        transition(list, positions, D3D12_RESOURCE_STATE_COPY_DEST,
                   D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
        transition(list, attributes, D3D12_RESOURCE_STATE_COPY_DEST,
                   D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
        transition(list, indices, D3D12_RESOURCE_STATE_COPY_DEST,
                   D3D12_RESOURCE_STATE_INDEX_BUFFER);
        transition(list, materials_cb, D3D12_RESOURCE_STATE_COPY_DEST,
                   D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
        ASSERT_EQ(g.com(list, GraphicsCommandListSlot::Close), S_OK);
        execute(direct, {list});
        ++probe_value;
        (void)g.com(direct, CommandQueueSlot::Signal, probe_fence, probe_value);
        wait_probe(probe_value);
    }

    struct Heap {
        GuestAddr heap{0};
        u64 cpu{0};
        u64 gpu{0};
    };
    Heap descriptor_heap(u32 type, u32 count, bool visible) {
        const auto& l = layout::D3D12_DESCRIPTOR_HEAP_DESC[1];
        g.zero(g.ctx().desc, l.size);
        g.w32(g.ctx().desc + l.Type, type);
        g.w32(g.ctx().desc + l.NumDescriptors, count);
        g.w32(g.ctx().desc + l.Flags, visible ? D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE : 0u);
        Heap h;
        h.heap = g.made(g.com(dev, DeviceSlot::CreateDescriptorHeap, g.ctx().desc,
                              g.iid(IID_ID3D12DESCRIPTORHEAP), g.ctx().out));
        (void)g.com(h.heap, DescriptorHeapSlot::GetCPUDescriptorHandleForHeapStart, g.ctx().out2);
        h.cpu = g.r64(g.ctx().out2);
        if (visible) {
            (void)g.com(h.heap, DescriptorHeapSlot::GetGPUDescriptorHandleForHeapStart, g.ctx().out2);
            h.gpu = g.r64(g.ctx().out2);
        }
        return h;
    }

    void srv(GuestAddr resource, u32 format, u32 slices, u64 dest) {
        const auto& l = layout::D3D12_SHADER_RESOURCE_VIEW_DESC[1];
        g.zero(g.ctx().desc, l.size);
        g.w32(g.ctx().desc + l.Format, format);
        g.w32(g.ctx().desc + l.Shader4ComponentMapping, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
        if (slices > 1) {
            g.w32(g.ctx().desc + l.ViewDimension, D3D12_SRV_DIMENSION_TEXTURE2DARRAY);
            g.w32(g.ctx().desc + l.Texture2DArray_MipLevels, 1);
            g.w32(g.ctx().desc + l.Texture2DArray_ArraySize, slices);
        } else {
            g.w32(g.ctx().desc + l.ViewDimension, D3D12_SRV_DIMENSION_TEXTURE2D);
            g.w32(g.ctx().desc + l.Texture2D_MipLevels, 1);
        }
        (void)g.com(dev, DeviceSlot::CreateShaderResourceView, resource, g.ctx().desc, dest);
    }
    void dsv(GuestAddr resource, u32 first, u32 slices, u64 dest) {
        const auto& l = layout::D3D12_DEPTH_STENCIL_VIEW_DESC[1];
        g.zero(g.ctx().desc, l.size);
        g.w32(g.ctx().desc + l.Format, DXGI_FORMAT_D32_FLOAT);
        g.w32(g.ctx().desc + l.ViewDimension, D3D12_DSV_DIMENSION_TEXTURE2DARRAY);
        g.w32(g.ctx().desc + l.Texture2DArray_FirstArraySlice, first);
        g.w32(g.ctx().desc + l.Texture2DArray_ArraySize, slices);
        (void)g.com(dev, DeviceSlot::CreateDepthStencilView, resource, g.ctx().desc, dest);
    }

    void make_descriptors() {
        online = descriptor_heap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
                                kOnlineHeapSize + kSpareSlots, true);
        offline = descriptor_heap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4096, false);
        samplers = descriptor_heap(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 64, true);
        rtvs = descriptor_heap(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 16, false);
        dsvs = descriptor_heap(D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 16, false);
        // Offline: kSrvsPerMaterial per material, then the G-buffer + depth
        // (5), the post chain (SRV/UAV pairs), the height map.
        for (u32 m = 0; m < s.materials; ++m) {
            for (u32 k = 0; k < kSrvsPerMaterial; ++k) {
                srv(material_textures[(m * 7 + k) % kTextures], DXGI_FORMAT_R8G8B8A8_UNORM, 1,
                    offline.cpu + (m * kSrvsPerMaterial + k) * u64{increment});
            }
        }
        lighting_srvs = s.materials * kSrvsPerMaterial;
        for (u32 k = 0; k < 4; ++k) {
            srv(gbuffer[k], DXGI_FORMAT_R16G16B16A16_FLOAT, 1,
                offline.cpu + (lighting_srvs + k) * u64{increment});
        }
        srv(depth, DXGI_FORMAT_R32_FLOAT, 1, offline.cpu + (lighting_srvs + 4) * u64{increment});
        post_descriptors = lighting_srvs + 5;
        // Post: [scene SRV, post0 UAV], [post0 SRV, post1 UAV], [post1 SRV, post0 UAV].
        const auto uav = [&](GuestAddr r, u64 dest) {
            const auto& l = layout::D3D12_UNORDERED_ACCESS_VIEW_DESC[1];
            g.zero(g.ctx().desc, l.size);
            g.w32(g.ctx().desc + l.Format, DXGI_FORMAT_R16G16B16A16_FLOAT);
            g.w32(g.ctx().desc + l.ViewDimension, D3D12_UAV_DIMENSION_TEXTURE2D);
            (void)g.com(dev, DeviceSlot::CreateUnorderedAccessView, r, 0u, g.ctx().desc, dest);
        };
        const auto at = [&](u32 index) { return offline.cpu + index * u64{increment}; };
        srv(scene_color, DXGI_FORMAT_R16G16B16A16_FLOAT, 1, at(post_descriptors + 0));
        uav(post[0], at(post_descriptors + 1));
        srv(post[0], DXGI_FORMAT_R16G16B16A16_FLOAT, 1, at(post_descriptors + 2));
        uav(post[1], at(post_descriptors + 3));
        srv(post[1], DXGI_FORMAT_R16G16B16A16_FLOAT, 1, at(post_descriptors + 4));
        uav(post[0], at(post_descriptors + 5));
        height_srv = post_descriptors + 6;
        srv(material_textures[0], DXGI_FORMAT_R8G8B8A8_UNORM, 1, at(height_srv));
        // Samplers: four.
        const auto& sl = layout::D3D12_SAMPLER_DESC[1];
        for (u32 k = 0; k < 4; ++k) {
            g.zero(g.ctx().desc, sl.size);
            g.w32(g.ctx().desc + sl.Filter, k == 3 ? D3D12_FILTER_MIN_MAG_MIP_POINT
                                            : D3D12_FILTER_MIN_MAG_MIP_LINEAR);
            g.w32(g.ctx().desc + sl.AddressU, D3D12_TEXTURE_ADDRESS_MODE_WRAP);
            g.w32(g.ctx().desc + sl.AddressV, D3D12_TEXTURE_ADDRESS_MODE_WRAP);
            g.w32(g.ctx().desc + sl.AddressW, D3D12_TEXTURE_ADDRESS_MODE_WRAP);
            g.w32(g.ctx().desc + sl.MaxAnisotropy, 1);
            g.w32(g.ctx().desc + sl.ComparisonFunc, D3D12_COMPARISON_FUNC_NEVER);
            g.wf(g.ctx().desc + sl.MaxLOD, 1000.0f);
            (void)g.com(dev, DeviceSlot::CreateSampler, g.ctx().desc,
                        samplers.cpu + k * u64{sampler_increment});
        }
        // RTVs: G-buffer 0-3, scene colour 4.
        const auto& rl = layout::D3D12_RENDER_TARGET_VIEW_DESC[1];
        const auto rtv = [&](GuestAddr r, u32 index) {
            g.zero(g.ctx().desc, rl.size);
            g.w32(g.ctx().desc + rl.Format, DXGI_FORMAT_R16G16B16A16_FLOAT);
            g.w32(g.ctx().desc + rl.ViewDimension, D3D12_RTV_DIMENSION_TEXTURE2D);
            (void)g.com(dev, DeviceSlot::CreateRenderTargetView, r, g.ctx().desc,
                        rtvs.cpu + index * u64{rtv_increment});
        };
        for (u32 k = 0; k < 4; ++k) rtv(gbuffer[k], k);
        rtv(scene_color, 4);
        // DSVs: scene depth 0, cascades 1-4, the cube 5.
        dsv(depth, 0, 1, dsvs.cpu);
        for (u32 k = 0; k < 4; ++k) dsv(shadow, k, 1, dsvs.cpu + (1 + k) * u64{dsv_increment});
        dsv(cube, 0, 6, dsvs.cpu + 5 * u64{dsv_increment});
        // The UI's vertices live in the attributes buffer (two float2).
    }

    // ---- recording helpers -------------------------------------------------

    void transition(GuestAddr list, GuestAddr resource, u32 before, u32 after) {
        const auto& l = layout::D3D12_RESOURCE_BARRIER[1];
        g.zero(scr(), l.size);
        g.w32(scr() + l.Type, D3D12_RESOURCE_BARRIER_TYPE_TRANSITION);
        g.w64(scr() + l.Transition_pResource, resource);
        g.w32(scr() + l.Transition_Subresource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES);
        g.w32(scr() + l.Transition_StateBefore, before);
        g.w32(scr() + l.Transition_StateAfter, after);
        (void)g.com(list, GraphicsCommandListSlot::ResourceBarrier, 1u, scr());
    }
    void uav_barrier(GuestAddr list, GuestAddr resource) {
        const auto& l = layout::D3D12_RESOURCE_BARRIER[1];
        g.zero(scr(), l.size);
        g.w32(scr() + l.Type, D3D12_RESOURCE_BARRIER_TYPE_UAV);
        g.w64(scr() + l.UAV_pResource, resource);
        (void)g.com(list, GraphicsCommandListSlot::ResourceBarrier, 1u, scr());
    }
    void viewport(GuestAddr list, u32 width, u32 height) {
        const auto& v = layout::D3D12_VIEWPORT[1];
        g.zero(scr() + 0x100, v.size);
        g.wf(scr() + 0x100 + v.Width, static_cast<float>(width));
        g.wf(scr() + 0x100 + v.Height, static_cast<float>(height));
        g.wf(scr() + 0x100 + v.MaxDepth, 1.0f);
        (void)g.com(list, GraphicsCommandListSlot::RSSetViewports, 1u, scr() + 0x100);
        g.w32(scr() + 0x140, 0);
        g.w32(scr() + 0x144, 0);
        g.w32(scr() + 0x148, width);
        g.w32(scr() + 0x14C, height);
        (void)g.com(list, GraphicsCommandListSlot::RSSetScissorRects, 1u, scr() + 0x140);
    }
    void targets(GuestAddr list, u32 first_rtv, u32 count, i32 dsv_index) {
        for (u32 k = 0; k < count; ++k) {
            g.w64(scr() + 0x200 + k * 8, rtvs.cpu + (first_rtv + k) * u64{rtv_increment});
        }
        g.w64(scr() + 0x280, dsvs.cpu + static_cast<u64>(std::max(dsv_index, 0)) * dsv_increment);
        (void)g.com(list, GraphicsCommandListSlot::OMSetRenderTargets, count,
                    count != 0 ? scr() + 0x200 : 0u, 0u,
                    dsv_index >= 0 ? scr() + 0x280 : 0u);
    }
    void clear_depth(GuestAddr list, u32 dsv_index) {
        u32 zero_bits = 0;
        (void)g.com(list, GraphicsCommandListSlot::ClearDepthStencilView,
                    dsvs.cpu + dsv_index * u64{dsv_increment}, D3D12_CLEAR_FLAG_DEPTH,
                    u64{zero_bits}, 0u, 0u, 0u);
    }
    void begin_graphics(GuestAddr list) {
        g.w64(scr() + 0x300, online.heap);
        g.w64(scr() + 0x308, samplers.heap);
        (void)g.com(list, GraphicsCommandListSlot::SetDescriptorHeaps, 2u, scr() + 0x300);
        (void)g.com(list, GraphicsCommandListSlot::SetGraphicsRootSignature, graphics_root);
        (void)g.com(list, GraphicsCommandListSlot::IASetPrimitiveTopology,
                    D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        (void)g.com(list, GraphicsCommandListSlot::SetGraphicsRootDescriptorTable, 1u,
                    samplers.gpu);
        (void)g.com(list, GraphicsCommandListSlot::SetGraphicsRootDescriptorTable, 7u,
                    samplers.gpu);
        // The view's constants: one block a list, at the frame's cursor.
        (void)g.com(list, GraphicsCommandListSlot::SetGraphicsRootConstantBufferView, 2u,
                    constants(256));
        // The vertex height map: copied once a list.
        (void)g.com(list, GraphicsCommandListSlot::SetGraphicsRootDescriptorTable, 6u,
                    copy_descriptors(height_srv, 1));
    }
    /// A block of the frame's upload ring (the engine's fast constant
    /// allocator): the GPU VA of @p bytes, filled with a pattern.
    u64 constants(u32 bytes) {
        Ctx& c = g.ctx();
        const u64 at = c.cb_cursor;
        c.cb_cursor += (bytes + 255) & ~255u;
        g.w32(upload_host + at, static_cast<u32>(at));
        return upload_va + at;
    }
    /// CopyDescriptorsSimple of @p count offline descriptors into the online
    /// ring, as the engine's descriptor cache does per draw: the table's GPU
    /// handle.
    u64 copy_descriptors(u32 first, u32 count) {
        Ctx& c = g.ctx();
        if (c.ring + count > c.ring_end) c.ring = c.ring_start;
        const u64 dest = online.cpu + c.ring * u64{increment};
        const u64 gpu = online.gpu + c.ring * u64{increment};
        (void)g.com(dev, DeviceSlot::CopyDescriptorsSimple, count, dest,
                    offline.cpu + first * u64{increment},
                    D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        c.ring += count;
        return gpu;
    }
    void mesh(GuestAddr list, u32 draw, bool attributes_too) {
        const auto& vb = layout::D3D12_VERTEX_BUFFER_VIEW[1];
        const auto& ib = layout::D3D12_INDEX_BUFFER_VIEW[1];
        const u32 mesh_index = draw % 97;
        const u32 first = mesh_index * 600;
        g.w64(scr() + 0x400 + vb.BufferLocation, positions_va + first * 12u);
        g.w32(scr() + 0x400 + vb.SizeInBytes, 600 * 12u);
        g.w32(scr() + 0x400 + vb.StrideInBytes, 12);
        g.w64(scr() + 0x400 + vb.size + vb.BufferLocation, attributes_va + first * 36u);
        g.w32(scr() + 0x400 + vb.size + vb.SizeInBytes, 600 * 36u);
        g.w32(scr() + 0x400 + vb.size + vb.StrideInBytes, 36);
        (void)g.com(list, GraphicsCommandListSlot::IASetVertexBuffers, 0u,
                    attributes_too ? 2u : 1u, scr() + 0x400);
        g.w64(scr() + 0x480 + ib.BufferLocation, indices_va + mesh_index * 1024u);
        (void)first;
        g.w32(scr() + 0x480 + ib.SizeInBytes, kIndicesPerDraw * 2u);
        g.w32(scr() + 0x480 + ib.Format, DXGI_FORMAT_R16_UINT);
        (void)g.com(list, GraphicsCommandListSlot::IASetIndexBuffer, scr() + 0x480);
    }
    void timestamp_after_geometry_draw(GuestAddr list) {
        if (s.timestamps_per_frame == 0) return;
        ++timestamp_draws;
        const u32 total = s.prepass_draws + s.base_draws / 4 * 4 +
            s.cascade_draws * 4 + s.vs_layer_draws + s.gs_layer_draws;
        while (timestamp_written < s.timestamps_per_frame &&
               u64{timestamp_draws} * s.timestamps_per_frame >=
                   u64{timestamp_written + 1} * total) {
            const u32 slot = timestamp_base + timestamp_written++;
            (void)g.com(list, GraphicsCommandListSlot::EndQuery, timestamp_heap,
                D3D12_QUERY_TYPE_TIMESTAMP, slot);
            if (s.resolve_each_timestamp) {
                (void)g.com(list, GraphicsCommandListSlot::ResolveQueryData,
                    timestamp_heap, D3D12_QUERY_TYPE_TIMESTAMP, slot, 1u,
                    timestamp_readback, u64{slot} * sizeof(u64));
            }
        }
    }
    void depth_draws(GuestAddr list, u32 count, u32 seed) {
        GuestAddr current = 0;
        for (u32 d = 0; d < count; ++d) {
            const GuestAddr pso = depth_psos[(d / s.pso_run + seed) % depth_psos.size()];
            if (pso != current) {
                (void)g.com(list, GraphicsCommandListSlot::SetPipelineState, pso);
                current = pso;
            }
            (void)g.com(list, GraphicsCommandListSlot::SetGraphicsRootConstantBufferView, 3u,
                        constants(256));
            mesh(list, d + seed, false);
            (void)g.com(list, GraphicsCommandListSlot::DrawIndexedInstanced, kIndicesPerDraw,
                        1u, 0u, 0u, 0u);
            timestamp_after_geometry_draw(list);
        }
    }

    void prepass(GuestAddr list) {
        begin_graphics(list);
        transition(list, depth, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                   D3D12_RESOURCE_STATE_DEPTH_WRITE);
        targets(list, 0, 0, 0);
        clear_depth(list, 0);
        viewport(list, s.width, s.height);
        depth_draws(list, s.prepass_draws, 0);
    }

    void base_pass(GuestAddr list, u32 part) {
        begin_graphics(list);
        if (part == 0) {
            for (u32 k = 0; k < 4; ++k) {
                transition(list, gbuffer[k], D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                           D3D12_RESOURCE_STATE_RENDER_TARGET);
            }
            float clear[4] = {0, 0, 0, 0};
            (void)g.memory.write_bytes(scr() + 0x500, reinterpret_cast<u8*>(clear), 16);
            for (u32 k = 0; k < 4; ++k) {
                (void)g.com(list, GraphicsCommandListSlot::ClearRenderTargetView,
                            rtvs.cpu + k * u64{rtv_increment}, scr() + 0x500, 0u, 0u);
            }
        }
        targets(list, 0, 4, 0);
        viewport(list, s.width, s.height);
        const u32 count = s.base_draws / 4;
        GuestAddr current = 0;
        u32 material = ~0u;
        for (u32 d = 0; d < count; ++d) {
            const u32 global = part * count + d;
            const GuestAddr pso = base_psos[(global / s.pso_run) % base_psos.size()];
            if (pso != current) {
                (void)g.com(list, GraphicsCommandListSlot::SetPipelineState, pso);
                current = pso;
            }
            const u32 m = (global / 2) % s.materials;
            if (m != material) {
                (void)g.com(list, GraphicsCommandListSlot::SetGraphicsRootConstantBufferView,
                            4u, materials_va + m * 256u);
                material = m;
            }
            (void)g.com(list, GraphicsCommandListSlot::SetGraphicsRootDescriptorTable, 0u,
                        copy_descriptors(m * kSrvsPerMaterial, kSrvsPerMaterial));
            (void)g.com(list, GraphicsCommandListSlot::SetGraphicsRootConstantBufferView, 3u,
                        constants(256));
            mesh(list, global, true);
            (void)g.com(list, GraphicsCommandListSlot::DrawIndexedInstanced, kIndicesPerDraw,
                        1u, 0u, 0u, 0u);
            timestamp_after_geometry_draw(list);
        }
    }

    void shadows(GuestAddr list) {
        begin_graphics(list);
        viewport(list, 1024, 1024);
        for (u32 c = 0; c < 4; ++c) {
            targets(list, 0, 0, static_cast<i32>(1 + c));
            clear_depth(list, 1 + c);
            depth_draws(list, s.cascade_draws, c * 13);
        }
        viewport(list, 512, 512);
        targets(list, 0, 0, 5);
        clear_depth(list, 5);
        (void)g.com(list, GraphicsCommandListSlot::SetPipelineState, layer_pso);
        for (u32 d = 0; d < s.vs_layer_draws; ++d) {
            (void)g.com(list, GraphicsCommandListSlot::SetGraphicsRootConstantBufferView, 3u,
                        constants(256));
            mesh(list, d, false);
            (void)g.com(list, GraphicsCommandListSlot::DrawIndexedInstanced, kIndicesPerDraw,
                        1u, 0u, 0u, 0u);
            timestamp_after_geometry_draw(list);
        }
        (void)g.com(list, GraphicsCommandListSlot::SetPipelineState, gs_pso);
        for (u32 d = 0; d < s.gs_layer_draws; ++d) {
            (void)g.com(list, GraphicsCommandListSlot::SetGraphicsRootConstantBufferView, 3u,
                        constants(256));
            mesh(list, d * 5, false);
            (void)g.com(list, GraphicsCommandListSlot::DrawIndexedInstanced, kIndicesPerDraw,
                        1u, 0u, 0u, 0u);
            timestamp_after_geometry_draw(list);
        }
    }

    void lighting_and_post(GuestAddr list) {
        begin_graphics(list);
        for (u32 k = 0; k < 4; ++k) {
            transition(list, gbuffer[k], D3D12_RESOURCE_STATE_RENDER_TARGET,
                       D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        }
        transition(list, depth, D3D12_RESOURCE_STATE_DEPTH_WRITE,
                   D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        transition(list, scene_color, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                   D3D12_RESOURCE_STATE_RENDER_TARGET);
        targets(list, 4, 1, -1);
        {
            float clear[4] = {0.25f, 0.25f, 0.25f, 0.25f};
            (void)g.memory.write_bytes(scr() + 0x500, reinterpret_cast<u8*>(clear), 16);
            (void)g.com(list, GraphicsCommandListSlot::ClearRenderTargetView,
                        rtvs.cpu + 4 * u64{rtv_increment}, scr() + 0x500, 0u, 0u);
        }
        viewport(list, s.width, s.height);
        (void)g.com(list, GraphicsCommandListSlot::SetPipelineState, light_pso);
        (void)g.com(list, GraphicsCommandListSlot::SetGraphicsRootDescriptorTable, 0u,
                    copy_descriptors(lighting_srvs, 5));
        for (u32 l = 0; l < s.lights; ++l) {
            for (u32 k = 0; k < 8; ++k) g.wf(scr() + 0x600 + k * 4, 0.01f * static_cast<float>(l + k));
            (void)g.com(list, GraphicsCommandListSlot::SetGraphicsRoot32BitConstants, 5u, 8u,
                        scr() + 0x600, 0u);
            (void)g.com(list, GraphicsCommandListSlot::DrawInstanced, 3u, 1u, 0u, 0u);
        }
        transition(list, scene_color, D3D12_RESOURCE_STATE_RENDER_TARGET,
                   D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        // The post chain: compute, ping-ponging two half-size textures.
        (void)g.com(list, GraphicsCommandListSlot::SetComputeRootSignature, compute_root);
        (void)g.com(list, GraphicsCommandListSlot::SetPipelineState, post_pso);
        for (u32 p = 0; p < s.post_dispatches; ++p) {
            const u32 pair = p == 0 ? 0u : 1u + (p % 2);
            const u64 table = copy_descriptors(post_descriptors + pair * 2, 2);
            (void)g.com(list, GraphicsCommandListSlot::SetComputeRootDescriptorTable, 0u, table);
            (void)g.com(list, GraphicsCommandListSlot::SetComputeRootDescriptorTable, 1u,
                        table + increment);
            for (u32 k = 0; k < 8; ++k) g.wf(scr() + 0x600 + k * 4, 1.0f);
            (void)g.com(list, GraphicsCommandListSlot::SetComputeRoot32BitConstants, 2u, 8u,
                        scr() + 0x600, 0u);
            (void)g.com(list, GraphicsCommandListSlot::Dispatch, (s.width / 2 + 7) / 8,
                        (s.height / 2 + 7) / 8, 1u);
            uav_barrier(list, post[0]);
            uav_barrier(list, post[1]);
        }
        transition(list, scene_color, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                   D3D12_RESOURCE_STATE_RENDER_TARGET);
    }

    void ui(GuestAddr list) {
        begin_graphics(list);
        targets(list, 4, 1, -1);
        viewport(list, s.width, s.height);
        (void)g.com(list, GraphicsCommandListSlot::SetPipelineState, ui_pso);
        const auto& vb = layout::D3D12_VERTEX_BUFFER_VIEW[1];
        g.w64(scr() + 0x400 + vb.BufferLocation, attributes_va);
        g.w32(scr() + 0x400 + vb.SizeInBytes, 4096 * 16u);
        g.w32(scr() + 0x400 + vb.StrideInBytes, 16);
        (void)g.com(list, GraphicsCommandListSlot::IASetVertexBuffers, 0u, 1u, scr() + 0x400);
        for (u32 d = 0; d < s.ui_draws; ++d) {
            (void)g.com(list, GraphicsCommandListSlot::SetGraphicsRootDescriptorTable, 0u,
                        copy_descriptors((d % s.materials) * kSrvsPerMaterial, 1));
            for (u32 k = 0; k < 8; ++k) g.wf(scr() + 0x600 + k * 4, 0.001f * static_cast<float>(d + k));
            (void)g.com(list, GraphicsCommandListSlot::SetGraphicsRoot32BitConstants, 5u, 8u,
                        scr() + 0x600, 0u);
            (void)g.com(list, GraphicsCommandListSlot::DrawInstanced, 6u, 1u, (d % 600) * 6u, 0u);
        }
        transition(list, scene_color, D3D12_RESOURCE_STATE_RENDER_TARGET,
                   D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    }

    Shape s;
    Guest g;
    GuestAddr dev{0}, direct{0}, copy{0}, frame_fence{0}, copy_fence{0}, probe_fence{0};
    GuestAddr timestamp_heap{0}, timestamp_readback{0};
    u32 timestamp_draws{0}, timestamp_written{0}, timestamp_base{0};
    u32 increment{0}, rtv_increment{0}, dsv_increment{0}, sampler_increment{0};
    GuestAddr graphics_root{0}, compute_root{0};
    std::vector<GuestAddr> depth_psos, base_psos;
    GuestAddr layer_pso{0}, gs_pso{0}, light_pso{0}, ui_pso{0}, post_pso{0};
    static constexpr u32 kTextures = 48;
    GuestAddr gbuffer[4]{}, scene_color{0}, post[2]{}, depth{0}, shadow{0}, cube{0};
    GuestAddr material_textures[kTextures]{};
    std::vector<GuestAddr> extra;
    GuestAddr positions{0}, attributes{0}, indices{0}, materials_cb{0}, upload{0},
        streamed{0}, readback{0};
    u64 upload_host{0}, upload_va{0}, positions_va{0}, attributes_va{0}, indices_va{0},
        materials_va{0};
    Heap online, offline, samplers, rtvs, dsvs;
    u32 lighting_srvs{0}, post_descriptors{0}, height_srv{0};
    GuestAddr allocators[kFramesInFlight][kLists]{};
    GuestAddr copy_allocators[kFramesInFlight]{};
    GuestAddr frame_lists[kFramesInFlight][kLists]{};
    GuestAddr* lists{frame_lists[0]};
    GuestAddr copy_list{0};
    // The workers (frames_threaded).
    std::vector<std::thread> workers;
    std::mutex task_mutex;
    std::condition_variable task_cv;
    std::vector<Task> tasks;
    bool workers_stop{false};
    std::mutex done_mutex;
    std::condition_variable done_cv;
    u64 closed[kFramesInFlight][kLists]{};
};

class D3D12FrameBench : public ::testing::Test {
protected:
    void SetUp() override {
        if (!::vitreo::graphics::MetalDevice::instance().available()) GTEST_SKIP() << "no Metal device";
        ::setenv("VITREO_D3D12", "1", 1);
        if (!d3d12_enabled()) GTEST_SKIP() << "the D3D12 gate is off";
    }
};

/// The frame on the main thread alone (@p threads 0), or recorded on
/// @p threads workers (FrameBench::frames_threaded).
void run_frame_bench(u32 threads) {
    const char* frames_env = std::getenv("VITREO_D3D12_FRAME_BENCH");
    const u32 frames = frames_env != nullptr ? static_cast<u32>(std::atoi(frames_env)) : 0u;
    Shape shape;
    if (frames == 0) {
        // Smoke: a few draws of each kind, two frames.
        shape.width = 256;
        shape.height = 144;
        shape.prepass_draws = 16;
        shape.base_draws = 16;
        shape.cascade_draws = 4;
        shape.vs_layer_draws = 2;
        shape.gs_layer_draws = 2;
        shape.lights = 2;
        shape.post_dispatches = 2;
        shape.ui_draws = 4;
        shape.materials = 8;
        shape.extra_buffers = 16;
    }
    // VITREO_D3D12_FRAME_BENCH_SUBSET=geometry: the prepass and base pass
    // alone, the passes test_d3d11_frame_bench.cpp records through D3D11.
    // Fewer materials: consecutive draws name more of the same views, as an
    // engine that sorts its draws by material sees.
    if (const char* materials = std::getenv("VITREO_D3D12_FRAME_BENCH_MATERIALS");
        materials != nullptr && std::atoi(materials) > 0) {
        shape.materials = static_cast<u32>(std::atoi(materials));
    }
    if (const char* subset = std::getenv("VITREO_D3D12_FRAME_BENCH_SUBSET");
        subset != nullptr && std::strcmp(subset, "geometry") == 0) {
        shape.cascade_draws = shape.vs_layer_draws = shape.gs_layer_draws = 0;
        shape.lights = shape.post_dispatches = shape.ui_draws = 0;
        if (const char* draws = std::getenv("VITREO_D3D12_FRAME_BENCH_GEOMETRY_DRAWS")) {
            char* end = nullptr;
            const unsigned long count = std::strtoul(draws, &end, 10);
            ASSERT_TRUE(end != draws && *end == '\0' && count >= 4 &&
                        count <= 1500 && count % 4 == 0);
            shape.prepass_draws = shape.base_draws = static_cast<u32>(count);
        }
    }
    // VITREO_D3D12_FRAME_BENCH_PROFILE=0: the profile off, to measure its cost
    // (the independent wall and optional Reset timers still run).
    const char* profile_env = std::getenv("VITREO_D3D12_FRAME_BENCH_PROFILE");
    if (const char* reset = std::getenv("VITREO_D3D12_FRAME_BENCH_MEASURE_RESET");
        reset != nullptr && reset[0] != '\0' && reset[0] != '0') {
        ASSERT_NE(threads, 0u);
        shape.measure_list_reset = true;
    }
    if (const char* query_env = std::getenv("VITREO_D3D12_FRAME_BENCH_TIMESTAMPS")) {
        char* end = nullptr;
        const unsigned long queries = std::strtoul(query_env, &end, 10);
        ASSERT_TRUE(end != query_env && *end == '\0' && queries <= 1024);
        ASSERT_EQ(threads, 0u) << "timestamp-cost probe uses the serial frame";
        shape.timestamps_per_frame = static_cast<u32>(queries);
    }
    if (const char* each = std::getenv("VITREO_D3D12_FRAME_BENCH_RESOLVE_EACH_TIMESTAMP")) {
        shape.resolve_each_timestamp = each[0] != '\0' && each[0] != '0';
        ASSERT_EQ(threads, 0u);
    }
    const bool profiled = frames == 0 || profile_env == nullptr || profile_env[0] != '0';
    fp::set_enabled_for_testing(profiled);
    auto bench = std::make_unique<FrameBench>(shape);
    bench->build();
    if (::testing::Test::HasFatalFailure()) return;
    const u32 warm = frames == 0 ? 1u : 30u;
    const u32 measured = frames == 0 ? 1u : frames;
    u64 n = 0;
    const auto run = [&](u32 count) {
        if (threads == 0) {
            for (u32 i = 0; i < count; ++i) bench->frame(++n);
        } else {
            bench->frames_threaded(n + 1, n + count);
            n += count;
        }
        bench->wait(n);
    };
    if (threads != 0) bench->start_workers(threads);
    run(warm);
    const u64 warm_reset_ns = bench->list_reset_ns();
    (void)fp::take();
    char reasons[4096];
    fp::format_reasons(reasons, sizeof(reasons));
    ::vitreo::graphics::reset_gpu_busy_for_testing();
    const u64 start = fp::now_ns();
    const double gpu_start = ::vitreo::graphics::gpu_busy_clock_s();
    run(measured);
    const u64 wall = fp::now_ns() - start;
    if (shape.measure_list_reset) {
        const double frames_measured = static_cast<double>(measured);
        const double reset_ms = static_cast<double>(bench->list_reset_ns() - warm_reset_ns) / 1e6;
        std::printf("[d3d12-frame-reset] frames=%u threads=%u prepass-draws=%u base-draws=%u "
                    "commands=%zu reset=%.3fms/frame wall=%.3fms/frame\n",
                    measured, threads, shape.prepass_draws, shape.base_draws,
                    bench->frame_command_count(n), reset_ms / frames_measured,
                    static_cast<double>(wall) / 1e6 / frames_measured);
    }
    const double gpu_end = ::vitreo::graphics::gpu_busy_clock_s();
    const fp::Snapshot snap = fp::take();
    fp::format_reasons(reasons, sizeof(reasons));
    const ::vitreo::graphics::RecentGpuBusy busy = ::vitreo::graphics::recent_gpu_busy(gpu_end);
    (void)gpu_start;
    const double per = static_cast<double>(measured);
    const auto ms = [&](fp::Time t) {
        return static_cast<double>(snap.times[static_cast<usize>(t)]) / 1e6 / per;
    };
    const auto count = [&](fp::Counter c) {
        return static_cast<double>(snap.counters[static_cast<usize>(c)]) / per;
    };
    // The GPU's busy time over the last second, scaled to a frame.
    const double window_s = std::min(1.0, static_cast<double>(wall) / 1e9);
    const double frames_in_window = window_s * per / (static_cast<double>(wall) / 1e9);
    const double gpu_ms = frames_in_window > 0 ? busy.busy_ms / frames_in_window : 0.0;
    std::printf(
        "[d3d12-frame-bench] frames=%u threads=%u timestamps=%u resolve-each=%u wall=%.2fms/frame record=%.2f "
        "execute=%.2f (replay=%.2f flush=%.2f; replay wait=%.2f windows=%.2f submit=%.2f "
        "serial=%.2f) encode=%.2f cpu-wait=%.2f "
        "lock{wait=%.2f contended=%.0f} gpu=%.2f "
        "variants=%.1f/%.2fms draws=%.0f disp=%.0f encoded=%.0f render-enc=%.1f "
        "compute-enc=%.1f blit-enc=%.1f begun=%.1f merged=%.1f residency=%.0f "
        "window-resolves=%.0f cbv-size-scans=%.0f cbv-payload-hits=%.0f upload=%.1fKB\n  %s\n",
        measured, threads, shape.timestamps_per_frame, unsigned(shape.resolve_each_timestamp), static_cast<double>(wall) / 1e6 / per, ms(fp::Time::ApiRecord),
        ms(fp::Time::ApiExecute), ms(fp::Time::Replay), ms(fp::Time::BackendFlush),
        ms(fp::Time::ReplayWait), ms(fp::Time::ReplayWindows), ms(fp::Time::ReplaySubmit),
        ms(fp::Time::ReplaySerial),
        ms(fp::Time::Encode), ms(fp::Time::CpuWait), ms(fp::Time::LockWait),
        count(fp::Counter::LockContended), gpu_ms,
        count(fp::Counter::VariantCompiles), ms(fp::Time::VariantCompile),
        count(fp::Counter::Draws), count(fp::Counter::Dispatches),
        count(fp::Counter::EncodedDraws), count(fp::Counter::RenderEncoders),
        count(fp::Counter::ComputeEncoders), count(fp::Counter::BlitEncoders),
        count(fp::Counter::PassesBegun), count(fp::Counter::PassesMerged),
        count(fp::Counter::ResidencyDecls), count(fp::Counter::WindowResolves),
        count(fp::Counter::RootCbvSizeScans),
        count(fp::Counter::CbvPayloadUploadHits),
        static_cast<double>(snap.counters[static_cast<usize>(fp::Counter::UploadBytes)]) /
            1024.0 / per,
        reasons);
    const u32 expected_draws = shape.prepass_draws + shape.base_draws / 4 * 4 +
                               shape.cascade_draws * 4 + shape.vs_layer_draws +
                               shape.gs_layer_draws + shape.lights + shape.ui_draws;
    if (profiled) {
    EXPECT_EQ(snap.counters[static_cast<usize>(fp::Counter::Draws)],
              static_cast<u64>(expected_draws) * measured);
    EXPECT_EQ(snap.counters[static_cast<usize>(fp::Counter::Dispatches)],
              static_cast<u64>(shape.post_dispatches) * measured);
    // Every draw reached the Metal worker.
    EXPECT_GE(snap.counters[static_cast<usize>(fp::Counter::EncodedDraws)],
              static_cast<u64>(expected_draws) * measured);
    }
    // The scene colour reached the readback: its clear (0.25) plus the lights.
    EXPECT_NE(bench->probe_pixel(), 0u);
    bench->check_timestamps(n);
    fp::set_enabled_for_testing(false);
}

TEST_F(D3D12FrameBench, DeferredFrame) { run_frame_bench(0); }

/// The frame recorded on VITREO_D3D12_FRAME_BENCH_THREADS workers (default
/// 4); its record calls, descriptor copies and replay overlap.
TEST_F(D3D12FrameBench, DeferredFrameThreaded) {
    const char* env = std::getenv("VITREO_D3D12_FRAME_BENCH_THREADS");
    const u32 threads = env != nullptr ? static_cast<u32>(std::atoi(env)) : 4u;
    run_frame_bench(std::clamp(threads, 1u, kMaxThreads));
}

/// Learn: command lists record concurrently, any thread submits to any
/// queue, device creation and descriptor writes are free-threaded. Four
/// threads record the frame's lists, the main thread executes them as they
/// close, and a fifth creates and releases pipelines, buffers and views and
/// writes spare descriptors of the heap the frames draw from -- all at
/// once. The frame still renders, every draw is replayed, and no exclusive
/// lock request is made under a shared hold. The ThreadSanitizer build
/// (VITREO_TSAN) runs this test for data races.
TEST_F(D3D12FrameBench, RecordExecuteAndCreateConcurrently) {
    Shape shape;
    shape.width = 256;
    shape.height = 144;
    shape.prepass_draws = 24;
    shape.base_draws = 24;
    shape.cascade_draws = 4;
    shape.vs_layer_draws = 2;
    shape.gs_layer_draws = 2;
    shape.lights = 2;
    shape.post_dispatches = 2;
    shape.ui_draws = 6;
    shape.materials = 8;
    shape.extra_buffers = 16;
    fp::set_enabled_for_testing(true);
    auto bench = std::make_unique<FrameBench>(shape);
    bench->build();
    if (HasFatalFailure()) return;
    bench->start_workers(4);
    (void)fp::take();
    constexpr u64 kFrames = 12;
    std::atomic<bool> frames_done{false};
    std::thread creator([&] {
        // At least three rounds, overlapping the frames as long as they run.
        for (u32 round = 0; round < 3 || (!frames_done.load() && round < 32); ++round) {
            bench->churn(kMaxThreads - 1, round);
        }
    });
    bench->frames_threaded(1, kFrames);
    bench->wait(kFrames);
    frames_done = true;
    creator.join();
    const fp::Snapshot snap = fp::take();
    const u64 expected_draws = shape.prepass_draws + shape.base_draws / 4 * 4 +
                               shape.cascade_draws * 4 + shape.vs_layer_draws +
                               shape.gs_layer_draws + shape.lights + shape.ui_draws;
    EXPECT_EQ(snap.counters[static_cast<usize>(fp::Counter::Draws)], expected_draws * kFrames);
    EXPECT_EQ(bench->manager().frontend().m_lock.upgrades(), 0u);
    EXPECT_NE(bench->probe_pixel(), 0u);
    fp::set_enabled_for_testing(false);
}


// ---- UnrealFrame: the D3D12 replay calibration bench -------------------------
//
// A frame of a game engine's SM5 D3D12 renderer as its replay sees it: 2,260
// draws (700 prepass, 1,100 base pass, 400 shadow, 60 misc), a pipeline change
// about every four draws, shader model 5.0 shaders (DXBC 5.0, the engine's SM5
// feature level: no register spaces, no arrays), a root signature 1.0 with one
// descriptor table, root CBVs and a sampler table per stage, and per draw what
// the engine's descriptor cache does: one CopyDescriptors of scattered
// single-descriptor source ranges into the online ring per stage, a "loose"
// root CBV from the upload ring, the vertex and index buffers.
//
// Every draw covers a tile of its own and writes a closed-form value of its
// own descriptors and root CBVs (UeBench::expected): the smoke mode checks
// every tile exactly. The shaders are hand-assembled SM 5.0 tokens
// (d3d12_sm5_tokens.hpp) with fxc's signatures from d3d12_frame_bench_shaders.h.
//
// SHADERS=sm51h (UnrealFrameSm51, UnrealFrameThreadedSm51): the same programs
// and root signature in shader model 5.1, every register its own one-element
// range in space 0. A 5.1 operand names a range and an element, so each t#
// and u# a table supplies reads the heap in place (a heap window) and only
// the sampler tables and root CBVs are bound per slot.
//
// Calibrated against the [d3d12-profile] log and a replay-thread sample of an
// open-world game: beside the per-stage shape above, the frame's working set
// (1,500 meshes, 400 materials, 4,096 textures), 64 lists in 13
// ExecuteCommandLists calls (the game: 68 and 13), 90 dispatches (the game:
// 75-100) and 28 64-KiB UAV clears (the game's clear share, 8.8% of replay).
// The game's root-CBV size scans (cbv-size, about 10,100 a frame) confirm the
// 3 VS + 4 PS root CBVs of UeShape.
//
// Switches (VITREO_D3D12_UE_BENCH_<name>): DRAWS (total, in the frame's
// proportions), SHADERS (sm50 or sm51h; UnrealFrame and UnrealFrameThreaded
// only), ROOTSIG (1.0 or 1.1), COPY
// (scattered or simple), MATERIAL_RUN, LISTS, EXECS, THREADS, STATIC, CHURN,
// and the shape: MESHES, MATERIALS, TEXTURES, EXTRA, PSOS, PS_SRVS,
// PS_SAMPLERS, PS_CBVS, VS_CBVS, VS_TYPED, VS_STRUCTURED, VS_RAW, DISPATCHES,
// CLEARS, CLEAR_WORDS, QUERY_LISTS.

/// One pass of the frame, in submission order.
enum class UePass : u8 { Prepass, Base, Shadow, Misc };
constexpr u32 kUePasses = 4;

struct UeShape {
    u32 counts[kUePasses]{700, 1100, 400, 60};
    u32 pso_run{4};        ///< draws between pipeline changes
    u32 material_run{2};   ///< draws sharing a material (b2, sampler table)
    u32 lists{64};         ///< command lists the frame is recorded into
    u32 execs{13};         ///< ExecuteCommandLists calls they are submitted in
    u32 materials{400};
    u32 textures{4096};    ///< 1x1 textures, each with its own offline SRV
    u32 meshes{1500};      ///< vertex/index buffer views and VS buffer views
    u32 extra_buffers{8000};
    u32 dispatches{90};    ///< compute dispatches (HZB, culling, post)
    u32 clears{28};        ///< ClearUnorderedAccessViewUint on buffers
    u32 clear_words{16384};  ///< words each clear covers (64 KiB: grids, counters)
    u32 width{1600};
    u32 height{900};
    u32 shadow_size{1024};
    u32 root_version{ROOT_SIGNATURE_VERSION_1_0};
    bool scattered{true};      ///< CopyDescriptors of single ranges, else Simple
    bool static_tables{false}; ///< tables built once; draws only set handles
    u32 churn{0};              ///< create/release rounds per frame
    u32 cpu_signals{0};        ///< ID3D12Fence::Signal calls per frame (a submit thread makes one)
    u32 query_lists{0};        ///< last lists of the frame with an occlusion query around each draw
    bool churn_heaps{false};   ///< churn rounds also place buffers in a heap and drop a descriptor heap
    bool sm51{false};          ///< shader model 5.1 (SHADERS=sm51h), else 5.0
    u32 variants[kUePasses]{4, 24, 4, 2};  ///< pipelines of each pass
    // The declared shapes.
    u32 vs_typed{5};       ///< Buffer<float4> t#
    u32 vs_structured{2};  ///< StructuredBuffer t#
    u32 vs_raw{1};         ///< ByteAddressBuffer t#
    u32 vs_cbvs{3};        ///< root CBVs b0..
    u32 ps_srvs{16};       ///< Texture2D t#
    u32 ps_samplers{8};
    u32 ps_cbvs{4};
    [[nodiscard]] u32 draws() const { return counts[0] + counts[1] + counts[2] + counts[3]; }
    [[nodiscard]] u32 vs_views() const { return vs_typed + vs_structured + vs_raw; }
};

constexpr u32 kUeTile = 16;
constexpr u32 kUeSamplerTables = 32;
constexpr u32 kUeFramesInFlight = 3;
constexpr u32 kUeMaxLists = 64;
constexpr u32 kUeRing = 450000;
constexpr u32 kUeSpare = 64;
constexpr u64 kUeUploadPerFrame = 4u << 20;

/// Per-pass constants (b0 view, b3 pass), per-draw (b1) and per-material (b2)
/// values: small integers, so every sum the shaders form is exact in float.
[[nodiscard]] constexpr u32 ue_view_value(u32 pass) { return 1 + pass; }
[[nodiscard]] constexpr u32 ue_pass_value(u32 pass) { return 1 + 2 * pass; }
[[nodiscard]] constexpr u32 ue_primitive_value(u32 draw) { return draw % 64 + 1; }
[[nodiscard]] constexpr u32 ue_material_value(u32 material) { return material % 32 + 1; }
/// The value of root CBV b@p c's first float for a draw.
[[nodiscard]] constexpr u32 ue_cb_value(u32 c, u32 pass, u32 draw, u32 material) {
    return c == 0 ? ue_view_value(pass)
         : c == 1 ? ue_primitive_value(draw)
         : c == 2 ? ue_material_value(material)
                  : ue_pass_value(pass);
}
/// Texture k's texel: (value, 0, 0, 1), an integer exact in half float.
[[nodiscard]] constexpr u32 ue_texel_value(u32 k) { return k % 997 + 1; }
/// The texture behind PS slot @p i of material @p m.
[[nodiscard]] constexpr u32 ue_ps_texture(u32 m, u32 i, u32 textures) {
    return (m * 37 + i * 61) % textures;
}
/// Element 0 of VS view @p j of mesh @p k.
[[nodiscard]] constexpr u32 ue_vs_value(const UeShape& s, u32 k, u32 j) {
    if (j < s.vs_typed) return (k * 5 + j) % 251 + 1;
    if (j < s.vs_typed + s.vs_structured) return 100 + (j - s.vs_typed);
    return 200 + (j - s.vs_typed - s.vs_structured);
}

[[nodiscard]] u16 ue_half(u32 integer) {
    // An integer 1..2048 is exact in half: 2^e * (1 + m / 1024).
    u32 e = 0;
    while ((integer >> (e + 1)) != 0) ++e;
    const u32 mantissa = ((integer - (1u << e)) << 10) >> e;
    return static_cast<u16>(((e + 15) << 10) | mantissa);
}

/// The vertex shader: loads element 0 of every t# (typed, structured, raw),
/// sums them weighted by register, sums the root CBVs' first floats weighted
/// by register, places the unit quad by cb1[1], and writes the depth or the
/// sums for the pixel shader. @p variant only changes the load order and a
/// dead move (distinct bytecode, the same result).
[[nodiscard]] std::vector<u8> ue_vertex_shader(const UeShape& s, u32 variant) {
    using namespace sm5;
    Program p(s.sm51 ? kVs51 : kVs50);
    const auto view = [&](u32 reg, u32 swz) {
        return s.sm51 ? src51(kResource, reg, reg, swz) : src(kResource, reg, swz);
    };
    const auto cbx = [&](u32 reg, u32 index, u32 component) {
        return s.sm51 ? cbc51(reg, reg, index, component) : cbc(reg, index, component);
    };
    const auto cbv = [&](u32 reg, u32 index, u32 swz) {
        return s.sm51 ? cb51(reg, reg, index, swz) : cb(reg, index, swz);
    };
    p.global_flags_refactoring_allowed();
    for (u32 c = 0; c < s.vs_cbvs; ++c) p.dcl_constant_buffer(c, c == 1 ? 3u : 1u);
    u32 t = 0;
    for (u32 k = 0; k < s.vs_typed; ++k) p.dcl_typed_buffer(t++);
    for (u32 k = 0; k < s.vs_structured; ++k) p.dcl_structured(t++, 16);
    for (u32 k = 0; k < s.vs_raw; ++k) p.dcl_raw(t++);
    p.dcl_input(0, 0x7);
    p.dcl_input(1, 0x7);
    p.dcl_input(2, 0x3);
    p.dcl_input(3, 0xF);
    p.dcl_output_position(0);
    p.dcl_output(1, 0x3);
    p.dcl_output(2, 0x7);
    p.dcl_output(3, 0xF);
    p.dcl_temps(3);
    p.op(kMov, {dst(kTemp, 2, 0x8), imm(static_cast<float>(variant))});
    p.op(kMov, {dst(kTemp, 0, 0x1), imm(0.0f)});
    const u32 views = s.vs_views();
    for (u32 n = 0; n < views; ++n) {
        const u32 j = (n + variant) % views;
        if (j < s.vs_typed) {
            p.op(kLd, {dst(kTemp, 1, 0xF), imm4(0, 0, 0, 0), view(j, kXyzw)});
        } else if (j < s.vs_typed + s.vs_structured) {
            p.op(kLdStructured, {dst(kTemp, 1, 0x1), immu(0), immu(0), view(j, kXxxx)});
        } else {
            p.op(kLdRaw, {dst(kTemp, 1, 0x1), immu(0), view(j, kXxxx)});
        }
        p.op(kMad, {dst(kTemp, 0, 0x1), sel(kTemp, 1, 0), imm(static_cast<float>(j + 1)),
                    sel(kTemp, 0, 0)});
    }
    p.op(kMov, {dst(kTemp, 0, 0x2), cbx(0, 0, 0)});
    for (u32 c = 1; c < s.vs_cbvs; ++c) {
        p.op(kMad, {dst(kTemp, 0, 0x2), cbx(c, 0, 0), imm(static_cast<float>(1u << c)),
                    sel(kTemp, 0, 1)});
    }
    // o0.xy = v0.xy * cb1[1].xy + cb1[1].zw; o0.z = r0.x * cb1[2].x +
    // r0.y * cb1[2].y + cb1[2].z; o0.w = 1.
    p.op(kMad, {dst(kOutput, 0, 0x3), src(kInput, 0, swizzle(0, 1, 0, 0)),
                cbv(1, 1, swizzle(0, 1, 0, 0)), cbv(1, 1, swizzle(2, 3, 2, 2))});
    p.op(kMul, {dst(kTemp, 2, 0x1), sel(kTemp, 0, 0), cbx(1, 2, 0)});
    p.op(kMad, {dst(kTemp, 2, 0x1), sel(kTemp, 0, 1), cbx(1, 2, 1), sel(kTemp, 2, 0)});
    p.op(kAdd, {dst(kOutput, 0, 0x4), sel(kTemp, 2, 0), cbx(1, 2, 2)});
    p.op(kMov, {dst(kOutput, 0, 0x8), imm(1.0f)});
    p.op(kMov, {dst(kOutput, 1, 0x3), imm4(fbits(0.5f), fbits(0.5f), 0, 0)});
    p.op(kMov, {dst(kOutput, 2, 0x7), src(kInput, 1, kXyzw)});
    p.op(kMov, {dst(kOutput, 3, 0x3), src(kTemp, 0, swizzle(0, 1, 0, 0))});
    p.op(kMov, {dst(kOutput, 3, 0x4), cbx(1, 0, 1)});
    p.op(kMov, {dst(kOutput, 3, 0x8), sel(kInput, 3, 3)});
    p.ret();
    return shader(g_bench_vs_base, sizeof(g_bench_vs_base), g_bench_vs_base,
                  sizeof(g_bench_vs_base), p.finish());
}

/// The pixel shader: samples every t# at the texel centre (each through
/// s[(i + variant) % samplers]; a 1x1 texture reads its texel whatever the
/// sampler), sums them weighted by register, sums the root CBVs' first floats
/// weighted by register, and writes (texture sum, CB sum + 1024 x the VS's CB
/// sum, the VS's buffer sum, the draw id) to each of @p outputs targets.
[[nodiscard]] std::vector<u8> ue_pixel_shader(const UeShape& s, u32 outputs, u32 variant) {
    using namespace sm5;
    Program p(s.sm51 ? kPs51 : kPs50);
    const auto cbx = [&](u32 reg, u32 index, u32 component) {
        return s.sm51 ? cbc51(reg, reg, index, component) : cbc(reg, index, component);
    };
    p.global_flags_refactoring_allowed();
    for (u32 c = 0; c < s.ps_cbvs; ++c) p.dcl_constant_buffer(c, 1);
    for (u32 k = 0; k < s.ps_samplers; ++k) p.dcl_sampler(k);
    for (u32 i = 0; i < s.ps_srvs; ++i) p.dcl_texture2d(i);
    p.dcl_input_ps(1, 0x3, kInterpolationConstant);
    p.dcl_input_ps(3, 0xF, kInterpolationConstant);
    for (u32 o = 0; o < outputs; ++o) p.dcl_output(o, 0xF);
    p.dcl_temps(2);
    p.op(kMov, {dst(kTemp, 1, 0x8), imm(static_cast<float>(variant))});
    p.op(kMov, {dst(kTemp, 0, 0x1), imm(0.0f)});
    for (u32 i = 0; i < s.ps_srvs; ++i) {
        if (s.ps_samplers != 0) {
            p.sample(dst(kTemp, 1, 0xF), src(kInput, 1, swizzle(0, 1, 0, 0)), i,
                     (i + variant) % s.ps_samplers);
        } else {
            p.op(kLd, {dst(kTemp, 1, 0xF), imm4(0, 0, 0, 0),
                       s.sm51 ? src51(kResource, i, i, kXyzw) : src(kResource, i, kXyzw)});
        }
        p.op(kMad, {dst(kTemp, 0, 0x1), sel(kTemp, 1, 0), imm(static_cast<float>(i + 1)),
                    sel(kTemp, 0, 0)});
    }
    p.op(kMov, {dst(kTemp, 0, 0x2), cbx(0, 0, 0)});
    for (u32 c = 1; c < s.ps_cbvs; ++c) {
        p.op(kMad, {dst(kTemp, 0, 0x2), cbx(c, 0, 0), imm(static_cast<float>(1u << c)),
                    sel(kTemp, 0, 1)});
    }
    p.op(kMad, {dst(kTemp, 0, 0x2), sel(kInput, 3, 1), imm(1024.0f), sel(kTemp, 0, 1)});
    p.op(kMov, {dst(kTemp, 0, 0x4), sel(kInput, 3, 0)});
    p.op(kMov, {dst(kTemp, 0, 0x8), sel(kInput, 3, 2)});
    for (u32 o = 0; o < outputs; ++o) {
        p.op(kMov, {dst(kOutput, o, 0xF), src(kTemp, 0, kXyzw)});
    }
    p.ret();
    return outputs == 1
        ? shader(g_bench_ps_base, sizeof(g_bench_ps_base), g_bench_ps_light,
                 sizeof(g_bench_ps_light), p.finish())
        : shader(g_bench_ps_base, sizeof(g_bench_ps_base), g_bench_ps_base,
                 sizeof(g_bench_ps_base), p.finish());
}

/// One draw of the frame and what it reads.
struct UeDraw {
    UePass pass{UePass::Prepass};
    u32 index{0};     ///< within its pass: its tile
    u32 global{0};    ///< within the frame
    u32 mesh{0};
    u32 material{0};
    u32 variant{0};   ///< pipeline of its pass
};

/// One command group of the frame: a draw, a UAV clear or a dispatch.
enum class UeItem : u8 { Draw, Clear, Dispatch };
struct UeStep {
    UeItem kind{UeItem::Draw};
    u32 index{0};  ///< into draws, or the clear / dispatch number
};

/// The compute shader of the frame's dispatches (cs_5_0, or cs_5_1 at
/// @p sm51): u0 at byte cb0[0].y = (t0's word 0) + cb0[0].x.
[[nodiscard]] std::vector<u8> ue_compute_shader(bool sm51) {
    using namespace sm5;
    Program p(sm51 ? kCs51 : kCs50);
    p.global_flags_refactoring_allowed();
    p.dcl_constant_buffer(0, 1);
    p.dcl_raw(0);
    p.dcl_uav_raw(0);
    p.dcl_temps(1);
    p.raw({opcode(155, 4), 1u, 1u, 1u});       // dcl_thread_group 1, 1, 1
    p.op(kLdRaw, {dst(kTemp, 0, 0x1), immu(0),
                  sm51 ? src51(kResource, 0, 0, kXxxx) : src(kResource, 0, kXxxx)});
    const auto cbx = [&](u32 component) {
        return sm51 ? cbc51(0, 0, 0, component) : cbc(0, 0, component);
    };
    p.op(30 /* iadd */, {dst(kTemp, 0, 0x1), sel(kTemp, 0, 0), cbx(0)});
    // store_raw u0.x, cb0[0].y, r0.x
    const Operand u0 = sm51 ? Operand{{0x0021E012u, 0u, 0u}} : Operand{{0x0011E012u, 0u}};
    p.op(166, {u0, cbx(1), sel(kTemp, 0, 0)});
    p.ret();
    return shader(g_bench_cs_post, sizeof(g_bench_cs_post), g_bench_cs_post,
                  sizeof(g_bench_cs_post), p.finish());
}
/// Dispatch @p d's word: its source view's word plus d + 1.
[[nodiscard]] constexpr u32 ue_dispatch_value(u32 d) { return 7000 + d % 16 + d + 1; }

class UeBench {
public:
    explicit UeBench(const UeShape& shape) : s(shape) {}
    ~UeBench() { stop_threads(); }
    UeBench(const UeBench&) = delete;
    UeBench& operator=(const UeBench&) = delete;

    void build() {
        dev = g.made(g.call("D3D12CreateDevice", {0, D3D_FEATURE_LEVEL_11_0,
                                                  g.iid(IID_ID3D12DEVICE), g.ctx().out}));
        ASSERT_NE(dev, 0u);
        inc = static_cast<u32>(g.com(dev, DeviceSlot::GetDescriptorHandleIncrementSize,
                                     D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV));
        sampler_inc = static_cast<u32>(g.com(dev, DeviceSlot::GetDescriptorHandleIncrementSize,
                                             D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER));
        rtv_inc = static_cast<u32>(g.com(dev, DeviceSlot::GetDescriptorHandleIncrementSize,
                                         D3D12_DESCRIPTOR_HEAP_TYPE_RTV));
        dsv_inc = static_cast<u32>(g.com(dev, DeviceSlot::GetDescriptorHandleIncrementSize,
                                         D3D12_DESCRIPTOR_HEAP_TYPE_DSV));
        direct = queue();
        frame_fence = fence();
        probe_fence = fence();
        cpu_fence = fence();
        plan_draws();
        if (::testing::Test::HasFatalFailure()) return;
        make_root();
        make_pipelines();
        if (::testing::Test::HasFatalFailure()) return;
        make_resources();
        if (::testing::Test::HasFatalFailure()) return;
        make_descriptors();
        if (s.query_lists != 0) {
            const u32 slots = static_cast<u32>(draws.size()) * kUeFramesInFlight;
            const auto& q = layout::D3D12_QUERY_HEAP_DESC[1];
            g.zero(g.ctx().desc, q.size);
            g.w32(g.ctx().desc + q.Type, D3D12_QUERY_HEAP_TYPE_OCCLUSION);
            g.w32(g.ctx().desc + q.Count, slots);
            queries = g.made(g.com(dev, DeviceSlot::CreateQueryHeap, g.ctx().desc,
                                   g.iid(IID_ID3D12QUERYHEAP), g.ctx().out));
            ASSERT_NE(queries, 0u);
            query_readback = buffer(u64{slots} * 8u, D3D12_HEAP_TYPE_READBACK,
                                    D3D12_RESOURCE_STATE_COPY_DEST);
        }
        for (u32 f = 0; f < kUeFramesInFlight; ++f) {
            for (u32 l = 0; l < s.lists; ++l) {
                allocators[f][l] = allocator();
                lists[f][l] = command_list(allocators[f][l]);
                ASSERT_EQ(g.com(lists[f][l], GraphicsCommandListSlot::Close), S_OK);
            }
        }
    }

    /// Record and submit frame @p n (1-based) on this thread, then any churn.
    void frame(u64 n) {
        if (n > kUeFramesInFlight) wait(n - kUeFramesInFlight);
        for (u32 l = 0; l < s.lists; ++l) record_list(n, l);
        GuestAddr* frame_lists = lists[n % kUeFramesInFlight];
        // The lists in s.execs ExecuteCommandLists calls, in order.
        const u32 execs = std::clamp(s.execs, 1u, s.lists);
        for (u32 e = 0; e < execs; ++e) {
            const u32 first = s.lists * e / execs;
            const u32 last = s.lists * (e + 1) / execs;
            for (u32 l = first; l < last; ++l) {
                g.w64(g.ctx().array + 8 * (l - first), frame_lists[l]);
            }
            (void)g.com(direct, CommandQueueSlot::ExecuteCommandLists, last - first,
                        g.ctx().array);
        }
        (void)g.com(direct, CommandQueueSlot::Signal, frame_fence, n);
        cpu_signal(n);
        for (u32 r = 0; r < s.churn; ++r) churn_round(nullptr);
    }

    /// Frames @p first .. @p last recorded on the workers (one list a task),
    /// each list submitted in order the moment it closes; the churn thread
    /// creates and releases resources beside them.
    void frames_threaded(u64 first, u64 last) {
        const auto allow = [&](u64 m) {
            if (m > kUeFramesInFlight) wait(m - kUeFramesInFlight);
            {
                std::lock_guard<std::mutex> lock(task_mutex);
                for (u32 l = 0; l < s.lists; ++l) tasks.push_back({m, l});
            }
            task_cv.notify_all();
        };
        allow(first);
        for (u64 n = first; n <= last; ++n) {
            if (n < last) allow(n + 1);
            if (s.churn != 0) {
                {
                    std::lock_guard<std::mutex> lock(churn_mutex);
                    churn_budget += s.churn;
                }
                churn_cv.notify_all();
            }
            for (u32 l = 0; l < s.lists; ++l) {
                {
                    std::unique_lock<std::mutex> lock(done_mutex);
                    done_cv.wait(lock, [&] { return closed[n % kUeFramesInFlight][l] == n; });
                }
                g.w64(g.ctx().array, lists[n % kUeFramesInFlight][l]);
                (void)g.com(direct, CommandQueueSlot::ExecuteCommandLists, 1u, g.ctx().array);
            }
            (void)g.com(direct, CommandQueueSlot::Signal, frame_fence, n);
            cpu_signal(n);
        }
    }

    /// The submitting thread's CPU fence Signals of frame @p n, made while
    /// the workers record and the frame's lists replay.
    void cpu_signal(u64 n) {
        for (u32 i = 0; i < s.cpu_signals; ++i) {
            (void)g.com(cpu_fence, FenceSlot::Signal, n * s.cpu_signals + i);
        }
    }

    void start_threads(u32 threads) {
        stop = false;
        for (u32 t = 0; t < threads && t + 1 < kMaxThreads; ++t) {
            workers.emplace_back([this, t] { worker(t); });
        }
        if (s.churn != 0) churner = std::thread([this] { churn_loop(kMaxThreads - 1); });
    }
    void stop_threads() {
        {
            std::lock_guard<std::mutex> lock(task_mutex);
            stop = true;
        }
        task_cv.notify_all();
        {
            std::lock_guard<std::mutex> lock(churn_mutex);
            churn_stop = true;
        }
        churn_cv.notify_all();
        for (auto& w : workers) w.join();
        workers.clear();
        if (churner.joinable()) churner.join();
    }

    void wait(u64 value) {
        ASSERT_EQ(g.com(frame_fence, FenceSlot::SetEventOnCompletion, value, 0u), S_OK);
    }

    /// Average microseconds of a resource creation call on the churn path,
    /// since the last call; 0 without churn.
    double take_create_us() {
        const u64 ns = create_ns.exchange(0);
        const u64 calls = create_calls.exchange(0);
        return calls != 0 ? static_cast<double>(ns) / 1e3 / static_cast<double>(calls) : 0.0;
    }

    /// The samples each occlusion query of frame @p n (complete) counted,
    /// against its draw's whole tile: the number that differ.
    u32 check_queries(u64 n) {
        if (s.query_lists == 0) return 0;
        const u32 first_step =
            static_cast<u32>(u64{steps.size()} * (s.lists - s.query_lists) / s.lists);
        const u64 base = (n % kUeFramesInFlight) * draws.size();
        EXPECT_EQ(g.com(query_readback, ResourceSlot::Map, 0u, 0u, g.ctx().out2), S_OK);
        const GuestAddr data = g.r64(g.ctx().out2);
        u32 bad = 0;
        u32 checked = 0;
        for (usize i = first_step; i < steps.size(); ++i) {
            if (steps[i].kind != UeItem::Draw) continue;
            ++checked;
            const u64 got = g.r64(data + (base + steps[i].index) * 8u);
            if (got == u64{kUeTile} * kUeTile) continue;
            if (bad++ < 8) ADD_FAILURE() << "query of draw " << steps[i].index << ": " << got;
        }
        (void)g.com(query_readback, ResourceSlot::Unmap, 0u, 0u);
        EXPECT_NE(checked, 0u);
        return bad;
    }

    /// Read every target back and compare each draw's tile with
    /// expected(): the number of tiles that differ (the first few printed).
    u32 check_tiles() {
        const GuestAddr list = command_list(allocators[0][0]);
        struct Target {
            GuestAddr resource;
            u32 format;
            u32 width, height, bytes;
            u32 state;
            GuestAddr readback{0};
            u32 pitch{0};
        };
        Target targets[kUePasses] = {
            {depth, DXGI_FORMAT_R32_TYPELESS, s.width, s.height, 4,
             D3D12_RESOURCE_STATE_DEPTH_WRITE},
            {gbuffer[0], DXGI_FORMAT_R32G32B32A32_FLOAT, s.width, s.height, 16,
             D3D12_RESOURCE_STATE_RENDER_TARGET},
            {shadow, DXGI_FORMAT_R32_TYPELESS, s.shadow_size, s.shadow_size, 4,
             D3D12_RESOURCE_STATE_DEPTH_WRITE},
            {scene, DXGI_FORMAT_R32G32B32A32_FLOAT, s.width, s.height, 16,
             D3D12_RESOURCE_STATE_RENDER_TARGET},
        };
        for (Target& t : targets) {
            t.pitch = (t.width * t.bytes + 255u) & ~255u;
            t.readback = buffer(u64{t.pitch} * t.height, D3D12_HEAP_TYPE_READBACK,
                                D3D12_RESOURCE_STATE_COPY_DEST);
            transition(list, t.resource, t.state, D3D12_RESOURCE_STATE_COPY_SOURCE);
            const auto& l = layout::D3D12_TEXTURE_COPY_LOCATION[1];
            g.zero(g.ctx().desc, l.size);
            g.zero(g.ctx().desc2, l.size);
            g.w64(g.ctx().desc + l.pResource, t.readback);
            g.w32(g.ctx().desc + l.Type, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT);
            g.w32(g.ctx().desc + l.PlacedFootprint_Footprint_Format, t.format);
            g.w32(g.ctx().desc + l.PlacedFootprint_Footprint_Width, t.width);
            g.w32(g.ctx().desc + l.PlacedFootprint_Footprint_Height, t.height);
            g.w32(g.ctx().desc + l.PlacedFootprint_Footprint_Depth, 1);
            g.w32(g.ctx().desc + l.PlacedFootprint_Footprint_RowPitch, t.pitch);
            g.w64(g.ctx().desc2 + l.pResource, t.resource);
            g.w32(g.ctx().desc2 + l.Type, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX);
            (void)g.com(list, GraphicsCommandListSlot::CopyTextureRegion, g.ctx().desc, 0u, 0u,
                        0u, g.ctx().desc2, 0u);
            transition(list, t.resource, D3D12_RESOURCE_STATE_COPY_SOURCE, t.state);
        }
        // The cleared ranges and the dispatches' words.
        const u64 clear_bytes = u64{std::max(1u, s.clears)} * s.clear_words * 4;
        const u64 cs_bytes = u64{std::max(1u, s.dispatches)} * 4;
        const GuestAddr compute_readback = buffer(clear_bytes + cs_bytes, D3D12_HEAP_TYPE_READBACK,
                                                  D3D12_RESOURCE_STATE_COPY_DEST);
        for (const GuestAddr r : {clear_target, cs_out}) {
            transition(list, r, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                       D3D12_RESOURCE_STATE_COPY_SOURCE);
        }
        (void)g.com(list, GraphicsCommandListSlot::CopyBufferRegion, compute_readback, u64{0},
                    clear_target, u64{0}, clear_bytes);
        (void)g.com(list, GraphicsCommandListSlot::CopyBufferRegion, compute_readback,
                    clear_bytes, cs_out, u64{0}, cs_bytes);
        for (const GuestAddr r : {clear_target, cs_out}) {
            transition(list, r, D3D12_RESOURCE_STATE_COPY_SOURCE,
                       D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        }
        EXPECT_EQ(g.com(list, GraphicsCommandListSlot::Close), S_OK);
        g.w64(g.ctx().array, list);
        (void)g.com(direct, CommandQueueSlot::ExecuteCommandLists, 1u, g.ctx().array);
        ++probe_value;
        (void)g.com(direct, CommandQueueSlot::Signal, probe_fence, probe_value);
        EXPECT_EQ(g.com(probe_fence, FenceSlot::SetEventOnCompletion, probe_value, 0u), S_OK);
        std::vector<u8> data[kUePasses];
        for (u32 p = 0; p < kUePasses; ++p) {
            const Target& t = targets[p];
            data[p].resize(usize{t.pitch} * t.height);
            EXPECT_EQ(g.com(t.readback, ResourceSlot::Map, 0u, 0u, g.ctx().out2), S_OK);
            EXPECT_TRUE(g.memory.read_bytes(g.r64(g.ctx().out2), data[p].data(),
                                            data[p].size()).is_ok());
            (void)g.com(t.readback, ResourceSlot::Unmap, 0u, 0u);
        }
        u32 bad = 0;
        {
            std::vector<u32> words((clear_bytes + cs_bytes) / 4);
            EXPECT_EQ(g.com(compute_readback, ResourceSlot::Map, 0u, 0u, g.ctx().out2), S_OK);
            EXPECT_TRUE(g.memory.read_bytes(g.r64(g.ctx().out2), reinterpret_cast<u8*>(words.data()),
                                            words.size() * 4).is_ok());
            (void)g.com(compute_readback, ResourceSlot::Unmap, 0u, 0u);
            for (u32 k = 0; k < s.clears; ++k) {
                for (u32 w = 0; w < s.clear_words; ++w) {
                    const u32 got = words[usize{k} * s.clear_words + w];
                    if (got != k + 1) {
                        if (bad < 8) {
                            ADD_FAILURE() << "clear " << k << " word " << w << ": got " << got;
                        }
                        ++bad;
                        break;
                    }
                }
            }
            for (u32 d = 0; d < s.dispatches; ++d) {
                const u32 got = words[clear_bytes / 4 + d];
                if (got != ue_dispatch_value(d)) {
                    if (bad < 8) {
                        ADD_FAILURE() << "dispatch " << d << ": got " << got << " want "
                                      << ue_dispatch_value(d);
                    }
                    ++bad;
                }
            }
            (void)g.com(compute_readback, 2 /* Release */);
        }
        for (const UeDraw& d : draws) {
            const u32 p = static_cast<u32>(d.pass);
            const Target& t = targets[p];
            const u32 cols = t.width / kUeTile;
            const u32 x0 = d.index % cols * kUeTile;
            const u32 y0 = d.index / cols * kUeTile;
            const std::array<float, 4> want = expected(d);
            bool ok = true;
            std::array<float, 4> got{};
            for (u32 y = y0 + 1; y + 1 < y0 + kUeTile && ok; ++y) {
                for (u32 x = x0 + 1; x + 1 < x0 + kUeTile && ok; ++x) {
                    const u8* at = data[p].data() + usize{y} * t.pitch + usize{x} * t.bytes;
                    std::memcpy(got.data(), at, t.bytes);
                    ok = std::memcmp(got.data(), want.data(), t.bytes) == 0;
                }
            }
            if (!ok) {
                if (bad < 8) {
                    ADD_FAILURE() << "pass " << p << " draw " << d.global << " tile " << d.index
                                  << " mesh " << d.mesh << " material " << d.material
                                  << ": got (" << got[0] << ", " << got[1] << ", " << got[2]
                                  << ", " << got[3] << ") want (" << want[0] << ", " << want[1]
                                  << ", " << want[2] << ", " << want[3] << ")";
                }
                ++bad;
            }
        }
        for (const Target& t : targets) (void)g.com(t.readback, 2 /* Release */);
        (void)g.com(list, 2 /* Release */);
        return bad;
    }

    [[nodiscard]] const std::vector<UeDraw>& frame_draws() const { return draws; }

    /// The closed form of draw @p d's tile: colour (texture sum, CB sums,
    /// VS buffer sum, draw id) or depth ((VS buffer sum + 2^14 x VS CB sum)
    /// x 2^-24) in component 0.
    [[nodiscard]] std::array<float, 4> expected(const UeDraw& d) const {
        const u32 pass = static_cast<u32>(d.pass);
        u32 vs_views = 0;
        for (u32 j = 0; j < s.vs_views(); ++j) vs_views += (j + 1) * ue_vs_value(s, d.mesh, j);
        u32 vs_cb = 0;
        for (u32 c = 0; c < s.vs_cbvs; ++c) {
            vs_cb += (1u << c) * ue_cb_value(c, pass, d.global, d.material);
        }
        if (d.pass == UePass::Prepass || d.pass == UePass::Shadow) {
            return {static_cast<float>(vs_views + (vs_cb << 14)) * 0x1p-24f, 0, 0, 0};
        }
        u32 textures = 0;
        for (u32 i = 0; i < s.ps_srvs; ++i) {
            textures += (i + 1) * ue_texel_value(ue_ps_texture(d.material, i, s.textures));
        }
        u32 ps_cb = 0;
        for (u32 c = 0; c < s.ps_cbvs; ++c) {
            ps_cb += (1u << c) * ue_cb_value(c, pass, d.global, d.material);
        }
        return {static_cast<float>(textures), static_cast<float>(ps_cb + 1024u * vs_cb),
                static_cast<float>(vs_views), static_cast<float>(d.global + 1)};
    }

    D3D12Manager& manager() { return *g.manager; }

private:
    struct Heap {
        GuestAddr heap{0};
        u64 cpu{0};
        u64 gpu{0};
    };
    struct Task {
        u64 frame{0};
        u32 list{0};
    };

    GuestAddr scr() { return g.ctx().scratch; }

    void plan_draws() {
        // The depth passes pack (VS buffer sum + 2^14 x VS CB sum) into
        // 24 bits: both sums must fit their fields.
        u32 vs_views_max = 0;
        for (u32 j = 0; j < s.vs_views(); ++j) {
            vs_views_max += (j + 1) * (j < s.vs_typed ? 251u : ue_vs_value(s, 0, j));
        }
        u32 vs_cb_max = 0;
        for (u32 c = 0; c < s.vs_cbvs; ++c) {
            vs_cb_max += (1u << c) * (c == 0 ? ue_view_value(3) : c == 1 ? 64u
                                      : c == 2 ? 32u : ue_pass_value(3));
        }
        ASSERT_LT(vs_views_max, 1u << 14) << "too many VS views for the depth closed form";
        ASSERT_LT(vs_cb_max, 1u << 10) << "too many VS CBVs for the depth closed form";
        u32 global = 0;
        // The compute work between the passes: half the clears and a third
        // of the dispatches after the prepass (HZB, light culling), a third
        // after the base pass, the rest after the misc pass (post).
        u32 clear = 0;
        u32 dispatch = 0;
        const auto compute = [&](u32 clears, u32 dispatches) {
            for (u32 k = 0; k < clears; ++k) steps.push_back({UeItem::Clear, clear++});
            for (u32 k = 0; k < dispatches; ++k) steps.push_back({UeItem::Dispatch, dispatch++});
        };
        for (u32 p = 0; p < kUePasses; ++p) {
            const bool depth_only = p == 0 || p == 2;
            const u32 width = p == 2 ? s.shadow_size : s.width;
            const u32 height = p == 2 ? s.shadow_size : s.height;
            ASSERT_LE(s.counts[p], (width / kUeTile) * (height / kUeTile))
                << "pass " << p << " has more draws than tiles";
            (void)depth_only;
            for (u32 i = 0; i < s.counts[p]; ++i) {
                UeDraw d;
                d.pass = static_cast<UePass>(p);
                d.index = i;
                d.global = global++;
                d.mesh = d.global % s.meshes;
                d.material = (i / std::max(1u, s.material_run) + p * 7) % s.materials;
                d.variant = (i / std::max(1u, s.pso_run)) % s.variants[p];
                steps.push_back({UeItem::Draw, static_cast<u32>(draws.size())});
                draws.push_back(d);
            }
            if (p == 0) compute(s.clears / 2, s.dispatches / 3);
            if (p == 1) compute(0, s.dispatches / 3);
            if (p == 3) {
                compute(s.clears - s.clears / 2, s.dispatches - 2 * (s.dispatches / 3));
            }
        }
    }

    GuestAddr queue() {
        const auto& l = layout::D3D12_COMMAND_QUEUE_DESC[1];
        g.zero(g.ctx().desc, l.size);
        g.w32(g.ctx().desc + l.Type, D3D12_COMMAND_LIST_TYPE_DIRECT);
        return g.made(g.com(dev, DeviceSlot::CreateCommandQueue, g.ctx().desc,
                            g.iid(IID_ID3D12COMMANDQUEUE), g.ctx().out));
    }
    GuestAddr fence() {
        return g.made(g.com(dev, DeviceSlot::CreateFence, u64{0}, 0u, g.iid(IID_ID3D12FENCE),
                            g.ctx().out));
    }
    GuestAddr allocator() {
        return g.made(g.com(dev, DeviceSlot::CreateCommandAllocator,
                            D3D12_COMMAND_LIST_TYPE_DIRECT, g.iid(IID_ID3D12COMMANDALLOCATOR),
                            g.ctx().out));
    }
    GuestAddr command_list(GuestAddr alloc) {
        return g.made(g.com(dev, DeviceSlot::CreateCommandList, 0u,
                            D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, 0u,
                            g.iid(IID_ID3D12GRAPHICSCOMMANDLIST), g.ctx().out));
    }
    /// Run @p list (closed) and wait for it.
    void run_and_wait(GuestAddr list) {
        g.w64(g.ctx().array, list);
        (void)g.com(direct, CommandQueueSlot::ExecuteCommandLists, 1u, g.ctx().array);
        ++probe_value;
        (void)g.com(direct, CommandQueueSlot::Signal, probe_fence, probe_value);
        ASSERT_EQ(g.com(probe_fence, FenceSlot::SetEventOnCompletion, probe_value, 0u), S_OK);
    }

    void make_root() {
        const auto table = [](u32 type, u32 count, u32 visibility) {
            RootParameter p;
            p.parameter_type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            p.shader_visibility = visibility;
            RootDescriptorRange r;
            r.range_type = type;
            r.num_descriptors = count;
            p.ranges.push_back(r);
            return p;
        };
        const auto cbv = [](u32 reg, u32 visibility) {
            RootParameter p;
            p.parameter_type = D3D12_ROOT_PARAMETER_TYPE_CBV;
            p.shader_register = reg;
            p.shader_visibility = visibility;
            return p;
        };
        RootSignatureDesc rs;
        rs.flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
        const u32 ps = D3D12_SHADER_VISIBILITY_PIXEL;
        const u32 vs = D3D12_SHADER_VISIBILITY_VERTEX;
        p_ps_srv = static_cast<u32>(rs.parameters.size());
        rs.parameters.push_back(table(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, s.ps_srvs, ps));
        p_ps_cb = static_cast<u32>(rs.parameters.size());
        for (u32 c = 0; c < s.ps_cbvs; ++c) rs.parameters.push_back(cbv(c, ps));
        p_ps_sampler = static_cast<u32>(rs.parameters.size());
        rs.parameters.push_back(
            table(D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, std::max(1u, s.ps_samplers), ps));
        p_vs_srv = static_cast<u32>(rs.parameters.size());
        rs.parameters.push_back(table(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, s.vs_views(), vs));
        p_vs_cb = static_cast<u32>(rs.parameters.size());
        for (u32 c = 0; c < s.vs_cbvs; ++c) rs.parameters.push_back(cbv(c, vs));
        p_vs_sampler = static_cast<u32>(rs.parameters.size());
        rs.parameters.push_back(table(D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, vs));
        p_ps_uav = static_cast<u32>(rs.parameters.size());
        rs.parameters.push_back(table(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, ps));
        std::vector<u8> blob;
        std::string error;
        EXPECT_EQ(serialize_root_signature(rs, s.root_version, blob, error), S_OK) << error;
        (void)g.memory.write_bytes(g.ctx().blob, blob.data(), blob.size());
        root = g.made(g.com(dev, DeviceSlot::CreateRootSignature, 0u, g.ctx().blob, blob.size(),
                            g.iid(IID_ID3D12ROOTSIGNATURE), g.ctx().out));
        // Compute: an SRV table, a UAV table, a root CBV.
        RootSignatureDesc cs;
        cs.parameters = {table(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, D3D12_SHADER_VISIBILITY_ALL),
                         table(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, D3D12_SHADER_VISIBILITY_ALL),
                         cbv(0, D3D12_SHADER_VISIBILITY_ALL)};
        blob.clear();
        EXPECT_EQ(serialize_root_signature(cs, s.root_version, blob, error), S_OK) << error;
        (void)g.memory.write_bytes(g.ctx().blob, blob.data(), blob.size());
        compute_root = g.made(g.com(dev, DeviceSlot::CreateRootSignature, 0u, g.ctx().blob,
                                    blob.size(), g.iid(IID_ID3D12ROOTSIGNATURE), g.ctx().out));
    }

    GuestAddr pipeline(UePass pass, u32 variant) {
        const auto vs = ue_vertex_shader(s, variant);
        const bool color = pass == UePass::Base || pass == UePass::Misc;
        const u32 outputs = pass == UePass::Base ? 4u : 1u;
        const auto ps = color ? ue_pixel_shader(s, outputs, variant) : std::vector<u8>{};
        GuestAddr at = g.ctx().shader;
        const auto put = [&](const std::vector<u8>& bytes) {
            const GuestAddr here = at;
            (void)g.memory.write_bytes(here, bytes.data(), bytes.size());
            at += (bytes.size() + 255) & ~usize{255};
            return here;
        };
        const auto& gl = layout::D3D12_GRAPHICS_PIPELINE_STATE_DESC[1];
        const auto& ie = layout::D3D12_INPUT_ELEMENT_DESC[1];
        const auto& bl = layout::D3D12_RENDER_TARGET_BLEND_DESC[1];
        const GuestAddr d = g.ctx().desc;
        g.zero(d, gl.size);
        g.w64(d + gl.pRootSignature, root);
        g.w64(d + gl.VS_pShaderBytecode, put(vs));
        g.w64(d + gl.VS_BytecodeLength, vs.size());
        if (color) {
            g.w64(d + gl.PS_pShaderBytecode, put(ps));
            g.w64(d + gl.PS_BytecodeLength, ps.size());
        }
        for (u32 t = 0; t < 8; ++t) {
            (void)g.memory.write_u8(d + gl.BlendState_RenderTarget + t * bl.size +
                                        bl.RenderTargetWriteMask,
                                    0xF);
        }
        g.w32(d + gl.SampleMask, 0xFFFFFFFFu);
        g.w32(d + gl.RasterizerState_FillMode, D3D12_FILL_MODE_SOLID);
        // Variants: cull mode and depth clip, neither of which moves a
        // tile's value (the quads face the camera, z is in [0, 1]).
        g.w32(d + gl.RasterizerState_CullMode,
              variant % 2 == 0 ? D3D12_CULL_MODE_BACK : D3D12_CULL_MODE_NONE);
        g.w32(d + gl.RasterizerState_DepthClipEnable, (variant / 2) % 2 == 0 ? 1u : 0u);
        g.w32(d + gl.DepthStencilState_DepthEnable, color ? 0u : 1u);
        g.w32(d + gl.DepthStencilState_DepthWriteMask,
              color ? D3D12_DEPTH_WRITE_MASK_ZERO : D3D12_DEPTH_WRITE_MASK_ALL);
        g.w32(d + gl.DepthStencilState_DepthFunc, D3D12_COMPARISON_FUNC_GREATER_EQUAL);
        static const char* kSemantic = "ATTRIBUTE";
        (void)g.memory.write_bytes(g.ctx().names, reinterpret_cast<const u8*>(kSemantic), 10);
        struct Element {
            u32 index, format, slot, offset;
        };
        const Element elements[] = {
            {0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0},
            {1, DXGI_FORMAT_R32G32B32_FLOAT, 1, 0},
            {2, DXGI_FORMAT_R32G32_FLOAT, 1, 12},
            {3, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 20},
        };
        const GuestAddr layout_at = scr() + 0x800;
        for (u32 e = 0; e < 4; ++e) {
            const GuestAddr el = layout_at + e * ie.size;
            g.zero(el, ie.size);
            g.w64(el + ie.SemanticName, g.ctx().names);
            g.w32(el + ie.SemanticIndex, elements[e].index);
            g.w32(el + ie.Format, elements[e].format);
            g.w32(el + ie.InputSlot, elements[e].slot);
            g.w32(el + ie.AlignedByteOffset, elements[e].offset);
            g.w32(el + ie.InputSlotClass, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA);
        }
        g.w64(d + gl.InputLayout_pInputElementDescs, layout_at);
        g.w32(d + gl.InputLayout_NumElements, 4);
        g.w32(d + gl.PrimitiveTopologyType, D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE);
        g.w32(d + gl.NumRenderTargets, color ? outputs : 0u);
        for (u32 t = 0; color && t < outputs; ++t) g.w32(d + gl.RTVFormats + t * 4, rt_format(pass, t));
        g.w32(d + gl.DSVFormat, DXGI_FORMAT_D32_FLOAT);
        g.w32(d + gl.SampleDesc_Count, 1);
        return g.made(g.com(dev, DeviceSlot::CreateGraphicsPipelineState, d,
                            g.iid(IID_ID3D12PIPELINESTATE), g.ctx().out));
    }
    /// RT0 of the base pass and the misc pass's target hold the checked
    /// floats; the other G-buffer targets have the engine's formats.
    static u32 rt_format(UePass pass, u32 target) {
        if (pass == UePass::Misc || target == 0) return DXGI_FORMAT_R32G32B32A32_FLOAT;
        return target == 1 ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM;
    }

    void make_pipelines() {
        for (u32 p = 0; p < kUePasses; ++p) {
            for (u32 v = 0; v < s.variants[p]; ++v) {
                psos[p].push_back(pipeline(static_cast<UePass>(p), v));
                ASSERT_NE(psos[p].back(), 0u) << "pass " << p << " variant " << v;
            }
        }
        const auto cs = ue_compute_shader(s.sm51);
        const auto& cl = layout::D3D12_COMPUTE_PIPELINE_STATE_DESC[1];
        g.zero(g.ctx().desc, cl.size);
        (void)g.memory.write_bytes(g.ctx().shader, cs.data(), cs.size());
        g.w64(g.ctx().desc + cl.pRootSignature, compute_root);
        g.w64(g.ctx().desc + cl.CS_pShaderBytecode, g.ctx().shader);
        g.w64(g.ctx().desc + cl.CS_BytecodeLength, cs.size());
        cs_pso = g.made(g.com(dev, DeviceSlot::CreateComputePipelineState, g.ctx().desc,
                              g.iid(IID_ID3D12PIPELINESTATE), g.ctx().out));
        ASSERT_NE(cs_pso, 0u);
    }

    GuestAddr texture(u32 width, u32 height, u32 format, u32 flags, u32 state) {
        const auto& hp = layout::D3D12_HEAP_PROPERTIES[1];
        const auto& rd = layout::D3D12_RESOURCE_DESC[1];
        g.zero(g.ctx().desc, hp.size);
        g.zero(g.ctx().desc2, rd.size);
        g.w32(g.ctx().desc + hp.Type, D3D12_HEAP_TYPE_DEFAULT);
        g.w32(g.ctx().desc2 + rd.Dimension, D3D12_RESOURCE_DIMENSION_TEXTURE2D);
        g.w64(g.ctx().desc2 + rd.Width, width);
        g.w32(g.ctx().desc2 + rd.Height, height);
        (void)g.memory.write_u16(g.ctx().desc2 + rd.DepthOrArraySize, 1);
        (void)g.memory.write_u16(g.ctx().desc2 + rd.MipLevels, 1);
        g.w32(g.ctx().desc2 + rd.Format, format);
        g.w32(g.ctx().desc2 + rd.SampleDesc_Count, 1);
        g.w32(g.ctx().desc2 + rd.Layout, D3D12_TEXTURE_LAYOUT_UNKNOWN);
        g.w32(g.ctx().desc2 + rd.Flags, flags);
        return g.made(g.com(dev, DeviceSlot::CreateCommittedResource, g.ctx().desc, 0u,
                            g.ctx().desc2, state, 0u, g.iid(IID_ID3D12RESOURCE), g.ctx().out));
    }
    GuestAddr buffer(u64 bytes, u32 heap_type, u32 state, u32 flags = 0) {
        const auto& hp = layout::D3D12_HEAP_PROPERTIES[1];
        const auto& rd = layout::D3D12_RESOURCE_DESC[1];
        g.zero(g.ctx().desc, hp.size);
        g.zero(g.ctx().desc2, rd.size);
        g.w32(g.ctx().desc + hp.Type, heap_type);
        g.w32(g.ctx().desc2 + rd.Dimension, D3D12_RESOURCE_DIMENSION_BUFFER);
        g.w64(g.ctx().desc2 + rd.Width, bytes);
        g.w32(g.ctx().desc2 + rd.Height, 1);
        (void)g.memory.write_u16(g.ctx().desc2 + rd.DepthOrArraySize, 1);
        (void)g.memory.write_u16(g.ctx().desc2 + rd.MipLevels, 1);
        g.w32(g.ctx().desc2 + rd.SampleDesc_Count, 1);
        g.w32(g.ctx().desc2 + rd.Layout, D3D12_TEXTURE_LAYOUT_ROW_MAJOR);
        g.w32(g.ctx().desc2 + rd.Flags, flags);
        return g.made(g.com(dev, DeviceSlot::CreateCommittedResource, g.ctx().desc, 0u,
                            g.ctx().desc2, state, 0u, g.iid(IID_ID3D12RESOURCE), g.ctx().out));
    }
    u64 va(GuestAddr resource) { return g.com(resource, ResourceSlot::GetGPUVirtualAddress); }

    void transition(GuestAddr list, GuestAddr resource, u32 before, u32 after) {
        const auto& l = layout::D3D12_RESOURCE_BARRIER[1];
        g.zero(scr(), l.size);
        g.w32(scr() + l.Type, D3D12_RESOURCE_BARRIER_TYPE_TRANSITION);
        g.w64(scr() + l.Transition_pResource, resource);
        g.w32(scr() + l.Transition_Subresource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES);
        g.w32(scr() + l.Transition_StateBefore, before);
        g.w32(scr() + l.Transition_StateAfter, after);
        (void)g.com(list, GraphicsCommandListSlot::ResourceBarrier, 1u, scr());
    }

    /// Targets, geometry, the VS buffers, the textures and the material
    /// constants, filled through one staging buffer.
    void make_resources() {
        const u32 rt = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        for (u32 t = 0; t < 4; ++t) {
            gbuffer[t] = texture(s.width, s.height, rt_format(UePass::Base, t), rt,
                                 D3D12_RESOURCE_STATE_RENDER_TARGET);
        }
        scene = texture(s.width, s.height, DXGI_FORMAT_R32G32B32A32_FLOAT, rt,
                        D3D12_RESOURCE_STATE_RENDER_TARGET);
        depth = texture(s.width, s.height, DXGI_FORMAT_R32_TYPELESS,
                        D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL,
                        D3D12_RESOURCE_STATE_DEPTH_WRITE);
        shadow = texture(s.shadow_size, s.shadow_size, DXGI_FORMAT_R32_TYPELESS,
                         D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL,
                         D3D12_RESOURCE_STATE_DEPTH_WRITE);
        for (u32 k = 0; k < s.textures; ++k) {
            textures.push_back(texture(1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, 0,
                                       D3D12_RESOURCE_STATE_COPY_DEST));
        }
        // Geometry: mesh k's unit quad at positions[k * 4], attributes[k * 4],
        // indices[k * 8] (0 1 2 2 1 3).
        const u64 pos_bytes = u64{s.meshes} * 4 * 12;
        const u64 attr_bytes = u64{s.meshes} * 4 * 36;
        const u64 index_bytes = u64{s.meshes} * 16;
        const u64 vs_buffer_bytes = 4096;  // per mesh: 256 float4
        constexpr u64 kGlobalBytes = 65536;
        const u64 material_bytes = u64{s.materials} * 256;
        positions = buffer(pos_bytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST);
        attributes = buffer(attr_bytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST);
        indices = buffer(index_bytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST);
        for (u32 k = 0; k < s.meshes; ++k) {
            vs_buffers.push_back(buffer(vs_buffer_bytes, D3D12_HEAP_TYPE_DEFAULT,
                                        D3D12_RESOURCE_STATE_COPY_DEST));
        }
        structured = buffer(kGlobalBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST);
        raw = buffer(kGlobalBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST);
        materials_cb = buffer(material_bytes, D3D12_HEAP_TYPE_DEFAULT,
                              D3D12_RESOURCE_STATE_COPY_DEST);
        uav_buffer = buffer(4096, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        cs_source = buffer(kGlobalBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST);
        cs_out = buffer(kGlobalBytes, D3D12_HEAP_TYPE_DEFAULT,
                        D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        clear_target = buffer(u64{std::max(1u, s.clears)} * s.clear_words * 4,
                              D3D12_HEAP_TYPE_DEFAULT,
                              D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                              D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        upload = buffer(kUeUploadPerFrame * kUeFramesInFlight, D3D12_HEAP_TYPE_UPLOAD,
                        D3D12_RESOURCE_STATE_GENERIC_READ);
        for (u32 k = 0; k < s.extra_buffers; ++k) {
            extra.push_back(buffer(4096, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON));
        }
        ASSERT_EQ(g.com(upload, ResourceSlot::Map, 0u, 0u, g.ctx().out2), S_OK);
        upload_host = g.r64(g.ctx().out2);
        upload_va = va(upload);
        positions_va = va(positions);
        attributes_va = va(attributes);
        indices_va = va(indices);
        materials_va = va(materials_cb);

        // The staging image: every buffer's bytes, then one 512-aligned
        // footprint per texture.
        std::vector<u8> image;
        const auto append = [&](const void* bytes, usize size) {
            const u64 at = image.size();
            image.insert(image.end(), static_cast<const u8*>(bytes),
                         static_cast<const u8*>(bytes) + size);
            image.resize((image.size() + 511) & ~usize{511}, 0);
            return at;
        };
        std::vector<float> pos;
        std::vector<float> attr;
        std::vector<u16> idx;
        for (u32 k = 0; k < s.meshes; ++k) {
            const float corners[4][2] = {{0, 0}, {1, 0}, {0, 1}, {1, 1}};
            for (const auto& c : corners) {
                pos.insert(pos.end(), {c[0], c[1], 0.0f});
                attr.insert(attr.end(), {0, 0, 1, 0.5f, 0.5f, 1, 0, 0, 1});
            }
            idx.insert(idx.end(), {0, 1, 2, 2, 1, 3, 0, 0});
        }
        const u64 pos_at = append(pos.data(), pos_bytes);
        const u64 attr_at = append(attr.data(), attr_bytes);
        const u64 index_at = append(idx.data(), index_bytes);
        std::vector<u64> vs_at;
        for (u32 k = 0; k < s.meshes; ++k) {
            std::vector<float> elems(vs_buffer_bytes / 4, 0.0f);
            for (u32 j = 0; j < s.vs_typed; ++j) {
                elems[j * 16 * 4] = static_cast<float>(ue_vs_value(s, k, j));
                elems[j * 16 * 4 + 3] = 1.0f;
            }
            vs_at.push_back(append(elems.data(), vs_buffer_bytes));
        }
        std::vector<float> global(kGlobalBytes / 4, 0.0f);
        for (u32 r = 0; r < s.vs_structured; ++r) {
            global[r * 4 * 4] = static_cast<float>(ue_vs_value(s, 0, s.vs_typed + r));
        }
        const u64 structured_at = append(global.data(), kGlobalBytes);
        std::fill(global.begin(), global.end(), 0.0f);
        for (u32 r = 0; r < s.vs_raw; ++r) {
            global[(r + 1) * 64] =
                static_cast<float>(ue_vs_value(s, 0, s.vs_typed + s.vs_structured + r));
        }
        const u64 raw_at = append(global.data(), kGlobalBytes);
        std::vector<float> mats(material_bytes / 4, 0.0f);
        for (u32 m = 0; m < s.materials; ++m) {
            mats[m * 64] = static_cast<float>(ue_material_value(m));
        }
        const u64 material_at = append(mats.data(), material_bytes);
        std::vector<u32> cs_words(kGlobalBytes / 4, 0u);
        for (u32 k = 0; k < 16; ++k) cs_words[k * 64] = ue_dispatch_value(k) - k - 1;
        const u64 cs_at = append(cs_words.data(), kGlobalBytes);
        std::vector<u64> texel_at;
        for (u32 k = 0; k < s.textures; ++k) {
            const u16 texel[4] = {ue_half(ue_texel_value(k)), 0, 0, 0x3C00};
            texel_at.push_back(append(texel, sizeof(texel)));
        }
        const GuestAddr staging = buffer(image.size(), D3D12_HEAP_TYPE_UPLOAD,
                                         D3D12_RESOURCE_STATE_GENERIC_READ);
        ASSERT_EQ(g.com(staging, ResourceSlot::Map, 0u, 0u, g.ctx().out2), S_OK);
        ASSERT_TRUE(g.memory.write_bytes(g.r64(g.ctx().out2), image.data(), image.size()).is_ok());
        const GuestAddr alloc = allocator();
        const GuestAddr list = command_list(alloc);
        const auto copy = [&](GuestAddr to, u64 from, u64 bytes) {
            (void)g.com(list, GraphicsCommandListSlot::CopyBufferRegion, to, u64{0}, staging, from,
                        bytes);
        };
        copy(positions, pos_at, pos_bytes);
        copy(attributes, attr_at, attr_bytes);
        copy(indices, index_at, index_bytes);
        for (u32 k = 0; k < s.meshes; ++k) copy(vs_buffers[k], vs_at[k], vs_buffer_bytes);
        copy(structured, structured_at, kGlobalBytes);
        copy(raw, raw_at, kGlobalBytes);
        copy(materials_cb, material_at, material_bytes);
        copy(cs_source, cs_at, kGlobalBytes);
        const auto& l = layout::D3D12_TEXTURE_COPY_LOCATION[1];
        for (u32 k = 0; k < s.textures; ++k) {
            g.zero(g.ctx().desc, l.size);
            g.zero(g.ctx().desc2, l.size);
            g.w64(g.ctx().desc + l.pResource, textures[k]);
            g.w32(g.ctx().desc + l.Type, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX);
            g.w64(g.ctx().desc2 + l.pResource, staging);
            g.w32(g.ctx().desc2 + l.Type, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT);
            g.w64(g.ctx().desc2 + l.PlacedFootprint_Offset, texel_at[k]);
            g.w32(g.ctx().desc2 + l.PlacedFootprint_Footprint_Format,
                  DXGI_FORMAT_R16G16B16A16_FLOAT);
            g.w32(g.ctx().desc2 + l.PlacedFootprint_Footprint_Width, 1);
            g.w32(g.ctx().desc2 + l.PlacedFootprint_Footprint_Height, 1);
            g.w32(g.ctx().desc2 + l.PlacedFootprint_Footprint_Depth, 1);
            g.w32(g.ctx().desc2 + l.PlacedFootprint_Footprint_RowPitch, 256);
            (void)g.com(list, GraphicsCommandListSlot::CopyTextureRegion, g.ctx().desc, 0u, 0u,
                        0u, g.ctx().desc2, 0u);
            transition(list, textures[k], D3D12_RESOURCE_STATE_COPY_DEST,
                       D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        }
        const u32 vb = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
        const u32 srv = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        transition(list, positions, D3D12_RESOURCE_STATE_COPY_DEST, vb);
        transition(list, attributes, D3D12_RESOURCE_STATE_COPY_DEST, vb);
        transition(list, indices, D3D12_RESOURCE_STATE_COPY_DEST,
                   D3D12_RESOURCE_STATE_INDEX_BUFFER);
        for (u32 k = 0; k < s.meshes; ++k) {
            transition(list, vs_buffers[k], D3D12_RESOURCE_STATE_COPY_DEST, srv);
        }
        transition(list, structured, D3D12_RESOURCE_STATE_COPY_DEST, srv);
        transition(list, raw, D3D12_RESOURCE_STATE_COPY_DEST, srv);
        transition(list, materials_cb, D3D12_RESOURCE_STATE_COPY_DEST, vb);
        transition(list, cs_source, D3D12_RESOURCE_STATE_COPY_DEST, srv);
        ASSERT_EQ(g.com(list, GraphicsCommandListSlot::Close), S_OK);
        run_and_wait(list);
        (void)g.com(list, 2 /* Release */);
        (void)g.com(alloc, 2 /* Release */);
        (void)g.com(staging, 2 /* Release */);
    }

    Heap descriptor_heap(u32 type, u32 count, bool visible) {
        const auto& l = layout::D3D12_DESCRIPTOR_HEAP_DESC[1];
        g.zero(g.ctx().desc, l.size);
        g.w32(g.ctx().desc + l.Type, type);
        g.w32(g.ctx().desc + l.NumDescriptors, count);
        g.w32(g.ctx().desc + l.Flags, visible ? D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE : 0u);
        Heap h;
        h.heap = g.made(g.com(dev, DeviceSlot::CreateDescriptorHeap, g.ctx().desc,
                              g.iid(IID_ID3D12DESCRIPTORHEAP), g.ctx().out));
        (void)g.com(h.heap, DescriptorHeapSlot::GetCPUDescriptorHandleForHeapStart, g.ctx().out2);
        h.cpu = g.r64(g.ctx().out2);
        if (visible) {
            (void)g.com(h.heap, DescriptorHeapSlot::GetGPUDescriptorHandleForHeapStart,
                        g.ctx().out2);
            h.gpu = g.r64(g.ctx().out2);
        }
        return h;
    }

    /// A buffer SRV: typed (R32G32B32A32_FLOAT), structured (@p stride) or
    /// raw.
    void buffer_srv(GuestAddr resource, u32 kind, u64 first, u32 count, u64 dest) {
        const auto& l = layout::D3D12_SHADER_RESOURCE_VIEW_DESC[1];
        g.zero(g.ctx().desc, l.size);
        g.w32(g.ctx().desc + l.ViewDimension, D3D12_SRV_DIMENSION_BUFFER);
        g.w32(g.ctx().desc + l.Shader4ComponentMapping, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
        g.w64(g.ctx().desc + l.Buffer_FirstElement, first);
        g.w32(g.ctx().desc + l.Buffer_NumElements, count);
        if (kind == 0) {
            g.w32(g.ctx().desc + l.Format, DXGI_FORMAT_R32G32B32A32_FLOAT);
        } else if (kind == 1) {
            g.w32(g.ctx().desc + l.Format, DXGI_FORMAT_UNKNOWN);
            g.w32(g.ctx().desc + l.Buffer_StructureByteStride, 16);
        } else {
            g.w32(g.ctx().desc + l.Format, DXGI_FORMAT_R32_TYPELESS);
            g.w32(g.ctx().desc + l.Buffer_Flags, D3D12_BUFFER_SRV_FLAG_RAW);
        }
        (void)g.com(dev, DeviceSlot::CreateShaderResourceView, resource, g.ctx().desc, dest);
    }
    void texture_srv(GuestAddr resource, u32 format, u64 dest) {
        const auto& l = layout::D3D12_SHADER_RESOURCE_VIEW_DESC[1];
        g.zero(g.ctx().desc, l.size);
        g.w32(g.ctx().desc + l.Format, format);
        g.w32(g.ctx().desc + l.ViewDimension, D3D12_SRV_DIMENSION_TEXTURE2D);
        g.w32(g.ctx().desc + l.Shader4ComponentMapping, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
        g.w32(g.ctx().desc + l.Texture2D_MipLevels, 1);
        (void)g.com(dev, DeviceSlot::CreateShaderResourceView, resource, g.ctx().desc, dest);
    }

    void make_descriptors() {
        const u32 views = s.vs_views();
        static_base = kUeRing;
        const u32 static_count = s.materials * s.ps_srvs + s.meshes * views;
        uav_slot = static_base + static_count;
        clear_slots = uav_slot + 1;
        spare_online = clear_slots + s.clears;
        online = descriptor_heap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
                                 spare_online + kUeSpare, true);
        // Offline: one SRV per texture (the engine's per-resource view),
        // each material's PS views in a row (the source of
        // VITREO_D3D12_UE_BENCH_COPY=simple), each mesh's VS views, the UAV,
        // the churn's spares.
        material_views = s.textures;
        mesh_views = material_views + s.materials * s.ps_srvs;
        offline_uav = mesh_views + s.meshes * views;
        offline_clears = offline_uav + 1;
        offline_cs = offline_clears + s.clears;
        spare_offline = offline_cs + 17;
        offline = descriptor_heap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
                                  spare_offline + kUeSpare, false);
        const auto at = [&](u32 index) { return offline.cpu + index * u64{inc}; };
        for (u32 k = 0; k < s.textures; ++k) {
            texture_srv(textures[k], DXGI_FORMAT_R16G16B16A16_FLOAT, at(k));
        }
        for (u32 m = 0; m < s.materials; ++m) {
            for (u32 i = 0; i < s.ps_srvs; ++i) {
                texture_srv(textures[ue_ps_texture(m, i, s.textures)],
                            DXGI_FORMAT_R16G16B16A16_FLOAT, at(material_views + m * s.ps_srvs + i));
            }
        }
        for (u32 k = 0; k < s.meshes; ++k) {
            for (u32 j = 0; j < views; ++j) {
                const u64 dest = at(mesh_views + k * views + j);
                if (j < s.vs_typed) {
                    buffer_srv(vs_buffers[k], 0, u64{j} * 16, 16, dest);
                } else if (j < s.vs_typed + s.vs_structured) {
                    buffer_srv(structured, 1, u64{j - s.vs_typed} * 4, 64, dest);
                } else {
                    buffer_srv(raw, 2, u64{j - s.vs_typed - s.vs_structured + 1} * 64, 256,
                               dest);
                }
            }
        }
        {
            const auto& l = layout::D3D12_UNORDERED_ACCESS_VIEW_DESC[1];
            g.zero(g.ctx().desc, l.size);
            g.w32(g.ctx().desc + l.Format, DXGI_FORMAT_R32_UINT);
            g.w32(g.ctx().desc + l.ViewDimension, D3D12_UAV_DIMENSION_BUFFER);
            g.w32(g.ctx().desc + l.Buffer_NumElements, 1024);
            (void)g.com(dev, DeviceSlot::CreateUnorderedAccessView, uav_buffer, 0u, g.ctx().desc,
                        at(offline_uav));
            (void)g.com(dev, DeviceSlot::CopyDescriptorsSimple, 1u,
                        online.cpu + uav_slot * u64{inc}, at(offline_uav),
                        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        }
        // The clears' views (R32_UINT, clear_words each) in both heaps; the
        // dispatches' sources (16 raw views) and output (a raw UAV).
        for (u32 k = 0; k < s.clears; ++k) {
            const auto& l = layout::D3D12_UNORDERED_ACCESS_VIEW_DESC[1];
            g.zero(g.ctx().desc, l.size);
            g.w32(g.ctx().desc + l.Format, DXGI_FORMAT_R32_UINT);
            g.w32(g.ctx().desc + l.ViewDimension, D3D12_UAV_DIMENSION_BUFFER);
            g.w64(g.ctx().desc + l.Buffer_FirstElement, u64{k} * s.clear_words);
            g.w32(g.ctx().desc + l.Buffer_NumElements, s.clear_words);
            (void)g.com(dev, DeviceSlot::CreateUnorderedAccessView, clear_target, 0u,
                        g.ctx().desc, at(offline_clears + k));
            (void)g.com(dev, DeviceSlot::CopyDescriptorsSimple, 1u,
                        online.cpu + (clear_slots + k) * u64{inc}, at(offline_clears + k),
                        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        }
        for (u32 k = 0; k < 16; ++k) buffer_srv(cs_source, 2, u64{k} * 64, 64, at(offline_cs + k));
        {
            const auto& l = layout::D3D12_UNORDERED_ACCESS_VIEW_DESC[1];
            g.zero(g.ctx().desc, l.size);
            g.w32(g.ctx().desc + l.Format, DXGI_FORMAT_R32_TYPELESS);
            g.w32(g.ctx().desc + l.ViewDimension, D3D12_UAV_DIMENSION_BUFFER);
            g.w32(g.ctx().desc + l.Buffer_NumElements, 16384);
            g.w32(g.ctx().desc + l.Buffer_Flags, D3D12_BUFFER_UAV_FLAG_RAW);
            (void)g.com(dev, DeviceSlot::CreateUnorderedAccessView, cs_out, 0u, g.ctx().desc,
                        at(offline_cs + 16));
        }
        // Static tables (VITREO_D3D12_UE_BENCH_STATIC): each material's PS
        // table and each mesh's VS table, copied once.
        if (s.static_tables) {
            for (u32 m = 0; m < s.materials; ++m) {
                for (u32 i = 0; i < s.ps_srvs; ++i) {
                    (void)g.com(dev, DeviceSlot::CopyDescriptorsSimple, 1u,
                                online.cpu + (static_base + m * s.ps_srvs + i) * u64{inc},
                                at(ue_ps_texture(m, i, s.textures)),
                                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                }
            }
            const u32 vs_static = static_base + s.materials * s.ps_srvs;
            for (u32 k = 0; k < s.meshes; ++k) {
                (void)g.com(dev, DeviceSlot::CopyDescriptorsSimple, views,
                            online.cpu + (vs_static + k * views) * u64{inc},
                            at(mesh_views + k * views), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            }
        }
        // Samplers: 32 tables of the PS's samplers (the engine's unique
        // sampler-table cache), then the VS's table, then the churn's.
        const u32 per_table = std::max(1u, s.ps_samplers);
        vs_sampler_slot = kUeSamplerTables * per_table;
        samplers = descriptor_heap(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER,
                                   vs_sampler_slot + 1 + kUeSpare, true);
        const auto& sl = layout::D3D12_SAMPLER_DESC[1];
        const u32 filters[3] = {D3D12_FILTER_MIN_MAG_MIP_LINEAR, D3D12_FILTER_MIN_MAG_MIP_POINT,
                                D3D12_FILTER_ANISOTROPIC};
        const u32 address[3] = {D3D12_TEXTURE_ADDRESS_MODE_WRAP, D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
                                D3D12_TEXTURE_ADDRESS_MODE_MIRROR};
        for (u32 k = 0; k <= vs_sampler_slot; ++k) {
            const u32 q = k / per_table;
            const u32 i = k % per_table;
            g.zero(g.ctx().desc, sl.size);
            const u32 filter = filters[(q + i) % 3];
            g.w32(g.ctx().desc + sl.Filter, filter);
            g.w32(g.ctx().desc + sl.AddressU, address[(q + 2 * i) % 3]);
            g.w32(g.ctx().desc + sl.AddressV, address[(q + i) % 3]);
            g.w32(g.ctx().desc + sl.AddressW, D3D12_TEXTURE_ADDRESS_MODE_WRAP);
            g.wf(g.ctx().desc + sl.MipLODBias, 0.25f * static_cast<float>(i % 3));
            g.w32(g.ctx().desc + sl.MaxAnisotropy, filter == D3D12_FILTER_ANISOTROPIC ? 8u : 1u);
            g.w32(g.ctx().desc + sl.ComparisonFunc, D3D12_COMPARISON_FUNC_NEVER);
            g.wf(g.ctx().desc + sl.MaxLOD, 1000.0f);
            (void)g.com(dev, DeviceSlot::CreateSampler, g.ctx().desc,
                        samplers.cpu + k * u64{sampler_inc});
        }
        rtvs = descriptor_heap(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 5, false);
        dsvs = descriptor_heap(D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 2, false);
        const auto& rl = layout::D3D12_RENDER_TARGET_VIEW_DESC[1];
        const auto rtv = [&](GuestAddr r, u32 format, u32 index) {
            g.zero(g.ctx().desc, rl.size);
            g.w32(g.ctx().desc + rl.Format, format);
            g.w32(g.ctx().desc + rl.ViewDimension, D3D12_RTV_DIMENSION_TEXTURE2D);
            (void)g.com(dev, DeviceSlot::CreateRenderTargetView, r, g.ctx().desc,
                        rtvs.cpu + index * u64{rtv_inc});
        };
        for (u32 t = 0; t < 4; ++t) rtv(gbuffer[t], rt_format(UePass::Base, t), t);
        rtv(scene, DXGI_FORMAT_R32G32B32A32_FLOAT, 4);
        const auto& dl = layout::D3D12_DEPTH_STENCIL_VIEW_DESC[1];
        const auto dsv = [&](GuestAddr r, u32 index) {
            g.zero(g.ctx().desc, dl.size);
            g.w32(g.ctx().desc + dl.Format, DXGI_FORMAT_D32_FLOAT);
            g.w32(g.ctx().desc + dl.ViewDimension, D3D12_DSV_DIMENSION_TEXTURE2D);
            (void)g.com(dev, DeviceSlot::CreateDepthStencilView, r, g.ctx().desc,
                        dsvs.cpu + index * u64{dsv_inc});
        };
        dsv(depth, 0);
        dsv(shadow, 1);
    }

    // ---- recording -----------------------------------------------------

    /// A 256-byte block of the list's slice of the upload ring with
    /// @p words written at its start: its GPU VA.
    u64 constants(const float* words, u32 count) {
        Ctx& c = g.ctx();
        const u64 at = c.cb_cursor;
        c.cb_cursor += 256;
        (void)g.memory.write_bytes(upload_host + at, reinterpret_cast<const u8*>(words),
                                   count * 4u);
        return upload_va + at;
    }
    /// The online ring's next @p count slots, filled from @p sources (CPU
    /// handles), as the engine's descriptor cache: one CopyDescriptors with
    /// one destination range and @p count source ranges of one descriptor.
    u64 copy_table(const u64* sources, u32 count, u64 contiguous_source) {
        Ctx& c = g.ctx();
        if (c.ring + count > c.ring_end) c.ring = c.ring_start;
        const u64 dest = online.cpu + c.ring * u64{inc};
        const u64 gpu = online.gpu + c.ring * u64{inc};
        if (s.scattered) {
            const GuestAddr arrays = scr() + 0xC00;
            g.w64(arrays, dest);
            g.w32(arrays + 8, count);
            for (u32 i = 0; i < count; ++i) g.w64(arrays + 0x10 + i * 8, sources[i]);
            (void)g.com(dev, DeviceSlot::CopyDescriptors, 1u, arrays, arrays + 8, count,
                        arrays + 0x10, 0u, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        } else {
            (void)g.com(dev, DeviceSlot::CopyDescriptorsSimple, count, dest, contiguous_source,
                        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        }
        c.ring += count;
        return gpu;
    }

    void begin_pass(GuestAddr list, UePass pass) {
        const u32 p = static_cast<u32>(pass);
        u32 rt_count = 0;
        u32 first_rtv = 0;
        u32 dsv_index = 0;
        u32 width = s.width;
        u32 height = s.height;
        if (pass == UePass::Base) {
            rt_count = 4;
        } else if (pass == UePass::Misc) {
            rt_count = 1;
            first_rtv = 4;
        } else if (pass == UePass::Shadow) {
            dsv_index = 1;
            width = height = s.shadow_size;
        }
        for (u32 k = 0; k < rt_count; ++k) {
            g.w64(scr() + 0x200 + k * 8, rtvs.cpu + (first_rtv + k) * u64{rtv_inc});
        }
        g.w64(scr() + 0x280, dsvs.cpu + dsv_index * u64{dsv_inc});
        (void)g.com(list, GraphicsCommandListSlot::OMSetRenderTargets, rt_count,
                    rt_count != 0 ? scr() + 0x200 : 0u, 0u, scr() + 0x280);
        const auto& v = layout::D3D12_VIEWPORT[1];
        g.zero(scr() + 0x100, v.size);
        g.wf(scr() + 0x100 + v.Width, static_cast<float>(width));
        g.wf(scr() + 0x100 + v.Height, static_cast<float>(height));
        g.wf(scr() + 0x100 + v.MaxDepth, 1.0f);
        (void)g.com(list, GraphicsCommandListSlot::RSSetViewports, 1u, scr() + 0x100);
        g.w32(scr() + 0x140, 0);
        g.w32(scr() + 0x144, 0);
        g.w32(scr() + 0x148, width);
        g.w32(scr() + 0x14C, height);
        (void)g.com(list, GraphicsCommandListSlot::RSSetScissorRects, 1u, scr() + 0x140);
        // The view (b0) and pass (b3) constants, one block each a pass.
        const float view[1] = {static_cast<float>(ue_view_value(p))};
        const float pass_words[1] = {static_cast<float>(ue_pass_value(p))};
        const u64 view_va = constants(view, 1);
        const u64 pass_va = constants(pass_words, 1);
        for (u32 c = 0; c < s.ps_cbvs; ++c) {
            if (c == 0 || c >= 3) {
                (void)g.com(list, GraphicsCommandListSlot::SetGraphicsRootConstantBufferView,
                            p_ps_cb + c, c == 0 ? view_va : pass_va);
            }
        }
        for (u32 c = 0; c < s.vs_cbvs; ++c) {
            if (c == 0 || c >= 3) {
                (void)g.com(list, GraphicsCommandListSlot::SetGraphicsRootConstantBufferView,
                            p_vs_cb + c, c == 0 ? view_va : pass_va);
            }
        }
    }

    void record_list(u64 n, u32 l) {
        const u32 f = static_cast<u32>(n % kUeFramesInFlight);
        Ctx& c = g.ctx();
        const u32 per_frame = kUeRing / kUeFramesInFlight;
        const u32 per_list = per_frame / s.lists;
        c.ring = c.ring_start = f * per_frame + l * per_list;
        c.ring_end = c.ring_start + per_list;
        c.cb_cursor = f * kUeUploadPerFrame + l * (kUeUploadPerFrame / s.lists);
        const GuestAddr list = lists[f][l];
        ASSERT_EQ(g.com(allocators[f][l], 8 /* Reset */), S_OK);
        ASSERT_EQ(g.com(list, GraphicsCommandListSlot::Reset, allocators[f][l], 0u), S_OK);
        g.w64(scr() + 0x300, online.heap);
        g.w64(scr() + 0x308, samplers.heap);
        (void)g.com(list, GraphicsCommandListSlot::SetDescriptorHeaps, 2u, scr() + 0x300);
        (void)g.com(list, GraphicsCommandListSlot::SetGraphicsRootSignature, root);
        (void)g.com(list, GraphicsCommandListSlot::IASetPrimitiveTopology,
                    D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        (void)g.com(list, GraphicsCommandListSlot::SetGraphicsRootDescriptorTable, p_vs_sampler,
                    samplers.gpu + vs_sampler_slot * u64{sampler_inc});
        (void)g.com(list, GraphicsCommandListSlot::SetGraphicsRootDescriptorTable, p_ps_uav,
                    online.gpu + uav_slot * u64{inc});
        if (l == 0) {
            u32 zero = 0;
            for (u32 d = 0; d < 2; ++d) {
                (void)g.com(list, GraphicsCommandListSlot::ClearDepthStencilView,
                            dsvs.cpu + d * u64{dsv_inc}, D3D12_CLEAR_FLAG_DEPTH, u64{zero}, 0u,
                            0u, 0u);
            }
            const float clear[4] = {0, 0, 0, 0};
            (void)g.memory.write_bytes(scr() + 0x500, reinterpret_cast<const u8*>(clear), 16);
            for (u32 t = 0; t < 5; ++t) {
                (void)g.com(list, GraphicsCommandListSlot::ClearRenderTargetView,
                            rtvs.cpu + t * u64{rtv_inc}, scr() + 0x500, 0u, 0u);
            }
        }
        const u32 total = static_cast<u32>(steps.size());
        const u32 first = static_cast<u32>(u64{total} * l / s.lists);
        const u32 last = static_cast<u32>(u64{total} * (l + 1) / s.lists);
        const u32 views = s.vs_views();
        u32 pass = ~0u;
        GuestAddr pso = 0;
        u32 material = ~0u;
        bool compute_root_set = false;
        const bool queried = l + s.query_lists >= s.lists;
        const u32 query_base = f * static_cast<u32>(draws.size());
        u32 first_query = ~0u;
        u32 last_query = 0;
        u64 sources[64];
        for (u32 i = first; i < last; ++i) {
            if (steps[i].kind != UeItem::Draw) {
                if (!compute_root_set) {
                    (void)g.com(list, GraphicsCommandListSlot::SetComputeRootSignature,
                                compute_root);
                    compute_root_set = true;
                }
                if (steps[i].kind == UeItem::Clear) {
                    clear_uav(list, steps[i].index);
                } else {
                    if (pso != cs_pso) {
                        pso = cs_pso;
                        (void)g.com(list, GraphicsCommandListSlot::SetPipelineState, pso);
                    }
                    dispatch(list, steps[i].index);
                }
                // The next draw starts a render pass again; the compute
                // results are ordered before what follows.
                pass = ~0u;
                if (i + 1 == last || steps[i + 1].kind == UeItem::Draw) {
                    uav_barrier(list, cs_out);
                    uav_barrier(list, clear_target);
                }
                continue;
            }
            const UeDraw& d = draws[steps[i].index];
            const u32 p = static_cast<u32>(d.pass);
            if (p != pass) {
                begin_pass(list, d.pass);
                pass = p;
                material = ~0u;
            }
            if (psos[p][d.variant] != pso) {
                pso = psos[p][d.variant];
                (void)g.com(list, GraphicsCommandListSlot::SetPipelineState, pso);
            }
            if (d.material != material) {
                material = d.material;
                const u64 material_va = materials_va + material * 256u;
                if (s.ps_cbvs > 2) {
                    (void)g.com(list, GraphicsCommandListSlot::SetGraphicsRootConstantBufferView,
                                p_ps_cb + 2, material_va);
                }
                if (s.vs_cbvs > 2) {
                    (void)g.com(list, GraphicsCommandListSlot::SetGraphicsRootConstantBufferView,
                                p_vs_cb + 2, material_va);
                }
                (void)g.com(list, GraphicsCommandListSlot::SetGraphicsRootDescriptorTable,
                            p_ps_sampler,
                            samplers.gpu + (material % kUeSamplerTables) *
                                               std::max(1u, s.ps_samplers) * u64{sampler_inc});
            }
            // The stages' SRV tables.
            u64 ps_table = 0;
            u64 vs_table = 0;
            if (s.static_tables) {
                ps_table = online.gpu + (static_base + material * s.ps_srvs) * u64{inc};
                vs_table = online.gpu +
                           (static_base + s.materials * s.ps_srvs + d.mesh * views) * u64{inc};
            } else {
                for (u32 k = 0; k < s.ps_srvs; ++k) {
                    sources[k] = offline.cpu + ue_ps_texture(material, k, s.textures) * u64{inc};
                }
                ps_table = copy_table(
                    sources, s.ps_srvs,
                    offline.cpu + (material_views + material * s.ps_srvs) * u64{inc});
                const u64 mesh_first = offline.cpu + (mesh_views + d.mesh * views) * u64{inc};
                for (u32 k = 0; k < views; ++k) sources[k] = mesh_first + k * u64{inc};
                vs_table = copy_table(sources, views, mesh_first);
            }
            (void)g.com(list, GraphicsCommandListSlot::SetGraphicsRootDescriptorTable, p_ps_srv,
                        ps_table);
            (void)g.com(list, GraphicsCommandListSlot::SetGraphicsRootDescriptorTable, p_vs_srv,
                        vs_table);
            // The draw's loose constants (b1): primitive value, draw id,
            // the tile's placement, the depth coefficients.
            {
                const bool shadow_pass = d.pass == UePass::Shadow;
                const bool depth_only = d.pass == UePass::Prepass || shadow_pass;
                const u32 width = shadow_pass ? s.shadow_size : s.width;
                const u32 height = shadow_pass ? s.shadow_size : s.height;
                const u32 cols = width / kUeTile;
                const float x0 = static_cast<float>(d.index % cols * kUeTile);
                const float y0 = static_cast<float>(d.index / cols * kUeTile);
                const float words[12] = {
                    static_cast<float>(ue_primitive_value(d.global)),
                    static_cast<float>(d.global + 1), 0, 0,
                    2.0f * kUeTile / static_cast<float>(width),
                    -2.0f * kUeTile / static_cast<float>(height),
                    2.0f * x0 / static_cast<float>(width) - 1.0f,
                    1.0f - 2.0f * y0 / static_cast<float>(height),
                    depth_only ? 0x1p-24f : 0.0f, depth_only ? 0x1p-10f : 0.0f,
                    depth_only ? 0.0f : 0.5f, 0};
                const u64 primitive = constants(words, 12);
                (void)g.com(list, GraphicsCommandListSlot::SetGraphicsRootConstantBufferView,
                            p_vs_cb + 1, primitive);
                if (s.ps_cbvs > 1) {
                    (void)g.com(list, GraphicsCommandListSlot::SetGraphicsRootConstantBufferView,
                                p_ps_cb + 1, primitive);
                }
            }
            // The mesh's vertex and index buffers.
            const auto& vb = layout::D3D12_VERTEX_BUFFER_VIEW[1];
            const auto& ib = layout::D3D12_INDEX_BUFFER_VIEW[1];
            const GuestAddr v = scr() + 0x400;
            g.w64(v + vb.BufferLocation, positions_va + d.mesh * 48u);
            g.w32(v + vb.SizeInBytes, 48);
            g.w32(v + vb.StrideInBytes, 12);
            g.w64(v + vb.size + vb.BufferLocation, attributes_va + d.mesh * 144u);
            g.w32(v + vb.size + vb.SizeInBytes, 144);
            g.w32(v + vb.size + vb.StrideInBytes, 36);
            (void)g.com(list, GraphicsCommandListSlot::IASetVertexBuffers, 0u, 2u, v);
            g.w64(scr() + 0x480 + ib.BufferLocation, indices_va + d.mesh * 16u);
            g.w32(scr() + 0x480 + ib.SizeInBytes, 12);
            g.w32(scr() + 0x480 + ib.Format, DXGI_FORMAT_R16_UINT);
            (void)g.com(list, GraphicsCommandListSlot::IASetIndexBuffer, scr() + 0x480);
            if (queried) {
                (void)g.com(list, GraphicsCommandListSlot::BeginQuery, queries,
                            D3D12_QUERY_TYPE_OCCLUSION, query_base + steps[i].index);
            }
            (void)g.com(list, GraphicsCommandListSlot::DrawIndexedInstanced, 6u, 1u, 0u, 0u, 0u);
            if (queried) {
                (void)g.com(list, GraphicsCommandListSlot::EndQuery, queries,
                            D3D12_QUERY_TYPE_OCCLUSION, query_base + steps[i].index);
                first_query = std::min(first_query, steps[i].index);
                last_query = steps[i].index;
            }
        }
        if (first_query != ~0u) {
            (void)g.com(list, GraphicsCommandListSlot::ResolveQueryData, queries,
                        D3D12_QUERY_TYPE_OCCLUSION, query_base + first_query,
                        last_query - first_query + 1u, query_readback,
                        u64{query_base + first_query} * 8u);
        }
        ASSERT_EQ(g.com(list, GraphicsCommandListSlot::Close), S_OK);
    }

    void uav_barrier(GuestAddr list, GuestAddr resource) {
        const auto& l = layout::D3D12_RESOURCE_BARRIER[1];
        g.zero(scr(), l.size);
        g.w32(scr() + l.Type, D3D12_RESOURCE_BARRIER_TYPE_UAV);
        g.w64(scr() + l.UAV_pResource, resource);
        (void)g.com(list, GraphicsCommandListSlot::ResourceBarrier, 1u, scr());
    }
    /// ClearUnorderedAccessViewUint of clear @p k's range of the clear
    /// target to k + 1.
    void clear_uav(GuestAddr list, u32 k) {
        const u32 values[4] = {k + 1, k + 1, k + 1, k + 1};
        (void)g.memory.write_bytes(scr() + 0x600, reinterpret_cast<const u8*>(values), 16);
        (void)g.com(list, GraphicsCommandListSlot::ClearUnorderedAccessViewUint,
                    online.gpu + (clear_slots + k) * u64{inc},
                    offline.cpu + (offline_clears + k) * u64{inc}, clear_target, scr() + 0x600,
                    0u, 0u);
    }
    /// Dispatch @p d: its SRV (source view d % 16) and UAV copied into the
    /// ring in one CopyDescriptors, its constants (d + 1, byte 4 d) from the
    /// upload ring.
    void dispatch(GuestAddr list, u32 d) {
        const u64 sources[2] = {offline.cpu + (offline_cs + d % 16) * u64{inc},
                                offline.cpu + (offline_cs + 16) * u64{inc}};
        const u64 table = copy_table(sources, 2, sources[0]);
        (void)g.com(list, GraphicsCommandListSlot::SetComputeRootDescriptorTable, 0u, table);
        (void)g.com(list, GraphicsCommandListSlot::SetComputeRootDescriptorTable, 1u,
                    table + inc);
        u32 words[2] = {d + 1, d * 4};
        float as_float[2];
        std::memcpy(as_float, words, sizeof(words));
        (void)g.com(list, GraphicsCommandListSlot::SetComputeRootConstantBufferView, 2u,
                    constants(as_float, 2));
        (void)g.com(list, GraphicsCommandListSlot::Dispatch, 1u, 1u, 1u);
    }

    // ---- threads ---------------------------------------------------------

    void worker(u32 t) {
        t_ctx = &g.thread_ctx[t];
        for (;;) {
            Task task;
            {
                std::unique_lock<std::mutex> lock(task_mutex);
                task_cv.wait(lock, [&] { return stop || !tasks.empty(); });
                if (tasks.empty()) break;
                task = tasks.front();
                tasks.erase(tasks.begin());
            }
            record_list(task.frame, task.list);
            {
                std::lock_guard<std::mutex> lock(done_mutex);
                closed[task.frame % kUeFramesInFlight][task.list] = task.frame;
            }
            done_cv.notify_all();
        }
        t_ctx = nullptr;
    }

    void churn_loop(u32 t) {
        t_ctx = &g.thread_ctx[t];
        u32 round = 0;
        for (;;) {
            {
                std::unique_lock<std::mutex> lock(churn_mutex);
                churn_cv.wait(lock, [&] { return churn_stop || churn_done < churn_budget; });
                if (churn_stop) break;
                ++churn_done;
            }
            churn_round(&round);
        }
        t_ctx = nullptr;
    }

    /// What a streaming thread does beside the frame: create a buffer and a
    /// texture (the engine's streamed mesh and mip), views of them in the
    /// offline heap's spares, copies into the online heap's spares (no frame
    /// ring uses them), then release both. The creations are timed.
    void churn_round(u32* counter) {
        static std::atomic<u32> shared_round{0};
        const u32 r = counter != nullptr ? (*counter)++ : shared_round++;
        u64 start = fp::now_ns();
        const GuestAddr b = buffer(65536, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON);
        u64 mid = fp::now_ns();
        const GuestAddr t = texture(256, 256, DXGI_FORMAT_R8G8B8A8_UNORM, 0,
                                    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        const u64 end = fp::now_ns();
        create_ns += (mid - start) + (end - mid);
        create_calls += 2;
        const u64 offline_spare = offline.cpu + (spare_offline + r % (kUeSpare / 2) * 2) * u64{inc};
        buffer_srv(b, 2, 0, 16384, offline_spare);
        texture_srv(t, DXGI_FORMAT_R8G8B8A8_UNORM, offline_spare + inc);
        (void)g.com(dev, DeviceSlot::CopyDescriptorsSimple, 2u,
                    online.cpu + (spare_online + r % (kUeSpare / 2) * 2) * u64{inc}, offline_spare,
                    D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        EXPECT_EQ(g.com(b, 2 /* Release */), 0u);
        EXPECT_EQ(g.com(t, 2 /* Release */), 0u);
        if (s.churn_heaps) churn_heap_round(r);
        (void)start;
    }

    /// CHURN_HEAPS: an engine's transient allocator beside the frame -- a
    /// buffer heap, a buffer placed in it and viewed, released, a second
    /// placed over the same memory, viewed and released, then the heap; and
    /// a CPU descriptor heap made, written and released. None of it is
    /// referenced by the frame, so every final Release is legal mid-frame.
    void churn_heap_round(u32 r) {
        const auto& hd = layout::D3D12_HEAP_DESC[1];
        g.zero(g.ctx().desc, hd.size);
        g.w64(g.ctx().desc + hd.SizeInBytes, 131072);
        g.w32(g.ctx().desc + hd.Properties_Type, D3D12_HEAP_TYPE_DEFAULT);
        g.w32(g.ctx().desc + hd.Flags, D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS);
        const GuestAddr heap = g.made(g.com(dev, DeviceSlot::CreateHeap, g.ctx().desc,
                                            g.iid(IID_ID3D12HEAP), g.ctx().out));
        ASSERT_NE(heap, 0u);
        const u64 offline_spare = offline.cpu + (spare_offline + r % (kUeSpare / 2) * 2) * u64{inc};
        for (u32 k = 0; k < 2; ++k) {
            const auto& rd = layout::D3D12_RESOURCE_DESC[1];
            g.zero(g.ctx().desc2, rd.size);
            g.w32(g.ctx().desc2 + rd.Dimension, D3D12_RESOURCE_DIMENSION_BUFFER);
            g.w64(g.ctx().desc2 + rd.Width, 65536);
            g.w32(g.ctx().desc2 + rd.Height, 1);
            (void)g.memory.write_u16(g.ctx().desc2 + rd.DepthOrArraySize, 1);
            (void)g.memory.write_u16(g.ctx().desc2 + rd.MipLevels, 1);
            g.w32(g.ctx().desc2 + rd.SampleDesc_Count, 1);
            g.w32(g.ctx().desc2 + rd.Layout, D3D12_TEXTURE_LAYOUT_ROW_MAJOR);
            const GuestAddr placed = g.made(g.com(
                dev, DeviceSlot::CreatePlacedResource, heap, u64{65536} * (r % 2), g.ctx().desc2,
                D3D12_RESOURCE_STATE_COMMON, 0u, g.iid(IID_ID3D12RESOURCE), g.ctx().out));
            ASSERT_NE(placed, 0u);
            buffer_srv(placed, 2, 0, 16384, offline_spare);
            EXPECT_EQ(g.com(placed, 2 /* Release */), 0u);
        }
        const Heap cpu = descriptor_heap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 16, false);
        ASSERT_NE(cpu.heap, 0u);
        (void)g.com(dev, DeviceSlot::CopyDescriptorsSimple, 2u, cpu.cpu, offline_spare,
                    D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        EXPECT_EQ(g.com(cpu.heap, 2 /* Release */), 0u);
        EXPECT_EQ(g.com(heap, 2 /* Release */), 0u);
    }

    UeShape s;
    Guest g;
    std::vector<UeDraw> draws;
    std::vector<UeStep> steps;
    GuestAddr compute_root{0}, cs_pso{0}, cs_source{0}, cs_out{0}, clear_target{0};
    u32 clear_slots{0}, offline_clears{0}, offline_cs{0};
    GuestAddr dev{0}, direct{0}, frame_fence{0}, probe_fence{0}, cpu_fence{0}, root{0};
    u64 probe_value{1ull << 40};
    u32 inc{0}, sampler_inc{0}, rtv_inc{0}, dsv_inc{0};
    u32 p_ps_srv{0}, p_ps_cb{0}, p_ps_sampler{0}, p_vs_srv{0}, p_vs_cb{0}, p_vs_sampler{0},
        p_ps_uav{0};
    std::vector<GuestAddr> psos[kUePasses];
    GuestAddr gbuffer[4]{}, scene{0}, depth{0}, shadow{0};
    std::vector<GuestAddr> textures, vs_buffers, extra;
    GuestAddr positions{0}, attributes{0}, indices{0}, structured{0}, raw{0}, materials_cb{0},
        uav_buffer{0}, upload{0};
    u64 upload_host{0}, upload_va{0}, positions_va{0}, attributes_va{0}, indices_va{0},
        materials_va{0};
    Heap online, offline, samplers, rtvs, dsvs;
    u32 static_base{0}, uav_slot{0}, spare_online{0}, material_views{0}, mesh_views{0},
        offline_uav{0},
        spare_offline{0}, vs_sampler_slot{0};
    GuestAddr allocators[kUeFramesInFlight][kUeMaxLists]{};
    GuestAddr lists[kUeFramesInFlight][kUeMaxLists]{};
    // Workers and the churn thread.
    std::vector<std::thread> workers;
    std::mutex task_mutex;
    std::condition_variable task_cv;
    std::vector<Task> tasks;
    bool stop{false};
    std::mutex done_mutex;
    std::condition_variable done_cv;
    u64 closed[kUeFramesInFlight][kUeMaxLists]{};
    std::thread churner;
    std::mutex churn_mutex;
    std::condition_variable churn_cv;
    u64 churn_budget{0}, churn_done{0};
    bool churn_stop{false};
    std::atomic<u64> create_ns{0}, create_calls{0};
    GuestAddr queries{0}, query_readback{0};
};

/// VITREO_D3D12_UE_BENCH_<name> as an unsigned number, or @p fallback.
u32 ue_env_u32(const char* name, u32 fallback) {
    const std::string key = std::string("VITREO_D3D12_UE_BENCH_") + name;
    const char* value = std::getenv(key.c_str());
    if (value == nullptr || *value == '\0') return fallback;
    char* end = nullptr;
    const unsigned long parsed = std::strtoul(value, &end, 10);
    EXPECT_TRUE(end != value && *end == '\0') << key << "=" << value;
    return static_cast<u32>(parsed);
}

/// UnrealFrame (@p threads 0) or UnrealFrameThreaded, in shader model 5.1
/// at @p sm51 or with VITREO_D3D12_UE_BENCH_SHADERS=sm51h: smoke when
/// VITREO_D3D12_UE_BENCH is unset or 0 (two small frames, every tile
/// checked), else that many measured frames after 30 warm-up frames, one
/// [d3d12-ue-bench] line, and every tile checked after the last.
void run_ue_bench(u32 threads, bool sm51, u32 cpu_signals = 0, u32 churn = ~0u,
                  bool churn_heaps = false, u32 query_lists = 0) {
    const char* frames_env = std::getenv("VITREO_D3D12_UE_BENCH");
    const u32 frames = frames_env != nullptr ? static_cast<u32>(std::atoi(frames_env)) : 0u;
    if (const char* shaders = std::getenv("VITREO_D3D12_UE_BENCH_SHADERS");
        !sm51 && shaders != nullptr && std::strcmp(shaders, "sm50") != 0) {
        if (std::strcmp(shaders, "sm51h") != 0) {
            GTEST_SKIP() << "VITREO_D3D12_UE_BENCH_SHADERS=" << shaders
                         << " needs oracle fixtures (dxil)";
        }
        sm51 = true;
    }
    UeShape shape;
    shape.sm51 = sm51;
    if (frames == 0) {
        shape.counts[0] = 24;
        shape.counts[1] = 40;
        shape.counts[2] = 16;
        shape.counts[3] = 4;
        shape.width = 256;
        shape.height = 144;
        shape.shadow_size = 256;
        shape.materials = 8;
        shape.textures = 64;
        shape.meshes = 16;
        shape.extra_buffers = 16;
        shape.lists = 4;
        shape.execs = 2;
        shape.clears = 4;
        shape.clear_words = 256;
        shape.dispatches = 6;
    }
    if (const u32 total = ue_env_u32("DRAWS", 0); total != 0) {
        // The frame's proportions: 700 : 1100 : 400 : 60 of 2260.
        shape.counts[0] = total * 700 / 2260;
        shape.counts[1] = total * 1100 / 2260;
        shape.counts[2] = total * 400 / 2260;
        shape.counts[3] = total - shape.counts[0] - shape.counts[1] - shape.counts[2];
    }
    if (const char* rs = std::getenv("VITREO_D3D12_UE_BENCH_ROOTSIG"); rs != nullptr) {
        shape.root_version = (std::strcmp(rs, "1.1") == 0 || std::strcmp(rs, "11") == 0)
                                 ? ROOT_SIGNATURE_VERSION_1_1
                                 : ROOT_SIGNATURE_VERSION_1_0;
    }
    if (const char* copy = std::getenv("VITREO_D3D12_UE_BENCH_COPY"); copy != nullptr) {
        shape.scattered = std::strcmp(copy, "simple") != 0;
    }
    shape.material_run = std::max(1u, ue_env_u32("MATERIAL_RUN", shape.material_run));
    // The frame's working set: distinct meshes (vertex, index and VS buffers),
    // materials, textures, base-pass pipelines (the depth passes get a sixth,
    // at least four) and other live buffers.
    shape.meshes = std::max(1u, ue_env_u32("MESHES", shape.meshes));
    shape.materials = std::max(1u, ue_env_u32("MATERIALS", shape.materials));
    shape.textures = std::max(1u, ue_env_u32("TEXTURES", shape.textures));
    shape.extra_buffers = ue_env_u32("EXTRA", shape.extra_buffers);
    // The declared shapes (slots per stage).
    shape.ps_srvs = std::clamp(ue_env_u32("PS_SRVS", shape.ps_srvs), 1u, 64u);
    shape.ps_samplers = std::min(ue_env_u32("PS_SAMPLERS", shape.ps_samplers), 16u);
    shape.ps_cbvs = std::clamp(ue_env_u32("PS_CBVS", shape.ps_cbvs), 1u, 8u);
    shape.vs_cbvs = std::clamp(ue_env_u32("VS_CBVS", shape.vs_cbvs), 2u, 6u);
    shape.vs_typed = std::min(ue_env_u32("VS_TYPED", shape.vs_typed), 16u);
    shape.vs_structured = std::min(ue_env_u32("VS_STRUCTURED", shape.vs_structured), 8u);
    shape.vs_raw = std::min(ue_env_u32("VS_RAW", shape.vs_raw), 8u);
    if (const u32 psos = ue_env_u32("PSOS", 0); psos != 0) {
        shape.variants[1] = psos;
        shape.variants[0] = shape.variants[2] = std::max(4u, psos / 6);
        shape.variants[3] = std::max(2u, psos / 12);
    }
    shape.lists = std::clamp(ue_env_u32("LISTS", shape.lists), 1u, kUeMaxLists);
    shape.execs = std::clamp(ue_env_u32("EXECS", shape.execs), 1u, shape.lists);
    shape.clears = std::min(ue_env_u32("CLEARS", shape.clears), 256u);
    shape.clear_words = std::clamp(ue_env_u32("CLEAR_WORDS", shape.clear_words), 1u, 1u << 20);
    shape.dispatches = std::min(ue_env_u32("DISPATCHES", shape.dispatches), 4096u);
    shape.static_tables = ue_env_u32("STATIC", 0) != 0;
    shape.churn = ue_env_u32("CHURN", churn != ~0u ? churn : threads != 0 ? 4u : 0u);
    shape.churn_heaps = ue_env_u32("CHURN_HEAPS", churn_heaps ? 1u : 0u) != 0;
    shape.cpu_signals = std::min(ue_env_u32("CPU_SIGNALS", cpu_signals), 64u);
    shape.query_lists = std::min(ue_env_u32("QUERY_LISTS", query_lists), shape.lists);
    fp::set_enabled_for_testing(true);
    auto bench = std::make_unique<UeBench>(shape);
    bench->build();
    if (::testing::Test::HasFatalFailure()) return;
    if (threads != 0) bench->start_threads(threads);
    const u32 warm = frames == 0 ? 1u : 30u;
    const u32 measured = frames == 0 ? 1u : frames;
    u64 n = 0;
    const auto run = [&](u32 count) {
        if (threads == 0) {
            for (u32 i = 0; i < count; ++i) bench->frame(++n);
        } else {
            bench->frames_threaded(n + 1, n + count);
            n += count;
        }
        bench->wait(n);
    };
    run(warm);
    (void)fp::take();
    // Formatting the break / wait / internal reasons also clears them.
    char reasons[4096];
    fp::format_reasons(reasons, sizeof(reasons));
    (void)bench->take_create_us();
    ::vitreo::graphics::reset_gpu_busy_for_testing();
    const u64 start = fp::now_ns();
    run(measured);
    const u64 wall = fp::now_ns() - start;
    const fp::Snapshot snap = fp::take();
    fp::format_reasons(reasons, sizeof(reasons));
    const double create_us = bench->take_create_us();
    const double gpu_end = ::vitreo::graphics::gpu_busy_clock_s();
    const ::vitreo::graphics::RecentGpuBusy busy = ::vitreo::graphics::recent_gpu_busy(gpu_end);
    bench->stop_threads();
    const double per = static_cast<double>(measured);
    const auto ms = [&](fp::Time t) {
        return static_cast<double>(snap.times[static_cast<usize>(t)]) / 1e6 / per;
    };
    const auto count = [&](fp::Counter c) {
        return static_cast<double>(snap.counters[static_cast<usize>(c)]) / per;
    };
    const double window_s = std::min(1.0, static_cast<double>(wall) / 1e9);
    const double frames_in_window = window_s * per / (static_cast<double>(wall) / 1e9);
    const double gpu_ms = frames_in_window > 0 ? busy.busy_ms / frames_in_window : 0.0;
    const u32 draws = shape.draws();
    const char* parallel = std::getenv("VITREO_D3D12_PARALLEL_REPLAY");
    std::printf(
        "[d3d12-ue-bench] frames=%u draws=%u threads=%u lists=%u shaders=%s parallel-replay=%s "
        "replay=%.2fms replay-us/draw=%.2f wall=%.2fms record=%.2f api-resource=%.2f "
        "create-us=%.1f encode=%.2f gpu=%.2f lock{wait=%.2f contended=%.0f} "
        "stage{window=%.0f lowered=%.0f flat=%.0f} slots-lowered{view=%.0f sampler=%.0f} "
        "whole-recorded=%.0f rab=%.0f late=%.0f write-bytes=%.0f resident-MB=%.0f "
        "upload-KB=%.1f disp=%.0f clears=%u view-memo=%.0f cbv-size=%.0f passes{begun=%.0f "
        "merged=%.0f}\n",
        measured, draws, threads, shape.lists, shape.sm51 ? "sm51h" : "sm50",
        parallel != nullptr ? parallel : "default",
        ms(fp::Time::Replay), ms(fp::Time::Replay) * 1e3 / draws,
        static_cast<double>(wall) / 1e6 / per, ms(fp::Time::ApiRecord),
        ms(fp::Time::ApiResource), create_us, ms(fp::Time::Encode), gpu_ms,
        ms(fp::Time::LockWait), count(fp::Counter::LockContended),
        count(fp::Counter::StageWindowDraws), count(fp::Counter::StageLoweredDraws),
        count(fp::Counter::StageFlatDraws), count(fp::Counter::ViewSlotsLowered),
        count(fp::Counter::SamplerSlotsLowered), count(fp::Counter::WholeRecordedDraws),
        count(fp::Counter::RabUploads), count(fp::Counter::LateResolves),
        count(fp::Counter::DescriptorWriteBytes),
        static_cast<double>(busy.allocated_bytes) / (1024.0 * 1024.0),
        static_cast<double>(snap.counters[static_cast<usize>(fp::Counter::UploadBytes)]) /
            1024.0 / per,
        count(fp::Counter::Dispatches), shape.clears, count(fp::Counter::ViewMemoHits),
        count(fp::Counter::RootCbvSizeScans), count(fp::Counter::PassesBegun),
        count(fp::Counter::PassesMerged));
    // Per frame, as VITREO_D3D12_PROFILE reports them; the reasons are
    // totals over the measured frames.
    std::printf("[d3d12-ue-bench] per-frame replay{wait=%.2f windows=%.2f submit=%.2f "
                "serial=%.2f} encoders=%.1f index-clamp{dispatches=%.1f "
                "records=%.1f hits=%.1f} reasons(total, %u frames){%s}\n",
                ms(fp::Time::ReplayWait), ms(fp::Time::ReplayWindows),
                ms(fp::Time::ReplaySubmit), ms(fp::Time::ReplaySerial),
                count(fp::Counter::RenderEncoders), count(fp::Counter::IndexClampDispatches),
                count(fp::Counter::IndexClampRecords), count(fp::Counter::IndexClampCacheHits),
                measured, reasons);
    EXPECT_EQ(snap.counters[static_cast<usize>(fp::Counter::Draws)], u64{draws} * measured);
    EXPECT_EQ(snap.counters[static_cast<usize>(fp::Counter::Dispatches)],
              u64{shape.dispatches} * measured);
    // Every stage of every draw has views: VS and PS of the colour passes,
    // VS alone of the depth passes. SM 5.0 stages are lowered; at 5.1 every
    // t# is a window, so every stage is a window stage.
    const u64 stages = u64{draws} + shape.counts[1] + shape.counts[3];
    const u64 window = snap.counters[static_cast<usize>(fp::Counter::StageWindowDraws)];
    const u64 lowered = snap.counters[static_cast<usize>(fp::Counter::StageLoweredDraws)];
    EXPECT_EQ(shape.sm51 ? window : lowered, stages * measured);
    EXPECT_EQ(shape.sm51 ? lowered : window, 0u);
    EXPECT_EQ(snap.counters[static_cast<usize>(fp::Counter::StageFlatDraws)], 0u);
    if (shape.sm51) EXPECT_GT(window, lowered);
    EXPECT_EQ(bench->check_queries(n), 0u) << "occlusion queries differ from their tiles";
    EXPECT_EQ(bench->check_tiles(), 0u) << "tiles differ from the closed form";
    fp::set_enabled_for_testing(false);
}

TEST_F(D3D12FrameBench, UnrealFrame) { run_ue_bench(0, false); }

/// UnrealFrame recorded on VITREO_D3D12_UE_BENCH_THREADS workers (default
/// 4), with VITREO_D3D12_UE_BENCH_CHURN (default 4) create/release rounds a
/// frame on a streaming thread: create-us is their creation latency.
TEST_F(D3D12FrameBench, UnrealFrameThreaded) {
    const u32 threads = ue_env_u32("THREADS", 4);
    run_ue_bench(std::clamp(threads, 1u, kMaxThreads - 2), false);
}

/// UnrealFrameThreaded with four CPU fence Signals a frame from the
/// submitting thread while the workers record and the frame replays: a CPU
/// Signal is a shared-lock call under the replay lock, as a queue Signal is,
/// so it must neither tear the replay nor deadlock against the recorders
/// (every tile is checked against the closed form).
TEST_F(D3D12FrameBench, UnrealFrameThreadedCpuSignals) {
    run_ue_bench(std::clamp(ue_env_u32("THREADS", 4), 1u, kMaxThreads - 2), false, 4);
}

/// UnrealFrameThreaded with a streaming thread making and dropping 16
/// rounds a frame of committed buffers and textures, heaps, buffers placed
/// over one another and CPU descriptor heaps, and two CPU fence Signals a
/// frame, while workers record and the frame replays: a resource's final
/// Release is taken under the shared lock and destroyed at the next
/// exclusive call. Every tile is checked against the closed form.
TEST_F(D3D12FrameBench, UnrealFrameThreadedReleaseChurn) {
    run_ue_bench(std::clamp(ue_env_u32("THREADS", 4), 1u, kMaxThreads - 2), false, 2, 16, true);
}

/// UnrealFrame in shader model 5.1: its tables are heap windows.
TEST_F(D3D12FrameBench, UnrealFrameSm51) { run_ue_bench(0, true); }

/// UnrealFrameThreaded in shader model 5.1.
TEST_F(D3D12FrameBench, UnrealFrameThreadedSm51) {
    const u32 threads = ue_env_u32("THREADS", 4);
    run_ue_bench(std::clamp(threads, 1u, kMaxThreads - 2), true);
}

/// UnrealFrameThreadedSm51 with an occlusion query around every draw of the
/// frame's last two lists, resolved into a READBACK buffer by the same list:
/// each counts its draw's whole tile.
TEST_F(D3D12FrameBench, UnrealFrameThreadedSm51Queries) {
    run_ue_bench(std::clamp(ue_env_u32("THREADS", 4), 1u, kMaxThreads - 2), true, 0, ~0u, false,
                 2);
}

}  // namespace
}  // namespace vitreo::winapi
