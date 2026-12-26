// SPDX-License-Identifier: LGPL-2.1-only

/// @file control_statusbar.cpp
/// @brief The msctls_statusbar32 class procedure.
///
/// user32 owns the control's state (control_statusbar.hpp). Like comctl32's
/// status window, the class procedure paints its parts in GDI into
/// BeginPaint's DC (or WM_PAINT(hdc) / WM_PRINTCLIENT's), sends WM_DRAWITEM
/// to the parent for SBT_OWNERDRAW parts, and takes its own mouse input
/// (NM_CLICK / NM_DBLCLK / NM_RCLICK / NM_RDBLCLK). Because every message
/// reaches the HWND, a subclass or a superclass (ATL's
/// "ATL:msctls_statusbar32") sees it before this default processing.
/// The default look is a flat macOS window bottom bar per the native
/// presentation policy: the face colour, hairline part separators, no 3-D.

#include "winapi/user32/user32_internal.hpp"
#include "winapi/user32/messages/control_statusbar.hpp"
#include "winapi/user32/messages/message_send_internal.hpp"
#include "winapi/user32/ansi_text.hpp"
#include "winapi/user32/painting/painting.hpp"
#include "winapi/user32/painting/sys_colors.hpp"
#include "winapi/user32/windows/draw_item_layout.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/graphics/gdi32/gdi32.hpp"
#include "core/memory/guest_memory.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <mutex>
#include <string>
#include <vector>

