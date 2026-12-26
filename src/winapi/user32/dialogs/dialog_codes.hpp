// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file dialog_codes.hpp
/// @brief Dialog manager constants (WinUser.h) and the WM_GETDLGCODE answers
///        of the predefined control classes Vitreo hosts natively.
///
/// Values: WinUser.h (DLGC_*, UIS_*, UISF_*, DC_HASDEFID, BS_TYPEMASK,
/// SS_*, DS_*, WS_EX_*). The per-class WM_GETDLGCODE results are measured
/// (tools/oracle_probe/dialog_keyboard_probe.c section C,
/// tests/oracle_data/dialog_keyboard_probe{32,64}.expected; x86 = x64).

#include <vitreo/common.hpp>

#include <string_view>

namespace vitreo::winapi::inline user32::dlg {

// Messages.
inline constexpr u32 WM_NEXTDLGCTL = 0x0028;
inline constexpr u32 WM_GETDLGCODE = 0x0087;
inline constexpr u32 WM_CHANGEUISTATE = 0x0127;
inline constexpr u32 WM_UPDATEUISTATE = 0x0128;
inline constexpr u32 WM_QUERYUISTATE = 0x0129;
inline constexpr u32 DM_GETDEFID = 0x0400;
inline constexpr u32 DM_SETDEFID = 0x0401;
inline constexpr u32 BM_CLICK = 0x00F5;
inline constexpr u32 BM_GETCHECK = 0x00F0;
inline constexpr u32 BM_SETSTATE = 0x00F3;
inline constexpr u32 BM_SETSTYLE = 0x00F4;
inline constexpr u32 EM_SETSEL = 0x00B1;

// WinUser.h DLGWINDOWEXTRA: the window bytes a dialog class reserves for the
// dialog manager (30 on x86 and x64 alike).
inline constexpr u32 DLGWINDOWEXTRA = 30;

// WM_GETDLGCODE results.
inline constexpr u32 DLGC_WANTARROWS = 0x0001;
inline constexpr u32 DLGC_WANTTAB = 0x0002;
inline constexpr u32 DLGC_WANTALLKEYS = 0x0004;
inline constexpr u32 DLGC_WANTMESSAGE = 0x0004;
inline constexpr u32 DLGC_HASSETSEL = 0x0008;
inline constexpr u32 DLGC_DEFPUSHBUTTON = 0x0010;
inline constexpr u32 DLGC_UNDEFPUSHBUTTON = 0x0020;
inline constexpr u32 DLGC_RADIOBUTTON = 0x0040;
inline constexpr u32 DLGC_WANTCHARS = 0x0080;
inline constexpr u32 DLGC_STATIC = 0x0100;
inline constexpr u32 DLGC_BUTTON = 0x2000;

// UI state (WM_CHANGEUISTATE / WM_UPDATEUISTATE / WM_QUERYUISTATE).
inline constexpr u32 UIS_SET = 1;
inline constexpr u32 UIS_CLEAR = 2;
inline constexpr u32 UIS_INITIALIZE = 3;
inline constexpr u32 UISF_HIDEFOCUS = 0x1;
inline constexpr u32 UISF_HIDEACCEL = 0x2;
inline constexpr u32 UISF_ACTIVE = 0x4;
inline constexpr u32 UISF_ALL = UISF_HIDEFOCUS | UISF_HIDEACCEL | UISF_ACTIVE;

inline constexpr u32 DC_HASDEFID = 0x534B;
inline constexpr u32 IDOK = 1;
inline constexpr u32 IDCANCEL = 2;
inline constexpr u32 BN_CLICKED = 0;

// Styles.
inline constexpr u32 WS_TABSTOP = 0x00010000;
inline constexpr u32 WS_GROUP = 0x00020000;
inline constexpr u32 WS_DISABLED = 0x08000000;
inline constexpr u32 WS_VISIBLE = 0x10000000;
inline constexpr u32 WS_CHILD = 0x40000000;
inline constexpr u32 WS_POPUP = 0x80000000;
inline constexpr u32 WS_BORDER = 0x00800000;
inline constexpr u32 WS_CAPTION = 0x00C00000;
inline constexpr u32 WS_SYSMENU = 0x00080000;
inline constexpr u32 WS_EX_DLGMODALFRAME = 0x00000001;
inline constexpr u32 WS_EX_NOPARENTNOTIFY = 0x00000004;
inline constexpr u32 WS_EX_TOPMOST = 0x00000008;
inline constexpr u32 WS_EX_CLIENTEDGE = 0x00000200;
inline constexpr u32 WS_EX_CONTEXTHELP = 0x00000400;
inline constexpr u32 WS_EX_CONTROLPARENT = 0x00010000;
inline constexpr u32 WS_EX_STATICEDGE = 0x00020000;
inline constexpr u32 DS_SYSMODAL = 0x0002;
inline constexpr u32 DS_3DLOOK = 0x0004;
inline constexpr u32 DS_MODALFRAME = 0x0080;
inline constexpr u32 DS_CONTROL = 0x0400;
inline constexpr u32 DS_CONTEXTHELP = 0x2000;
inline constexpr u32 BS_TYPEMASK = 0x0000000F;
inline constexpr u32 BS_PUSHBUTTON = 0x0;
inline constexpr u32 BS_DEFPUSHBUTTON = 0x1;
inline constexpr u32 BS_RADIOBUTTON = 0x4;
inline constexpr u32 BS_GROUPBOX = 0x7;
inline constexpr u32 BS_AUTORADIOBUTTON = 0x9;
inline constexpr u32 SS_TYPEMASK = 0x0000001F;
inline constexpr u32 SS_ETCHEDHORZ = 0x10;
inline constexpr u32 SS_NOPREFIX = 0x00000080;
inline constexpr u32 SS_SUNKEN = 0x00001000;
inline constexpr u32 ES_MULTILINE = 0x0004;
inline constexpr u32 ES_WANTRETURN = 0x1000;
inline constexpr u32 CBS_TYPEMASK = 0x0003;
inline constexpr u32 CBS_SIMPLE = 0x0001;

// Keys.
inline constexpr u32 VK_TAB = 0x09;
inline constexpr u32 VK_RETURN = 0x0D;
inline constexpr u32 VK_SHIFT = 0x10;
inline constexpr u32 VK_CONTROL = 0x11;
inline constexpr u32 VK_MENU = 0x12;
inline constexpr u32 VK_ESCAPE = 0x1B;
inline constexpr u32 VK_LEFT = 0x25;
inline constexpr u32 VK_UP = 0x26;
inline constexpr u32 VK_RIGHT = 0x27;
inline constexpr u32 VK_DOWN = 0x28;
inline constexpr u32 VK_EXECUTE = 0x2B;

/// The predefined control class a native control belongs to, by its
/// GetClassName / base class name (case-insensitive).
enum class PredefinedClass { None, Button, Edit, Static, ListBox, ComboBox, ScrollBar };
[[nodiscard]] PredefinedClass predefined_class(std::wstring_view class_name) noexcept;

/// WM_GETDLGCODE of a predefined control (measured, section C): @p has_msg
/// tells whether lParam carried a MSG, @p message / @p vk its message and
/// wParam. nullopt-like: returns false for a class that is not predefined.
/// @p common_controls_v6: the Button is comctl32 v6's, whose split buttons
/// and command links are push buttons (button_cmdlink_keys_probe [code]).
[[nodiscard]] bool predefined_dlg_code(PredefinedClass cls, u32 style, bool has_msg,
                                       u32 message, u64 vk, u32& code,
                                       bool common_controls_v6 = false) noexcept;

/// The type BM_SETSTYLE stores (BS_TYPEMASK bits): wParam's type, except
/// that comctl32 v6 keeps a split button or command link one when wParam is
/// BS_PUSHBUTTON / BS_DEFPUSHBUTTON (0 -> BS_SPLITBUTTON / BS_COMMANDLINK,
/// 1 -> BS_DEFSPLITBUTTON / BS_DEFCOMMANDLINK; button_cmdlink_keys_probe
/// [setstyle]); user32's Button stores wParam's type.
[[nodiscard]] u32 button_set_style_type(u32 old_type, u32 new_type, bool common_controls_v6) noexcept;

/// Styles the dialog manager stores for a control it creates from a
/// template item (section S / R): WS_EX_NOPARENTNOTIFY on every control;
/// WS_BORDER becomes WS_EX_CLIENTEDGE (a combo box only loses WS_BORDER);
/// an SS_SUNKEN, SS_ETCHEDHORZ or SS_ETCHEDVERT static (not SS_ETCHEDFRAME)
/// gets WS_EX_STATICEDGE.
void dialog_item_styles(PredefinedClass cls, u32& style, u32& ex_style) noexcept;

/// Styles the dialog manager stores for a dialog it creates (section S),
/// before CreateWindowEx's own rules (WS_CLIPSIBLINGS, WS_EX_WINDOWEDGE,
/// WS_CAPTION for an overlapped window): DS_3DLOOK always; a top-level
/// dialog or a DS_CONTROL one is WS_EX_CONTROLPARENT; DS_CONTROL drops
/// WS_CAPTION and WS_SYSMENU; DS_MODALFRAME adds WS_EX_DLGMODALFRAME,
/// DS_CONTEXTHELP WS_EX_CONTEXTHELP and DS_SYSMODAL WS_EX_TOPMOST.
void dialog_window_styles(bool child, u32& style, u32& ex_style) noexcept;

/// CreateWindowEx's stored-style rules (window.cpp, s1win_style_probe):
/// an overlapped window gets WS_CAPTION, a top-level window
/// WS_CLIPSIBLINGS, and WS_EX_WINDOWEDGE follows the frame.
void create_window_style_rules(bool child, u32& style, u32& ex_style) noexcept;

} // namespace vitreo::winapi::user32::dlg
