#pragma once
/// @file def_window_proc.hpp
/// @brief DefWindowProcW default message handling (WIN32-054)

#include <vitreo/common.hpp>
#include "winapi/core/thunk_registry.hpp"
#include "windowing/model/hwnd_manager.hpp"
#include "windowing/messages/message_queue.hpp"
#include "windowing/messages/message_types.hpp"
#include "core/memory/guest_memory.hpp"
#include "winapi/user32/windows/nc_hit_test.hpp"
#include "winapi/user32/windows/thread_scratch.hpp"

#include <functional>
#include <optional>
#include "winapi/fwd.hpp"

namespace vitreo::winapi::inline user32 {
    class MessageSendManager;
    class WindowClassManager;
    class WindowManager;
    class PaintingManager;
    class DialogManager;
}

namespace vitreo::winapi::inline user32 {

// System command values
namespace SC {
    constexpr u64 CLOSE    = 0xF060;
    constexpr u64 SIZE     = 0xF000;
    constexpr u64 MOVE     = 0xF010;
    constexpr u64 MINIMIZE = 0xF020;
    constexpr u64 MAXIMIZE = 0xF030;
    constexpr u64 RESTORE  = 0xF120;
    constexpr u64 VSCROLL  = 0xF070;
    constexpr u64 HSCROLL  = 0xF080;
    constexpr u64 MOUSEMENU = 0xF090;
}

/// DefWindowProc's WM_SYSCOMMAND for a left press on the non-client area
/// (tools/oracle_probe/ncinput_probe.c "nc-" and "sb-" cases): the hit code
/// rides in the low nibble and lParam is the point. 0 means none.
namespace nc_command {
/// WM_NCLBUTTONDOWN, sent at once. SC_SIZE's nibble is WMSZ_LEFT ..
/// WMSZ_BOTTOMRIGHT, ordered as HTLEFT .. HTBOTTOMRIGHT.
[[nodiscard]] constexpr u64 press(u64 hit) noexcept {
    if (HT::is_sizing_border(hit)) return SC::SIZE + (hit - HT::LEFT + 1);
    if (hit == HT::CAPTION) return SC::MOVE | HT::CAPTION;
    if (hit == HT::SYSMENU) return SC::MOUSEMENU | HT::SYSMENU;
    if (hit == HT::VSCROLL) return SC::VSCROLL | HT::VSCROLL;
    if (hit == HT::HSCROLL) return SC::HSCROLL | HT::HSCROLL;
    return 0;
}
/// A caption button released over itself; no hit-code nibble.
[[nodiscard]] constexpr u64 button(u64 hit, bool maximized) noexcept {
    if (hit == HT::CLOSE) return SC::CLOSE;
    if (hit == HT::MINBUTTON) return SC::MINIMIZE;
    if (hit == HT::MAXBUTTON) return maximized ? SC::RESTORE : SC::MAXIMIZE;
    return 0;
}
/// WM_NCLBUTTONDBLCLK; nothing on a caption button.
[[nodiscard]] constexpr u64 double_click(u64 hit, bool maximized) noexcept {
    if (hit == HT::CAPTION) return (maximized ? SC::RESTORE : SC::MAXIMIZE) | HT::CAPTION;
    if (hit == HT::SYSMENU) return SC::CLOSE | HT::SYSMENU;
    return 0;
}
} // namespace nc_command

class DefWindowProcManager {
public:
    using GuestCall = std::function<u64(GuestAddr, const u64*, usize, bool)>;
public:
    /// A window DefWindowProc can act on (local, or the desktop).
    [[nodiscard]] bool window_exists(windowing::HWND hwnd) const {
        return hwnd == windowing::HWND_DESKTOP || m_hwnd_mgr.find(hwnd) != nullptr;
    }
    DefWindowProcManager(
        windowing::HwndManager& hwnd_mgr,
        windowing::MessageQueue& queue,
        GuestMemory& memory
    );

