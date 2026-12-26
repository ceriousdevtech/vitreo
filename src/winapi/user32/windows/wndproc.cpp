// SPDX-License-Identifier: LGPL-2.1-only

/// @file wndproc.cpp
/// @brief CallWindowProcA/W and the native control procedures.
///
/// Calls a window procedure by address, including the procedures behind the
/// system classes, with the owner-draw and control-color requests those
/// controls make of their parent.

#include "winapi/user32/painting/command_link.hpp"
#include "windowing/cocoa/cocoa_bridge.hpp"
#include "winapi/user32/painting/sys_colors.hpp"
#include "winapi/user32/ansi_text.hpp"
#include "winapi/user32/user32_ext.hpp"
#include "winapi/user32/user32_internal.hpp"
#include "winapi/user32/user32_errors.hpp"
#include "winapi/user32/classes/system_classes.hpp"
#include "winapi/common/display_device_identity.hpp"
#include "winapi/user32/painting/painting.hpp"
#include "winapi/user32/messages/message_loop.hpp"
#include "winapi/user32/messages/message_send.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/kernel32/memory/global_local.hpp"
#include "winapi/system/ntdll/loader/module.hpp"
#include "winapi/kernel32/process/process.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "winapi/graphics/gdi32/gdi32.hpp"
#include "graphics/contracts/backend_device.hpp"
#include "windowing/model/hwnd_manager.hpp"
#include "ipc/ipc_gate.hpp"
#include "ipc/hwnd_registry.hpp"
#include "windowing/resources/dialog_template.hpp"
#include "windowing/resources/resource_walker.hpp"
#include "winapi/user32/classes/window_class.hpp"
#include "winapi/user32/windows/window.hpp"
#include "winapi/user32/windows/draw_item_layout.hpp"
#include "winapi/user32/windows/sdk_creation_layouts.hpp"
#include "winapi/user32/dialogs/dialog.hpp"
#include "winapi/user32/windows/show_window.hpp"
#include "winapi/user32/resources/resources.hpp"
#include "winapi/user32/painting/frame_drawing.hpp"
#include "core/pe/parser/pe_structures.hpp"
#include "vitreo/result.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace vitreo::winapi::inline user32 {

namespace {

// Owner-draw controls (MS Learn: BS_OWNERDRAW / SS_OWNERDRAW, DRAWITEMSTRUCT).
// The BUTTON/STATIC class proc paints nothing itself -- it asks the parent to
// draw the control with WM_DRAWITEM. Skinned installers (EA's AutoRun menu)
// put all their button artwork and text there, so a control whose class proc
// ignores WM_PAINT stays blank while remaining clickable.
constexpr u32 kLowStyleMask  = 0x0000000F;
constexpr u32 kBsOwnerDraw   = 0x0000000B;
constexpr u32 kSsOwnerDraw   = 0x0000000D;
constexpr u16 kAtomButton    = 0x0080;
constexpr u16 kAtomStatic    = 0x0082;
constexpr u32 kOdtButton     = 4;
constexpr u32 kOdtStatic     = 5;
constexpr u32 kOdaDrawEntire = 0x0001;
constexpr u32 kOdsDisabled   = 0x0004;
constexpr u32 kWmDrawItem    = 0x002B;
// Each synchronous callback owns its storage. A global address aliases nested
// WM_DRAWITEM deliveries and outlives its GuestMemory when a runtime is replaced.
struct OwnerDrawScratch {
    GuestMemory& memory;
    GuestAddr address = 0;
    explicit OwnerDrawScratch(GuestMemory& guest_memory) : memory(guest_memory) {
        address = memory.map_first_fit(0x3E100000, 4096, MemoryProtection::ReadWrite);
    }
    ~OwnerDrawScratch() { if (address) (void)memory.unmap_region(address, 4096); }
    OwnerDrawScratch(const OwnerDrawScratch&) = delete;
    OwnerDrawScratch& operator=(const OwnerDrawScratch&) = delete;
};

/// Returns ODT_BUTTON / ODT_STATIC when @p win is owner-drawn, else 0.
u32 owner_draw_type(const windowing::WindowData& win) {
    const u32 low = win.style & kLowStyleMask;
    if ((win.class_atom == kAtomButton || win.native_control_class == L"Button") && low == kBsOwnerDraw) return kOdtButton;
    if ((win.class_atom == kAtomStatic || win.native_control_class == L"Static") && low == kSsOwnerDraw) return kOdtStatic;
    return 0;
}

/// A STATIC whose host is a text label: SS_LEFT, SS_CENTER, SS_RIGHT,
/// SS_SIMPLE, SS_LEFTNOWORDWRAP (Learn Static Control Styles).
bool is_text_static(const windowing::WindowData& win) {
    if (win.class_atom != kAtomStatic && win.native_control_class != L"Static") return false;
    const u32 type = win.style & 0x1Fu;
    return type == 0x0 || type == 0x1 || type == 0x2 || type == 0xB || type == 0xC;
}
constexpr u32 kWmCtlColorEdit    = 0x0133;
constexpr u32 kWmCtlColorListBox = 0x0134;
constexpr u32 kWmCtlColorStatic  = 0x0138;
constexpr i32 kOpaque = 2;  // OPAQUE background mode
constexpr u16 kAtomEdit    = 0x0081;
constexpr u16 kAtomListBox = 0x0083;
constexpr u32 kEsReadOnly  = 0x0800;

/// The WM_CTLCOLOR* message a natively hosted control sends its parent
/// when it draws, or 0. Learn WM_CTLCOLORSTATIC: read-only and disabled
/// edit controls send it instead of WM_CTLCOLOREDIT; WM_CTLCOLORLISTBOX
/// for a list box (an owner-drawn, no-string one is guest-painted).
u32 control_color_message(const windowing::WindowData& win) {
    if (is_text_static(win)) return kWmCtlColorStatic;
    if (win.class_atom == kAtomEdit || win.native_control_class == L"Edit") {
        return ((win.style & kEsReadOnly) != 0 || !win.enabled) ? kWmCtlColorStatic : kWmCtlColorEdit;
    }
    if (win.class_atom == kAtomListBox || win.native_control_class == L"ListBox") {
        const bool guest_painted = (win.style & 0x30u) == 0x10u && (win.style & 0x40u) == 0;
        return guest_painted ? 0u : kWmCtlColorListBox;
    }
    return 0;
}

} // namespace

