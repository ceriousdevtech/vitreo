// SPDX-License-Identifier: LGPL-2.1-only

/// @file control_owner_draw_list.cpp
/// @brief The LISTBOX class procedure: item storage, single / multiple /
///        extended selection, the keyboard and mouse interface, notifications,
///        scrolling, and painting (owner-drawn lists through WM_DRAWITEM, the
///        others drawn here with the control's font).
///
/// Sources: Learn "List Boxes" (About, List Box Styles, the LB_* messages and
/// LBN_* notifications, "List Box Keyboard Interface"). Where Learn is silent
/// the rules are measured on Windows 11, x86 = x64
/// (tools/oracle_probe/listbox_selection_probe{32,64}.expected, interactive
/// desktop):
///  - single selection (and LBS_NOSEL, which measured the same): a click
///    selects the item under the pointer and always sends LBN_SELCHANGE, also
///    for the selected item; a keyboard move selects and notifies only when
///    the caret moves; Space does nothing;
///  - LBS_MULTIPLESEL: a click toggles the item; navigation keys move only
///    the caret and always notify; Space toggles the caret item;
///  - LBS_EXTENDEDSEL: a click selects only that item, Shift+click the range
///    from the anchor, Ctrl+click toggles one item; a navigation key selects
///    only the new caret item, with Shift the range from the anchor, and
///    always notifies; Space selects only the caret item (the Ctrl key state
///    set with SetKeyboardState changed nothing for the keyboard);
///  - Left/Right move like Up/Down; PageUp/PageDown move by the visible rows
///    minus one; the list scrolls to keep the caret visible;
///  - a typed character selects the next item (after the caret, wrapping)
///    whose text starts with it; no match does nothing;
///  - a double click sends LBN_DBLCLK only (the first click already selected);
///    a click below the last item does nothing;
///  - LB_SETCURSEL outside the items is LB_ERR and keeps the selection;
///    LB_SETSEL / LB_SELITEMRANGE(EX) / LB_SETCARETINDEX / LB_GETSELCOUNT /
///    LB_GETSELITEMS are LB_ERR on a single-selection list, LB_SETCURSEL on a
///    multiple-selection one; LB_GETCURSEL of a multiple-selection list is its
///    caret; LB_SETSEL(TRUE, i) moves caret and anchor to i;
///  - LB_RESETCONTENT puts the caret on 0 and keeps the anchor;
///  - WM_GETDLGCODE is DLGC_WANTARROWS | DLGC_WANTCHARS.

#include "winapi/user32/user32_internal.hpp"
#include "windowing/resources/resource_walker.hpp"

#include "winapi/user32/messages/message_send_internal.hpp"
#include "winapi/user32/ansi_text.hpp"
#include "winapi/user32/messages/ansi_char_message.hpp"
#include "winapi/user32/messages/user32_case.hpp"
#include "winapi/user32/painting/frame_drawing.hpp"
#include "winapi/user32/painting/painting.hpp"
#include "winapi/user32/painting/sys_colors.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/graphics/gdi32/gdi32.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "core/memory/guest_memory.hpp"
#include "windowing/model/diag_flags.hpp"
#include "ipc/ipc_gate.hpp"
#include "winapi/kernel32/memory/remote_memory.hpp"
#include "winapi/user32/messages/cross_process_send.hpp"
#include "ipc/hwnd_registry.hpp"
#include "ipc/process_registry.hpp"
#include <unistd.h>
#include <algorithm>
#include <cstring>
#include <pthread.h>
#include <cstdlib>
#include <optional>
#include <set>
#include <string>
#include <cstdio>
#include <unordered_map>
#include <vector>

namespace vitreo::winapi::inline user32 {

namespace {
// WinUser.h list box styles.
constexpr u32 kLbsNotify = 0x0001, kLbsSort = 0x0002, kLbsMultipleSel = 0x0008,
              kLbsOwnerDrawFixed = 0x0010, kLbsOwnerDrawVariable = 0x0020, kLbsHasStrings = 0x0040,
              kLbsWantKeyboardInput = 0x0400, kLbsExtendedSel = 0x0800;
constexpr u32 kLbsOwnerDrawMask = kLbsOwnerDrawFixed | kLbsOwnerDrawVariable;
constexpr u32 kWsDisabled = 0x08000000, kWsVScroll = 0x00200000;
// LBN_* codes.
constexpr u32 kLbnSelChange = 1, kLbnDblClk = 2, kLbnSetFocus = 4, kLbnKillFocus = 5;
// MK_* and virtual keys.
constexpr u64 kMkShift = 0x0004, kMkControl = 0x0008;
constexpr u32 kVkSpace = 0x20, kVkPrior = 0x21, kVkNext = 0x22, kVkEnd = 0x23, kVkHome = 0x24,
              kVkLeft = 0x25, kVkUp = 0x26, kVkRight = 0x27, kVkDown = 0x28, kVkShift = 0x10;
// System colours.
constexpr u32 kColorWindow = 5, kColorWindowText = 8, kColorHighlight = 13, kColorHighlightText = 14,
              kColorGrayText = 17;
constexpr i64 kLbErr = -1;

enum class SelMode { Single, Multiple, Extended };

[[nodiscard]] bool is_listbox_class(const windowing::WindowData& win) {
    const std::wstring_view name = win.control_class_name();
    constexpr std::wstring_view kList = L"listbox";
    if (name.size() != kList.size()) return false;
    for (usize i = 0; i < name.size(); ++i) {
        wchar_t c = name[i];
        if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c - L'A' + L'a');
        if (c != kList[i]) return false;
    }
    return true;
}
}  // namespace

// ---------------------------------------------------------------------------
// Painting
// ---------------------------------------------------------------------------

