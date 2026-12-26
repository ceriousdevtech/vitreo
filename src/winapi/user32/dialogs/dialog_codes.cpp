// SPDX-License-Identifier: LGPL-2.1-only

/// @file dialog_codes.cpp
/// @brief WM_GETDLGCODE of the predefined controls and the styles the dialog
///        manager stores for dialogs and their template controls.
///
/// Every value here is measured (tools/oracle_probe/dialog_keyboard_probe.c,
/// tests/oracle_data/dialog_keyboard_probe{32,64}.expected, x86 = x64).

#include "winapi/user32/dialogs/dialog_codes.hpp"

namespace vitreo::winapi::inline user32::dlg {

namespace {
[[nodiscard]] bool ieq(std::wstring_view a, std::wstring_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (usize i = 0; i < a.size(); ++i) {
        auto fold = [](wchar_t c) { return (c >= L'A' && c <= L'Z') ? static_cast<wchar_t>(c + 32) : c; };
        if (fold(a[i]) != fold(b[i])) return false;
    }
    return true;
}
constexpr u32 kWmKeyDown = 0x0100;
constexpr u32 kWsDlgFrame = 0x00400000;
constexpr u32 kWsThickFrame = 0x00040000;
constexpr u32 kWsClipSiblings = 0x04000000;
constexpr u32 kWsExWindowEdge = 0x00000100;
} // namespace

PredefinedClass predefined_class(std::wstring_view name) noexcept {
    if (ieq(name, L"Button")) return PredefinedClass::Button;
    if (ieq(name, L"Edit")) return PredefinedClass::Edit;
    if (ieq(name, L"Static")) return PredefinedClass::Static;
    if (ieq(name, L"ListBox")) return PredefinedClass::ListBox;
    if (ieq(name, L"ComboBox")) return PredefinedClass::ComboBox;
    if (ieq(name, L"ScrollBar")) return PredefinedClass::ScrollBar;
    return PredefinedClass::None;
}

bool predefined_dlg_code(PredefinedClass cls, u32 style, bool has_msg, u32 message,
                         u64 vk, u32& code, bool common_controls_v6) noexcept {
    switch (cls) {
    case PredefinedClass::Button:
        // C button_*: the result depends on the button type only, never on
        // the MSG. comctl32 v6 (button_cmdlink_keys_probe [code], x86 = x64):
        // a split button is a push button that wants arrows (0x2021, default
        // 0x2011), a command link a push button (0x2020, default 0x2010).
        if (common_controls_v6) {
            switch (style & BS_TYPEMASK) {
            case 0xC: code = DLGC_BUTTON | DLGC_UNDEFPUSHBUTTON | DLGC_WANTARROWS; return true;
            case 0xD: code = DLGC_BUTTON | DLGC_DEFPUSHBUTTON | DLGC_WANTARROWS; return true;
            case 0xE: code = DLGC_BUTTON | DLGC_UNDEFPUSHBUTTON; return true;
            case 0xF: code = DLGC_BUTTON | DLGC_DEFPUSHBUTTON; return true;
            default: break;
            }
        }
        switch (style & BS_TYPEMASK) {
        case 0x0: case 0x8: case 0xA: code = DLGC_BUTTON | DLGC_UNDEFPUSHBUTTON; return true;
        case 0x1: code = DLGC_BUTTON | DLGC_DEFPUSHBUTTON; return true;
        case 0x4: case 0x9: code = DLGC_BUTTON | DLGC_RADIOBUTTON; return true;
        case 0x7: code = DLGC_STATIC; return true;
        default: code = DLGC_BUTTON; return true;  // check boxes, owner-draw, 0xC..0xF
        }
    case PredefinedClass::Edit:
        // C edit*: single-line 0x89, multiline 0x8D whatever the key.
        code = DLGC_WANTCHARS | DLGC_HASSETSEL | DLGC_WANTARROWS;
        if (style & ES_MULTILINE) code |= DLGC_WANTALLKEYS;
        return true;
    case PredefinedClass::Static:
        code = DLGC_STATIC;
        return true;
    case PredefinedClass::ListBox:
        code = DLGC_WANTCHARS | DLGC_WANTARROWS;
        return true;
    case PredefinedClass::ComboBox:
        // C combo_simple: a CBS_SIMPLE combo also wants VK_RETURN and
        // VK_ESCAPE key-downs; the drop-down kinds (closed) do not.
        code = DLGC_WANTCHARS | DLGC_WANTARROWS;
        if ((style & CBS_TYPEMASK) == CBS_SIMPLE && has_msg && message == kWmKeyDown &&
            (vk == VK_RETURN || vk == VK_ESCAPE)) {
            code |= DLGC_WANTMESSAGE;
        }
        return true;
    case PredefinedClass::ScrollBar:
        code = DLGC_WANTARROWS;
        return true;
    case PredefinedClass::None:
        break;
    }
    return false;
}

u32 button_set_style_type(u32 old_type, u32 new_type, bool common_controls_v6) noexcept {
    old_type &= BS_TYPEMASK;
    new_type &= BS_TYPEMASK;
    if (common_controls_v6 && new_type <= BS_DEFPUSHBUTTON) {
        if (old_type == 0xC || old_type == 0xD) return 0xC | new_type;
        if (old_type == 0xE || old_type == 0xF) return 0xE | new_type;
    }
    return new_type;
}

void dialog_item_styles(PredefinedClass cls, u32& style, u32& ex_style) noexcept {
    ex_style |= WS_EX_NOPARENTNOTIFY;
    if (style & WS_BORDER) {
        style &= ~WS_BORDER;
        if (cls != PredefinedClass::ComboBox) ex_style |= WS_EX_CLIENTEDGE;
    }
    if (cls == PredefinedClass::Static &&
        ((style & SS_SUNKEN) != 0 || (style & SS_TYPEMASK) == SS_ETCHEDHORZ ||
         (style & SS_TYPEMASK) == SS_ETCHEDHORZ + 1 /* SS_ETCHEDVERT */)) {
        ex_style |= WS_EX_STATICEDGE;
    }
    // The frame-derived WS_EX_WINDOWEDGE of CreateWindowEx (R border ctl 7:
    // WS_DLGFRAME on an edit).
    create_window_style_rules(true, style, ex_style);
}

void dialog_window_styles(bool child, u32& style, u32& ex_style) noexcept {
    style |= DS_3DLOOK;
    if (style & DS_CONTROL) {
        style &= ~(WS_CAPTION | WS_SYSMENU);
        ex_style |= WS_EX_CONTROLPARENT;
    } else if (!child) {
        ex_style |= WS_EX_CONTROLPARENT;
    }
    if (style & DS_MODALFRAME) ex_style |= WS_EX_DLGMODALFRAME;
    if (style & DS_CONTEXTHELP) ex_style |= WS_EX_CONTEXTHELP;
    if (style & DS_SYSMODAL) ex_style |= WS_EX_TOPMOST;
}

void create_window_style_rules(bool child, u32& style, u32& ex_style) noexcept {
    const bool top_level = !child || (style & WS_POPUP) != 0;
    const bool overlapped = (style & (WS_POPUP | WS_CHILD)) == 0;
    if (overlapped) style |= WS_CAPTION;
    if (top_level) style |= kWsClipSiblings;
    const bool edge = overlapped || (ex_style & WS_EX_DLGMODALFRAME) != 0 ||
        ((style & (kWsDlgFrame | kWsThickFrame)) != 0 && (ex_style & WS_EX_STATICEDGE) == 0);
    ex_style = edge ? (ex_style | kWsExWindowEdge) : (ex_style & ~kWsExWindowEdge);
}

} // namespace vitreo::winapi::user32::dlg
