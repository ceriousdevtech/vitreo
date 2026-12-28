#include "ipc/hwnd_registry.hpp"
#include "winapi/user32/user32_internal.hpp"
#include "winapi/user32/windows/min_track.hpp"
#include "winapi/user32/dialogs/dialog.hpp"
#include "winapi/user32/dialogs/dialog_ui_state.hpp"
#include "winapi/user32/ansi_text.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/user32/windows/nc_metrics.hpp"
#include "winapi/user32/painting/sys_colors.hpp"
#include "winapi/user32/windows/windowpos_layout.hpp"
/// @file def_window_proc.cpp
/// @brief DefWindowProcW default message handling (WIN32-054)

#include <atomic>
#include <cstdlib>
#include "def_window_proc.hpp"
#include "window.hpp"
#include "windowing/model/window_types.hpp"
#include "windowing/model/diag_flags.hpp"
#include "winapi/user32/painting/painting.hpp"
#include "winapi/user32/messages/message_send.hpp"
#include "winapi/user32/messages/mouse_in_pointer.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "winapi/user32/classes/window_class.hpp"
#include "winapi/graphics/gdi32/gdi32.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include <algorithm>

namespace vitreo::winapi::inline user32 {

using namespace windowing;

// =============================================================================
// DefWindowProcManager
// =============================================================================

DefWindowProcManager::DefWindowProcManager(
    HwndManager& hwnd_mgr,
    MessageQueue& queue,
    GuestMemory& memory
)
    : m_hwnd_mgr{hwnd_mgr}
    , m_queue{queue}
    , m_memory{memory}
{}

// -----------------------------------------------------------------------------
// def_window_proc
// -----------------------------------------------------------------------------

namespace {
// Messages and values from winuser.h (MinGW SDK headers).
constexpr u32 kWmCtlColorMsgBox = 0x0132, kWmCtlColorEdit = 0x0133, kWmCtlColorListBox = 0x0134,
              kWmCtlColorBtn = 0x0135, kWmCtlColorDlg = 0x0136, kWmCtlColorScrollBar = 0x0137,
              kWmCtlColorStatic = 0x0138;
constexpr u32 kWmCharToItem = 0x002F, kWmCompareItem = 0x0039, kWmVKeyToItem = 0x002E,
              kWmQueryDragIcon = 0x0037, kWmSetIcon = 0x0080, kWmGetIcon = 0x007F, kWmInitDialog = 0x0110, kWmGetFont = 0x0031,
              kWmNcDestroy = 0x0082, kWmCommand = 0x0111;
constexpr u32 kDmGetDefId = 0x0400, kDmSetDefId = 0x0401;
constexpr u32 kDcHasDefId = 0x534B;
constexpr u32 kIdCancel = 2, kBnClicked = 0;
constexpr u32 kColorWindow = 5, kColorWindowText = 8, kColor3DFace = 15;
constexpr i32 kOpaque = 2;
constexpr u32 kButtonTypeMask = 0x0F, kBsPushButton = 0x00, kBsDefPushButton = 0x01;
constexpr u16 kAtomButton = 0x0080;
constexpr u32 kWmNcLButtonDblClk = 0x00A3;  ///< Learn WM_NCLBUTTONDBLCLK
constexpr u32 kWsDisabled = 0x08000000;

u64 sys_brush(u32 index) { return sys_colors::kSysBrushBase | index; }
}  // namespace

u64 DefWindowProcManager::def_window_proc(HWND hwnd, u32 msg, u64 wParam, u64 lParam) {
    if (windowing::diag::input_diag() &&
        ((msg >= 0x00A0 && msg <= 0x00AF) || msg == 0x0112 ||
         msg == 0x0231 || msg == 0x0232 || msg == 0x0024)) {
        std::fprintf(stderr,
                     "[input] DefWindowProc hwnd=0x%x msg=0x%04x wParam=0x%llx\n",
                     hwnd, msg, static_cast<unsigned long long>(wParam));
    }
    {
        // WM_CHANGEUISTATE / WM_UPDATEUISTATE / WM_QUERYUISTATE
        // (dialog_ui_state.cpp).
        u64 ui_result = 0;
        if (ui_state_message(m_hwnd_mgr,
                             [this](HWND h, u32 m, u64 w, u64 l) {
                                 return m_msgsend_mgr ? m_msgsend_mgr->send_message(h, m, w, l) : 0;
                             },
                             hwnd, msg, wParam, ui_result)) {
            return ui_result;
        }
    }
    switch (msg) {
        case 0x000B: {  // WM_SETREDRAW
            // Measured (trackbar_ticks_redraw_probe "redraw_*", x86 = x64):
            // FALSE clears WS_VISIBLE (IsWindowVisible FALSE) without hiding
            // what is on screen, and InvalidateRect then leaves no update
            // region and no WM_PAINT; TRUE sets WS_VISIBLE again, even on a
            // window that was hidden, and invalidates nothing. Only the
            // visibility state changes; the host view is left as it is.
            (void)m_hwnd_mgr.update_geometry(hwnd, [&](windowing::WindowData& w) {
                if (wParam != 0) {
                    w.style |= WS::VISIBLE;
                    w.visible = true;
                } else {
                    w.style &= ~WS::VISIBLE;
                    w.visible = false;
                }
            });
            return 0;
        }
        case 0x001F: // WM_CANCELMODE
            if (m_cancel_mouse_mode) m_cancel_mouse_mode();
            return 0;
        case 0x0055: {  // WM_NOTIFYFORMAT
            // Learn WM_NOTIFYFORMAT: an unhandled NF_QUERY is answered
            // "according to the type of the parent window" (DefDlgProc the
            // same for a dialog). Measured (notifyformat_default_probe, x86
            // and x64): by the window's own IsWindowUnicode whichever of
            // DefWindowProcA/W runs; NF_REQUERY and any other command 0.
            // WinUser.h NF_QUERY 3, NFR_ANSI 1, NFR_UNICODE 2.
            constexpr u64 kNfQuery = 3, kNfrAnsi = 1, kNfrUnicode = 2;
            if (lParam != kNfQuery) return 0;
            const windowing::WindowData* win = m_hwnd_mgr.find(hwnd);
            if (win == nullptr) return 0;
            return win->unicode ? kNfrUnicode : kNfrAnsi;
        }
        case WM::MOUSEWHEEL:
        case WM::MOUSEHWHEEL: {
            // Microsoft Learn WM_MOUSE[H]WHEEL: default processing sends
            // an unhandled wheel message up the parent chain. Its position
            // is already in screen coordinates; preserve both parameters.
            const auto* window = m_hwnd_mgr.find(hwnd);
            if (window != nullptr && (window->style & WS::CHILD) != 0 &&
                window->parent != NULL_HWND &&
                window->parent != HWND_DESKTOP && m_msgsend_mgr != nullptr) {
                // Oracle wheel_parent_probe: default processing returns zero
                // even when the parent's handler returns a nonzero LRESULT.
                (void)m_msgsend_mgr->send_message(window->parent, msg, wParam, lParam);
            }
            return 0;
        }
        case mouse_in_pointer::WM_POINTERUPDATE:
        case mouse_in_pointer::WM_POINTERDOWN:
        case mouse_in_pointer::WM_POINTERUP:
        case mouse_in_pointer::WM_POINTERWHEEL:
        case mouse_in_pointer::WM_POINTERHWHEEL:
            // An unhandled mouse pointer message yields the mouse message it
            // was generated from, retrieved next (measured on Windows).
            if (auto legacy = mouse_in_pointer::promote(
                    ThreadManager::get_current_thread_id_static(), hwnd, msg,
                    wParam, lParam)) {
                m_queue.post_input_front(*legacy);
            }
            return 0;
        case WM::NCCREATE:      return 1; // TRUE - allow window creation
        case WM::CREATE:        return 0; // 0 means continue creation (not -1 which aborts)
        case WM::CLOSE:         return handle_close(hwnd);
        case WM::NCCALCSIZE:    return handle_nccalcsize(hwnd, lParam);
        case WM::NCHITTEST:     return handle_nchittest(hwnd, lParam);
        case WM::NCLBUTTONDOWN:
            return handle_nclbuttondown(hwnd, wParam, lParam);
        case kWmNcLButtonDblClk:
            return handle_nclbuttondblclk(hwnd, wParam, lParam);
        case kWmSetIcon:        return handle_seticon(hwnd, wParam, lParam);
        case kWmGetIcon:        return handle_geticon(hwnd, wParam);
        case WM::GETTEXT:       return handle_gettext(hwnd, wParam, lParam);
        case WM::SETTEXT:       return handle_settext(hwnd, lParam);
        case WM::GETTEXTLENGTH: return handle_gettextlength(hwnd);
        case WM::ERASEBKGND:    return handle_erasebkgnd(hwnd);
        case kWmCtlColorMsgBox: case kWmCtlColorEdit: case kWmCtlColorListBox: case kWmCtlColorBtn:
        case kWmCtlColorDlg: case kWmCtlColorScrollBar: case kWmCtlColorStatic:
            return default_control_color(msg, wParam);
        case WM::QUERYOPEN:     return handle_queryopen();
        case WM::SYSCOMMAND:    return handle_syscommand(hwnd, wParam, lParam);
        case WM::PAINT:         return handle_paint(hwnd);
        case WM::SETCURSOR:     return handle_setcursor(hwnd, wParam, lParam);
        case WM::WINDOWPOSCHANGING:
            return handle_windowposchanging(hwnd, lParam);
        case WM::WINDOWPOSCHANGED:
            return handle_windowposchanged(hwnd, lParam);
        case WM::ACTIVATE: {
            // Learn WM_ACTIVATE: if the window is being activated and is not
            // minimized, DefWindowProc sets the keyboard focus to it.
            const WindowData* win = m_hwnd_mgr.find(hwnd);
            if ((wParam & 0xFFFFu) != WA::INACTIVE && (wParam >> 16) == 0 &&
                win != nullptr && !win->minimized && m_focus_window) {
                m_focus_window(hwnd);
            }
            return 0;
        }
        case WM::NCACTIVATE:
            // Learn WM_NCACTIVATE: DefWindowProc returns TRUE, allowing the
            // change. The native frame is drawn by the host, not here.
            return 1;
        case WM::MOUSEACTIVATE: {
            // Learn WM_MOUSEACTIVATE: DefWindowProc passes a child window's
            // message to its parent first and uses a nonzero answer;
            // otherwise the window is activated (MA_ACTIVATE).
            const WindowData* window = m_hwnd_mgr.find(hwnd);
            if (window != nullptr && (window->style & WS::CHILD) != 0 &&
                window->parent != NULL_HWND && window->parent != HWND_DESKTOP &&
                m_msgsend_mgr != nullptr) {
                const u64 parent_answer =
                    m_msgsend_mgr->send_message(window->parent, msg, wParam, lParam);
                if (parent_answer != 0) return parent_answer;
            }
            return 1;  // MA_ACTIVATE
        }
        default:
            if (windowing::diag::input_diag() &&
                msg >= 0x00A0 && msg <= 0x00AF) {
                std::fprintf(stderr,
                             "[input] DefWindowProc unhandled NC msg=0x%04x "
                             "hwnd=0x%x wParam=0x%llx\n",
                             msg, hwnd,
                             static_cast<unsigned long long>(wParam));
            }
            return 0; // Unhandled messages return 0
    }
}

u64 DefWindowProcManager::handle_windowposchanged(HWND hwnd, u64 lParam) {
    const auto* window = m_hwnd_mgr.find(hwnd);
    if (!window || !lParam) return 0;
    const auto flags = m_memory.read_u32(
        lParam + WindowPosLayout{m_is_64bit}.scalar_offset() + 16);
    if (flags.is_err()) return 0;
    // Snapshot before sending: WM_MOVE/WM_SIZE may reenter SetWindowPos.
    const auto rect = window->rect;
    const auto client = window->client_rect;
    const auto origin = window->client_offset;
    const auto style = window->style;
    const auto send = [&](u32 message, u64 wparam, u64 lparam) {
        if (m_msgsend_mgr) {
            (void)m_msgsend_mgr->send_message(hwnd, message, wparam, lparam);
        } else {
            MSG msg{};
            msg.hwnd = hwnd;
            msg.message = message;
            msg.wParam = wparam;
            msg.lParam = lparam;
            m_queue.post(msg);
        }
    };
    const auto pack = [](i32 x, i32 y) -> u32 {
        return (static_cast<u32>(x) & 0xffffu) |
               ((static_cast<u32>(y) & 0xffffu) << 16);
    };
    if ((flags.value() & 0x1000u) == 0) { // No client-origin change (WINDOWPOSCHANGED)
        send(WM::MOVE, 0, pack(rect.left + origin.x, rect.top + origin.y));
    }
    // WM_SIZE also follows a minimize / maximize / restore even when the
    // client size is unchanged (measured, s1win_msgseq2_probe
    // create_popup_minimize_hidden: SWP_NOCLIENTSIZE | SWP_STATECHANGED
    // still sends WM_SIZE(SIZE_MINIMIZED)).
    if ((flags.value() & 0x0800u) == 0 || (flags.value() & 0x8000u) != 0) {
        const u32 kind = (style & WS::MINIMIZE) ? 1u :
                         (style & WS::MAXIMIZE) ? 2u : 0u;
        send(WM::SIZE, kind, pack(client.width(), client.height()));
    }
    return 0;
}

u64 DefWindowProcManager::handle_windowposchanging(HWND hwnd, u64 lParam) {
    WindowData* win = m_hwnd_mgr.find(hwnd);
    if (!win || lParam == 0 || !m_msgsend_mgr || m_windowpos_scratch.address() == 0) {
        return 0;
    }

    // Microsoft documents that DefWindowProc sends WM_GETMINMAXINFO while
    // processing WM_WINDOWPOSCHANGING for overlapped or thick-frame windows,
    // then validates the proposed size. MINMAXINFO is five POINTs (40 bytes)
    // in both Win32 and Win64.
    const bool overlapped = (win->style & (WS::POPUP | WS::CHILD)) == 0;
    if (!overlapped && (win->style & WS::THICKFRAME) == 0) {
        return 0;
    }

    constexpr u32 SWP_NOSIZE = 0x0001;
    const GuestAddr wp = static_cast<GuestAddr>(lParam);
    const u32 base = WindowPosLayout{m_is_64bit}.scalar_offset();
    const u32 flags = m_memory.read_u32(wp + base + 16).value_or(SWP_NOSIZE);
    if ((flags & SWP_NOSIZE) != 0) {
        return 0;
    }

    const GuestAddr mmi = m_windowpos_scratch.address() + 0x200;
    const WindowData* desktop = m_hwnd_mgr.find(HWND_DESKTOP);
    const i32 screen_w = desktop ? desktop->rect.width() : 1920;
    const i32 screen_h = desktop ? desktop->rect.height() : 1080;
    // Learn (GetSystemMetrics, SM_CXMAXTRACK): the maximum "refers to the
    // entire desktop". A window may fill a display larger than the primary.
    const windowing::Rect all = m_virtual_screen ? m_virtual_screen() : windowing::Rect{};
    i32 min_track_w = 0, min_track_h = 0;
    default_min_track_size(win->style, win->ex_style, min_track_w, min_track_h);
    const i32 defaults[10] = {
        0, 0, screen_w, screen_h, 0, 0,
        min_track_w, min_track_h,
        std::max(screen_w, all.width()) + 12, std::max(screen_h, all.height()) + 12};
    for (u32 i = 0; i < 10; ++i) {
        (void)m_memory.write_u32(mmi + i * 4, static_cast<u32>(defaults[i]));
    }

    (void)m_msgsend_mgr->send_message(hwnd, WM::GETMINMAXINFO, 0, mmi);

    i32 cx = static_cast<i32>(m_memory.read_u32(wp + base + 8).value_or(0));
    i32 cy = static_cast<i32>(m_memory.read_u32(wp + base + 12).value_or(0));
    const i32 min_w = static_cast<i32>(m_memory.read_u32(mmi + 24).value_or(0));
    const i32 min_h = static_cast<i32>(m_memory.read_u32(mmi + 28).value_or(0));
    const i32 max_w = static_cast<i32>(m_memory.read_u32(mmi + 32).value_or(0));
    const i32 max_h = static_cast<i32>(m_memory.read_u32(mmi + 36).value_or(0));
    VITREO_TRACE("[defwnd] WM_WINDOWPOSCHANGING hwnd=0x%x proposed=%dx%d "
                 "track=%dx%d..%dx%d\n",
                 hwnd, cx, cy, min_w, min_h, max_w, max_h);
    // A minimized window keeps its icon size (measured,
    // create_overlapped_minimize_hidden: 160x28 despite a 136x39 track).
    if (win->style & WS::MINIMIZE) return 0;
    if (min_w > 0 && cx < min_w) cx = min_w;
    if (min_h > 0 && cy < min_h) cy = min_h;
    if (max_w > 0 && cx > max_w) cx = max_w;
    if (max_h > 0 && cy > max_h) cy = max_h;
    (void)m_memory.write_u32(wp + base + 8, static_cast<u32>(cx));
    (void)m_memory.write_u32(wp + base + 12, static_cast<u32>(cy));
    return 0;
}

namespace {
// IDC_* ids (Learn LoadCursor).
constexpr u32 kIdcArrow = 32512, kIdcSizeNwse = 32642, kIdcSizeNesw = 32643,
              kIdcSizeWe = 32644, kIdcSizeNs = 32645;

/// The sizing cursor for a sizing hit code, 0 for any other code.
u32 sizing_cursor(i32 hit) {
    switch (hit) {
    case static_cast<i32>(HT::LEFT): case static_cast<i32>(HT::RIGHT): return kIdcSizeWe;
    case static_cast<i32>(HT::TOP): case static_cast<i32>(HT::BOTTOM): return kIdcSizeNs;
    case static_cast<i32>(HT::TOPLEFT): case static_cast<i32>(HT::BOTTOMRIGHT): return kIdcSizeNwse;
    case static_cast<i32>(HT::TOPRIGHT): case static_cast<i32>(HT::BOTTOMLEFT): return kIdcSizeNesw;
    default: return 0;
    }
}

/// WM_LBUTTONDOWN, WM_RBUTTONDOWN, WM_MBUTTONDOWN, WM_XBUTTONDOWN.
bool is_button_down(u32 message) {
    return message == WM::LBUTTONDOWN || message == WM::RBUTTONDOWN ||
           message == WM::MBUTTONDOWN || message == 0x020Bu;
}
}  // namespace

u64 DefWindowProcManager::handle_setcursor(HWND hwnd, u64 wParam, u64 lParam) {
    // Measured (setcursor_probe dwp, parent and owner rows; x86 == x64):
    //  * with a mouse message in HIWORD, a sizing code sets its sizing cursor
    //    and returns TRUE, before anything else;
    //  * otherwise a WS_CHILD first sends the message to its parent (an owned
    //    popup does not ask its owner) and returns TRUE when the parent does;
    //  * HTCLIENT sets the class cursor of the window wParam names and leaves
    //    the cursor alone when that class has none (so SetCursor(NULL) from a
    //    window hiding the pointer survives); HIWORD 0 (menu mode) and every
    //    other code set the arrow; all of these return FALSE.
    // Learn: HTERROR with a button-down message calls MessageBeep.
    const i32 hit = static_cast<i16>(lParam & 0xFFFFu);
    const u32 mouse = static_cast<u32>((lParam >> 16) & 0xFFFFu);
    const auto set_system = [this](u32 id) {
        if (m_system_cursor && m_apply_cursor) m_apply_cursor(m_system_cursor(id));
    };
    if (const u32 sizing = sizing_cursor(hit); mouse != 0 && sizing != 0) {
        set_system(sizing);
        return 1;
    }
    const WindowData* win = m_hwnd_mgr.find(hwnd);
    if (win != nullptr && (win->style & WS::CHILD) != 0 && win->parent != NULL_HWND &&
        win->parent != HWND_DESKTOP && m_msgsend_mgr != nullptr &&
        m_msgsend_mgr->send_message(win->parent, WM::SETCURSOR, wParam, lParam) != 0) {
        return 1;
    }
    if (mouse != 0 && hit == static_cast<i32>(HT::CLIENT)) {
        u32 cursor = 0;
        const WindowData* named = m_hwnd_mgr.find(static_cast<HWND>(wParam));
        if (named != nullptr && m_wclass_mgr != nullptr) {
            if (const WindowClassData* cls = m_wclass_mgr->find_by_atom(named->class_atom)) {
                // GCLP_HCURSOR: a system class's arrow (the dialog class #32770
                // among them, dialog_class_cursor_probe) is resolved here; the
                // raw field is 0 for those classes.
                cursor = static_cast<u32>(m_wclass_mgr->class_cursor(*cls));
            }
        }
        if (windowing::diag::input_diag()) {
            std::fprintf(stderr, "[input] DefWindowProc WM_SETCURSOR hwnd=0x%x class cursor=0x%x\n",
                         static_cast<unsigned>(hwnd), cursor);
        }
        if (cursor != 0 && m_apply_cursor) m_apply_cursor(cursor);
        return 0;
    }
    if (hit == static_cast<i32>(HT::ERROR_VAL) && is_button_down(mouse)) {
        std::fputc('\a', stderr);  // the warning sound has no host meaning here
    }
    set_system(kIdcArrow);
    return 0;
}

// -----------------------------------------------------------------------------
// handle_nccalcsize
// -----------------------------------------------------------------------------

u64 DefWindowProcManager::handle_nccalcsize(HWND hwnd, u64 lParam) {
    const WindowData* win = m_hwnd_mgr.find(hwnd);
    if (!win || lParam == 0) {
        return 0;
    }

    // For both forms of WM_NCCALCSIZE, the first object at lParam is the
    // proposed RECT. With wParam=TRUE it is rgrc[0] in NCCALCSIZE_PARAMS.
    const GuestAddr rect = static_cast<GuestAddr>(lParam);
    i32 left = static_cast<i32>(m_memory.read_u32(rect + 0).value_or(0));
    i32 top = static_cast<i32>(m_memory.read_u32(rect + 4).value_or(0));
    i32 right = static_cast<i32>(m_memory.read_u32(rect + 8).value_or(0));
    i32 bottom = static_cast<i32>(m_memory.read_u32(rect + 12).value_or(0));

    // A minimized window has no client area: DefWindowProc collapses it to
    // the window's top-left corner (measured, s1win_msgseq2_probe
    // create_popup_minimize_hidden: WM_SIZE 0x0 after WM_CREATE).
    if (win->style & WS::MINIMIZE) {
        (void)m_memory.write_u32(rect + 8, static_cast<u32>(left));
        (void)m_memory.write_u32(rect + 12, static_cast<u32>(top));
        return 0;
    }

    // The same frame AdjustWindowRectEx adds (nc_metrics.hpp), plus the
    // scroll bars, which are non-client too.
    const auto in = nc_metrics::insets(win->style, win->ex_style, win->has_menu, true);
    left += in.left;
    top += in.top;
    right -= in.right;
    bottom -= in.bottom;

    if (right < left) right = left;
    if (bottom < top) bottom = top;
    (void)m_memory.write_u32(rect + 0, static_cast<u32>(left));
    (void)m_memory.write_u32(rect + 4, static_cast<u32>(top));
    (void)m_memory.write_u32(rect + 8, static_cast<u32>(right));
    (void)m_memory.write_u32(rect + 12, static_cast<u32>(bottom));
    return 0;
}

// -----------------------------------------------------------------------------
// handle_close
// -----------------------------------------------------------------------------

u64 DefWindowProcManager::handle_close(HWND hwnd) {
    m_destroy_triggered = true;

    // Win32 contract: WM_CLOSE default handler calls DestroyWindow synchronously.
    if (m_window_mgr) {
        m_window_mgr->destroy_window(hwnd);
    } else {
        // Fallback: post WM_DESTROY if WindowManager not available
        MSG msg{};
        msg.hwnd    = hwnd;
        msg.message = WM::DESTROY;
        m_queue.post(msg);
    }

    return 0;
}

// -----------------------------------------------------------------------------
// handle_nchittest
// -----------------------------------------------------------------------------

u64 DefWindowProcManager::handle_nchittest(HWND hwnd, u64 lParam) {
    // lParam is GET_X_LPARAM / GET_Y_LPARAM: signed screen coordinates.
    const WindowData* win = m_hwnd_mgr.find(hwnd);
    if (win == nullptr) return HT::NOWHERE;
    windowing::Rect screen = win->rect;
    if (Rect r; m_paint_mgr != nullptr && m_paint_mgr->get_window_rect(hwnd, r)) {
        screen = {r.left, r.top, r.right, r.bottom};
    }
    NcHitWindow w;
    w.width = screen.width();
    w.height = screen.height();
    w.client_left = win->client_offset.x;
    w.client_top = win->client_offset.y;
    w.client_right = w.client_left + win->client_rect.width();
    w.client_bottom = w.client_top + win->client_rect.height();
    w.style = win->style;
    w.ex_style = win->ex_style;
    w.has_menu = win->has_menu;
    if (m_wclass_mgr != nullptr) {
        if (const WindowClassData* cls = m_wclass_mgr->find_by_atom(win->class_atom)) {
            w.has_icon = cls->hicon != 0 || cls->hicon_sm != 0;
        }
    }
    w.has_icon = w.has_icon || win->icon_big != 0 || win->icon_small != 0;
    const i32 x = static_cast<i16>(lParam & 0xFFFFu);
    const i32 y = static_cast<i16>((lParam >> 16) & 0xFFFFu);
    return nc_hit_test(w, NcHitMetrics{}, x - screen.left, y - screen.top);
}

// -----------------------------------------------------------------------------
// handle_gettext
// -----------------------------------------------------------------------------

namespace {
/// Set while DefWindowProcA runs: its text messages use CP_ACP strings.
thread_local bool t_dwp_ansi = false;
} // namespace

u64 DefWindowProcManager::handle_gettext(HWND hwnd, u64 wParam, u64 lParam) {
    // WM_GETTEXT: wParam is the buffer size in characters (including the
    // NUL); the result is the number copied. Measured (s1win_misc_probe
    // dwp_gettext_*): a zero-sized buffer copies nothing and returns 0.
    const WindowData* win = m_hwnd_mgr.find(hwnd);
    if (!win) {
        return 0;
    }
    const u32 max_count = static_cast<u32>(wParam);
    if (max_count == 0 || lParam == 0) {
        return 0;
    }
    const GuestAddr buf = static_cast<GuestAddr>(lParam);
    if (t_dwp_ansi) {
        const std::string text = ansi_text::to_ansi(win->title);
        const u32 n = std::min(static_cast<u32>(text.size()), max_count - 1);
        for (u32 i = 0; i < n; ++i) (void)m_memory.write_u8(buf + i, static_cast<u8>(text[i]));
        (void)m_memory.write_u8(buf + n, 0);
        return n;
    }
    const u32 n = std::min(static_cast<u32>(win->title.size()), max_count - 1);
    for (u32 i = 0; i < n; ++i) (void)m_memory.write_u16(buf + i * 2, static_cast<u16>(win->title[i]));
    (void)m_memory.write_u16(buf + n * 2, 0);
    return n;
}

// -----------------------------------------------------------------------------
// handle_settext
// -----------------------------------------------------------------------------

u64 DefWindowProcManager::handle_settext(HWND hwnd, u64 lParam) {
    // WM_SETTEXT: a NULL string clears the text (measured,
    // dwp_settext_null: TRUE, length 0 afterwards).
    WindowData* win = m_hwnd_mgr.find(hwnd);
    if (!win) {
        return 0;
    }
    std::wstring new_title;
    if (lParam != 0) {
        const GuestAddr ptr = static_cast<GuestAddr>(lParam);
        if (t_dwp_ansi) {
            std::string bytes;
            for (u32 off = 0; off < 65536; ++off) {
                auto c = m_memory.read_u8(ptr + off);
                if (c.is_err() || c.value() == 0) break;
                bytes.push_back(static_cast<char>(c.value()));
            }
            new_title = ansi_text::to_wide(bytes);
        } else {
            for (u32 off = 0; off < 32768; off++) {
                auto ch_r = m_memory.read_u16(ptr + off * 2);
                if (ch_r.is_err() || ch_r.value() == 0) break;
                new_title.push_back(static_cast<wchar_t>(ch_r.value()));
            }
        }
    }
    win->title = std::move(new_title);
    // Another process's GetWindowText reads the published title.
    ipc::hwnd_registry_set_title(static_cast<u32>(hwnd), wstring_to_utf8(win->title));
    // Learn (WM_SETTEXT): DefWindowProc sets AND displays the window text.
    // VCL forms set their caption this way, not through SetWindowText.
    if (m_display_text) m_display_text(hwnd, win->title);
    // Measured (winevent_sequence_probe): a text change raises
    // EVENT_OBJECT_NAMECHANGE on the window.
    constexpr u32 EVENT_OBJECT_NAMECHANGE = 0x800Cu;
    if (m_window_mgr) m_window_mgr->raise_win_event(EVENT_OBJECT_NAMECHANGE, hwnd);
    return 1;
}

// -----------------------------------------------------------------------------
// handle_gettextlength
// -----------------------------------------------------------------------------

u64 DefWindowProcManager::handle_gettextlength(HWND hwnd) {
    const WindowData* win = m_hwnd_mgr.find(hwnd);
    if (!win) {
        return 0;
    }
    if (t_dwp_ansi) return static_cast<u64>(ansi_text::to_ansi(win->title).size());
    return static_cast<u64>(win->title.size());
}

// -----------------------------------------------------------------------------
// handle_erasebkgnd
// -----------------------------------------------------------------------------


u64 DefWindowProcManager::handle_erasebkgnd(HWND hwnd) {
    // If we don't have GDI or class managers, just claim success
    if (!m_gdi_mgr || !m_wclass_mgr) return 1;

    // Find the window to get its class atom
    const windowing::WindowData* win = m_hwnd_mgr.find(hwnd);
    if (!win) return 1;

    // Look up the class to get the background brush
    const WindowClassData* cls = m_wclass_mgr->find_by_atom(win->class_atom);
    if (!cls) return 1;

    u32 hbrush = cls->hbr_background;
    if (hbrush == 0) return 1; // No background brush -- don't erase

    // Determine the color. Learn (WNDCLASSEXW): hbrBackground is a brush
    // handle or a system colour value, COLOR_xxx + 1. The colour values come
    // first, as on Windows; no GDI handle is that small (kFirstGdiHandle).
    u32 color = 0xFFFFFF; // Default white
    if (const auto sys = sys_colors::from_brush(hbrush)) {
        color = *sys;
    } else if (m_gdi_mgr->lookup_brush_color(static_cast<Handle>(hbrush), &color)) {
        // A real GDI brush handle
    } else {
        // Unknown brush -- use window background (white)
        color = 0xFFFFFF;
    }

    // Get the window DC and fill the client rect
    Handle hdc = m_gdi_mgr->get_dc(static_cast<Handle>(hwnd));
    if (hdc == 0) return 1;

    // Get client dimensions from window
    i32 width = win->client_rect.right - win->client_rect.left;
    i32 height = win->client_rect.bottom - win->client_rect.top;

    // Fill the background
    if (!m_gdi_mgr->fill_rect_with_brush(
            hdc, 0, 0, width, height, static_cast<Handle>(hbrush))) {
        m_gdi_mgr->fill_rect_gdi(hdc, 0, 0, width, height, color);
    }

    return 1; // Background was erased
}

// -----------------------------------------------------------------------------
// handle_queryopen
// -----------------------------------------------------------------------------

u64 DefWindowProcManager::handle_queryopen() {
    return 1; // TRUE
}

// -----------------------------------------------------------------------------
// handle_syscommand
// -----------------------------------------------------------------------------

u64 DefWindowProcManager::send_syscommand(HWND hwnd, u64 command, u64 lParam) {
    if (m_msgsend_mgr != nullptr) {
        (void)m_msgsend_mgr->send_message(hwnd, WM::SYSCOMMAND, command, lParam);
        return 0;
    }
    return handle_syscommand(hwnd, command, lParam);
}

// The move, size and scroll loops run in DefWindowProc's WM_SYSCOMMAND; the
// caption buttons are tracked here first (nc_command).
u64 DefWindowProcManager::handle_nclbuttondown(HWND hwnd, u64 wParam, u64 lParam) {
    if (windowing::diag::input_diag()) {
        std::fprintf(stderr,
                     "[input] WM_NCLBUTTONDOWN hwnd=0x%x hit=%llu\n",
                     hwnd, static_cast<unsigned long long>(wParam & 0xFFFF));
    }
    const u64 ht = wParam & 0xFFFF;
    if (const u64 command = nc_command::press(ht)) return send_syscommand(hwnd, command, lParam);
    if (nc_command::button(ht, false) != 0) return track_caption_button(hwnd, ht);
    return 0;
}

// The button command follows only a release over the same button, judged
// from the frame geometry (WM_NCHITTEST is not sent; a forced HTCLOSE over
// the client area tracks but sends nothing).
u64 DefWindowProcManager::track_caption_button(HWND hwnd, u64 hit) {
    if (!m_track_nc_button) return 0;
    const std::optional<windowing::Point> release = m_track_nc_button(hwnd);
    if (!release) return 0;
    const u64 point = (static_cast<u64>(static_cast<u16>(release->y)) << 16) |
                      static_cast<u16>(release->x);
    const WindowData* win = m_hwnd_mgr.find(hwnd);
    if (win == nullptr || handle_nchittest(hwnd, point) != hit) return 0;
    return send_syscommand(hwnd, nc_command::button(hit, (win->style & WS::MAXIMIZE) != 0), point);
}

u64 DefWindowProcManager::handle_nclbuttondblclk(HWND hwnd, u64 wParam, u64 lParam) {
    const WindowData* win = m_hwnd_mgr.find(hwnd);
    if (win == nullptr) return 0;
    const u64 command =
        nc_command::double_click(wParam & 0xFFFF, (win->style & WS::MAXIMIZE) != 0);
    return command != 0 ? send_syscommand(hwnd, command, lParam) : 0;
}

u64 DefWindowProcManager::handle_syscommand(HWND hwnd, u64 wParam, u64 lParam) {
    u64 cmd = wParam & 0xFFF0; // Mask out menu handle bits
    if (cmd == SC::SIZE) {
        // SC_SIZE carries the edge in the low nibble as 1..8 (WMSZ_LEFT..
        // WMSZ_BOTTOMRIGHT), the keyboard/menu equivalent of grabbing a
        // border. WMSZ_* and HT::LEFT..BOTTOMRIGHT are both ordered
        // left,right,top,topleft,topright,bottom,bottomleft,bottomright, so
        // the mapping is a constant offset. A bare SC_SIZE (nibble 0) is the
        // keyboard "Size" menu command with no edge chosen yet; there is no
        // keyboard sizing mode here, so treat it as the bottom-right grip.
        const u64 wmsz = wParam & 0x000F;
        const u32 edge = (wmsz >= 1 && wmsz <= 8)
                             ? static_cast<u32>(HT::LEFT + (wmsz - 1))
                             : static_cast<u32>(HT::BOTTOMRIGHT);
        if (m_begin_window_resize) {
            (void)m_begin_window_resize(hwnd, edge);
        }
        return 0;
    }
    if (cmd == SC::MOVE) {
        // The keyboard/menu equivalent of the caption drag above.
        if (m_begin_window_drag) {
            (void)m_begin_window_drag(hwnd);
        }
        return 0;
    }
    if (cmd == SC::VSCROLL || cmd == SC::HSCROLL) {
        if (m_track_nc_scroll) {
            m_track_nc_scroll(hwnd, cmd == SC::VSCROLL,
                {static_cast<i16>(lParam), static_cast<i16>(lParam >> 16)});
        }
        return 0;
    }
    if (cmd == SC::MOUSEMENU) {
        static std::atomic<bool> logged{false};
        if (!logged.exchange(true)) {
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED user32!DefWindowProc: WM_SYSCOMMAND SC_MOUSEMENU (window menu)\n");
        }
        return 0;
    }
    if (cmd == SC::CLOSE) {
        // Post WM_CLOSE to the window
        MSG msg{};
        msg.hwnd    = hwnd;
        msg.message = WM::CLOSE;
        m_queue.post(msg);
        return 0;
    }
    if (m_syscommand_show) {
        if (cmd == SC::RESTORE) {
            m_syscommand_show(hwnd, SW::RESTORE);
            return 0;
        }
        if (cmd == SC::MINIMIZE) {
            m_syscommand_show(hwnd, SW::MINIMIZE);
            return 0;
        }
        if (cmd == SC::MAXIMIZE) {
            m_syscommand_show(hwnd, SW::SHOWMAXIMIZED);
            return 0;
        }
    }
    if (windowing::diag::input_diag()) {
        std::fprintf(stderr,
                     "[input] DefWindowProc unhandled SC cmd=0x%llx hwnd=0x%x\n",
                     static_cast<unsigned long long>(cmd), hwnd);
    }
    return 0;
}

// -----------------------------------------------------------------------------
// WM_SETICON / WM_GETICON (Learn; measured, tools/oracle_probe/
// button_click_icon_probe.c, tests/oracle_data/button_click_icon_probe{32,64}
// .expected, x86 = x64): every window, child or top-level, stores an ICON_BIG
// and an ICON_SMALL handle. WM_SETICON returns the previous handle of that
// type; WM_GETICON returns ICON_BIG / ICON_SMALL as stored (ICON_SMALL is 0
// while only a big icon is set) and ICON_SMALL2 the small icon, or a small
// icon derived from the big one when none is set. Any other type: 0 with
// ERROR_INVALID_PARAMETER.
// -----------------------------------------------------------------------------

u64 DefWindowProcManager::handle_seticon(HWND hwnd, u64 wParam, u64 lParam) {
    constexpr u64 kIconSmall = 0, kIconBig = 1;
    windowing::WindowData* win = m_hwnd_mgr.find(hwnd);
    if (win == nullptr) return 0;
    if (wParam != kIconSmall && wParam != kIconBig) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        return 0;
    }
    u64& slot = wParam == kIconBig ? win->icon_big : win->icon_small;
    const u64 previous = slot;
    slot = lParam;
    return previous;
}