    /// Default window procedure. Returns LRESULT.
    u64 def_window_proc(windowing::HWND hwnd, u32 msg, u64 wParam, u64 lParam);
    /// DefWindowProcA/W as a window procedure calls it: with the caller's
    /// text encoding and bitness, without a thunk frame.
    u64 def_window_proc_as(windowing::HWND hwnd, u32 msg, u64 wParam, u64 lParam,
                           bool ansi, bool is_64bit);

private:
    u64 handle_close(windowing::HWND hwnd);
    u64 handle_nccalcsize(windowing::HWND hwnd, u64 lParam);
    u64 handle_nchittest(windowing::HWND hwnd, u64 lParam);
    u64 handle_nclbuttondown(windowing::HWND hwnd, u64 wParam, u64 lParam);
    u64 handle_nclbuttondblclk(windowing::HWND hwnd, u64 wParam, u64 lParam);
    u64 track_caption_button(windowing::HWND hwnd, u64 hit);
    u64 send_syscommand(windowing::HWND hwnd, u64 command, u64 lParam);
    u64 handle_gettext(windowing::HWND hwnd, u64 wParam, u64 lParam);
    u64 handle_settext(windowing::HWND hwnd, u64 lParam);
    u64 handle_gettextlength(windowing::HWND hwnd);
    u64 handle_erasebkgnd(windowing::HWND hwnd);
    u64 handle_queryopen();
    u64 handle_syscommand(windowing::HWND hwnd, u64 wParam, u64 lParam);
    u64 handle_paint(windowing::HWND hwnd);
    u64 handle_setcursor(windowing::HWND hwnd, u64 wParam, u64 lParam);
    u64 handle_windowposchanging(windowing::HWND hwnd, u64 lParam);
    u64 handle_windowposchanged(windowing::HWND hwnd, u64 lParam);

    windowing::HwndManager& m_hwnd_mgr;
    windowing::MessageQueue& m_queue;
    GuestMemory& m_memory;
    GdiManager* m_gdi_mgr = nullptr;
    WindowClassManager* m_wclass_mgr = nullptr;
    WindowManager* m_window_mgr = nullptr;
    PaintingManager* m_paint_mgr = nullptr;
    MessageSendManager* m_msgsend_mgr = nullptr;
    ThreadBlock m_windowpos_scratch;
    bool m_is_64bit = false;
    /// Applies a guest HCURSOR (0 hides) to the host cursor.
    std::function<void(u32 hcursor)> m_apply_cursor;
    /// LoadCursor(NULL, IDC_*): the system cursor handle for an IDC_* id.
    std::function<u32(u32 idc)> m_system_cursor;
    std::function<void(windowing::HWND, int)> m_syscommand_show;
    std::function<bool(windowing::HWND)> m_begin_window_drag;
    std::function<bool(windowing::HWND, u32)> m_begin_window_resize;
    std::function<std::optional<windowing::Point>(windowing::HWND)> m_track_nc_button;
    std::function<void(windowing::HWND, bool, windowing::Point)> m_track_nc_scroll;
    std::function<void()> m_cancel_mouse_mode;
    std::function<void(windowing::HWND)> m_focus_window;
    std::function<windowing::Rect()> m_virtual_screen;
    std::function<void(windowing::HWND, bool)> m_dialog_activate;
    DialogManager* m_dialog_mgr = nullptr;
    GuestCall m_guest_call;
    /// DefWindowProc WM_CTLCOLOR* defaults (measured defdlgproc_probe).
    u64 default_control_color(u32 msg, u64 hdc);
    u64 dialog_erase_background(windowing::HWND hwnd, u64 hdc);
    u64 handle_seticon(windowing::HWND hwnd, u64 wParam, u64 lParam);
    u64 handle_geticon(windowing::HWND hwnd, u64 wParam);
    u64 dialog_close(windowing::HWND hwnd);
    u64 dialog_get_default_id(windowing::HWND hwnd);
    u64 dialog_set_default_id(windowing::HWND hwnd, u32 id);
    std::function<void(windowing::HWND, const std::wstring&)> m_display_text;

    // Track if a DestroyWindow was triggered (for testing)
    bool m_destroy_triggered = false;
public:
    void set_is_64bit(bool value) { m_is_64bit = value; }
    bool was_destroy_triggered() const { return m_destroy_triggered; }
    void reset_destroy_flag() { m_destroy_triggered = false; }

    void set_gdi_manager(GdiManager* mgr) { m_gdi_mgr = mgr; }
    void set_wclass_manager(WindowClassManager* mgr) { m_wclass_mgr = mgr; }
    void set_window_manager(WindowManager* mgr) { m_window_mgr = mgr; }
    void set_paint_manager(PaintingManager* mgr) { m_paint_mgr = mgr; }
    void set_message_send_manager(MessageSendManager* mgr) {
        m_msgsend_mgr = mgr;
    }
    void set_windowpos_scratch(GuestAddr address, u32 bytes = ThreadBlock::kBlockSize) {
        m_windowpos_scratch.configure(address, bytes);
    }
    void set_apply_cursor(std::function<void(u32 hcursor)> fn) {
        m_apply_cursor = std::move(fn);
    }
    void set_system_cursor(std::function<u32(u32 idc)> fn) {
        m_system_cursor = std::move(fn);
    }
    /// DefWindowProc WM_SYSCOMMAND SC_RESTORE/SC_MINIMIZE/SC_MAXIMIZE
    /// (Learn: DefWindowProc carries out the predefined window-menu actions).
    void set_syscommand_show(std::function<void(windowing::HWND, int)> fn) {
        m_syscommand_show = std::move(fn);
    }

