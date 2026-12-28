/// @file test_window_presentation.cpp
/// @brief Table-driven Win32 → Cocoa presentation classifier tests.

#include <gtest/gtest.h>
#include <windowing/cocoa/window_presentation.hpp>
#include <windowing/model/window_types.hpp>

using namespace vitreo::windowing;

namespace {

PresentationSignals sig() { return {}; }

PresentationRecipe recipe(PresentationSignals s) {
    return make_presentation_recipe(s);
}

} // namespace

TEST(WindowPresentationTest, MessageOnlyHasNoHost) {
    auto s = sig();
    s.is_message_only = true;
    s.style = WS::OVERLAPPEDWINDOW;
    const auto r = recipe(s);
    EXPECT_EQ(r.kind, WindowPresentationKind::MessageOnly);
    EXPECT_EQ(r.host, PresentationHost::None);
    EXPECT_EQ(r.chrome, PresentationChrome::None);
    EXPECT_FALSE(r.dock_tile);
    EXPECT_FALSE(r.space_fullscreen);
}

TEST(WindowPresentationTest, BorderlessGpuMonitorWindowUsesSpace) {
    auto s = sig();
    s.style = WS::POPUP | WS::VISIBLE;
    const Rect monitor{1920, 0, 4480, 1440};
    EXPECT_TRUE(presentation_is_borderless_fullscreen(s, true, monitor, monitor));
    EXPECT_FALSE(presentation_is_borderless_fullscreen(s, false, monitor, monitor));
    EXPECT_FALSE(presentation_is_borderless_fullscreen(
        s, true, Rect{1920, 0, 3200, 720}, monitor));
    s.has_owner = true;
    EXPECT_FALSE(presentation_is_borderless_fullscreen(s, true, monitor, monitor));
    s.has_owner = false;
    s.owns_other_toplevels = true;
    EXPECT_FALSE(presentation_is_borderless_fullscreen(s, true, monitor, monitor));
    s.owns_other_toplevels = false;
    s.ex_style = WS_EX::TOOLWINDOW;
    EXPECT_FALSE(presentation_is_borderless_fullscreen(s, true, monitor, monitor));
    s.ex_style = 0;
    s.style = WS::OVERLAPPEDWINDOW;
    EXPECT_FALSE(presentation_is_borderless_fullscreen(s, true, monitor, monitor));
    s.client_drawn_frame = true;
    EXPECT_TRUE(presentation_is_borderless_fullscreen(s, true, monitor, monitor));
}

// A game that keeps its picture's shape on a screen of another shape makes its
// borderless window as wide (or as high) as the monitor and centers it. The
// rest of the screen is meant to be black: that is a full-screen window too.
TEST(WindowPresentationTest, BorderlessWindowCenteredAcrossTheMonitorUsesSpace) {
    auto s = sig();
    s.style = WS::POPUP | WS::VISIBLE;
    const auto space = [&](const Rect& client, const Rect& monitor) {
        // Once a style change has sent WM_NCCALCSIZE, a window that is all
        // client area counts as one that draws its own frame.
        s.client_drawn_frame = false;
        const bool created = presentation_is_borderless_fullscreen(s, true, client, monitor);
        s.client_drawn_frame = (s.style & WS::CAPTION) == 0;
        EXPECT_EQ(presentation_is_borderless_fullscreen(s, true, client, monitor), created);
        return created;
    };
    const Rect notebook{0, 0, 1800, 1169};
    EXPECT_TRUE(space({0, 44, 1800, 1124}, notebook)) << "44 above, 45 below";
    EXPECT_TRUE(space({0, 45, 1800, 1125}, notebook)) << "45 above, 44 below";
    EXPECT_FALSE(space({0, 43, 1800, 1123}, notebook)) << "43 above, 46 below";
    EXPECT_FALSE(space({0, 0, 1800, 1080}, notebook)) << "at the top";
    EXPECT_FALSE(space({0, 89, 1800, 1169}, notebook)) << "at the bottom";
    EXPECT_FALSE(space({1, 44, 1800, 1124}, notebook)) << "not the full width";

    // The full height of a wide monitor, here the one on the right.
    const Rect wide{1800, 0, 5240, 1440};
    EXPECT_TRUE(space({2240, 0, 4800, 1440}, wide));
    EXPECT_FALSE(space({1800, 0, 4360, 1440}, wide)) << "at the left edge";
    EXPECT_FALSE(space({2240, 0, 4800, 1440}, notebook)) << "another monitor";

    // Neither a window centered both ways nor a strip across the screen.
    EXPECT_FALSE(space({260, 224, 1540, 944}, notebook));
    EXPECT_FALSE(space({0, 484, 1800, 684}, notebook));
    EXPECT_FALSE(space({0, 584, 1800, 584}, notebook)) << "empty";
    EXPECT_FALSE(space({0, 0, 0, 0}, Rect{0, 0, 0, 0}));

    s.style = WS::OVERLAPPEDWINDOW | WS::VISIBLE;
    EXPECT_FALSE(space({0, 44, 1800, 1124}, notebook)) << "a window with a title bar";
}

