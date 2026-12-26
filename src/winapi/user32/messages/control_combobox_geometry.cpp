// SPDX-License-Identifier: LGPL-2.1-only

/// @file control_combobox_geometry.cpp
/// @brief The ComboBox class procedure's geometry: the selection field's
///        window height, the dropped (list) height and the item heights.
///
/// Learn "Combo Box Styles" / CreateWindowEx: for CBS_DROPDOWN and
/// CBS_DROPDOWNLIST the height given at creation (and to SetWindowPos /
/// MoveWindow) is the height of the dropped-down combo box; the window itself
/// is only the selection field. Measured on Windows 11, x86 = x64
/// (tools/oracle_probe/combobox_height_probe{32,64}.expected):
///  - the field window is CB_GETITEMHEIGHT(-1) + 6 high; the field item is
///    the font's tmHeight + 2 and a list item its tmHeight (system font
///    16/18, MS Shell Dlg 8 13/15, Segoe UI 9 15/17), taken again on
///    WM_SETFONT except for an owner-drawn combo box;
///  - CB_GETDROPPEDCONTROLRECT is the field's screen rectangle extended to the
///    dropped height, which is the field window plus a list part that a
///    field-height change keeps (78 created, 75 after an 8 pt font);
///  - a size larger than the field window sets the dropped height and the
///    window stays the field's height; a smaller one changes neither;
///  - CBS_SIMPLE keeps the size it is given; its dropped rect follows the
///    same field + list bookkeeping (CB_SETITEMHEIGHT(-1) on a CBS_SIMPLE
///    box also re-lays its window out on Windows; not modelled);
///  - CB_SETITEMHEIGHT(-1, h) takes 0..255 and resizes the field window,
///    (index >= 0, h) 1..255 for every list item; otherwise CB_ERR; success
///    is 0. CB_GETITEMHEIGHT(-1) is the field's, any other index the list's.

#include "winapi/user32/messages/message_send_internal.hpp"
#include "winapi/user32/user32_internal.hpp"
#include "winapi/graphics/gdi32/gdi32.hpp"
#include "winapi/core/marshaler.hpp"
#include "core/memory/guest_memory.hpp"
#include "windowing/model/window_types.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <mutex>

namespace vitreo::winapi::inline user32 {

namespace {
// WinUser.h.
constexpr u32 kWmCreate = 0x0001, kWmSetFont = 0x0030, kWmNcDestroy = 0x0082;
constexpr u32 kCbGetDroppedControlRect = 0x0152, kCbSetItemHeight = 0x0153, kCbGetItemHeight = 0x0154;
constexpr u32 kCbsSimple = 0x0001, kCbsTypeMask = 0x0003, kCbsOwnerDrawFixed = 0x0010,
              kCbsOwnerDrawVariable = 0x0020;
constexpr u32 kSwpNoMove = 0x0002, kSwpNoZOrder = 0x0004, kSwpNoActivate = 0x0010;
constexpr i64 kCbErr = -1;
constexpr i32 kFieldFrame = 6;     // field window = field item + 6 (measured)
constexpr i32 kMaxItemHeight = 255;

[[nodiscard]] bool is_combobox(const windowing::WindowData& win) {
    const std::wstring_view name = win.control_class_name();
    constexpr std::wstring_view kCombo = L"combobox";
    if (name.size() != kCombo.size()) return false;
    for (usize i = 0; i < name.size(); ++i) {
        wchar_t c = name[i];
        if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c - L'A' + L'a');
        if (c != kCombo[i]) return false;
    }
    return true;
}
[[nodiscard]] bool has_field_window(u32 style) { return (style & kCbsTypeMask) != kCbsSimple; }
[[nodiscard]] bool owner_drawn(u32 style) { return (style & (kCbsOwnerDrawFixed | kCbsOwnerDrawVariable)) != 0; }
}  // namespace