namespace vitreo::winapi::inline user32 {

// =============================================================================
// Model
// =============================================================================

namespace sb {

i32 bar_height(i32 tm_height, i32 min_height) {
    const i32 natural = std::max(tm_height, kSmallIcon) + 2 * kVertBorder + 2;
    return std::max(natural, min_height + 2 * kVertBorder);
}

std::optional<windowing::Rect> part_rect(const StatusModel& model, u32 index, i32 cw, i32 ch) {
    const i32 top = kVertBorder, bottom = std::max(top, ch - kVertBorder);
    if (model.simple || index == SB_SIMPLEID) {
        if (!model.simple && index == SB_SIMPLEID) return std::nullopt;
        if (index != SB_SIMPLEID && index != 0) return std::nullopt;
        return windowing::Rect{kHorzBorder, top, std::max(kHorzBorder, cw - kHorzBorder), bottom};
    }
    if (index >= model.parts.size()) return std::nullopt;
    i32 left = kHorzBorder;
    for (u32 i = 0; i <= index; ++i) {
        const i32 edge = model.parts[i].right;
        const i32 right = edge < 0 ? cw - kHorzBorder : edge;
        if (i == index) return windowing::Rect{left, top, std::max(left, right), bottom};
        left = right + kGapBorder;
    }
    return std::nullopt;
}

i32 part_at(const StatusModel& model, i32 x, i32 cw, i32 ch) {
    if (model.simple) return static_cast<i32>(SB_SIMPLEID);
    for (u32 i = 0; i < model.parts.size(); ++i) {
        const auto rc = part_rect(model, i, cw, ch);
        if (rc && x >= rc->left && x < rc->right) return static_cast<i32>(i);
    }
    return -1;
}

windowing::Rect grip_rect(i32 cw, i32 ch) {
    return {std::max(0, cw - ch), 0, cw, ch};
}

TabSegments split_tabs(const std::u16string& text, bool parse_tabs) {
    TabSegments out;
    if (!parse_tabs) {
        out.left = text;
        return out;
    }
    std::u16string* seg[3] = {&out.left, &out.center, &out.right};
    usize which = 0;
    for (char16_t c : text) {
        if (c == u'\t' && which < 2) {
            ++which;
            continue;
        }
        seg[which]->push_back(c);
    }
    return out;
}

bool set_parts(StatusModel& model, const std::vector<i32>& edges) {
    if (edges.empty() || edges.size() > kMaxParts) return false;
    model.parts.resize(edges.size());
    for (usize i = 0; i < edges.size(); ++i) model.parts[i].right = edges[i];
    return true;
}

} // namespace sb

using namespace sb;

namespace {

constexpr u32 WM_CREATE_ = 0x0001, WM_SIZE_ = 0x0005, WM_SETTEXT_ = 0x000C, WM_GETTEXT_ = 0x000D,
              WM_GETTEXTLENGTH_ = 0x000E, WM_SETREDRAW_ = 0x000B, WM_PAINT_ = 0x000F,
              WM_ERASEBKGND_ = 0x0014, WM_DRAWITEM_ = 0x002B, WM_SETFONT_ = 0x0030, WM_GETFONT_ = 0x0031,
              WM_NOTIFY_ = 0x004E, WM_NCDESTROY_ = 0x0082, WM_NCHITTEST_ = 0x0084,
              WM_MOUSEMOVE_ = 0x0200, WM_LBUTTONDOWN_ = 0x0201, WM_LBUTTONUP_ = 0x0202,
              WM_LBUTTONDBLCLK_ = 0x0203, WM_RBUTTONDOWN_ = 0x0204, WM_RBUTTONUP_ = 0x0205,
              WM_RBUTTONDBLCLK_ = 0x0206, WM_MOUSELEAVE_ = 0x02A3, WM_PRINTCLIENT_ = 0x0318;
constexpr i32 DEFAULT_GUI_FONT_ID = 17;
constexpr u32 HTBOTTOMRIGHT = 17;
constexpr u32 DT_LEFT = 0, DT_CENTER = 1, DT_RIGHT = 2, DT_VCENTER = 4, DT_SINGLELINE = 0x20,
              DT_NOPREFIX = 0x800, DT_RTLREADING = 0x20000;
constexpr u32 TRANSPARENT_BK = 1;
constexpr u32 COLOR_BTNFACE = 15, COLOR_BTNTEXT = 18;
// The macOS window bottom bar's palette (light appearance).
constexpr u32 kSeparator = 0x00C8C8C8u, kHighlight = 0x00FFFFFFu, kShadow = 0x00A0A0A0u,
              kGrip = 0x00989898u;
constexpr i32 kTextInset = 4;

/// Per-thread guest scratch for NMMOUSE / NMHDR / DRAWITEMSTRUCT.
struct Scratch {
    GuestAddr base = 0;
    u32 used = 0;
    const void* memory = nullptr;
};
thread_local Scratch t_scratch;
constexpr u32 kScratchSize = 0x1000;
struct ScratchFrame {
    u32 saved;
    ScratchFrame() : saved(t_scratch.used) {}
    ~ScratchFrame() { t_scratch.used = saved; }
};
GuestAddr scratch_alloc(Marshaler& m, u32 bytes) {
    if (t_scratch.base == 0 || t_scratch.memory != &m.memory() ||
        !m.memory().is_mapped(t_scratch.base, kScratchSize)) {
        t_scratch.base = m.memory().map_first_fit(0x10600000, kScratchSize, MemoryProtection::ReadWrite);
        t_scratch.memory = &m.memory();
        t_scratch.used = 0;
        if (t_scratch.base == 0) return 0;
    }
    bytes = (bytes + 15) & ~15u;
    if (t_scratch.used + bytes > kScratchSize) return 0;
    const GuestAddr p = t_scratch.base + t_scratch.used;
    t_scratch.used += bytes;
    for (u32 i = 0; i < bytes; i += 4) (void)m.write_u32(p + i, 0);
    return p;
}

void write_ptr(Marshaler& m, GuestAddr at, u64 v) {
    if (m.cpu_is_64bit()) (void)m.write_u64(at, v);
    else (void)m.write_u32(at, static_cast<u32>(v));
}

std::u16string to_u16(const std::wstring& w) {
    std::u16string out;
    for (wchar_t c : w) {
        const u32 cp = static_cast<u32>(c);
        if (cp >= 0x10000) {
            out.push_back(static_cast<char16_t>(0xD800 + ((cp - 0x10000) >> 10)));
            out.push_back(static_cast<char16_t>(0xDC00 + ((cp - 0x10000) & 0x3FF)));
        } else {
            out.push_back(static_cast<char16_t>(cp));
        }
    }
    return out;
}
std::wstring to_wide(const std::u16string& s) {
    std::wstring out;
    for (usize i = 0; i < s.size(); ++i) {
        const u32 c = s[i];
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < s.size()) {
            out.push_back(static_cast<wchar_t>(0x10000 + ((c - 0xD800) << 10) + (s[i + 1] - 0xDC00)));
            ++i;
        } else {
            out.push_back(static_cast<wchar_t>(c));
        }
    }
    return out;
}

bool read_text(Marshaler& m, GuestAddr p, bool ansi, std::u16string& out) {
    if (p == 0) { out.clear(); return true; }
    auto r = ansi ? m.read_ansi_string(p) : m.read_wide_string(p);
    if (r.is_err()) return false;
    out = to_u16(ansi ? ansi_text::text_from_acp(r.value()) : ansi_text::text_from_utf8(r.value()));
    return true;
}

/// The text's length in the caller's units (ANSI bytes or UTF-16 units).
u32 text_length(const std::u16string& text, bool ansi) {
    const usize n = ansi ? ansi_text::to_ansi(to_wide(text)).size() : text.size();
    return static_cast<u32>(std::min<usize>(n, kMaxTextLength));
}

/// Copy @p text into a guest buffer: everything with a terminator when
/// @p cch < 0 (SB_GETTEXT has no size), else at most cch - 1 characters.
/// Returns the characters copied.
u32 write_text(Marshaler& m, GuestAddr buf, i32 cch, const std::u16string& text, bool ansi) {
    if (buf == 0 || cch == 0) return 0;
    const usize limit = cch < 0 ? kMaxTextLength : static_cast<usize>(cch - 1);
    if (ansi) {
        std::string bytes = ansi_text::to_ansi(to_wide(text));
        if (bytes.size() > limit) bytes.resize(limit);
        for (usize i = 0; i < bytes.size(); ++i) (void)m.write_u8(buf + i, static_cast<u8>(bytes[i]));
        (void)m.write_u8(buf + bytes.size(), 0);
        return static_cast<u32>(bytes.size());
    }
    const usize n = std::min(text.size(), limit);
    for (usize i = 0; i < n; ++i) (void)m.write_u16(buf + i * 2, static_cast<u16>(text[i]));
    (void)m.write_u16(buf + n * 2, 0);
    return static_cast<u32>(n);
}

windowing::Point lparam_point(u64 lParam) {
    return {static_cast<i16>(lParam & 0xFFFF), static_cast<i16>((lParam >> 16) & 0xFFFF)};
}

} // namespace

