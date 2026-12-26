// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file comdlg32_guest_ui.hpp
/// @brief What comdlg32's guest-HWND dialogs (Find / Replace, the hooked or
///        templated Font dialog) share: calls into the guest's own user32 /
///        gdi32 / kernel32 exports, guest temporary memory, and an in-code
///        DLGTEMPLATE writer.
///
/// The dialogs are ordinary guest windows: the template is built in guest
/// memory and handed to user32's CreateDialogIndirectParamW /
/// DialogBoxIndirectParamW with a comdlg32 dialog procedure (an internal
/// export), so the dialog manager, IsDialogMessage, the controls and the
/// window presentation are user32's and the macOS chrome follows the
/// presentation policy for any owned guest popup.

#include "winapi/core/thunk_registry.hpp"
#include <vitreo/common.hpp>

#include <functional>
#include <initializer_list>
#include <string>
#include <string_view>
#include <vector>

namespace vitreo::winapi { class Marshaler; }

namespace vitreo::winapi::inline comdlg32 {

/// Invokes a guest function (an export's thunk, a hook) with native-width
/// arguments; same shape as the other managers' GuestCall.
using ComdlgGuestCall = std::function<u64(GuestAddr, const u64*, usize, bool)>;

/// Wiring (dll registry / run callbacks; tests install fakes).
void set_comdlg32_guest_call(ComdlgGuestCall call);
void set_comdlg32_thunk_registry(ThunkRegistry* thunks);

namespace guest_ui {

/// Message and control ids (winuser.h, dlgs.h, commdlg.h).
inline constexpr u32 WM_DESTROY = 0x0002, WM_PAINT = 0x000F, WM_CLOSE = 0x0010, WM_NCDESTROY = 0x0082,
                     WM_INITDIALOG = 0x0110, WM_COMMAND = 0x0111, WM_TIMER = 0x0113,
                     WM_DRAWITEM = 0x002B, WM_MEASUREITEM = 0x002C, WM_SETFONT = 0x0030, WM_GETFONT = 0x0031,
                     WM_USER = 0x0400;
inline constexpr u32 IDOK = 1, IDCANCEL = 2, IDABORT = 3;
inline constexpr u32 psh1 = 0x400, psh2 = 0x401, psh3 = 0x402, pshHelp = 0x40E, chx1 = 0x410, chx2 = 0x411,
                     chx3 = 0x412, rad1 = 0x420, rad2 = 0x421, grp1 = 0x430, grp2 = 0x431, stc1 = 0x440,
                     stc2 = 0x441, stc3 = 0x442, stc4 = 0x443, stc5 = 0x444, stc6 = 0x445, stc7 = 0x446,
                     cmb1 = 0x470, cmb2 = 0x471, cmb3 = 0x472, cmb4 = 0x473, cmb5 = 0x474, edt1 = 0x480,
                     edt2 = 0x481;
inline constexpr u32 BM_GETCHECK = 0x00F0, BM_SETCHECK = 0x00F1, EM_LIMITTEXT = 0x00C5, EN_CHANGE = 0x0300;
inline constexpr u32 SW_HIDE = 0, SW_SHOWNORMAL = 1, SW_SHOW = 5;
inline constexpr u32 RT_DIALOG = 5;
inline constexpr u32 CDERR_STRUCTSIZE = 0x0001, CDERR_INITIALIZATION = 0x0002, CDERR_NOTEMPLATE = 0x0003,
                     CDERR_NOHINSTANCE = 0x0004, CDERR_FINDRESFAILURE = 0x0006, CDERR_LOADRESFAILURE = 0x0007,
                     CDERR_LOCKRESFAILURE = 0x0008, CDERR_MEMALLOCFAILURE = 0x0009, CDERR_NOHOOK = 0x000B,
                     CDERR_DIALOGFAILURE = 0xFFFF;

/// Calls `dll!name` through the guest's export with native-width arguments.
/// @p missing reports an absent runtime or export (the call returns 0).
u64 call(Marshaler& m, const char* dll, const char* name, std::initializer_list<u64> args,
         bool* missing = nullptr);
/// Calls a guest function pointer (a hook) with native-width arguments.
u64 call_ptr(Marshaler& m, GuestAddr fn, std::initializer_list<u64> args);
/// The address of comdlg32's internal export @p name (a dialog or enum
/// procedure), or 0.
GuestAddr internal_proc(const char* name);
/// Whether a runtime is installed (guest calls and the thunk registry).
bool available();

/// A zero-filled guest LocalAlloc block freed on scope exit. Each guest
/// operation that needs memory gets its own block, so re-entrant dialog
/// procedure calls never share scratch memory.
class Temp {
public:
    Temp(Marshaler& m, u32 bytes);
    ~Temp();
    Temp(const Temp&) = delete;
    Temp& operator=(const Temp&) = delete;
    [[nodiscard]] GuestAddr at() const { return at_; }
    [[nodiscard]] explicit operator bool() const { return at_ != 0; }

private:
    Marshaler& m_;
    GuestAddr at_{0};
};

/// Guest UTF-16 helpers.
void write_wide(Marshaler& m, GuestAddr at, std::u16string_view s);
std::u16string read_wide(Marshaler& m, GuestAddr at, usize max_units);
/// The window text of @p hwnd (GetWindowTextW).
std::u16string window_text(Marshaler& m, u64 hwnd);
/// SetWindowTextW / SetDlgItemTextW with a host string.
void set_window_text(Marshaler& m, u64 hwnd, std::u16string_view s);
u64 item(Marshaler& m, u64 dlg, u32 id);
u64 send(Marshaler& m, u64 hwnd, u32 msg, u64 wp, u64 lp);
u64 send_item(Marshaler& m, u64 dlg, u32 id, u32 msg, u64 wp, u64 lp);
void show(Marshaler& m, u64 dlg, u32 id, bool visible);
void enable(Marshaler& m, u64 dlg, u32 id, bool enabled);
bool checked(Marshaler& m, u64 dlg, u32 id);
void set_check(Marshaler& m, u64 dlg, u32 id, bool on);
u32 register_message(Marshaler& m, std::u16string_view name);

/// ANSI <-> UTF-16 in the process code page.
std::u16string from_ansi(std::string_view bytes);
std::string to_ansi(std::u16string_view s);

/// A DLGTEMPLATE (non-EX) with DS_SETFONT (default "MS Shell Dlg" 8).
struct TemplateItem {
    u16 cls;        ///< predefined class atom (0x80 button ... 0x85 combobox)
    u32 style;
    u32 ex_style;
    i16 x, y, cx, cy;
    u16 id;
    const char16_t* text;
};
inline constexpr u16 kButton = 0x80, kEdit = 0x81, kStatic = 0x82, kListBox = 0x83, kComboBox = 0x85;
std::vector<u8> build_template(u32 style, u32 ex_style, i16 x, i16 y, i16 cx, i16 cy,
                               std::u16string_view caption, const std::vector<TemplateItem>& items,
                               u16 font_points = 8, std::u16string_view font = u"MS Shell Dlg");

/// One-time "[vitreo] UNIMPLEMENTED comdlg32!<api>: <what>" line.
void unimplemented_once(const std::string& api_and_case);

}  // namespace guest_ui

}  // namespace vitreo::winapi::comdlg32