void MessageSendManager::paint_owner_draw_list(Marshaler& m, windowing::HWND hwnd, u64 supplied_dc) {
    auto* win = window_data(hwnd);
    if (!win || !m_gdi_manager || !win->owner_draw_list.redraw || win->owner_draw_list.painting) return;
    const auto items = win->owner_draw_list.items;
    const auto state = win->owner_draw_list;
    const auto parent = win->parent;
    const u32 id = win->ctrl_id;
    const i32 width = win->client_rect.width(), height = win->client_rect.height();
    if (width <= 0 || height <= 0) return;
    const bool owner_drawn = (win->style & kLbsOwnerDrawMask) != 0;
    const GuestAddr scratch = owner_drawn ? m.memory().find_free_gap(0x3f000000, 4096) : 0;
    if (owner_drawn && (!scratch || !m.memory().map_region(scratch, 4096, MemoryProtection::ReadWrite).is_ok())) {
        return;
    }
    const auto unmap = [&] { if (scratch) (void)m.memory().unmap_region(scratch, 4096); };
    const auto dc = supplied_dc ? supplied_dc : m_gdi_manager->get_dc(hwnd);
    if (!dc) { unmap(); return; }
    win->owner_draw_list.painting = true;
    // Every pixel of the list is the class procedure's (or the owner's), so
    // clicks on it are the list's own WM_LBUTTONDOWN, not a host view's.
    if (!win->owner_draw_list.input_claimed) {
        win->owner_draw_list.input_claimed = true;
        m_bridge.set_control_owns_input(hwnd);
    }
    const bool wide = m.cpu_is_64bit();
    // The control's WM_SETFONT font is selected into the paint DC before the
    // list (or its owner) draws.
    if (win->hfont != 0) (void)m_gdi_manager->select_object(dc, static_cast<Handle>(win->hfont));
    // A LISTBOX erases its client area with the brush the parent returns from
    // WM_CTLCOLORLISTBOX before any row is drawn (default: the window colour);
    // the text colour the parent sets on the DC is the item text colour.
    u32 back_color = sys_colors::get(kColorWindow);
    if (auto* mgr = m_gdi_manager) {
        (void)mgr->set_text_color(dc, sys_colors::get(kColorWindowText));
        const u64 brush = send_message(parent, 0x134, dc, hwnd); // WM_CTLCOLORLISTBOX
        if (!window_data(hwnd)) { unmap(); return; }
        u32 color = 0;
        if (brush != 0 && mgr->lookup_brush_color(static_cast<Handle>(brush), &color)) {
            // A system colour brush (COLOR_WINDOW + 1 from DefDlgProc) fills
            // with its colour when the brush path does not draw it.
            // A solid brush (the system COLOR_WINDOW brush DefDlgProc answers
            // with, or the parent's own) fills with its colour.
            (void)mgr->fill_rect_gdi(dc, 0, 0, width, height, color);
            back_color = color;
        } else {
            (void)mgr->fill_rect_gdi(dc, 0, 0, width, height, back_color);
        }
        VITREO_TRACE("[listbox] CTLCOLORLISTBOX brush=0x%llx color=0x%06x\n",
                     (unsigned long long)brush, color);
    }
    (void)back_color;
    const bool variable = (win->style & kLbsOwnerDrawVariable) != 0;
    const bool multi = (win->style & (kLbsMultipleSel | kLbsExtendedSel)) != 0;
    const auto row_height = [&](i32 index) {
        return variable && index < static_cast<i32>(state.heights.size())
            ? state.heights[static_cast<usize>(index)] : std::max(1, state.item_height);
    };
    const auto selected = [&](i32 index) {
        if (!multi) return index == state.selection;
        return index < static_cast<i32>(state.selected.size()) && state.selected[static_cast<usize>(index)] != 0;
    };
    // itemState (Learn DRAWITEMSTRUCT): ODS_SELECTED for a selected item,
    // ODS_FOCUS for the caret item while the list has the keyboard focus,
    // ODS_DISABLED for every item of a disabled list.
    constexpr u32 kOdsSelected = 0x1, kOdsDisabled = 0x4, kOdsFocus = 0x10;
    const bool focused = m_bridge.keyboard_focus_hwnd() == hwnd;
    const i32 caret = state.caret;
    const bool disabled = (win->style & kWsDisabled) != 0;
    const u32 item_text_color = m_gdi_manager->get_text_color(dc);
    i32 y = 0;
    for (i32 index = state.top; index < static_cast<i32>(items.size()); y += row_height(index), ++index) {
        if (y >= height) break;
        const i32 bottom = std::min(height, y + row_height(index));
        if (!owner_drawn) {
            // A list that draws its own strings: the selection in the
            // highlight colours, the rest in the DC's (parent-chosen) text
            // colour on the erased background, the caret's focus rectangle
            // while focused; a disabled list's text is gray.
            const bool sel = selected(index);
            if (sel) (void)m_gdi_manager->fill_rect_gdi(dc, 0, y, width, bottom, sys_colors::get(kColorHighlight));
            (void)m_gdi_manager->set_bk_mode(dc, 1);  // TRANSPARENT
            (void)m_gdi_manager->set_text_color(
                dc, disabled ? sys_colors::get(kColorGrayText)
                             : (sel ? sys_colors::get(kColorHighlightText) : item_text_color));
            const std::wstring& text = index < static_cast<i32>(state.strings.size())
                                           ? state.strings[static_cast<usize>(index)] : std::wstring{};
            (void)m_gdi_manager->text_out(dc, 2, y, wstring_to_utf8(text));
            if (focused && index == caret) {
                (void)user_draw::draw_focus_rect(*m_gdi_manager, dc, Rect{0, y, width, bottom});
            }
            continue;
        }
        (void)m.write_u32(scratch, 2); // ODT_LISTBOX
        (void)m.write_u32(scratch + 4, id);
        (void)m.write_u32(scratch + 8, index);
        (void)m.write_u32(scratch + 12, 1); // ODA_DRAWENTIRE
        (void)m.write_u32(scratch + 16, (selected(index) ? kOdsSelected : 0u) |
                                            (focused && index == caret ? kOdsFocus : 0u) |
                                            (disabled ? kOdsDisabled : 0u));
        const u32 rect = wide ? 40 : 28;
        if (wide) {
            (void)m.write_u64(scratch + 24, hwnd); (void)m.write_u64(scratch + 32, dc);
            (void)m.write_u64(scratch + 56, items[index]);
        } else {
            (void)m.write_u32(scratch + 20, hwnd); (void)m.write_u32(scratch + 24, dc);
            (void)m.write_u32(scratch + 44, items[index]);
        }
        (void)m.write_u32(scratch + rect, 0); (void)m.write_u32(scratch + rect + 4, y);
        (void)m.write_u32(scratch + rect + 8, width);
        (void)m.write_u32(scratch + rect + 12, bottom);
        VITREO_TRACE("[ownerdraw] DRAWITEM id=%u itemID=%d data=0x%llx y=%d h=%d\n",
                     id, index, (unsigned long long)items[index], y,
                     row_height(index));
        (void)send_message(parent, 0x2b, id, scratch); // WM_DRAWITEM
        if (!window_data(hwnd)) break;
    }
    // An empty focused list draws the focus rectangle on its first row.
    if (!owner_drawn && focused && items.empty()) {
        (void)user_draw::draw_focus_rect(*m_gdi_manager, dc, Rect{0, 0, width, std::min(height, state.item_height)});
    }
    if (auto* current = window_data(hwnd)) current->owner_draw_list.painting = false;
    if (!supplied_dc) (void)m_gdi_manager->release_dc(hwnd, dc);
    unmap();
}

// ---------------------------------------------------------------------------
// One message
// ---------------------------------------------------------------------------

