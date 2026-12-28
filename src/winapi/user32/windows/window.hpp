#pragma once
/// @file window.hpp
/// @brief CreateWindowExW/DestroyWindow implementation (WIN32-051)

#include <vitreo/common.hpp>
#include <functional>
#include "winapi/core/thunk_registry.hpp"
#include "winapi/user32/classes/window_class.hpp"
#include "winapi/user32/windows/thread_scratch.hpp"
#include "windowing/model/hwnd_manager.hpp"
#include "windowing/cocoa/cocoa_bridge.hpp"
#include "windowing/messages/message_queue.hpp"
#include "windowing/messages/message_types.hpp"
#include "winapi/fwd.hpp"

namespace vitreo::winapi::inline user32 {

class PaintingManager;
constexpr i32 CW_USEDEFAULT = static_cast<i32>(0x80000000);

// Scratch region for the structures CreateWindowEx passes to a window
// procedure (CREATESTRUCT, MINMAXINFO, NCCALCSIZE, WINDOWPOS). Threads create
// windows at the same time, so each has its own ThreadBlock: 512 of them.
static constexpr GuestAddr USER32_CREATESTRUCT_BASE = 0x5D700000;
static constexpr u32       USER32_CREATESTRUCT_SIZE = 512 * ThreadBlock::kBlockSize;

// Scratch region for WINDOWPOS passed to WM_WINDOWPOSCHANGING/CHANGED.
// One ThreadBlock per thread: on Windows the structure is on the caller's
// stack, so placements on two threads never see each other's. Nested calls
// on one thread save and restore the block.
static constexpr GuestAddr USER32_WINDOWPOS_BASE = 0x5D701000;
static constexpr u32       USER32_WINDOWPOS_SIZE = 512 * ThreadBlock::kBlockSize;

/// Callback for synchronous message send (WM_NCCREATE/WM_CREATE)
/// Signature: (hwnd, msg, wParam, lParam, wndproc) -> LRESULT
using WndProcCallback = std::function<u64(windowing::HWND, u32, u64, u64, u64)>;

/// Callback invoked when CreateWindowEx needs to auto-load a menu from
/// the WNDCLASS lpszMenuName.  Signature: (hwnd, menu_name)
using MenuLoadCallback = std::function<void(windowing::HWND, const std::wstring&)>;
/// Attaches CreateWindowEx's hMenu to a new top-level window: (hwnd, hmenu)
using MenuAttachCallback = std::function<void(windowing::HWND, u64)>;
using WindowLifecycleCallback =
    std::function<void(bool, windowing::HWND)>;
using WindowActivationCallback = std::function<void(windowing::HWND)>;
/// WH_CBT HCBT_CREATEWND: (hwnd, guest CREATESTRUCT) -> true to let the
/// creation go on, false when a hook procedure vetoed it.
using CbtCreateCallback = std::function<bool(windowing::HWND, GuestAddr)>;

/// The window-position engine (User32ExtManager) that CreateWindowEx and
/// DestroyWindow hand their show / state changes to, so they produce the same
/// WM_SHOWWINDOW / WM_WINDOWPOS* / activation sequence as ShowWindow and
/// SetWindowPos (measured, s1win_msgseq2_probe create_* / destroy_*).
struct WindowOps {
    /// ShowWindow(hwnd, cmd).
    std::function<u64(windowing::HWND, int)> show;
    /// SetWindowPos with the caller's flags (HWND_TOP insert-after).
    std::function<void(windowing::HWND, i32, i32, i32, i32, u32)> set_pos;
    /// Apply WS_MINIMIZE / WS_MAXIMIZE given at creation.
    std::function<void(windowing::HWND, bool /*minimize*/)> initial_state;
};

class WindowManager {
public:
    WindowManager(
        windowing::HwndManager& hwnd_mgr,
        WindowClassManager& class_mgr,
        windowing::CocoaBridge& bridge,
        windowing::MessageQueue& queue
    );

