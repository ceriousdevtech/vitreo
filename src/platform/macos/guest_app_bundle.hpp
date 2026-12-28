// SPDX-License-Identifier: LGPL-2.1-only
#pragma once
/// @file guest_app_bundle.hpp
/// @brief The generated macOS app bundle a guest runs as: its Info.plist, and
///        whether it declares itself a game (Game Mode).
///
/// macOS turns Game Mode on for the frontmost app in native full screen when
/// the app's Info.plist says it is a game: LSApplicationCategoryType names
/// public.app-category.games (or a games subcategory), and LSSupportsGameMode
/// (macOS 26) / GCSupportsGameMode (macOS 14) are true. The keys are read
/// from the bundle of the process itself; a child process does not inherit
/// them from its parent's bundle (Apple DTS, developer forums thread 787774).
///
/// Vitreo decides "game" without knowing the title:
///  - the guest executable imports a Direct3D / DirectDraw runtime, or
///  - an earlier run of the same bundle presented a GPU swap chain in a window
///    that covered a monitor (exclusive or borderless full screen): the
///    windowing layer drops a marker file into the bundle
///    (note_guest_bundle_is_game), and every later launch keeps the keys.
///    An executable that loads its Direct3D code from a DLL of its own, or a
///    launcher stub, imports no graphics DLL, so the marker is what reaches it.
/// VITREO_GAME_MODE=0 turns both off.

#include <filesystem>
#include <span>
#include <string>
#include <string_view>

namespace vitreo::platform {

/// Everything the guest bundle's Info.plist says. Strings are raw (not
/// XML-escaped).
struct GuestBundlePlist {
    std::string display_name;
    std::string executable;
    std::string identifier;
    /// The icon file in Contents/Resources (CFBundleIconFile), or empty.
    std::string icon_file;
    /// LSUIElement: an agent app with no startup Dock tile (a child process
    /// whose windowing promotes it when a visible window asks for it).
    bool accessory = false;
    /// Declare the app a game: LSApplicationCategoryType games, Game Mode
    /// keys. A game is a foreground app, so it is never an agent.
    bool game = false;
};

/// The Info.plist text of a guest bundle.
[[nodiscard]] std::string guest_bundle_info_plist(const GuestBundlePlist& plist);

/// `text` with XML's five special characters escaped.
[[nodiscard]] std::string plist_xml_escape(std::string_view text);

/// True when one of `dll_names` (any case, with or without ".dll") is a
/// Direct3D or DirectDraw runtime a guest presents frames through:
/// d3d8, d3d9, d3d10, d3d10_1, d3d11, d3d12, ddraw. DXGI alone, OpenGL and
/// Vulkan are not: tools import them only to enumerate adapters or to query
/// the driver.
[[nodiscard]] bool imports_name_graphics_runtime(
    std::span<const std::string> dll_names) noexcept;

/// Name of the marker file in <bundle>/Contents that records "this bundle's
/// guest presented full screen through a GPU swap chain".
inline constexpr std::string_view kGuestGameMarkerName = "VitreoGame";

/// <X.app> for a wrapper executable <X.app>/Contents/MacOS/X; empty when the
/// path does not have that shape.
[[nodiscard]] std::filesystem::path guest_bundle_from_wrapper(
    const std::filesystem::path& wrapper);

/// Whether `bundle` carries the game marker.
[[nodiscard]] bool guest_bundle_has_game_marker(const std::filesystem::path& bundle);

/// The running guest is a game (it presents full screen through a GPU swap
/// chain). Once per process, off the calling thread: writes the marker into
/// the bundle named by VITREO_MACOS_APP_WRAPPER, rewrites its Info.plist with
/// the game keys if they are missing, and asks Launch Services to re-read the
/// bundle. No-op without a wrapper bundle. The caller checks VITREO_GAME_MODE
/// (switches::runtime_shared::game_mode; vitreo_base sits above this module).
void note_guest_bundle_is_game();

/// Whether this process declares itself a game: its bundle carries the game
/// keys, or note_guest_bundle_is_game has been called. Programs behind it with
/// nothing on the screen then make room (ipc::WindowActivity::Background).
[[nodiscard]] bool guest_is_game();

/// Synchronous body of note_guest_bundle_is_game for a known bundle; returns
/// true when the marker exists afterwards. Exposed for tests.
bool mark_guest_bundle_as_game(const std::filesystem::path& bundle,
                               bool register_with_launch_services);

/// `plist` with the game keys added and LSUIElement removed (a game is a
/// foreground app). Unchanged when already so, or when the text has no
/// closing dict.
[[nodiscard]] std::string with_game_mode_keys(std::string_view plist);

/// Ask Launch Services to re-read the bundle (LSRegisterURL, forced).
void register_guest_bundle(const std::filesystem::path& bundle);

}  // namespace vitreo::platform