// A display mode can be larger than the desktop, up to the panel's pixels. A
// full-screen game that lost the foreground gives the mode back and keeps a
// borderless window of its size, centered on the desktop.
TEST(WindowPresentationTest, BorderlessWindowLargerThanTheMonitorUsesSpace) {
    auto s = sig();
    s.style = WS::POPUP | WS::VISIBLE;
    const auto space = [&](const Rect& client, const Rect& monitor) {
        // Once a style change has sent WM_NCCALCSIZE, a window that is all
        // client area counts as one that draws its own frame.
        s.client_drawn_frame = false;
        const bool created = presentation_is_borderless_fullscreen(s, true, client, monitor);
        s.client_drawn_frame = (s.style & WS::CAPTION) == 0;
        EXPECT_EQ(presentation_is_borderless_fullscreen(s, true, client, monitor), created);
        return created;
    };
    const Rect notebook{0, 0, 1800, 1169};
    EXPECT_TRUE(space({-60, 44, 1860, 1124}, notebook)) << "wider, bars above and below";
    EXPECT_TRUE(space({-380, -135, 2180, 1305}, notebook)) << "2560x1440, 1 pixel lower";
    EXPECT_TRUE(space({-380, -136, 2180, 1304}, notebook));
    EXPECT_TRUE(space({-900, -584, 2700, 1753}, notebook)) << "the panel's pixels";
    EXPECT_TRUE(space({440, -30, 1360, 1199}, notebook)) << "higher, bars at the sides";

    EXPECT_FALSE(space({0, 0, 1920, 1080}, notebook)) << "at the corner";
    EXPECT_FALSE(space({-60, 0, 1860, 1080}, notebook)) << "at the top";
    EXPECT_FALSE(space({-62, 44, 1858, 1124}, notebook)) << "not centered";
    EXPECT_FALSE(space({-380, -100, 2180, 1340}, notebook)) << "not centered";
    EXPECT_FALSE(space({-60, 484, 1860, 684}, notebook)) << "a strip";
    EXPECT_FALSE(space({60, -60, 1860, 1020}, notebook));

    // Across three equal monitors, the middle one included.
    const Rect middle{1920, 0, 3840, 1080};
    EXPECT_FALSE(space({0, 0, 5760, 1080}, middle));
    EXPECT_TRUE(space({1920, 0, 3840, 1080}, middle));

    // A maximized window hangs over the screen by its sizing border, and a
    // window that draws its own frame covers the work area.
    s.style = WS::POPUP | WS::VISIBLE | WS::THICKFRAME;
    EXPECT_FALSE(space({-8, -8, 1808, 1177}, notebook));
    EXPECT_TRUE(space(notebook, notebook));
    s.style = WS::OVERLAPPEDWINDOW | WS::VISIBLE;
    s.client_drawn_frame = true;
    for (const Rect& client : {Rect{-8, -8, 1808, 1177}, Rect{0, 38, 1800, 1131}}) {
        EXPECT_FALSE(presentation_is_borderless_fullscreen(s, true, client, notebook));
    }
    EXPECT_TRUE(presentation_is_borderless_fullscreen(s, true, notebook, notebook));
}

