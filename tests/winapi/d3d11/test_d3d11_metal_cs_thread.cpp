// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_d3d11_metal_cs_thread.cpp
/// @brief The immediate context's CS worker (d3d11_cs_thread.cpp): calls
///        issued without waiting for the worker observe exactly what the
///        D3D11 contract says they observe.
///
/// Expected values come from Learn:
///  - D3D11_MAP_WRITE_DISCARD: "the previous contents of the resource will be
///    undefined", and work already issued keeps reading them -- so each of a
///    run of draws, every one after its own DISCARD, reads its own data;
///  - D3D11_MAP_WRITE_NO_OVERWRITE: the application writes only bytes no
///    issued work reads, so earlier draws see what they read and later ones
///    see the new bytes;
///  - ID3D11DeviceContext::*SetShaderResources: "the method will hold a
///    reference to the interfaces passed in" -- a view released by the
///    application while bound is still read by the draws that use it, and
///    its Release answers the application's own count;
///  - the Get* methods return what the last Set* set.
/// Calls go through the guest entry (context_entry) with
/// context_call_async: nothing waits for the worker until a call whose
/// answer depends on it (Map READ in read_target, a getter).

#include <gtest/gtest.h>

#include "d3d11_test_metal_typed_buffer.hpp"
#include "winapi/graphics/d3d11/d3d11_switches.hpp"

#include <algorithm>
#include <array>
#include <vector>

