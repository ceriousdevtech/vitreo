#pragma once
/// @file control_treeview.hpp
/// @brief The SysTreeView32 class's state and geometry (comctl32 v6).
///
/// Contract: Learn "Tree-View Control Reference" (every TVM_* message, the
/// TVN_* / NM_* notifications, TVITEM / TVITEMEX / TVINSERTSTRUCT /
/// TVHITTESTINFO / NMTREEVIEW / NMTVCUSTOMDRAW / NMTVITEMCHANGE /
/// NMTVSTATEIMAGECHANGING, Tree-View Control Window Styles and Extended
/// Styles) and "About Tree-View Controls". Constants are CommCtrl.h's
/// (mingw-w64 commctrl.h, extracted, not typed from memory).
///
/// Everything Learn leaves open was measured on Windows 11 by
/// tools/oracle_probe/treeview_probe.c (tests/oracle_data/
/// treeview_probe{32,64}.expected; an interactive schtasks /it run; x86 and
/// x64 differ only in pointer-sized fields):
///  - item height = tmHeight + 3, rounded down to even without
///    TVS_NONEVENHEIGHT; TVM_SETITEMHEIGHT rounds odd values down (1 stays 1),
///    ignores values below 1 and -1 restores the font's height;
///  - default indent 19; TVM_SETINDENT stores the value (0 becomes 17) and
///    returns 0;
///  - columns: the item's content starts at 3 + indent x (level + 1 with
///    TVS_LINESATROOT, else level); the button zone is the indent before it
///    (from 3 further right when a normal image list is set); the state
///    image takes its width, a normal image its width + 3, then the label
///    rectangle = text width + 4; TVM_HITTEST reports the label up to and
///    including its right edge;
///  - hit test outside the client: TOLEFT x < 0, TORIGHT x > width, ABOVE
///    y < 0, BELOW y > height (the item is NULL); a row-less y is NOWHERE;
///  - TVS_CHECKBOXES builds its state image list (blank, unchecked, checked;
///    13 x 13) at the first paint, or at once when the style is added with
///    SetWindowLong; TVS_EX_PARTIAL/DIMMED/EXCLUSIONCHECKBOXES build it at
///    TVM_SETEXTENDEDSTYLE: blank, unchecked, checked, then partial, dimmed,
///    exclusion for the bits set. Items then start with state image 1. The
///    list is not destroyed with the control (Learn TVS_CHECKBOXES);
///  - a check box click or Space sends NM_TVSTATEIMAGECHANGING (nonzero
///    vetoes), then TVN_ITEMCHANGING / TVN_ITEMCHANGED; the new index is 1
///    for a checked (2) item and 2 for any other;
///  - notification order: NM_CLICK precedes the click's selection or
///    expansion; selection = TVN_SELCHANGING, ITEMCHANGING/ED for the old
///    then the new item, expansion of hidden ancestors, TVN_SELCHANGED;
///    TVM_EXPAND notifies only while TVIS_EXPANDEDONCE is clear;
///    TVM_DELETEITEM sends TVN_DELETEITEM children first and selects the
///    next sibling (else the previous, else the parent) of a deleted caret;
///  - scrolling: a line is one row or 5 pixels, a page the visible rows
///    minus one, a wheel notch three rows; the vertical range is the row
///    count, the horizontal the widest label's right edge;
///  - defaults: GETBKCOLOR = COLOR_WINDOW, GETTEXTCOLOR / GETLINECOLOR /
///    GETINSERTMARKCOLOR = CLR_NONE / CLR_DEFAULT / CLR_DEFAULT,
///    GETSCROLLTIME = -1, the font is the 9 point Segoe UI icon-title font,
///    WM_GETDLGCODE = DLGC_WANTARROWS | DLGC_WANTCHARS, TVM_SETBORDER
///    returns 3, TVM_SETAUTOSCROLLINFO 1, accessibility ids count from 1.

#include <vitreo/common.hpp>
#include "windowing/model/window_types.hpp"

#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace vitreo::winapi::inline user32 {

