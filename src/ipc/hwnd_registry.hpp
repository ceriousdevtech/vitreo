// SPDX-License-Identifier: LGPL-2.1-only
/// @file hwnd_registry.hpp
/// @brief Capsule-scoped HWND discovery so peer Vitreo host processes can
///        honor IsWindow / GetDC / GDI present against windows they did not
///        create (required for a browser GPU process to present into a
///        browser-process HWND, including a software renderer).

#pragma once

#include <vitreo/common.hpp>

#include <array>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace vitreo::ipc {

struct HwndRegistryEntry {
    u32 hwnd{0};
    u32 owner_host_pid{0};
    u32 owner_guest_thread_id{0};
    u32 parent_hwnd{0};
    i32 client_w{0};
    i32 client_h{0};
    /// The guest window's WS_VISIBLE state, as the OWNING process knows it.
    ///
    /// A peer that presents into this window needs this: IDXGISwapChain::Present
    /// draws into a window's client area and says nothing about whether the
    /// window is shown (Microsoft Learn). The guest creates popup HWNDs up front and
    /// presents into them while they are still hidden, so treating "a frame
    /// arrived" as "show this window" puts an uninitialised plate on screen.
    ///
    /// Defaults to true so an unpublished or older record behaves exactly as
    /// before: a window is hidden only when a publisher SAYS it is hidden.
    bool visible{true};
    /// PID of the process that hosts an on-screen peer view for this HWND,
    /// or 0 when nobody does.
    ///
    /// A compositing child created by the GPU process is presented into by
    /// that same process, so neither the owner check nor the parent check can
    /// find a transport target -- the parent is GPU-local too. The process
    /// that actually shows the pixels is the one hosting a peer NSView for the
    /// child, and only it knows that. Without publishing it, the frames are
    /// rendered into a detached offscreen view and never reach the screen.
    /// A launcher content pane stayed black for exactly this reason while its
    /// loading window (whose child the browser happened to parent under a
    /// browser-owned HWND) rendered fine.
    u32 present_host_pid{0};
};

enum class ChildOrderAction { Append, Remove, First, Last, After };
struct HwndChildOrder {
    u64 generation{0};
    // Top first within each parent. Handles remain capsule desktop identities.
    std::vector<std::pair<u32,u32>> parent_child;
};
[[nodiscard]] bool hwnd_registry_update_child_order(ChildOrderAction action,
    u32 hwnd, u32 parent, u32 after=0);
[[nodiscard]] std::optional<HwndChildOrder> hwnd_registry_child_order();
[[nodiscard]] std::optional<u64> hwnd_registry_scene_generation();
void hwnd_registry_scene_changed();
/// Failed publication invalidates scene snapshots for this process/capsule.
[[nodiscard]] bool hwnd_registry_scene_publication_ok();

/// Allocate an HWND value unique within the capsule's interactive desktop.
/// Returns zero when no IPC scope is configured or allocation fails.
[[nodiscard]] u32 hwnd_registry_allocate_handle();

/// Allocate one Windows client ID. Process and thread IDs share the kernel
/// CID namespace: the low two bits are clear (the same rule as a kernel
/// handle), 0 is Idle, 4 is System, and every later ID is a multiple of 4.
/// Capsule-wide when VITREO_IPC_SCOPE is set (`runtime/next-cid`); otherwise
/// one process-local counter so a test process cannot hand the same ID to a
/// process and a thread. Returns 0 when the namespace is exhausted or the
/// counter file is damaged -- live IDs are never recycled.
[[nodiscard]] u32 allocate_client_id();

/// Allocate a guest thread ID. Thread IDs are client IDs, so this is
/// allocate_client_id().
[[nodiscard]] u32 allocate_system_thread_id();

/// Windows process ID of this host process. Adopts VITREO_GUEST_PROCESS_ID
/// when the parent reserved one (must be a multiple of 4); otherwise
/// allocates a client ID. Stable for the life of the process.
[[nodiscard]] u32 guest_process_id();

/// Publish or refresh a guest HWND owned by this host process.
/// No-op when VITREO_IPC_SCOPE is unset or arguments are invalid.
/// `class_name` and `title` are UTF-8 and are what makes a SYSTEM-WIDE
/// FindWindow possible; see hwnd_registry_find_window.
///
/// Publish the creator's actual thread identity without a PID remap.
void hwnd_registry_publish(u32 hwnd, i32 client_w, i32 client_h,
                           u32 owner_guest_thread_id = 0,
                           std::string_view class_name = {},
                           std::string_view title = {});

