#pragma once
/// @file control_richedit.hpp
/// @brief One rich edit control's state (control_richedit*.cpp).
///
/// user32 owns the Rich Edit classes (RICHEDIT50W, RichEdit20W/A and the
/// Rich Edit 1.0 class RICHEDIT): the document (richedit_model.hpp), the
/// selection, undo, event mask and options, and its layout. The class
/// procedure paints in GDI and takes its own mouse and keyboard input as WM_*
/// messages, so a superclass or subclass procedure sees every message first.

#include <vitreo/common.hpp>
#include "winapi/user32/messages/richedit_model.hpp"
#include "windowing/model/window_types.hpp"

#include <optional>
#include <string>
#include <vector>

namespace vitreo::winapi::inline user32 {

struct RichEditLine {
    i32 start = 0;          ///< first character
    i32 end = 0;            ///< one past the last character (the break included)
    i32 y = 0;              ///< top, document pixels
    i32 height = 0;
    i32 ascent = 0;
    i32 left = 0;           ///< x of the first character, document pixels
    i32 right = 0;          ///< x after the last visible character
    bool first_in_para = false;
    bool last_in_para = false;
    /// The x of each character boundary [start, end] (end - start + 1 values).
    std::vector<i32> xs;
};

struct RichEditFont {
    richedit::CharFormat key;   ///< face, size, weight, italic, underline, strike, charset
    i32 zoom_num = 0, zoom_den = 0;
    u32 handle = 0;
    i32 ascent = 0, descent = 0, height = 0, ave_width = 0;
};

struct RichEditUndo {
    i32 at = 0;                     ///< where the change starts
    richedit::Fragment removed;     ///< what it removed
    i32 inserted = 0;               ///< how many characters it inserted
    i32 sel_min = 0, sel_max = 0;   ///< selection before the change
    u32 uid = 0;                    ///< UID_*
};

struct RichEditState {
    bool initialized = false;
    bool unicode = true;            ///< a W class (RichEdit20A / RICHEDIT are ANSI)
    bool version1 = false;          ///< the Rich Edit 1.0 class RICHEDIT
    richedit::Document doc;
    richedit::CharFormat default_cf = richedit::default_char_format();
    richedit::ParaFormat default_pf = richedit::default_para_format();
    /// The format typing at an empty selection uses, when set by
    /// EM_SETCHARFORMAT(SCF_SELECTION) on an empty selection.
    std::optional<richedit::CharFormat> insertion_cf;
    i32 anchor = 0;                 ///< selection anchor
    i32 active = 0;                 ///< selection active end (the caret)
    i32 caret_x = -1;               ///< remembered x for Up / Down
    u32 event_mask = 0;
    u32 text_mode = 0x2A;           ///< TM_RICHTEXT | TM_MULTILEVELUNDO | TM_MULTICODEPAGE (measured)
    i32 limit = 32767;              ///< measured default
    bool modified = false;
    std::vector<RichEditUndo> undo, redo;
    i32 undo_limit = 100;
    bool typing_group = false;
    richedit::UrlDetect url;
    u32 edit_style = 0;
    bool auto_word_select = false;   ///< ECO_AUTOWORDSELECTION
    u32 edit_style_ex = 0;
    u32 typography = 0;
    u32 lang_options = 0x182;       ///< measured default
    u16 bidi_mask = 0, bidi_effects = 0;
    u32 ime_mode_bias = 0, ctf_mode_bias = 0;
    u32 word_wrap_mode = 0;
    u32 page_rotate = 0;
    u64 palette = 0;
    u32 bk_color = 0;
    bool bk_system = true;
    i32 zoom_num = 0, zoom_den = 0;
    i32 target_width = 0;           ///< EM_SETTARGETDEVICE line width (twips; 1: no wrap)
    u64 target_dc = 0;
    bool rect_set = false;
    windowing::Rect rect{};         ///< EM_SETRECT formatting rectangle (client)
    i32 margin_left = 1, margin_right = 1;
    bool report_margins = true;     ///< EM_GETMARGINS reports them (RICHEDIT50W only)
    u32 cf_mask = 0xFFFFFFFFu;      ///< EM_GETCHARFORMAT's mask of supported members
    i32 scroll_x = 0, scroll_y = 0;
    bool hide_selection = false;
    bool focused = false;
    bool show_vbar = true, show_hbar = true;   ///< EM_SHOWSCROLLBAR
    bool wants_vbar = false, wants_hbar = false;   ///< WS_VSCROLL / WS_HSCROLL at creation
    u16 password = 0;
    bool overwrite = false;
    u64 font = 0;                   ///< WM_SETFONT's font
    // Layout.
    bool layout_valid = false;
    i32 layout_width = -1;
    std::vector<RichEditLine> lines;
    i32 content_height = 0;
    i32 content_width = 0;
    i32 last_requested_height = -1;
    std::vector<RichEditFont> fonts;
    // Input.
    bool selecting = false;
    i32 select_origin_a = 0, select_origin_b = 0;   ///< the word / line a drag started on
    u32 select_unit = 0;            ///< 0 characters, 1 words, 2 lines
    i32 wheel_delta = 0;
    i32 last_sel_min = -1, last_sel_max = -1;
};

} // namespace vitreo::winapi::user32