/// One LISTBOX message being handled: the message arguments, the control's
/// state, the helpers several messages share, and one handler per message
/// (or group sharing a body). Handlers return true when the message is
/// finished early (the control went away mid-message).
struct MessageSendManager::OwnerDrawListCall {
    MessageSendManager& self;
    Marshaler& m;
    const windowing::HWND hwnd;
    const u32 msg;
    const u64 wParam;
    const u64 lParam;
    const bool ansi;
    windowing::WindowData* const win;
    const bool variable;
    const bool has_strings;
    windowing::WindowData::OwnerDrawList& state;
    const windowing::HWND owner;
    const u32 control_id;
    const i32 index;
    i64 result = 0;
    bool repaint = false;

    [[nodiscard]] SelMode mode() const {
        if (win->style & kLbsExtendedSel) return SelMode::Extended;
        if (win->style & kLbsMultipleSel) return SelMode::Multiple;
        return SelMode::Single;
    }
    [[nodiscard]] bool owner_drawn() const { return (win->style & kLbsOwnerDrawMask) != 0; }
    [[nodiscard]] i32 count() const { return static_cast<i32>(state.items.size()); }

    void notify_deleted(u32 item_index, u64 data) {
        // WM_DELETEITEM goes to the owner of an owner-drawn list or one that
        // keeps item data without strings (Learn WM_DELETEITEM).
        if (!owner_drawn()) return;
        const GuestAddr p = m.memory().find_free_gap(0x3f000000, 4096);
        if (!p || !m.memory().map_region(p, 4096, MemoryProtection::ReadWrite).is_ok()) return;
        (void)m.write_u32(p, 2); (void)m.write_u32(p + 4, control_id);
        (void)m.write_u32(p + 8, item_index);
        if (m.cpu_is_64bit()) { (void)m.write_u64(p + 16, hwnd); (void)m.write_u64(p + 24, data); }
        else { (void)m.write_u32(p + 12, hwnd); (void)m.write_u32(p + 16, data); }
        (void)self.send_message(owner, 0x2d, control_id, p); // WM_DELETEITEM
        (void)m.memory().unmap_region(p, 4096);
    }
    /// A list that draws its own strings has rows its font's tmHeight high
    /// (system font 16, measured "item_h=16"), retaken when the font changes.
    void ensure_metrics() {
        if (owner_drawn() || state.metrics_font == win->hfont || !self.m_gdi_manager) return;
        auto& gdi = *self.m_gdi_manager;
        const u32 dc = gdi.create_compatible_dc(0);
        if (!dc) return;
        const u32 old = win->hfont ? gdi.select_object(dc, static_cast<u32>(win->hfont)) : 0;
        u8 tm[60] = {};
        i32 h = 0;
        if (gdi.text_metrics_bytes(dc, true, tm)) std::memcpy(&h, tm, 4);
        if (old) (void)gdi.select_object(dc, old);
        (void)gdi.delete_dc(dc);
        if (h > 0) state.item_height = h;
        state.metrics_font = win->hfont;
    }
    i32 row_height(i32 i) const {
        return variable && i >= 0 && i < static_cast<i32>(state.heights.size())
            ? std::max(1, state.heights[static_cast<usize>(i)]) : std::max(1, state.item_height);
    }
    // Rows that fit from the current top; the list can never scroll past its
    // last full page.
    i32 visible_rows() const {
        if (!variable) return std::max(1, win->client_rect.height() / std::max(1, state.item_height));
        i32 used = 0, rows = 0;
        for (i32 i = state.top; i < count(); ++i) {
            used += row_height(i);
            if (used > win->client_rect.height()) break;
            ++rows;
        }
        return std::max(1, rows);
    }
    i32 max_top() const {
        if (!variable) return std::max(0, count() - visible_rows());
        i32 used = 0, top = count();
        while (top > 0 && used + row_height(top - 1) <= win->client_rect.height()) {
            used += row_height(--top);
        }
        return std::min(top, std::max(0, count() - 1));
    }
    /// y of @p i relative to the client top (rows above the top are negative).
    i32 row_y(i32 i) const {
        i32 y = 0;
        if (i >= state.top) { for (i32 k = state.top; k < i; ++k) y += row_height(k); }
        else { for (i32 k = i; k < state.top; ++k) y -= row_height(k); }
        return y;
    }
    /// Item under client point y, or -1.
    i32 item_at(i32 y) const {
        if (y < 0) return -1;
        i32 top_y = 0;
        for (i32 i = state.top; i < count(); ++i) {
            if (y < top_y + row_height(i)) return i;
            top_y += row_height(i);
        }
        return -1;
    }
    void ensure_visible(i32 i) {
        if (i < 0 || i >= count()) return;
        const i32 old = state.top;
        if (i < state.top) state.top = i;
        while (i >= state.top + visible_rows() && state.top < max_top()) ++state.top;
        if (state.top != old) repaint = true;
    }
    void notify_parent(u32 code) {
        if (!(win->style & kLbsNotify) || owner == windowing::NULL_HWND) return;
        (void)self.send_message(owner, 0x111, (static_cast<u64>(code) << 16) | (control_id & 0xFFFFu), hwnd);
    }
    // A LISTBOX owns its WS_VSCROLL bar: it publishes range/page/pos after
    // every change and scrolls itself on WM_VSCROLL / WM_MOUSEWHEEL.
    void publish_scrollbar() {
        if (!(win->style & kWsVScroll)) return;
        auto& bar = win->scroll_bars[1];
        bar.minimum = 0;
        bar.maximum = std::max(0, count() - 1);
        bar.page = static_cast<u32>(visible_rows());
        bar.position = state.top;
        bar.initialized = true;
        bar.visible = true;
        bar.enabled = count() > visible_rows();
        (void)self.m_bridge.update_window_scrollbar(hwnd, 1, bar, true);
    }

    // -- selection model ----------------------------------------------------
    void sync_selected_size() { state.selected.resize(state.items.size(), 0); }
    [[nodiscard]] bool is_selected(i32 i) const {
        if (i < 0 || i >= count()) return false;
        if (mode() == SelMode::Single) return i == state.selection;
        return i < static_cast<i32>(state.selected.size()) && state.selected[static_cast<usize>(i)] != 0;
    }
    void set_selected(i32 i, bool on) {
        if (i < 0 || i >= count()) return;
        sync_selected_size();
        state.selected[static_cast<usize>(i)] = on ? 1 : 0;
        repaint = true;
    }
    void clear_selection() {
        sync_selected_size();
        std::fill(state.selected.begin(), state.selected.end(), 0);
        repaint = true;
    }
    void select_range(i32 a, i32 b, bool on) {
        if (count() == 0) return;
        if (a > b) std::swap(a, b);
        a = std::clamp(a, 0, count() - 1);
        b = std::clamp(b, 0, count() - 1);
        for (i32 i = a; i <= b; ++i) set_selected(i, on);
    }
    void set_caret(i32 i) {
        if (state.caret != i) repaint = true;
        state.caret = i;
    }
    void select_single(i32 i) {
        if (state.selection != i) repaint = true;
        state.selection = i;
        set_caret(i);
        state.anchor = i;
    }
    /// The selection a keyboard move (or a type-ahead match) to @p target makes.
    void keyboard_move(i32 target, bool shift) {
        if (count() == 0) return;
        target = std::clamp(target, 0, count() - 1);
        switch (mode()) {
        case SelMode::Single:
            if (target == state.selection && target == state.caret) return;
            select_single(target);
            ensure_visible(target);
            notify_parent(kLbnSelChange);
            return;
        case SelMode::Multiple:
            set_caret(target);
            ensure_visible(target);
            notify_parent(kLbnSelChange);
            return;
        case SelMode::Extended:
            if (shift) {
                if (state.anchor < 0) state.anchor = state.caret;
                clear_selection();
                select_range(state.anchor, target, true);
            } else {
                clear_selection();
                set_selected(target, true);
                state.anchor = target;
            }
            set_caret(target);
            ensure_visible(target);
            notify_parent(kLbnSelChange);
            return;
        }
    }