/// Find a published window by class and/or title across every live guest
/// process in the capsule, which is what Win32 FindWindow does -- it searches
/// the desktop, not the caller's process. An empty field matches any value,
/// and both empty returns nullopt (Win32 returns NULL for FindWindow(NULL,
/// NULL)). Comparison is case-insensitive, as Microsoft Learn specifies.
[[nodiscard]] std::optional<HwndRegistryEntry> hwnd_registry_find_window(
    std::string_view class_name, std::string_view title);

/// Change a desktop HWND's parent, including when the caller and child are in
/// different guest processes. Returns the previous parent on success.
[[nodiscard]] std::optional<u32> hwnd_registry_set_parent(u32 hwnd,
                                                          u32 parent_hwnd);

/// Publish a desktop HWND's WS_VISIBLE state so peer processes presenting
/// into it can honour Win32 visibility instead of inferring it from presents.
/// No-op when the HWND is not published.
void hwnd_registry_set_visible(u32 hwnd, bool visible);

/// Record that @p host_pid shows an on-screen peer view for @p hwnd. Pass 0 to
/// clear. Published beside the record like visibility, so a geometry-only
/// publish cannot clobber it.
void hwnd_registry_set_present_host(u32 hwnd, u32 host_pid);

/// One value in a window's shell property store (SHGetPropertyStoreForWindow).
/// Windows keeps these values on the window as text, in insertion order;
/// removing one moves the last value into its slot
/// (tools/oracle_probe/window_propstore_probe64.expected).
struct WindowShellProperty {
    std::array<u8, 16> fmtid{};
    u32 pid{0};
    std::u16string text;
};

/// The shell properties stored on @p hwnd. They are per WINDOW, not per
/// process: a peer process that opens the store sees and changes the same
/// values (probe "peer-store"). Capsule-wide when VITREO_IPC_SCOPE is set,
/// process-local otherwise. Empty when nothing is stored.
[[nodiscard]] std::vector<WindowShellProperty> hwnd_registry_shell_properties(
    u32 hwnd);

/// Edit @p hwnd's shell properties under the store's lock. Returns false when
/// the values could not be read or written back.
bool hwnd_registry_update_shell_properties(
    u32 hwnd, const std::function<void(std::vector<WindowShellProperty>&)>& edit);

/// The desktop's Z order of top-level windows: one list for every process of
/// the capsule, as on Windows (EnumWindows, GetTopWindow(NULL) and
/// GetWindow(GW_HWNDNEXT) walk it across processes).
struct TopLevelBand {
    u32 hwnd{0};
    bool topmost{false};  ///< WS_EX_TOPMOST: above every window without it
};
/// Put `moved` (top first, kept together) at the top of its band
/// (after == 0, HWND_TOP), at the very bottom (1, HWND_BOTTOM), or directly
/// below the window `after`; a window not on the list yet joins it. `bands`
/// carries the topmost state of the caller's windows, which it also updates.
/// False when the list could not be written; true without a capsule scope.
bool hwnd_registry_place_top_level(const std::vector<u32>& moved, u32 after,
                                   const std::vector<TopLevelBand>& bands);
/// The window is no longer a top-level window (destroyed, or a child now).
void hwnd_registry_remove_top_level(u32 hwnd);
/// The live windows of that list, topmost first.
[[nodiscard]] std::vector<u32> hwnd_registry_top_level_order();

/// A SetWinEventHook registration that wants events of other processes
/// (Learn: idProcess 0 receives events from all processes on the desktop).
struct WinEventListener {
    u32 host_pid{0};
    u32 event_min{0}, event_max{0};
    u32 process_id{0};  ///< Windows process ID filter, 0 for every process
    u32 thread_id{0};   ///< Windows thread ID filter, 0 for every thread
    u32 handle{0};      ///< HWINEVENTHOOK, unique within host_pid
};
void hwnd_registry_add_win_event_listener(const WinEventListener& listener);
/// Withdraw this process's registration `handle`.
void hwnd_registry_remove_win_event_listener(u32 handle);
/// Host pids of the live peer processes with a registration that takes
/// `event` raised by guest process `process_id`, thread `thread_id`.
[[nodiscard]] std::vector<u32> hwnd_registry_win_event_peers(u32 event, u32 process_id,
                                                             u32 thread_id);