TEST(WindowPresentationTest, OnlyCaptionlessWindowsLaidOutAgainstTheScreenStayUnderTheMenuBar) {
    const Rect monitor{0, 0, 1800, 1169};
    const vitreo::u32 popup = WS::POPUP | WS::VISIBLE;
    EXPECT_TRUE(presentation_is_placed_on_screen(popup, {0, 0, 1280, 720}, monitor));
    EXPECT_TRUE(presentation_is_placed_on_screen(popup, {-60, -15, 1860, 1185}, monitor));
    EXPECT_TRUE(presentation_is_placed_on_screen(popup, {0, 10, 1800, 1022}, monitor));
    // One that draws its own title bar must stay in reach.
    EXPECT_FALSE(presentation_is_placed_on_screen(popup, {40, 10, 1320, 730}, monitor));
    EXPECT_FALSE(presentation_is_placed_on_screen(popup, {0, 10, 1280, 730}, monitor));
    EXPECT_FALSE(presentation_is_placed_on_screen(WS::OVERLAPPEDWINDOW, {0, 0, 1280, 720}, monitor));
    EXPECT_FALSE(presentation_is_placed_on_screen(popup, {0, 0, 1280, 720}, {1800, 0, 5240, 1440}));
}

TEST(WindowPresentationTest, ChildViewStaysAView) {
    auto s = sig();
    s.style = WS::CHILD | WS::VISIBLE;
    const auto r = recipe(s);
    EXPECT_EQ(r.kind, WindowPresentationKind::ChildView);
    EXPECT_EQ(r.host, PresentationHost::View);
    EXPECT_FALSE(r.dock_tile);
    EXPECT_FALSE(r.space_fullscreen);
}

TEST(WindowPresentationTest, MdiChildDoesNotPromote) {
    auto s = sig();
    s.style = WS::CHILD | WS::CAPTION;
    s.ex_style = WS_EX::MDICHILD;
    const auto r = recipe(s);
    EXPECT_EQ(r.kind, WindowPresentationKind::ChildView);
    EXPECT_EQ(r.host, PresentationHost::View);
}

TEST(WindowPresentationTest, OwnedTransientIsNonactivatingPanel) {
    auto s = sig();
    s.style = WS::POPUP;
    s.ex_style = WS_EX::NOACTIVATE | WS_EX::TOOLWINDOW;
    s.has_owner = true;
    const auto r = recipe(s);
    EXPECT_EQ(r.kind, WindowPresentationKind::OwnedTransient);
    EXPECT_EQ(r.host, PresentationHost::Panel);
    EXPECT_EQ(r.chrome, PresentationChrome::Guest);
    EXPECT_FALSE(r.dock_tile);
    EXPECT_FALSE(r.activating);
    EXPECT_FALSE(r.space_fullscreen);
}

TEST(WindowPresentationTest, ToolPaletteHasNoDockUnlessAppWindow) {
    auto s = sig();
    s.style = WS::CAPTION | WS::SYSMENU;
    s.ex_style = WS_EX::TOOLWINDOW;
    auto r = recipe(s);
    EXPECT_EQ(r.kind, WindowPresentationKind::ToolPalette);
    EXPECT_EQ(r.chrome, PresentationChrome::Native);
    EXPECT_FALSE(r.dock_tile);
    EXPECT_FALSE(r.space_fullscreen);

    s.ex_style |= WS_EX::APPWINDOW;
    r = recipe(s);
    EXPECT_EQ(r.kind, WindowPresentationKind::ToolPalette);
    EXPECT_TRUE(r.dock_tile);
}