namespace tv {
// CommCtrl.h: TV_FIRST = 0x1100.
inline constexpr u32 TV_FIRST = 0x1100;
inline constexpr u32 TVM_INSERTITEMA = TV_FIRST + 0, TVM_DELETEITEM = TV_FIRST + 1, TVM_EXPAND = TV_FIRST + 2,
                     TVM_GETITEMRECT = TV_FIRST + 4, TVM_GETCOUNT = TV_FIRST + 5, TVM_GETINDENT = TV_FIRST + 6,
                     TVM_SETINDENT = TV_FIRST + 7, TVM_GETIMAGELIST = TV_FIRST + 8, TVM_SETIMAGELIST = TV_FIRST + 9,
                     TVM_GETNEXTITEM = TV_FIRST + 10, TVM_SELECTITEM = TV_FIRST + 11, TVM_GETITEMA = TV_FIRST + 12,
                     TVM_SETITEMA = TV_FIRST + 13, TVM_EDITLABELA = TV_FIRST + 14, TVM_GETEDITCONTROL = TV_FIRST + 15,
                     TVM_GETVISIBLECOUNT = TV_FIRST + 16, TVM_HITTEST = TV_FIRST + 17,
                     TVM_CREATEDRAGIMAGE = TV_FIRST + 18, TVM_SORTCHILDREN = TV_FIRST + 19,
                     TVM_ENSUREVISIBLE = TV_FIRST + 20, TVM_SORTCHILDRENCB = TV_FIRST + 21,
                     TVM_ENDEDITLABELNOW = TV_FIRST + 22, TVM_GETISEARCHSTRINGA = TV_FIRST + 23,
                     TVM_SETTOOLTIPS = TV_FIRST + 24, TVM_GETTOOLTIPS = TV_FIRST + 25,
                     TVM_SETINSERTMARK = TV_FIRST + 26, TVM_SETITEMHEIGHT = TV_FIRST + 27,
                     TVM_GETITEMHEIGHT = TV_FIRST + 28, TVM_SETBKCOLOR = TV_FIRST + 29,
                     TVM_SETTEXTCOLOR = TV_FIRST + 30, TVM_GETBKCOLOR = TV_FIRST + 31,
                     TVM_GETTEXTCOLOR = TV_FIRST + 32, TVM_SETSCROLLTIME = TV_FIRST + 33,
                     TVM_GETSCROLLTIME = TV_FIRST + 34, TVM_SETBORDER = TV_FIRST + 35,
                     TVM_SETINSERTMARKCOLOR = TV_FIRST + 37, TVM_GETINSERTMARKCOLOR = TV_FIRST + 38,
                     TVM_GETITEMSTATE = TV_FIRST + 39, TVM_SETLINECOLOR = TV_FIRST + 40,
                     TVM_GETLINECOLOR = TV_FIRST + 41, TVM_MAPACCIDTOHTREEITEM = TV_FIRST + 42,
                     TVM_MAPHTREEITEMTOACCID = TV_FIRST + 43, TVM_SETEXTENDEDSTYLE = TV_FIRST + 44,
                     TVM_GETEXTENDEDSTYLE = TV_FIRST + 45, TVM_INSERTITEMW = TV_FIRST + 50,
                     TVM_SETHOT = TV_FIRST + 58, TVM_SETAUTOSCROLLINFO = TV_FIRST + 59,
                     TVM_GETITEMW = TV_FIRST + 62, TVM_SETITEMW = TV_FIRST + 63,
                     TVM_GETISEARCHSTRINGW = TV_FIRST + 64, TVM_EDITLABELW = TV_FIRST + 65,
                     TVM_GETSELECTEDCOUNT = TV_FIRST + 70, TVM_SHOWINFOTIP = TV_FIRST + 71,
                     TVM_GETITEMPARTRECT = TV_FIRST + 72;
inline constexpr u32 CCM_SETUNICODEFORMAT = 0x2005, CCM_GETUNICODEFORMAT = 0x2006, CCM_SETVERSION = 0x2007,
                     CCM_GETVERSION = 0x2008;
// Window styles.
inline constexpr u32 TVS_HASBUTTONS = 0x1, TVS_HASLINES = 0x2, TVS_LINESATROOT = 0x4, TVS_EDITLABELS = 0x8,
                     TVS_DISABLEDRAGDROP = 0x10, TVS_SHOWSELALWAYS = 0x20, TVS_RTLREADING = 0x40,
                     TVS_NOTOOLTIPS = 0x80, TVS_CHECKBOXES = 0x100, TVS_TRACKSELECT = 0x200,
                     TVS_SINGLEEXPAND = 0x400, TVS_INFOTIP = 0x800, TVS_FULLROWSELECT = 0x1000,
                     TVS_NOSCROLL = 0x2000, TVS_NONEVENHEIGHT = 0x4000, TVS_NOHSCROLL = 0x8000;
inline constexpr u32 TVS_EX_NOSINGLECOLLAPSE = 0x1, TVS_EX_MULTISELECT = 0x2, TVS_EX_DOUBLEBUFFER = 0x4,
                     TVS_EX_NOINDENTSTATE = 0x8, TVS_EX_RICHTOOLTIP = 0x10, TVS_EX_AUTOHSCROLL = 0x20,
                     TVS_EX_FADEINOUTEXPANDOS = 0x40, TVS_EX_PARTIALCHECKBOXES = 0x80,
                     TVS_EX_EXCLUSIONCHECKBOXES = 0x100, TVS_EX_DIMMEDCHECKBOXES = 0x200,
                     TVS_EX_DRAWIMAGEASYNC = 0x400;
inline constexpr u32 TVS_EX_CHECKBOXES = TVS_EX_PARTIALCHECKBOXES | TVS_EX_EXCLUSIONCHECKBOXES |
                                         TVS_EX_DIMMEDCHECKBOXES;
// TVITEM / TVITEMEX.
inline constexpr u32 TVIF_TEXT = 0x1, TVIF_IMAGE = 0x2, TVIF_PARAM = 0x4, TVIF_STATE = 0x8, TVIF_HANDLE = 0x10,
                     TVIF_SELECTEDIMAGE = 0x20, TVIF_CHILDREN = 0x40, TVIF_INTEGRAL = 0x80, TVIF_STATEEX = 0x100,
                     TVIF_EXPANDEDIMAGE = 0x200, TVIF_DI_SETITEM = 0x1000;
inline constexpr u32 TVIS_SELECTED = 0x2, TVIS_CUT = 0x4, TVIS_DROPHILITED = 0x8, TVIS_BOLD = 0x10,
                     TVIS_EXPANDED = 0x20, TVIS_EXPANDEDONCE = 0x40, TVIS_EXPANDPARTIAL = 0x80,
                     TVIS_OVERLAYMASK = 0xF00, TVIS_STATEIMAGEMASK = 0xF000;
inline constexpr u32 TVIS_EX_FLAT = 0x1, TVIS_EX_DISABLED = 0x2;
inline constexpr i32 I_CHILDRENCALLBACK = -1, I_CHILDRENAUTO = -2, I_IMAGECALLBACK = -1, I_IMAGENONE = -2;
// TVM_GETNEXTITEM / TVM_SELECTITEM.
inline constexpr u32 TVGN_ROOT = 0x0, TVGN_NEXT = 0x1, TVGN_PREVIOUS = 0x2, TVGN_PARENT = 0x3, TVGN_CHILD = 0x4,
                     TVGN_FIRSTVISIBLE = 0x5, TVGN_NEXTVISIBLE = 0x6, TVGN_PREVIOUSVISIBLE = 0x7,
                     TVGN_DROPHILITE = 0x8, TVGN_CARET = 0x9, TVGN_LASTVISIBLE = 0xA, TVGN_NEXTSELECTED = 0xB;
inline constexpr u32 TVSI_NOSINGLEEXPAND = 0x8000;
inline constexpr u32 TVE_COLLAPSE = 0x1, TVE_EXPAND = 0x2, TVE_TOGGLE = 0x3, TVE_EXPANDPARTIAL = 0x4000,
                     TVE_COLLAPSERESET = 0x8000;
inline constexpr u32 TVC_UNKNOWN = 0x0, TVC_BYMOUSE = 0x1, TVC_BYKEYBOARD = 0x2;
/// The action a selection made by the control taking the focus reports
/// (treeview_probe: SetFocus on a control without a caret selects the
/// first item with action 0x1000; not named in CommCtrl.h).
inline constexpr u32 kFocusSelectAction = 0x1000;
inline constexpr u32 TVHT_NOWHERE = 0x1, TVHT_ONITEMICON = 0x2, TVHT_ONITEMLABEL = 0x4, TVHT_ONITEMINDENT = 0x8,
                     TVHT_ONITEMBUTTON = 0x10, TVHT_ONITEMRIGHT = 0x20, TVHT_ONITEMSTATEICON = 0x40,
                     TVHT_ABOVE = 0x100, TVHT_BELOW = 0x200, TVHT_TORIGHT = 0x400, TVHT_TOLEFT = 0x800;
inline constexpr u32 TVSIL_NORMAL = 0, TVSIL_STATE = 2;
inline constexpr u32 TVSBF_XBORDER = 0x1, TVSBF_YBORDER = 0x2;
inline constexpr u32 TVGIPR_BUTTON = 0x1;
inline constexpr u32 TVNRET_DEFAULT = 0, TVNRET_SKIPOLD = 1, TVNRET_SKIPNEW = 2;
inline constexpr u32 TVCDRF_NOIMAGES = 0x10000;
// Notification codes (TVN_FIRST = 0U-400U, NM_FIRST = 0).
inline constexpr i32 TVN_SELCHANGINGA = -401, TVN_SELCHANGEDA = -402, TVN_GETDISPINFOA = -403,
                     TVN_SETDISPINFOA = -404, TVN_ITEMEXPANDINGA = -405, TVN_ITEMEXPANDEDA = -406,
                     TVN_BEGINDRAGA = -407, TVN_BEGINRDRAGA = -408, TVN_DELETEITEMA = -409,
                     TVN_BEGINLABELEDITA = -410, TVN_ENDLABELEDITA = -411, TVN_KEYDOWN = -412,
                     TVN_GETINFOTIPA = -413, TVN_GETINFOTIPW = -414, TVN_SINGLEEXPAND = -415,
                     TVN_ITEMCHANGINGA = -416, TVN_ITEMCHANGINGW = -417, TVN_ITEMCHANGEDA = -418,
                     TVN_ITEMCHANGEDW = -419, TVN_ASYNCDRAW = -420, TVN_SELCHANGINGW = -450,
                     TVN_SELCHANGEDW = -451, TVN_GETDISPINFOW = -452, TVN_SETDISPINFOW = -453,
                     TVN_ITEMEXPANDINGW = -454, TVN_ITEMEXPANDEDW = -455, TVN_BEGINDRAGW = -456,
                     TVN_BEGINRDRAGW = -457, TVN_DELETEITEMW = -458, TVN_BEGINLABELEDITW = -459,
                     TVN_ENDLABELEDITW = -460;
/// The A code of a W notification whose A form is TVN_FIRST - n and W form
/// TVN_FIRST - n - 49 (SELCHANGING .. ENDLABELEDIT).
inline constexpr i32 tvn_ansi(i32 wide_code) { return wide_code + 49; }
inline constexpr i32 NM_CLICK = -2, NM_DBLCLK = -3, NM_RETURN = -4, NM_RCLICK = -5, NM_RDBLCLK = -6,
                     NM_SETFOCUS = -7, NM_KILLFOCUS = -8, NM_CUSTOMDRAW = -12, NM_SETCURSOR = -17,
                     NM_TVSTATEIMAGECHANGING = -24;
inline constexpr u32 CLR_NONE = 0xFFFFFFFFu, CLR_DEFAULT = 0xFF000000u;
/// Measured defaults (treeview_probe "defaults", "setindent 0").
inline constexpr i32 kDefaultIndent = 19, kZeroIndent = 17, kColumnMargin = 3, kLabelPad = 4,
                     kImageGap = 3, kLineScroll = 5, kWheelRows = 3;
inline constexpr i32 kCheckBoxSize = 13;
/// TVM_SETBORDER's return for a new control (treeview_probe "misc").
inline constexpr u32 kDefaultBorder = 3;
} // namespace tv