    [[gnu::always_inline]] inline void on_vscroll();
    [[gnu::always_inline]] inline void on_mouse_wheel();
    [[gnu::always_inline]] inline bool on_add_string();
    [[gnu::always_inline]] inline void on_delete_string();
    [[gnu::always_inline]] inline void on_reset_content();
    [[gnu::always_inline]] inline void on_get_text();
    [[gnu::always_inline]] inline void on_find_string();
    [[gnu::always_inline]] inline void on_set_item_height();
    [[gnu::always_inline]] inline void on_get_item_rect();
    [[gnu::always_inline]] inline void on_item_from_point();
    [[gnu::always_inline]] inline bool on_lbutton_down();
    [[gnu::always_inline]] inline void on_mouse_move();
    [[gnu::always_inline]] inline void on_lbutton_up();
    [[gnu::always_inline]] inline bool on_keydown();
    [[gnu::always_inline]] inline bool on_char();
    [[gnu::always_inline]] inline void on_set_top_index();
    [[gnu::always_inline]] inline bool on_focus_change();
    [[gnu::always_inline]] inline i32 sorted_position(const std::wstring& text, u64 data);
};

inline void MessageSendManager::OwnerDrawListCall::on_vscroll() { // WM_VSCROLL from the host scroller (or the guest)
    const u32 code = static_cast<u32>(wParam & 0xffff);
    i32 track = static_cast<i32>((wParam >> 16) & 0xffff);
    (void)self.m_bridge.get_scrollbar_tracking(hwnd, 1, track);
    i32 top = state.top;
    switch (code) {
    case 0: top -= 1; break;                 // SB_LINEUP
    case 1: top += 1; break;                 // SB_LINEDOWN
    case 2: top -= visible_rows(); break;    // SB_PAGEUP
    case 3: top += visible_rows(); break;    // SB_PAGEDOWN
    case 4: case 5: top = track; break;      // SB_THUMBPOSITION / SB_THUMBTRACK
    case 6: top = 0; break;                  // SB_TOP
    case 7: top = max_top(); break;          // SB_BOTTOM
    default: break;                          // SB_ENDSCROLL
    }
    top = std::clamp(top, 0, max_top());
    repaint = top != state.top;
    state.top = top;
}

inline void MessageSendManager::OwnerDrawListCall::on_mouse_wheel() { // WM_MOUSEWHEEL: three rows per notch, like the system default
    const i32 delta = static_cast<i16>((wParam >> 16) & 0xffff);
    const i32 top = std::clamp(state.top - (delta / 120) * 3, 0, max_top());
    repaint = top != state.top;
    state.top = top;
}

inline i32 MessageSendManager::OwnerDrawListCall::sorted_position(const std::wstring& text, u64 data) {
    // LBS_SORT: strings compare case-insensitively (Learn LB_ADDSTRING:
    // "the string is inserted into the list and the list is sorted"); an
    // owner-drawn list without strings asks its owner with WM_COMPAREITEM.
    const auto fold = [](wchar_t c) {
        return c <= 0xFFFF ? static_cast<wchar_t>(user32_case::upper(static_cast<u16>(c))) : c;
    };
    if (has_strings) {
        for (i32 i = 0; i < count(); ++i) {
            const std::wstring& other = state.strings[static_cast<usize>(i)];
            const usize n = std::min(other.size(), text.size());
            i32 cmp = 0;
            for (usize k = 0; k < n && cmp == 0; ++k) {
                const wchar_t a = fold(text[k]), b = fold(other[k]);
                cmp = a < b ? -1 : (a > b ? 1 : 0);
            }
            if (cmp == 0) cmp = text.size() < other.size() ? -1 : (text.size() > other.size() ? 1 : 0);
            if (cmp < 0) return i;
        }
        return count();
    }
    // COMPAREITEMSTRUCT: CtlType, CtlID, hwndItem, itemID1, itemData1,
    // itemID2, itemData2, dwLocaleId; itemID1 -1 is the item being added.
    const GuestAddr p = m.memory().find_free_gap(0x3f000000, 4096);
    if (!p || !m.memory().map_region(p, 4096, MemoryProtection::ReadWrite).is_ok()) return count();
    const bool x64 = m.cpu_is_64bit();
    i32 at = count();
    for (i32 i = 0; i < count(); ++i) {
        (void)m.write_u32(p, 2); (void)m.write_u32(p + 4, control_id);
        if (x64) {
            (void)m.write_u64(p + 8, hwnd);
            (void)m.write_u32(p + 16, 0xFFFFFFFFu); (void)m.write_u64(p + 24, data);
            (void)m.write_u32(p + 32, static_cast<u32>(i)); (void)m.write_u64(p + 40, state.items[static_cast<usize>(i)]);
            (void)m.write_u32(p + 48, 0x0400);
        } else {
            (void)m.write_u32(p + 8, hwnd);
            (void)m.write_u32(p + 12, 0xFFFFFFFFu); (void)m.write_u32(p + 16, static_cast<u32>(data));
            (void)m.write_u32(p + 20, static_cast<u32>(i));
            (void)m.write_u32(p + 24, static_cast<u32>(state.items[static_cast<usize>(i)]));
            (void)m.write_u32(p + 28, 0x0400);
        }
        const i32 cmp = static_cast<i32>(self.send_message(owner, 0x39, control_id, p)); // WM_COMPAREITEM
        if (!self.window_data(hwnd)) break;
        if (cmp < 0) { at = i; break; }
    }
    (void)m.memory().unmap_region(p, 4096);
    return at;
}