TEST(WindowPresentationTest, TaskbarIdentityFollowsExtendedStyleAndOwnerRules) {
    // Source: Learn "The Taskbar" / "Extended Window Styles". APPWINDOW
    // forces a visible top-level; NOACTIVATE retains its activation contract.
    struct Row { vitreo::u32 flags; bool unowned; bool owned; };
    const Row rows[] = {
        {0, true, false},
        {WS_EX::TOOLWINDOW, false, false},
        {WS_EX::NOACTIVATE, false, false},
        {WS_EX::TOOLWINDOW | WS_EX::NOACTIVATE, false, false},
        {WS_EX::APPWINDOW, true, true},
        {WS_EX::APPWINDOW | WS_EX::TOOLWINDOW, true, true},
        {WS_EX::APPWINDOW | WS_EX::NOACTIVATE, true, true},
        {WS_EX::APPWINDOW | WS_EX::TOOLWINDOW | WS_EX::NOACTIVATE, true, true},
    };
    for (const auto& row : rows) {
        for (bool owned : {false, true}) {
            auto s = sig();
            s.style = WS::CAPTION | WS::POPUP;
            s.ex_style = row.flags;
            s.has_owner = owned;
            EXPECT_EQ(presentation_has_taskbar_identity(s), owned ? row.owned : row.unowned);
            if ((row.flags & WS_EX::APPWINDOW) != 0) EXPECT_TRUE(recipe(s).dock_tile);
            if ((row.flags & WS_EX::NOACTIVATE) != 0) EXPECT_FALSE(recipe(s).activating);
            s.style |= WS::CHILD;
            EXPECT_FALSE(presentation_has_taskbar_identity(s));
            s.style &= ~WS::CHILD;
            s.is_message_only = true;
            EXPECT_FALSE(presentation_has_taskbar_identity(s));
        }
    }
}

TEST(WindowPresentationTest, StockDialogKeepsNativeChrome) {
    auto s = sig();
    s.style = WS::CAPTION | WS::SYSMENU | WS::POPUP;
    s.is_dialog = true;
    s.has_owner = true;
    const auto r = recipe(s);
    EXPECT_EQ(r.kind, WindowPresentationKind::StockDialog);
    EXPECT_EQ(r.host, PresentationHost::Window);
    EXPECT_EQ(r.chrome, PresentationChrome::Native);
    EXPECT_FALSE(r.dock_tile);
    EXPECT_FALSE(r.space_fullscreen);
    EXPECT_FALSE(r.clear_host);
}

TEST(WindowPresentationTest, WizardPageEmbeds) {
    auto s = sig();
    s.style = WS::POPUP | WS::VISIBLE;
    s.is_dialog = true;
    s.has_owner = true;
    const auto r = recipe(s);
    EXPECT_EQ(r.kind, WindowPresentationKind::WizardPage);
    EXPECT_EQ(r.host, PresentationHost::View);
    EXPECT_FALSE(r.dock_tile);
}

TEST(WindowPresentationTest, CompositionHostDefersToOwned) {
    auto s = sig();
    s.style = WS::POPUP;
    s.owns_other_toplevels = true;
    const auto r = recipe(s);
    EXPECT_EQ(r.kind, WindowPresentationKind::CompositionHost);
    EXPECT_EQ(r.chrome, PresentationChrome::Guest);
    EXPECT_FALSE(r.dock_tile);
    EXPECT_FALSE(r.space_fullscreen);
}

TEST(WindowPresentationTest, SplashSkinIsBorderlessNoDock) {
    auto s = sig();
    s.style = WS::POPUP;
    const auto r = recipe(s);
    EXPECT_EQ(r.kind, WindowPresentationKind::SplashSkin);
    EXPECT_EQ(r.chrome, PresentationChrome::Guest);
    EXPECT_FALSE(r.dock_tile);
    EXPECT_FALSE(r.space_fullscreen);
}

TEST(WindowPresentationTest, LayeredSurfaceIsClearHost) {
    auto s = sig();
    s.style = WS::POPUP;
    s.ex_style = WS_EX::LAYERED;
    const auto r = recipe(s);
    EXPECT_EQ(r.kind, WindowPresentationKind::LayeredSurface);
    EXPECT_TRUE(r.clear_host);
    EXPECT_FALSE(r.shadow);
}

