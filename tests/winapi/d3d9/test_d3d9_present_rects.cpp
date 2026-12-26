/// @file test_d3d9_present_rects.cpp
/// @brief Windowed Present / PresentEx / IDirect3DSwapChain9::Present with
///        source and destination rectangles and hDestWindowOverride.
///
/// Learn IDirect3DDevice9::Present: pSourceRect NULL presents "the entire
/// source surface"; pDestRect is "in window client coordinates", NULL fills
/// "the entire client area"; both are clipped ("If the rectangle exceeds
/// ... the rectangle is clipped"); "If necessary, a stretch operation is
/// applied"; hDestWindowOverride names the window "whose client area is
/// taken as the target", NULL the hDeviceWindow.

#include "d3d9_test_fixture.hpp"

#include <winapi/graphics/d3d9/d3d9ex_sdk.hpp>

#include <array>

using namespace vitreo;
using namespace vitreo::winapi;
using vitreo::winapi::d3d9_test::D3D9ManagerTest;
namespace sdk = vitreo::winapi::d3d9::sdk;

namespace {

constexpr usize kDevPresent = 17;
constexpr usize kDevGetSwapChain = 14;
constexpr usize kDevPresentEx = 121;
constexpr usize kChainPresent = 3;

class D3D9PresentRectsTest : public D3D9ManagerTest {
protected:
    static constexpr u32 kChild = 0x00020002;   // child of TEST_HWND
    static constexpr u32 kOther = 0x00030002;   // another top-level window
    static constexpr GuestAddr kSrc = SCRATCH_ADDR + 0xB00;
    static constexpr GuestAddr kDst = SCRATCH_ADDR + 0xB10;

    void SetUp() override {
        D3D9ManagerTest::SetUp();
        mgr_.set_presentation_host_resolver(
            [](u32 hwnd, D3D9Manager::PresentationHost& out) {
                if (hwnd == TEST_HWND) {
                    out = {TEST_HWND, 0, 0, 800, 600, 800, 600};
                    return true;
                }
                if (hwnd == kChild) {
                    out = {TEST_HWND, 100, 50, 800, 600, 320, 240};
                    return true;
                }
                if (hwnd == kOther) {
                    out = {kOther, 0, 0, 400, 300, 400, 300};
                    return true;
                }
                return false;
            });
        mgr_.set_presentation_view_resolver([this](u32 hwnd) -> void* {
            if (hwnd == TEST_HWND) return &native_view_token_;
            if (hwnd == kOther) return &other_view_token_;
            return nullptr;
        });
    }

    void rect(GuestAddr at, i32 l, i32 t, i32 r, i32 b) {
        const std::array<i32, 4> v{l, t, r, b};
        ASSERT_TRUE(memory_.write_bytes(at, reinterpret_cast<const Byte*>(v.data()),
                                        sizeof(v)).is_ok());
    }

    void expect_placed(unsigned rx, unsigned ry, unsigned rw, unsigned rh, int px,
                       int py, unsigned pw, unsigned ph, unsigned cw = 800,
                       unsigned ch = 600) {
        const auto& region = backend_.record.last_present_region;
        const auto& placement = backend_.record.last_present_placement;
        EXPECT_EQ(region.x, rx);
        EXPECT_EQ(region.y, ry);
        EXPECT_EQ(region.width, rw);
        EXPECT_EQ(region.height, rh);
        EXPECT_EQ(placement.x, px);
        EXPECT_EQ(placement.y, py);
        EXPECT_EQ(placement.width, pw);
        EXPECT_EQ(placement.height, ph);
        EXPECT_EQ(placement.client_width, cw);
        EXPECT_EQ(placement.client_height, ch);
    }

    int other_view_token_{0};
};

} // namespace

TEST_F(D3D9PresentRectsTest, NullRectanglesStretchTheWholeBufferOverTheClientArea) {
    const auto [factory, device] = create_device();
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, kDevPresent, {device, 0, 0, 0, 0}), D3D_OK);
    EXPECT_EQ(backend_.record.placed_presents, 1u);
    expect_placed(0, 0, 640, 480, 0, 0, 800, 600);
    EXPECT_EQ(backend_.record.last_present_source, nullptr);
    EXPECT_EQ(backend_.record.last_present_view, &native_view_token_);
}

TEST_F(D3D9PresentRectsTest, SourceRectangleIntoDestinationRectangle) {
    const auto [factory, device] = create_device();
    rect(kSrc, 10, 20, 330, 260);
    rect(kDst, 5, 5, 325, 245);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, kDevPresent,
                     {device, static_cast<u32>(kSrc), static_cast<u32>(kDst), 0, 0}),
              D3D_OK);
    expect_placed(10, 20, 320, 240, 5, 5, 320, 240);
    // A stretch: a quarter of the buffer over the whole client.
    rect(kSrc, 0, 0, 320, 240);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, kDevPresent,
                     {device, static_cast<u32>(kSrc), 0, 0, 0}),
              D3D_OK);
    expect_placed(0, 0, 320, 240, 0, 0, 800, 600);
}

TEST_F(D3D9PresentRectsTest, RectanglesAreClippedKeepingTheStretch) {
    const auto [factory, device] = create_device();
    // Destination left of the client: 100 client pixels at 800/640 = 1.25
    // per source pixel trim 80 source pixels.
    rect(kDst, -100, 0, 700, 600);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, kDevPresent,
                     {device, 0, static_cast<u32>(kDst), 0, 0}),
              D3D_OK);
    expect_placed(80, 0, 560, 480, 0, 0, 700, 600);
    // Source past the buffer's right edge: 60 of 100 source columns lie
    // outside; at 8 client pixels each, 480 client columns go with them.
    rect(kSrc, 600, 0, 700, 480);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, kDevPresent,
                     {device, static_cast<u32>(kSrc), 0, 0, 0}),
              D3D_OK);
    expect_placed(600, 0, 40, 480, 0, 0, 320, 600);
    // Entirely outside: success, nothing shown, still counted.
    const u32 placed = backend_.record.placed_presents;
    rect(kDst, 900, 0, 1000, 100);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, kDevPresent,
                     {device, 0, static_cast<u32>(kDst), 0, 0}),
              D3D_OK);
    EXPECT_EQ(backend_.record.placed_presents, placed);
}

