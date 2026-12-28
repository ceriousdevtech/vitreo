// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_d3d11_frame_generation.mm
/// @brief A swap chain answers the same with frame generation on and off:
///        results, back buffer order, present counts, frame statistics and the
///        frame latency object, on the real Metal backend.

#import <AppKit/NSView.h>
#import <QuartzCore/CAMetalLayer.h>

#include "d3d11_test_metal_fixture.hpp"

#include "graphics/common/frame_generation.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <string>
#include <thread>
#include <vector>

namespace vitreo::winapi::d3d11_test {
namespace {

constexpr u64 kWindow = 0xCAFE;
constexpr u32 kFlipDiscard = 4, kWaitable = 0x40;
constexpr u32 kDoNotWait = 0x8, kPresentTest = 0x1;

class D3D11FrameGeneration : public D3D11MetalTest {
protected:
    void SetUp() override {
        D3D11MetalTest::SetUp();
        if (IsSkipped() || HasFatalFailure()) return;
        m_view = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, kWidth, kHeight)];
        m_view.wantsLayer = YES;
        m_view.layer = [CALayer layer];
        d3d11.set_presentation_view_resolver([this](u64) { return (__bridge void*)m_view; });
        D3D11Manager::WindowServices window;
        window.client_size = [](u64) { return std::optional(std::pair<u32, u32>{kWidth, kHeight}); };
        d3d11.set_window_services(window);
        D3D11Manager::SyncServices sync;
        sync.create_semaphore = [](i32, i32) -> u64 { return 0x5E4A; };
        sync.duplicate_handle = [](u64 handle) { return handle; };
        sync.release_semaphore = [this](u64, i32 count, i32) { m_released += count; };
        sync.close_handle = [](u64) {};
        d3d11.set_sync_services(sync);
    }
    void TearDown() override {
        ::vitreo::graphics::set_frame_generation(false);
        D3D11MetalTest::TearDown();
    }