TEST(WindowPresentationTest, GuestOwnedFrameIsSpaceCapable) {
    auto s = sig();
    s.style = WS::POPUP;
    s.client_drawn_frame = true;
    const auto r = recipe(s);
    EXPECT_EQ(r.kind, WindowPresentationKind::GuestOwnedFrame);
    EXPECT_EQ(r.chrome, PresentationChrome::Guest);
    EXPECT_TRUE(r.space_fullscreen);
    EXPECT_TRUE(r.dock_tile);
}

TEST(WindowPresentationTest, StockDocumentIsNativeSpaceAndDock) {
    auto s = sig();
    s.style = WS::OVERLAPPEDWINDOW;
    const auto r = recipe(s);
    EXPECT_EQ(r.kind, WindowPresentationKind::StockDocument);
    EXPECT_EQ(r.chrome, PresentationChrome::Native);
    EXPECT_TRUE(r.dock_tile);
    EXPECT_TRUE(r.space_fullscreen);
    EXPECT_TRUE(r.activating);
    EXPECT_FALSE(r.hide_system_ui);
}

TEST(WindowPresentationTest, ExclusiveFullscreenUsesSpace) {
    auto s = sig();
    s.style = WS::POPUP;
    s.exclusive_fullscreen = true;
    const auto r = recipe(s);
    EXPECT_EQ(r.kind, WindowPresentationKind::ExclusiveFullscreen);
    EXPECT_TRUE(r.space_fullscreen);
    EXPECT_EQ(r.chrome, PresentationChrome::Guest);
    EXPECT_TRUE(r.hide_system_ui);
}

TEST(WindowPresentationTest, TopmostElevatesAnyKind) {
    auto s = sig();
    s.style = WS::OVERLAPPEDWINDOW;
    s.ex_style = WS_EX::TOPMOST;
    const auto r = recipe(s);
    EXPECT_EQ(r.kind, WindowPresentationKind::StockDocument);
    EXPECT_EQ(r.window_level, PresentationLevel::Elevated);
}

TEST(WindowPresentationTest, NoActivateDisablesKey) {
    auto s = sig();
    s.style = WS::OVERLAPPEDWINDOW;
    s.ex_style = WS_EX::NOACTIVATE;
    const auto r = recipe(s);
    EXPECT_FALSE(r.activating);
}

TEST(WindowPresentationTest, ExclusiveDisplayPlacementMapsThroughTheFit) {
    // An 800x600 guest screen fitted onto 2560x1440 is shown 1920x1440 at
    // x 320 (scale 2.4). A full-screen 800x600 dialog covers the fitted
    // image; a 200x100 window at guest (100,50) lands at 320+240, 120.
    ExclusiveDisplayPlacement p{};
    ASSERT_TRUE(exclusive_display_placement({0, 0, 800, 600}, 320, 0, 1920, 1440,
                                            {0, 0, 800, 600}, p));
    EXPECT_DOUBLE_EQ(p.scale, 2.4);
    EXPECT_DOUBLE_EQ(p.left, 320);
    EXPECT_DOUBLE_EQ(p.top, 0);
    EXPECT_DOUBLE_EQ(p.width, 1920);
    EXPECT_DOUBLE_EQ(p.height, 1440);
    ASSERT_TRUE(exclusive_display_placement({0, 0, 800, 600}, 320, 0, 1920, 1440,
                                            {100, 50, 300, 150}, p));
    EXPECT_DOUBLE_EQ(p.left, 320 + 240);
    EXPECT_DOUBLE_EQ(p.top, 120);
    EXPECT_DOUBLE_EQ(p.width, 480);
    EXPECT_DOUBLE_EQ(p.height, 240);
    // No mode, or an empty fit: no placement.
    EXPECT_FALSE(exclusive_display_placement({0, 0, 0, 0}, 0, 0, 100, 100,
                                             {0, 0, 10, 10}, p));
    EXPECT_FALSE(exclusive_display_placement({0, 0, 800, 600}, 0, 0, 0, 0,
                                             {0, 0, 10, 10}, p));
}
