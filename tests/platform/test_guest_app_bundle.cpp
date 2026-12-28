// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_guest_app_bundle.cpp
/// @brief Guest bundle Info.plist (Game Mode keys) and the learned game marker.

#include "platform/macos/guest_app_bundle.hpp"

#include <gtest/gtest.h>
#include <unistd.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

using namespace vitreo::platform;
namespace fs = std::filesystem;

namespace {

GuestBundlePlist base() {
    GuestBundlePlist p;
    p.display_name = "Factory <Game> & Co";
    p.executable = "FactoryGame";
    p.identifier = "dev.vitreo.guest.v2.0123456789abcdef";
    p.icon_file = "AppIcon.icns";
    return p;
}

bool has(const std::string& text, const std::string& needle) {
    return text.find(needle) != std::string::npos;
}

std::string read(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in),
                       std::istreambuf_iterator<char>());
}

}  // namespace

TEST(GuestAppBundle, PlainPlistHasNoGameKeys) {
    const std::string text = guest_bundle_info_plist(base());
    EXPECT_TRUE(has(text, "<key>CFBundleExecutable</key><string>FactoryGame</string>"));
    EXPECT_TRUE(has(text, "Factory &lt;Game&gt; &amp; Co"));
    EXPECT_TRUE(has(text, "<key>CFBundleIconFile</key><string>AppIcon.icns</string>"));
    EXPECT_FALSE(has(text, "LSApplicationCategoryType"));
    EXPECT_FALSE(has(text, "LSSupportsGameMode"));
    EXPECT_FALSE(has(text, "LSUIElement"));
    EXPECT_TRUE(has(text, "</dict></plist>\n"));
}

TEST(GuestAppBundle, GamePlistDeclaresCategoryAndGameMode) {
    auto p = base();
    p.game = true;
    const std::string text = guest_bundle_info_plist(p);
    EXPECT_TRUE(has(text, "<key>LSApplicationCategoryType</key>"
                          "<string>public.app-category.games</string>"));
    EXPECT_TRUE(has(text, "<key>LSSupportsGameMode</key><true/>"));
    EXPECT_TRUE(has(text, "<key>GCSupportsGameMode</key><true/>"));
}

TEST(GuestAppBundle, AccessoryIsAgentUnlessGame) {
    auto p = base();
    p.accessory = true;
    EXPECT_TRUE(has(guest_bundle_info_plist(p), "<key>LSUIElement</key><true/>"));
    p.game = true;  // a game is a foreground app
    const std::string game = guest_bundle_info_plist(p);
    EXPECT_FALSE(has(game, "LSUIElement"));
    EXPECT_TRUE(has(game, "public.app-category.games"));
}

TEST(GuestAppBundle, GraphicsRuntimeImports) {
    const std::vector<std::string> d3d12 = {"KERNEL32.dll", "D3D12.dll"};
    const std::vector<std::string> d3d9 = {"user32.dll", "d3d9"};
    const std::vector<std::string> ddraw = {"DDRAW.DLL"};
    const std::vector<std::string> dxgi_only = {"dxgi.dll", "USER32.dll"};
    const std::vector<std::string> gl = {"OPENGL32.dll", "vulkan-1.dll"};
    const std::vector<std::string> near_miss = {"d3d12core.dll", "d3dx9_43.dll",
                                                "d3dcompiler_47.dll"};
    EXPECT_TRUE(imports_name_graphics_runtime(d3d12));
    EXPECT_TRUE(imports_name_graphics_runtime(d3d9));
    EXPECT_TRUE(imports_name_graphics_runtime(ddraw));
    EXPECT_FALSE(imports_name_graphics_runtime(dxgi_only));
    EXPECT_FALSE(imports_name_graphics_runtime(gl));
    EXPECT_FALSE(imports_name_graphics_runtime(near_miss));
    EXPECT_FALSE(imports_name_graphics_runtime({}));
}

TEST(GuestAppBundle, AddingKeysIsIdempotent) {
    const std::string plain = guest_bundle_info_plist(base());
    const std::string once = with_game_mode_keys(plain);
    EXPECT_TRUE(has(once, "public.app-category.games"));
    EXPECT_TRUE(has(once, "</dict></plist>"));
    EXPECT_EQ(with_game_mode_keys(once), once);
    EXPECT_EQ(with_game_mode_keys("not a plist"), "not a plist");
    // A bundle marked by an older build: keys present, agent key still there.
    auto agent = base();
    agent.accessory = true;
    const std::string legacy =
        with_game_mode_keys(guest_bundle_info_plist(agent)) ;
    EXPECT_FALSE(has(legacy, "LSUIElement"));
    std::string stale = guest_bundle_info_plist(agent);
    stale.insert(stale.rfind("</dict>"),
                 "<key>LSApplicationCategoryType</key>"
                 "<string>public.app-category.games</string>\n");
    EXPECT_FALSE(has(with_game_mode_keys(stale), "LSUIElement"));
}

TEST(GuestAppBundle, BundleFromWrapper) {
    EXPECT_EQ(guest_bundle_from_wrapper("/t/abc/Game.app/Contents/MacOS/Game"),
              fs::path("/t/abc/Game.app"));
    EXPECT_TRUE(guest_bundle_from_wrapper("/usr/local/bin/vitreo").empty());
    EXPECT_TRUE(guest_bundle_from_wrapper("/t/Game/Contents/MacOS/Game").empty());
}

TEST(GuestAppBundle, PresentingFullScreenMakesTheRunningGuestAGame) {
    // This test program is no bundle, so only the note can say so.
    EXPECT_FALSE(guest_is_game());
    note_guest_bundle_is_game();
    EXPECT_TRUE(guest_is_game());
}

TEST(GuestAppBundle, MarkWritesMarkerAndKeys) {
    const fs::path root = fs::temp_directory_path() /
                          ("vitreo-gm-test-" + std::to_string(::getpid()));
    const fs::path bundle = root / "Game.app";
    fs::create_directories(bundle / "Contents" / "MacOS");
    {
        std::ofstream out(bundle / "Contents" / "Info.plist");
        auto p = base();
        p.accessory = true;
        out << guest_bundle_info_plist(p);
    }
    EXPECT_FALSE(guest_bundle_has_game_marker(bundle));
    EXPECT_TRUE(mark_guest_bundle_as_game(bundle, false));
    EXPECT_TRUE(guest_bundle_has_game_marker(bundle));
    const std::string plist = read(bundle / "Contents" / "Info.plist");
    EXPECT_TRUE(has(plist, "public.app-category.games"));
    EXPECT_FALSE(has(plist, "LSUIElement"));  // a game is a foreground app
    // Second time: no change, still marked.
    EXPECT_TRUE(mark_guest_bundle_as_game(bundle, false));
    EXPECT_EQ(read(bundle / "Contents" / "Info.plist"), plist);
    EXPECT_FALSE(mark_guest_bundle_as_game(root / "Missing.app", false));
    std::error_code ec;
    fs::remove_all(root, ec);
}