void User32ExtManager::request_control_colors(windowing::HWND hwnd) {
    // A control asks its parent for its colours each time it is drawn
    // (Learn WM_CTLCOLORSTATIC / WM_CTLCOLOREDIT / WM_CTLCOLORLISTBOX): the
    // parent sets the text colour, background mode and colour on the DC it
    // is handed and returns the brush the control fills its background with
    // (a dialog procedure returns it directly). The host view draws the
    // control, so the DC is a memory DC: a window DC on a native view flushes
    // a blank overlay over it. A zero result is the default handling.
    if (!m_gdi_mgr || !m_msgsend_mgr) return;
    const auto* win = m_hwnd_mgr.find(hwnd);
    if (!win || win->parent == windowing::NULL_HWND) return;
    const u32 message = control_color_message(*win);
    if (message == 0) return;
    const Handle dc = m_gdi_mgr->create_compatible_dc(0);
    if (dc == 0) return;
    const u64 brush = m_msgsend_mgr->send_message(win->parent, message,
                                                  static_cast<u64>(dc), static_cast<u64>(hwnd));
    if (brush != 0 && m_hwnd_mgr.find(hwnd) != nullptr) {
        windowing::ControlHost::ControlColors colors;
        colors.text = m_gdi_mgr->get_text_color(dc);
        u32 fill = 0;
        if (m_gdi_mgr->lookup_brush_color(static_cast<Handle>(brush), &fill)) colors.fill = fill;
        if (m_gdi_mgr->get_bk_mode(dc) == kOpaque) colors.text_background = m_gdi_mgr->get_bk_color(dc);
        (void)m_host.set_control_colors(hwnd, colors);
        VITREO_TRACE("[ctlcolor] WM_CTLCOLOR 0x%x hwnd=0x%x brush=0x%llx text=0x%06x fill=%s bk=%s\n",
                     message, hwnd, static_cast<unsigned long long>(brush), colors.text,
                     colors.fill ? "solid" : "none", colors.text_background ? "opaque" : "transparent");
    }
    (void)m_gdi_mgr->delete_dc(dc);
}


// ---------- Window procedure / class ----------

void User32ExtManager::impl_CallWindowProcW(Marshaler& m) {
    call_window_proc_impl(m, /*ansi=*/false);
}

void User32ExtManager::impl_CallWindowProcA(Marshaler& m) {
    call_window_proc_impl(m, /*ansi=*/true);
}

void User32ExtManager::call_window_proc_impl(Marshaler& m, bool ansi) {
    // CallWindowProc's own signature: (prev, hwnd, msg, wParam, lParam).
    // Measured (s1win_api_probe callwindowproc*_null_proc): a NULL
    // procedure returns 0 without calling anything.
    if (m.arg_ptr(0) == 0) {
        m.set_return(0u);
        return;
    }
    call_window_proc_values(m, m.arg_ptr(0),
                            static_cast<windowing::HWND>(m.arg(1)),
                            static_cast<u32>(m.arg(2)), m.arg(3), m.arg(4),
                            ansi);
}

/// The native-control default proc, reachable as a real callable address.
///
/// A guest that subclasses a Cocoa-backed control gets the previous procedure
/// from SetWindowLongPtr(GWLP_WNDPROC) and is entitled to CALL it directly --
/// that is the documented Windows pattern, and Ark's server console does
/// exactly that. The address used to be a bare sentinel constant pointing at
/// unmapped memory, so the direct call landed on int3 padding and raised
/// STATUS_ILLEGAL_INSTRUCTION; the console's paint handler died on every
/// message and its text area stayed blank. Registering this as a thunk gives
/// the sentinel a real body with the same behaviour CallWindowProc gives it.
void User32ExtManager::impl_VitreoNativeControlProc(Marshaler& m) {
    // A wndproc's signature: (hwnd, msg, wParam, lParam).
    call_window_proc_values(m, static_cast<GuestAddr>(native_control_wndproc_address()),
                            static_cast<windowing::HWND>(m.arg(0)),
                            static_cast<u32>(m.arg(1)), m.arg(2), m.arg(3),
                            /*ansi=*/false);
}

void User32ExtManager::native_control_proc(Marshaler& m, bool ansi) {
    call_window_proc_values(m, static_cast<GuestAddr>(native_control_wndproc_address()),
                            static_cast<windowing::HWND>(m.arg(0)),
                            static_cast<u32>(m.arg(1)), m.arg(2), m.arg(3), ansi);
}