struct TreeItem {
    u64 handle = 0;
    u64 parent = 0;                         ///< 0: a root item
    std::vector<u64> children;
    /// nullopt = LPSTR_TEXTCALLBACK (TVN_GETDISPINFO supplies it).
    std::optional<std::u16string> text = std::u16string{};
    i32 image = 0, selected_image = 0, expanded_image = tv::I_IMAGENONE;
    i32 children_flag = tv::I_CHILDRENAUTO; ///< cChildren; I_CHILDRENAUTO: from the real children
    i32 integral = 1;
    u32 state = 0, state_ex = 0;
    u64 lparam = 0;
    u32 accid = 0;
};

struct TreeModel {
    std::unordered_map<u64, TreeItem> items;
    std::vector<u64> roots;
    u64 caret = 0, drop = 0, hot = 0, insert_mark = 0;
    bool insert_mark_after = false;
    i32 top = 0;                            ///< first visible row
    i32 hscroll = 0;                        ///< horizontal scroll, pixels
    i32 indent = tv::kDefaultIndent;
    i32 item_height = 0;                    ///< 0: from the font
    i32 font_height = 0;                    ///< tmHeight of the current font
    u32 bk_color = tv::CLR_NONE, text_color = tv::CLR_NONE;
    u32 line_color = tv::CLR_DEFAULT, insert_mark_color = tv::CLR_DEFAULT;
    i32 scroll_time = -1;
    u32 ex_style = 0;
    u64 image_lists[2]{};                   ///< TVSIL_NORMAL, TVSIL_STATE
    u64 own_state_list = 0;                 ///< check box list the control built
    bool checkbox_list_due = false;         ///< TVS_CHECKBOXES at creation: build at first paint
    bool unicode = true;
    u64 font = 0;                           ///< WM_SETFONT (else the window's, else own_font)
    u64 own_font = 0;
    u64 metrics_font = 0;                   ///< the font font_height was measured for
    bool initialized = false;               ///< WM_CREATE's work done (or done on first use)
    bool redraw = true;
    u64 tooltips = 0;
    u32 border = tv::kDefaultBorder;
    u32 next_accid = 1;
    u32 autoscroll_pps = 0, autoscroll_time = 0;
    // Input.
    u64 press_item = 0;
    u32 press_flags = 0;
    i32 down_x = 0, down_y = 0;
    bool pressing = false, press_right = false, dragging = false;
    bool tracking_leave = false;
    u64 tip_item = 0;
    std::u16string isearch;
    u64 isearch_time = 0;
    windowing::HWND edit = 0;
    u64 edit_item = 0;
    bool in_delete = false;

