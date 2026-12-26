// SPDX-License-Identifier: LGPL-2.1-only

/// @file create_dialog.cpp
/// @brief DialogManager::create_dialog -- template-driven creation.
///
/// Closed method cut from dialog.cpp.

#include "winapi/user32/dialogs/dialog.hpp"
#include "winapi/user32/dialogs/dialog_codes.hpp"
#include "winapi/user32/painting/painting.hpp"
#include "winapi/graphics/gdi32/gdi32.hpp"
#include "vitreo/case_fold.hpp"
#include "winapi/user32/dialogs/dialog_internal.hpp"
#include "winapi/user32/user32_internal.hpp"
#include "winapi/user32/user32_errors.hpp"
#include "winapi/user32/messages/message_loop.hpp"
#include "winapi/user32/user32_ext.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "winapi/core/marshaler.hpp"
#include "windowing/resources/resource_walker.hpp"
#include "core/memory/guest_memory.hpp"
#include "core/pe/parser/pe_structures.hpp"
#include "windowing/model/window_types.hpp"

#include <cstdio>
#include <cstdlib>
#include <cmath>
#include <unistd.h>
#include <optional>
#include <algorithm>
#include <array>

namespace vitreo::winapi::inline user32 {

void DialogManager::resolve_dialog_parent(windowing::HWND& parent) {
    // Resolve parent -- use desktop if null
    if (parent == windowing::NULL_HWND) {
        parent = windowing::HWND_DESKTOP;
    }

    // Resolve parent alias: if the parent HWND is unknown, map it to a
    // known HWND. A caller may pass a stored HWND that is not in
    // HwndManager.
    if (parent != windowing::HWND_DESKTOP && !m_hwnd_mgr.is_valid(parent)) {
        auto alias_it = m_hwnd_aliases.find(parent);
        if (alias_it != m_hwnd_aliases.end()) {
            VITREO_TRACE( "[dialog] create_dialog: resolving parent alias 0x%x -> 0x%x\n",
                         parent, alias_it->second);
            parent = alias_it->second;
        } else if (m_current_modal_hwnd != windowing::NULL_HWND
                   && m_hwnd_mgr.is_valid(m_current_modal_hwnd)) {
            VITREO_TRACE( "[dialog] create_dialog: mapping unknown parent 0x%x -> modal 0x%x\n",
                         parent, m_current_modal_hwnd);
            m_hwnd_aliases[parent] = m_current_modal_hwnd;
            parent = m_current_modal_hwnd;
        }
    }
}

DialogManager::DialogResourceDir DialogManager::resolve_dialog_resource_dir(u64 hinstance) {
    // Resolve resource directory: prefer the passed-in hinstance/module base if present.
    DialogResourceDir dir{m_image_base, m_rsrc_rva, m_rsrc_size};

    if (hinstance != 0 && static_cast<GuestAddr>(hinstance) != m_image_base) {
        if (auto info = try_get_resource_dir_from_module(m_memory, static_cast<GuestAddr>(hinstance))) {
            dir.image_base = info->image_base;
            dir.rva = info->rsrc_rva;
            dir.size = info->rsrc_size;
            VITREO_TRACE(
                "[dialog] create_dialog: using resources from hinstance=0x%llx (RVA=0x%x size=0x%x)\n",
                static_cast<unsigned long long>(hinstance), dir.rva, dir.size);
        } else {
            VITREO_TRACE(
                "[dialog] create_dialog: could not derive .rsrc from hinstance=0x%llx; falling back to main module\n",
                static_cast<unsigned long long>(hinstance));
        }
    }
    return dir;
}

bool DialogManager::load_dialog_template(u64 template_id,
                                         bool require_template,
                                         const DialogResourceDir& dir,
                                         windowing::DialogTemplate& tmpl,
                                         bool& have_template) {
    const GuestAddr rsrc_image_base = dir.image_base;
    const u32 rsrc_rva = dir.rva;
    const u32 rsrc_size = dir.size;

    if (rsrc_rva != 0 && rsrc_size != 0 && template_id <= 0xFFFF) {
        auto res = windowing::find_resource(
            m_memory, rsrc_image_base, rsrc_rva, rsrc_size,
            windowing::RT::DIALOG, static_cast<u16>(template_id));

        if (res.data && res.size > 0) {
            auto parsed = windowing::parse_dialog_template(res.data, res.size);
            if (parsed.is_ok()) {
                tmpl = std::move(parsed.value());
                have_template = true;
                VITREO_TRACE(
                    "[dialog] Parsed template id=%llu: \"%ls\" %dx%d DLU, "
                    "%u items, style=0x%08x\n",
                    static_cast<unsigned long long>(template_id),
                    tmpl.title.c_str(),
                    static_cast<int>(tmpl.cx), static_cast<int>(tmpl.cy),
                    static_cast<unsigned>(tmpl.item_count),
                    tmpl.style);
            } else {
                VITREO_TRACE(
                    "[dialog] Template parse failed for id=%llu\n",
                    static_cast<unsigned long long>(template_id));
            }
        } else {
            VITREO_TRACE(
                "[dialog] Resource not found: type=RT_DIALOG, id=%llu\n",
                static_cast<unsigned long long>(template_id));
        }
    }

    // DialogBoxParam / CreateDialogParam take the template's resource NAME
    // when it is not MAKEINTRESOURCE (Learn: lpTemplateName).
    if (!have_template && !require_template && template_id > 0xFFFF && rsrc_rva != 0) {
        std::u16string name;
        const GuestAddr name_ptr = static_cast<GuestAddr>(template_id);
        for (u32 i = 0; i < 256; ++i) {
            u16 ch = 0;
            if (t_template_name_ansi) {
                ch = m_memory.read_u8(name_ptr + i).value_or(0);
            } else {
                ch = m_memory.read_u16(name_ptr + i * 2).value_or(0);
            }
            if (ch == 0) break;
            if (ch >= u'a' && ch <= u'z') ch = static_cast<u16>(ch - (u'a' - u'A'));
            name.push_back(static_cast<char16_t>(ch));
        }
        if (!name.empty()) {
            auto res = windowing::find_resource_by_string_name(
                m_memory, rsrc_image_base, rsrc_rva, rsrc_size, windowing::RT::DIALOG,
                name.c_str(), static_cast<u16>(name.size()));
            if (res.data && res.size > 0) {
                auto parsed = windowing::parse_dialog_template(res.data, res.size);
                if (parsed.is_ok()) {
                    tmpl = std::move(parsed.value());
                    have_template = true;
                }
            }
            if (!have_template) {
                set_last_error(1814);  // ERROR_RESOURCE_NAME_NOT_FOUND
                return false;
            }
        }
    }

    // CreateDialogIndirectParamW commonly passes an in-memory DLGTEMPLATE
    // pointer instead of a resource id.
    if (!have_template && template_id > 0xFFFF && require_template) {
        auto tmpl_addr = static_cast<GuestAddr>(template_id);
        if (try_parse_dialog_from_guest_memory(m_memory, tmpl_addr, tmpl)) {
            have_template = true;
            VITREO_TRACE(
                "[dialog] Parsed in-memory template @0x%llx: \"%ls\" %dx%d DLU, %u items, style=0x%08x\n",
                static_cast<unsigned long long>(template_id),
                tmpl.title.c_str(),
                static_cast<int>(tmpl.cx), static_cast<int>(tmpl.cy),
                static_cast<unsigned>(tmpl.item_count),
                tmpl.style);
        } else {
            VITREO_TRACE(
                "[dialog] Failed to parse in-memory template @0x%llx\n",
                static_cast<unsigned long long>(template_id));
        }
    }

    if (require_template && !have_template) {
        set_last_error(error_codes::ERROR_INVALID_DATA);
        VITREO_TRACE(
            "[dialog] Required in-memory template is invalid @0x%llx\n",
            static_cast<unsigned long long>(template_id));
        return false;
    }
    // A template that cannot be found fails like FindResource: no resource
    // section is ERROR_RESOURCE_DATA_NOT_FOUND, no such dialog
    // ERROR_RESOURCE_NAME_NOT_FOUND (measured, s1win_misc_probe
    // dialogboxparam_missing_resource: -1 / 1812 for an image without
    // resources). Nothing is shown in its place.
    if (!have_template) {
        constexpr u32 ERROR_RESOURCE_DATA_NOT_FOUND = 1812;
        constexpr u32 ERROR_RESOURCE_NAME_NOT_FOUND = 1814;
        set_last_error(rsrc_rva == 0 || rsrc_size == 0 ? ERROR_RESOURCE_DATA_NOT_FOUND
                                                       : ERROR_RESOURCE_NAME_NOT_FOUND);
        return false;
    }
    return true;
}

// The font of a DS_SETFONT / DS_SHELLFONT template (Learn DLGTEMPLATEEX,
// "About Dialog Boxes"; every rule below measured on Windows 11 x86 and x64,
// tools/oracle_probe/dialog_font_probe.c ->
// tests/oracle_data/dialog_font_probe{32,64}.expected):
//  - lfHeight = -MulDiv(pointsize, LOGPIXELSY (96), 72): 8 -> -11, 9 -> -12,
//    10 -> -13, 12 -> -16; every other LOGFONT field 0 except the face.
//  - weight is always FW_NORMAL ("any value ... will be automatically changed
//    to FW_NORMAL"); a DLGTEMPLATEEX's italic is kept; lfCharSet is 0.
//  - DS_SHELLFONT with typeface "MS Shell Dlg" in a DLGTEMPLATEEX becomes
//    "MS Shell Dlg 2" (a DLGTEMPLATE keeps "MS Shell Dlg"); "DS_SHELLFONT has
//    no effect if the typeface is not MS Shell Dlg".
//  - A typeface GDI cannot realise falls back to the System font
//    (ex_setfont_nosuchface_8: WM_GETFONT -> "System", base units 8 x 16).
//  - Base units are the font's own: x is GdiGetCharDimensions' average of
//    "A".."Z","a".."z" ((cx / 26 + 1) / 2), y its tmHeight (Arial 8 -> 6 x 14,
//    Segoe UI 9 -> 7 x 15).
namespace {
constexpr u32 kWmSetFontMsg = 0x0030;  // WM_SETFONT
}  // namespace

DialogManager::TemplateFont DialogManager::create_template_font(
        const windowing::DialogTemplate& tmpl) {
    TemplateFont out;
    if ((tmpl.style & windowing::DS::SETFONT) == 0 || m_gdi_mgr == nullptr) return out;
    constexpr u32 kDsFixedSys = 0x0008u;
    constexpr i32 kSystemFont = 13;  // GetStockObject(SYSTEM_FONT)
    constexpr i32 kLogPixelsY = 96;
    std::u16string face(tmpl.font_face.begin(), tmpl.font_face.end());
    const bool shell_font = (tmpl.style & kDsFixedSys) != 0;  // with SETFONT: DS_SHELLFONT
    if (tmpl.is_extended && shell_font && ascii_iequals(face, u"MS Shell Dlg")) {
        face = u"MS Shell Dlg 2";
    }
    GdiManager::FontInfo info;
    info.height = -static_cast<i32>((static_cast<i64>(tmpl.font_size) * kLogPixelsY + 36) / 72);
    info.weight = 400;
    info.lf_weight = 400;
    info.italic = tmpl.is_extended && tmpl.font_italic != 0;
    info.char_set = 0;
    info.face_name = face;
    Handle font = m_gdi_mgr->create_font(info);
    const Handle dc = m_gdi_mgr->create_compatible_dc(0);
    if (dc == 0) {
        out.hfont = font;
        return out;
    }
    const Handle previous = font != 0 ? m_gdi_mgr->select_object(dc, font) : 0;
    auto realised = m_gdi_mgr->text_face(dc);
    if (font == 0 || !realised || !ascii_iequals(realised->reported_face, face)) {
        if (font != 0) {
            (void)m_gdi_mgr->select_object(dc, previous);
            (void)m_gdi_mgr->delete_object(font);
        }
        // The dialog then uses the system font, whose base units are
        // GetDialogBaseUnits' (Learn GetDialogBaseUnits; measured 8 x 16
        // for this case). System is a raster font Windows draws from a .fon
        // file; Vitreo backs it with the nearest TrueType face, so its
        // measured width is not the raster font's and is not used here.
        (void)m_gdi_mgr->delete_dc(dc);
        out.hfont = m_gdi_mgr->get_stock_object(kSystemFont);
        return out;
    }
    if (realised) {
        i32 cx = 0, cy = 0;
        m_gdi_mgr->get_text_extent(dc, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz", cx, cy);
        if (cx > 0) out.base_x = (cx / 26 + 1) / 2;
        if (realised->height > 0) out.base_y = realised->height;
    }
    (void)m_gdi_mgr->delete_dc(dc);
    out.hfont = font;
    return out;
}

void DialogManager::init_dialog_window_data(windowing::WindowData& data,
                                            const windowing::DialogTemplate& tmpl,
                                            const TemplateFont& font,
                                            bool have_template,
                                            windowing::HWND parent,
                                            u64 hinstance,
                                            u64 dlgproc,
                                            bool& style_is_child,
                                            bool& template_visible) {
    data.is_dialog = true;

    if (have_template) {
        // Learn CreateDialogParam: CreateWindowEx, then WM_INITDIALOG, then
        // display only if the template has WS_VISIBLE. Do not OR VISIBLE here
        // or the first NSWindow show happens before controls exist and before
        // INITDIALOG can SetWindowPos (parked/centered installer pages).
        data.style    = tmpl.style;
        data.ex_style = tmpl.ex_style;
        data.title    = tmpl.title;
        // The styles the dialog manager and CreateWindowEx store
        // (dialog_keyboard_probe S): DS_3DLOOK, WS_EX_CONTROLPARENT,
        // DS_CONTROL dropping WS_CAPTION / WS_SYSMENU, DS_MODALFRAME ->
        // WS_EX_DLGMODALFRAME, DS_CONTEXTHELP -> WS_EX_CONTEXTHELP,
        // DS_SYSMODAL -> WS_EX_TOPMOST, then WS_CLIPSIBLINGS,
        // WS_EX_WINDOWEDGE and an overlapped dialog's WS_CAPTION.
        {
            const bool child = (data.style & windowing::WS::CHILD) != 0;
            dlg::dialog_window_styles(child, data.style, data.ex_style);
            dlg::create_window_style_rules(child, data.style, data.ex_style);
        }

        // Base units from the template font (create_template_font); without
        // DS_SETFONT GetDialogBaseUnits' 8 x 16.
        const i32 base_x = font.base_x, base_y = font.base_y;

        i32 px_w = windowing::dlu_to_px_x(tmpl.cx, base_x);
        i32 px_h = windowing::dlu_to_px_y(tmpl.cy, base_y);
        i32 px_x = windowing::dlu_to_px_x(tmpl.x, base_x);
        i32 px_y = windowing::dlu_to_px_y(tmpl.y, base_y);

        // No minimum: the template's size is the window's, down to 0 x 0
        // (measured, dialog_small_size_probe: 183 x 15 DLU with MS Shell
        // Dlg 8 is 275 x 24 px, 5 x 5 is 8 x 8, 0 x 0 is 0 x 0). MFC sizes a
        // CDialogBar from it.

        data.rect = windowing::Rect{px_x, px_y, px_x + px_w, px_y + px_h};
    } else {
        // Fallback: hardcoded defaults
        data.style    = windowing::WS::POPUP | windowing::WS::CAPTION
                      | windowing::WS::SYSMENU | windowing::WS::VISIBLE;
        data.ex_style = 0;
        data.title    = L"Dialog";
        data.rect     = windowing::Rect{DEFAULT_DLG_X, DEFAULT_DLG_Y,
                                        DEFAULT_DLG_X + DEFAULT_DLG_WIDTH,
                                        DEFAULT_DLG_Y + DEFAULT_DLG_HEIGHT};
    }

    // MS Learn CreateDialog*: hwndParent is the owner for top-level dialogs
    // and the parent for WS_CHILD dialogs. Match WindowManager::create_window
    // so GetParent/GetWindowRect/MapWindowPoints do not walk an owned popup
    // as if it were a child (double-offset screen coordinates).
    style_is_child = (data.style & windowing::WS::CHILD) != 0;
    if (!style_is_child && parent != windowing::NULL_HWND &&
        parent != windowing::HWND_DESKTOP) {
        data.owner  = parent;
        data.parent = windowing::HWND_DESKTOP;
    } else {
        data.parent = parent;
        data.owner  = windowing::NULL_HWND;
    }
    data.owner_thread_id = vitreo::winapi::ThreadManager::get_current_thread_id_static();
    data.hinstance   = hinstance;
    data.wndproc     = dlgproc;
    data.dlgproc     = dlgproc;
    data.client_rect = data.rect;
    template_visible = (data.style & windowing::WS::VISIBLE) != 0;
    data.style &= ~windowing::WS::VISIBLE;
    data.visible     = false;
    data.enabled     = true;
}

void DialogManager::place_dialog_window(windowing::WindowData& data,
                                        const windowing::DialogTemplate& tmpl,
                                        bool have_template,
                                        bool style_is_child,
                                        windowing::HWND parent) {
    // MS Learn DLGTEMPLATE: the template x/y are dialog units measured from
    // the upper-left corner of the *owner window's client area*, unless the
    // dialog carries DS_ABSALIGN, in which case they are screen coordinates.
    // Treating them as screen coordinates parks a (0,0) template -- the common
    // case -- in the desktop corner instead of over its owner.
    // https://learn.microsoft.com/en-us/windows/win32/api/winuser/ns-winuser-dlgtemplate
    if (have_template && !style_is_child &&
        (tmpl.style & windowing::DS::ABSALIGN) == 0) {
        const windowing::HWND anchor =
            (data.owner != windowing::NULL_HWND) ? data.owner : parent;
        if (anchor != windowing::NULL_HWND &&
            anchor != windowing::HWND_DESKTOP) {
            if (const windowing::WindowData* a = m_hwnd_mgr.find(anchor)) {
                const i32 ox = a->rect.left + a->client_offset.x;
                const i32 oy = a->rect.top + a->client_offset.y;
                const i32 dw = data.rect.right - data.rect.left;
                const i32 dh = data.rect.bottom - data.rect.top;
                data.rect = windowing::Rect{data.rect.left + ox,
                                            data.rect.top + oy,
                                            data.rect.right + ox,
                                            data.rect.bottom + oy};
                data.client_rect = windowing::Rect{0, 0, dw, dh};
                VITREO_TRACE(
                    "[dialog] template origin is owner-client relative: "
                    "anchor=0x%x -> screen (%d,%d)\n",
                    anchor, data.rect.left, data.rect.top);
            }
        }
    }

    // DS_CENTER centers in the owner's MONITOR WORK AREA, not its window.
    // https://learn.microsoft.com/en-us/windows/win32/dlgbox/dialog-box-styles
    if (have_template && (tmpl.style & windowing::DS::CENTER)) {
        auto mon = m_control_host.get_primary_monitor_info();
        const auto owner = data.owner != windowing::NULL_HWND ? data.owner : parent;
        const auto* owner_data = m_hwnd_mgr.find(owner);
        if (m_user32_ext_mgr && owner_data && owner != windowing::HWND_DESKTOP) {
            auto rect = owner_data->rect;
            auto ancestor = owner_data;
            while ((ancestor->style & windowing::WS::CHILD) != 0) {
                ancestor = m_hwnd_mgr.find(ancestor->parent);
                if (!ancestor) break;
                rect.left += ancestor->rect.left;
                rect.right += ancestor->rect.left;
                rect.top += ancestor->rect.top;
                rect.bottom += ancestor->rect.top;
            }
            // Generated from MinGW winuser.h MONITOR_DEFAULTTONEAREST.
            constexpr u32 nearest_monitor = 0x00000002u;
            const auto handle = m_user32_ext_mgr->monitor_from_rect_rule(rect, nearest_monitor, false);
            const auto index = m_user32_ext_mgr->monitor_index(handle);
            const auto monitors = m_user32_ext_mgr->guest_monitors();
            if (index >= 0 && static_cast<usize>(index) < monitors.size())
                mon = monitors[static_cast<usize>(index)];
        }
        const i32 w = data.rect.width(), h = data.rect.height();
        const i32 x = mon.work_left + (mon.work_right - mon.work_left - w) / 2;
        const i32 y = mon.work_top + (mon.work_bottom - mon.work_top - h) / 2;
        data.rect = {x, y, x + w, y + h};
        data.client_rect = {0, 0, w, h};
    }
}

const WindowClassData* DialogManager::resolve_dialog_class(const windowing::DialogTemplate& tmpl,
                                                           bool have_template, u64 hinstance) {
    // Learn DLGTEMPLATE / DLGTEMPLATEEX windowClass and "Custom Dialog
    // Boxes": a template may name an application class registered with
    // cbWndExtra of at least DLGWINDOWEXTRA and a procedure that is (or
    // calls) DefDlgProc; without one the dialog is #32770. Measured
    // (dialog_private_class_probe, x86 and x64 alike):
    //  - the dialog is a window of that class: GetClassName, GCL_CBWNDEXTRA
    //    and GWLP_WNDPROC are the class's, and the bytes from DLGWINDOWEXTRA
    //    to cbWndExtra are the application's (zeroed, Get/SetWindowLongPtr);
    //  - the class is looked up as CreateWindowEx does: a local class of the
    //    dialog's hInstance (a NULL hInstance finds the exe's local class);
    //  - a class that is not registered, and any ordinal windowClass (an
    //    application atom, 0x0082, even #32770's 0x8002), fail with
    //    ERROR_CANNOT_FIND_WND_CLASS;
    //  - cbWndExtra below DLGWINDOWEXTRA fails the creation; x64 reports
    //    ERROR_INVALID_PARAMETER, x86 (interactive desktop) ERROR_SUCCESS.
    if (have_template && tmpl.window_class_ordinal != 0) {
        set_last_error(user32_errors::ERROR_CANNOT_FIND_WND_CLASS);
        return nullptr;
    }
    if (!have_template || tmpl.window_class.empty()) {
        return m_class_mgr.find_by_name(L"#32770");
    }
    const WindowClassData* cls = m_class_mgr.find_for_create(tmpl.window_class, hinstance);
    if (cls == nullptr) {
        set_last_error(user32_errors::ERROR_CANNOT_FIND_WND_CLASS);
        return nullptr;
    }
    if (cls->wnd_extra < static_cast<int>(dlg::DLGWINDOWEXTRA)) {
        set_last_error(m_guest_64bit ? error_codes::ERROR_INVALID_PARAMETER : 0u);
        return nullptr;
    }
    return cls;
}

void DialogManager::apply_dialog_class(windowing::WindowData& data, const WindowClassData& cls) {
    data.class_name = cls.class_name.empty() ? std::wstring(L"#32770") : cls.class_name;
    data.class_atom = cls.atom;
    data.class_id = cls.id;
    data.class_style = cls.style;
    // DLGWINDOWEXTRA: the dialog class's cbWndExtra (measured 30 on x86
    // and x64, s1win_class_probe dialog_cbwndextra). DWLP_USER lives in it;
    // an application class's further bytes follow it.
    data.wnd_extra_size = static_cast<u32>(std::max(0, cls.wnd_extra));
    data.extra_bytes.assign(data.wnd_extra_size, 0);
    // The window procedure is the class's. DefDlgProc (the class procedure
    // of #32770, and what an application dialog class normally registers)
    // is the predefined dialog procedure around DWLP_DLGPROC, which this
    // model keeps as wndproc == dlgproc; any other class procedure receives
    // the messages itself and passes them on to DefDlgProc
    // (dialog_private_class_probe chain: classproc saw WM_INITDIALOG first).
    if (!cls.system && cls.wndproc != 0 && !is_predefined_dialog_wndproc(cls.wndproc)) {
        data.wndproc = cls.wndproc;
    }
    // IsWindowUnicode (dialog_private_class_probe unicode_*): an application
    // class's dialog is Unicode when the class was registered with
    // RegisterClass*W, whichever CreateDialog* made it; a #32770 dialog is
    // Unicode when a W function made it.
    data.unicode = cls.system ? !t_dialog_api_ansi : cls.unicode;
}

void DialogManager::show_created_dialog(windowing::HWND hwnd, bool modal, bool template_visible) {
    if (m_hwnd_mgr.is_valid(hwnd) && !dialog_ended(hwnd)) {
        if (windowing::WindowData* win = m_hwnd_mgr.find(hwnd);
            win != nullptr && !win->visible && (modal || template_visible)) {
            // A modeless WS_VISIBLE template is shown before CreateDialog
            // returns: WM_SHOWWINDOW(TRUE, 0) while still hidden, then the
            // dialog is updated, its background erased (WM_CTLCOLORDLG) and
            // painted, then its controls (WM_CTLCOLORSTATIC), all inside the
            // call (dialog_private_class_probe "during" on an interactive
            // desktop, x86 and x64).
            const bool show_now = !modal && template_visible;
            if (show_now && m_send_message) {
                constexpr u32 kWmShowWindow = 0x0018;
                (void)m_send_message(hwnd, kWmShowWindow, 1, 0);
                win = m_hwnd_mgr.find(hwnd);
                if (win == nullptr || win->visible || dialog_ended(hwnd)) return;
            }
            (void)m_hwnd_mgr.update_geometry(hwnd, [](windowing::WindowData& d) {
                d.visible = true;
                d.style |= windowing::WS::VISIBLE;
            });
            m_control_host.set_visible(hwnd, true);
            // A top-level dialog that is shown is activated, as CreateWindowEx
            // with WS_VISIBLE does; DefDlgProc's WM_ACTIVATE then keeps or
            // gives the focus to its controls (dialog_keyboard_probe I: the
            // focus is the dialog's control, not the window that had it).
            constexpr u32 kWsExNoActivate = 0x08000000u;
            if ((win->style & windowing::WS::CHILD) == 0 && (win->ex_style & kWsExNoActivate) == 0) {
                (void)m_control_host.activate_window(hwnd);
            }
            // As ShowWindow does: a window that becomes visible has its whole
            // client invalid (erase pending), and so has each visible
            // descendant, so the first WM_PAINT draws everything. A dialog
            // that otherwise only invalidates part of itself on a timer
            // showed just that part.
            if (m_paint_mgr) {
                auto invalidate_tree = [&](auto&& self, windowing::HWND h) -> void {
                    (void)m_paint_mgr->invalidate_rect(static_cast<u64>(h), nullptr, true);
                    for (windowing::HWND child : m_hwnd_mgr.enum_children(h)) {
                        const windowing::WindowData* c = m_hwnd_mgr.find(child);
                        if (c != nullptr && c->visible) self(self, child);
                    }
                };
                invalidate_tree(invalidate_tree, hwnd);
            }
            if (show_now) update_dialog_now(hwnd);
        }
    }
}

void DialogManager::update_dialog_now(windowing::HWND hwnd) {
    // UpdateWindow on the dialog and then on each visible control in order:
    // a window with a non-empty update region gets WM_PAINT sent to it
    // directly (Learn UpdateWindow).
    if (!m_paint_mgr || !m_msgloop_mgr) return;
    const auto paint = [this](windowing::HWND h) {
        const windowing::WindowData* w = m_hwnd_mgr.find(h);
        if (w == nullptr || !w->visible || !m_paint_mgr->needs_paint(static_cast<u64>(h))) return;
        windowing::MSG msg{};
        msg.hwnd = h;
        msg.message = windowing::WM::PAINT;
        (void)m_msgloop_mgr->dispatch_message(msg);
    };
    // Showing erases at once (WM_ERASEBKGND, the dialog's WM_CTLCOLORDLG)
    // before the WM_PAINT, as SetWindowPos(SWP_SHOWWINDOW) does
    // (window_pos.cpp); the probe sees ERASEBKGND, CTLCOLORDLG, PAINT.
    (void)m_paint_mgr->erase_now(static_cast<u64>(hwnd));
    if (!m_hwnd_mgr.is_valid(hwnd)) return;
    paint(hwnd);
    for (windowing::HWND child : m_hwnd_mgr.enum_children(hwnd)) {
        if (!m_hwnd_mgr.is_valid(hwnd)) return;
        paint(child);
    }
}

windowing::HWND DialogManager::create_dialog(u64 hinstance,
                                             u64 template_id,
                                             windowing::HWND parent,
                                             u64 dlgproc,
                                             u64 init_param,
                                             bool post_init,
                                             bool require_template,
                                             bool modal) {
    ensure_dialog_class();

    resolve_dialog_parent(parent);

    // ---- Try to load the real dialog template from the PE resource section ----
    windowing::DialogTemplate tmpl{};
    bool have_template = false;

    const DialogResourceDir rsrc_dir = resolve_dialog_resource_dir(hinstance);
    const GuestAddr rsrc_image_base = rsrc_dir.image_base;
    const u32 rsrc_rva = rsrc_dir.rva;
    const u32 rsrc_size = rsrc_dir.size;

    if (!load_dialog_template(template_id, require_template, rsrc_dir, tmpl, have_template)) {
        return windowing::NULL_HWND;
    }
    const WindowClassData* dialog_class = resolve_dialog_class(tmpl, have_template, hinstance);
    if (have_template && dialog_class == nullptr) {
        return windowing::NULL_HWND;
    }

    // ---- Build WindowData from template (or fallback to hardcoded defaults) ----
    windowing::WindowData data{};
    bool style_is_child = false;
    bool template_visible = false;
    const TemplateFont font = have_template ? create_template_font(tmpl) : TemplateFont{};
    init_dialog_window_data(data, tmpl, font, have_template, parent, hinstance, dlgproc,
                            style_is_child, template_visible);

    place_dialog_window(data, tmpl, have_template, style_is_child, parent);

    if (dialog_class != nullptr) {
        apply_dialog_class(data, *dialog_class);
    } else {
        data.class_name = L"#32770";
        data.unicode = !t_dialog_api_ansi;
    }

    // Allocate HWND
    windowing::HWND hwnd = m_hwnd_mgr.create(data);
    if (have_template) {
        m_dialog_base_units[hwnd] = {font.base_x, font.base_y};
        // WM_GETFONT answers the template font; WM_NCDESTROY deletes it
        // (a stock fallback survives DeleteObject).
        if (windowing::WindowData* win = m_hwnd_mgr.find(hwnd)) win->hfont = font.hfont;
    }

    // WH_CBT hooks receive HCBT_CREATEWND after an HWND has been allocated
    // and before the window procedure sees creation messages. MFC relies on
    // this callback to attach its pending CWnd object to the new HWND before
    // WM_INITDIALOG is dispatched.
    if (m_creation_hook && !m_creation_hook(hwnd, data.style)) {
        VITREO_TRACE(
            "[dialog] HCBT_CREATEWND rejected dialog hwnd=0x%x\n", hwnd);
        (void)m_hwnd_mgr.destroy(hwnd);
        return windowing::NULL_HWND;
    }

    // Keep the most recently created dialog as a fallback target for APIs
    // that pass NULL/desktop HWNDs while initializing controls.
    m_current_modal_hwnd = hwnd;

    // Create native backing.
    // A WS_CHILD dialog with a real parent is embedded as a container view
    // inside that parent.
    bool is_child_dialog = (data.style & windowing::WS::CHILD) != 0 && parent != windowing::HWND_DESKTOP;
    if (is_child_dialog) {
        // A WS_CHILD dialog is an ordinary child window of its parent: its
        // rectangle is the template's, in the parent's client coordinates
        // (Learn DLGTEMPLATE, CreateDialogIndirectParamW). Nothing resizes it
        // to the parent and creating it hides no sibling; a wizard that pages
        // through children positions and shows them itself.
        m_control_host.add_container_view(parent, hwnd, data);
    } else {
        (void)m_control_host.create_window(hwnd, data);
    }

    // The dialog window's creation messages (WM_NCCREATE .. WM_MOVE) reach a
    // window procedure installed by the WH_CBT hook (MFC's CDialogBar
    // OnCreate runs here), before WM_SETFONT and WM_INITDIALOG.
    if (m_user32_ext_mgr != nullptr && !m_user32_ext_mgr->send_dialog_creation_messages(hwnd)) {
        VITREO_TRACE("[dialog] creation message refused hwnd=0x%x\n", hwnd);
        if (m_hwnd_mgr.is_valid(hwnd)) {
            m_control_host.destroy_window(hwnd);
            (void)m_hwnd_mgr.destroy(hwnd);
        }
        return windowing::NULL_HWND;
    }

    // The dialog procedure receives WM_SETFONT with the template font before
    // any control exists and before WM_INITDIALOG (dialog_font_probe:
    // setfont_before_init=1, setfont_is_getfont=1).
    // Both WM_SETFONT and WM_INITDIALOG are sent to the dialog window, so
    // they reach its window procedure as it is when each one is sent: a
    // DLGPROC that replaces DWLP_DLGPROC (or GWLP_WNDPROC) while handling
    // the first message gets the next one through its replacement
    // (Learn CreateDialogIndirectParamW, SetWindowLongPtrW DWLP_DLGPROC).
    const auto window_procedure = [this, hwnd]() -> u64 {
        const windowing::WindowData* win = m_hwnd_mgr.find(hwnd);
        return win != nullptr ? win->wndproc : 0;
    };
    if (font.hfont != 0 && m_dlgproc_callback && dlgproc != 0) {
        if (const u64 proc = window_procedure(); proc != 0)
            m_dlgproc_callback(hwnd, kWmSetFontMsg, font.hfont, 0, proc);
    }

    // ---- Create child controls from the parsed template ----
    if (have_template && !tmpl.items.empty()) {
        create_controls_from_template(
            hwnd, tmpl, font, rsrc_image_base, rsrc_rva, rsrc_size);
    }

    // Learn CreateDialogParamW / DialogBoxParamW: send WM_INITDIALOG after
    // creating children and before the first display so SetWindowPos / Hide /
    // EndDialog in INITDIALOG apply to a still-hidden window.
    // https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-createdialogparamw
    // The default push button id DM_GETDEFID reports until DM_SETDEFID: the
    // template's first BS_DEFPUSHBUTTON, else IDOK. Later focus-driven
    // BM_SETSTYLE changes do not move it (dialog_keyboard_probe X handle106:
    // 106 restyled, DM_GETDEFID still 1; N: the template's id 19; I v1: 1).
    if (windowing::WindowData* win = m_hwnd_mgr.find(hwnd); win != nullptr && win->dialog_default_id == 0) {
        u32 def_id = dlg::IDOK;
        for (windowing::HWND child : m_hwnd_mgr.enum_children(hwnd)) {
            const windowing::WindowData* c = m_hwnd_mgr.find(child);
            if (c != nullptr &&
                dlg::predefined_class(c->control_class_name()) == dlg::PredefinedClass::Button &&
                (c->style & dlg::BS_TYPEMASK) == dlg::BS_DEFPUSHBUTTON) {
                def_id = c->ctrl_id & 0xFFFF;
                break;
            }
        }
        win->dialog_default_id = def_id;
    }

    // wParam: the control to get the default focus (Learn: the first
    // visible, enabled WS_TABSTOP control, else the first control). Measured
    // (dialog_keyboard_probe I, propsheet_frame_probe pages): that is
    // GetNextDlgTabItem(hDlg, NULL, FALSE) for a top-level dialog and NULL
    // for a WS_CHILD one. A TRUE return gives that control the focus
    // through the dialog manager (EM_SETSEL, default push button), even
    // when the procedure moved the focus itself (I v0_true_setfocus2).
    if (const u64 proc = window_procedure(); m_dlgproc_callback && dlgproc != 0 && proc != 0) {
        const windowing::HWND focus_ctl = initial_focus_control(hwnd);
        const u64 init_result = m_dlgproc_callback(hwnd, WM_INITDIALOG,
                                                   static_cast<u64>(focus_ctl), init_param, proc);
        if (init_result != 0 && focus_ctl != windowing::NULL_HWND &&
            m_hwnd_mgr.is_valid(focus_ctl) && !dialog_ended(hwnd)) {
            dlg_set_focus(hwnd, focus_ctl);
        }
    }
    (void)post_init;

    show_created_dialog(hwnd, modal, template_visible);

    // Diagnostic: log child page creation for debugging blank-page issues
    if (is_child_dialog && diag_logs_enabled()) {
        std::fprintf(stderr,
            "[page-diag] CreateDialogParamW: hwnd=0x%x template=%llu parent=0x%x "
            "dlgproc=0x%llx client=%dx%d\n",
            hwnd,
            static_cast<unsigned long long>(template_id),
            parent,
            static_cast<unsigned long long>(dlgproc),
            data.client_rect.right - data.client_rect.left,
            data.client_rect.bottom - data.client_rect.top);
    }

    return hwnd;
}

} // namespace vitreo::winapi::user32