u64 DefWindowProcManager::handle_geticon(HWND hwnd, u64 wParam) {
    constexpr u64 kIconSmall = 0, kIconBig = 1, kIconSmall2 = 2;
    const windowing::WindowData* win = m_hwnd_mgr.find(hwnd);
    if (win == nullptr) return 0;
    switch (wParam) {
    case kIconBig: return win->icon_big;
    case kIconSmall: return win->icon_small;
    case kIconSmall2:
        // Windows hands back a system-made small copy of the big icon
        // (a different handle); Vitreo hands back the big icon itself,
        // which draws scaled to the small size the same way.
        return win->icon_small != 0 ? win->icon_small : win->icon_big;
    default:
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        return 0;
    }
}

// -----------------------------------------------------------------------------
// handle_paint
// -----------------------------------------------------------------------------

u64 DefWindowProcManager::handle_paint(HWND hwnd) {
    // WM_PAINT (Learn): "The DefWindowProc function validates the update
    // region. The function may also ... send the WM_ERASEBKGND message if the
    // window background must be erased." That is a BeginPaint/EndPaint pair:
    // BeginPaint sends WM_ERASEBKGND for an update region marked for erasing
    // (a dialog's DefDlgProc fills it with the WM_CTLCOLORDLG brush, a plain
    // window's DefWindowProc with the class brush) and validates the region.
    // Merely validating left every window that leaves WM_PAINT to the default
    // with no background at all. EndPaint presents only pixels GDI drew, so a
    // NULL-brush window (D3D/Metal content) is not overdrawn.
    if (m_paint_mgr) {
        PaintStruct ps{};
        (void)m_paint_mgr->begin_paint(static_cast<u64>(hwnd), ps);
        (void)m_paint_mgr->end_paint(static_cast<u64>(hwnd), ps);
    }
    return 0;
}