    [[nodiscard]] TreeItem* find(u64 h) {
        auto it = items.find(h);
        return it == items.end() ? nullptr : &it->second;
    }
    [[nodiscard]] const TreeItem* find(u64 h) const {
        auto it = items.find(h);
        return it == items.end() ? nullptr : &it->second;
    }
};

namespace tv {

/// The TVI_* pseudo-handles at the guest's pointer width.
struct Specials {
    u64 root, first, last, sort;
    explicit Specials(bool x64)
        : root(x64 ? 0xFFFFFFFFFFFF0000ull : 0xFFFF0000ull), first(x64 ? 0xFFFFFFFFFFFF0001ull : 0xFFFF0001ull),
          last(x64 ? 0xFFFFFFFFFFFF0002ull : 0xFFFF0002ull), sort(x64 ? 0xFFFFFFFFFFFF0003ull : 0xFFFF0003ull) {}
};

/// Item height for a font of @p tm_height (treeview_probe "fontheight"),
/// raised to the tallest image.
[[nodiscard]] i32 natural_item_height(i32 tm_height, bool noneven, i32 image_cy);
/// TVM_SETITEMHEIGHT's stored value: nullopt when @p cy is ignored.
[[nodiscard]] std::optional<i32> set_item_height_value(i32 cy, bool noneven);

/// Whether the item shows as having children (cChildren or real children).
/// I_CHILDRENCALLBACK counts as yes here; callers ask the parent first.
[[nodiscard]] bool has_children(const TreeItem& item);
[[nodiscard]] i32 level_of(const TreeModel& model, u64 h);
/// Every ancestor expanded.
[[nodiscard]] bool is_shown(const TreeModel& model, u64 h);
[[nodiscard]] const std::vector<u64>& siblings_of(const TreeModel& model, u64 h);

struct Row {
    u64 item;
    i32 level;
    i32 row;    ///< first row index
    i32 rows;   ///< integral height
};
/// The expanded traversal (every item whose ancestors are expanded).
[[nodiscard]] std::vector<Row> shown_rows(const TreeModel& model);
[[nodiscard]] i32 total_rows(const std::vector<Row>& rows);

[[nodiscard]] u64 next_visible(const TreeModel& model, u64 h);
[[nodiscard]] u64 prev_visible(const TreeModel& model, u64 h);
[[nodiscard]] u64 last_visible(const TreeModel& model);

/// Insert @p item under @p parent (0 = root) after @p after (a handle, or
/// the TVI_FIRST / TVI_LAST markers; an unknown handle means last).
void link(TreeModel& model, u64 handle, u64 parent, u64 after, bool first);
/// Remove @p h (not its children) from its parent's list.
void unlink(TreeModel& model, u64 h);

/// Column positions of one row (client x, before horizontal scrolling).
struct Columns {
    i32 indent_end = 0;           ///< [0, indent_end) = TVHT_ONITEMINDENT
    i32 button_left = 0, button_right = 0;   ///< empty without a button
    i32 state_left = 0, state_right = 0;
    i32 image_left = 0, image_right = 0;
    i32 text_left = 0, text_right = 0;       ///< label rect [left, right)
};
struct LayoutParams {
    u32 style = 0;
    u32 ex_style = 0;
    i32 indent = kDefaultIndent;
    i32 state_cx = 0;             ///< 0: no state image list
    i32 image_cx = 0;             ///< 0: no normal image list
    bool normal_list = false;
};
[[nodiscard]] Columns columns(const LayoutParams& p, i32 level, bool button, i32 text_width);

struct HitTest {
    u32 flags = 0;
    u64 item = 0;
};
/// TVM_HITTEST for client point (@p x, @p y); @p text_width gives an item's
/// label width.
template <class TextWidth>
[[nodiscard]] HitTest hit_test(const TreeModel& model, const std::vector<Row>& rows, const LayoutParams& p,
                               i32 item_height, i32 cw, i32 ch, i32 x, i32 y, TextWidth&& text_width);

/// The new state image index of a check box toggle (treeview_probe: a
/// checked item becomes 1, every other 2).
[[nodiscard]] constexpr u32 toggled_check(u32 state_index) { return state_index == 2 ? 1 : 2; }

} // namespace tv