TEST_F(D3D9PresentRectsTest, OverrideWindowChildDrawsAtItsClientPosition) {
    const auto [factory, device] = create_device();
    rect(kDst, 0, 0, 160, 120);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, kDevPresent,
                     {device, 0, static_cast<u32>(kDst), kChild, 0}),
              D3D_OK);
    // The child's client origin is (100, 50) in its host's client area.
    expect_placed(0, 0, 640, 480, 100, 50, 160, 120);
    EXPECT_EQ(backend_.record.last_present_view, &native_view_token_);
    // NULL fills the child's whole client area, not its host's.
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, kDevPresent, {device, 0, 0, kChild, 0}),
              D3D_OK);
    expect_placed(0, 0, 640, 480, 100, 50, 320, 240);
}

TEST_F(D3D9PresentRectsTest, OverrideWindowInAnotherTopLevelUsesItsOwnPresenter) {
    backend_.record.swap_chain_color_targets = true;
    const auto [factory, device] = create_device();
    const u32 chains = backend_.record.swap_chains_created;
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, kDevPresent, {device, 0, 0, kOther, 0}),
              D3D_OK);
    EXPECT_EQ(backend_.record.swap_chains_created, chains + 1);
    EXPECT_EQ(backend_.record.last_present_view, &other_view_token_);
    EXPECT_NE(backend_.record.last_present_source, nullptr);
    expect_placed(0, 0, 640, 480, 0, 0, 400, 300, 400, 300);
    // The presenter is kept for the next present to that window.
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, kDevPresent, {device, 0, 0, kOther, 0}),
              D3D_OK);
    EXPECT_EQ(backend_.record.swap_chains_created, chains + 1);
}

TEST_F(D3D9PresentRectsTest, SwapChainPresentAndPresentExTakeTheSameRectangles) {
    const auto [factory, device] = create_device();
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, kDevGetSwapChain,
                     {device, 0, static_cast<u32>(SCRATCH_ADDR)}),
              D3D_OK);
    const u32 chain = memory_.read_u32(SCRATCH_ADDR).value();
    rect(kSrc, 0, 0, 100, 100);
    rect(kDst, 10, 10, 110, 110);
    ASSERT_EQ(invoke(D3D9InterfaceId::SwapChain, kChainPresent,
                     {chain, static_cast<u32>(kSrc), static_cast<u32>(kDst), 0, 0, 0}),
              D3D_OK);
    expect_placed(0, 0, 100, 100, 10, 10, 100, 100);
    // An unreadable rectangle pointer is an invalid call.
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevPresent,
                     {device, 0x7FFF0000u, 0, 0, 0}),
              D3DERR_INVALIDCALL);
}

TEST_F(D3D9PresentRectsTest, ExDevicePresentExTakesRectanglesExceptWithFlipEx) {
    ASSERT_TRUE(memory_.write_u32(cpu_.gpr.rsp + 4, D3D_SDK_VERSION).is_ok());
    ASSERT_TRUE(memory_.write_u32(cpu_.gpr.rsp + 8, SCRATCH_ADDR + 0x20).is_ok());
    export_named("Direct3DCreate9Ex").handler(marshaler_);
    const u32 factory = memory_.read_u32(SCRATCH_ADDR + 0x20).value();
    write_present_parameters(640, 480);
    ASSERT_TRUE(memory_.write_u32(PRESENT_ADDR + 24, sdk::D3DSWAPEFFECT_COPY).is_ok());
    ASSERT_EQ(invoke_method(20, {factory, 0, 1, TEST_HWND, 0x40,
                                 static_cast<u32>(PRESENT_ADDR), 0,
                                 static_cast<u32>(DEVICE_OUT_ADDR)}),
              D3D_OK);
    const u32 device = memory_.read_u32(DEVICE_OUT_ADDR).value();
    rect(kSrc, 0, 0, 320, 240);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, kDevPresentEx,
                     {device, static_cast<u32>(kSrc), 0, 0, 0, 0}),
              D3D_OK);
    expect_placed(0, 0, 320, 240, 0, 0, 800, 600);

    write_present_parameters(640, 480);
    ASSERT_TRUE(memory_.write_u32(PRESENT_ADDR + 12, 2).is_ok());
    ASSERT_TRUE(memory_.write_u32(PRESENT_ADDR + 24, sdk::D3DSWAPEFFECT_FLIPEX).is_ok());
    ASSERT_EQ(invoke_method(20, {factory, 0, 1, TEST_HWND, 0x40,
                                 static_cast<u32>(PRESENT_ADDR), 0,
                                 static_cast<u32>(DEVICE_OUT_ADDR)}),
              D3D_OK);
    const u32 flip = memory_.read_u32(DEVICE_OUT_ADDR).value();
    // Learn D3DSWAPEFFECT_FLIPEX: the rectangles must be NULL.
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevPresentEx,
                     {flip, static_cast<u32>(kSrc), 0, 0, 0, 0}),
              D3DERR_INVALIDCALL);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, kDevPresentEx, {flip, 0, 0, 0, 0, 0}),
              D3D_OK);
    expect_placed(0, 0, 640, 480, 0, 0, 800, 600);
}