    /// Begin a user-driven window move for @p hwnd. Returns true when the
    /// host took ownership of the drag.
    /// Host hook for an interactive resize. `edge` is the HT sizing code
    /// (HT::LEFT .. HT::BOTTOMRIGHT) that names which border is being pulled.
    void set_begin_window_resize(
        std::function<bool(windowing::HWND, u32)> fn) {
        m_begin_window_resize = std::move(fn);
    }
    void set_begin_window_drag(std::function<bool(windowing::HWND)> fn) {
        m_begin_window_drag = std::move(fn);
    }
    /// The caption-button press loop: holds the mouse capture for @p hwnd
    /// until the left button comes up and returns that screen point, or
    /// nullopt when the capture was lost first.
    void set_track_nc_button(
        std::function<std::optional<windowing::Point>(windowing::HWND)> fn) {
        m_track_nc_button = std::move(fn);
    }
    void set_track_nc_scroll(std::function<void(windowing::HWND, bool, windowing::Point)> fn) {
        m_track_nc_scroll = std::move(fn);
    }
    void set_cancel_mouse_mode(std::function<void()> fn) {
        m_cancel_mouse_mode = std::move(fn);
    }
    /// SetFocus for DefWindowProc WM_ACTIVATE.
    void set_focus_window(std::function<void(windowing::HWND)> fn) {
        m_focus_window = std::move(fn);
    }
    /// The virtual screen, which limits a window's size (ptMaxTrackSize).
    void set_virtual_screen(std::function<windowing::Rect()> fn) {
        m_virtual_screen = std::move(fn);
    }
    /// DefDlgProc WM_ACTIVATE focus save/restore (hwnd, activating).
    /// The dialog manager (WM_NEXTDLGCTL, WM_SETFOCUS, the default push
    /// button's BM_SETSTYLE for DM_SETDEFID).
    void set_dialog_manager(DialogManager* mgr) { m_dialog_mgr = mgr; }
    void set_dialog_activate(std::function<void(windowing::HWND, bool)> fn) {
        m_dialog_activate = std::move(fn);
    }
    /// DefWindowProc WM_SETTEXT "sets and displays the window text" (Learn):
    /// pushes the new text to the host title bar / control.
    void set_display_text(
        std::function<void(windowing::HWND, const std::wstring&)> fn) {
        m_display_text = std::move(fn);
    }
    /// DefDlgProc: the dialog-specific defaults, then DefWindowProc.
    u64 def_dlg_proc(windowing::HWND hwnd, u32 msg, u64 wParam, u64 lParam);

    /// Calls guest code (the DLGPROC a dialog's window procedure calls).
    void set_guest_call(GuestCall call) { m_guest_call = std::move(call); }
    /// The predefined dialog window procedure around @p dlgproc (Learn
    /// DLGPROC, "Dialog Box Default Message Processing"; measured
    /// defdlgproc_probe): DWLP_MSGRESULT is cleared, the DLGPROC is called; a
    /// nonzero result returns DWLP_MSGRESULT, except for the messages whose
    /// value is the DLGPROC's own (is_direct_dialog_result); zero runs the
    /// default dialog processing.
    u64 dialog_procedure(windowing::HWND hwnd, u32 msg, u64 wParam, u64 lParam,
                         GuestAddr dlgproc);
    /// The dialog's own window procedure when that is the predefined one
    /// (wndproc == DWLP_DLGPROC): dialog_procedure with the message in the
    /// window's character set, ANSI for a window that is not Unicode
    /// (IsWindowUnicode; dialog_private_class_probe unicode_*).
    u64 predefined_dialog_procedure(windowing::HWND hwnd, u32 msg, u64 wParam, u64 lParam,
                                    GuestAddr dlgproc);
    /// WM_CHARTOITEM, WM_COMPAREITEM, WM_CTLCOLOR*, WM_INITDIALOG,
    /// WM_QUERYDRAGICON, WM_VKEYTOITEM (Learn DLGPROC return value).
    [[nodiscard]] static bool is_direct_dialog_result(u32 msg) noexcept;
    /// The DLGPROC a guest's own DefDlgProc call runs first: DWLP_DLGPROC of
    /// a dialog whose window procedure is another one, else 0.
    [[nodiscard]] GuestAddr dialog_dlgproc_for_def_dlg_proc(windowing::HWND hwnd) const;

};

// Thunks
void impl_DefWindowProcW(Marshaler& m, DefWindowProcManager& dwp);
void impl_DefWindowProcA(Marshaler& m, DefWindowProcManager& dwp);

[[nodiscard]] DllExports make_def_window_proc_exports(DefWindowProcManager& dwp);

} // namespace vitreo::winapi::user32