bool MessageSendManager::dispatch_combobox_geometry(Marshaler& m, windowing::HWND hwnd, u32 msg,
                                                    u64 wParam, u64 lParam, bool force_native) {
    switch (msg) {
    case kWmCreate: case kWmSetFont: case kWmNcDestroy:
    case kCbGetDroppedControlRect: case kCbSetItemHeight: case kCbGetItemHeight:
        break;
    default:
        return false;
    }
    if (!force_native && wndproc_for(hwnd) != 0) return false;
    windowing::WindowData* win = window_data(hwnd);
    if (win == nullptr || !is_combobox(*win)) return false;
    if (msg == kWmNcDestroy) {
        std::lock_guard lock(m_control_state_mutex);
        m_combo_geometry.erase(hwnd);
        return false;
    }
    const u32 style = win->style;

    // The font's tmHeight (the DC's default font, the system font, without one).
    const auto tm_height = [this](u64 font) -> i32 {
        if (!m_gdi_manager) return 0;
        auto& gdi = *m_gdi_manager;
        const u32 dc = gdi.create_compatible_dc(0);
        if (!dc) return 0;
        const u32 old = font ? gdi.select_object(dc, static_cast<u32>(font)) : 0;
        u8 tm[60] = {};
        i32 height = 0;
        if (gdi.text_metrics_bytes(dc, true, tm)) std::memcpy(&height, tm, 4);
        if (old) (void)gdi.select_object(dc, old);
        (void)gdi.delete_dc(dc);
        return height;
    };
    // Item heights from the current font; on first use, the list part from
    // the window's (requested) height.
    const auto ensure = [&](bool font_changed) -> ComboGeometry {
        std::unique_lock lock(m_control_state_mutex);
        auto it = m_combo_geometry.find(hwnd);
        const bool fresh = it == m_combo_geometry.end();
        if (fresh || (font_changed && !owner_drawn(style))) {
            lock.unlock();
            const i32 tm = tm_height(win->hfont);
            // The list part is taken at creation, when the control has no
            // font yet (the system font's field): 78 requested -> 54.
            const i32 created_tm = fresh ? tm_height(0) : tm;
            lock.lock();
            ComboGeometry& g = m_combo_geometry[hwnd];
            if (fresh) {
                g.list_height = std::max(0, win->rect.height() - (created_tm + 2 + kFieldFrame));
                if (owner_drawn(style)) {
                    static bool logged = false;
                    if (!logged) {
                        logged = true;
                        std::fprintf(stderr, "[vitreo] UNIMPLEMENTED user32!ComboBox: WM_MEASUREITEM to the owner "
                                             "of an owner-drawn combo box (heights stay the font's)\n");
                    }
                }
            }
            g.field_item_height = tm + 2;
            g.list_item_height = tm;
            g.metrics_font = win->hfont;
            return g;
        }
        return it->second;
    };
    // The field window follows the field item height (a field-height change
    // keeps the list part, so the dropped height moves with it).
    const auto fit_field = [&](const ComboGeometry& g) {
        if (!has_field_window(style) || !m_window_pos_hook) return;
        const i32 want = g.field_item_height + kFieldFrame;
        if (win->rect.height() == want) return;
        m_window_pos_hook(hwnd, 0, 0, win->rect.width(), want,
                          kSwpNoMove | kSwpNoZOrder | kSwpNoActivate);
    };

    switch (msg) {
    case kWmCreate:
        fit_field(ensure(false));
        return false;  // the rest of WM_CREATE's processing still runs
    case kWmSetFont: {
        u64 result = 0;
        (void)control_set_font(hwnd, wParam, result);
        fit_field(ensure(true));
        m.set_return(0);
        return true;
    }
    case kCbGetItemHeight: {
        const ComboGeometry g = ensure(false);
        const i32 index = static_cast<i32>(wParam);
        m.set_return(static_cast<u64>(static_cast<i64>(index == -1 ? g.field_item_height : g.list_item_height)));
        return true;
    }
    case kCbSetItemHeight: {
        (void)ensure(false);
        const i32 index = static_cast<i32>(wParam);
        const i64 h = static_cast<i64>(static_cast<i32>(lParam));
        const i64 low = index == -1 ? 0 : 1;
        if (h < low || h > kMaxItemHeight) {
            m.set_return(static_cast<u64>(kCbErr));
            return true;
        }
        if (index == -1 && !has_field_window(style)) {
            static bool logged = false;
            if (!logged) {
                logged = true;
                std::fprintf(stderr, "[vitreo] UNIMPLEMENTED user32!ComboBox: CB_SETITEMHEIGHT(-1) on CBS_SIMPLE "
                                     "(Windows re-lays the window out; combobox_height_probe \"simple "
                                     "setitemheight30\")\n");
            }
        }
        ComboGeometry g;
        {
            std::lock_guard lock(m_control_state_mutex);
            ComboGeometry& s = m_combo_geometry[hwnd];
            if (index == -1) s.field_item_height = static_cast<i32>(h);
            else s.list_item_height = static_cast<i32>(h);
            g = s;
        }
        if (index == -1) fit_field(g);
        m.set_return(0);
        return true;
    }
    case kCbGetDroppedControlRect: {
        const ComboGeometry g = ensure(false);
        // Screen origin of the window: its parents' client origins added up.
        i32 sx = win->rect.left, sy = win->rect.top;
        for (const windowing::WindowData* w = win;
             (w->style & windowing::WS::CHILD) != 0 && w->parent != windowing::NULL_HWND &&
             w->parent != windowing::HWND_DESKTOP;) {
            const windowing::WindowData* p = window_data(w->parent);
            if (p == nullptr) break;
            sx += p->rect.left + p->client_offset.x;
            sy += p->rect.top + p->client_offset.y;
            w = p;
        }
        const i32 width = win->rect.width();
        const i32 height = g.field_item_height + kFieldFrame + g.list_height;
        if (lParam != 0) {
            const GuestAddr r = static_cast<GuestAddr>(lParam);
            (void)m.memory().write_u32(r + 0, static_cast<u32>(sx));
            (void)m.memory().write_u32(r + 4, static_cast<u32>(sy));
            (void)m.memory().write_u32(r + 8, static_cast<u32>(sx + width));
            (void)m.memory().write_u32(r + 12, static_cast<u32>(sy + height));
        }
        m.set_return(1);
        return true;
    }
    default:
        return false;
    }
}

void MessageSendManager::combobox_adjust_size(windowing::HWND hwnd, i32& height) const {
    // SetWindowPos / MoveWindow on a combo box with a selection field: a
    // height above the field window's sets the dropped height, any other
    // leaves it; the window keeps the field's height (measured "resized"
    // and "moved_small").
    const windowing::WindowData* win = m_hwnd_mgr.find(hwnd);
    if (win == nullptr || !is_combobox(*win)) return;
    std::lock_guard lock(m_control_state_mutex);
    const auto it = m_combo_geometry.find(hwnd);
    if (it == m_combo_geometry.end()) return;
    const i32 field = it->second.field_item_height + kFieldFrame;
    if (height > field) it->second.list_height = height - field;
    // CBS_SIMPLE keeps the size it is given ("simple resized" 200, "simple
    // moved_small" 10) while its dropped rectangle follows the same
    // field + list bookkeeping.
    if (has_field_window(win->style)) height = field;
}

}  // namespace vitreo::winapi::inline user32
