#pragma once
/// @file control_toolbar.hpp
/// @brief The ToolbarWindow32 class's state and layout (comctl32 v6).
///
/// Contract: Learn "Toolbar Control Reference" (TB_* messages, TBBUTTON,
/// TBBUTTONINFO, TBSTYLE_*/BTNS_*/TBSTATE_*). Geometry Learn leaves open was
/// measured on Windows 11 by tools/oracle_probe/comctl_bars_probe
/// (tests/oracle_data/comctl_bars_probe{32,64}.expected, identical):
///  - defaults: bitmap 16x16, padding 7x6, so a fresh button is 23x22;
///  - TB_SETBITMAPSIZE(w,h) makes the button (w+7, h+6) whatever it was;
///  - TB_SETBUTTONSIZE(w,h) keeps at least (bitmap + padding);
///  - TBSTYLE_LIST: base width = image + widest text + padding + 4, an
///    autosize button image + text + padding + 8, a text-only (I_IMAGENONE)
///    autosize button text + padding + 4, an imageless-text autosize button
///    image + padding + 4; height = image + padding;
///  - text below the image: base width = max(image, text) + padding,
///    height = image + padding + text height + 1;
///  - buttons are laid edge to edge from (0, 0).
///
/// Values chosen while winoracle was unreachable, each PENDING MEASUREMENT
/// (comctl_bars_probe does not cover them yet):
///  - kDropArrowWidth (15): the width BTNS_DROPDOWN + TBSTYLE_EX_DRAWDDARROWS
///    and BTNS_WHOLEDROPDOWN add to a button;
///  - TBMETRICS defaults: bar padding 0x0, button spacing 0x0 (what
///    TB_GETMETRICS reported before as well); bar padding offsets the first
///    button and adds to the bar height, spacing goes between buttons/rows;
///  - the insertion-mark colour default (0, black) and its 2-pixel bar;
///  - TB_INSERTMARKHITTEST off a button: the nearest button on that row,
///    TBIMHT_BACKGROUND, FALSE;
///  - NMTBCUSTOMDRAW defaults: iListGap 4, clrHighlightHotTrack COLOR_HIGHLIGHT.

#include <vitreo/common.hpp>

#include <string>
#include <vector>

