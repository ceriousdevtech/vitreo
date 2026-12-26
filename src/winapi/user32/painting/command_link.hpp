// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file command_link.hpp
/// @brief comctl32 v6 command links (BS_COMMANDLINK / BS_DEFCOMMANDLINK):
///        their layout (BCM_GETIDEALSIZE) and drawing (the Button class
///        procedure's WM_PAINT / WM_PRINTCLIENT).
///
/// Measured on Windows 11 at 96 DPI (tools/oracle_probe/
/// button_cmdlink_keys_probe.c, button_cmdlink_keys_probe{64,32}.expected,
/// x86 = x64), with the BUTTON theme's values ([theme] rows):
///  * Fonts: the title in the theme's BP_COMMANDLINK font, Segoe UI -16
///    regular; the note in Segoe UI -12 regular. WM_SETFONT changes neither.
///  * The text after the first newline of the window text is the note unless
///    BCM_SETNOTE set one. '&' is a mnemonic prefix in the title only.
///  * Content margins 7 (left, right) and 10 (top, bottom); the glyph is a
///    20x20 arrow at the left margin (a 16x16 shield with BCM_SETSHIELD), the
///    text starts 5 pixels after it. The title's lines (word-wrapped to the
///    text width) start at the top margin; the note's 1 pixel below them.
///    Nothing is centred vertically; a short button clips.
///  * Colours (theme TMT_TEXTCOLOR per CMDLS_* state): the title, the note
///    and the arrow are drawn in the state's colour; a disabled arrow is
///    0xCCCCCC. Hot: a 1-pixel 0xE5E5E5 frame; pressed: a 0xCCCCCC frame
///    filled 0xE5E5E5; default (BS_DEFCOMMANDLINK): a 0xBFDDF5 frame.
///  * The background is the parent's WM_CTLCOLORBTN brush; a focused link
///    shows a focus rectangle 3 pixels inside its edges.
///  * BCM_GETIDEALSIZE: cy = 10 + title height (+ 1 + note height) + 10;
///    with cxIdeal 0 nothing wraps and cx is 0; otherwise the text wraps to
///    cxIdeal less the fixed parts and cx is the widest line plus them, at
///    most cxIdeal. An empty title reports cxIdeal x 41.
/// The arrow and shield artwork is the host's own (BitmapHost), never
/// Windows'.

#include <vitreo/common.hpp>
#include "winapi/system/ntdll/object/handle.hpp"
#include "winapi/fwd.hpp"

#include <string>
#include <string_view>

namespace vitreo::windowing { class BitmapHost; }

namespace vitreo::winapi::command_link {

struct Text {
    std::u16string title;
    std::u16string note;
};

/// The title (window text up to the first newline) and the note
/// (@p bcm_note when not empty, else the window text after that newline).
[[nodiscard]] Text split(std::u16string_view window_text, std::u16string_view bcm_note);

/// BCM_GETIDEALSIZE for a command link; false (logged UNIMPLEMENTED) for
/// a layout not measured.
[[nodiscard]] bool ideal_size(GdiManager& gdi, const Text& text, bool shield, i32 in_cx, i32& cx, i32& cy);

/// CMDLS_* (vsstyle.h).
enum class State : u32 { Normal = 1, Hot = 2, Pressed = 3, Disabled = 4, Defaulted = 5 };

struct PaintState {
    State state = State::Normal;
    bool shield = false;
    bool focus_rect = false;   ///< focused and UISF_HIDEFOCUS clear
    bool hide_prefix = false;  ///< UISF_HIDEACCEL set
};

/// Draws a @p width x @p height command link on @p dc (background already
/// erased by the caller).
void paint(GdiManager& gdi, windowing::BitmapHost* host, Handle dc, i32 width, i32 height, const Text& text,
           const PaintState& ps);

}  // namespace vitreo::winapi::command_link