    bool initialize_system_control(Marshaler& m, windowing::HWND hwnd,
                                   std::wstring_view base_class, u64 create_struct, bool ansi);

    /// Set callback for synchronous WndProc dispatch during window creation
    void set_wndproc_callback(WndProcCallback cb) { m_wndproc_callback = std::move(cb); }

    /// Set callback for auto-loading a menu from a WNDCLASS lpszMenuName
    void set_menu_load_callback(MenuLoadCallback cb) { m_menu_load_callback = std::move(cb); }
    /// Set callback for giving a new top-level window its hMenu argument
    void set_menu_attach_callback(MenuAttachCallback cb) { m_menu_attach_callback = std::move(cb); }
    void set_lifecycle_callback(WindowLifecycleCallback cb) {
        m_lifecycle_callback = std::move(cb);
    }
    void set_activation_callback(WindowActivationCallback cb) {
        m_activation_callback = std::move(cb);
    }
    /// Sink for the WinEvents window lifetime raises (EVENT_OBJECT_CREATE /
    /// DESTROY / NAMECHANGE; tools/oracle_probe/winevent_sequence_probe).
    void set_win_event_callback(std::function<void(u32, windowing::HWND)> cb) {
        m_win_event_callback = std::move(cb);
    }
    void raise_win_event(u32 event, windowing::HWND hwnd) const {
        if (m_win_event_callback) m_win_event_callback(event, hwnd);
    }
    /// Called before WM_DESTROY so activation and focus leave the window
    /// while it is still valid.
    void set_destroy_activation_callback(WindowActivationCallback cb) {
        m_destroy_activation_callback = std::move(cb);
    }
    /// Called with the windows of a thread that has ended, before they are
    /// freed, so activation and focus leave them.
    void set_thread_windows_callback(
        std::function<void(const std::vector<windowing::HWND>&)> cb) {
        m_thread_windows_callback = std::move(cb);
    }
    /// Called for every window after WM_NCDESTROY, before its HWND is freed.
    void set_destroyed_callback(std::function<void(windowing::HWND)> cb) {
        m_destroyed_callback = std::move(cb);
    }
    void set_cbt_create_callback(CbtCreateCallback cb) {
        m_cbt_create_callback = std::move(cb);
    }
    void set_painting_manager(PaintingManager* mgr) {
        m_paint_mgr = mgr;
    }

    void set_createstruct_scratch(GuestAddr address, u32 bytes = ThreadBlock::kBlockSize) {
        m_createstruct_scratch.configure(address, bytes);
    }
    void set_window_ops(WindowOps ops) { m_ops = std::move(ops); }

    /// IsMenu: CreateWindowEx rejects a non-child window's hMenu that is not a
    /// menu handle with ERROR_INVALID_MENU_HANDLE (measured,
    /// s1win_style_probe create_popup_bad_menu).
    void set_menu_validator(std::function<bool(u64)> fn) { m_menu_validator = std::move(fn); }

    /// Child layered windows need a manifest that targets Windows 8 or later
    /// (Learn: Window Features, "Layered Windows").
    void set_child_layered_allowed(bool allowed) { m_child_layered_allowed = allowed; }

    /// CreateWindowExW core logic
    /// Returns HWND or NULL_HWND on failure
    /// marshaler_ptr: if non-null, used to write CREATESTRUCT to guest scratch memory
    windowing::HWND create_window(
        u32 ex_style,
        std::wstring_view class_name,
        std::wstring_view window_name,
        u32 style,
        i32 x, i32 y,
        i32 width, i32 height,
        windowing::HWND parent,
        u64 menu,
        u64 hinstance,
        u64 param,        // lpCreateParams
        GuestAddr cls_guest_ptr  = 0,  // original guest class name ptr (for CREATESTRUCT)
        GuestAddr name_guest_ptr = 0,  // original guest window name ptr (for CREATESTRUCT)
        Marshaler* marshaler = nullptr, // caller-owned; survives nested/concurrent creates
        bool ansi_api = false          // CreateWindowExA: charset of a system-class window
    );