namespace vitreo::winapi::d3d11_test {
namespace {

class D3D11CsThreadTest : public D3D11TypedBufferOffsetTest {
protected:
    void bind_reader() {
        const GuestAddr ps =
            shader(15, tbo_ps_read_view, sizeof(tbo_ps_read_view));
        ASSERT_NE(ps, 0u);
        bind_target(ps);
    }
    void async_columns(float x, float width) {
        const std::array<float, 6> vp{x, 0, width, kHeight, 0, 1};
        context_call_async(44, {1, put(vp)});
    }
    void async_view(GuestAddr view) {
        const std::array<u64, 1> list{view};
        context_call_async(8, {0, 1, put(list)});
    }
    void async_draw() { context_call_async(13, {3, 0}); }
    /// Map(@p type), write @p values at element @p first, Unmap -- none of
    /// them waiting for the worker.
    void async_map_write(GuestAddr resource, u32 type, u32 first,
                         const std::vector<float>& values) {
        const GuestAddr mapped = put(std::array<u64, 2>{0, 0});
        ASSERT_EQ(context_call_async(14, {resource, 0, type, 0, mapped}),
                  d3d11::S_OK);
        const GuestAddr data = memory.read_u64(mapped).value();
        ASSERT_NE(data, 0u);
        // D3D11_MAPPED_SUBRESOURCE pitches: ByteWidth rounded up to 4.
        EXPECT_EQ(memory.read_u32(mapped + 8).value(), kElements * 4u);
        EXPECT_EQ(memory.read_u32(mapped + 12).value(), kElements * 4u);
        ASSERT_TRUE(memory.write_bytes(
                        data + first * 4u,
                        reinterpret_cast<const Byte*>(values.data()),
                        values.size() * sizeof(float))
                        .is_ok());
        context_call_async(15, {resource, 0});
    }
    [[nodiscard]] bool cs_expected() const {
        return switches::d3d11::d3d11_cs_thread.enabled();
    }
};

// Sixteen one-column draws, each after its own Map(WRITE_DISCARD) of the
// same buffer: column x reads the block written before its draw.
TEST_F(D3D11CsThreadTest, EachDrawReadsItsOwnDiscardBlock) {
    const u32 bytes = kElements * 4;
    const GuestAddr data =
        buffer(bytes, D3D11_USAGE_DYNAMIC, D3D11_BIND_SHADER_RESOURCE,
               D3D11_CPU_ACCESS_WRITE, 0, nullptr);
    const GuestAddr view = srv(data, kR32Float, kSection, kSection);
    bind_reader();
    async_view(view);
    for (u32 x = 0; x < kWidth; ++x) {
        async_map_write(data, D3D11_MAP_WRITE_DISCARD, 0,
                        ramp(1000.0f * static_cast<float>(x + 1)));
        async_columns(static_cast<float>(x), 1);
        async_draw();
    }
    if (cs_expected()) {
        EXPECT_TRUE(d3d11.cs_active_for_test(context));
    }
    const auto texels = read_target();
    for (u32 y = 0; y < kHeight; ++y) {
        for (u32 x = 0; x < kWidth; ++x) {
            const float want = 1000.0f * static_cast<float>(x + 1) +
                               static_cast<float>(kSection + x % 8);
            EXPECT_EQ(texels[y * kWidth + x][0], want) << "column " << x;
        }
    }
}

// Map(WRITE_DISCARD) and fill the first window, draw from it, then
// Map(WRITE_NO_OVERWRITE) and fill a second window of the same buffer, draw
// from that: both draws see their data.
TEST_F(D3D11CsThreadTest, NoOverwriteAppendsBesideQueuedReads) {
    const u32 bytes = kElements * 4;
    const GuestAddr data =
        buffer(bytes, D3D11_USAGE_DYNAMIC, D3D11_BIND_SHADER_RESOURCE,
               D3D11_CPU_ACCESS_WRITE, 0, nullptr);
    const GuestAddr first_view = srv(data, kR32Float, kSection, kSection);
    const GuestAddr second_view =
        srv(data, kR32Float, 2 * kSection, kSection);
    bind_reader();
    std::vector<float> a(kSection), b(kSection);
    for (u32 e = 0; e < kSection; ++e) {
        a[e] = 100000.0f + static_cast<float>(kSection + e);
        b[e] = 200000.0f + static_cast<float>(2 * kSection + e);
    }
    async_map_write(data, D3D11_MAP_WRITE_DISCARD, kSection, a);
    async_view(first_view);
    async_columns(0, 8);
    async_draw();
    async_map_write(data, D3D11_MAP_WRITE_NO_OVERWRITE, 2 * kSection, b);
    async_view(second_view);
    async_columns(8, 8);
    async_draw();

    const auto texels = read_target();
    expect_columns(texels, 0, 100000.0f, kSection, "DISCARD window");
    expect_columns(texels, 8, 200000.0f, 2 * kSection, "NO_OVERWRITE window");
}

// A view the application releases while it is bound and its draw is still
// queued: the draw reads it, and Release returns the application's count.
TEST_F(D3D11CsThreadTest, ReleasedBoundViewIsReadByItsQueuedDraw) {
    const u32 bytes = kElements * 4;
    const auto values = ramp(7000.0f);
    const GuestAddr data =
        buffer(bytes, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0,
               values.data());
    const GuestAddr view = srv(data, kR32Float, kSection, kSection);
    bind_reader();
    async_view(view);
    // IUnknown::Release of the view: the application's last reference.
    set_arg(0, view);
    d3d11.impl_ShaderResourceViewMethod(marshaler, 2);
    EXPECT_EQ(cpu.gpr.rax, 0u);
    async_columns(0, 16);
    async_draw();
    const auto texels = read_target();
    expect_columns(texels, 0, 7000.0f, kSection, "released view, left");
    expect_columns(texels, 8, 7000.0f, kSection, "released view, right");
}

// PSGetShaderResources and RSGetViewports after setters issued without
// waiting return what was set.
TEST_F(D3D11CsThreadTest, GettersAnswerTheLastSetters) {
    const u32 bytes = kElements * 4;
    const GuestAddr data =
        buffer(bytes, D3D11_USAGE_DYNAMIC, D3D11_BIND_SHADER_RESOURCE,
               D3D11_CPU_ACCESS_WRITE, 0, nullptr);
    const GuestAddr first_view = srv(data, kR32Float, 0, 8);
    const GuestAddr second_view = srv(data, kR32Float, 8, 8);
    async_view(first_view);
    async_view(second_view);
    async_columns(3, 5);
    // PSGetShaderResources(0, 1, out): the view, with a reference.
    const GuestAddr views_out = put(std::array<u64, 1>{0});
    context_call_async(73, {0, 1, views_out});
    EXPECT_EQ(memory.read_u64(views_out).value(), second_view);
    // RSGetViewports(&count, out).
    const GuestAddr count = put(std::array<u32, 2>{1, 0});
    const GuestAddr viewport = put(std::array<float, 6>{});
    context_call_async(95, {count, viewport});
    EXPECT_EQ(memory.read_u32(count).value(), 1u);
    float x = 0, width = 0;
    (void)memory.read_bytes(viewport, reinterpret_cast<Byte*>(&x), 4);
    (void)memory.read_bytes(viewport + 8, reinterpret_cast<Byte*>(&width), 4);
    EXPECT_EQ(x, 3.0f);
    EXPECT_EQ(width, 5.0f);
}

// OMGetRenderTargets and OMGetRenderTargetsAndUnorderedAccessViews: after
// every way the bound outputs change, the answer given while the calls are
// still queued is the contract's, takes no wait, and is what the context
// answers once they have run.
class D3D11CsOutputsTest : public D3D11CsThreadTest {
protected:
    using Views = std::vector<GuestAddr>;
    struct Outputs {
        Views rtvs;
        GuestAddr dsv{0};
        Views uavs;
        bool operator==(const Outputs&) const = default;
    };