void User32ExtManager::module_class_proc(Marshaler& m, std::wstring_view base_class, bool ansi) {
    const auto hwnd = static_cast<windowing::HWND>(m.arg(0));
    const u32 msg = static_cast<u32>(m.arg(1));
    if (msg == windowing::WM::NCCREATE) {
        const windowing::WindowData* win = m_hwnd_mgr.find(hwnd);
        // A window of the class itself was built as its control; a
        // superclass's window (another class name, its own procedure) is
        // bound now, as on Windows the class procedure initializes it here.
        const bool own = win && ascii_iequals(win->class_name, base_class);
        if (win && !own && win->native_control_class.empty()) {
            const bool initialized = m_system_control_initializer &&
                m_system_control_initializer(m, hwnd, base_class, m.arg(3), ansi);
            m.set_return(initialized ? 1u : 0u);
            return;
        }
    }
    native_control_proc(m, ansi);
}

void User32ExtManager::impl_VitreoSystemControlProc(Marshaler& m,
                                                  std::wstring_view base_class, bool ansi) {
    call_window_proc_values(m, system_class_wndproc(base_class, ansi),
        static_cast<windowing::HWND>(m.arg(0)), static_cast<u32>(m.arg(1)),
        m.arg(2), m.arg(3), ansi);
}

void User32ExtManager::call_native_control_class_proc(
    Marshaler& m, windowing::HWND hwnd, u32 msg, u64 wParam, u64 lParam,
    bool ansi) {
    if (m_msgsend_mgr &&
        m_msgsend_mgr->dispatch_marshaled_control(
            m, hwnd, msg, wParam, lParam, ansi, /*force_native=*/true)) {
        VITREO_TRACE(
            "[user32_ext] CallWindowProc: native control hwnd=0x%x msg=0x%x "
            "wp=0x%llx lp=0x%llx ansi=%d -> handled 0x%llx\n",
            hwnd, msg, static_cast<unsigned long long>(wParam),
            static_cast<unsigned long long>(lParam), ansi ? 1 : 0,
            static_cast<unsigned long long>(m.return_value()));
        return;
    }
    if (m_msgsend_mgr && msg == windowing::WM::SETTEXT && lParam != 0) {
        std::wstring ws;
        if (ansi) {
            auto str_res =
                m.read_ansi_string(static_cast<GuestAddr>(lParam));
            if (str_res.is_ok()) {
                ws = ansi_text::text_from_acp(str_res.value());
            }
        } else {
            auto str_res =
                m.read_wide_string(static_cast<GuestAddr>(lParam));
            if (str_res.is_ok()) {
                ws = utf8_to_wstring(str_res.value());
            }
        }
        if (auto* w = m_hwnd_mgr.find(hwnd)) {
            w->title = ws;
        }
        (void)m_msgsend_mgr->set_control_text(hwnd, ws);
        m.set_return(1u);
        return;
    }
    // WM_GETTEXT / WM_GETTEXTLENGTH through the class procedure (VCL's
    // TEdit.Text reaches the EDIT proc this way). Learn WM_GETTEXT:
    // wParam = buffer size in characters including the NUL; copies at
    // most wParam-1 characters, NUL-terminates, returns the count copied.
    // WM_GETTEXTLENGTH: the length in characters (bytes for the A form).
    if (m_msgsend_mgr &&
        (msg == windowing::WM::GETTEXT ||
         msg == windowing::WM::GETTEXTLENGTH)) {
        std::wstring text;
        if (m_msgsend_mgr->bridge().has_control_view(hwnd)) {
            text = m_msgsend_mgr->get_control_text(hwnd);
        } else if (const auto* w = m_hwnd_mgr.find(hwnd)) {
            text = w->title;
        }
        const std::string ansi_text_bytes =
            ansi ? ansi_text::to_ansi(text) : std::string{};
        const u32 len = ansi ? static_cast<u32>(ansi_text_bytes.size())
                             : static_cast<u32>(text.size());
        if (msg == windowing::WM::GETTEXTLENGTH) {
            m.set_return(static_cast<u64>(len));
            return;
        }
        const u32 max_count = static_cast<u32>(wParam);
        if (max_count == 0 || lParam == 0) {
            m.set_return(0u);
            return;
        }
        const GuestAddr buf = static_cast<GuestAddr>(lParam);
        const u32 n = std::min(len, max_count - 1);
        for (u32 i = 0; i < n; ++i) {
            if (ansi) {
                (void)m.write_u8(buf + i, static_cast<u8>(ansi_text_bytes[i]));
            } else {
                (void)m.write_u16(buf + i * 2, static_cast<u16>(text[i]));
            }
        }
        if (ansi) {
            (void)m.write_u8(buf + n, 0);
        } else {
            (void)m.write_u16(buf + n * 2, 0);
        }
        m.set_return(static_cast<u64>(n));
        return;
    }
    // Check boxes and radio buttons are drawn here, with GDI, in the
    // control's font (paint_check_button).
    // WM_PRINT / WM_PRINTCLIENT draw the same into the DC in wParam.
    if ((msg == windowing::WM::PAINT || msg == 0x0317 || msg == 0x0318) &&
        paint_check_button(m, hwnd, wParam)) {  // WM_PAINT: a DC in wParam is drawn into
        m.set_return(0);
        return;
    }
    // comctl32 v6 command links (painting/command_link.hpp), the same way.
    if ((msg == windowing::WM::PAINT || msg == 0x0317 || msg == 0x0318) && paint_command_link(hwnd, wParam)) {
        m.set_return(0);
        return;
    }
    // Each time the control draws it asks its parent for its colours.
    if (msg == windowing::WM::PAINT) request_control_colors(hwnd);
    // BS_OWNERDRAW / SS_OWNERDRAW: the class proc's WM_PAINT sends
    // WM_DRAWITEM to the parent, which does all of the drawing.
    if (msg == windowing::WM::PAINT && m_paint_mgr && m_msgsend_mgr) {
        auto* win = m_hwnd_mgr.find(hwnd);
        const u32 ctl_type = win ? owner_draw_type(*win) : 0;
        if (win && ctl_type != 0 && win->parent != windowing::NULL_HWND) {
            OwnerDrawScratch scratch(m.memory());
            const GuestAddr dis = scratch.address;
            if (dis == 0) {
                m.set_return(0);
                return;
            }
            PaintStruct ps{};
            const u64 hdc =
                m_paint_mgr->begin_paint(static_cast<u64>(hwnd), ps);
            if (hdc != 0) {
                const i32 cw =
                    win->client_rect.right - win->client_rect.left;
                const i32 ch =
                    win->client_rect.bottom - win->client_rect.top;
                const bool wide = m.cpu_is_64bit();
                const auto& layout = wide ? detail::draw_item_layout64 : detail::draw_item_layout32;
                for (u32 off = 0; off < layout.size; off += 4) {
                    (void)m.write_u32(dis + off, 0);
                }
                (void)m.write_u32(dis + layout.CtlType, ctl_type);
                (void)m.write_u32(dis + layout.CtlID, win->ctrl_id);
                (void)m.write_u32(dis + layout.itemAction, kOdaDrawEntire);
                (void)m.write_u32(dis + layout.itemState, win->enabled ? 0u : kOdsDisabled);
                if (wide) {
                    (void)m.write_u64(dis + layout.hwndItem, hwnd);
                    (void)m.write_u64(dis + layout.hDC, hdc);
                } else {
                    (void)m.write_u32(dis + layout.hwndItem, static_cast<u32>(hwnd));
                    (void)m.write_u32(dis + layout.hDC, static_cast<u32>(hdc));
                }
                (void)m.write_u32(dis + layout.rcItem_right, static_cast<u32>(cw));
                (void)m.write_u32(dis + layout.rcItem_bottom, static_cast<u32>(ch));
                VITREO_TRACE(
                    "[ownerdraw] WM_DRAWITEM hwnd=0x%x parent=0x%x id=%u "
                    "type=%u hdc=0x%llx rc=%dx%d\n",
                    hwnd, win->parent, win->ctrl_id, ctl_type,
                    static_cast<unsigned long long>(hdc), cw, ch);
                // On Windows an owner-draw control paints into the
                // dialog's own surface, so whatever the parent's handler
                // leaves untouched keeps showing the dialog background --
                // for a skinned installer, its artwork. Vitreo gives the
                // control a private framebuffer that SoftBitmap::resize
                // fills with opaque white, which would punch a white
                // rectangle through that artwork wherever the handler only
                // draws a label. Start it fully transparent instead so the
                // untouched pixels composite away.
                if (m_gdi_mgr) {
                    m_gdi_mgr->clear_window_framebuffer(
                        static_cast<u64>(hwnd));
                }
                m_msgsend_mgr->send_message(
                    win->parent, kWmDrawItem,
                    static_cast<u64>(win->ctrl_id),
                    static_cast<u64>(dis));
                // EndPaint flushes the control's framebuffer to its Cocoa
                // overlay, which is what makes the parent's drawing show.
                (void)m_paint_mgr->end_paint(static_cast<u64>(hwnd), ps);
                m.set_return(0);
                return;
            }
        }
    }
    // A top-level window of a system control class is still a window:
    // what its control procedure does not handle is DefWindowProc's, as
    // for any class procedure (frame and client rectangle, WM_CLOSE,
    // activation; toplevel_control_probe.expected "client=284x161").
    const windowing::WindowData* live = m_hwnd_mgr.find(hwnd);
    // The comctl32 class procedures that paint and take input themselves
    // (no host control behind them: control_header, control_statusbar,
    // control_rebar, control_toolbar, control_tab, control_treeview) leave
    // what they do not handle to DefWindowProc (WM_NCHITTEST HTCLIENT,
    // WM_SETCURSOR, WM_NCCALCSIZE, ...), as in comctl32. Returning 0 there
    // made WM_NCHITTEST HTNOWHERE, so a subclassed toolbar never got its
    // button-down.
    const bool self_drawn = live && is_self_drawn_control_class(live->control_class_name());
    if (live && (!(live->style & windowing::WS::CHILD) || self_drawn) && m_default_window_proc &&
        msg != windowing::WM::PAINT) {
        m.set_return(m_default_window_proc(hwnd, msg, wParam, lParam, ansi, m.cpu_is_64bit()));
        return;
    }
    VITREO_TRACE(
        "[user32_ext] CallWindowProc: native control hwnd=0x%x msg=0x%x "
        "unhandled -> 0\n",
        hwnd, msg);
    m.set_return(0);
    return;
}