/// The capsule's foreground window: the top-level window most recently made
/// active by any process of the capsule. GetForegroundWindow (Learn) answers
/// with the foreground window whichever thread or process owns it, so a
/// process with no active window of its own -- one that has not created its
/// window yet -- still sees the window of the process in front.
void hwnd_registry_set_foreground(u32 hwnd);
/// The window hwnd_registry_set_foreground last recorded, while it is still a
/// live published window; nullopt otherwise or outside a capsule scope.
[[nodiscard]] std::optional<u32> hwnd_registry_foreground();

/// The window state USER keeps for every window and answers from whichever
/// process asks: GetWindowLong(GWL_STYLE / GWL_EXSTYLE / GWLP_HINSTANCE /
/// GWLP_ID), GetWindowRect, GetWindowInfo and GetWindowPlacement all work on
/// another process's window (cross_process_find_window_probe). The owning
/// process publishes it; a peer reads it.
struct HwndRegistryAttributes {
    u32 style{0};
    u32 ex_style{0};
    /// Window rectangle in screen coordinates.
    i32 left{0}, top{0}, right{0}, bottom{0};
    /// Restored ("normal") rectangle, as GetWindowPlacement reports it.
    i32 normal_left{0}, normal_top{0}, normal_right{0}, normal_bottom{0};
    /// Client-area origin relative to the window rectangle's origin.
    i32 client_x{0}, client_y{0};
    u64 hinstance{0};
    u32 ctrl_id{0};
    u32 class_style{0};
    /// GWLP_USERDATA, which a peer can read (probe "after owner
    /// SetWindowText ... USERDATA").
    u64 user_data{0};
    /// The window class atom GetWindowInfo reports as atomWindowType.
    u32 class_atom{0};
    bool enabled{true};
    bool minimized{false};
    bool maximized{false};
    bool unicode{true};
    /// The owner declares itself a game to macOS (platform::guest_is_game).
    bool game{false};
    /// The owner hides the pointer over its windows (pointer_told_hidden).
    bool pointer_hidden{false};
};

/// Publish @p hwnd's attributes (owner process). No-op when the HWND has no
/// record or no IPC scope is configured.
void hwnd_registry_set_attributes(u32 hwnd, const HwndRegistryAttributes& attributes);
/// The attributes the owner last published; nullopt when the window is not
/// published, its owner is dead, or it never published any.
[[nodiscard]] std::optional<HwndRegistryAttributes> hwnd_registry_attributes(u32 hwnd);
/// Changes pointer_hidden alone and tells every process that watches the scene.
void hwnd_registry_set_pointer_hidden(u32 hwnd, bool hidden);

/// A published window's class name and title (UTF-8), which GetClassName and
/// GetWindowText answer for a window of another process.
struct HwndRegistryIdentity {
    std::string class_name;
    std::string title;
};
[[nodiscard]] std::optional<HwndRegistryIdentity> hwnd_registry_identity(u32 hwnd);
/// Replace a published window's title (SetWindowText on a top-level window).
/// Unlike hwnd_registry_publish, an empty title is stored as empty.
void hwnd_registry_set_title(u32 hwnd, std::string_view title);

/// Remove a previously published HWND (best-effort). Also drops its shell
/// properties: a destroyed window's store holds nothing (probe
/// "after-destroy").
void hwnd_registry_unpublish(u32 hwnd);

/// Look up a published HWND. Returns nullopt when missing or owner is dead.
[[nodiscard]] std::optional<HwndRegistryEntry> hwnd_registry_lookup(u32 hwnd);

/// Live host pids that own at least one published window, excluding this
/// process. macOS activation is PER PROCESS: a Dock click activates only the
/// app-bundle process, so a capsule whose visible window belongs to a peer
/// (a browser/GPU process split) never comes forward. The caller uses this to
/// activate those peers too.
[[nodiscard]] std::vector<u32> hwnd_registry_live_peer_owners();

/// True when the HWND is published by a live peer (or this process).
[[nodiscard]] bool hwnd_registry_is_window(u32 hwnd);

/// Every live published window in the capsule (all processes, including the
/// caller's own), ordered by HWND. Dead owners' records are reaped.
[[nodiscard]] std::vector<HwndRegistryEntry> hwnd_registry_enumerate();

} // namespace vitreo::ipc