    GuestAddr made(usize slot, std::initializer_list<u64> args) {
        const GuestAddr out = out_slot();
        std::vector<u64> all(args);
        all.push_back(out);
        EXPECT_EQ(all.size() == 3
                      ? device_call(slot, {all[0], all[1], all[2]})
                      : ~u64{0},
                  d3d11::S_OK);
        return memory.read_u64(out).value();
    }
    GuestAddr texture(u32 size, u32 format, u32 bind) {
        const std::array<u32, 11> td{size, size, 1, 1, format, 1, 0,
                                     D3D11_USAGE_DEFAULT, bind, 0, 0};
        return made(5, {put(td), 0});
    }
    void SetUp() override {
        D3D11CsThreadTest::SetUp();
        if (IsSkipped() || HasFatalFailure()) return;
        constexpr u32 kDepth = 40;  // DXGI_FORMAT_D32_FLOAT
        constexpr u32 both =
            D3D11_BIND_RENDER_TARGET | D3D11_BIND_UNORDERED_ACCESS;
        for (GuestAddr& view : colour) {
            const GuestAddr t = texture(64, kRgba8Unorm, both);
            view = made(9, {t, 0});
            storage[static_cast<usize>(&view - colour.data())] =
                made(8, {t, 0});
        }
        small = made(9, {texture(32, kRgba8Unorm, both), 0});
        depth = made(10, {texture(64, kDepth, D3D11_BIND_DEPTH_STENCIL), 0});
    }

    void set(const Views& rtvs, GuestAddr dsv) {
        context_call_async(33, {rtvs.size(), list(rtvs), dsv});
    }
    void set_both(u32 num_rtvs, const Views& rtvs, GuestAddr dsv, u32 start,
                  u32 num_uavs, const Views& uavs) {
        context_call_async(34, {num_rtvs, list(rtvs), dsv, start, num_uavs,
                                list(uavs), 0});
    }
    /// IUnknown::Release of a view this fixture made.
    u64 release(GuestAddr view) {
        set_arg(0, view);
        if (view == depth) {
            d3d11.impl_DepthStencilViewMethod(marshaler, 2);
        } else if (std::ranges::find(storage, view) != storage.end()) {
            d3d11.impl_UnorderedAccessViewMethod(marshaler, 2);
        } else {
            d3d11.impl_RenderTargetViewMethod(marshaler, 2);
        }
        return cpu.gpr.rax;
    }
    GuestAddr list(const Views& views) {
        std::vector<u64> words(views.begin(), views.end());
        words.push_back(0);
        return put(words.data(), words.size() * 8);
    }
    /// Both calls' answers, their references dropped again.
    Outputs read() {
        const std::array<u64, 8> stale{9, 9, 9, 9, 9, 9, 9, 9};
        const GuestAddr rtvs = put(stale), dsv = put(stale), uavs = put(stale);
        context_call_async(90, {8, rtvs, dsv, 0, 8, uavs});
        const GuestAddr rtvs_only = put(stale), dsv_only = put(stale);
        context_call_async(89, {8, rtvs_only, dsv_only});
        const auto taken = [&](GuestAddr at) {
            const GuestAddr view = memory.read_u64(at).value();
            if (view != 0) (void)release(view);
            return view;
        };
        Outputs all;
        for (usize i = 0; i < 8; ++i) {
            all.rtvs.push_back(taken(rtvs + i * 8));
            EXPECT_EQ(taken(rtvs_only + i * 8), all.rtvs.back()) << i;
            all.uavs.push_back(taken(uavs + i * 8));
        }
        all.dsv = taken(dsv);
        EXPECT_EQ(taken(dsv_only), all.dsv);
        while (!all.rtvs.empty() && all.rtvs.back() == 0) all.rtvs.pop_back();
        while (!all.uavs.empty() && all.uavs.back() == 0) all.uavs.pop_back();
        return all;
    }
    void expect(const Outputs& want, bool waits, const char* what) {
        const u64 before = d3d11.cs_waits_for_test(context);
        EXPECT_TRUE(read() == want) << what << ", still queued";
        if (cs_expected()) {
            EXPECT_EQ(d3d11.cs_waits_for_test(context) != before, waits) << what;
        }
        d3d11.cs_drain_for_test(context);
        EXPECT_TRUE(read() == want) << what << ", once run";
    }