bool User32ExtManager::paint_check_button(Marshaler& m, windowing::HWND hwnd, u64 supplied_dc) {
    // BS_CHECKBOX / BS_AUTOCHECKBOX / BS_3STATE / BS_AUTO3STATE /
    // BS_RADIOBUTTON / BS_AUTORADIOBUTTON (not BS_PUSHLIKE): the box and the
    // label are drawn within the window rectangle the guest gave the button,
    // the label with GDI in the button's font (the font the guest measured
    // the label with), as Windows does. Measured layout
    // (checkbox_layout_probe, x86 = x64, MS Shell Dlg 8): a 13x13 box at x 0,
    // centred vertically; the label from x 16 with comctl32 v6 (x 18 without),
    // centred vertically, clipped at the right edge; BS_LEFTTEXT puts the
    // label at x 0 and the box at the right edge. The parent colours it with
    // WM_CTLCOLORSTATIC (v5 and v6).
    constexpr u32 kBsTypeMask = 0xF, kBsCheckBox = 0x2, kBsAutoCheckBox = 0x3, kBsRadioButton = 0x4,
                  kBs3State = 0x5, kBsAuto3State = 0x6, kBsAutoRadioButton = 0x9;
    constexpr u32 kBsLeftText = 0x20, kBsPushLike = 0x1000, kBsMultiLine = 0x2000;
    constexpr u32 kBsHAlignMask = 0x300, kBsLeft = 0x100, kBsRight = 0x200, kBsCenter = 0x300;
    constexpr u32 kBsVAlignMask = 0xC00, kBsTop = 0x400, kBsBottom = 0x800;
    constexpr u32 kBmGetState = 0xF2, kBstChecked = 1, kBstIndeterminate = 2, kBstPushed = 4;
    constexpr u32 kWmCtlColorStatic = 0x138;
    constexpr u32 kDfcButton = 4, kDfcsButtonCheck = 0, kDfcsButtonRadio = 4, kDfcsButton3State = 8,
                  kDfcsInactive = 0x100, kDfcsPushed = 0x200, kDfcsChecked = 0x400;
    constexpr u32 kDtLeft = 0, kDtCenter = 1, kDtRight = 2, kDtVCenter = 4, kDtBottom = 8, kDtWordBreak = 0x10,
                  kDtSingleLine = 0x20;
    constexpr i32 kBox = 13;
    (void)m;
    if (!m_gdi_mgr || !m_paint_mgr || !m_msgsend_mgr) return false;
    windowing::WindowData* win = m_hwnd_mgr.find(hwnd);
    // A subclassed or superclassed button (VCL's TNewRadioButton, a theme
    // engine) reaches this class procedure through CallWindowProc and is
    // painted here as any other: the native button behind it is transparent.
    if (win == nullptr || !(win->style & windowing::WS::CHILD)) return false;
    {
        const std::wstring_view cls = win->control_class_name();
        if (cls.size() != 6) return false;
        for (usize i = 0; i < 6; ++i) {
            wchar_t c = cls[i];
            if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c - L'A' + L'a');
            if (c != L"button"[i]) return false;
        }
    }
    const u32 type = win->style & kBsTypeMask;
    const bool radio = type == kBsRadioButton || type == kBsAutoRadioButton;
    const bool three = type == kBs3State || type == kBsAuto3State;
    if (!(radio || three || type == kBsCheckBox || type == kBsAutoCheckBox) || (win->style & kBsPushLike)) {
        return false;
    }
    PaintStruct ps{};
    const u64 hdc = supplied_dc != 0 ? supplied_dc : m_paint_mgr->begin_paint(static_cast<u64>(hwnd), ps);
    if (hdc == 0) return false;
    const auto dc = static_cast<Handle>(hdc);
    const i32 cw = win->client_rect.width(), ch = win->client_rect.height();
    const u32 style = win->style;
    const bool enabled = win->enabled;  // EnableWindow's state (WS_DISABLED is its creation form)
    const windowing::HWND parent = win->parent;
    const u64 font = win->hfont;
    const std::wstring text = win->title;
    // The button's own surface starts clear (the parent shows through, as
    // under a Windows button), also when a subclass did BeginPaint itself and
    // forwards WM_PAINT with that DC; a memory or print DC is drawn as is.
    if (supplied_dc == 0 || m_gdi_mgr->window_from_dc(dc) == static_cast<Handle>(hwnd)) {
        m_gdi_mgr->clear_window_framebuffer(static_cast<u64>(hwnd));
    }
    if (font != 0) (void)m_gdi_mgr->select_object(dc, static_cast<Handle>(font));
    // The parent's background first, as the themed button does
    // (DrawThemeParentBackground: WM_ERASEBKGND then WM_PRINTCLIENT to the
    // parent, offset to the button). radio_repaint_probe (interactive, x86 =
    // x64): a v6 radio on a NULL_BRUSH parent shows the parent's background
    // and repaints idempotently. Without v6 Windows leaves the old pixels
    // there (a hollow brush smears on repaint); here the button's surface is
    // its own layer, so the parent's background is what a first paint shows
    // and the host glyph (alpha-blended) needs an opaque background.
    if (parent != windowing::NULL_HWND) {
        i32 vx = 0, vy = 0;
        (void)m_gdi_mgr->get_viewport_org(dc, vx, vy);
        (void)m_gdi_mgr->set_viewport_org(dc, vx - win->rect.left, vy - win->rect.top);
        (void)m_msgsend_mgr->send_message(parent, 0x0014, hdc, 0);  // WM_ERASEBKGND
        if (m_hwnd_mgr.find(hwnd) != nullptr) {
            (void)m_msgsend_mgr->send_message(parent, 0x0318, hdc, 4);  // WM_PRINTCLIENT(PRF_CLIENT)
        }
        if (m_hwnd_mgr.find(hwnd) == nullptr) return true;
        (void)m_gdi_mgr->set_viewport_org(dc, vx, vy);
    }
    // Then the parent's WM_CTLCOLORSTATIC brush and text colour. A solid
    // brush, a system colour brush (GetSysColorBrush, DXSETUP's COLOR_WINDOW)
    // included, fills the button ("white": idempotent, box centre white); a
    // hollow brush leaves the background.
    (void)m_gdi_mgr->set_text_color(dc, sys_colors::get(8));  // COLOR_WINDOWTEXT
    (void)m_gdi_mgr->set_bk_color(dc, sys_colors::get(15));   // COLOR_BTNFACE
    const u64 brush = parent != windowing::NULL_HWND
        ? m_msgsend_mgr->send_message(parent, kWmCtlColorStatic, hdc, static_cast<u64>(hwnd)) : 0;
    if (m_hwnd_mgr.find(hwnd) == nullptr) return true;
    if (brush != 0) {
        u32 colour = 0;
        if (m_gdi_mgr->brush_fill_color(dc, static_cast<Handle>(brush), colour)) {
            (void)m_gdi_mgr->fill_rect_gdi(dc, 0, 0, cw, ch, colour);
        } else if (const auto sys = sys_colors::from_brush(brush)) {
            (void)m_gdi_mgr->fill_rect_gdi(dc, 0, 0, cw, ch, *sys);
        } else {
            (void)m_gdi_mgr->fill_rect_with_brush(dc, 0, 0, cw, ch, static_cast<Handle>(brush));
        }
    }
    const u64 state = m_msgsend_mgr->send_message(hwnd, kBmGetState, 0, 0);
    // The box.
    const bool left_text = (style & kBsLeftText) != 0;
    const i32 box_x = left_text ? std::max(0, cw - kBox) : 0;
    i32 box_y = (ch - kBox) / 2;
    if ((style & kBsVAlignMask) == kBsTop) box_y = 0;
    else if ((style & kBsVAlignMask) == kBsBottom) box_y = std::max(0, ch - kBox);
    Rect box{box_x, std::max(0, box_y), box_x + kBox, std::max(0, box_y) + kBox};
    // Without comctl32 v6 the radio circle is 12x12 at (1, 0) of the box
    // ("radio_serial" v5: box_x 1..12, box_y 0..11).
    if (radio && !m_msgsend_mgr->common_controls_v6()) box = Rect{box.left + 1, box.top, box.right, box.bottom - 1};
    u32 dfcs = radio ? kDfcsButtonRadio : (three ? kDfcsButton3State : kDfcsButtonCheck);
    if ((state & (kBstChecked | kBstIndeterminate)) != 0) dfcs |= kDfcsChecked;
    if (three && (state & kBstIndeterminate) != 0) dfcs = kDfcsButton3State | kDfcsChecked;
    if ((state & kBstPushed) != 0) dfcs |= kDfcsPushed;
    if (!enabled) dfcs |= kDfcsInactive;
    (void)user_draw::draw_frame_control(*m_gdi_mgr, dc, box, kDfcButton, dfcs);
    // The label.
    const i32 text_offset = m_msgsend_mgr->common_controls_v6() ? 16 : 18;
    i32 left = left_text ? 0 : text_offset;
    i32 right = left_text ? std::max(0, cw - kBox - (text_offset - kBox)) : cw;
    i32 top = 0, bottom = ch;
    u32 format = (style & kBsMultiLine) ? kDtWordBreak : (kDtSingleLine | kDtVCenter);
    switch (style & kBsHAlignMask) {
    case kBsCenter: format |= kDtCenter; break;
    case kBsRight: format |= kDtRight; break;
    case kBsLeft: default: format |= kDtLeft; break;  // BS_LEFTTEXT too ("check_lefttext" text at x 0)
    }
    if (!(style & kBsMultiLine)) {
        if ((style & kBsVAlignMask) == kBsTop) format &= ~kDtVCenter;
        else if ((style & kBsVAlignMask) == kBsBottom) format = (format & ~kDtVCenter) | kDtBottom;
    }
    (void)m_gdi_mgr->set_bk_mode(dc, 1);  // TRANSPARENT
    if (!enabled) (void)m_gdi_mgr->set_text_color(dc, sys_colors::get(17));  // COLOR_GRAYTEXT
    (void)m_gdi_mgr->draw_text(dc, wstring_to_utf8(text), left, top, right, bottom, format);
    if (supplied_dc == 0) (void)m_paint_mgr->end_paint(static_cast<u64>(hwnd), ps);
    return true;
}

