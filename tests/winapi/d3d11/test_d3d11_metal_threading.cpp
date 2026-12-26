// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_d3d11_metal_threading.cpp
/// @brief The device's threading contract on the real Metal backend, through
///        the lock-taking guest entries (create_d3d11_thunks).
///
/// Learn ("Introduction to a Device in Direct3D 11", "Multithreading in
/// Direct3D 11", ID3D11Device): every ID3D11Device method is free-threaded
/// and may run concurrently with the others and with the immediate context,
/// which only the application must serialise. So shader creation on several
/// threads while another drives the context must give each caller exactly
/// what a serial call gives (S_OK, a distinct object with one reference that
/// renders by its HLSL), and must neither deadlock nor hold the device's one
/// lock through its translation. Expected texels are the HLSL's output
/// (d3d11_array_window.hlsl ps_cbcol returns c0) through D3D11.3 3.2.3.6
/// FLOAT -> UNORM: n/255 for n in 0..255 stores n exactly.

#include <gtest/gtest.h>
#include <cstdlib>
#include <cstdio>

#include "d3d11_test_metal_vt_feedback.hpp"
#include "winapi/graphics/common/graphics_locks.hpp"
#include "volume_lut_shaders.h"
#include "../../graphics/tessellation_shaders.h"
#include "../../oracle_data/d3d11_array_window_shaders.h"

#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <future>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace vitreo::winapi::d3d11_test {
namespace {

class DeviceThreadingTest : public VtFeedbackTest {
protected:
    static constexpr u32 kSide = 4;

    void SetUp() override {
        VtFeedbackTest::SetUp();
        if (IsSkipped() || HasFatalFailure()) return;
        m_exports = create_d3d11_thunks(d3d11);
    }
    void TearDown() override {
        D3D11Manager::set_pure_work_unlock_hook_for_test(nullptr, nullptr);
        D3D11Manager::EntryLocks::set_hook_for_test(nullptr, nullptr);
        d3d11::draw_memo::force_all_for_test(d3d11::draw_memo::Force::None);
        VtFeedbackTest::TearDown();
    }

    [[nodiscard]] DirectHandler entry(const std::string& name) const {
        for (const ExportEntry& candidate : m_exports.entries) {
            if (candidate.name == name) return candidate.direct;
        }
        ADD_FAILURE() << "no export " << name;
        return DirectHandler{};
    }

    /// One guest thread's frame: its own registers, stack and out-slots.
    struct GuestThread {
        cpu::CpuState cpu{};
        Marshaler marshaler;
        GuestAddr base{0};
        explicit GuestThread(GuestMemory& memory) : marshaler(memory) {}
    };
    std::unique_ptr<GuestThread> guest_thread() {
        auto thread = std::make_unique<GuestThread>(memory);
        thread->base = memory.map_first_fit(0x20000000ull, 0x4000,
                                            MemoryProtection::ReadWrite);
        EXPECT_NE(thread->base, 0u);
        thread->cpu.mode = cpu::CpuMode::Long;
        thread->cpu.gpr.rsp = thread->base + 0x2000;
        thread->marshaler.attach_cpu(thread->cpu);
        return thread;
    }
    /// x64: `this` and three arguments in RCX, RDX, R8, R9; the rest at
    /// RSP + 0x28.
    u64 call(GuestThread& thread, const DirectHandler& direct, GuestAddr self,
             std::initializer_list<u64> args) {
        thread.cpu.gpr.rcx = self;
        usize index = 1;
        for (const u64 arg : args) {
            switch (index) {
            case 1: thread.cpu.gpr.rdx = arg; break;
            case 2: thread.cpu.gpr.r8 = arg; break;
            case 3: thread.cpu.gpr.r9 = arg; break;
            default:
                (void)memory.write_u64(
                    thread.cpu.gpr.rsp + 0x28 + (index - 4) * 8, arg);
                break;
            }
            ++index;
        }
        direct.fn(direct.context, thread.marshaler, direct.slot);
        return thread.cpu.gpr.rax;
    }
    /// ID3D11Device::Create*Shader(code, size, NULL, ppShader) on @p thread.
    struct Created {
        u32 hr{0};
        GuestAddr shader{0};
    };
    Created create(GuestThread& thread, usize slot, GuestAddr code,
                   usize size, u32 out_index) {
        const GuestAddr out = thread.base + 0x3000 + out_index * 8;
        (void)memory.write_u64(out, 0xBAD);
        Created result{};
        result.hr = static_cast<u32>(call(
            thread, entry(d3d11_device_method_export_name(slot)), device,
            {code, size, 0, out}));
        result.shader = memory.read_u64(out).value();
        return result;
    }

    static std::array<u32, 16> colour(u32 r, u32 g, u32 b) {
        std::array<u32, 16> p{};
        p[0] = std::bit_cast<u32>(r / 255.0f);
        p[1] = std::bit_cast<u32>(g / 255.0f);
        p[2] = std::bit_cast<u32>(b / 255.0f);
        p[3] = std::bit_cast<u32>(1.0f);
        return p;
    }
    /// R8G8B8A8_UNORM of (r, g, b, 255), as a little-endian word.
    static u32 rgba8(u32 r, u32 g, u32 b) {
        return r | (g << 8) | (b << 16) | (0xFFu << 24);
    }

    /// A 4x4 target bound with the full-screen pipeline of @p ps and a b0.
    void bind_target(GuestAddr ps) {
        m_target = texture(kSide, kSide, 1, 1, kRgba8Unorm,
                           D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0);
        m_rtv = render_target_view(m_target, kRgba8Unorm, 0);
        pipeline(ps);
        viewport(0, 0, kSide, kSide);
        const std::array<u64, 1> list{m_rtv};
        context_call(33, {1, put(list), 0});  // OMSetRenderTargets
        const auto words = colour(0, 0, 0);
        m_params = buffer(64, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER,
                          0, 0, 0, words.data());
        const std::array<u64, 1> cbs{m_params};
        context_call(16, {0, 1, put(cbs)});  // PSSetConstantBuffers
    }
    /// Texel (0,0) and (3,3) of the target.
    std::vector<u32> corners() {
        const auto texels =
            read_uint_level(m_target, kRgba8Unorm, kSide, kSide, 1, 0);
        if (texels.size() != kSide * kSide) return {};
        return {texels[0], texels[15]};
    }