namespace vitreo::winapi::inline user32 {

namespace tb {
// commctrl.h TBSTYLE_* / CCS_* (window style bits).
inline constexpr u32 TBSTYLE_TOOLTIPS = 0x0100, TBSTYLE_WRAPABLE = 0x0200, TBSTYLE_ALTDRAG = 0x0400,
                     TBSTYLE_FLAT = 0x0800, TBSTYLE_LIST = 0x1000, TBSTYLE_CUSTOMERASE = 0x2000,
                     TBSTYLE_REGISTERDROP = 0x4000, TBSTYLE_TRANSPARENT = 0x8000;
inline constexpr u32 CCS_TOP = 0x1, CCS_NOMOVEY = 0x2, CCS_BOTTOM = 0x3, CCS_NORESIZE = 0x4,
                     CCS_NOPARENTALIGN = 0x8, CCS_ADJUSTABLE = 0x20, CCS_NODIVIDER = 0x40, CCS_VERT = 0x80;
inline constexpr u8 BTNS_SEP = 0x01, BTNS_CHECK = 0x02, BTNS_GROUP = 0x04, BTNS_DROPDOWN = 0x08,
                    BTNS_AUTOSIZE = 0x10, BTNS_NOPREFIX = 0x20, BTNS_SHOWTEXT = 0x40,
                    BTNS_WHOLEDROPDOWN = 0x80;
inline constexpr u8 TBSTATE_CHECKED = 0x01, TBSTATE_PRESSED = 0x02, TBSTATE_ENABLED = 0x04,
                    TBSTATE_HIDDEN = 0x08, TBSTATE_INDETERMINATE = 0x10, TBSTATE_WRAP = 0x20,
                    TBSTATE_ELLIPSES = 0x40, TBSTATE_MARKED = 0x80;
inline constexpr u32 TBSTYLE_EX_DRAWDDARROWS = 0x1, TBSTYLE_EX_MULTICOLUMN = 0x2,
                     TBSTYLE_EX_VERTICAL = 0x4, TBSTYLE_EX_MIXEDBUTTONS = 0x8,
                     TBSTYLE_EX_HIDECLIPPEDBUTTONS = 0x10, TBSTYLE_EX_DOUBLEBUFFER = 0x80;
inline constexpr i32 I_IMAGENONE = -2, I_IMAGECALLBACK = -1;
// TBINSERTMARK.dwFlags, NMTBHOTITEM.dwFlags (commctrl.h).
inline constexpr u32 TBIMHT_AFTER = 0x1, TBIMHT_BACKGROUND = 0x2;
inline constexpr u32 HICF_OTHER = 0x0, HICF_MOUSE = 0x1, HICF_ARROWKEYS = 0x2, HICF_ACCELERATOR = 0x4,
                     HICF_DUPACCEL = 0x8, HICF_ENTERING = 0x10, HICF_LEAVING = 0x20, HICF_RESELECT = 0x40,
                     HICF_LMOUSE = 0x80, HICF_TOGGLEDROPDOWN = 0x100;
// TBN_* (TBN_FIRST = -700), TBDDRET_*, TBMF_* (commctrl.h).
inline constexpr i32 TBN_FIRST = -700;
inline constexpr i32 TBN_GETBUTTONINFOA = TBN_FIRST - 0, TBN_BEGINDRAG = TBN_FIRST - 1,
                     TBN_ENDDRAG = TBN_FIRST - 2, TBN_BEGINADJUST = TBN_FIRST - 3,
                     TBN_ENDADJUST = TBN_FIRST - 4, TBN_RESET = TBN_FIRST - 5,
                     TBN_QUERYINSERT = TBN_FIRST - 6, TBN_QUERYDELETE = TBN_FIRST - 7,
                     TBN_TOOLBARCHANGE = TBN_FIRST - 8, TBN_CUSTHELP = TBN_FIRST - 9,
                     TBN_DROPDOWN = TBN_FIRST - 10, TBN_GETOBJECT = TBN_FIRST - 12,
                     TBN_HOTITEMCHANGE = TBN_FIRST - 13, TBN_DRAGOUT = TBN_FIRST - 14,
                     TBN_DELETINGBUTTON = TBN_FIRST - 15, TBN_GETDISPINFOA = TBN_FIRST - 16,
                     TBN_GETDISPINFOW = TBN_FIRST - 17, TBN_GETINFOTIPA = TBN_FIRST - 18,
                     TBN_GETINFOTIPW = TBN_FIRST - 19, TBN_GETBUTTONINFOW = TBN_FIRST - 20,
                     TBN_RESTORE = TBN_FIRST - 21, TBN_SAVE = TBN_FIRST - 22,
                     TBN_INITCUSTOMIZE = TBN_FIRST - 23;
inline constexpr u32 TBDDRET_DEFAULT = 0, TBDDRET_NODEFAULT = 1, TBDDRET_TREATPRESSED = 2;
inline constexpr u32 TBNF_IMAGE = 0x1, TBNF_TEXT = 0x2, TBNF_DI_SETITEM = 0x10000000;
inline constexpr u32 TBMF_PAD = 0x1, TBMF_BARPAD = 0x2, TBMF_BUTTONSPACING = 0x4;
// TBCDRF_* (NM_CUSTOMDRAW item returns, commctrl.h).
inline constexpr u32 TBCDRF_NOEDGES = 0x10000, TBCDRF_HILITEHOTTRACK = 0x20000, TBCDRF_NOOFFSET = 0x40000,
                     TBCDRF_NOMARK = 0x80000, TBCDRF_NOETCHEDEFFECT = 0x100000, TBCDRF_BLENDICON = 0x200000,
                     TBCDRF_NOBACKGROUND = 0x400000, TBCDRF_USECDCOLORS = 0x800000;
/// PENDING MEASUREMENT (see the file comment).
inline constexpr i32 kDropArrowWidth = 15;
inline constexpr i32 kDefaultListGap = 4;
} // namespace tb

struct ToolbarButtonModel {
    i32 image = 0;
    u32 command = 0;
    u8 state = 0;
    u8 style = 0;
    u64 data = 0;
    /// iString as given: a string-pool index or a guest pointer (kept for
    /// TB_GETBUTTON, which hands back what the caller stored).
    u64 string_ref = static_cast<u64>(-1);
    std::u16string text;  ///< the button's text (from the pointer or pool)
    bool has_text = false;
    i32 cx = 0;           ///< TBBUTTONINFO cx (0 = computed)
};

struct ToolbarRect { i32 left = 0, top = 0, right = 0, bottom = 0; };

/// The NMTBCUSTOMDRAW fields a parent may change at CDDS_ITEMPREPAINT.
struct ToolbarCdColors {
    u32 item_state = 0;
    u32 text = 0, mark = 0, text_highlight = 0, face = 0, highlight = 0, hot_track = 0;
    i32 string_bk_mode = 1, hl_string_bk_mode = 2;
    ToolbarRect text_rect{};
};

struct ToolbarModel {
    u32 struct_size = 0;          ///< TB_BUTTONSTRUCTSIZE (0 until sent)
    i32 bitmap_cx = 16, bitmap_cy = 16;
    i32 padding_cx = 7, padding_cy = 6;
    i32 button_cx = 0, button_cy = 0;  ///< explicit size (0 = computed)
    bool button_size_explicit = false;
    i32 min_width = 0, max_width = 0;  ///< TB_SETBUTTONWIDTH
    i32 indent = 0;
    i32 max_text_rows = 1;
    u32 ex_style = 0;
    u32 draw_text_flags = 0, draw_text_mask = 0;
    i32 hot_item = -1;
    bool anchor_highlight = false;
    bool unicode = true;
    u32 parent_override = 0;      ///< TB_SETPARENT
    u64 tooltips = 0;
    u64 image_lists[4][8]{};      ///< normal, hot, disabled, pressed x list index
    u64 own_image_list = 0;       ///< the list TB_ADDBITMAP built
    i32 own_bitmap_images = 0;    ///< images added through TB_ADDBITMAP
    std::vector<std::u16string> strings;  ///< TB_ADDSTRING pool
    std::vector<ToolbarButtonModel> buttons;
    i32 text_height = 0;          ///< measured font line height
    i32 version = 6;
    // TB_SETMETRICS (PENDING MEASUREMENT defaults, see the file comment).
    i32 bar_pad_cx = 0, bar_pad_cy = 0;
    i32 spacing_cx = 0, spacing_cy = 0;
    // TB_SETINSERTMARK / TB_SETINSERTMARKCOLOR.
    i32 mark_button = -1;
    u32 mark_flags = 0;
    u32 mark_color = 0;
    // Interaction state of the class procedure.
    i32 pressed = -1;             ///< button the left button went down on
    bool press_inside = false;    ///< the pointer is still over it
    i32 dropdown = -1;            ///< button shown pressed during TBN_DROPDOWN
    bool tracking_leave = false;  ///< TrackMouseEvent(TME_LEAVE) armed
    i32 tip_item = -2;            ///< button whose tooltip is shown (-2 none)
    bool redraw = true;           ///< WM_SETREDRAW
    bool created = false;         ///< initialised from the window
};

/// Text width of a button for layout (font metrics supplied by the caller).
using ToolbarTextWidth = i32 (*)(const std::u16string&, void* context);

struct ToolbarLayout {
    i32 base_cx = 0, base_cy = 0;  ///< TB_GETBUTTONSIZE
    std::vector<ToolbarRect> rects;  ///< per button; hidden buttons empty
    std::vector<ToolbarRect> arrows; ///< the separate drop-down arrow part (empty if none)
    i32 width = 0, height = 0;       ///< bounding size of the visible buttons
    i32 rows = 0;
};

/// Whether @p button shows its text in this toolbar.
[[nodiscard]] bool toolbar_button_shows_text(const ToolbarModel& model, u32 style,
                                             const ToolbarButtonModel& button);

/// Lay the buttons out for window @p style and client width @p client_cx
/// (wrapping only with TBSTYLE_WRAPABLE or TBSTATE_WRAP).
[[nodiscard]] ToolbarLayout toolbar_layout(const ToolbarModel& model, u32 style, i32 client_cx,
                                           ToolbarTextWidth text_width, void* context);

/// Whether @p button draws a separate drop-down arrow part
/// (BTNS_DROPDOWN with TBSTYLE_EX_DRAWDDARROWS).
[[nodiscard]] bool toolbar_has_split_arrow(const ToolbarModel& model, const ToolbarButtonModel& button);
/// Whether a click anywhere on @p button sends TBN_DROPDOWN
/// (BTNS_WHOLEDROPDOWN, or BTNS_DROPDOWN without TBSTYLE_EX_DRAWDDARROWS).
[[nodiscard]] bool toolbar_whole_dropdown(const ToolbarModel& model, const ToolbarButtonModel& button);

struct ToolbarHit {
    i32 index = -1;      ///< button under the point, -1 none
    bool arrow = false;  ///< in its separate drop-down arrow part
};
/// The visible button under client point (@p x, @p y).
[[nodiscard]] ToolbarHit toolbar_hit(const ToolbarLayout& layout, i32 x, i32 y);

struct ToolbarInsertMark {
    i32 button = -1;
    u32 flags = 0;
    bool on_button = false;  ///< TB_INSERTMARKHITTEST's return
};
/// TB_INSERTMARKHITTEST for client point (@p x, @p y).
[[nodiscard]] ToolbarInsertMark toolbar_insert_mark_hit(const ToolbarModel& model, const ToolbarLayout& layout,
                                                        i32 x, i32 y);

} // namespace vitreo::winapi::user32