// =============================================================================
// State
// =============================================================================

bool MessageSendManager::is_statusbar_control(windowing::HWND hwnd) {
    auto* win = window_data(hwnd);
    if (!win) return false;
    auto name = win->control_class_name();
    for (auto& c : name) c = static_cast<wchar_t>(std::towlower(c));
    return name == L"msctls_statusbar32";
}

StatusModel& MessageSendManager::statusbar_model(windowing::HWND hwnd) {
    auto it = m_statusbars.find(hwnd);
    if (it != m_statusbars.end()) return it->second;
    StatusModel model;
    if (auto* win = window_data(hwnd)) {
        // The window text (CreateStatusWindow's lpszText) is part 0's
        // (comctl_bars_probe sbw text=Ready part0len=5 part0type=0000).
        model.parts[0].text = to_u16(win->title);
        model.unicode = win->unicode;
    }
    return m_statusbars.emplace(hwnd, std::move(model)).first->second;
}

i32 MessageSendManager::statusbar_font_height(u64 font) {
    if (!m_gdi_manager) return 0;
    const u32 dc = m_gdi_manager->create_compatible_dc(0);
    if (!dc) return 0;
    const u32 f = font ? static_cast<u32>(font) : m_gdi_manager->get_stock_object(DEFAULT_GUI_FONT_ID);
    const u32 old = f ? m_gdi_manager->select_object(dc, f) : 0;
    u8 tm[60] = {};
    i32 height = 0;
    if (m_gdi_manager->text_metrics_bytes(dc, true, tm)) std::memcpy(&height, tm, 4);
    if (old) (void)m_gdi_manager->select_object(dc, old);
    (void)m_gdi_manager->delete_dc(dc);
    return height;
}

void MessageSendManager::statusbar_invalidate(windowing::HWND hwnd) {
    bool redraw = true;
    {
        std::lock_guard lock(m_control_state_mutex);
        if (auto it = m_statusbars.find(hwnd); it != m_statusbars.end()) redraw = it->second.redraw;
    }
    if (redraw && m_paint_mgr) (void)m_paint_mgr->invalidate_rect(static_cast<u64>(hwnd), nullptr, true);
}

void MessageSendManager::statusbar_layout(windowing::HWND hwnd) {
    // "About Status Bars": the window sizes itself on WM_SIZE -- the
    // parent's client width, a height from the font, along the bottom
    // (CCS_TOP: the top). CCS_NORESIZE keeps the given size; with
    // CCS_NOPARENTALIGN only the height is reset; CCS_NOMOVEY moves and
    // sizes horizontally only (Learn "Common Control Styles").
    auto* win = window_data(hwnd);
    if (!win) return;
    const u32 style = win->style;
    if (style & CCS_NORESIZE) return;
    u64 font = 0;
    i32 min_height = 0;
    {
        std::lock_guard lock(m_control_state_mutex);
        auto& model = statusbar_model(hwnd);
        font = model.font;
        min_height = model.min_height;
    }
    const i32 height = bar_height(statusbar_font_height(font), min_height);
    auto* parent = window_data(win->parent);
    i32 x = win->rect.left, y = win->rect.top, w = win->rect.right - win->rect.left;
    if (style & CCS_NOPARENTALIGN) {
        // Position and width unchanged, the height reset.
    } else if (parent) {
        const i32 pw = parent->client_rect.right - parent->client_rect.left;
        const i32 ph = parent->client_rect.bottom - parent->client_rect.top;
        x = 0;
        w = pw;
        const u32 align = style & 0x3u;
        if (align == CCS_TOP) y = 0;
        else if (align != CCS_NOMOVEY) y = ph - height;  // CCS_BOTTOM and the default
    }
    const i32 cur_w = win->rect.right - win->rect.left, cur_h = win->rect.bottom - win->rect.top;
    if (x == win->rect.left && y == win->rect.top && w == cur_w && height == cur_h) return;
    constexpr u32 SWP_NOZORDER = 0x4, SWP_NOACTIVATE = 0x10;
    if (m_window_pos_hook) {
        m_window_pos_hook(hwnd, x, y, w, height, SWP_NOZORDER | SWP_NOACTIVATE);
    } else {
        win->rect = {x, y, x + w, y + height};
        win->client_rect = {0, 0, w, height};
        m_bridge.set_control_frame(hwnd, win->rect);
    }
    statusbar_invalidate(hwnd);
}

// =============================================================================
// Notifications
// =============================================================================