inline bool MessageSendManager::OwnerDrawListCall::on_add_string() { // LB_ADDSTRING / LB_INSERTSTRING
    // With strings lParam points at the text (in the CALLER's encoding) and
    // the item data starts at 0; without LBS_HASSTRINGS (owner-drawn) lParam
    // IS the item data.
    std::wstring text;
    if (has_strings && lParam != 0) {
        auto str_res = ansi
            ? m.read_ansi_string(static_cast<GuestAddr>(lParam))
            : m.read_wide_string(static_cast<GuestAddr>(lParam));
        if (str_res.is_ok()) {
            text = ansi ? ansi_text::text_from_acp(str_res.value())
                        : ansi_text::text_from_utf8(str_res.value());
        }
    }
    const u64 data = has_strings ? 0ull : (m.cpu_is_64bit() ? lParam : static_cast<u32>(lParam));
    i32 at = 0;
    if (msg == 0x181) {  // LB_INSERTSTRING: never sorted; -1 appends
        at = index < 0 ? count() : index;
        if (at > count()) { result = kLbErr; return false; }
    } else {
        at = (win->style & kLbsSort) ? sorted_position(text, data) : count();
        if (!self.window_data(hwnd)) { m.set_return(static_cast<u64>(kLbErr)); return true; }
    }
    state.strings.resize(state.items.size());
    state.heights.resize(state.items.size(), state.item_height);
    sync_selected_size();
    const bool was_empty = state.items.empty();
    state.items.insert(state.items.begin() + at, data);
    state.strings.insert(state.strings.begin() + at, has_strings ? std::move(text) : std::wstring{});
    state.heights.insert(state.heights.begin() + at, state.item_height);
    state.selected.insert(state.selected.begin() + at, 0);
    // Measured on Windows (listbox_measure_order_probe): the item is in the
    // list BEFORE WM_MEASUREITEM, so the owner's handler sees it.
    if (owner_drawn() && (!state.measured || variable)) {
        const GuestAddr p = m.memory().find_free_gap(0x3f000000, 4096);
        if (!p || !m.memory().map_region(p, 4096, MemoryProtection::ReadWrite).is_ok()) {
            state.items.erase(state.items.begin() + at);
            state.strings.erase(state.strings.begin() + at);
            state.heights.erase(state.heights.begin() + at);
            state.selected.erase(state.selected.begin() + at);
            result = -2; return false;  // LB_ERRSPACE
        }
        // MEASUREITEMSTRUCT: CtlType, CtlID, itemID (the new item's index
        // for a variable list), itemWidth, itemHeight, itemData (lParam).
        (void)m.write_u32(p, 2); (void)m.write_u32(p + 4, win->ctrl_id);
        (void)m.write_u32(p + 8, variable ? static_cast<u32>(at) : 0u);
        (void)m.write_u32(p + 12, win->client_rect.width());
        (void)m.write_u32(p + 16, state.item_height);
        if (m.cpu_is_64bit()) (void)m.write_u64(p + 24, lParam);
        else (void)m.write_u32(p + 20, lParam);
        (void)self.send_message(win->parent, 0x2c, win->ctrl_id, p); // WM_MEASUREITEM
        if (!self.window_data(hwnd)) {
            (void)m.memory().unmap_region(p, 4096);
            m.set_return(static_cast<u64>(kLbErr));
            return true;
        }
        const i32 measured_height = std::max(1, static_cast<i32>(m.read_u32(p + 16).value_or(16)));
        if (!variable) {
            state.item_height = measured_height;
            std::fill(state.heights.begin(), state.heights.end(), measured_height);
        } else if (at < static_cast<i32>(state.heights.size())) {
            state.heights[at] = measured_height;
        }
        state.measured = true;
        (void)m.memory().unmap_region(p, 4096);
    }
    if (state.selection >= at) ++state.selection;
    if (!was_empty && state.caret >= at) ++state.caret;
    if (!was_empty && state.anchor >= at) ++state.anchor;
    VITREO_TRACE("[listbox] LB_ADD hwnd=0x%x at=%d n=%zu text=\"%.80s\"\n",
                 hwnd, at, state.items.size(),
                 has_strings ? wstring_to_utf8(state.strings[at]).c_str() : "<data>");
    result = at; repaint = true; return false;
}

inline void MessageSendManager::OwnerDrawListCall::on_delete_string() {
    if (index < 0 || index >= count()) { result = kLbErr; return; }
    const auto removed = state.items[index];
    sync_selected_size();
    state.items.erase(state.items.begin() + index);
    if (index < static_cast<i32>(state.heights.size())) state.heights.erase(state.heights.begin() + index);
    if (index < static_cast<i32>(state.strings.size())) state.strings.erase(state.strings.begin() + index);
    state.selected.erase(state.selected.begin() + index);
    if (state.selection == index) state.selection = -1;
    else if (state.selection > index) --state.selection;
    if (state.caret > index) --state.caret;
    state.caret = std::clamp(state.caret, 0, std::max(0, count() - 1));
    if (state.anchor > index) --state.anchor;
    else if (state.anchor == index) state.anchor = std::min(state.anchor, count() - 1);
    state.top = std::clamp(state.top, 0, max_top());
    result = count();
    notify_deleted(static_cast<u32>(index), removed);
    repaint = true;
}

inline void MessageSendManager::OwnerDrawListCall::on_reset_content() {
    // Measured "resetcontent": the caret goes to 0, the anchor stays.
    const auto removed = std::move(state.items);
    state.items.clear(); state.heights.clear(); state.strings.clear(); state.selected.clear();
    state.selection = -1; state.top = 0; state.caret = 0;
    for (u32 i = 0; i < removed.size() && self.window_data(hwnd); ++i) notify_deleted(i, removed[i]);
    repaint = true;
}

inline void MessageSendManager::OwnerDrawListCall::on_get_text() { // LB_GETTEXT: lParam is a caller buffer, result is the length
    if (index < 0 || index >= count() || lParam == 0) { result = kLbErr; return; }
    if (!has_strings) {
        // Without strings the item is its data (Learn LB_GETTEXT).
        if (m.cpu_is_64bit()) (void)m.write_u64(static_cast<GuestAddr>(lParam), state.items[index]);
        else (void)m.write_u32(static_cast<GuestAddr>(lParam), static_cast<u32>(state.items[index]));
        result = m.cpu_is_64bit() ? 8 : 4;
        return;
    }
    const std::string utf8 = wstring_to_utf8(state.strings[index]);
    if (ansi) {
        if (m.write_ansi_string(static_cast<GuestAddr>(lParam), utf8).is_err()) { result = kLbErr; return; }
        result = static_cast<i64>(ansi_text::to_ansi(state.strings[index]).size());
        return;
    }
    if (m.write_wide_string(static_cast<GuestAddr>(lParam), utf8).is_err()) { result = kLbErr; return; }
    result = static_cast<i64>(state.strings[index].size());
}

