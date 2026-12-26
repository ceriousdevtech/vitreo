#pragma once
/// @file control_tab.hpp
/// @brief The SysTabControl32 class's state and geometry (comctl32 v6).
///
/// Contract: Learn "Tab Control Reference" (TCM_* messages, TCN_* / NM_*
/// notifications, TCITEM, TCHITTESTINFO, NMTCKEYDOWN, Tab Control Styles) and
/// "About Tab Controls" (owner-drawn tabs, default message processing). The
/// constants are CommCtrl.h's (SDK 10.0.22621). Everything Learn leaves open
/// was measured on Windows 11 by tools/oracle_probe/tab_control_probe
/// (tests/oracle_data/tab_control_probe{32,64}.expected; x86 and x64 differ
/// only in pointer-sized fields):
///  - a tab is max(minimum width, text + 2*padding.x [+ image + padding.x])
///    wide, or item_size.cx with TCS_FIXEDWIDTH (default cx 96);
///  - the default minimum width is 6 * tmAveCharWidth + 2 * padding.x, and the
///    row height is item_size.cy when set, else
///    tmHeight + 3 + 2 * max(0, padding.y - 2) (+3 for TCS_BUTTONS); both are
///    recomputed only by a "full" recalculation (a new WM_SETFONT font,
///    TCM_SETITEM with TCIF_TEXT, TCM_SETMINTABWIDTH, TCM_SETITEMSIZE for the
///    height) while inserting, deleting and resizing only re-measure widths
///    with the padding of the moment;
///  - default padding 6x3, default minimum -1 (reported as the computed one);
///  - tabs run edge to edge from (2, 2); TCS_BUTTONS from (2, 0) 3 apart;
///    several rows and the overflow arrows: see arrange();
///  - TCM_ADJUSTRECT(FALSE): left/right/bottom 4 in, top rows*height + 4,
///    and TCM_ADJUSTRECT(TRUE) its exact inverse;
///  - an owner-drawn tab's rcItem is the item rectangle inset (2, 0, 2, 2),
///    the selected one's is inflated (2, 2, 2, 2); unselected tabs are drawn
///    first, the selected one last.

#include <vitreo/common.hpp>
#include "windowing/model/window_types.hpp"

#include <algorithm>
#include <functional>
#include <string>
#include <vector>