// =============================================================================
// Thunk Implementations
// =============================================================================

static void def_window_proc_thunk(Marshaler& m, DefWindowProcManager& dwp, bool ansi) {
    auto hwnd   = static_cast<windowing::HWND>(m.arg(0));
    auto msg    = static_cast<u32>(m.arg(1));
    auto wParam = m.arg(2);
    auto lParam = m.arg(3);
    // Measured (s1win_misc_probe dwp_invalid_hwnd): 0 /
    // ERROR_INVALID_WINDOW_HANDLE for a window that does not exist.
    if (!dwp.window_exists(hwnd)) {
        set_last_error(error_codes::ERROR_INVALID_WINDOW_HANDLE);
        m.set_return(0u);
        return;
    }
    dwp.set_is_64bit(m.cpu_is_64bit());
    const bool previous = t_dwp_ansi;
    t_dwp_ansi = ansi;
    u64 result = dwp.def_window_proc(hwnd, msg, wParam, lParam);
    t_dwp_ansi = previous;
    m.set_return(static_cast<u64>(result));
}

u64 DefWindowProcManager::def_window_proc_as(HWND hwnd, u32 msg, u64 wParam, u64 lParam,
                                             bool ansi, bool is_64bit) {
    set_is_64bit(is_64bit);
    const bool previous = t_dwp_ansi;
    t_dwp_ansi = ansi;
    const u64 result = def_window_proc(hwnd, msg, wParam, lParam);
    t_dwp_ansi = previous;
    return result;
}