inline void MessageSendManager::OwnerDrawListCall::on_find_string() { // LB_FINDSTRING / LB_FINDSTRINGEXACT / LB_SELECTSTRING
    // Learn: the search starts after item wParam (-1: the first item),
    // wraps to the top and stops at wParam; strings compare case-
    // insensitively, FINDSTRING / SELECTSTRING as a prefix. Without
    // LBS_HASSTRINGS lParam is compared with each item's data.
    // LB_ERR when nothing matches; SELECTSTRING then keeps the selection.
    // Measured (listbox_find_probe): a start outside 0..count-1 searches
    // from the first item; an empty string matches nothing.
    result = kLbErr;
    if (count() == 0) return;
    const bool exact = msg == 0x1a2;
    std::wstring wanted;
    if (has_strings) {
        if (lParam == 0) return;
        auto str = ansi ? m.read_ansi_string(static_cast<GuestAddr>(lParam))
                        : m.read_wide_string(static_cast<GuestAddr>(lParam));
        if (str.is_err()) return;
        wanted = ansi ? ansi_text::text_from_acp(str.value())
                      : ansi_text::text_from_utf8(str.value());
        if (wanted.empty()) return;
    }
    const auto fold = [](wchar_t c) {
        return c <= 0xFFFF ? static_cast<wchar_t>(user32_case::upper(static_cast<u16>(c))) : c;
    };
    const auto matches = [&](i32 i) {
        if (!has_strings) {
            const u64 data = m.cpu_is_64bit() ? lParam : static_cast<u32>(lParam);
            return state.items[static_cast<usize>(i)] == data;
        }
        const std::wstring& text = state.strings[static_cast<usize>(i)];
        if (exact ? text.size() != wanted.size() : text.size() < wanted.size()) return false;
        for (usize k = 0; k < wanted.size(); ++k) {
            if (fold(text[k]) != fold(wanted[k])) return false;
        }
        return true;
    };
    const i32 start = index < 0 || index >= count() ? 0 : index + 1;
    for (i32 n = 0; n < count(); ++n) {
        const i32 i = (start + n) % count();
        if (matches(i)) { result = i; break; }
    }
    if (msg == 0x18c && result >= 0) {
        // LB_SELECTSTRING selects the item (a multiple-selection list makes
        // it the caret and selects it).
        const i32 hit = static_cast<i32>(result);
        if (mode() == SelMode::Single) select_single(hit);
        else { set_selected(hit, true); set_caret(hit); }
        ensure_visible(hit);
        repaint = true;
    }
}

inline void MessageSendManager::OwnerDrawListCall::on_set_item_height() { // LB_SETITEMHEIGHT: wParam is the item for a variable list
    const i32 h = static_cast<i32>(lParam & 0xffff);
    if (h > 255) { result = kLbErr; return; }  // Learn: height > 255 is LB_ERR
    if (variable) {
        if (index < 0 || index >= count()) { result = kLbErr; return; }
        state.heights.resize(state.items.size(), state.item_height);
        state.heights[static_cast<usize>(index)] = std::max(1, h);
    } else {
        ensure_metrics();
        state.item_height = std::max(1, h);
    }
    repaint = true;
}

inline void MessageSendManager::OwnerDrawListCall::on_get_item_rect() { // LB_GETITEMRECT
    if (index < 0 || index >= count() || lParam == 0) { result = kLbErr; return; }
    const i32 y = row_y(index);
    (void)m.write_u32(lParam, 0); (void)m.write_u32(lParam + 4, y);
    (void)m.write_u32(lParam + 8, win->client_rect.width());
    (void)m.write_u32(lParam + 12, y + row_height(index));
}

inline void MessageSendManager::OwnerDrawListCall::on_item_from_point() { // LB_ITEMFROMPOINT: LOWORD nearest item, HIWORD 1 when outside one
    const i32 x = static_cast<i16>(lParam & 0xffff);
    const i32 y = static_cast<i16>((lParam >> 16) & 0xffff);
    const i32 hit = item_at(y);
    const bool inside = hit >= 0 && x >= 0 && x < win->client_rect.width();
    i32 nearest = hit;
    if (nearest < 0) nearest = y < 0 ? state.top : std::max(0, count() - 1);
    result = static_cast<i64>((static_cast<u32>(inside ? 0 : 1) << 16) |
                              (static_cast<u32>(std::max(0, nearest)) & 0xffff));
}

inline bool MessageSendManager::OwnerDrawListCall::on_lbutton_down() { // WM_LBUTTONDOWN / WM_LBUTTONDBLCLK
    // A click gives the list the keyboard focus.
    if (self.m_focus_hook && (!self.m_focus_query || self.m_focus_query() != hwnd)) {
        self.m_focus_hook(hwnd);
        if (!self.window_data(hwnd)) { m.set_return(0); return true; }
    }
    const i32 hit = item_at(static_cast<i16>((lParam >> 16) & 0xffff));
    if (hit < 0) return false;  // below the last item: nothing (measured "click_empty")
    if (msg == 0x203) {         // the second click of a double click: LBN_DBLCLK only
        notify_parent(kLbnDblClk);
        return !self.window_data(hwnd);
    }
    switch (mode()) {
    case SelMode::Single:
        select_single(hit);
        break;
    case SelMode::Multiple:
        set_selected(hit, !is_selected(hit));
        set_caret(hit);
        state.anchor = hit;
        break;
    case SelMode::Extended:
        if ((wParam & kMkShift) != 0) {
            if (state.anchor < 0) state.anchor = state.caret;
            clear_selection();
            select_range(state.anchor, hit, true);
        } else if ((wParam & kMkControl) != 0) {
            set_selected(hit, !is_selected(hit));
            state.anchor = hit;
        } else {
            clear_selection();
            set_selected(hit, true);
            state.anchor = hit;
        }
        set_caret(hit);
        break;
    }
    ensure_visible(hit);
    state.tracking = true;
    if (self.m_capture_hook) self.m_capture_hook(hwnd);
    return false;
}

inline void MessageSendManager::OwnerDrawListCall::on_mouse_move() { // WM_MOUSEMOVE while the button is held
    if (!state.tracking || count() == 0) return;
    i32 y = static_cast<i16>((lParam >> 16) & 0xffff);
    i32 hit = item_at(std::max(0, y));
    if (hit < 0) hit = y < 0 ? state.top : count() - 1;
    if (hit == state.caret) return;
    switch (mode()) {
    case SelMode::Single:
        select_single(hit);
        break;
    case SelMode::Multiple:
        return;  // a multiple-selection list toggles on clicks only
    case SelMode::Extended:
        if (state.anchor < 0) state.anchor = state.caret;
        clear_selection();
        select_range(state.anchor, hit, true);
        set_caret(hit);
        break;
    }
    ensure_visible(hit);
}

inline void MessageSendManager::OwnerDrawListCall::on_lbutton_up() { // WM_LBUTTONUP: the mouse selection is reported
    if (!state.tracking) return;
    state.tracking = false;
    if (self.m_capture_hook) self.m_capture_hook(windowing::NULL_HWND);
    if (!self.window_data(hwnd)) return;
    if (repaint) { publish_scrollbar(); self.paint_owner_draw_list(m, hwnd); repaint = false; }
    notify_parent(kLbnSelChange);
}