    u32 call(usize slot, std::initializer_list<u64> args = {}) {
        set_arg(0, m_chain);
        usize index = 1;
        for (const u64 arg : args) set_arg(index++, arg);
        d3d11.impl_SwapChainMethod(marshaler, slot);
        return static_cast<u32>(cpu.gpr.rax);
    }
    /// A windowed flip chain of three buffers with a latency object.
    void create_chain() {
        const GuestAddr out = out_slot();
        // DXGI_SWAP_CHAIN_DESC1: B8G8R8A8, one sample, RENDER_TARGET_OUTPUT.
        const std::array<u32, 12> desc{kWidth, kHeight, 87, 0, 1, 0, 0x20, 3, 0, kFlipDiscard, 0, kWaitable};
        set_arg(0, 0xFACADE);
        set_arg(1, device);
        set_arg(2, kWindow);
        set_arg(3, put(desc));
        set_arg(4, 0);
        set_arg(5, 0);
        set_arg(6, out);
        d3d11.impl_CreateSwapChainForHwnd(marshaler);
        ASSERT_EQ(cpu.gpr.rax, d3d11::S_OK);
        m_chain = memory.read_u64(out).value();
        ASSERT_NE(m_chain, 0u);
        ASSERT_NE(call(33), 0u);  // GetFrameLatencyWaitableObject
    }
    /// Clear back buffer 0 to a colour of its own and present it.
    u32 draw_and_present(u32 sync_interval, u32 flags = 0) {
        const GuestAddr keep = m_next;  // the bump allocator starts here again
        const GuestAddr iid = put(IID_ID3D11TEXTURE2D.data(), IID_ID3D11TEXTURE2D.size());
        const GuestAddr out = out_slot();
        EXPECT_EQ(call(9, {0, iid, out}), d3d11::S_OK);  // GetBuffer
        const GuestAddr texture = memory.read_u64(out).value();
        EXPECT_EQ(device_call(9, {texture, 0, out}), d3d11::S_OK);  // CreateRenderTargetView
        const GuestAddr view = memory.read_u64(out).value();
        const float shade = static_cast<float>(m_drawn++ % 8) / 8.0f;
        context_call(50, {view, put(std::array<float, 4>{shade, 0.5f, 1.0f - shade, 1.0f})});
        set_arg(0, view);
        d3d11.impl_RenderTargetViewMethod(marshaler, 2);  // Release
        set_arg(0, texture);
        d3d11.impl_Texture2DMethod(marshaler, 2);
        m_next = keep;
        return call(8, {sync_interval, flags});
    }
    [[nodiscard]] static CAMetalLayer* layer_of(NSView* view) {
        for (CALayer* sub in view.layer.sublayers) {
            if ([sub isKindOfClass:[CAMetalLayer class]]) return (CAMetalLayer*)sub;
        }
        return nil;
    }
    /// The GPU has finished every frame and the latency object got them back.
    void settle() {
        const auto done = ::vitreo::graphics::MetalDevice::instance().flush_completion();
        ASSERT_TRUE(done && done->wait());
        const auto from = std::chrono::steady_clock::now();
        while (m_released < static_cast<i32>(m_presents)) {
            ASSERT_LT(std::chrono::steady_clock::now() - from, std::chrono::seconds(5)) << "a frame never came back";
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    /// What the chain answers to a program that presents, waits, looks away
    /// and asks about its frames, one line per answer.
    std::vector<std::string> answers(bool frame_generation) {
        ::vitreo::graphics::set_frame_generation(frame_generation);
        create_chain();
        if (HasFatalFailure()) return {};
        // Frame generation starts behind the program's back once its GPU
        // programs are there. Then the layer does not wait for the display
        // although the program asks for that.
        const auto from = std::chrono::steady_clock::now();
        for (;;) {
            EXPECT_EQ(draw_and_present(1), d3d11::S_OK);
            ++m_presents;
            settle();
            if (HasFatalFailure()) return {};
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.002, false);
            if (!frame_generation && m_presents >= 5) break;
            if (frame_generation && !layer_of(m_view).displaySyncEnabled) break;
            if (std::chrono::steady_clock::now() - from > std::chrono::seconds(20)) {
                ADD_FAILURE() << "frame generation never started";
                break;
            }
        }
        const u32 before = m_presents;
        const u32 index = call(36);
        std::vector<std::string> lines;
        const std::array<u32, 12> intervals{0, 0, 1, 1, 0, 2, 0, 1, 3, 0, 0, 1};
        for (usize i = 0; i < intervals.size(); ++i) {
            std::string line = "Present(" + std::to_string(intervals[i]) + ")";
            line += " = " + std::to_string(draw_and_present(intervals[i], i == 4 ? kDoNotWait : 0));
            ++m_presents;
            line += ", test " + std::to_string(call(8, {0, kPresentTest}));
            line += ", buffer +" + std::to_string((call(36) + 3 - index) % 3);
            const GuestAddr keep = m_next;
            const GuestAddr stats = put(std::array<u64, 4>{});
            line += ", GetLastPresentCount " + std::to_string(call(17, {stats}));
            line += " +" + std::to_string(memory.read_u32(stats).value() - before);
            // DXGI_FRAME_STATISTICS: the count, the refresh the frame was
            // shown at, the present refresh and its time.
            line += ", GetFrameStatistics " + std::to_string(call(16, {stats}));
            line += " +" + std::to_string(memory.read_u32(stats).value() - before);
            const u32 shown_at = memory.read_u32(stats + 4).value(), refresh = memory.read_u32(stats + 8).value();
            line += shown_at != 0 && shown_at <= refresh ? ", shown" : ", not shown";
            settle();
            if (HasFatalFailure()) return {};
            line += ", latency object +" + std::to_string(m_released - static_cast<i32>(before));
            lines.push_back(line);
            m_next = keep;
        }
        (void)call(2);  // Release
        m_presents = 0;
        m_released = 0;
        return lines;
    }

    static constexpr u32 kWidth = 640, kHeight = 360;
    NSView* m_view = nil;
    GuestAddr m_chain{0};
    std::atomic<i32> m_released{0};
    u32 m_presents{0}, m_drawn{0};
};

TEST_F(D3D11FrameGeneration, TheProgramSeesNoDifference) {
    @autoreleasepool {
        const std::vector<std::string> without = answers(false);
        ASSERT_FALSE(HasFailure());
        const std::vector<std::string> with = answers(true);
        EXPECT_EQ(with, without);
        EXPECT_EQ(answers(false), without) << "off again";
    }
}

}  // namespace
}  // namespace vitreo::winapi::d3d11_test