u64 MessageSendManager::statusbar_notify(Marshaler& m, windowing::HWND hwnd, i32 code, i32 part,
                                         windowing::Point pt, bool with_mouse) {
    auto* win = window_data(hwnd);
    if (!win) return 0;
    ScratchFrame frame;
    const bool x64 = m.cpu_is_64bit();
    // NMMOUSE {NMHDR; DWORD_PTR dwItemSpec; DWORD_PTR dwItemData; POINT pt;
    // LPARAM dwHitInfo}: 56 bytes on x64, 32 on x86.
    const GuestAddr nm = scratch_alloc(m, x64 ? 56 : 32);
    if (nm == 0) return 0;
    write_ptr(m, nm, hwnd);
    write_ptr(m, nm + (x64 ? 8 : 4), win->ctrl_id);
    (void)m.write_u32(nm + (x64 ? 16 : 8), static_cast<u32>(code));
    if (with_mouse) {
        const u32 b = x64 ? 24 : 12;
        write_ptr(m, nm + b, static_cast<u64>(static_cast<i64>(part)));
        const u32 pt_off = b + (x64 ? 16 : 8);
        (void)m.write_u32(nm + pt_off, static_cast<u32>(pt.x));
        (void)m.write_u32(nm + pt_off + 4, static_cast<u32>(pt.y));
    }
    return send_message(control_notify_target(hwnd), WM_NOTIFY_, win->ctrl_id, nm);
}

void MessageSendManager::statusbar_update_tip(windowing::HWND hwnd, windowing::Point pt) {
    // SBT_TOOLTIPS: a part's tip shows when the part is icon-only or its
    // text does not fit (Learn SB_SETTIPTEXT).
    auto* win = window_data(hwnd);
    if (!win || !(win->style & SBARS_TOOLTIPS)) return;
    const i32 cw = win->client_rect.right - win->client_rect.left;
    const i32 ch = win->client_rect.bottom - win->client_rect.top;
    std::u16string tip, text;
    u64 icon = 0, font = 0;
    i32 part = -1;
    std::optional<windowing::Rect> rc;
    bool already = false, track = false;
    {
        std::lock_guard lock(m_control_state_mutex);
        auto& model = statusbar_model(hwnd);
        part = part_at(model, pt.x, cw, ch);
        const StatusPart* p = nullptr;
        if (part == static_cast<i32>(SB_SIMPLEID)) p = &model.simple_part;
        else if (part >= 0) p = &model.parts[static_cast<usize>(part)];
        if (p && !(p->type & SBT_OWNERDRAW)) {
            tip = p->tip;
            text = p->text;
            icon = p->icon;
        }
        rc = part >= 0 ? part_rect(model, static_cast<u32>(part), cw, ch) : std::nullopt;
        font = model.font;
        already = model.tip_part == part;
        if (!model.tracking_leave) { model.tracking_leave = true; track = true; }
    }
    if (track && m_track_leave_hook) m_track_leave_hook(hwnd);
    bool show = false;
    if (!tip.empty() && rc) {
        if (text.empty() && icon) {
            show = true;
        } else if (m_gdi_manager) {
            const u32 dc = m_gdi_manager->create_compatible_dc(0);
            if (dc) {
                const u32 f = font ? static_cast<u32>(font)
                                   : m_gdi_manager->get_stock_object(DEFAULT_GUI_FONT_ID);
                const u32 old = f ? m_gdi_manager->select_object(dc, f) : 0;
                i32 w = 0, h = 0;
                std::u16string plain;
                for (char16_t c : text) if (c != u'\t') plain.push_back(c);
                (void)m_gdi_manager->text_extent(dc, plain, w, h);
                if (old) (void)m_gdi_manager->select_object(dc, old);
                (void)m_gdi_manager->delete_dc(dc);
                const i32 avail = rc->right - rc->left - 2 * kTextInset - (icon ? kSmallIcon + 2 : 0);
                show = w > avail;
            }
        }
    }
    if (show && already) return;
    {
        std::lock_guard lock(m_control_state_mutex);
        statusbar_model(hwnd).tip_part = show ? part : -2;
    }
    if (show) {
        const auto origin = client_origin_to_desktop(m_hwnd_mgr, hwnd);
        m_bridge.show_tooltip(hwnd, to_wide(tip), origin.x + pt.x, origin.y + ch + 2);
    } else {
        m_bridge.hide_tooltip(hwnd);
    }
}

void MessageSendManager::statusbar_hide_tip(windowing::HWND hwnd) {
    bool shown = false;
    {
        std::lock_guard lock(m_control_state_mutex);
        if (auto it = m_statusbars.find(hwnd); it != m_statusbars.end()) {
            shown = it->second.tip_part != -2;
            it->second.tip_part = -2;
            it->second.tracking_leave = false;
        }
    }
    if (shown) m_bridge.hide_tooltip(hwnd);
}

// =============================================================================
// Painting
// =============================================================================