inline bool MessageSendManager::OwnerDrawListCall::on_keydown() { // WM_KEYDOWN: the keyboard interface
    const u32 vk = static_cast<u32>(wParam);
    // LBS_WANTKEYBOARDINPUT: the owner sees the key first (WM_VKEYTOITEM):
    // -2 handled, -1 default action, >= 0 the item to act on.
    i32 forced = -1;
    if ((win->style & kLbsWantKeyboardInput) && owner != windowing::NULL_HWND) {
        const i64 r = static_cast<i64>(static_cast<i16>(self.send_message(
            owner, 0x2e, (static_cast<u64>(state.caret & 0xffff) << 16) | (vk & 0xffff), hwnd) & 0xffff));
        if (!self.window_data(hwnd)) { m.set_return(0); return true; }
        if (r == -2) return false;
        if (r >= 0) forced = static_cast<i32>(r);
    }
    if (count() == 0) return false;
    const bool shift = self.m_key_state && (self.m_key_state(kVkShift) & 0x8000) != 0;
    if (forced >= 0) { keyboard_move(forced, shift); return !self.window_data(hwnd); }
    const i32 page = std::max(1, visible_rows() - 1);
    i32 target = -1;
    switch (vk) {
    case kVkUp: case kVkLeft: target = state.caret - 1; break;
    case kVkDown: case kVkRight: target = state.caret + 1; break;
    case kVkHome: target = 0; break;
    case kVkEnd: target = count() - 1; break;
    case kVkPrior: target = state.caret - page; break;
    case kVkNext: target = state.caret + page; break;
    case kVkSpace:
        if (mode() == SelMode::Multiple) {
            set_selected(state.caret, !is_selected(state.caret));
            state.anchor = state.caret;
            notify_parent(kLbnSelChange);
        } else if (mode() == SelMode::Extended) {
            clear_selection();
            set_selected(state.caret, true);
            state.anchor = state.caret;
            notify_parent(kLbnSelChange);
        }
        return !self.window_data(hwnd);
    default:
        return false;
    }
    keyboard_move(target, shift);
    return !self.window_data(hwnd);
}

inline bool MessageSendManager::OwnerDrawListCall::on_char() { // WM_CHAR: type-ahead
    const u32 ch = static_cast<u32>(wParam & 0xffff);
    if (ch <= 0x20) return false;
    // LBS_WANTKEYBOARDINPUT on a list without strings: WM_CHARTOITEM.
    if (!has_strings) {
        if ((win->style & kLbsWantKeyboardInput) && owner != windowing::NULL_HWND) {
            const i64 r = static_cast<i64>(static_cast<i16>(self.send_message(
                owner, 0x2f, (static_cast<u64>(state.caret & 0xffff) << 16) | ch, hwnd) & 0xffff));
            if (!self.window_data(hwnd)) { m.set_return(0); return true; }
            if (r >= 0) keyboard_move(static_cast<i32>(r), false);
        }
        return !self.window_data(hwnd);
    }
    if (count() == 0) return false;
    const auto fold = [](u32 c) { return c <= 0xFFFF ? static_cast<u32>(user32_case::upper(static_cast<u16>(c))) : c; };
    const u32 want = fold(ansi ? static_cast<u32>(ansi_text::text_from_acp(std::string(1, static_cast<char>(ch)))[0])
                               : ch);
    for (i32 n = 1; n <= count(); ++n) {
        const i32 i = (state.caret + n) % count();
        const std::wstring& text = state.strings[static_cast<usize>(i)];
        if (!text.empty() && fold(static_cast<u32>(text[0])) == want) {
            keyboard_move(i, false);
            return !self.window_data(hwnd);
        }
    }
    return false;
}

inline void MessageSendManager::OwnerDrawListCall::on_set_top_index() { // LB_SETTOPINDEX
    // Windows scrolls until the item is at the top OR the maximum scroll
    // range is reached -- you cannot scroll past the last FULL page.
    if (index < 0 || index >= std::max(1, count())) { result = kLbErr; return; }
    state.top = std::clamp(index, 0, max_top());
    repaint = true;
}

inline bool MessageSendManager::OwnerDrawListCall::on_focus_change() { // WM_SETFOCUS / WM_KILLFOCUS: redraw the caret's focus state
    // LBN_SETFOCUS (4) / LBN_KILLFOCUS (5) go to the parent whatever the
    // style (Learn: only SELCHANGE / DBLCLK / SELCANCEL need LBS_NOTIFY).
    if (msg == 0x8 && state.tracking) {
        state.tracking = false;
        if (self.m_capture_hook) self.m_capture_hook(windowing::NULL_HWND);
    }
    if (owner != windowing::NULL_HWND) {
        const u32 code = msg == 0x7 ? kLbnSetFocus : kLbnKillFocus;
        (void)self.send_message(owner, 0x111, (static_cast<u64>(code) << 16) | (control_id & 0xFFFFu), hwnd);
        if (!self.window_data(hwnd)) { m.set_return(0); return true; }
    }
    repaint = true;
    return false;
}