    std::array<GuestAddr, 3> colour{};
    std::array<GuestAddr, 3> storage{};
    GuestAddr small{0};
    GuestAddr depth{0};
};

TEST_F(D3D11CsOutputsTest, ReadBackBeforeTheSetHasRun) {
    constexpr u32 kKeep = 0xFFFFFFFFu;
    const auto [a, b, c] = colour;
    const auto [ua, ub, uc] = storage;
    // The first question of all finds nothing written down, and waits.
    set({a}, 0);
    expect({{a}, 0, {}}, true, "the first question");

    set({a, 0, b}, depth);
    expect({{a, 0, b}, depth, {}}, false, "two targets and depth");
    set({c}, 0);
    set({b}, depth);
    expect({{b}, depth, {}}, false, "the later of two sets");
    set({}, depth);
    expect({{}, depth, {}}, false, "depth alone");

    // Learn: a call whose views conflict, or differ in size, is dropped.
    set({a}, depth);
    set({b, b}, 0);
    expect({{a}, depth, {}}, false, "one view twice is dropped");
    set({a}, depth);
    set({small}, depth);
    expect({{a}, depth, {}}, false, "two sizes are dropped");
    // Dropped with the bindings before it unknown: they still are.
    set({small}, depth);
    expect({{a}, depth, {}}, true, "dropped after a wait");

    set_both(1, {a}, depth, 1, 2, {ub, uc});
    expect({{a}, depth, {0, ub, uc}}, false, "targets and UAVs");
    // Learn, D3D11_KEEP_*: the other half stays, but for what conflicts.
    set({a, b}, depth);
    set_both(kKeep, {}, 0, 1, 1, {uc});
    expect({{a}, depth, {0, uc}}, false, "the targets kept");
    set_both(1, {a}, 0, 1, 2, {ub, uc});
    set_both(1, {b}, 0, 0, kKeep, {});
    expect({{b}, 0, {0, 0, uc}}, false, "the UAVs kept");
    set_both(1, {a}, 0, 0, kKeep, {});
    expect({{a}, 0, {0, 0, uc}}, true, "kept after a wait");

    // A compute UAV of a bound target unbinds the target; of another
    // texture it does not.
    set({a, b}, depth);
    context_call_async(68, {0, 1, list({uc}), 0});
    expect({{a, b}, depth, {}}, false, "an unrelated compute UAV");
    set({a, b}, depth);
    context_call_async(68, {0, 1, list({ua}), 0});
    expect({{0, b}, depth, {}}, true, "a target's compute UAV");

    set({a}, depth);
    context_call_async(110, {});
    expect({}, false, "ClearState");
}

// A view the application released while it is bound: Get hands out a new
// reference, and the view lives until that one and the binding are gone.
TEST_F(D3D11CsOutputsTest, ReadBackOfAReleasedViewIsAReference) {
    set({colour[0]}, 0);
    (void)read();
    set({colour[1]}, 0);
    EXPECT_EQ(release(colour[1]), 0u);
    const GuestAddr out = put(std::array<u64, 1>{0});
    context_call_async(89, {1, out, 0});
    ASSERT_EQ(memory.read_u64(out).value(), colour[1]);
    set({}, 0);
    d3d11.cs_drain_for_test(context);
    set({colour[1]}, 0);
    expect({{colour[1]}, 0, {}}, false, "bound again");
}

}  // namespace
}  // namespace vitreo::winapi::d3d11_test