void MessageSendManager::statusbar_paint(Marshaler& m, windowing::HWND hwnd, u64 hdc) {
    auto* win = window_data(hwnd);
    if (!win || !m_gdi_manager || hdc == 0) return;
    const windowing::HWND parent = win->parent;
    const u32 id = win->ctrl_id;
    const u32 style = win->style;
    const i32 cw = win->client_rect.right - win->client_rect.left;
    const i32 ch = win->client_rect.bottom - win->client_rect.top;
    struct Draw {
        u32 index;
        windowing::Rect rc;
        StatusPart part;
        bool last;
    };
    std::vector<Draw> draws;
    u64 font = 0;
    u32 bk = CLR_DEFAULT;
    {
        std::lock_guard lock(m_control_state_mutex);
        auto& model = statusbar_model(hwnd);
        font = model.font;
        bk = model.bk_color;
        if (model.simple) {
            if (auto rc = part_rect(model, SB_SIMPLEID, cw, ch)) draws.push_back({SB_SIMPLEID, *rc, model.simple_part, true});
        } else {
            for (u32 i = 0; i < model.parts.size(); ++i)
                if (auto rc = part_rect(model, i, cw, ch))
                    draws.push_back({i, *rc, model.parts[i], i + 1 == model.parts.size() || model.parts[i].right < 0});
        }
    }
    auto& gdi = *m_gdi_manager;
    const u32 dc = static_cast<u32>(hdc);
    const u32 f = font ? static_cast<u32>(font) : gdi.get_stock_object(DEFAULT_GUI_FONT_ID);
    const u32 old_font = f ? gdi.select_object(dc, f) : 0;
    const u32 old_color = gdi.set_text_color(dc, sys_colors::get(COLOR_BTNTEXT));
    const i32 old_mode = gdi.set_bk_mode(dc, static_cast<i32>(TRANSPARENT_BK));

    (void)gdi.fill_rect_gdi(dc, 0, 0, cw, ch, bk == CLR_DEFAULT ? sys_colors::get(COLOR_BTNFACE) : (bk & 0xFFFFFFu));
    if (!(style & CCS_NODIVIDER) && cw > 0) (void)gdi.fill_rect_gdi(dc, 0, 0, cw, 1, kSeparator);

    const bool x64 = m.cpu_is_64bit();
    const auto& layout = x64 ? detail::draw_item_layout64 : detail::draw_item_layout32;
    for (const auto& d : draws) {
        const auto& rc = d.rc;
        if (rc.right <= rc.left) continue;
        if (d.part.type & SBT_OWNERDRAW) {
            // "About Status Bars": itemID = the part, itemData = SB_SETTEXT's
            // lParam, rcItem the part's rectangle; CtlType, itemAction and
            // itemState are undefined.
            ScratchFrame frame;
            const GuestAddr dis = scratch_alloc(m, layout.size);
            if (dis == 0) break;
            (void)m.write_u32(dis + layout.CtlID, id);
            (void)m.write_u32(dis + layout.itemID, d.index);
            (void)m.write_u32(dis + layout.rcItem_left, static_cast<u32>(rc.left));
            (void)m.write_u32(dis + layout.rcItem_top, static_cast<u32>(rc.top));
            (void)m.write_u32(dis + layout.rcItem_right, static_cast<u32>(rc.right));
            (void)m.write_u32(dis + layout.rcItem_bottom, static_cast<u32>(rc.bottom));
            write_ptr(m, dis + layout.hwndItem, hwnd);
            write_ptr(m, dis + layout.hDC, hdc);
            write_ptr(m, dis + layout.itemData, d.part.owner_data);
            (void)send_message(parent, WM_DRAWITEM_, id, dis);
            if (!window_data(hwnd)) return;
            continue;
        }
        // Borders: the default type a separator at the part's right edge,
        // SBT_POPOUT a raised edge, SBT_NOBORDERS none.
        if (d.part.type & SBT_POPOUT) {
            (void)gdi.fill_rect_gdi(dc, rc.left, rc.top, rc.right, rc.top + 1, kHighlight);
            (void)gdi.fill_rect_gdi(dc, rc.left, rc.top, rc.left + 1, rc.bottom, kHighlight);
            (void)gdi.fill_rect_gdi(dc, rc.left, rc.bottom - 1, rc.right, rc.bottom, kShadow);
            (void)gdi.fill_rect_gdi(dc, rc.right - 1, rc.top, rc.right, rc.bottom, kShadow);
        } else if (!(d.part.type & SBT_NOBORDERS) && !d.last) {
            (void)gdi.fill_rect_gdi(dc, rc.right - 1, rc.top + 1, rc.right, rc.bottom - 1, kSeparator);
        }
        i32 left = rc.left + kTextInset;
        if (d.part.icon && m_icon_rgba_query) {
            u32 w = 0, h = 0;
            std::vector<u8> rgba;
            if (m_icon_rgba_query(d.part.icon, w, h, rgba) && w > 0 && h > 0 && rgba.size() >= w * h * 4u) {
                const u32 bmp = gdi.create_bitmap_from_rgba(static_cast<i32>(w), static_cast<i32>(h), rgba);
                const u32 mem = gdi.create_compatible_dc(dc);
                if (bmp && mem) {
                    const u32 old = gdi.select_object(mem, bmp);
                    const i32 size = std::min<i32>(kSmallIcon, rc.bottom - rc.top);
                    const i32 y = rc.top + (rc.bottom - rc.top - size) / 2;
                    (void)gdi.alpha_blend(dc, left, y, size, size, mem, 0, 0, static_cast<i32>(w),
                                          static_cast<i32>(h), 255, true);
                    left += size + 2;
                    if (old) (void)gdi.select_object(mem, old);
                }
                if (mem) (void)gdi.delete_dc(mem);
                if (bmp) (void)gdi.delete_object(bmp);
            }
        }
        const auto segs = split_tabs(d.part.text, !(d.part.type & SBT_NOTABPARSING));
        const u32 rtl = (d.part.type & SBT_RTLREADING) ? DT_RTLREADING : 0u;
        const i32 right = rc.right - kTextInset;
        const std::u16string* texts[3] = {&segs.left, &segs.center, &segs.right};
        const u32 aligns[3] = {DT_LEFT, DT_CENTER, DT_RIGHT};
        for (int k = 0; k < 3; ++k) {
            if (texts[k]->empty() || right <= left) continue;
            i32 l = left, t = rc.top, r = right, b = rc.bottom;
            (void)gdi.draw_text_ex(dc, *texts[k], l, t, r, b,
                                   aligns[k] | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | rtl, nullptr);
        }
    }
    if ((style & SBARS_SIZEGRIP) && ch > 0) {
        // The size grip: three diagonal ridges in the bottom-right corner.
        const auto g = grip_rect(cw, ch);
        for (i32 k = 0; k < 3; ++k) {
            const i32 off = 3 + k * 4;
            for (i32 i = 0; i < off; ++i) {
                const i32 x = g.right - 2 - i, y = g.bottom - 2 - (off - 1 - i);
                if (x >= g.left && y >= 0) (void)gdi.fill_rect_gdi(dc, x, y, x + 1, y + 1, kGrip);
            }
        }
    }
    (void)gdi.set_bk_mode(dc, old_mode);
    (void)gdi.set_text_color(dc, old_color);
    if (old_font) (void)gdi.select_object(dc, old_font);
}