void impl_DefWindowProcW(Marshaler& m, DefWindowProcManager& dwp) {
    def_window_proc_thunk(m, dwp, false);
}

void impl_DefWindowProcA(Marshaler& m, DefWindowProcManager& dwp) {
    // The text messages (WM_SETTEXT / WM_GETTEXT / WM_GETTEXTLENGTH) carry
    // CP_ACP strings; everything else is shared with the W form.
    def_window_proc_thunk(m, dwp, true);
}


GuestAddr DefWindowProcManager::dialog_dlgproc_for_def_dlg_proc(HWND hwnd) const {
    const windowing::WindowData* win = m_hwnd_mgr.find(hwnd);
    if (win == nullptr || win->dlgproc == 0 || win->wndproc == win->dlgproc || win->dialog_creating) return 0;
    return static_cast<GuestAddr>(win->dlgproc);
}

bool DefWindowProcManager::is_direct_dialog_result(u32 msg) noexcept {
    return msg == kWmCharToItem || msg == kWmCompareItem || msg == kWmVKeyToItem ||
           msg == kWmQueryDragIcon || msg == kWmInitDialog ||
           (msg >= kWmCtlColorMsgBox && msg <= kWmCtlColorStatic);
}

// WM_CTLCOLOR* default handling (Learn "Control-Color Messages"; measured
// defdlgproc_probe on Windows 11, x86 and x64 alike): edit and list boxes get
// the window colour, the dialog, button, static and message box the 3D face
// colour; text is the window-text colour on an OPAQUE background of the
// brush's colour. A scroll bar's default is a pattern brush in the 3D face
// and window colours.
u64 DefWindowProcManager::default_control_color(u32 msg, u64 hdc) {
    if (!m_gdi_mgr) return 0;
    const auto dc = static_cast<Handle>(hdc);
    if (msg == kWmCtlColorScrollBar) {
        (void)m_gdi_mgr->set_text_color(dc, sys_colors::get(kColor3DFace));
        (void)m_gdi_mgr->set_bk_color(dc, sys_colors::get(kColorWindow));
        (void)m_gdi_mgr->set_bk_mode(dc, kOpaque);
        static bool logged = false;
        if (!logged) {
            logged = true;
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED user32!DefWindowProc: WM_CTLCOLORSCROLLBAR default "
                                 "pattern brush (returns NULL)\n");
        }
        return 0;
    }
    const u32 index = (msg == kWmCtlColorEdit || msg == kWmCtlColorListBox) ? kColorWindow : kColor3DFace;
    (void)m_gdi_mgr->set_text_color(dc, sys_colors::get(kColorWindowText));
    (void)m_gdi_mgr->set_bk_color(dc, sys_colors::get(index));
    (void)m_gdi_mgr->set_bk_mode(dc, kOpaque);
    return sys_brush(index);
}