bool MessageSendManager::dispatch_owner_draw_list(Marshaler& m, windowing::HWND hwnd,
        u32 msg, u64 wParam, u64 lParam, bool force_native, bool ansi) {
    auto* win = window_data(hwnd);
    if (!win || !is_listbox_class(*win) || (!force_native && wndproc_for(hwnd) != 0)) return false;
    const bool variable = (win->style & kLbsOwnerDrawVariable) != 0;
    // A list that draws its own items always keeps strings; an owner-drawn
    // one only with LBS_HASSTRINGS (Learn List Box Styles).
    const bool has_strings = (win->style & kLbsHasStrings) != 0 || (win->style & kLbsOwnerDrawMask) == 0;
    OwnerDrawListCall call{*this, m, hwnd, msg, wParam, lParam, ansi, win, variable, has_strings,
                           win->owner_draw_list, win->parent, win->ctrl_id,
                           static_cast<i32>(wParam)};
    auto& state = call.state;
    const i32 index = call.index;
    i64& result = call.result;
    bool& repaint = call.repaint;
    call.ensure_metrics();
    const bool single = call.mode() == SelMode::Single;
    switch (msg) {
    case 0x115: call.on_vscroll(); break;
    case 0x20a: call.on_mouse_wheel(); break;
    case 0x180: case 0x181: if (call.on_add_string()) return true; break;
    case 0x182: call.on_delete_string(); break;
    case 0x184: call.on_reset_content(); break;
    case 0x189: call.on_get_text(); break;
    case 0x18a: // LB_GETTEXTLEN
        if (index < 0 || index >= call.count()) result = kLbErr;
        else if (!has_strings) result = m.cpu_is_64bit() ? 8 : 4;
        else result = static_cast<i64>(ansi ? ansi_text::to_ansi(state.strings[index]).size()
                                            : state.strings[index].size());
        break;
    case 0x18b: result = call.count(); break;
    case 0x87: // WM_GETDLGCODE (measured "dlgcode=0x81")
        result = 0x0001 | 0x0080; // DLGC_WANTARROWS | DLGC_WANTCHARS
        break;
    case 0x18f: case 0x1a2: case 0x18c: call.on_find_string(); break;
    case 0x188: // LB_GETCURSEL: a multiple-selection list answers its caret
        result = single ? state.selection : state.caret;
        break;
    case 0x186: // LB_SETCURSEL
        if (!single || index < -1 || index >= call.count()) { result = kLbErr; break; }
        if (index == -1) { state.selection = -1; result = kLbErr; repaint = true; break; }
        state.selection = index; call.set_caret(index); call.ensure_visible(index);
        result = index; repaint = true;
        break;
    case 0x187: // LB_GETSEL
        result = index < 0 || index >= call.count() ? kLbErr : (call.is_selected(index) ? 1 : 0);
        break;
    case 0x185: { // LB_SETSEL(fSelect, index)
        const i32 item = static_cast<i32>(lParam);
        if (single || item < -1 || item >= call.count()) { result = kLbErr; break; }
        if (item == -1) {
            if (wParam) call.select_range(0, call.count() - 1, true); else call.clear_selection();
        } else {
            call.set_selected(item, wParam != 0);
            call.set_caret(item);
            state.anchor = item;
        }
        break;
    }
    case 0x19b: // LB_SELITEMRANGE(fSelect, MAKELPARAM(first, last))
        if (single) { result = kLbErr; break; }
        call.select_range(static_cast<i32>(lParam & 0xffff), static_cast<i32>((lParam >> 16) & 0xffff),
                          wParam != 0);
        break;
    case 0x183: { // LB_SELITEMRANGEEX(first, last): first > last deselects
        if (single) { result = kLbErr; break; }
        const i32 first = static_cast<i32>(wParam), last = static_cast<i32>(lParam);
        call.select_range(first, last, first <= last);
        break;
    }
    case 0x190: // LB_GETSELCOUNT
        if (single) { result = kLbErr; break; }
        call.sync_selected_size();
        result = std::count(state.selected.begin(), state.selected.end(), u8{1});
        break;
    case 0x191: { // LB_GETSELITEMS(cItems, lpItems)
        if (single) { result = kLbErr; break; }
        call.sync_selected_size();
        i32 n = 0;
        for (i32 i = 0; i < call.count() && n < static_cast<i32>(wParam); ++i) {
            if (!state.selected[static_cast<usize>(i)]) continue;
            if (lParam != 0) (void)m.write_u32(static_cast<GuestAddr>(lParam) + static_cast<u32>(n) * 4, i);
            ++n;
        }
        result = n;
        break;
    }
    case 0x19e: // LB_SETCARETINDEX(index, fScroll)
        if (single || index < 0 || index >= call.count()) { result = kLbErr; break; }
        call.set_caret(index); call.ensure_visible(index);
        break;
    case 0x19f: result = state.caret; break;  // LB_GETCARETINDEX
    case 0x19c: // LB_SETANCHORINDEX
        if (index < -1 || index >= call.count()) { result = kLbErr; break; }
        state.anchor = index;
        break;
    case 0x19d: result = state.anchor; break;  // LB_GETANCHORINDEX
    case 0x199: // LB_GETITEMDATA
        result = index >= 0 && index < call.count() ? static_cast<i64>(state.items[index]) : kLbErr; break;
    case 0x19a: // LB_SETITEMDATA
        if (index < 0 || index >= call.count()) { result = kLbErr; break; }
        state.items[index] = m.cpu_is_64bit() ? lParam : static_cast<u32>(lParam); repaint = true; break;
    case 0x1a0: call.on_set_item_height(); break;
    case 0x1a1: // LB_GETITEMHEIGHT
        if (variable) {
            result = index >= 0 && index < call.count() ? call.row_height(index) : kLbErr;
        } else {
            result = state.item_height;
        }
        break;
    case 0x198: call.on_get_item_rect(); break;
    case 0x1a9: call.on_item_from_point(); break;
    case 0x1b2: result = call.visible_rows(); break;  // LB_GETLISTBOXINFO: items per column
    case 0x201: case 0x203: if (call.on_lbutton_down()) return true; break;
    case 0x200: call.on_mouse_move(); break;
    case 0x202: call.on_lbutton_up(); break;
    case 0x100: if (call.on_keydown()) return true; break;
    case 0x102: if (call.on_char()) return true; break;
    case 0x18e: result = state.top; break;
    case 0x197: call.on_set_top_index(); break;
    case 0x1a8: result = std::max<u64>(wParam, state.items.size()); break; // LB_INITSTORAGE
    case 0xb: state.redraw = wParam != 0; repaint = state.redraw; break;
    case 0x30: // WM_SETFONT: store it, re-measure, redraw on request
        win->hfont = wParam;
        call.ensure_metrics();
        state.top = std::clamp(state.top, 0, call.max_top());
        repaint = (lParam & 0xffff) != 0;
        break;
    case 0x31: result = static_cast<i64>(win->hfont); break;  // WM_GETFONT
    case 0xf: { // WM_PAINT: the whole client, background included, in BeginPaint's DC
        if (m_paint_mgr) {
            PaintStruct ps{};
            const u64 dc = m_paint_mgr->begin_paint(static_cast<u64>(hwnd), ps);
            if (dc != 0) {
                call.publish_scrollbar();
                paint_owner_draw_list(m, hwnd, dc);
                if (window_data(hwnd)) (void)m_paint_mgr->end_paint(static_cast<u64>(hwnd), ps);
                break;
            }
        }
        repaint = true;
        break;
    }
    case 0x14: result = 1; break;  // WM_ERASEBKGND: WM_PAINT fills the background (WM_CTLCOLORLISTBOX)
    case 0x5: repaint = true; break;
    case 0x7: case 0x8: if (call.on_focus_change()) return true; break;
    case 0x317: case 0x318: paint_owner_draw_list(m, hwnd, wParam); break;
    case 0x18d: case 0x192: case 0x193: case 0x194: case 0x195: case 0x196: case 0x1a5: case 0x1a6:
    case 0x1a7: case 0x1b1: {
        // LB_DIR, LB_SETTABSTOPS, LB_GET/SETHORIZONTALEXTENT, LB_SETCOLUMNWIDTH,
        // LB_ADDFILE, LB_SET/GETLOCALE, LB_SETCOUNT, LB_MULTIPLEADDSTRING.
        static std::set<u32> logged;
        if (logged.insert(msg).second) {
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED user32!ListBox: message 0x%x (LB_ERR)\n", msg);
        }
        result = kLbErr;
        break;
    }
    default: return false;
    }
    if (repaint && window_data(hwnd)) {
        call.publish_scrollbar();
        paint_owner_draw_list(m, hwnd);
    }
    m.set_return(static_cast<u64>(result));
    return true;
}

} // namespace vitreo::winapi::user32