    /// One context's 4x4 target, its b0 and the pixel shader drawing c0.
    struct Target {
        GuestAddr device{0};
        GuestAddr context{0};
        GuestAddr target{0};
        GuestAddr rtv{0};
        GuestAddr params{0};
    };
    /// Run @p f with the fixture's helpers aimed at @p device / @p context.
    template <typename F>
    void on(GuestAddr on_device, GuestAddr on_context, F&& f) {
        const GuestAddr saved_device = device;
        const GuestAddr saved_context = context;
        device = on_device;
        context = on_context;
        f();
        device = saved_device;
        context = saved_context;
    }
    /// A further device and its immediate context (D3D11CreateDevice, as
    /// SetUp made the first).
    Target another_device() {
        for (usize index = 0; index < 10; ++index) set_arg(index, 0);
        set_arg(1, d3d11::DRIVER_TYPE_HARDWARE);
        set_arg(6, d3d11::SDK_VERSION);
        set_arg(7, DEVICE_OUT);
        set_arg(8, LEVEL_OUT);
        set_arg(9, CONTEXT_OUT);
        d3d11.impl_D3D11CreateDevice(marshaler);
        EXPECT_EQ(cpu.gpr.rax, d3d11::S_OK);
        Target t;
        t.device = memory.read_u64(DEVICE_OUT).value();
        t.context = memory.read_u64(CONTEXT_OUT).value();
        return t;
    }
    /// bind_target on @p t's context, with a pixel shader of @p t's device.
    void bind(Target& t) {
        on(t.device, t.context, [&] {
            const GuestAddr ps = shader(15, g_ps_cbcol, sizeof(g_ps_cbcol));
            ASSERT_NE(ps, 0u);
            bind_target(ps);
            t.target = m_target;
            t.rtv = m_rtv;
            t.params = m_params;
        });
    }
    /// Texel (0,0) and (3,3) of @p t's target, read on @p reader (its
    /// device's immediate context).
    std::vector<u32> corners_of(const Target& t, GuestAddr reader) {
        std::vector<u32> out;
        on(t.device, reader, [&] {
            const GuestAddr saved = m_target;
            m_target = t.target;
            out = corners();
            m_target = saved;
        });
        return out;
    }

