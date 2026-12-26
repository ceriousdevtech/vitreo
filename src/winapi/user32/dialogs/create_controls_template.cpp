// SPDX-License-Identifier: LGPL-2.1-only

/// @file create_controls_template.cpp
/// @brief DialogManager::create_controls_from_template.
///
/// Creates a dialog's child controls from a parsed DLGTEMPLATE / DLGTEMPLATEEX:
/// converts each item's dialog units to pixels with the dialog font's base
/// units, then creates the control window with the dialog font applied.

#include "winapi/user32/dialogs/dialog.hpp"
#include "winapi/user32/dialogs/dialog_codes.hpp"
#include "winapi/user32/dialogs/dialog_internal.hpp"
#include "winapi/user32/user32_ext.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "winapi/core/marshaler.hpp"
#include "windowing/resources/resource_walker.hpp"
#include "core/memory/guest_memory.hpp"
#include "core/pe/parser/pe_structures.hpp"
#include "winapi/user32/messages/static_image_layout.hpp"


#include <cstdio>
#include <cstdlib>
#include "windowing/model/window_types.hpp"

#include <cmath>
#include <cstdlib>
#include <unistd.h>  // usleep
#include <optional>
#include <algorithm>
#include <array>

namespace vitreo::winapi::inline user32 {

// =============================================================================
// create_controls_from_template
// =============================================================================

void DialogManager::create_controls_from_template(
        windowing::HWND dlg_hwnd,
        const windowing::DialogTemplate& tmpl,
        const TemplateFont& font,
        GuestAddr rsrc_image_base,
        u32 rsrc_rva,
        u32 rsrc_size) {

    // DLU positions use the dialog's own base units: its template font's
    // average character width and height (create_template_font), or
    // GetDialogBaseUnits' 8 x 16 without DS_SETFONT.
    const i32 base_x = font.base_x, base_y = font.base_y;

    for (const auto& item : tmpl.items) {
        // Convert DLU positions to pixel positions using computed bases
        i32 px_x  = windowing::dlu_to_px_x(item.x, base_x);
        i32 px_y  = windowing::dlu_to_px_y(item.y, base_y);
        i32 px_cx = windowing::dlu_to_px_x(item.cx, base_x);
        i32 px_cy = windowing::dlu_to_px_y(item.cy, base_y);

        windowing::WindowData child{};
        child.style      = item.style | windowing::WS::CHILD;
        child.ex_style   = item.ex_style;
        child.parent     = dlg_hwnd;
        child.title      = item.title;
        child.rect       = windowing::Rect{px_x, px_y, px_x + px_cx, px_y + px_cy};
        child.client_rect = child.rect;
        child.visible    = (item.style & windowing::WS::VISIBLE) != 0;
        child.enabled    = !(item.style & windowing::WS::DISABLED);
        // GWL_USERDATA starts at 0 (Learn: GetWindowLongPtrW); the control ID
        // lives in ctrl_id only.
        child.ctrl_id    = static_cast<u32>(item.id);   // separate control ID field
        child.wndproc    = 0;   // default control proc
        // MS Learn system class names (mixed case). GetClassName returns
        // "Button", "Static", and the other system-class names.
        if (!item.class_name.empty()) {
            child.class_name = item.class_name;
        } else {
            switch (item.class_ordinal) {
                case 0x0080: child.class_name = L"Button"; break;
                case 0x0081: child.class_name = L"Edit"; break;
                case 0x0082: child.class_name = L"Static"; break;
                case 0x0083: child.class_name = L"ListBox"; break;
                case 0x0084: child.class_name = L"ScrollBar"; break;
                case 0x0085: child.class_name = L"ComboBox"; break;
                default:
                    if (item.class_ordinal != 0) {
                        child.class_name =
                            L"#" + std::to_wstring(item.class_ordinal);
                    }
                    break;
            }
        }
        child.class_atom = item.class_ordinal;
        // The styles the dialog manager stores for a template control
        // (dialog_keyboard_probe S/R): WS_EX_NOPARENTNOTIFY, WS_BORDER as
        // WS_EX_CLIENTEDGE, WS_EX_STATICEDGE for a sunken or etched static.
        dlg::dialog_item_styles(dlg::predefined_class(child.class_name), child.style,
                                child.ex_style);
        // The window belongs to the class the template names (a system class
        // for the ordinals): GCW_ATOM, cbWndExtra and GetClassLong read it.
        if (const WindowClassData* cc = m_class_mgr.find_by_name(child.class_name)) {
            child.class_id = cc->id;
            child.class_style = cc->style;
            child.wnd_extra_size = static_cast<u32>(std::max(0, cc->wnd_extra));
            child.extra_bytes.assign(child.wnd_extra_size, 0);
        }
        if (const windowing::WindowData* dlg = m_hwnd_mgr.find(dlg_hwnd)) {
            child.hinstance = dlg->hinstance;
            child.owner_thread_id = dlg->owner_thread_id;
        }

        // An SS_BITMAP static naming its bitmap in the template sizes itself
        // to that bitmap; the template's cx/cy are ignored (Learn: Static
        // Control Styles). Size the window before it exists so the host view
        // and every geometry query agree from the start.
        if (item.class_ordinal == 0x0082 && (item.style & 0x1F) == 0x0E &&
            (item.title_ordinal != 0 || !item.title.empty())) {
            windowing::ResourceEntry bmp_res{};
            if (item.title_ordinal != 0) {
                bmp_res = windowing::find_resource(
                    m_memory, rsrc_image_base, rsrc_rva, rsrc_size,
                    windowing::RT::BITMAP, item.title_ordinal);
            } else {
                std::u16string name16;
                for (wchar_t ch : item.title) {
                    name16.push_back(static_cast<char16_t>(ch & 0xFFFF));
                }
                bmp_res = windowing::find_resource_by_string_name(
                    m_memory, rsrc_image_base, rsrc_rva, rsrc_size,
                    windowing::RT::BITMAP, name16.data(),
                    static_cast<u16>(name16.size()));
            }
            i32 bw = 0, bh = 0;
            if (bmp_res.data && packed_dib_size(bmp_res.data, bmp_res.size, bw, bh)) {
                child.rect = static_image_window_rect(child.rect, child.rect,
                                                      item.style, bw, bh);
                child.client_rect = child.rect;
            }
        }

        windowing::HWND child_hwnd = m_hwnd_mgr.create(child);

        // Track in dialog item map so GetDlgItem can find it
        DlgItemKey key{dlg_hwnd, item.id};
        m_dlg_items[key] = child_hwnd;

        // Determine the control class name for the native view
        u16 cls_ord = item.class_ordinal;

        VITREO_TRACE(
            "[dialog]   control id=%u class=0x%04x \"%ls\" "
            "pos=(%d,%d) size=(%dx%d) style=0x%08x visible=%s title_ord=%u\n",
            item.id, cls_ord, item.title.c_str(),
            px_x, px_y, px_cx, px_cy, item.style,
            child.visible ? "yes" : "no",
            static_cast<unsigned>(item.title_ordinal));

        // Create native Cocoa child view
        m_control_host.add_child_view(dlg_hwnd, child_hwnd, child,
                                cls_ord, item.class_name, item.title);

        // For SS_ICON controls with a resource ordinal title, load the icon
        // from the PE resources and set it on the NSImageView.
        constexpr u32 SS_ICON = 0x03;
        constexpr u32 SS_BITMAP = 0x0E;
        if (cls_ord == 0x0082 && (item.style & 0x1F) == SS_ICON && item.title_ordinal != 0) {
            auto ico_data = windowing::extract_icon_by_group_id(
                m_memory, rsrc_image_base, rsrc_rva, rsrc_size,
                item.title_ordinal);
            if (!ico_data.empty()) {
                m_control_host.set_control_image_data(
                    child_hwnd, ico_data.data(), ico_data.size());
                VITREO_TRACE( "[dialog]   -> set icon from group_id=%u (%zu bytes)\n",
                             item.title_ordinal, ico_data.size());
            } else {
                VITREO_TRACE( "[dialog]   -> FAILED to load icon group_id=%u\n",
                             item.title_ordinal);
            }
        } else if (cls_ord == 0x0082 && (item.style & 0x1F) == SS_BITMAP) {
            bool bmp_loaded = false;

            if (item.title_ordinal != 0) {
                auto bmp_res = windowing::find_resource(
                    m_memory, rsrc_image_base, rsrc_rva, rsrc_size,
                    windowing::RT::BITMAP, item.title_ordinal);
                if (bmp_res.data && bmp_res.size > 0) {
                    auto bmp_file = dib_to_bmp_file(bmp_res.data, bmp_res.size);
                    if (!bmp_file.empty() &&
                        m_control_host.set_control_image_data(
                            child_hwnd, bmp_file.data(), bmp_file.size())) {
                        VITREO_TRACE("[dialog]   -> set bitmap id=%u (%zu bytes DIB, %zu bytes BMP)\n",
                                     item.title_ordinal,
                                     static_cast<size_t>(bmp_res.size),
                                     bmp_file.size());
                        bmp_loaded = true;
                    } else {
                        VITREO_TRACE("[dialog]   -> FAILED to set bitmap id=%u\n",
                                     item.title_ordinal);
                    }
                } else {
                    VITREO_TRACE("[dialog]   -> bitmap resource not found id=%u "
                                 "(module=0x%llx rva=0x%x)\n",
                                 item.title_ordinal,
                                 static_cast<unsigned long long>(rsrc_image_base),
                                 rsrc_rva);
                }
            }

            if (!bmp_loaded && !item.title.empty()) {
                std::u16string name16;
                name16.reserve(item.title.size());
                for (wchar_t ch : item.title) {
                    name16.push_back(static_cast<char16_t>(ch & 0xFFFF));
                }

                auto bmp_res = windowing::find_resource_by_string_name(
                    m_memory, rsrc_image_base, rsrc_rva, rsrc_size,
                    windowing::RT::BITMAP,
                    name16.data(), static_cast<u16>(name16.size()));
                if (bmp_res.data && bmp_res.size > 0) {
                    auto bmp_file = dib_to_bmp_file(bmp_res.data, bmp_res.size);
                    if (!bmp_file.empty() &&
                        m_control_host.set_control_image_data(
                            child_hwnd, bmp_file.data(), bmp_file.size())) {
                        VITREO_TRACE("[dialog]   -> set bitmap name=\"%s\" (%zu bytes DIB, %zu bytes BMP)\n",
                                     wstring_to_utf8(item.title).c_str(),
                                     static_cast<size_t>(bmp_res.size),
                                     bmp_file.size());
                        bmp_loaded = true;
                    }
                }
            }

            if (!bmp_loaded) {
                // A deferred SS_BITMAP has neither a resource id nor a name in the
                // dialog template -- the bitmap is attached at runtime via
                // STM_SETIMAGE after LoadImageW. That is not an error, so
                // demote the log to a trace breadcrumb. Only flag a real
                // warning when the template references a specific resource
                // that could not be found.
                if (item.title_ordinal == 0 && item.title.empty()) {
                    VITREO_TRACE("[dialog]   -> SS_BITMAP placeholder (template has no image; awaiting STM_SETIMAGE)\n");
                } else {
                    VITREO_TRACE("[dialog]   -> SS_BITMAP unresolved (id=%u name=\"%s\")\n",
                                 item.title_ordinal,
                                 wstring_to_utf8(item.title).c_str());
                }
            }
        }

        // Learn "About Dialog Boxes": with DS_SETFONT / DS_SHELLFONT "the
        // system sends a WM_SETFONT message ... to each control as it creates
        // the control"; every control holds the dialog's font
        // (dialog_font_probe static_font_is_dialog=1). The control's
        // WM_SETFONT gives its native view the same face GDI measures.
        if (font.hfont != 0 && m_send_message) {
            constexpr u32 kWmSetFont = 0x0030;
            (void)m_send_message(child_hwnd, kWmSetFont, font.hfont, 0);
        }
    }
}

} // namespace vitreo::winapi::user32