// WM_ERASEBKGND: "Fills the dialog box client area by using either the brush
// returned from the WM_CTLCOLORDLG message or with the default window color"
// (Learn); the dialog class has no class brush. Measured: WM_CTLCOLORDLG goes
// to the dialog once, the default brush is COLOR_3DFACE, the result is 1.
u64 DefWindowProcManager::dialog_erase_background(HWND hwnd, u64 hdc) {
    if (!m_gdi_mgr || !m_msgsend_mgr || hdc == 0) return 1;
    const u64 brush = m_msgsend_mgr->send_message(hwnd, kWmCtlColorDlg, hdc, static_cast<u64>(hwnd));
    const windowing::WindowData* win = m_hwnd_mgr.find(hwnd);
    if (win == nullptr) return 1;
    const i32 w = win->client_rect.right - win->client_rect.left;
    const i32 h = win->client_rect.bottom - win->client_rect.top;
    const auto dc = static_cast<Handle>(hdc);
    // A real GDI brush first: small GDI handles overlap COLOR_xxx + 1.
    u32 color = 0;
    if (brush != 0 && m_gdi_mgr->lookup_brush_color(static_cast<Handle>(brush), &color)) {
        (void)m_gdi_mgr->fill_rect_gdi(dc, 0, 0, w, h, color);
    } else if (const auto sys = brush != 0 ? sys_colors::from_brush(brush) : std::nullopt) {
        (void)m_gdi_mgr->fill_rect_gdi(dc, 0, 0, w, h, *sys);
    } else if (brush != 0) {
        (void)m_gdi_mgr->fill_rect_with_brush(dc, 0, 0, w, h, static_cast<Handle>(brush));
    }
    return 1;
}