    DllExports m_exports;
    GuestAddr m_target{0};
    GuestAddr m_rtv{0};
    GuestAddr m_params{0};
};

/// Learn (ID3D11Device): Create*Shader is free-threaded. The translation of
/// every stage runs with the device lock released -- another thread can take
/// it meanwhile -- unless the caller already holds the device's critical
/// section through ID3D11Multithread::Enter, which must keep excluding every
/// other thread until Leave.
TEST_F(DeviceThreadingTest, ShaderTranslationDoesNotHoldTheDeviceLock) {
    // Split topology: what is given up is the device's shared critical
    // section -- another thread's Enter then proceeds; the global A/B arm
    // gives the one device lock up.
    struct Probe {
        DxgiManager* dxgi;
        d3d11::DeviceLocks* locks;
        std::atomic<int> calls{0};
        std::atomic<int> free{0};
    } probe{&dxgi, d3d11.device_locks_for_test(device)};
    ASSERT_NE(probe.locks, nullptr);
    D3D11Manager::set_pure_work_unlock_hook_for_test(
        [](void* context) {
            auto& p = *static_cast<Probe*>(context);
            ++p.calls;
            std::thread other([&p] {
                if (graphics_locks::split_locks()) {
                    if (p.locks->cs.try_lock()) {
                        ++p.free;
                        p.locks->cs.unlock();
                    }
                    return;
                }
                if (p.dxgi->api_mutex().try_lock()) {
                    ++p.free;
                    p.dxgi->api_mutex().unlock();
                }
            });
            other.join();
        },
        &probe);

    auto thread = guest_thread();
    ASSERT_NE(thread->base, 0u);
    struct Stage {
        usize slot;
        const unsigned char* code;
        usize size;
        const char* name;
    };
    const Stage stages[] = {
        {12, vtfb_vs_fullscreen, sizeof(vtfb_vs_fullscreen), "VS"},
        {13, lut_gs, sizeof(lut_gs), "GS"},
        {15, g_ps_cbcol, sizeof(g_ps_cbcol), "PS"},
        {16, tess_hs_tri, sizeof(tess_hs_tri), "HS"},
        {17, tess_ds_tri, sizeof(tess_ds_tri), "DS"},
        {18, g_cs_ld2d, sizeof(g_cs_ld2d), "CS"},
    };
    u32 index = 0;
    for (const Stage& stage : stages) {
        SCOPED_TRACE(stage.name);
        const int calls_before = probe.calls.load();
        const Created created = create(*thread, stage.slot,
                                       put(stage.code, stage.size), stage.size,
                                       index++);
        EXPECT_EQ(created.hr, d3d11::S_OK);
        EXPECT_NE(created.shader, 0u);
        EXPECT_GE(probe.calls.load(), calls_before + 1)
            << "the translation ran with the device lock held";
        EXPECT_EQ(probe.free.load(), probe.calls.load())
            << "another thread could not take the device lock meanwhile";
    }

    // Inside Enter (the critical section counted in api_lock_depth, as
    // impl_MultithreadMethod takes it) the lock stays held throughout.
    const bool split = graphics_locks::split_locks();
    if (split) {
        graphics_locks::cs_acquire_exclusive(probe.locks->cs);
    } else {
        dxgi.api_mutex().lock();
        ++d3d11.api_lock_depth();
    }
    const int calls_before = probe.calls.load();
    const Created inside = create(*thread, 15, put(g_ps_cbcol,
                                                   sizeof(g_ps_cbcol)),
                                  sizeof(g_ps_cbcol), index++);
    EXPECT_EQ(inside.hr, d3d11::S_OK);
    EXPECT_NE(inside.shader, 0u);
    EXPECT_EQ(probe.calls.load(), calls_before)
        << "an Enter hold was given up";
    if (split) {
        EXPECT_TRUE(graphics_locks::cs_release_exclusive(probe.locks->cs));
    } else {
        --d3d11.api_lock_depth();
        dxgi.api_mutex().unlock();
    }

    // Validation only (ppShader NULL): S_FALSE, translated unlocked too.
    const int before_validation = probe.calls.load();
    const GuestAddr code = put(g_ps_cbcol, sizeof(g_ps_cbcol));
    EXPECT_EQ(static_cast<u32>(call(*thread,
                                    entry(d3d11_device_method_export_name(15)),
                                    device, {code, sizeof(g_ps_cbcol), 0, 0})),
              1u);
    EXPECT_GE(probe.calls.load(), before_validation + 1);
}

/// A guest draw whose pipeline is new compiles it with the lock released
/// (single device, multithread protection off); the same draw again is a
/// cache hit and gives nothing up. Either way the draw renders c0.
TEST_F(DeviceThreadingTest, FirstDrawCompilesItsPipelineUnlocked) {
    const GuestAddr ps = shader(15, g_ps_cbcol, sizeof(g_ps_cbcol));
    ASSERT_NE(ps, 0u);
    bind_target(ps);
    if (HasFatalFailure()) return;
    const auto words = colour(0x30, 0x60, 0x90);
    context_call(48, {m_params, 0, 0, put(words), 64, 64});

    struct Probe {
        DxgiManager* dxgi;
        std::atomic<int> calls{0};
        std::atomic<int> free{0};
    } probe{&dxgi};
    D3D11Manager::set_pure_work_unlock_hook_for_test(
        [](void* context) {
            auto& p = *static_cast<Probe*>(context);
            ++p.calls;
            std::thread other([&p] {
                if (p.dxgi->api_mutex().try_lock()) {
                    ++p.free;
                    p.dxgi->api_mutex().unlock();
                }
            });
            other.join();
        },
        &probe);
    auto thread = guest_thread();
    ASSERT_NE(thread->base, 0u);
    const DirectHandler draw_entry = entry(d3d11_context_method_export_name(13));
    if (graphics_locks::split_locks()) {
        // Split topology: an unprotected draw holds only its context's lane,
        // compile included -- the device's CS and the DXGI lock stay free for
        // other threads throughout, and PureWorkUnlock has nothing to give
        // up.
        struct Free {
            DxgiManager* dxgi;
            d3d11::DeviceLocks* locks;
            std::atomic<int> draws{0};
            std::atomic<int> free{0};
        } free_probe{&dxgi, d3d11.device_locks_for_test(device)};
        D3D11Manager::EntryLocks::set_hook_for_test(
            [](void* context, D3D11Manager::EntryClass, u32 slot, GuestAddr) {
                auto& f = *static_cast<Free*>(context);
                if (slot != 13) return;
                ++f.draws;
                std::thread other([&f] {
                    const bool cs = f.locks->cs.try_lock();
                    if (cs) f.locks->cs.unlock();
                    const bool api = f.dxgi->api_mutex().try_lock();
                    if (api) f.dxgi->api_mutex().unlock();
                    if (cs && api) ++f.free;
                });
                other.join();
            },
            &free_probe);
        (void)call(*thread, draw_entry, context, {3, 0});  // Draw(3, 0)
        (void)call(*thread, draw_entry, context, {3, 0});
        D3D11Manager::EntryLocks::set_hook_for_test(nullptr, nullptr);
        EXPECT_EQ(free_probe.draws.load(), 2);
        EXPECT_EQ(free_probe.free.load(), 2);
        EXPECT_EQ(probe.calls.load(), 0) << "a draw gave up a lane";
    } else {
        (void)call(*thread, draw_entry, context, {3, 0});  // Draw(3, 0)
        EXPECT_EQ(probe.calls.load(), 1);
        EXPECT_EQ(probe.free.load(), 1);
        (void)call(*thread, draw_entry, context, {3, 0});
        EXPECT_EQ(probe.calls.load(), 1) << "a cached pipeline gave the lock up";
    }
    D3D11Manager::set_pure_work_unlock_hook_for_test(nullptr, nullptr);
    EXPECT_EQ(corners(), (std::vector<u32>{rgba8(0x30, 0x60, 0x90),
                                           rgba8(0x30, 0x60, 0x90)}));
}

/// Four threads create vertex, pixel and compute shaders while the test
/// thread keeps drawing on the immediate context. Every creation answers as
/// a serial one does, no call deadlocks, the draws meanwhile render their
/// colour, and each concurrently created pixel shader renders c0 afterwards.
TEST_F(DeviceThreadingTest, ConcurrentShaderCreationMatchesSerialCreation) {
    const GuestAddr serial_ps = shader(15, g_ps_cbcol, sizeof(g_ps_cbcol));
    ASSERT_NE(serial_ps, 0u);
    bind_target(serial_ps);
    if (HasFatalFailure()) return;

    constexpr u32 kThreads = 4;
    constexpr u32 kRounds = 6;
    const GuestAddr ps_code = put(g_ps_cbcol, sizeof(g_ps_cbcol));
    const GuestAddr vs_code = put(vtfb_vs_fullscreen,
                                  sizeof(vtfb_vs_fullscreen));
    const GuestAddr cs_code = put(g_cs_ld2d, sizeof(g_cs_ld2d));
    const auto words = colour(0x10, 0x80, 0xF0);
    const GuestAddr words_at = put(words);

    std::vector<std::unique_ptr<GuestThread>> threads;
    for (u32 t = 0; t < kThreads + 1; ++t) {
        threads.push_back(guest_thread());
        ASSERT_NE(threads.back()->base, 0u);
    }
    struct Result {
        std::vector<Created> ps, vs, cs;
    };
    std::vector<Result> results(kThreads);
    std::atomic<u32> running{kThreads};
    std::vector<std::thread> workers;
    for (u32 t = 0; t < kThreads; ++t) {
        workers.emplace_back([&, t] {
            GuestThread& self = *threads[t];
            for (u32 r = 0; r < kRounds; ++r) {
                results[t].ps.push_back(
                    create(self, 15, ps_code, sizeof(g_ps_cbcol), 3 * r));
                results[t].vs.push_back(create(
                    self, 12, vs_code, sizeof(vtfb_vs_fullscreen), 3 * r + 1));
                results[t].cs.push_back(
                    create(self, 18, cs_code, sizeof(g_cs_ld2d), 3 * r + 2));
            }
            --running;
        });
    }
    // The immediate context, driven through the same lock-taking entries.
    GuestThread& immediate = *threads[kThreads];
    const DirectHandler update = entry(d3d11_context_method_export_name(48));
    const DirectHandler draw_entry = entry(d3d11_context_method_export_name(13));
    u32 draws = 0;
    while (running.load() != 0 || draws < 4) {
        (void)call(immediate, update, context,
                   {m_params, 0, 0, words_at, 64, 64});
        (void)call(immediate, draw_entry, context, {3, 0});
        ++draws;
    }
    for (std::thread& worker : workers) worker.join();
    EXPECT_GE(draws, 4u);
    EXPECT_EQ(corners(), (std::vector<u32>{rgba8(0x10, 0x80, 0xF0),
                                           rgba8(0x10, 0x80, 0xF0)}));

    std::set<GuestAddr> seen{serial_ps};
    for (u32 t = 0; t < kThreads; ++t) {
        for (const auto* list :
             {&results[t].ps, &results[t].vs, &results[t].cs}) {
            ASSERT_EQ(list->size(), kRounds);
            for (const Created& c : *list) {
                EXPECT_EQ(c.hr, d3d11::S_OK);
                EXPECT_NE(c.shader, 0u);
                EXPECT_TRUE(seen.insert(c.shader).second)
                    << "two creations returned one object";
            }
        }
    }
    // Each pixel shader made concurrently renders c0, as the serial one.
    u32 shade = 0;
    for (u32 t = 0; t < kThreads; ++t) {
        for (const Created& c : results[t].ps) {
            const u32 r = 0x20 + 4 * shade, g = 0xC0 - 2 * shade, b = shade;
            ++shade;
            const auto c0 = colour(r, g, b);
            context_call(48, {m_params, 0, 0, put(c0), 64, 64});
            context_call(9, {c.shader, 0, 0});  // PSSetShader
            draw();
            EXPECT_EQ(corners(), (std::vector<u32>{rgba8(r, g, b),
                                                   rgba8(r, g, b)}))
                << "shader 0x" << std::hex << c.shader;
        }
    }
    context_call(9, {serial_ps, 0, 0});
    // One reference each: the application's (Learn, IUnknown::Release
    // returns the new count). The bound one is held by the context too.
    for (u32 t = 0; t < kThreads; ++t) {
        for (const Created& c : results[t].ps) {
            set_arg(0, c.shader);
            d3d11.impl_PixelShaderMethod(marshaler, 2);
            EXPECT_EQ(cpu.gpr.rax, 0u);
        }
        for (const Created& c : results[t].vs) {
            set_arg(0, c.shader);
            d3d11.impl_VertexShaderMethod(marshaler, 2);
            EXPECT_EQ(cpu.gpr.rax, 0u);
        }
    }
}

/// Learn (ID3D11Fence::SetEventOnCompletion): with a NULL event the call
/// blocks until the fence reaches the value. A thread that makes it while it
/// already holds device locks (here the immediate context's lane and the
/// DXGI lock, as a guest callback made inside such an entry would) gives
/// every hold up while it waits, so another thread's
/// ID3D11DeviceContext4::Signal + Flush get in, and the GPU's completion of
/// that Signal wakes the wait.
TEST_F(DeviceThreadingTest, NullEventFenceWaitUnderHeldDeviceLocksLetsAnotherThreadSignal) {
    using namespace std::chrono_literals;
    // ID3D11Fence {affde9d1-1df7-4bb7-8a34-0f46251dab80}
    constexpr std::array<u8, 16> kFenceIid{
        0xD1, 0xE9, 0xFD, 0xAF, 0xF7, 0x1D, 0xB7, 0x4B,
        0x8A, 0x34, 0x0F, 0x46, 0x25, 0x1D, 0xAB, 0x80};
    auto setup = guest_thread();
    const GuestAddr iid = setup->base + 0x3800;
    const GuestAddr out = setup->base + 0x3900;
    ASSERT_TRUE(memory.write_bytes(
        iid, reinterpret_cast<const Byte*>(kFenceIid.data()), 16).is_ok());
    // ID3D11Device5::CreateFence(0, D3D11_FENCE_FLAG_NONE, riid, ppFence).
    ASSERT_EQ(static_cast<u32>(call(*setup,
                                    entry(d3d11_device_method_export_name(68)),
                                    device, {0, 0, iid, out})),
              d3d11::S_OK);
    const GuestAddr fence = memory.read_u64(out).value();
    ASSERT_NE(fence, 0u);

    auto waiting = guest_thread();
    auto signalling = guest_thread();
    std::promise<void> holding;
    std::atomic<bool> done{false};
    std::atomic<u32> result{~0u};
    std::thread waiter([&] {
        std::optional<D3D11Manager::EntryLocks> entry_locks;
        if (graphics_locks::split_locks()) {
            entry_locks.emplace(d3d11, D3D11Manager::EntryClass::Context, 111,
                                context, "ID3D11DeviceContext");
        }
        const DxgiManager::ApiLock api_lock(dxgi);
        holding.set_value();
        result.store(static_cast<u32>(
            call(*waiting, entry(d3d11_fence_method_export_name(9)), fence,
                 {5, 0})));
        done.store(true);
    });
    holding.get_future().wait();
    std::this_thread::sleep_for(50ms);
    EXPECT_FALSE(done.load()) << "nothing has signalled 5";
    const auto start = std::chrono::steady_clock::now();
    std::thread signaller([&] {
        (void)call(*signalling, entry(d3d11_context_method_export_name(147)),
                   context, {fence, 5});
        (void)call(*signalling, entry(d3d11_context_method_export_name(111)),
                   context, {});
    });
    while (!done.load() &&
           std::chrono::steady_clock::now() - start < 10s) {
        std::this_thread::sleep_for(1ms);
    }
    if (!done.load()) {
        // Both threads are parked on each other's locks; nothing in the
        // test can release them.
        std::fprintf(stderr, "[test] the blocked fence wait kept a lock the "
                             "Signal needs\n");
        std::abort();
    }
    EXPECT_LT(std::chrono::steady_clock::now() - start, 1s);
    waiter.join();
    signaller.join();
    EXPECT_EQ(result.load(), d3d11::S_OK);
    // GetCompletedValue.
    EXPECT_EQ(call(*setup, entry(d3d11_fence_method_export_name(8)), fence, {}),
              5u);
}

/// D3D11.3 functional spec 6.3.1: "Two Contexts, however, can be manipulated
/// simultaneously", and 6.4.4 context-local storage: what one context's draws
/// memoise is that context's own. Device B drawing between two identical
/// draws of device A must leave A's memos as A left them: A's second draw
/// hits its output-merger and pipeline-key memos. (With one manager-wide
/// memo, B's draw replaced the entry and A missed.) Each target holds its own
/// c0 (d3d11_array_window.hlsl ps_cbcol; D3D11.3 3.2.3.6).
TEST_F(DeviceThreadingTest, TwoDevicesKeepTheirOwnDrawMemos) {
    d3d11::draw_memo::force_all_for_test(d3d11::draw_memo::Force::On);
    Target a{device, context};
    bind(a);
    Target b = another_device();
    ASSERT_NE(b.context, 0u);
    ASSERT_NE(b.context, a.context);
    bind(b);
    if (HasFatalFailure()) return;
    const auto colour_a = colour(0x11, 0x22, 0x33);
    const auto colour_b = colour(0xA0, 0xB0, 0xC0);
    on(a.device, a.context, [&] {
        context_call(48, {a.params, 0, 0, put(colour_a), 64, 64});
    });
    on(b.device, b.context, [&] {
        context_call(48, {b.params, 0, 0, put(colour_b), 64, 64});
    });
    const auto draw_on = [&](const Target& t) {
        on(t.device, t.context, [&] { draw(); });
    };
    draw_on(a);  // warms A's memos
    draw_on(b);  // B's first draw: B's own memos, cold
    const auto a_before = d3d11.draw_memo_counters(a.context);
    const auto b_before = d3d11.draw_memo_counters(b.context);
    EXPECT_GT(b_before.om_misses, 0u) << "B started from its own cold memo";
    draw_on(a);
    const auto a_after = d3d11.draw_memo_counters(a.context);
    const auto b_after = d3d11.draw_memo_counters(b.context);
    EXPECT_EQ(a_after.om_hits, a_before.om_hits + 1)
        << "B's draw disturbed A's output-merger memo";
    EXPECT_EQ(a_after.om_misses, a_before.om_misses);
    EXPECT_EQ(a_after.key_hits, a_before.key_hits + 1)
        << "B's draw disturbed A's pipeline-key memo";
    EXPECT_EQ(b_after.om_hits, b_before.om_hits) << "A's draw counted on B";
    EXPECT_EQ(b_after.om_misses, b_before.om_misses);
    EXPECT_EQ(corners_of(a, a.context),
              (std::vector<u32>{rgba8(0x11, 0x22, 0x33),
                                rgba8(0x11, 0x22, 0x33)}));
    EXPECT_EQ(corners_of(b, b.context),
              (std::vector<u32>{rgba8(0xA0, 0xB0, 0xC0),
                                rgba8(0xA0, 0xB0, 0xC0)}));
}

/// Two devices on two threads draw seeded streams through
/// the lock-taking entries; each target ends as its own stream's last draw
/// left it -- what a serial run of each stream gives (C4: two contexts may
/// be driven at once; ps_cbcol returns c0).
TEST_F(DeviceThreadingTest, TwoDevicesConcurrentDrawsMatchSerial) {
    Target a{device, context};
    bind(a);
    Target b = another_device();
    ASSERT_NE(b.context, 0u);
    bind(b);
    if (HasFatalFailure()) return;
    constexpr u32 kDraws = 48;
    const auto shade = [](u32 stream, u32 i) {
        return std::array<u32, 3>{(7 * i + 40 * stream) & 0xFFu,
                                  (13 * i + 3) & 0xFFu,
                                  (255 - 5 * i - 90 * stream) & 0xFFu};
    };
    std::array<std::vector<GuestAddr>, 2> words;
    for (u32 stream = 0; stream < 2; ++stream) {
        for (u32 i = 0; i < kDraws; ++i) {
            const auto c = shade(stream, i);
            words[stream].push_back(put(colour(c[0], c[1], c[2])));
        }
    }
    std::array<std::unique_ptr<GuestThread>, 2> threads{guest_thread(),
                                                        guest_thread()};
    ASSERT_NE(threads[0]->base, 0u);
    ASSERT_NE(threads[1]->base, 0u);
    const DirectHandler update = entry(d3d11_context_method_export_name(48));
    const DirectHandler draw_entry = entry(d3d11_context_method_export_name(13));
    const std::array<const Target*, 2> targets{&a, &b};
    std::atomic<u32> ready{0};
    std::vector<std::thread> workers;
    for (u32 stream = 0; stream < 2; ++stream) {
        workers.emplace_back([&, stream] {
            const Target& t = *targets[stream];
            GuestThread& self = *threads[stream];
            ++ready;
            while (ready.load() < 2) {
            }
            for (u32 i = 0; i < kDraws; ++i) {
                (void)call(self, update, t.context,
                           {t.params, 0, 0, words[stream][i], 64, 64});
                (void)call(self, draw_entry, t.context, {3, 0});
            }
        });
    }
    for (std::thread& worker : workers) worker.join();
    for (u32 stream = 0; stream < 2; ++stream) {
        const auto c = shade(stream, kDraws - 1);
        EXPECT_EQ(corners_of(*targets[stream], targets[stream]->context),
                  (std::vector<u32>{rgba8(c[0], c[1], c[2]),
                                    rgba8(c[0], c[1], c[2])}))
            << "stream " << stream;
    }
}

/// C5 (Learn *Immediate and Deferred Rendering*: "you can
/// create and use multiple deferred contexts simultaneously, each in a
/// separate thread"). Three deferred contexts record on three threads --
/// each updates its own b0 and draws into its own target -- while the
/// immediate context keeps drawing; the immediate context then executes the
/// three lists. Every target holds its list's c0, the immediate target its
/// own last colour, and recording left the immediate context's memo alone:
/// a deferred context that translates its draws at record time (P1,
/// d3d11_deferred.cpp) resolves each one on its own scratch, once per
/// recorded draw; with VITREO_D3D11_DEFERRED_TRANSLATE=0 it only records
/// and resolves nothing.
// Timing probe, not a contract (run with --gtest_also_run_disabled_tests):
// per-draw recording cost of translated deferred draws when 1 and when 8
// threads each record their own deferred context at once (D3D11 engines
// record their frame's lists in parallel). Each draw rebinds a b0 from a
// set of 32 and draws.
TEST_F(DeviceThreadingTest, DISABLED_ParallelDeferredRecordingScales) {
    constexpr u32 kMaxThreads = 8;
    const char* draws_text = std::getenv("VITREO_PROBE_DRAWS");
    const u32 kDraws = draws_text != nullptr ? static_cast<u32>(std::atoi(draws_text)) : 20000u;
    std::array<Target, kMaxThreads> deferred{};
    std::array<std::array<GuestAddr, 32>, kMaxThreads> cb_lists{};
    for (u32 k = 0; k < kMaxThreads; ++k) {
        const GuestAddr out = put(std::array<u64, 1>{0});
        ASSERT_EQ(device_call(27, {0, out}), d3d11::S_OK);  // CreateDeferredContext
        deferred[k].device = device;
        deferred[k].context = memory.read_u64(out).value();
        ASSERT_NE(deferred[k].context, 0u);
        bind(deferred[k]);
        if (HasFatalFailure()) return;
        for (u32 i = 0; i < 32; ++i) {
            const auto words = colour(i, 2 * i, 3 * i);
            const GuestAddr cb = buffer(64, D3D11_USAGE_DEFAULT,
                                        D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0,
                                        words.data());
            cb_lists[k][i] = put(std::array<u64, 1>{cb});
        }
    }
    std::vector<std::unique_ptr<GuestThread>> threads;
    for (u32 k = 0; k < kMaxThreads; ++k) threads.push_back(guest_thread());
    const DirectHandler set_cb = entry(d3d11_context_method_export_name(16));
    const DirectHandler draw_entry = entry(d3d11_context_method_export_name(13));
    const DirectHandler finish = entry(d3d11_context_method_export_name(114));
    const DirectHandler release = entry(d3d11_command_list_method_export_name(2));
    const auto run = [&](u32 count) {
        std::atomic<u32> ready{0};
        std::atomic<bool> go{false};
        std::vector<double> us(count, 0.0);
        std::vector<std::thread> workers;
        for (u32 k = 0; k < count; ++k) {
            workers.emplace_back([&, k] {
                GuestThread& self = *threads[k];
                const GuestAddr ctx = deferred[k].context;
                ++ready;
                while (!go.load()) {}
                // Lists of 2000 draws, finished and released as a frame's
                // are (only recording is timed).
                constexpr u32 kPerList = 2000;
                double spent = 0;
                for (u32 done = 0; done < kDraws; done += kPerList) {
                    const auto start = std::chrono::steady_clock::now();
                    for (u32 i = 0; i < kPerList; ++i) {
                        (void)call(self, set_cb, ctx, {0, 1, cb_lists[k][i % 32]});
                        (void)call(self, draw_entry, ctx, {3, 0});
                    }
                    spent += std::chrono::duration<double, std::micro>(
                        std::chrono::steady_clock::now() - start).count();
                    const GuestAddr out = self.base + 0x3000;
                    (void)memory.write_u64(out, 0);
                    (void)call(self, finish, ctx, {0, out});
                    const GuestAddr list = memory.read_u64(out).value();
                    if (list != 0) (void)call(self, release, list, {});
                }
                us[k] = spent / kDraws;
            });
        }
        while (ready.load() != count) {}
        go = true;
        for (std::thread& worker : workers) worker.join();
        double mean = 0;
        for (double v : us) mean += v;
        return mean / count;
    };
    // Warm every context: its shaders' translation must be done, or its
    // first draws are skipped ("required shader MSL missing").
    for (int i = 0; i < 3; ++i) (void)run(kMaxThreads);
    const double one = run(1);
    const double eight = run(kMaxThreads);
    std::fprintf(stderr, "[timing] deferred draw record: 1 thread %.2f us, %u threads %.2f us per draw per thread (x%.2f)\n",
                 one, kMaxThreads, eight, eight / one);
}

TEST_F(DeviceThreadingTest, ConcurrentDeferredRecordingMatchesSerial) {
    d3d11::draw_memo::force_all_for_test(d3d11::draw_memo::Force::On);
    Target immediate{device, context};
    bind(immediate);
    if (HasFatalFailure()) return;
    constexpr u32 kLists = 3;
    std::array<Target, kLists> deferred{};
    for (u32 k = 0; k < kLists; ++k) {
        const GuestAddr out = put(std::array<u64, 1>{0});
        ASSERT_EQ(device_call(27, {0, out}), d3d11::S_OK);  // CreateDeferredContext
        deferred[k].device = device;
        deferred[k].context = memory.read_u64(out).value();
        ASSERT_NE(deferred[k].context, 0u);
        bind(deferred[k]);
        if (HasFatalFailure()) return;
    }
    const auto shade = [](u32 k) {
        return std::array<u32, 3>{0x30u + 0x40u * k, 0xF0u - 0x30u * k,
                                  0x08u * (k + 1)};
    };
    std::array<GuestAddr, kLists> words{};
    for (u32 k = 0; k < kLists; ++k) {
        const auto c = shade(k);
        words[k] = put(colour(c[0], c[1], c[2]));
    }
    const GuestAddr immediate_words = put(colour(0x55, 0x66, 0x77));
    std::vector<std::unique_ptr<GuestThread>> threads;
    for (u32 t = 0; t < kLists + 1; ++t) {
        threads.push_back(guest_thread());
        ASSERT_NE(threads.back()->base, 0u);
    }
    const DirectHandler update = entry(d3d11_context_method_export_name(48));
    const DirectHandler draw_entry = entry(d3d11_context_method_export_name(13));
    const DirectHandler finish = entry(d3d11_context_method_export_name(114));
    std::array<GuestAddr, kLists> lists{};
    std::array<u64, kLists> finish_hr{};
    std::atomic<u32> running{kLists};
    std::vector<std::thread> workers;
    for (u32 k = 0; k < kLists; ++k) {
        workers.emplace_back([&, k] {
            GuestThread& self = *threads[k];
            const Target& t = deferred[k];
            for (u32 round = 0; round < 4; ++round) {
                (void)call(self, update, t.context,
                           {t.params, 0, 0, words[k], 64, 64});
                (void)call(self, draw_entry, t.context, {3, 0});
            }
            const GuestAddr out = self.base + 0x3000;
            (void)memory.write_u64(out, 0);
            finish_hr[k] = call(self, finish, t.context, {0, out});
            lists[k] = memory.read_u64(out).value();
            --running;
        });
    }
    GuestThread& driver = *threads[kLists];
    (void)call(driver, update, immediate.context,
               {immediate.params, 0, 0, immediate_words, 64, 64});
    u32 draws = 0;
    while (running.load() != 0 || draws < 4) {
        (void)call(driver, draw_entry, immediate.context, {3, 0});
        ++draws;
    }
    for (std::thread& worker : workers) worker.join();
    const auto before = d3d11.draw_memo_counters(immediate.context);
    EXPECT_GT(before.om_hits, 0u)
        << "recording elsewhere broke the immediate context's memo";
    for (u32 k = 0; k < kLists; ++k) {
        EXPECT_EQ(finish_hr[k], d3d11::S_OK) << k;
        ASSERT_NE(lists[k], 0u) << k;
        const auto own = d3d11.draw_memo_counters(deferred[k].context);
        EXPECT_EQ(own.om_hits + own.om_misses,
                  d3d11.deferred_translate_enabled() ? 4u : 0u)
            << "a recording deferred context resolved draws other than its "
               "own four (translated) or any (replayed)";
    }
    for (u32 k = 0; k < kLists; ++k) {
        context_call(58, {lists[k], 0});  // ExecuteCommandList(list, FALSE)
    }
    for (u32 k = 0; k < kLists; ++k) {
        const auto c = shade(k);
        EXPECT_EQ(corners_of(deferred[k], immediate.context),
                  (std::vector<u32>{rgba8(c[0], c[1], c[2]),
                                    rgba8(c[0], c[1], c[2])}))
            << "list " << k;
    }
    EXPECT_EQ(corners_of(immediate, immediate.context),
              (std::vector<u32>{rgba8(0x55, 0x66, 0x77),
                                rgba8(0x55, 0x66, 0x77)}));
}

/// The measured problem the split topology removes (Assassin's Creed Origins: deferred
/// recording waited behind ExecuteCommandList's ~2 ms holds of the one
/// lock). Learn L1/L2/L7: deferred contexts record concurrently and Enter
/// does not block context methods, so recording needs no device lock; an
/// ExecuteCommandList holds only the immediate context. With the immediate
/// context parked inside ExecuteCommandList, three deferred contexts record
/// and finish their lists on three threads; then every list executes and
/// each target holds its list's c0.
TEST_F(DeviceThreadingTest, DeferredRecordingDoesNotWaitForExecuteCommandList) {
    if (!graphics_locks::split_locks()) {
        GTEST_SKIP() << "the global A/B arm serialises every entry";
    }
    Target immediate{device, context};
    bind(immediate);
    if (HasFatalFailure()) return;
    constexpr u32 kLists = 3;
    std::array<Target, kLists> deferred{};
    for (u32 k = 0; k < kLists; ++k) {
        const GuestAddr out = put(std::array<u64, 1>{0});
        ASSERT_EQ(device_call(27, {0, out}), d3d11::S_OK);
        deferred[k].device = device;
        deferred[k].context = memory.read_u64(out).value();
        bind(deferred[k]);
        if (HasFatalFailure()) return;
    }
    std::array<GuestAddr, kLists> words{};
    for (u32 k = 0; k < kLists; ++k) {
        words[k] = put(colour(0x20 + 0x50 * k, 0x90, 0xE0 - 0x40 * k));
    }
    std::vector<std::unique_ptr<GuestThread>> threads;
    for (u32 t = 0; t < kLists + 1; ++t) threads.push_back(guest_thread());
    const DirectHandler update = entry(d3d11_context_method_export_name(48));
    const DirectHandler draw_entry = entry(d3d11_context_method_export_name(13));
    const DirectHandler finish = entry(d3d11_context_method_export_name(114));
    const DirectHandler execute = entry(d3d11_context_method_export_name(58));

    // A first list to execute: an empty one from deferred[0], finished with
    // RestoreDeferredContextState TRUE so its bindings stay (Learn
    // FinishCommandList: FALSE would reset them).
    const GuestAddr first_out = threads[0]->base + 0x3100;
    ASSERT_EQ(call(*threads[0], finish, deferred[0].context, {1, first_out}),
              d3d11::S_OK);
    const GuestAddr first = memory.read_u64(first_out).value();
    struct Park {
        GuestAddr context;
        std::mutex mu;
        std::condition_variable cv;
        bool parked{false};
        bool released{false};
    } park{context};
    D3D11Manager::EntryLocks::set_hook_for_test(
        [](void* p, D3D11Manager::EntryClass, u32 slot, GuestAddr self) {
            auto& k = *static_cast<Park*>(p);
            if (slot != 58 || self != k.context) return;
            std::unique_lock lock(k.mu);
            k.parked = true;
            k.cv.notify_all();
            k.cv.wait(lock, [&] { return k.released; });
        },
        &park);
    std::thread executor([&] {
        (void)call(*threads[kLists], execute, context, {first, 0});
    });
    {
        std::unique_lock lock(park.mu);
        park.cv.wait(lock, [&] { return park.parked; });
    }
    std::array<GuestAddr, kLists> lists{};
    std::atomic<u32> finished{0};
    std::vector<std::thread> recorders;
    for (u32 k = 0; k < kLists; ++k) {
        recorders.emplace_back([&, k] {
            GuestThread& self = *threads[k];
            const Target& t = deferred[k];
            for (u32 round = 0; round < 4; ++round) {
                (void)call(self, update, t.context,
                           {t.params, 0, 0, words[k], 64, 64});
                (void)call(self, draw_entry, t.context, {3, 0});
            }
            const GuestAddr out = self.base + 0x3000;
            (void)memory.write_u64(out, 0);
            if (call(self, finish, t.context, {0, out}) == d3d11::S_OK) {
                lists[k] = memory.read_u64(out).value();
            }
            ++finished;
        });
    }
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (finished.load() != kLists && std::chrono::steady_clock::now() < until) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_EQ(finished.load(), kLists)
        << "deferred recording waited for ExecuteCommandList";
    {
        std::lock_guard lock(park.mu);
        park.released = true;
        park.cv.notify_all();
    }
    executor.join();
    for (std::thread& r : recorders) r.join();
    D3D11Manager::EntryLocks::set_hook_for_test(nullptr, nullptr);
    for (u32 k = 0; k < kLists; ++k) {
        ASSERT_NE(lists[k], 0u) << k;
        (void)call(*threads[kLists], execute, context, {lists[k], 0});
    }
    for (u32 k = 0; k < kLists; ++k) {
        EXPECT_EQ(corners_of(deferred[k], immediate.context),
                  (std::vector<u32>{rgba8(0x20 + 0x50 * k, 0x90, 0xE0 - 0x40 * k),
                                    rgba8(0x20 + 0x50 * k, 0x90, 0xE0 - 0x40 * k)}))
            << "list " << k;
    }
}

/// The concurrent half: lists are finished on recording
/// threads while the immediate context executes the ones already finished
/// and draws (C5). Each recorder draws its own colour into its own target,
/// so whatever the interleaving, each target ends in its recorder's c0 and
/// the immediate target in its own.
TEST_F(DeviceThreadingTest, ListsExecuteWhileOtherListsRecord) {
    Target immediate{device, context};
    bind(immediate);
    if (HasFatalFailure()) return;
    constexpr u32 kLists = 3;
    constexpr u32 kRounds = 6;
    std::array<Target, kLists> deferred{};
    for (u32 k = 0; k < kLists; ++k) {
        const GuestAddr out = put(std::array<u64, 1>{0});
        ASSERT_EQ(device_call(27, {0, out}), d3d11::S_OK);
        deferred[k].device = device;
        deferred[k].context = memory.read_u64(out).value();
        bind(deferred[k]);
        if (HasFatalFailure()) return;
    }
    std::array<GuestAddr, kLists> words{};
    for (u32 k = 0; k < kLists; ++k) {
        words[k] = put(colour(0x10 + 0x60 * k, 0x40 + 0x20 * k, 0xC0));
    }
    const GuestAddr immediate_words = put(colour(0x11, 0x22, 0x33));
    std::vector<std::unique_ptr<GuestThread>> threads;
    for (u32 t = 0; t < kLists + 1; ++t) threads.push_back(guest_thread());
    const DirectHandler update = entry(d3d11_context_method_export_name(48));
    const DirectHandler draw_entry = entry(d3d11_context_method_export_name(13));
    const DirectHandler finish = entry(d3d11_context_method_export_name(114));
    const DirectHandler execute = entry(d3d11_context_method_export_name(58));
    const DirectHandler list_release =
        entry(d3d11_command_list_method_export_name(2));
    std::mutex queue_mu;
    std::vector<GuestAddr> queue;
    std::atomic<u32> running{kLists};
    std::vector<std::thread> recorders;
    for (u32 k = 0; k < kLists; ++k) {
        recorders.emplace_back([&, k] {
            GuestThread& self = *threads[k];
            const Target& t = deferred[k];
            for (u32 round = 0; round < kRounds; ++round) {
                (void)call(self, update, t.context,
                           {t.params, 0, 0, words[k], 64, 64});
                (void)call(self, draw_entry, t.context, {3, 0});
                const GuestAddr out = self.base + 0x3000;
                (void)memory.write_u64(out, 0);
                // RestoreDeferredContextState TRUE: every round records
                // against the same bindings.
                EXPECT_EQ(call(self, finish, t.context, {1, out}), d3d11::S_OK);
                const GuestAddr list = memory.read_u64(out).value();
                std::lock_guard lock(queue_mu);
                queue.push_back(list);
            }
            --running;
        });
    }
    GuestThread& driver = *threads[kLists];
    (void)call(driver, update, immediate.context,
               {immediate.params, 0, 0, immediate_words, 64, 64});
    u32 executed = 0;
    const auto drain = [&] {
        std::vector<GuestAddr> ready;
        {
            std::lock_guard lock(queue_mu);
            ready.swap(queue);
        }
        for (const GuestAddr list : ready) {
            if (list == 0) continue;
            (void)call(driver, execute, immediate.context, {list, 0});
            (void)call(driver, list_release, list, {});
            ++executed;
        }
    };
    while (running.load() != 0) {
        drain();
        (void)call(driver, draw_entry, immediate.context, {3, 0});
    }
    for (std::thread& r : recorders) r.join();
    drain();
    EXPECT_EQ(executed, kLists * kRounds);
    // ExecuteCommandList(FALSE) cleared the immediate state: rebind its own
    // draw once more for the final colour.
    (void)call(driver, draw_entry, immediate.context, {3, 0});
    for (u32 k = 0; k < kLists; ++k) {
        const u32 r = 0x10 + 0x60 * k;
        const u32 g = 0x40 + 0x20 * k;
        EXPECT_EQ(corners_of(deferred[k], immediate.context),
                  (std::vector<u32>{rgba8(r, g, 0xC0), rgba8(r, g, 0xC0)}))
            << "list " << k;
    }
}

}  // namespace
}  // namespace vitreo::winapi::d3d11_test