// =============================================================================
// Class procedure
// =============================================================================

bool MessageSendManager::dispatch_statusbar_control(Marshaler& m, windowing::HWND hwnd, u32 msg, u64 wParam,
                                                    u64 lParam, bool ansi) {
    const bool sbm = (msg >= SB_SETTEXTA && msg <= SB_GETICON);
    switch (msg) {
    case WM_CREATE_: case WM_SIZE_: case WM_SETTEXT_: case WM_GETTEXT_: case WM_GETTEXTLENGTH_:
    case WM_SETREDRAW_: case WM_PAINT_: case WM_ERASEBKGND_: case WM_SETFONT_: case WM_GETFONT_:
    case WM_NCDESTROY_: case WM_NCHITTEST_: case WM_MOUSEMOVE_: case WM_LBUTTONDOWN_: case WM_LBUTTONUP_:
    case WM_LBUTTONDBLCLK_: case WM_RBUTTONDOWN_: case WM_RBUTTONUP_: case WM_RBUTTONDBLCLK_:
    case WM_MOUSELEAVE_: case WM_PRINTCLIENT_: case CCM_SETBKCOLOR: case CCM_SETUNICODEFORMAT:
    case CCM_GETUNICODEFORMAT: case CCM_SETVERSION: case CCM_GETVERSION:
        break;
    default:
        if (!sbm) return false;
    }
    if (!is_statusbar_control(hwnd)) return false;
    auto* win = window_data(hwnd);
    const i32 cw = win->client_rect.right - win->client_rect.left;
    const i32 ch = win->client_rect.bottom - win->client_rect.top;
    const GuestAddr p = static_cast<GuestAddr>(lParam);
    const auto done = [&](u64 v) { m.set_return(v); return true; };
    const bool wide_msg = msg == SB_SETTEXTW || msg == SB_GETTEXTW || msg == SB_GETTEXTLENGTHW ||
                          msg == SB_SETTIPTEXTW || msg == SB_GETTIPTEXTW;
    const bool a_msg = msg == SB_SETTEXTA || msg == SB_GETTEXTA || msg == SB_GETTEXTLENGTHA ||
                       msg == SB_SETTIPTEXTA || msg == SB_GETTIPTEXTA;
    const bool text_ansi = a_msg ? true : (wide_msg ? false : ansi);

    // ---- Messages that call back into the guest (no state lock held) ----
    switch (msg) {
    case WM_CREATE_:
    case WM_SIZE_:
        if (msg == WM_CREATE_) {
            std::lock_guard lock(m_control_state_mutex);
            (void)statusbar_model(hwnd);
        }
        statusbar_layout(hwnd);
        return done(0);
    case WM_NCDESTROY_:
        statusbar_hide_tip(hwnd);
        {
            std::lock_guard lock(m_control_state_mutex);
            m_statusbars.erase(hwnd);
        }
        return false;
    case WM_PAINT_:
        if (wParam != 0) {
            statusbar_paint(m, hwnd, wParam);
        } else if (m_paint_mgr) {
            PaintStruct ps{};
            const u64 dc = m_paint_mgr->begin_paint(static_cast<u64>(hwnd), ps);
            if (dc != 0) {
                statusbar_paint(m, hwnd, dc);
                (void)m_paint_mgr->end_paint(static_cast<u64>(hwnd), ps);
            }
        }
        return done(0);
    case WM_PRINTCLIENT_:
        statusbar_paint(m, hwnd, wParam);
        return done(0);
    case WM_ERASEBKGND_:
        // WM_PAINT fills the whole client area.
        return done(1);
    case WM_NCHITTEST_: {
        // "About Status Bars": the size grip answers HTBOTTOMRIGHT.
        if (!(win->style & SBARS_SIZEGRIP)) return false;
        const auto origin = client_origin_to_desktop(m_hwnd_mgr, hwnd);
        const auto pt = lparam_point(lParam);
        const auto g = grip_rect(cw, ch);
        const i32 x = pt.x - origin.x, y = pt.y - origin.y;
        if (x >= g.left && x < g.right && y >= g.top && y < g.bottom) return done(HTBOTTOMRIGHT);
        return false;
    }
    case WM_MOUSEMOVE_:
        statusbar_update_tip(hwnd, lparam_point(lParam));
        return done(0);
    case WM_MOUSELEAVE_:
        statusbar_hide_tip(hwnd);
        return done(0);
    case WM_LBUTTONDOWN_: case WM_RBUTTONDOWN_:
        statusbar_hide_tip(hwnd);
        return done(0);
    case WM_LBUTTONUP_: case WM_LBUTTONDBLCLK_: case WM_RBUTTONUP_: case WM_RBUTTONDBLCLK_: {
        const auto pt = lparam_point(lParam);
        i32 part = -1;
        {
            std::lock_guard lock(m_control_state_mutex);
            part = part_at(statusbar_model(hwnd), pt.x, cw, ch);
        }
        const i32 code = msg == WM_LBUTTONUP_ ? NM_CLICK : msg == WM_LBUTTONDBLCLK_ ? NM_DBLCLK
                       : msg == WM_RBUTTONUP_ ? NM_RCLICK : NM_RDBLCLK;
        const u64 r = statusbar_notify(m, hwnd, code, part, pt, true);
        // Learn NM_RCLICK: FALSE lets the default processing run
        // (DefWindowProc's WM_CONTEXTMENU).
        if (msg == WM_RBUTTONUP_ && r == 0) return false;
        return done(0);
    }
    case SB_SIMPLE: {
        bool changed = false;
        {
            std::lock_guard lock(m_control_state_mutex);
            auto& model = statusbar_model(hwnd);
            changed = model.simple != (wParam != 0);
            model.simple = wParam != 0;
        }
        statusbar_hide_tip(hwnd);
        if (changed) {
            // Learn: changing the mode redraws at once and notifies.
            statusbar_invalidate(hwnd);
            (void)statusbar_notify(m, hwnd, SBN_SIMPLEMODECHANGE, 0, {}, false);
        }
        return done(0);
    }
    case SB_SETMINHEIGHT: {
        // Takes effect at the next WM_SIZE (Learn SB_SETMINHEIGHT).
        std::lock_guard lock(m_control_state_mutex);
        statusbar_model(hwnd).min_height = std::max(0, static_cast<i32>(static_cast<u32>(wParam)));
        return done(0);
    }
    case WM_SETFONT_: {
        {
            std::lock_guard lock(m_control_state_mutex);
            statusbar_model(hwnd).font = wParam;
        }
        if (lParam != 0) statusbar_invalidate(hwnd);
        return done(0);
    }
    case SB_SETPARTS: {
        if (wParam == 0 || wParam > kMaxParts || p == 0) return done(0);
        std::vector<i32> edges;
        for (u32 i = 0; i < wParam; ++i) {
            auto edge = m.read_u32(p + i * 4);
            if (edge.is_err()) return done(0);
            edges.push_back(static_cast<i32>(edge.value()));
        }
        bool ok = false;
        {
            std::lock_guard lock(m_control_state_mutex);
            ok = set_parts(statusbar_model(hwnd), edges);
        }
        if (ok) statusbar_invalidate(hwnd);
        return done(ok ? 1u : 0u);
    }
    case SB_SETTEXTA: case SB_SETTEXTW: case WM_SETTEXT_: {
        const bool settext = msg == WM_SETTEXT_;
        // WM_SETTEXT: part 0, drawing type 0 ("About Status Bars").
        const u32 index = settext ? 0u : static_cast<u32>(wParam & 0xFF);
        const u32 type = settext ? 0u : static_cast<u32>(wParam & 0xFF00);
        std::u16string text;
        const bool owner = (type & SBT_OWNERDRAW) != 0;
        if (!owner && !read_text(m, p, text_ansi, text)) return done(0);
        bool ok = false, changed = false;
        {
            std::lock_guard lock(m_control_state_mutex);
            auto& model = statusbar_model(hwnd);
            StatusPart* part = nullptr;
            if (index == SB_SIMPLEID) {
                // SBT_OWNERDRAW is not supported in simple mode.
                if (!owner) part = &model.simple_part;
            } else if (index < model.parts.size()) {
                part = &model.parts[index];
            }
            if (part) {
                changed = part->type != type || (owner ? part->owner_data != lParam : part->text != text);
                part->type = type;
                if (owner) {
                    part->owner_data = static_cast<u64>(static_cast<u32>(lParam));
                    part->text.clear();
                } else {
                    part->text = std::move(text);
                    part->owner_data = 0;
                }
                ok = true;
                if (index == 0 && !owner) win->title = to_wide(part->text);
            }
        }
        if (changed) statusbar_invalidate(hwnd);
        return done(ok ? 1u : 0u);
    }
    case SB_SETICON: {
        const i32 index = static_cast<i32>(static_cast<u32>(wParam));
        bool ok = false;
        {
            std::lock_guard lock(m_control_state_mutex);
            auto& model = statusbar_model(hwnd);
            StatusPart* part = index == -1 ? &model.simple_part
                             : (index >= 0 && static_cast<usize>(index) < model.parts.size())
                                 ? &model.parts[static_cast<usize>(index)] : nullptr;
            if (part) {
                part->icon = lParam;
                ok = true;
            }
        }
        if (ok) statusbar_invalidate(hwnd);
        return done(ok ? 1u : 0u);
    }
    case CCM_SETBKCOLOR: {
        u32 old = CLR_DEFAULT;
        {
            std::lock_guard lock(m_control_state_mutex);
            auto& model = statusbar_model(hwnd);
            old = model.bk_color;
            model.bk_color = static_cast<u32>(lParam);
        }
        statusbar_invalidate(hwnd);
        return done(old);
    }
    default:
        break;
    }

    // ---- State queries ----
    std::lock_guard lock(m_control_state_mutex);
    auto& model = statusbar_model(hwnd);
    const auto part_for = [&](u32 index) -> const StatusPart* {
        if (index == SB_SIMPLEID) return &model.simple_part;
        return index < model.parts.size() ? &model.parts[index] : nullptr;
    };
    switch (msg) {
    case WM_SETREDRAW_:
        model.redraw = wParam != 0;
        return done(0);
    case WM_GETFONT_:
        return done(model.font);
    case WM_GETTEXTLENGTH_:
        return done(text_length(model.parts[0].text, ansi));
    case WM_GETTEXT_: {
        if (wParam == 0 || p == 0) return done(0);
        return done(write_text(m, p, static_cast<i32>(std::min<u64>(wParam, 0x7FFFFFFF)), model.parts[0].text, ansi));
    }
    case SB_GETTEXTA: case SB_GETTEXTW: case SB_GETTEXTLENGTHA: case SB_GETTEXTLENGTHW: {
        const StatusPart* part = part_for(static_cast<u32>(wParam & 0xFFFF));
        if (!part) return done(0);
        const bool length_only = msg == SB_GETTEXTLENGTHA || msg == SB_GETTEXTLENGTHW;
        if (part->type & SBT_OWNERDRAW) {
            // SB_GETTEXT returns the part's 32-bit value; SB_GETTEXTLENGTH
            // reports the SBT_OWNERDRAW type with no text.
            if (length_only) return done(static_cast<u64>(part->type) << 16);
            return done(part->owner_data & 0xFFFFFFFFu);
        }
        const u32 len = text_length(part->text, text_ansi);
        if (!length_only && p != 0) (void)write_text(m, p, -1, part->text, text_ansi);
        return done((static_cast<u64>(part->type & 0xFFFF) << 16) | len);
    }
    case SB_GETTIPTEXTA: case SB_GETTIPTEXTW: {
        const StatusPart* part = part_for(static_cast<u32>(wParam & 0xFFFF));
        const i32 cch = static_cast<i32>((wParam >> 16) & 0xFFFF);
        if (p != 0 && cch > 0) (void)write_text(m, p, cch, part ? part->tip : std::u16string{}, text_ansi);
        return done(0);
    }
    case SB_SETTIPTEXTA: case SB_SETTIPTEXTW: {
        const u32 index = static_cast<u32>(wParam & 0xFFFF);
        std::u16string tip;
        if (!read_text(m, p, text_ansi, tip)) return done(0);
        if (index == SB_SIMPLEID) model.simple_part.tip = std::move(tip);
        else if (index < model.parts.size()) model.parts[index].tip = std::move(tip);
        return done(0);
    }
    case SB_GETPARTS: {
        const usize n = model.parts.size();
        if (p != 0) for (usize i = 0; i < std::min<usize>(wParam, n); ++i)
            (void)m.write_u32(p + i * 4, static_cast<u32>(model.parts[i].right));
        return done(n);
    }
    case SB_GETBORDERS: {
        if (p == 0) return done(0);
        (void)m.write_u32(p, static_cast<u32>(kHorzBorder));
        (void)m.write_u32(p + 4, static_cast<u32>(kVertBorder));
        (void)m.write_u32(p + 8, static_cast<u32>(kGapBorder));
        return done(1);
    }
    case SB_GETRECT: {
        const auto rc = part_rect(model, static_cast<u32>(wParam), cw, ch);
        if (!rc || p == 0) return done(0);
        (void)m.write_u32(p, static_cast<u32>(rc->left));
        (void)m.write_u32(p + 4, static_cast<u32>(rc->top));
        (void)m.write_u32(p + 8, static_cast<u32>(rc->right));
        (void)m.write_u32(p + 12, static_cast<u32>(rc->bottom));
        return done(1);
    }
    case SB_ISSIMPLE:
        return done(model.simple ? 1u : 0u);
    case SB_GETICON: {
        const i32 index = static_cast<i32>(static_cast<u32>(wParam));
        if (index == -1) return done(model.simple_part.icon);
        if (index < 0 || static_cast<usize>(index) >= model.parts.size()) return done(0);
        return done(model.parts[static_cast<usize>(index)].icon);
    }
    case CCM_SETUNICODEFORMAT: {
        const bool old = model.unicode;
        model.unicode = wParam != 0;
        return done(old ? 1u : 0u);
    }
    case CCM_GETUNICODEFORMAT:
        return done(model.unicode ? 1u : 0u);
    case CCM_SETVERSION: case CCM_GETVERSION:
        // comctl32 v6's common handler (header_probe: SETVERSION(5/6/7)
        // returns 6 and changes nothing).
        return done(6);
    default:
        return false;
    }
}

} // namespace vitreo::winapi::user32