// WM_CLOSE: "Posts the BN_CLICKED notification message to the dialog box,
// specifying IDCANCEL as the control identifier. If the dialog box has an
// IDCANCEL control identifier and the control is currently disabled, the
// procedure sounds a warning and does not post the message" (Learn).
// Measured: the post carries the IDCANCEL control's handle, or NULL when the
// dialog has none, and WM_CLOSE returns 0.
u64 DefWindowProcManager::dialog_close(HWND hwnd) {
    HWND cancel = NULL_HWND;
    for (HWND child : m_hwnd_mgr.enum_children(hwnd)) {
        const windowing::WindowData* c = m_hwnd_mgr.find(child);
        if (c != nullptr && c->ctrl_id == kIdCancel) { cancel = child; break; }
    }
    if (cancel != NULL_HWND) {
        const windowing::WindowData* c = m_hwnd_mgr.find(cancel);
        if (c != nullptr && (!c->enabled || (c->style & kWsDisabled) != 0)) {
            std::fputc('\a', stderr);  // the warning sound has no host meaning here
            return 0;
        }
    }
    if (m_msgsend_mgr) {
        (void)m_msgsend_mgr->post_message(hwnd, kWmCommand, (kBnClicked << 16) | kIdCancel,
                                          static_cast<u64>(cancel));
    }
    return 0;
}