bool User32ExtManager::paint_command_link(windowing::HWND hwnd, u64 supplied_dc) {
    // BS_COMMANDLINK / BS_DEFCOMMANDLINK with comctl32 v6 (command_link.hpp):
    // the parent's WM_CTLCOLORBTN brush, then the state's frame, the glyph,
    // the title and the note.
    constexpr u32 kWmCtlColorBtn = 0x135, kWmQueryUiState = 0x0129, kUisfHideFocus = 1, kUisfHideAccel = 2;
    constexpr u32 kBmGetState = 0xF2, kBstPushed = 4, kBstFocus = 8, kBstHot = 0x200;
    if (!m_gdi_mgr || !m_paint_mgr || !m_msgsend_mgr || !m_msgsend_mgr->common_controls_v6()) return false;
    windowing::WindowData* win = m_hwnd_mgr.find(hwnd);
    if (win == nullptr || win->wndproc != 0 || !(win->style & windowing::WS::CHILD)) return false;
    const u32 type = win->style & 0xF;
    if (type != 0xE && type != 0xF) return false;
    {
        const std::wstring_view cls = win->control_class_name();
        if (cls.size() != 6) return false;
        for (usize i = 0; i < 6; ++i) {
            wchar_t c = cls[i];
            if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c - L'A' + L'a');
            if (c != L"button"[i]) return false;
        }
    }
    PaintStruct ps{};
    const u64 hdc = supplied_dc != 0 ? supplied_dc : m_paint_mgr->begin_paint(static_cast<u64>(hwnd), ps);
    if (hdc == 0) return false;
    const auto dc = static_cast<Handle>(hdc);
    const i32 cw = win->client_rect.width(), ch = win->client_rect.height();
    const bool enabled = win->enabled;
    const windowing::HWND parent = win->parent;
    std::u16string window_text;
    for (wchar_t c : win->title) window_text.push_back(static_cast<char16_t>(c));
    std::u16string note;
    bool shield = false;
    (void)m_msgsend_mgr->command_link_extras(hwnd, note, shield);
    if (supplied_dc == 0) m_gdi_mgr->clear_window_framebuffer(static_cast<u64>(hwnd));
    const u64 brush = parent != windowing::NULL_HWND
        ? m_msgsend_mgr->send_message(parent, kWmCtlColorBtn, hdc, static_cast<u64>(hwnd)) : 0;
    if (m_hwnd_mgr.find(hwnd) == nullptr) return true;
    if (brush != 0) (void)m_gdi_mgr->fill_rect_with_brush(dc, 0, 0, cw, ch, static_cast<Handle>(brush));
    const u64 state = m_msgsend_mgr->send_message(hwnd, kBmGetState, 0, 0);
    const u64 ui = m_msgsend_mgr->send_message(hwnd, kWmQueryUiState, 0, 0);
    command_link::PaintState paint;
    using S = command_link::State;
    paint.state = !enabled ? S::Disabled
                : (state & kBstPushed) ? S::Pressed
                : (state & kBstHot) ? S::Hot
                : type == 0xF ? S::Defaulted : S::Normal;
    paint.shield = shield;
    paint.focus_rect = (state & kBstFocus) != 0 && (ui & kUisfHideFocus) == 0;
    paint.hide_prefix = (ui & kUisfHideAccel) != 0;
    command_link::paint(*m_gdi_mgr, m_gdi_mgr->cocoa_bridge(), dc, cw, ch,
                        command_link::split(window_text, note), paint);
    if (supplied_dc == 0) (void)m_paint_mgr->end_paint(static_cast<u64>(hwnd), ps);
    return true;
}