    /// DestroyWindow core logic
    bool destroy_window(windowing::HWND hwnd);

    /// The windows of a thread that has ended: "If a thread is terminated, the
    /// system destroys its windows" without calling their procedures.
    void destroy_thread_windows(u32 thread_id);

private:
    windowing::HwndManager& m_hwnd_mgr;
    WindowClassManager& m_class_mgr;
    windowing::CocoaBridge& m_bridge;
    windowing::MessageQueue& m_queue;
    WndProcCallback m_wndproc_callback;
    MenuLoadCallback m_menu_load_callback;
    MenuAttachCallback m_menu_attach_callback;
    WindowLifecycleCallback m_lifecycle_callback;
    WindowActivationCallback m_activation_callback;
    WindowActivationCallback m_destroy_activation_callback;
    PaintingManager* m_paint_mgr{nullptr};
    ThreadBlock m_createstruct_scratch;
    std::function<bool(u64)> m_menu_validator;
    bool m_child_layered_allowed{true};
    std::function<void(windowing::HWND)> m_destroyed_callback;
    std::function<void(const std::vector<windowing::HWND>&)>
        m_thread_windows_callback;
    CbtCreateCallback m_cbt_create_callback;
    WindowOps m_ops;
    std::function<void(u32, windowing::HWND)> m_win_event_callback;

    /// Sends WM_PARENTNOTIFY(event) for @p hwnd to its parent and every
    /// ancestor while the window it concerns is a child without
    /// WS_EX_NOPARENTNOTIFY (Learn: WM_PARENTNOTIFY).
    void send_parent_notify(windowing::HWND hwnd, u32 event);
    /// DestroyWindow's teardown of @p hwnd and its descendants, after the
    /// top-level call has hidden it and destroyed its owned windows.
    void destroy_tree(windowing::HWND hwnd);
    /// WM_NCDESTROY to every window below @p root and then to it, each freed
    /// after its own.
    void free_tree(windowing::HWND root);
    /// Free the native object, the state kept per window and the HWND.
    void free_window(windowing::HWND hwnd);

    /// The steps of create_window, in the order it runs them (window.cpp).
    /// A step returning false means CreateWindowEx fails: it has set the
    /// last error and undone what that failure undoes.
    struct CreateContext;
    bool create_resolve_class(CreateContext& ctx);
    bool create_resolve_parent_and_styles(CreateContext& ctx);
    void create_build_window_data(CreateContext& ctx);
    void create_native_backing(CreateContext& ctx);
    bool create_call_cbt_hook(CreateContext& ctx, i32 raw_x, i32 raw_y,
                              i32 raw_w, i32 raw_h);
    bool create_send_getminmaxinfo(CreateContext& ctx);
    bool create_send_nccreate(CreateContext& ctx);
    bool create_send_nccalcsize(CreateContext& ctx);
    bool create_send_create(CreateContext& ctx);
    bool create_finish_with_window_ops(CreateContext& ctx);
    void create_show_without_window_ops(CreateContext& ctx);

    // Write CREATESTRUCT to guest scratch memory, return guest addr or 0
    GuestAddr write_createstruct(Marshaler* marshaler, u32 ex_style, const std::wstring& class_name,
                                  const std::wstring& window_name, u32 style,
                                  i32 x, i32 y, i32 w, i32 h,
                                  windowing::HWND parent, u64 menu, u64 hinstance,
                                  u64 param, GuestAddr cls_ptr, GuestAddr name_ptr);

    // Resolve CW_USEDEFAULT to actual values.  Only overlapped windows get
    // system-chosen placement; pop-up and child windows resolve it to zero.
    void resolve_defaults(i32& x, i32& y, i32& w, i32& h,
                          bool overlapped) const;
};

// Thunks
void impl_CreateWindowExW(Marshaler& m, WindowManager& wm);
void impl_DestroyWindow(Marshaler& m, WindowManager& wm);

[[nodiscard]] DllExports make_window_exports(WindowManager& wm);

} // namespace vitreo::winapi::user32