// =============================================================================
// Template definition
// =============================================================================

template <class TextWidth>
tv::HitTest tv::hit_test(const TreeModel& model, const std::vector<Row>& rows, const LayoutParams& p,
                         i32 item_height, i32 cw, i32 ch, i32 x, i32 y, TextWidth&& text_width) {
    HitTest r;
    if (x < 0) r.flags |= TVHT_TOLEFT;
    else if (x > cw) r.flags |= TVHT_TORIGHT;
    if (y < 0) r.flags |= TVHT_ABOVE;
    else if (y > ch) r.flags |= TVHT_BELOW;
    if (r.flags != 0) return r;
    const i32 h = item_height > 0 ? item_height : 1;
    const i32 row = model.top + y / h;
    for (const auto& rw : rows) {
        if (row < rw.row || row >= rw.row + rw.rows) continue;
        const TreeItem* item = model.find(rw.item);
        if (!item) break;
        const bool button = (p.style & TVS_HASBUTTONS) && has_children(*item) &&
                            (rw.level > 0 || (p.style & TVS_LINESATROOT));
        const Columns c = columns(p, rw.level, button, text_width(rw.item));
        const i32 cx = x + model.hscroll;
        r.item = rw.item;
        if (cx >= c.text_left && cx <= c.text_right) r.flags = TVHT_ONITEMLABEL;
        else if (cx > c.text_right) r.flags = TVHT_ONITEMRIGHT;
        else if (c.image_right > c.image_left && cx >= c.image_left && cx < c.image_right) r.flags = TVHT_ONITEMICON;
        else if (c.state_right > c.state_left && cx >= c.state_left && cx < c.state_right) r.flags = TVHT_ONITEMSTATEICON;
        else if (c.button_right > c.button_left && cx >= c.button_left && cx < c.button_right) r.flags = TVHT_ONITEMBUTTON;
        else r.flags = TVHT_ONITEMINDENT;
        return r;
    }
    r.flags = TVHT_NOWHERE;
    return r;
}

} // namespace vitreo::winapi::user32