void User32ExtManager::call_window_proc_values(
    Marshaler& m, GuestAddr lpPrevWndFunc, windowing::HWND hwnd, u32 msg,
    u64 wParam, u64 lParam, bool ansi) {

    // Trace CallWindowProc for WM_COMMAND
    if (msg == 0x0111 && diag_logs_enabled()) { // WM_COMMAND
        std::fprintf(stderr,
            "[btn-diag] CallWindowProc: proc=0x%llx hwnd=0x%x WM_COMMAND id=%u ansi=%d\n",
            static_cast<unsigned long long>(lpPrevWndFunc), hwnd,
            static_cast<unsigned>(wParam & 0xFFFF), ansi ? 1 : 0);
    }
    // Trace CallWindowProc for the WM_USER+ range (application-defined
    // messages).
    if (msg >= 0x0400 && diag_logs_enabled()) {
        std::fprintf(stderr,
            "[cwp-diag] CallWindowProc: proc=0x%llx hwnd=0x%x msg=0x%x wParam=0x%llx\n",
            static_cast<unsigned long long>(lpPrevWndFunc), hwnd, msg,
            static_cast<unsigned long long>(wParam));
    }

    // Guard against infinite recursion. A subclass chain can store its own
    // wrapper as the previous wndproc when an earlier subclass never
    // restored the original.
    constexpr int MAX_CWP_DEPTH = 8;
    if (m_cwp_depth >= MAX_CWP_DEPTH) {
        VITREO_TRACE( "[user32_ext] CallWindowProc: recursion depth %d, returning 0\n",
                     m_cwp_depth);
        m.set_return(0);
        return;
    }

    // Self-call detection: if lpPrevWndFunc == the current wndproc of the
    // target window, calling it would recurse through the same subclass
    // wrapper.  Instead of dropping the message, chain to the original
    // (pre-subclass) wndproc if we have one.
    const windowing::WindowData* win = m_hwnd_mgr.find(hwnd);
    if (win && !find_system_class_by_wndproc(lpPrevWndFunc) &&
        static_cast<GuestAddr>(win->wndproc) == lpPrevWndFunc) {
        bool has_original = false;
        u64 original = 0;
        {
            std::lock_guard<std::mutex> procs(m_wndproc_mutex);
            auto orig_it = m_original_wndproc.find(hwnd);
            if (orig_it != m_original_wndproc.end()) {
                has_original = true;
                original = orig_it->second;
            }
        }
        if (has_original
            && static_cast<GuestAddr>(original) != lpPrevWndFunc
            && (original != 0 || is_native_host_control(*win))) {
            const u64 chain_to = (original != 0)
                ? original
                : kNativeControlWndProc;
            VITREO_TRACE( "[user32_ext] CallWindowProc: self-call detected "
                         "(proc=0x%llx == wndproc), chaining to original 0x%llx\n",
                         static_cast<unsigned long long>(lpPrevWndFunc),
                         static_cast<unsigned long long>(chain_to));
            lpPrevWndFunc = static_cast<GuestAddr>(chain_to);
        } else {
            // No original to chain to -- return 0 as DefWindowProc
            VITREO_TRACE( "[user32_ext] CallWindowProc: self-call detected "
                         "(proc=0x%llx == wndproc), no original, returning 0\n",
                         static_cast<unsigned long long>(lpPrevWndFunc));
            m.set_return(0);
            return;
        }
    }

    const auto* base_class = find_system_class_by_wndproc(lpPrevWndFunc);
    // The dialog class has no native control to bind: its procedure is
    // DefDlgProc, which handles WM_NCCREATE as DefWindowProc does.
    if (base_class && base_class->name == L"#32770") base_class = nullptr;
    if (base_class && msg == windowing::WM::NCCREATE) {
        // Mixed caller/base encodings need Windows code-page conversion of
        // the CREATESTRUCT strings. Do not claim successful initialization
        // while that conversion path is unsupported.
        if (lpPrevWndFunc == system_class_wndproc(base_class->name, !ansi)) {
            static std::once_flag once;
            std::call_once(once, [] {
                std::fprintf(stderr, "[vitreo] UNIMPLEMENTED user32!CallWindowProc: mixed A/W superclass creation\n");
            });
            m.set_return(0u);
            return;
        }
        const bool initialized = m_system_control_initializer &&
            m_system_control_initializer(m, hwnd, base_class->name, lParam, ansi);
        m.set_return(initialized ? 1u : 0u);
        return;
    }

    if (!base_class && msg == windowing::WM::NCCREATE && win && win->native_control_class.empty() &&
        is_module_native_class_proc(static_cast<u64>(lpPrevWndFunc))) {
        // CallWindowProc of a DLL-registered class's procedure (Msftedit's
        // RichEditWndProc, from GetClassInfo of RICHEDIT50W) by a superclass:
        // that class's procedure initializes the window.
        const std::wstring module_class = module_native_class_name(static_cast<u64>(lpPrevWndFunc));
        if (!ascii_iequals(win->class_name, module_class)) {
            const bool initialized = m_system_control_initializer &&
                m_system_control_initializer(m, hwnd, module_class, lParam, ansi);
            m.set_return(initialized ? 1u : 0u);
            return;
        }
    }
    if (!base_class && msg == windowing::WM::NCCREATE &&
        is_native_control_wndproc(static_cast<u64>(lpPrevWndFunc))) {
        // Generic hosted controls already have their real backing before
        // synchronous creation delivery. Acknowledge only that actual state
        // and a readable CREATESTRUCT of the caller's Windows ABI.
        std::array<u8, sizeof(sdk_creation::CREATESTRUCTW<u64>)> create{};
        const usize bytes = m.cpu_is_64bit()
            ? sizeof(sdk_creation::CREATESTRUCTW<u64>)
            : sizeof(sdk_creation::CREATESTRUCTW<u32>);
        const bool native_owner = win &&
            (is_native_host_control(*win) || !win->native_control_class.empty());
        const bool initialized = native_owner && lParam != 0 &&
            m.memory().read_bytes(static_cast<GuestAddr>(lParam), create.data(), bytes).is_ok() &&
            m_host.has_control_view(hwnd);
        if (!initialized && !native_owner) {
            // A window of another class forwarding its creation to a native
            // control's procedure, with no class named to bind it to.
            static std::once_flag once;
            std::call_once(once, [] {
                std::fprintf(stderr, "[vitreo] UNIMPLEMENTED user32!CallWindowProc: WM_NCCREATE of a superclass "
                                     "through a native control procedure with no base class\n");
            });
            set_last_error(error_codes::ERROR_CALL_NOT_IMPLEMENTED);
        }
        m.set_return(initialized ? 1u : 0u);
        return;
    }

    // Native Cocoa control Def*Proc, and a system class procedure the guest
    // forwarded to. The system procedure is a host thunk: invoking it as
    // guest code re-enters this function and drops the message. Run the
    // base control behavior here, including EM_STREAMIN on a subclassed edit.
    if (base_class || is_native_control_wndproc(static_cast<u64>(lpPrevWndFunc))) {
        call_native_control_class_proc(m, hwnd, msg, wParam, lParam, ansi);
        return;
    }

    if (!m_guest_call) {
        VITREO_TRACE( "[user32_ext] CallWindowProc: no guest_call wired\n");
        m.set_return(0);
        return;
    }

    bool is_64bit = m.cpu_is_64bit();
    u64 args[4] = {
        static_cast<u64>(hwnd),
        static_cast<u64>(msg),
        wParam,
        lParam
    };

    // The procedure a subclassed dialog chains to (what GWLP_WNDPROC gave
    // it) is the predefined dialog procedure around the DLGPROC.
    const windowing::WindowData* target = m_hwnd_mgr.find(hwnd);
    const bool dialog_procedure = target != nullptr && target->is_dialog && target->dlgproc != 0 &&
                                  lpPrevWndFunc == static_cast<GuestAddr>(target->dlgproc) &&
                                  static_cast<bool>(m_dialog_procedure);
    ++m_cwp_depth;
    u64 result = dialog_procedure ? m_dialog_procedure(hwnd, msg, wParam, lParam, lpPrevWndFunc, is_64bit)
                                  : m_guest_call(lpPrevWndFunc, args, 4, is_64bit);
    --m_cwp_depth;

    // Trace CallWindowProc return value for WM_COMMAND
    if (msg == 0x0111 && diag_logs_enabled()) { // WM_COMMAND
        std::fprintf(stderr,
            "[btn-diag] CallWindowProc result: proc=0x%llx hwnd=0x%x id=%u -> 0x%llx\n",
            static_cast<unsigned long long>(lpPrevWndFunc), hwnd,
            static_cast<unsigned>(wParam & 0xFFFF),
            static_cast<unsigned long long>(result));
    }
    // Trace CallWindowProc return for WM_USER+ range
    if (msg >= 0x0400 && diag_logs_enabled()) {
        std::fprintf(stderr,
            "[cwp-diag] CallWindowProc result: proc=0x%llx hwnd=0x%x msg=0x%x -> 0x%llx\n",
            static_cast<unsigned long long>(lpPrevWndFunc), hwnd, msg,
            static_cast<unsigned long long>(result));
    }

    VITREO_TRACE( "[user32_ext] CallWindowProc(proc=0x%llx, hwnd=0x%x, msg=0x%x) → 0x%llx\n",
                 static_cast<unsigned long long>(lpPrevWndFunc), hwnd, msg,
                 static_cast<unsigned long long>(result));
    m.set_return(result);
}

} // namespace vitreo::winapi::user32