// DM_GETDEFID: MAKELONG(id, DC_HASDEFID) of the default push button, else 0
// (Learn). Measured: with no DM_SETDEFID it is the BS_DEFPUSHBUTTON child; an
// id DM_SETDEFID named that no control has is reported only while no child
// carries BS_DEFPUSHBUTTON.
u64 DefWindowProcManager::dialog_get_default_id(HWND hwnd) {
    const windowing::WindowData* win = m_hwnd_mgr.find(hwnd);
    if (win == nullptr) return 0;
    const u32 stored = win->dialog_default_id;
    u32 styled = 0;
    bool stored_exists = false;
    for (HWND child : m_hwnd_mgr.enum_children(hwnd)) {
        const windowing::WindowData* c = m_hwnd_mgr.find(child);
        if (c == nullptr) continue;
        if (stored != 0 && c->ctrl_id == stored) stored_exists = true;
        if (styled == 0 && c->class_atom == kAtomButton && (c->style & kButtonTypeMask) == kBsDefPushButton)
            styled = c->ctrl_id;
    }
    // dialog_keyboard_probe R nodef_enter: with neither a DM_SETDEFID id nor
    // a BS_DEFPUSHBUTTON child the default is IDOK (MAKELONG(IDOK,
    // DC_HASDEFID)); Learn DM_GETDEFID's "zero" is not what Windows returns.
    u32 id = stored_exists ? stored : styled != 0 ? styled : stored;
    if (id == 0) id = 1;  // IDOK
    return (static_cast<u64>(kDcHasDefId) << 16) | (id & 0xFFFF);
}

// DM_SETDEFID: the default push button becomes the control with id wParam;
// the previous default button returns to BS_PUSHBUTTON (measured), returns
// TRUE, also for an id no control has, which restyles nothing (measured: the
// old default button keeps BS_DEFPUSHBUTTON and DM_GETDEFID still names it).
u64 DefWindowProcManager::dialog_set_default_id(HWND hwnd, u32 id) {
    windowing::WindowData* win = m_hwnd_mgr.find(hwnd);
    if (win == nullptr) return 0;
    win->dialog_default_id = id;
    bool exists = false;
    for (HWND child : m_hwnd_mgr.enum_children(hwnd)) {
        const windowing::WindowData* c = m_hwnd_mgr.find(child);
        exists |= c != nullptr && c->ctrl_id == id;
    }
    if (!exists) return 1;
    // The buttons are restyled with BM_SETSTYLE, which the button's class
    // procedure (and a subclass) sees and which moves the native default
    // look along.
    constexpr u32 kBmSetStyle = 0x00F4;
    for (HWND child : m_hwnd_mgr.enum_children(hwnd)) {
        const windowing::WindowData* c = m_hwnd_mgr.find(child);
        if (c == nullptr || c->class_atom != kAtomButton) continue;
        const u32 type = c->style & kButtonTypeMask;
        u32 restyle = 0xFFFFFFFFu;
        if (c->ctrl_id == id && type == kBsPushButton) restyle = kBsDefPushButton;
        else if (c->ctrl_id != id && type == kBsDefPushButton) restyle = kBsPushButton;
        if (restyle == 0xFFFFFFFFu) continue;
        if (m_msgsend_mgr) {
            (void)m_msgsend_mgr->send_message(child, kBmSetStyle, restyle, 1);
        } else if (windowing::WindowData* w = m_hwnd_mgr.find(child)) {
            w->style = (w->style & ~kButtonTypeMask) | restyle;
        }
    }
    return 1;
}