namespace vitreo::winapi::inline user32 {

namespace tab {
// CommCtrl.h
inline constexpr u32 TCS_SCROLLOPPOSITE = 0x0001, TCS_BOTTOM = 0x0002, TCS_MULTISELECT = 0x0004,
                     TCS_FLATBUTTONS = 0x0008, TCS_FORCEICONLEFT = 0x0010, TCS_FORCELABELLEFT = 0x0020,
                     TCS_HOTTRACK = 0x0040, TCS_VERTICAL = 0x0080, TCS_BUTTONS = 0x0100,
                     TCS_MULTILINE = 0x0200, TCS_FIXEDWIDTH = 0x0400, TCS_RAGGEDRIGHT = 0x0800,
                     TCS_FOCUSONBUTTONDOWN = 0x1000, TCS_OWNERDRAWFIXED = 0x2000,
                     TCS_TOOLTIPS = 0x4000, TCS_FOCUSNEVER = 0x8000;
inline constexpr u32 TCS_RIGHT = TCS_BOTTOM, TCS_RIGHTJUSTIFY = 0;
inline constexpr u32 TCS_EX_FLATSEPARATORS = 0x1, TCS_EX_REGISTERDROP = 0x2;
inline constexpr u32 TCIF_TEXT = 0x1, TCIF_IMAGE = 0x2, TCIF_RTLREADING = 0x4, TCIF_PARAM = 0x8,
                     TCIF_STATE = 0x10;
inline constexpr u32 TCIS_BUTTONPRESSED = 0x1, TCIS_HIGHLIGHTED = 0x2;
inline constexpr u32 TCHT_NOWHERE = 0x1, TCHT_ONITEMICON = 0x2, TCHT_ONITEMLABEL = 0x4,
                     TCHT_ONITEM = 0x6;
inline constexpr u32 TCM_FIRST = 0x1300;
inline constexpr u32 TCM_GETIMAGELIST = TCM_FIRST + 2, TCM_SETIMAGELIST = TCM_FIRST + 3,
                     TCM_GETITEMCOUNT = TCM_FIRST + 4, TCM_GETITEMA = TCM_FIRST + 5,
                     TCM_SETITEMA = TCM_FIRST + 6, TCM_INSERTITEMA = TCM_FIRST + 7,
                     TCM_DELETEITEM = TCM_FIRST + 8, TCM_DELETEALLITEMS = TCM_FIRST + 9,
                     TCM_GETITEMRECT = TCM_FIRST + 10, TCM_GETCURSEL = TCM_FIRST + 11,
                     TCM_SETCURSEL = TCM_FIRST + 12, TCM_HITTEST = TCM_FIRST + 13,
                     TCM_SETITEMEXTRA = TCM_FIRST + 14, TCM_ADJUSTRECT = TCM_FIRST + 40,
                     TCM_SETITEMSIZE = TCM_FIRST + 41, TCM_REMOVEIMAGE = TCM_FIRST + 42,
                     TCM_SETPADDING = TCM_FIRST + 43, TCM_GETROWCOUNT = TCM_FIRST + 44,
                     TCM_GETTOOLTIPS = TCM_FIRST + 45, TCM_SETTOOLTIPS = TCM_FIRST + 46,
                     TCM_GETCURFOCUS = TCM_FIRST + 47, TCM_SETCURFOCUS = TCM_FIRST + 48,
                     TCM_SETMINTABWIDTH = TCM_FIRST + 49, TCM_DESELECTALL = TCM_FIRST + 50,
                     TCM_HIGHLIGHTITEM = TCM_FIRST + 51, TCM_SETEXTENDEDSTYLE = TCM_FIRST + 52,
                     TCM_GETEXTENDEDSTYLE = TCM_FIRST + 53, TCM_GETITEMW = TCM_FIRST + 60,
                     TCM_SETITEMW = TCM_FIRST + 61, TCM_INSERTITEMW = TCM_FIRST + 62;
inline constexpr u32 CCM_SETUNICODEFORMAT = 0x2005, CCM_GETUNICODEFORMAT = 0x2006;
inline constexpr i32 TCN_KEYDOWN = -550, TCN_SELCHANGE = -551, TCN_SELCHANGING = -552,
                     TCN_GETOBJECT = -553, TCN_FOCUSCHANGE = -554;
inline constexpr i32 NM_CLICK = -2, NM_DBLCLK = -3, NM_RCLICK = -5, NM_RDBLCLK = -6;
inline constexpr u32 ODT_TAB = 101, ODA_DRAWENTIRE = 1, ODS_SELECTED = 1;

inline constexpr i32 kDefaultPadX = 6, kDefaultPadY = 3, kDefaultFixedWidth = 96;
inline constexpr i32 kFirstLeft = 2, kTabsTop = 2, kButtonGap = 3;
/// The overflow arrows' width (tab_control_probe overflow: msctls_updown32
/// 364..400 in a 400-wide control).
inline constexpr i32 kUpDownWidth = 36;

struct Item {
    std::u16string text;
    i32 image = -1;
    u32 state = 0;           ///< TCIS_* other than the selection
    std::vector<u8> extra;   ///< the TCM_SETITEMEXTRA bytes (lParam by default)
    i32 width = 0;           ///< the measured length along the row
    windowing::Rect rect{};  ///< TCM_GETITEMRECT, set by arrange()
    i32 row = 0;             ///< the row (in item order) the tab is in
};

struct Model {
    std::vector<Item> items;
    i32 selected = -1;
    i32 focused = -1;
    i32 pad_x = kDefaultPadX, pad_y = kDefaultPadY;
    i32 item_cx = kDefaultFixedWidth, item_cy = 0;
    i32 min_tab_width = -1;      ///< -1 = the computed default
    i32 default_min = 0;         ///< cached at the last full recalculation
    i32 row_height = 0;          ///< cached tab height (without the TCS_BUTTONS +3)
    i32 image_cx = 0, image_cy = 0;  ///< the image list's image size, 0 without one
    u32 extra_bytes = 0;         ///< 0 = not yet set (pointer size)
    u64 image_list = 0, tooltips = 0, font = 0;
    u32 ex_style = 0;
    bool unicode = true;
    bool redraw = true;
    bool font_set = false;
    // Layout (arrange()).
    i32 rows = 0;                ///< TCM_GETROWCOUNT
    i32 client_w = 0, client_h = 0;
    i32 scroll_first = 0;        ///< first visible tab when the single row overflows
    i32 max_scroll = 0;          ///< the last scroll position that still shows the last tab
    bool arrows = false;         ///< the row overflows: scroll arrows are shown
    windowing::Rect arrow_rect{};
    // Input.
    i32 hot = -1;                ///< TCS_HOTTRACK tab under the pointer
    i32 pressed = -1;            ///< TCS_BUTTONS button held down
    bool pressed_inside = false;
    bool tracking_leave = false;
    i32 tip_item = -2;           ///< tab whose tooltip is shown (-2 none)
    bool show_focus = false;     ///< focus cues shown (keyboard used / UISF_HIDEFOCUS cleared)
};

struct FontMetrics {
    i32 height = 16;
    i32 ave_char_width = 7;
};

using TextWidth = std::function<i32(const std::u16string&)>;

inline bool is_vertical(u32 style) { return (style & TCS_VERTICAL) != 0; }
/// TCS_VERTICAL is valid only with TCS_MULTILINE (Learn); it is laid out in
/// columns either way.
inline bool is_multiline(u32 style) { return (style & (TCS_MULTILINE | TCS_VERTICAL)) != 0; }
/// TCS_BOTTOM, or TCS_RIGHT (the same bit) with TCS_VERTICAL.
inline bool is_far_side(u32 style) { return (style & TCS_BOTTOM) != 0; }

inline i32 min_width(const Model& m) { return m.min_tab_width < 0 ? m.default_min : m.min_tab_width; }

inline i32 measure_width(const Model& m, u32 style, const Item& it, const TextWidth& text_width) {
    if (style & TCS_FIXEDWIDTH) return std::max(m.item_cx, m.image_cx);
    i32 w = text_width(it.text) + 2 * m.pad_x;
    if (it.image >= 0 && m.image_cx > 0) w += m.image_cx + m.pad_x;
    return std::max(min_width(m), w);
}

/// Insert / delete / WM_SIZE: re-measure every tab with the padding of the
/// moment, keeping the cached minimum width and height.
inline void relayout(Model& m, u32 style, const TextWidth& text_width) {
    for (auto& it : m.items) it.width = measure_width(m, style, it, text_width);
}

inline i32 computed_height(const Model& m, const FontMetrics& fm) {
    if (m.item_cy > 0) return m.item_cy;
    return fm.height + 3 + 2 * std::max(0, m.pad_y - 2);
}

/// A new font, TCM_SETITEM text, TCM_SETMINTABWIDTH: minimum width and height
/// follow the font and padding of the moment, then every width.
inline void full_recalc(Model& m, u32 style, const FontMetrics& fm, const TextWidth& text_width) {
    m.default_min = 6 * fm.ave_char_width + 2 * m.pad_x;
    m.row_height = computed_height(m, fm);
    relayout(m, style, text_width);
}

/// A row's thickness (a tab's height, a vertical tab's width).
inline i32 tab_height(const Model& m, u32 style) {
    return m.row_height + ((style & TCS_BUTTONS) ? 3 : 0);
}

inline i32 count(const Model& m) { return static_cast<i32>(m.items.size()); }

/// The tab band's depth: the rows plus the 4 pixels of the display area's
/// frame (measured "adjust_false=4,23" for one 19-high row, "4,42" for two;
/// TCS_BUTTONS "4,26" for one 22-high row). PENDING MEASUREMENT: the 3-pixel
/// gap between TCS_BUTTONS rows.
inline i32 band_depth(const Model& m, u32 style) {
    const i32 rows = std::max(1, m.rows);
    return rows * tab_height(m, style) + ((style & TCS_BUTTONS) ? (rows - 1) * kButtonGap : 0) + 4;
}

/// Lay the tabs out in a @p cw x @p ch client area: TCM_GETITEMRECT for
/// every tab, the row count, and the overflow arrows of a single row.
///  - one row (measured): from x 2 at y 2 (TCS_BUTTONS y 0, 3 apart); a row
///    wider than the control shows the arrows at {cw - 36, 1, cw, 19} for a
///    19-high row and scrolls by whole tabs;
///  - several rows (multi120, measured): the tabs fill rows from the last
///    tab backwards, each row within 2 pixels of the control's edges; every
///    row of a multi-row control is stretched to end 2 pixels from the
///    right (each tab grows by its share of the slack, rounded, the last
///    taking the rest) unless TCS_RAGGEDRIGHT; the selected tab's row is
///    the one next to the display area, the others keep their cyclic order
///    from the outer edge.
/// PENDING MEASUREMENT (chosen, not measured): rows of more than two;
/// TCS_BOTTOM rows mirrored 2 pixels from the bottom edge and the arrows
/// mirrored with them; TCS_VERTICAL columns from (2, 2) with each tab's
/// measured width as its height (TCS_RIGHT mirrored at the right edge);
/// TCS_BUTTONS rows 3 apart and never reordered by the selection; no
/// stretching of a multi-line control that needs one row; TCS_SCROLLOPPOSITE
/// laid out like the default.
inline void arrange(Model& m, u32 style, i32 cw, i32 ch) {
    m.client_w = cw;
    m.client_h = ch;
    m.arrows = false;
    m.arrow_rect = {};
    m.max_scroll = 0;
    const i32 n = count(m);
    if (n == 0) { m.rows = 0; m.scroll_first = 0; return; }
    const bool vertical = is_vertical(style), far = is_far_side(style), buttons = (style & TCS_BUTTONS) != 0;
    const i32 h = tab_height(m, style);
    const i32 gap = buttons ? kButtonGap : 0;
    const i32 extent = vertical ? ch : cw;      // length available along a row
    const i32 depth_extent = vertical ? cw : ch;
    struct Run { i32 first, last; };
    std::vector<Run> runs;
    if (is_multiline(style)) {
        std::vector<Run> rev;
        for (i32 last = n - 1; last >= 0;) {
            i32 first = last, len = m.items[static_cast<usize>(last)].width;
            while (first > 0 && kFirstLeft + len + gap + m.items[static_cast<usize>(first - 1)].width <= extent - kFirstLeft) {
                --first;
                len += gap + m.items[static_cast<usize>(first)].width;
            }
            rev.push_back({first, last});
            last = first - 1;
        }
        runs.assign(rev.rbegin(), rev.rend());
        m.scroll_first = 0;
    } else {
        runs.push_back({0, n - 1});
    }
    const i32 nrows = static_cast<i32>(runs.size());
    m.rows = nrows;
    i32 sel_row = nrows - 1;
    if (!buttons && m.selected >= 0 && m.selected < n) {
        for (i32 r = 0; r < nrows; ++r)
            if (m.selected >= runs[static_cast<usize>(r)].first && m.selected <= runs[static_cast<usize>(r)].last) sel_row = r;
    }
    const i32 near_edge = buttons ? 0 : kTabsTop;
    const i32 pitch = h + gap;
    for (i32 r = 0; r < nrows; ++r) {
        const Run run = runs[static_cast<usize>(r)];
        const i32 d = (r - sel_row - 1 + 2 * nrows) % nrows;  // 0 = the outer edge
        const i32 cross = far ? depth_extent - near_edge - h - d * pitch : near_edge + d * pitch;
        // Lengths along the row, stretched for a multi-row control.
        std::vector<i32> len;
        i32 sum = 0;
        for (i32 i = run.first; i <= run.last; ++i) {
            len.push_back(m.items[static_cast<usize>(i)].width);
            sum += len.back();
        }
        const i32 natural = sum + gap * (run.last - run.first);
        const i32 slack = (extent - 2 * kFirstLeft) - natural;
        if (nrows > 1 && !(style & TCS_RAGGEDRIGHT) && slack > 0 && sum > 0) {
            i32 given = 0;
            for (usize k = 0; k + 1 < len.size(); ++k) {
                const i32 add = (2 * slack * len[k] + sum) / (2 * sum);
                len[k] += add;
                given += add;
            }
            len.back() += slack - given;
        }
        i32 along = kFirstLeft;
        if (nrows == 1 && !is_multiline(style)) {
            // Scrolled single row: tabs before scroll_first move off the left.
            for (i32 k = 0; k < m.scroll_first && k < n; ++k) along -= len[static_cast<usize>(k)] + gap;
        }
        for (i32 i = run.first; i <= run.last; ++i) {
            auto& it = m.items[static_cast<usize>(i)];
            const i32 w = len[static_cast<usize>(i - run.first)];
            it.row = r;
            it.rect = vertical ? windowing::Rect{cross, along, cross + h, along + w}
                               : windowing::Rect{along, cross, along + w, cross + h};
            along += w + gap;
        }
    }
    if (!is_multiline(style)) {
        // The natural right edge of the unscrolled row.
        i32 right = kFirstLeft - gap;
        for (const auto& it : m.items) right += it.width + gap;
        if (right > cw) {
            m.arrows = true;
            const i32 cross = m.items[0].rect.top;
            m.arrow_rect = far ? windowing::Rect{cw - kUpDownWidth, cross + 2, cw, cross + h + 1}
                               : windowing::Rect{cw - kUpDownWidth, cross - 1, cw, cross + h - 2};
            // The first position from which the last tab fits left of the arrows.
            i32 run_len = 0;
            m.max_scroll = n - 1;
            for (i32 first = n - 1; first >= 0; --first) {
                run_len += m.items[static_cast<usize>(first)].width + (first < n - 1 ? gap : 0);
                if (kFirstLeft + run_len > cw - kUpDownWidth) break;
                m.max_scroll = first;
            }
        }
    }
}

/// Scroll a single overflowing row by whole tabs so @p index is wholly left
/// of the arrows (measured: selecting the last of 12 overflowing tabs makes
/// the first visible tab the first one whose run to it still fits), then
/// lay out again.
inline void scroll_into_view(Model& m, u32 style, i32 index) {
    if (!m.arrows || index < 0 || index >= count(m)) return;
    const i32 gap = (style & TCS_BUTTONS) ? kButtonGap : 0;
    if (index < m.scroll_first) {
        m.scroll_first = index;
    } else {
        const i32 limit = m.client_w - kUpDownWidth;
        const auto right_of = [&](i32 first) {
            i32 x = kFirstLeft;
            for (i32 k = first; k <= index; ++k) x += m.items[static_cast<usize>(k)].width + (k > first ? gap : 0);
            return x;
        };
        while (m.scroll_first < index && right_of(m.scroll_first) > limit) ++m.scroll_first;
    }
    arrange(m, style, m.client_w, m.client_h);
}

/// Scroll the row one tab left (@p delta -1) or right (+1); false at the end.
inline bool scroll_by(Model& m, u32 style, i32 delta) {
    if (!m.arrows) return false;
    const i32 to = std::clamp(m.scroll_first + delta, 0, m.max_scroll);
    if (to == m.scroll_first) return false;
    m.scroll_first = to;
    arrange(m, style, m.client_w, m.client_h);
    return true;
}

/// TCM_GETITEMRECT: the tab's unselected rectangle in client coordinates.
inline windowing::Rect item_rect(const Model& m, u32 /*style*/, i32 i) {
    return m.items[static_cast<usize>(i)].rect;
}

/// TCM_ADJUSTRECT. @p larger: display rect -> window rect. The band side is
/// band_depth(), the other three 4 (measured for top tabs; the bottom,
/// left and right bands mirror it, PENDING MEASUREMENT).
inline windowing::Rect adjust_rect(const Model& m, u32 style, bool larger, windowing::Rect r) {
    const i32 band = band_depth(m, style);
    i32 l = 4, t = 4, rr = 4, b = 4;
    if (is_vertical(style)) (is_far_side(style) ? rr : l) = band;
    else (is_far_side(style) ? b : t) = band;
    if (larger) return {r.left - l, r.top - t, r.right + rr, r.bottom + b};
    return {r.left + l, r.top + t, r.right - rr, r.bottom - b};
}

/// The display area's frame: the client area less the tab band, 2 pixels
/// into the band (the tabs overlap it by their 2-pixel bottom edge).
inline windowing::Rect pane_rect(const Model& m, u32 style, i32 cw, i32 ch) {
    const i32 band = band_depth(m, style) - 2;
    if (is_vertical(style)) return is_far_side(style) ? windowing::Rect{0, 0, cw - band, ch} : windowing::Rect{band, 0, cw, ch};
    return is_far_side(style) ? windowing::Rect{0, 0, cw, ch - band} : windowing::Rect{0, band, cw, ch};
}

/// TCM_HITTEST: the tab under (x, y), or -1 with TCHT_NOWHERE. The arrows
/// cover the tabs under them. A hit is TCHT_ONITEM (measured "flags=06";
/// Windows 11 reports the whole tab, PENDING MEASUREMENT for a point on a
/// tab's image).
inline i32 hit_test(const Model& m, u32 style, i32 x, i32 y, u32* flags) {
    const auto inside = [&](const windowing::Rect& r) { return x >= r.left && x < r.right && y >= r.top && y < r.bottom; };
    if (!(m.arrows && inside(m.arrow_rect))) {
        for (i32 i = 0; i < count(m); ++i) {
            if (inside(item_rect(m, style, i))) {
                if (flags) *flags = TCHT_ONITEM;
                return i;
            }
        }
    }
    if (flags) *flags = TCHT_NOWHERE;
    return -1;
}

/// An owner-drawn tab's DRAWITEMSTRUCT rcItem: measured for top tabs (the
/// item rectangle inset (2, 0, 2, 2), the selected one inflated by 2); the
/// inset side follows the display area for bottom / vertical tabs
/// (PENDING MEASUREMENT).
inline windowing::Rect draw_rect(const Model& m, u32 style, i32 i) {
    auto r = item_rect(m, style, i);
    if (i == m.selected) return {r.left - 2, r.top - 2, r.right + 2, r.bottom + 2};
    if (style & TCS_BUTTONS) return {r.left + 2, r.top, r.right - 2, r.bottom - 2};
    if (is_vertical(style))
        return is_far_side(style) ? windowing::Rect{r.left + 2, r.top + 2, r.right, r.bottom - 2}
                                  : windowing::Rect{r.left, r.top + 2, r.right - 2, r.bottom - 2};
    return is_far_side(style) ? windowing::Rect{r.left + 2, r.top + 2, r.right - 2, r.bottom}
                              : windowing::Rect{r.left + 2, r.top, r.right - 2, r.bottom - 2};
}

/// Index bookkeeping for an insertion at @p at (selection and focus move up).
inline void note_inserted(Model& m, i32 at) {
    if (m.items.size() == 1) { m.selected = 0; m.focused = 0; return; }
    if (m.selected >= at) ++m.selected;
    if (m.focused >= at) ++m.focused;
    if (m.hot >= at) ++m.hot;
}

/// Index bookkeeping for a deletion at @p at (the deleted selection is lost).
inline void note_deleted(Model& m, i32 at) {
    if (m.selected == at) m.selected = -1;
    else if (m.selected > at) --m.selected;
    if (m.focused == at) m.focused = -1;
    else if (m.focused > at) --m.focused;
    if (m.hot == at) m.hot = -1;
    else if (m.hot > at) --m.hot;
    if (m.pressed == at) m.pressed = -1;
    else if (m.pressed > at) --m.pressed;
    if (m.scroll_first >= count(m)) m.scroll_first = std::max(0, count(m) - 1);
}

/// TCM_REMOVEIMAGE: a tab showing the image loses it, later indexes shift down.
inline void remove_image(Model& m, i32 image) {
    for (auto& it : m.items) {
        if (it.image == image) it.image = -1;
        else if (it.image > image) --it.image;
    }
}
} // namespace tab

} // namespace vitreo::winapi::user32