u64 DefWindowProcManager::dialog_procedure(HWND hwnd, u32 msg, u64 wParam, u64 lParam, GuestAddr dlgproc) {
    // DWLP_MSGRESULT starts each message at 0 (measured: a TRUE return without
    // SetWindowLongPtr(DWLP_MSGRESULT) yields 0, not an earlier value).
    if (windowing::WindowData* win = m_hwnd_mgr.find(hwnd)) win->msg_result = 0;
    u64 result = 0;
    if (dlgproc != 0 && m_guest_call) {
        const u64 args[4] = {static_cast<u64>(hwnd), msg, wParam, lParam};
        result = m_guest_call(dlgproc, args, 4, m_is_64bit);
        if (!m_is_64bit) result = static_cast<u64>(static_cast<i64>(static_cast<i32>(result)));
    }
    if (result != 0) {
        if (is_direct_dialog_result(msg)) return result;
        const windowing::WindowData* win = m_hwnd_mgr.find(hwnd);
        return win != nullptr ? win->msg_result : 0;
    }
    return def_dlg_proc(hwnd, msg, wParam, lParam);
}

u64 DefWindowProcManager::predefined_dialog_procedure(HWND hwnd, u32 msg, u64 wParam, u64 lParam,
                                                      GuestAddr dlgproc) {
    const windowing::WindowData* win = m_hwnd_mgr.find(hwnd);
    const bool previous = t_dwp_ansi;
    t_dwp_ansi = win != nullptr && !win->unicode;
    const u64 result = dialog_procedure(hwnd, msg, wParam, lParam, dlgproc);
    t_dwp_ansi = previous;
    return result;
}

// The default processing of the predefined dialog procedure for a message
// the DLGPROC returned FALSE for (Learn "Dialog Box Default Message
// Processing"); every other message goes to DefWindowProc.
u64 DefWindowProcManager::def_dlg_proc(HWND hwnd, u32 msg, u64 wParam,
                                       u64 lParam) {
    switch (msg) {
    case WM::ACTIVATE:
        // Restores focus to the saved control when activated, otherwise saves
        // the control that has focus.
        if (m_dialog_activate) {
            m_dialog_activate(hwnd, (wParam & 0xFFFFu) != WA::INACTIVE);
        }
        return 0;
    case kWmCharToItem:
    case kWmCompareItem:
    case kWmVKeyToItem:
    case kWmInitDialog:
        return 0;
    case WM::ERASEBKGND:
        return dialog_erase_background(hwnd, wParam);
    case WM::CLOSE:
        return dialog_close(hwnd);
    case 0x0028:  // WM_NEXTDLGCTL
        return m_dialog_mgr ? m_dialog_mgr->next_dlg_ctl(hwnd, wParam, lParam) : 0;
    case WM::SETFOCUS:
        // Learn: the saved control, else the first tab stop (the first
        // control without one); a dialog without controls keeps the focus.
        if (m_dialog_activate) m_dialog_activate(hwnd, true);
        if (m_dialog_mgr) m_dialog_mgr->focus_dialog_on_setfocus(hwnd);
        return 0;
    case 0x0018:  // WM_SHOWWINDOW
        // Learn: saves the focus control when the dialog is being hidden.
        if (wParam == 0 && m_dialog_activate) m_dialog_activate(hwnd, false);
        return def_window_proc(hwnd, msg, wParam, lParam);
    case kDmGetDefId:
        return dialog_get_default_id(hwnd);
    case kDmSetDefId:
        return dialog_set_default_id(hwnd, static_cast<u32>(wParam));
    case kWmGetFont: {
        // The dialog's DS_SETFONT font, 0 without one (measured).
        const windowing::WindowData* win = m_hwnd_mgr.find(hwnd);
        return win != nullptr ? win->hfont : 0;
    }
    case kWmNcDestroy: {
        // Frees the DS_SETFONT font, then DefWindowProc.
        windowing::WindowData* win = m_hwnd_mgr.find(hwnd);
        if (win != nullptr && win->hfont != 0 && m_gdi_mgr) {
            (void)m_gdi_mgr->delete_object(static_cast<Handle>(win->hfont));
            win->hfont = 0;
        }
        return def_window_proc(hwnd, msg, wParam, lParam);
    }
    default:
        return def_window_proc(hwnd, msg, wParam, lParam);
    }
}

void impl_DefDlgProcW(Marshaler& m, DefWindowProcManager& dwp) {
    auto hwnd   = static_cast<windowing::HWND>(m.arg(0));
    auto msg    = static_cast<u32>(m.arg(1));
    auto wParam = m.arg(2);
    auto lParam = m.arg(3);
    dwp.set_is_64bit(m.cpu_is_64bit());
    // DefDlgProc "carries out the same default message processing as the
    // window procedure for the predefined dialog box, which includes calling
    // the dialog box procedure" (Learn, Custom Dialog Boxes): a custom dialog
    // class's procedure gets DWLP_DLGPROC's handling first. A DLGPROC that is
    // itself the window procedure only gets the defaults (it must not call
    // DefDlgProc; doing so would recurse).
    const GuestAddr dlgproc = dwp.dialog_dlgproc_for_def_dlg_proc(hwnd);
    const u64 result = dlgproc != 0 ? dwp.dialog_procedure(hwnd, msg, wParam, lParam, dlgproc)
                                    : dwp.def_dlg_proc(hwnd, msg, wParam, lParam);
    m.set_return(static_cast<u64>(result));
}

void impl_DefDlgProcA(Marshaler& m, DefWindowProcManager& dwp) {
    const bool previous = t_dwp_ansi;
    t_dwp_ansi = true;
    impl_DefDlgProcW(m, dwp);
    t_dwp_ansi = previous;
}

// =============================================================================
// Export Registration
// =============================================================================

namespace {

constexpr ExportRow<DefWindowProcManager> kDefWindowProcExports[] = {
    row<DefWindowProcManager, impl_DefWindowProcW>("DefWindowProcW", 1, 16),
    row<DefWindowProcManager, impl_DefWindowProcA>("DefWindowProcA", 2, 16),
    row<DefWindowProcManager, impl_DefDlgProcW>("DefDlgProcW", 0, 16),
    row<DefWindowProcManager, impl_DefDlgProcA>("DefDlgProcA", 0, 16),
};

} // namespace

DllExports make_def_window_proc_exports(DefWindowProcManager& dwp) {
    DllExports exports;
    append_rows(exports, kDefWindowProcExports, dwp);
    return exports;
}

} // namespace vitreo::winapi::user32
