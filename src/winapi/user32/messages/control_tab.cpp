// SPDX-License-Identifier: LGPL-2.1-only

/// @file control_tab.cpp
/// @brief The SysTabControl32 class procedure.
///
/// user32 owns the control's state (control_tab.hpp: items, selection,
/// rows, geometry). Like comctl32's tab control, the class procedure paints
/// everything in GDI into BeginPaint's DC or the DC of WM_PRINT /
/// WM_PRINTCLIENT / WM_PAINT(hdc), and takes its own WM_* mouse and keyboard
/// input, so a subclass or a superclass (ATL's "ATL:SysTabControl32") sees
/// every message before this default processing (Learn "About Tab
/// Controls", Default Message Processing; notification order measured by
/// tools/oracle_probe/tab_control_probe). The tab control does not support
/// custom draw (Learn): no NM_CUSTOMDRAW is sent.
///
/// Look: a TCS_OWNERDRAWFIXED control is guest UI (presentation policy rule
/// 4): the classic 3-D frame measured by tab_control_probe (owner_map), with
/// WM_DRAWITEM for every tab. A stock control gets the macOS tab look per
/// the native presentation policy: flat segments with hairline borders, the
/// selected segment raised in white, buttons as rounded push buttons, the
/// display area a hairline frame, and an accent focus ring once the
/// keyboard is used.
///
/// Differences from Windows, each chosen while winoracle was unreachable:
///  - the overflow arrows of a single row are drawn and handled by the tab
///    control itself in the rectangle Windows gives its msctls_updown32
///    child (measured {cw - 36, 1, cw, 19}); there is no child window, and a
///    held arrow does not auto-repeat;
///  - TCS_TOOLTIPS shows the TTN_GETDISPINFO text in the native tooltip;
///    no tooltips_class32 window is created (TCM_GETTOOLTIPS stays NULL
///    unless TCM_SETTOOLTIPS gives one, which then only names hwndFrom);
///  - a TCS_VERTICAL tab's label (text and image) is drawn rotated 90 degrees
///    (bottom to top on the left, top to bottom on the right).
/// PENDING MEASUREMENT (chosen, not measured): the layout cases listed at
/// tab::arrange(); a click takes the focus unless TCS_FOCUSNEVER
/// (TCS_FOCUSONBUTTONDOWN behaves the same); TCS_BUTTONS select on button
/// up after press tracking with capture, Ctrl+click under TCS_MULTISELECT
/// toggles TCIS_BUTTONPRESSED without notifying, the arrow keys move a
/// button control's focus (TCN_FOCUSCHANGE) and Space / Enter select it;
/// TCS_VERTICAL moves with Up / Down; WM_PRINT PRF_CHILDREN prints the
/// visible children bottom of the z-order first; TTN_GETDISPINFO goes to
/// the tab control's parent with idFrom = the tab index; labels are drawn
/// with DT_NOPREFIX.

#include "winapi/user32/user32_internal.hpp"
#include "winapi/user32/messages/control_tab.hpp"
#include "winapi/user32/messages/message_send_internal.hpp"
#include "winapi/user32/ansi_text.hpp"
#include "winapi/user32/painting/painting.hpp"
#include "winapi/user32/painting/sys_colors.hpp"
#include "winapi/user32/windows/draw_item_layout.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/graphics/gdi32/gdi32.hpp"
#include "windowing/resources/resource_walker.hpp"
#include "core/memory/guest_memory.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <mutex>
#include <string>
#include <vector>

namespace vitreo::winapi::inline user32 {

using namespace tab;

namespace {

constexpr u32 WM_CREATE_ = 0x0001, WM_SIZE_ = 0x0005, WM_SETFOCUS_ = 0x0007, WM_KILLFOCUS_ = 0x0008,
              WM_SETREDRAW_ = 0x000B, WM_PAINT_ = 0x000F, WM_ERASEBKGND_ = 0x0014, WM_SETFONT_ = 0x0030,
              WM_GETFONT_ = 0x0031, WM_NOTIFY_ = 0x004E, WM_STYLECHANGED_ = 0x007D, WM_NCDESTROY_ = 0x0082,
              WM_GETDLGCODE_ = 0x0087, WM_KEYDOWN_ = 0x0100, WM_HSCROLL_ = 0x0114, WM_UPDATEUISTATE_ = 0x0128,
              WM_MOUSEMOVE_ = 0x0200, WM_LBUTTONDOWN_ = 0x0201, WM_LBUTTONUP_ = 0x0202,
              WM_LBUTTONDBLCLK_ = 0x0203, WM_RBUTTONUP_ = 0x0205, WM_CAPTURECHANGED_ = 0x0215,
              WM_MOUSELEAVE_ = 0x02A3, WM_PRINT_ = 0x0317, WM_PRINTCLIENT_ = 0x0318, WM_DRAWITEM_ = 0x002B;
constexpr u32 PRF_CHECKVISIBLE = 0x1, PRF_NONCLIENT = 0x2, PRF_CLIENT = 0x4, PRF_ERASEBKGND = 0x8,
              PRF_CHILDREN = 0x10, PRF_OWNED = 0x20;
constexpr u32 DLGC_WANTARROWS = 0x1, DLGC_WANTCHARS = 0x80;
constexpr u32 VK_RETURN = 0x0D, VK_SPACE = 0x20, VK_LEFT = 0x25, VK_UP = 0x26, VK_RIGHT = 0x27, VK_DOWN = 0x28;
constexpr u32 MK_CONTROL = 0x8;
constexpr u32 SB_LINELEFT = 0, SB_LINERIGHT = 1, SB_THUMBPOSITION = 4, SB_ENDSCROLL = 8;
constexpr u32 UIS_SET = 1, UIS_CLEAR = 2, UISF_HIDEFOCUS = 1;
constexpr i32 TTN_GETDISPINFOA = -520, TTN_GETDISPINFOW = -530;
constexpr i32 SYSTEM_FONT_ID = 13;
constexpr u32 DT_LEFT = 0, DT_VCENTER = 4, DT_SINGLELINE = 0x20, DT_NOPREFIX = 0x800,
              DT_END_ELLIPSIS = 0x8000;
constexpr u32 TRANSPARENT_BK = 1, SRCCOPY = 0x00CC0020;
constexpr u32 COLOR_HIGHLIGHT = 13, COLOR_HIGHLIGHTTEXT = 14, COLOR_BTNFACE = 15, COLOR_GRAYTEXT = 17,
              COLOR_BTNTEXT = 18;
// The macOS tab view / segmented control palette (light appearance), COLORREF.
constexpr u32 kBorder = 0x00C4C4C4u, kTabFill = 0x00E8E8E8u, kSelectedFill = 0x00FFFFFFu, kHotFill = 0x00DCDCDCu,
              kPressedFill = 0x00CDCDCDu, kButtonFill = 0x00F6F6F6u, kFocus = 0x00FF7A00u /* RGB(0,122,255) */,
              kChevron = 0x00505050u, kChevronOff = 0x00B4B4B4u;

void unimplemented(const char* what) {
    static std::mutex mutex;
    static std::vector<std::string> seen;
    std::lock_guard lock(mutex);
    if (std::find(seen.begin(), seen.end(), what) != seen.end()) return;
    seen.emplace_back(what);
    std::fprintf(stderr, "[vitreo] UNIMPLEMENTED comctl32!%s\n", what);
}

/// TCITEM field offsets (W and A share them; TCITEMHEADER is its prefix).
struct ItemLayout {
    u32 mask = 0, state = 4, state_mask = 8, text, cch, image, lparam;
    explicit ItemLayout(bool x64)
        : text(x64 ? 16 : 12), cch(x64 ? 24 : 16), image(x64 ? 28 : 20), lparam(x64 ? 32 : 24) {}
};

/// Per-thread guest scratch for NMHDR / DRAWITEMSTRUCT (nested sends stack).
struct Scratch {
    GuestAddr base = 0;
    u32 used = 0;
    const void* memory = nullptr;  ///< the guest memory the block is mapped in
};
thread_local Scratch t_scratch;
constexpr u32 kScratchSize = 0x4000;

struct ScratchFrame {
    u32 saved;
    ScratchFrame() : saved(t_scratch.used) {}
    ~ScratchFrame() { t_scratch.used = saved; }
};

GuestAddr scratch_alloc(Marshaler& m, u32 bytes) {
    if (t_scratch.base == 0 || t_scratch.memory != &m.memory() ||
        !m.memory().is_mapped(t_scratch.base, kScratchSize)) {
        t_scratch.base = m.memory().map_first_fit(0x10400000, kScratchSize, MemoryProtection::ReadWrite);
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

u32 nmhdr_size(bool x64) { return x64 ? 24u : 12u; }

void write_ptr(Marshaler& m, GuestAddr at, u64 v) {
    if (m.cpu_is_64bit()) (void)m.write_u64(at, v);
    else (void)m.write_u32(at, static_cast<u32>(v));
}

u64 read_ptr_value(Marshaler& m, GuestAddr at) {
    return m.cpu_is_64bit() ? m.read_u64(at).value_or(0) : m.read_u32(at).value_or(0);
}

std::u16string to_u16(const std::wstring& w) {
    std::u16string out;
    out.reserve(w.size());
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

u64 extra_as_value(const std::vector<u8>& extra) {
    u64 v = 0;
    for (usize i = 0; i < extra.size() && i < 8; ++i) v |= static_cast<u64>(extra[i]) << (8 * i);
    return v;
}

windowing::Point lparam_point(u64 lParam) {
    return {static_cast<i16>(lParam & 0xFFFF), static_cast<i16>((lParam >> 16) & 0xFFFF)};
}

/// NUL-terminated guest text (wide or ANSI).
std::u16string read_guest_text(Marshaler& m, GuestAddr p, bool wide) {
    std::u16string out;
    if (p == 0) return out;
    if (wide) {
        for (u32 i = 0; i < 4096; ++i) {
            const u16 ch = m.read_u16(p + i * 2).value_or(0);
            if (ch == 0) break;
            out.push_back(ch);
        }
    } else {
        auto s = m.read_ansi_string(p);
        if (s.is_ok()) out = to_u16(ansi_text::text_from_acp(s.value()));
    }
    return out;
}

/// String @p sid of module @p module's string table (empty when absent).
std::u16string load_string_resource(Marshaler& m, u64 module, u32 sid) {
    std::u16string text;
    auto dir = try_get_resource_dir_from_module(m.memory(), module);
    if (!dir) return text;
    auto res = windowing::find_resource(m.memory(), dir->image_base, dir->rsrc_rva, dir->rsrc_size,
                                        windowing::RT::STRING, static_cast<u16>((sid >> 4) + 1));
    if (!res.data) return text;
    const u8* q = res.data;
    const u8* end = res.data + res.size;
    for (u32 k = 0; k <= (sid & 15) && q + 2 <= end; ++k) {
        const u16 len = static_cast<u16>(q[0] | q[1] << 8);
        q += 2;
        if (k == (sid & 15))
            for (u16 c = 0; c < len && q + 2 * c + 1 < end; ++c)
                text.push_back(static_cast<char16_t>(q[2 * c] | q[2 * c + 1] << 8));
        q += 2 * len;
    }
    return text;
}

windowing::Rect inflate(const windowing::Rect& r, i32 l, i32 t, i32 rr, i32 b) {
    return {r.left - l, r.top - t, r.right + rr, r.bottom + b};
}

/// The selected tab's drawn rectangle: 2 pixels larger on its three free
/// sides and 1 pixel into the display area's frame (owner_map: the
/// selected tab's frame covers the frame line under it).
windowing::Rect selected_frame(const windowing::Rect& r, u32 style) {
    if (is_vertical(style)) return is_far_side(style) ? inflate(r, 1, 2, 2, 2) : inflate(r, 2, 2, 1, 2);
    return is_far_side(style) ? inflate(r, 2, 1, 2, 2) : inflate(r, 2, 2, 2, 1);
}

/// The client size of @p win.
struct ClientSize { i32 w, h; };
ClientSize client_size(const windowing::WindowData* win) {
    if (!win) return {0, 0};
    return {win->client_rect.right - win->client_rect.left, win->client_rect.bottom - win->client_rect.top};
}

/// Lay out again after a selection or size change (no re-measuring: the
/// padding of TCM_SETPADDING applies at the next measuring layout).
void rearrange(Model& model, const windowing::WindowData* win) {
    const u32 style = win ? win->style : 0;
    const auto cs = client_size(win);
    arrange(model, style, cs.w, cs.h);
    if (model.arrows) scroll_into_view(model, style, model.selected);
}

} // namespace

// =============================================================================
// State and measurement
// =============================================================================

bool MessageSendManager::is_tab_control(windowing::HWND hwnd) {
    auto* win = window_data(hwnd);
    if (!win) return false;
    auto name = win->control_class_name();
    for (auto& c : name) c = static_cast<wchar_t>(std::towlower(c));
    return name == L"systabcontrol32";
}

tab::FontMetrics MessageSendManager::tab_font_metrics(windowing::HWND hwnd) {
    tab::FontMetrics fm;
    if (!m_gdi_manager) return fm;
    auto* win = window_data(hwnd);
    const u32 dc = m_gdi_manager->create_compatible_dc(0);
    if (!dc) return fm;
    const u32 font = win && win->hfont ? static_cast<u32>(win->hfont)
                                       : m_gdi_manager->get_stock_object(SYSTEM_FONT_ID);
    const u32 old = font ? m_gdi_manager->select_object(dc, font) : 0;
    u8 tm[60] = {};
    if (m_gdi_manager->text_metrics_bytes(dc, true, tm)) {
        std::memcpy(&fm.height, tm + 0, 4);
        std::memcpy(&fm.ave_char_width, tm + 20, 4);
    }
    if (old) (void)m_gdi_manager->select_object(dc, old);
    (void)m_gdi_manager->delete_dc(dc);
    return fm;
}

i32 MessageSendManager::tab_text_width(windowing::HWND hwnd, const std::u16string& text) {
    // The label font: WM_SETFONT's, else SYSTEM_FONT (tab_control_probe
    // "default font is_system=1").
    if (text.empty() || !m_gdi_manager) return 0;
    auto* win = window_data(hwnd);
    const u32 dc = m_gdi_manager->create_compatible_dc(0);
    if (!dc) return 0;
    const u32 font = win && win->hfont ? static_cast<u32>(win->hfont)
                                       : m_gdi_manager->get_stock_object(SYSTEM_FONT_ID);
    const u32 old = font ? m_gdi_manager->select_object(dc, font) : 0;
    i32 w = 0, h = 0;
    (void)m_gdi_manager->text_extent(dc, text, w, h);
    if (old) (void)m_gdi_manager->select_object(dc, old);
    (void)m_gdi_manager->delete_dc(dc);
    return w;
}

void MessageSendManager::tab_relayout(windowing::HWND hwnd, tab::Model& model, bool full) {
    auto* win = window_data(hwnd);
    const u32 style = win ? win->style : 0;
    const TextWidth width = [&](const std::u16string& t) { return tab_text_width(hwnd, t); };
    if (full || model.row_height == 0) full_recalc(model, style, tab_font_metrics(hwnd), width);
    else relayout(model, style, width);
    rearrange(model, win);
}

tab::Model& MessageSendManager::tab_model(Marshaler* m, windowing::HWND hwnd) {
    auto it = m_tabs.find(hwnd);
    if (it != m_tabs.end()) return it->second;
    auto& model = m_tabs[hwnd];
    model.extra_bytes = m && m->cpu_is_64bit() ? 8u : 4u;
    if (auto* win = window_data(hwnd)) model.font = win->hfont;
    tab_relayout(hwnd, model, true);
    return model;
}

void MessageSendManager::tab_invalidate(windowing::HWND hwnd) {
    bool redraw = true;
    {
        std::lock_guard lock(m_control_state_mutex);
        if (auto it = m_tabs.find(hwnd); it != m_tabs.end()) redraw = it->second.redraw;
    }
    if (redraw && m_paint_mgr) (void)m_paint_mgr->invalidate_rect(static_cast<u64>(hwnd), nullptr, true);
}

// =============================================================================
// Notifications
// =============================================================================

u64 MessageSendManager::tab_notify(Marshaler& m, windowing::HWND hwnd, i32 code, u32 vkey, u32 key_flags) {
    auto* win = window_data(hwnd);
    if (!win) return 0;
    ScratchFrame frame;
    const bool x64 = m.cpu_is_64bit();
    const GuestAddr nm = scratch_alloc(m, 48);
    if (nm == 0) return 0;
    write_ptr(m, nm, hwnd);
    write_ptr(m, nm + (x64 ? 8 : 4), win->ctrl_id);
    (void)m.write_u32(nm + (x64 ? 16 : 8), static_cast<u32>(code));
    if (code == TCN_KEYDOWN) {  // NMTCKEYDOWN: WORD wVKey, UINT flags
        (void)m.write_u16(nm + nmhdr_size(x64), static_cast<u16>(vkey));
        (void)m.write_u32(nm + nmhdr_size(x64) + 4, key_flags);
    }
    return send_message(control_notify_target(hwnd), WM_NOTIFY_, win->ctrl_id, nm);
}

/// A user (or TCM_SETCURFOCUS) selection: TCN_SELCHANGING may refuse it,
/// TCN_SELCHANGE follows the change (tab_control_probe lclick*, key_*).
void MessageSendManager::tab_select_notify(Marshaler& m, windowing::HWND hwnd, i32 index) {
    {
        std::lock_guard lock(m_control_state_mutex);
        auto& model = tab_model(&m, hwnd);
        if (index < 0 || index >= count(model) || index == model.selected) return;
    }
    if (tab_notify(m, hwnd, TCN_SELCHANGING) != 0) return;
    {
        std::lock_guard lock(m_control_state_mutex);
        auto it = m_tabs.find(hwnd);
        if (it == m_tabs.end() || index >= count(it->second)) return;
        it->second.selected = index;
        it->second.focused = index;
        rearrange(it->second, window_data(hwnd));
    }
    tab_invalidate(hwnd);
    (void)tab_notify(m, hwnd, TCN_SELCHANGE);
}

/// TCS_BUTTONS: move the focus only, with TCN_FOCUSCHANGE (tab_control_probe
/// "buttons setcurfocus2").
void MessageSendManager::tab_focus_notify(Marshaler& m, windowing::HWND hwnd, i32 index) {
    bool changed = false;
    {
        std::lock_guard lock(m_control_state_mutex);
        auto& model = tab_model(&m, hwnd);
        if (index >= 0 && index < count(model) && index != model.focused) {
            model.focused = index;
            changed = true;
        }
    }
    if (!changed) return;
    tab_invalidate(hwnd);
    (void)tab_notify(m, hwnd, TCN_FOCUSCHANGE);
}

// =============================================================================
// Hover: TCS_HOTTRACK and TCS_TOOLTIPS
// =============================================================================

void MessageSendManager::tab_update_hover(Marshaler& m, windowing::HWND hwnd, windowing::Point pt) {
    auto* win = window_data(hwnd);
    if (!win) return;
    const u32 style = win->style;
    i32 hit = -1, hot_before = -1;
    bool track = false, tip_same = false, tips = false;
    u64 tooltips = 0;
    bool unicode = true;
    windowing::Rect rc{};
    {
        std::lock_guard lock(m_control_state_mutex);
        auto& model = tab_model(&m, hwnd);
        hit = hit_test(model, style, pt.x, pt.y, nullptr);
        hot_before = model.hot;
        model.hot = hit;
        if (!model.tracking_leave) { model.tracking_leave = true; track = true; }
        tips = (style & TCS_TOOLTIPS) != 0 || model.tooltips != 0;
        tip_same = model.tip_item == hit;
        tooltips = model.tooltips;
        unicode = model.unicode;
        if (hit >= 0) rc = item_rect(model, style, hit);
    }
    if (track && m_track_leave_hook) m_track_leave_hook(hwnd);
    if ((style & TCS_HOTTRACK) && hot_before != hit) tab_invalidate(hwnd);
    if (!tips || tip_same) return;
    std::u16string tip;
    if (hit >= 0) {
        // NMTTDISPINFO {NMHDR; LPTSTR lpszText; TCHAR szText[80]; HINSTANCE
        // hinst; UINT uFlags; LPARAM lParam}; idFrom = the tab's index.
        ScratchFrame frame;
        const bool x64 = m.cpu_is_64bit();
        const u32 text_at = x64 ? 24 : 12, sz_at = x64 ? 32 : 16;
        const u32 hinst_at = sz_at + (unicode ? 160 : 80);
        const GuestAddr nm = scratch_alloc(m, hinst_at + (x64 ? 24 : 12));
        if (nm) {
            write_ptr(m, nm, tooltips ? tooltips : hwnd);
            write_ptr(m, nm + (x64 ? 8 : 4), static_cast<u64>(hit));
            (void)m.write_u32(nm + (x64 ? 16 : 8), static_cast<u32>(unicode ? TTN_GETDISPINFOW : TTN_GETDISPINFOA));
            write_ptr(m, nm + text_at, nm + sz_at);
            (void)send_message(control_notify_target(hwnd), WM_NOTIFY_, static_cast<u64>(hit), nm);
            const u64 text = read_ptr_value(m, nm + text_at);
            const u64 hinst = read_ptr_value(m, nm + hinst_at);
            const u64 callback = m.cpu_is_64bit() ? ~0ull : 0xFFFFFFFFull;  // LPSTR_TEXTCALLBACK
            if (text > 0xFFFF && text != callback) tip = read_guest_text(m, static_cast<GuestAddr>(text), unicode);
            else if (text != 0 && hinst != 0 && text <= 0xFFFF)
                tip = load_string_resource(m, hinst, static_cast<u32>(text));
        }
    }
    if (!window_data(hwnd)) return;
    {
        std::lock_guard lock(m_control_state_mutex);
        if (auto it = m_tabs.find(hwnd); it != m_tabs.end()) it->second.tip_item = tip.empty() ? -2 : hit;
    }
    if (tip.empty()) {
        m_bridge.hide_tooltip(hwnd);
        return;
    }
    const auto origin = client_origin_to_desktop(m_hwnd_mgr, hwnd);
    m_bridge.show_tooltip(hwnd, to_wide(tip), origin.x + rc.left, origin.y + rc.bottom + 2);
}

void MessageSendManager::tab_hide_tip(windowing::HWND hwnd) {
    bool shown = false;
    {
        std::lock_guard lock(m_control_state_mutex);
        if (auto it = m_tabs.find(hwnd); it != m_tabs.end()) {
            shown = it->second.tip_item != -2;
            it->second.tip_item = -2;
        }
    }
    if (shown) m_bridge.hide_tooltip(hwnd);
}

// =============================================================================
// Painting
// =============================================================================

namespace {

/// The classic frame of an owner-drawn control (tab_control_probe owner_map).
struct ClassicPainter {
    GdiManager& gdi;
    u32 dc;
    u32 face = sys_colors::get(15), hilite = sys_colors::get(20), light = sys_colors::get(22),
        shadow = sys_colors::get(16), dark = sys_colors::get(21);
    void px(i32 x, i32 y, u32 c) const { (void)gdi.fill_rect_gdi(dc, x, y, x + 1, y + 1, c); }
    void hline(i32 x0, i32 x1, i32 y, u32 c) const {
        if (x1 >= x0) (void)gdi.fill_rect_gdi(dc, x0, y, x1 + 1, y + 1, c);
    }
    void vline(i32 x, i32 y0, i32 y1, u32 c) const {
        if (y1 >= y0) (void)gdi.fill_rect_gdi(dc, x, y0, x + 1, y1 + 1, c);
    }
    /// A top tab (measured): rounded top corners in the face colour,
    /// highlight/light on the left and top, shadow/dark shadow on the
    /// right; the bottom stays open.
    void top_tab(const windowing::Rect& r) const {
        const i32 l = r.left, t = r.top, rr = r.right, b = r.bottom;
        px(l, t, face); px(l + 1, t, face); hline(l + 2, rr - 3, t, hilite); px(rr - 2, t, face); px(rr - 1, t, face);
        px(l, t + 1, face); px(l + 1, t + 1, hilite); hline(l + 2, rr - 3, t + 1, light);
        px(rr - 2, t + 1, dark); px(rr - 1, t + 1, face);
        for (i32 y = t + 2; y < b; ++y) {
            px(l, y, hilite); px(l + 1, y, light); px(rr - 2, y, shadow); px(rr - 1, y, y == t + 2 ? hilite : dark);
        }
    }
    /// Bottom / left / right tabs: the same edges, open toward the display
    /// area (PENDING MEASUREMENT).
    void other_tab(const windowing::Rect& r, u32 style) const {
        const i32 l = r.left, t = r.top, rr = r.right - 1, b = r.bottom - 1;
        if (is_vertical(style)) {
            hline(l, rr, t, hilite);
            hline(l, rr, t + 1, light);
            hline(l, rr, b, dark);
            hline(l, rr, b - 1, shadow);
            if (is_far_side(style)) { vline(rr, t, b, dark); vline(rr - 1, t + 1, b - 1, shadow); }
            else { vline(l, t, b, hilite); vline(l + 1, t + 1, b - 1, light); }
        } else {
            vline(l, t, b, hilite); vline(l + 1, t, b - 1, light);
            vline(rr, t, b, dark); vline(rr - 1, t, b - 1, shadow);
            hline(l, rr, b, dark); hline(l + 1, rr - 1, b - 1, shadow);
        }
    }
    /// A raised (or, pressed, sunken) button.
    void button(const windowing::Rect& r, bool pressed) const {
        const i32 l = r.left, t = r.top, rr = r.right - 1, b = r.bottom - 1;
        const u32 a = pressed ? dark : hilite, a2 = pressed ? shadow : light;
        const u32 z = pressed ? hilite : dark, z2 = pressed ? light : shadow;
        hline(l, rr, t, a); vline(l, t, b, a);
        hline(l + 1, rr - 1, t + 1, a2); vline(l + 1, t + 1, b - 1, a2);
        hline(l, rr, b, z); vline(rr, t, b, z);
        hline(l + 1, rr - 1, b - 1, z2); vline(rr - 1, t + 1, b - 1, z2);
    }
    /// The display area's raised border.
    void pane(const windowing::Rect& p) const {
        const i32 l = p.left, t = p.top, r = p.right, b = p.bottom;
        if (r - l < 4 || b - t < 4) return;
        hline(l, r - 2, t, hilite); px(r - 1, t, dark);
        px(l, t + 1, hilite); hline(l + 1, r - 3, t + 1, light); px(r - 2, t + 1, shadow); px(r - 1, t + 1, dark);
        for (i32 y = t + 2; y < b - 2; ++y) { px(l, y, hilite); px(l + 1, y, light); px(r - 2, y, shadow); px(r - 1, y, dark); }
        px(l, b - 2, hilite); hline(l + 1, r - 2, b - 2, shadow); px(r - 1, b - 2, dark);
        hline(l, r - 1, b - 1, dark);
    }
};

/// One-pixel rectangle outline.
void outline(GdiManager& gdi, u32 dc, const windowing::Rect& r, u32 c) {
    if (r.right <= r.left || r.bottom <= r.top) return;
    (void)gdi.fill_rect_gdi(dc, r.left, r.top, r.right, r.top + 1, c);
    (void)gdi.fill_rect_gdi(dc, r.left, r.bottom - 1, r.right, r.bottom, c);
    (void)gdi.fill_rect_gdi(dc, r.left, r.top, r.left + 1, r.bottom, c);
    (void)gdi.fill_rect_gdi(dc, r.right - 1, r.top, r.right, r.bottom, c);
}

/// Clear the four corner pixels to @p bg (a 1-pixel rounding).
void round_corners(GdiManager& gdi, u32 dc, const windowing::Rect& r, u32 bg) {
    if (r.right - r.left < 3 || r.bottom - r.top < 3) return;
    (void)gdi.fill_rect_gdi(dc, r.left, r.top, r.left + 1, r.top + 1, bg);
    (void)gdi.fill_rect_gdi(dc, r.right - 1, r.top, r.right, r.top + 1, bg);
    (void)gdi.fill_rect_gdi(dc, r.left, r.bottom - 1, r.left + 1, r.bottom, bg);
    (void)gdi.fill_rect_gdi(dc, r.right - 1, r.bottom - 1, r.right, r.bottom, bg);
}

/// A left / right chevron centred in @p r.
void chevron(GdiManager& gdi, u32 dc, const windowing::Rect& r, bool left, u32 c) {
    const i32 cx = (r.left + r.right) / 2, cy = (r.top + r.bottom) / 2;
    for (i32 k = 0; k < 4; ++k) {
        const i32 x = left ? cx - 2 + k : cx + 1 - k;
        (void)gdi.fill_rect_gdi(dc, x, cy - k, x + 1, cy + k + 1, c);
    }
}

struct LabelSpec {
    std::u16string text;
    i32 image = -1;
    u32 text_color = 0;
};

} // namespace

void MessageSendManager::tab_erase(windowing::HWND hwnd, u64 hdc) {
    // The class brush is COLOR_BTNFACE + 1 (tab_control_probe class brush=16):
    // WM_ERASEBKGND fills the client area with it and returns nonzero.
    auto* win = window_data(hwnd);
    if (!win || !m_gdi_manager || hdc == 0) return;
    const auto cs = client_size(win);
    (void)m_gdi_manager->fill_rect_gdi(static_cast<u32>(hdc), 0, 0, cs.w, cs.h, sys_colors::get(COLOR_BTNFACE));
}

void MessageSendManager::tab_paint(Marshaler& m, windowing::HWND hwnd, u64 hdc) {
    auto* win = window_data(hwnd);
    if (!win || !m_gdi_manager || hdc == 0) return;
    if (win->style & TCS_OWNERDRAWFIXED) tab_paint_owner(m, hwnd, hdc);
    else tab_paint_stock(m, hwnd, hdc);
}

void MessageSendManager::tab_paint_owner(Marshaler& m, windowing::HWND hwnd, u64 hdc) {
    auto* win = window_data(hwnd);
    if (!win) return;
    const u32 style = win->style;
    const windowing::HWND parent = win->parent;
    const u32 id = win->ctrl_id;
    const auto cs = client_size(win);
    struct Draw { i32 index; windowing::Rect frame, rc; std::vector<u8> extra; bool selected, pressed; };
    std::vector<Draw> draws;
    windowing::Rect pane{};
    u32 extra_bytes = 0;
    windowing::Rect arrows{};
    bool has_arrows = false;
    i32 scroll_first = 0, max_scroll = 0;
    {
        std::lock_guard lock(m_control_state_mutex);
        auto& model = tab_model(&m, hwnd);
        extra_bytes = model.extra_bytes;
        pane = pane_rect(model, style, cs.w, cs.h);
        has_arrows = model.arrows;
        arrows = model.arrow_rect;
        scroll_first = model.scroll_first;
        max_scroll = model.max_scroll;
        for (i32 pass = 0; pass < 2; ++pass) {
            for (i32 i = 0; i < count(model); ++i) {
                const bool sel = i == model.selected;
                if (sel != (pass == 1)) continue;
                const auto r = item_rect(model, style, i);
                if (r.right <= 0 || r.left >= cs.w || r.bottom <= 0 || r.top >= cs.h) continue;
                const auto& it = model.items[static_cast<usize>(i)];
                const bool pressed = sel || (it.state & TCIS_BUTTONPRESSED) || (model.pressed == i && model.pressed_inside);
                draws.push_back({i, sel && !(style & TCS_BUTTONS) ? selected_frame(r, style) : r,
                                 draw_rect(model, style, i), it.extra, sel, pressed});
            }
        }
    }
    ClassicPainter painter{*m_gdi_manager, static_cast<u32>(hdc)};
    if (!(style & TCS_BUTTONS)) painter.pane(pane);
    const bool x64 = m.cpu_is_64bit();
    const auto& layout = x64 ? detail::draw_item_layout64 : detail::draw_item_layout32;
    for (const auto& d : draws) {
        if (style & TCS_BUTTONS) {
            if (!(style & TCS_FLATBUTTONS) || d.pressed) painter.button(d.frame, d.pressed);
        } else if (!is_vertical(style) && !is_far_side(style)) {
            painter.top_tab(d.frame);
        } else {
            painter.other_tab(d.frame, style);
        }
        ScratchFrame frame;
        const GuestAddr dis = scratch_alloc(m, 64 + static_cast<u32>(d.extra.size()));
        if (dis == 0) break;
        (void)m.write_u32(dis + layout.CtlType, ODT_TAB);
        (void)m.write_u32(dis + layout.CtlID, id);
        (void)m.write_u32(dis + layout.itemID, static_cast<u32>(d.index));
        (void)m.write_u32(dis + layout.itemAction, ODA_DRAWENTIRE);
        (void)m.write_u32(dis + layout.itemState, d.selected ? ODS_SELECTED : 0u);
        (void)m.write_u32(dis + layout.rcItem_left, static_cast<u32>(d.rc.left));
        (void)m.write_u32(dis + layout.rcItem_top, static_cast<u32>(d.rc.top));
        (void)m.write_u32(dis + layout.rcItem_right, static_cast<u32>(d.rc.right));
        (void)m.write_u32(dis + layout.rcItem_bottom, static_cast<u32>(d.rc.bottom));
        // itemData: the item's lParam, or the address of its data after
        // TCM_SETITEMEXTRA changed the size (Learn, About Tab Controls).
        u64 item_data = extra_as_value(d.extra);
        if (extra_bytes != (x64 ? 8u : 4u)) {
            item_data = dis + 64;
            for (usize k = 0; k < d.extra.size(); ++k) (void)m.write_u8(dis + 64 + k, d.extra[k]);
        }
        write_ptr(m, dis + layout.hwndItem, hwnd);
        write_ptr(m, dis + layout.hDC, hdc);
        write_ptr(m, dis + layout.itemData, item_data);
        VITREO_TRACE("[tab] WM_DRAWITEM hwnd=0x%x item=%d sel=%d rc=%d,%d,%d,%d\n", hwnd, d.index,
                     d.selected ? 1 : 0, d.rc.left, d.rc.top, d.rc.right, d.rc.bottom);
        (void)send_message(parent, WM_DRAWITEM_, id, dis);
        if (!window_data(hwnd)) return;
    }
    if (has_arrows) {
        // The arrows' buttons in the classic look.
        const u32 dc = static_cast<u32>(hdc);
        (void)m_gdi_manager->fill_rect_gdi(dc, arrows.left, arrows.top, arrows.right, arrows.bottom, painter.face);
        const i32 mid = (arrows.left + arrows.right) / 2;
        const windowing::Rect l{arrows.left, arrows.top, mid, arrows.bottom}, r{mid, arrows.top, arrows.right, arrows.bottom};
        painter.button(l, false);
        painter.button(r, false);
        chevron(*m_gdi_manager, dc, l, true, scroll_first > 0 ? sys_colors::get(COLOR_BTNTEXT) : sys_colors::get(COLOR_GRAYTEXT));
        chevron(*m_gdi_manager, dc, r, false,
                scroll_first < max_scroll ? sys_colors::get(COLOR_BTNTEXT) : sys_colors::get(COLOR_GRAYTEXT));
    }
}

void MessageSendManager::tab_paint_stock(Marshaler& m, windowing::HWND hwnd, u64 hdc) {
    auto* win = window_data(hwnd);
    if (!win) return;
    const u32 style = win->style;
    const auto cs = client_size(win);
    const bool disabled = (win->style & windowing::WS::DISABLED) != 0;
    struct Draw {
        i32 index;
        windowing::Rect rc;
        LabelSpec label;
        bool selected, hot, pressed, highlighted, focused;
    };
    std::vector<Draw> draws;
    windowing::Rect pane{}, arrows{};
    bool has_arrows = false;
    i32 scroll_first = 0, max_scroll = 0, pad_x = kDefaultPadX, image_cx = 0, image_cy = 0;
    u64 image_list = 0, font = win->hfont;
    u32 ex_style = 0;
    const bool has_focus = m_focus_query && m_focus_query() == hwnd && !(style & TCS_FOCUSNEVER);
    {
        std::lock_guard lock(m_control_state_mutex);
        auto& model = tab_model(&m, hwnd);
        pane = pane_rect(model, style, cs.w, cs.h);
        has_arrows = model.arrows;
        arrows = model.arrow_rect;
        scroll_first = model.scroll_first;
        max_scroll = model.max_scroll;
        pad_x = model.pad_x;
        image_list = model.image_list;
        image_cx = model.image_cx;
        image_cy = model.image_cy;
        ex_style = model.ex_style;
        for (i32 pass = 0; pass < 2; ++pass) {
            for (i32 i = 0; i < count(model); ++i) {
                const bool sel = i == model.selected;
                if (sel != (pass == 1)) continue;
                const auto r = item_rect(model, style, i);
                if (r.right <= 0 || r.left >= cs.w || r.bottom <= 0 || r.top >= cs.h) continue;
                const auto& it = model.items[static_cast<usize>(i)];
                Draw d{i, r, {it.text, image_list ? it.image : -1, 0}, sel,
                       (style & TCS_HOTTRACK) && model.hot == i,
                       (it.state & TCIS_BUTTONPRESSED) || (model.pressed == i && model.pressed_inside),
                       (it.state & TCIS_HIGHLIGHTED) != 0,
                       has_focus && model.show_focus && model.focused == i};
                draws.push_back(std::move(d));
            }
        }
    }
    auto& gdi = *m_gdi_manager;
    const u32 dc = static_cast<u32>(hdc);
    const u32 face = sys_colors::get(COLOR_BTNFACE);
    const bool buttons = (style & TCS_BUTTONS) != 0;
    if (!buttons) outline(gdi, dc, pane, kBorder);

    const u32 f = font ? static_cast<u32>(font) : gdi.get_stock_object(SYSTEM_FONT_ID);
    const u32 old_font = f ? gdi.select_object(dc, f) : 0;
    const i32 old_mode = gdi.set_bk_mode(dc, static_cast<i32>(TRANSPARENT_BK));
    const u32 old_color = gdi.set_text_color(dc, sys_colors::get(COLOR_BTNTEXT));

    // The label (image then text) in @p rc of @p target, horizontally.
    const auto draw_label = [&](u32 target, const windowing::Rect& rc, const LabelSpec& label) {
        i32 tw = 0, th = 0;
        if (!label.text.empty()) (void)gdi.text_extent(target, label.text, tw, th);
        const bool image = label.image >= 0 && image_cx > 0 && m_image_list_services.display_rgba;
        const i32 content = tw + (image ? image_cx + (label.text.empty() ? 0 : pad_x) : 0);
        const bool fixed = (style & TCS_FIXEDWIDTH) != 0;
        const bool label_left = fixed && (style & TCS_FORCELABELLEFT);
        const bool icon_left = fixed && (style & (TCS_FORCEICONLEFT | TCS_FORCELABELLEFT));
        i32 x = label_left ? rc.left + pad_x : rc.left + std::max(0, (rc.right - rc.left - content) / 2);
        if (image) {
            const i32 ix = icon_left ? rc.left + pad_x : x;
            std::vector<u8> rgba;
            i32 w = 0, h = 0;
            if (m_image_list_services.display_rgba(static_cast<u32>(image_list), label.image, rgba, w, h) && w > 0 &&
                h > 0 && static_cast<i32>(rgba.size()) >= w * h * 4) {
                const u32 bmp = gdi.create_bitmap_from_rgba(w, h, rgba);
                const u32 mem = gdi.create_compatible_dc(target);
                if (bmp && mem) {
                    const u32 old = gdi.select_object(mem, bmp);
                    const i32 y = rc.top + (rc.bottom - rc.top - h) / 2;
                    (void)gdi.alpha_blend(target, ix, y, w, h, mem, 0, 0, w, h, 255, true);
                    if (old) (void)gdi.select_object(mem, old);
                }
                if (mem) (void)gdi.delete_dc(mem);
                if (bmp) (void)gdi.delete_object(bmp);
            }
            (void)image_cy;
            const i32 after = ix + image_cx + pad_x;
            if (icon_left && !label_left) {
                // The label centred in what is left right of the icon.
                x = std::max(after, rc.left + (rc.right - rc.left - tw) / 2);
            } else {
                x = after;
            }
        }
        if (!label.text.empty()) {
            const u32 old_c = gdi.set_text_color(target, label.text_color);
            i32 l = x, t = rc.top, r = std::max(x, rc.right - (label_left ? pad_x : 0)), b = rc.bottom;
            (void)gdi.draw_text_ex(target, label.text, l, t, r, b,
                                   DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS, nullptr);
            (void)gdi.set_text_color(target, old_c);
        }
    };
    // A vertical tab: the label drawn horizontally into a bitmap, rotated in.
    const auto draw_rotated = [&](const windowing::Rect& rc, const LabelSpec& label, u32 fill) {
        const i32 len = rc.bottom - rc.top, thick = rc.right - rc.left;
        if (len <= 0 || thick <= 0) return;
        const u32 mem = gdi.create_compatible_dc(dc);
        const u32 bmp = mem ? gdi.create_compatible_bitmap(dc, len, thick) : 0;
        bool done = false;
        if (mem && bmp) {
            const u32 old_bmp = gdi.select_object(mem, bmp);
            const u32 old_f = f ? gdi.select_object(mem, f) : 0;
            (void)gdi.set_bk_mode(mem, static_cast<i32>(TRANSPARENT_BK));
            (void)gdi.fill_rect_gdi(mem, 0, 0, len, thick, fill);
            draw_label(mem, {0, 0, len, thick}, label);
            if (old_f) (void)gdi.select_object(mem, old_f);
            if (old_bmp) (void)gdi.select_object(mem, old_bmp);
            GdiManager::BitmapRgbaCopy copy;
            if (gdi.copy_bitmap_rgba(bmp, copy) && copy.width == len && copy.height == thick &&
                copy.rgba.size() >= static_cast<usize>(len) * static_cast<usize>(thick) * 4) {
                std::vector<u8> rot(static_cast<usize>(len) * static_cast<usize>(thick) * 4);
                const bool right = is_far_side(style);
                for (i32 sy = 0; sy < thick; ++sy) {
                    for (i32 sx = 0; sx < len; ++sx) {
                        const i32 dx = right ? thick - 1 - sy : sy;
                        const i32 dy = right ? sx : len - 1 - sx;
                        const usize to = static_cast<usize>(dy * thick + dx) * 4;
                        const usize from = static_cast<usize>(sy * len + sx) * 4;
                        std::memcpy(&rot[to], &copy.rgba[from], 4);
                    }
                }
                const u32 out = gdi.create_bitmap_from_rgba(thick, len, rot);
                const u32 src = out ? gdi.create_compatible_dc(dc) : 0;
                if (out && src) {
                    const u32 old = gdi.select_object(src, out);
                    done = gdi.bit_blt(dc, rc.left, rc.top, thick, len, src, 0, 0, SRCCOPY);
                    if (old) (void)gdi.select_object(src, old);
                }
                if (src) (void)gdi.delete_dc(src);
                if (out) (void)gdi.delete_object(out);
            }
        }
        if (bmp) (void)gdi.delete_object(bmp);
        if (mem) (void)gdi.delete_dc(mem);
        if (!done) {
            unimplemented("SysTabControl32: rotated TCS_VERTICAL label without a 32-bpp target (drawn unrotated)");
            draw_label(dc, rc, label);
        }
    };

    const u32 text_color = sys_colors::get(disabled ? COLOR_GRAYTEXT : COLOR_BTNTEXT);
    for (i32 k = 0; k < static_cast<i32>(draws.size()); ++k) {
        auto& d = draws[static_cast<usize>(k)];
        windowing::Rect r = d.rc;
        u32 fill = kTabFill;
        d.label.text_color = text_color;
        if (buttons) {
            const bool down = d.selected || d.pressed;
            fill = down ? kPressedFill : d.hot ? kHotFill : kButtonFill;
            const bool flat = (style & TCS_FLATBUTTONS) != 0;
            if (flat && !down && !d.hot) fill = face;
            (void)gdi.fill_rect_gdi(dc, r.left, r.top, r.right, r.bottom, fill);
            if (!flat || down || d.hot) outline(gdi, dc, r, kBorder);
            round_corners(gdi, dc, r, face);
            if (flat && (ex_style & TCS_EX_FLATSEPARATORS) && !is_vertical(style)) {
                // A separator in the gap right of the button.
                const i32 x = r.right + kButtonGap / 2;
                (void)gdi.fill_rect_gdi(dc, x, r.top + 2, x + 1, r.bottom - 2, kBorder);
            }
        } else {
            if (d.selected) r = selected_frame(r, style);
            fill = d.selected ? kSelectedFill : d.hot ? kHotFill : kTabFill;
            (void)gdi.fill_rect_gdi(dc, r.left, r.top, r.right, r.bottom, fill);
            outline(gdi, dc, r, kBorder);
            // Round the outer corners; the selected tab stays open into the
            // display area.
            round_corners(gdi, dc, r, face);
            if (d.selected) {
                windowing::Rect open{};
                if (is_vertical(style)) open = is_far_side(style) ? windowing::Rect{r.left, r.top + 1, r.left + 1, r.bottom - 1}
                                                                 : windowing::Rect{r.right - 1, r.top + 1, r.right, r.bottom - 1};
                else open = is_far_side(style) ? windowing::Rect{r.left + 1, r.top, r.right - 1, r.top + 1}
                                               : windowing::Rect{r.left + 1, r.bottom - 1, r.right - 1, r.bottom};
                (void)gdi.fill_rect_gdi(dc, open.left, open.top, open.right, open.bottom, fill);
            }
        }
        if (d.highlighted) {
            const windowing::Rect h = inflate(r, -2, -2, -2, -2);
            fill = sys_colors::get(COLOR_HIGHLIGHT);
            (void)gdi.fill_rect_gdi(dc, h.left, h.top, h.right, h.bottom, fill);
            d.label.text_color = sys_colors::get(COLOR_HIGHLIGHTTEXT);
        }
        const windowing::Rect inner = inflate(r, -1, -1, -1, -1);
        if (is_vertical(style)) draw_rotated(inner, d.label, fill);
        else draw_label(dc, inner, d.label);
        if (d.focused) outline(gdi, dc, inflate(r, -2, -2, -2, -2), kFocus);
    }
    if (has_arrows) {
        (void)gdi.fill_rect_gdi(dc, arrows.left, arrows.top, arrows.right, arrows.bottom, face);
        const i32 mid = (arrows.left + arrows.right) / 2;
        const windowing::Rect l{arrows.left, arrows.top, mid, arrows.bottom}, r{mid, arrows.top, arrows.right, arrows.bottom};
        for (const auto& b : {l, r}) {
            (void)gdi.fill_rect_gdi(dc, b.left, b.top, b.right, b.bottom, kButtonFill);
            outline(gdi, dc, b, kBorder);
            round_corners(gdi, dc, b, face);
        }
        chevron(gdi, dc, l, true, scroll_first > 0 ? kChevron : kChevronOff);
        chevron(gdi, dc, r, false, scroll_first < max_scroll ? kChevron : kChevronOff);
    }
    (void)gdi.set_text_color(dc, old_color);
    (void)gdi.set_bk_mode(dc, old_mode);
    if (old_font) (void)gdi.select_object(dc, old_font);
}

void MessageSendManager::tab_print_children(Marshaler& m, windowing::HWND hwnd, u64 hdc, u32 flags) {
    // DefWindowProc's WM_PRINT PRF_CHILDREN: every visible child prints
    // itself (WM_PRINT with the same flags) with the DC's origin at the
    // child's top-left.
    if (!m_gdi_manager) return;
    auto children = m_hwnd_mgr.enum_children(hwnd);
    const u32 dc = static_cast<u32>(hdc);
    for (auto it = children.rbegin(); it != children.rend(); ++it) {
        auto* cw = window_data(*it);
        if (!cw || !cw->visible) continue;
        const i32 x = cw->rect.left, y = cw->rect.top;
        i32 ox = 0, oy = 0;
        if (!m_gdi_manager->get_viewport_org(dc, ox, oy)) return;
        (void)m_gdi_manager->set_viewport_org(dc, ox + x, oy + y);
        (void)send_message(*it, WM_PRINT_, hdc, flags);
        (void)m_gdi_manager->set_viewport_org(dc, ox, oy);
        if (!window_data(hwnd)) return;
    }
    (void)m;
}

// =============================================================================
// TCITEM marshalling
// =============================================================================

namespace {
bool read_item_text(Marshaler& m, GuestAddr text_ptr, bool ansi, std::u16string& out) {
    if (text_ptr == 0) { out.clear(); return true; }
    auto r = ansi ? m.read_ansi_string(text_ptr) : m.read_wide_string(text_ptr);
    if (r.is_err()) return false;
    out = to_u16(ansi ? ansi_text::text_from_acp(r.value()) : ansi_text::text_from_utf8(r.value()));
    return true;
}

GuestAddr read_ptr(Marshaler& m, GuestAddr at) {
    return static_cast<GuestAddr>(read_ptr_value(m, at));
}

/// TCIF_TEXT / TCIF_IMAGE / TCIF_PARAM / TCIF_STATE of a TCITEM into @p it.
/// @return false when the text cannot be read.
bool read_item(Marshaler& m, GuestAddr p, bool ansi, u32 extra_bytes, bool insert, Item& it, bool& text_changed) {
    const ItemLayout L(m.cpu_is_64bit());
    const u32 mask = m.read_u32(p + L.mask).value_or(0);
    text_changed = false;
    if (mask & TCIF_TEXT) {
        std::u16string text;
        if (!read_item_text(m, read_ptr(m, p + L.text), ansi, text)) return false;
        text_changed = true;
        it.text = std::move(text);
    }
    if (mask & TCIF_IMAGE) it.image = static_cast<i32>(m.read_u32(p + L.image).value_or(0));
    if (mask & TCIF_PARAM) {
        it.extra.assign(extra_bytes, 0);
        for (u32 k = 0; k < extra_bytes; ++k) it.extra[k] = m.read_u8(p + L.lparam + k).value_or(0);
    } else if (insert) {
        it.extra.assign(extra_bytes, 0);
    }
    // TCM_INSERTITEM ignores dwState / dwStateMask (Learn).
    if ((mask & TCIF_STATE) && !insert) {
        const u32 state = m.read_u32(p + L.state).value_or(0);
        const u32 smask = m.read_u32(p + L.state_mask).value_or(0);
        it.state = (it.state & ~smask) | (state & smask);
    }
    return true;
}
} // namespace

// =============================================================================
// Class procedure
// =============================================================================

bool MessageSendManager::dispatch_tab_control(Marshaler& m, windowing::HWND hwnd, u32 msg, u64 wParam,
                                              u64 lParam, bool ansi) {
    const bool tcm = msg >= TCM_FIRST && msg <= TCM_FIRST + 0xFF;
    switch (msg) {
    case WM_CREATE_: case WM_SIZE_: case WM_SETFOCUS_: case WM_KILLFOCUS_: case WM_SETREDRAW_: case WM_PAINT_:
    case WM_ERASEBKGND_: case WM_SETFONT_: case WM_GETFONT_: case WM_STYLECHANGED_: case WM_NCDESTROY_:
    case WM_GETDLGCODE_: case WM_KEYDOWN_: case WM_HSCROLL_: case WM_UPDATEUISTATE_: case WM_MOUSEMOVE_:
    case WM_LBUTTONDOWN_: case WM_LBUTTONUP_: case WM_LBUTTONDBLCLK_: case WM_RBUTTONUP_: case WM_CAPTURECHANGED_:
    case WM_MOUSELEAVE_: case WM_PRINT_: case WM_PRINTCLIENT_: case CCM_SETUNICODEFORMAT: case CCM_GETUNICODEFORMAT:
        break;
    default:
        if (!tcm) return false;
    }
    if (!is_tab_control(hwnd)) return false;
    auto* win = window_data(hwnd);
    const u32 style = win->style;
    const bool x64 = m.cpu_is_64bit();
    const ItemLayout L(x64);
    const GuestAddr p = static_cast<GuestAddr>(lParam);
    const auto done = [&](u64 v) { m.set_return(v); return true; };
    u64 result = 0;
    bool present = false;

    // Messages that call back into the guest run without the state lock.
    switch (msg) {
    case WM_CREATE_: {
        {
            std::lock_guard lock(m_control_state_mutex);
            (void)tab_model(&m, hwnd);
        }
        if (style & TCS_TOOLTIPS)
            unimplemented("SysTabControl32: TCS_TOOLTIPS tooltip control window (TCM_GETTOOLTIPS stays NULL; tips are shown natively)");
        return false;  // the default WM_CREATE processing continues
    }
    case WM_NCDESTROY_: {
        tab_hide_tip(hwnd);
        std::lock_guard lock(m_control_state_mutex);
        m_tabs.erase(hwnd);
        return false;
    }
    case WM_PAINT_:
        if (wParam != 0) {
            tab_paint(m, hwnd, wParam);
        } else if (m_paint_mgr) {
            PaintStruct ps{};
            const u64 dc = m_paint_mgr->begin_paint(static_cast<u64>(hwnd), ps);
            if (dc != 0) {
                tab_paint(m, hwnd, dc);
                (void)m_paint_mgr->end_paint(static_cast<u64>(hwnd), ps);
            }
        }
        return done(0);
    case WM_ERASEBKGND_:
        tab_erase(hwnd, wParam);
        return done(1);
    case WM_PRINTCLIENT_:
        tab_paint(m, hwnd, wParam);
        return done(0);
    case WM_PRINT_: {
        // DefWindowProc's WM_PRINT (Learn): nothing for a hidden window under
        // PRF_CHECKVISIBLE; PRF_CLIENT sends WM_ERASEBKGND (with
        // PRF_ERASEBKGND) and WM_PRINTCLIENT to the window itself, so a
        // subclass sees both (tab_control_probe owner_print_*: PRF_ERASEBKGND
        // alone sends nothing, and the tab control has no non-client area);
        // PRF_CHILDREN prints the visible children.
        const u32 flags = static_cast<u32>(lParam);
        if ((flags & PRF_CHECKVISIBLE) && !win->visible) return done(1);
        if (flags & PRF_CLIENT) {
            if (flags & PRF_ERASEBKGND) (void)send_message(hwnd, WM_ERASEBKGND_, wParam, 0);
            (void)send_message(hwnd, WM_PRINTCLIENT_, wParam, flags);
        }
        if ((flags & PRF_CHILDREN) && window_data(hwnd)) tab_print_children(m, hwnd, wParam, flags);
        if (flags & PRF_OWNED) unimplemented("SysTabControl32: WM_PRINT PRF_OWNED (owned windows are not printed)");
        (void)PRF_NONCLIENT;
        return done(1);
    }
    case WM_SETFOCUS_: case WM_KILLFOCUS_: {
        if (msg == WM_SETFOCUS_) {
            std::lock_guard lock(m_control_state_mutex);
            auto& model = tab_model(&m, hwnd);
            if (model.focused < 0) model.focused = model.selected;
        }
        tab_invalidate(hwnd);
        return done(0);
    }
    case WM_UPDATEUISTATE_: {
        const u32 action = static_cast<u32>(wParam & 0xFFFF), flags = static_cast<u32>((wParam >> 16) & 0xFFFF);
        if (flags & UISF_HIDEFOCUS) {
            std::lock_guard lock(m_control_state_mutex);
            auto& model = tab_model(&m, hwnd);
            if (action == UIS_SET) model.show_focus = false;
            else if (action == UIS_CLEAR) model.show_focus = true;
        }
        tab_invalidate(hwnd);
        return false;  // DefWindowProc updates the window's UI state
    }
    case WM_MOUSEMOVE_: {
        const auto pt = lparam_point(lParam);
        bool changed = false;
        {
            std::lock_guard lock(m_control_state_mutex);
            auto& model = tab_model(&m, hwnd);
            if (model.pressed >= 0) {
                const bool inside = hit_test(model, style, pt.x, pt.y, nullptr) == model.pressed;
                changed = inside != model.pressed_inside;
                model.pressed_inside = inside;
            }
        }
        if (changed) tab_invalidate(hwnd);
        tab_update_hover(m, hwnd, pt);
        return done(0);
    }
    case WM_MOUSELEAVE_: {
        bool repaint = false;
        {
            std::lock_guard lock(m_control_state_mutex);
            auto& model = tab_model(&m, hwnd);
            repaint = (style & TCS_HOTTRACK) && model.hot >= 0;
            model.hot = -1;
            model.tracking_leave = false;
        }
        tab_hide_tip(hwnd);
        if (repaint) tab_invalidate(hwnd);
        return done(0);
    }
    case WM_LBUTTONDOWN_: {
        tab_hide_tip(hwnd);
        const auto pt = lparam_point(lParam);
        i32 hit = -1;
        i32 scroll = 0;
        bool toggled = false, press = false;
        {
            std::lock_guard lock(m_control_state_mutex);
            auto& model = tab_model(&m, hwnd);
            const auto& a = model.arrow_rect;
            if (model.arrows && pt.x >= a.left && pt.x < a.right && pt.y >= a.top && pt.y < a.bottom) {
                scroll = pt.x < (a.left + a.right) / 2 ? -1 : 1;
                if (!scroll_by(model, style, scroll)) scroll = 2;  // at the end: nothing moves
            } else {
                hit = hit_test(model, style, pt.x, pt.y, nullptr);
                if (hit >= 0 && (style & TCS_BUTTONS)) {
                    if ((style & TCS_MULTISELECT) && (wParam & MK_CONTROL)) {
                        model.items[static_cast<usize>(hit)].state ^= TCIS_BUTTONPRESSED;
                        toggled = true;
                    } else {
                        model.pressed = hit;
                        model.pressed_inside = true;
                        press = true;
                    }
                }
            }
        }
        if (scroll != 0) {
            if (scroll != 2) tab_invalidate(hwnd);
            return done(0);
        }
        if (!(style & TCS_FOCUSNEVER) && m_focus_hook) m_focus_hook(hwnd);
        if (!window_data(hwnd)) return done(0);
        if (hit >= 0) {
            if (toggled) tab_invalidate(hwnd);
            else if (press) {
                if (m_capture_hook) m_capture_hook(hwnd);
                tab_invalidate(hwnd);
            } else {
                tab_select_notify(m, hwnd, hit);
            }
        }
        return done(0);
    }
    case WM_LBUTTONUP_: {
        i32 pressed = -1;
        bool inside = false;
        {
            std::lock_guard lock(m_control_state_mutex);
            auto& model = tab_model(&m, hwnd);
            pressed = model.pressed;
            inside = model.pressed_inside;
            model.pressed = -1;
            model.pressed_inside = false;
        }
        if (pressed >= 0) {
            if (m_hwnd_mgr.get_capture() == hwnd && m_capture_hook) m_capture_hook(windowing::NULL_HWND);
            tab_invalidate(hwnd);
            if (inside) tab_select_notify(m, hwnd, pressed);
        }
        (void)tab_notify(m, hwnd, NM_CLICK);
        return done(0);
    }
    case WM_CAPTURECHANGED_: {
        bool repaint = false;
        {
            std::lock_guard lock(m_control_state_mutex);
            auto& model = tab_model(&m, hwnd);
            if (model.pressed >= 0 && static_cast<windowing::HWND>(lParam) != hwnd) {
                model.pressed = -1;
                model.pressed_inside = false;
                repaint = true;
            }
        }
        if (repaint) tab_invalidate(hwnd);
        return done(0);
    }
    case WM_LBUTTONDBLCLK_:
        // tab_control_probe "dblclk0": no notification, no selection.
        return done(0);
    case WM_RBUTTONUP_:
        (void)tab_notify(m, hwnd, NM_RCLICK);
        return done(0);
    case WM_KEYDOWN_: {
        // TCN_KEYDOWN for every key (flags = HIWORD(lParam), measured), then
        // the arrows move the selection (TCS_BUTTONS: the focus).
        {
            std::lock_guard lock(m_control_state_mutex);
            tab_model(&m, hwnd).show_focus = true;
        }
        (void)tab_notify(m, hwnd, TCN_KEYDOWN, static_cast<u32>(wParam), static_cast<u32>((lParam >> 16) & 0xFFFF));
        if (!window_data(hwnd)) return done(0);
        const bool vertical = is_vertical(style);
        const u32 prev = vertical ? VK_UP : VK_LEFT, next = vertical ? VK_DOWN : VK_RIGHT;
        if (wParam == prev || wParam == next) {
            i32 target = -1;
            {
                std::lock_guard lock(m_control_state_mutex);
                auto& model = tab_model(&m, hwnd);
                const i32 from = model.focused >= 0 ? model.focused : model.selected;
                target = from + (wParam == next ? 1 : -1);
                if (target < 0 || target >= count(model)) target = -1;
            }
            if (target >= 0) {
                if (style & TCS_BUTTONS) tab_focus_notify(m, hwnd, target);
                else tab_select_notify(m, hwnd, target);
            }
        } else if ((style & TCS_BUTTONS) && (wParam == VK_SPACE || wParam == VK_RETURN)) {
            i32 target = -1;
            {
                std::lock_guard lock(m_control_state_mutex);
                target = tab_model(&m, hwnd).focused;
            }
            tab_select_notify(m, hwnd, target);
        }
        tab_invalidate(hwnd);
        return done(0);
    }
    case TCM_SETCURFOCUS: {
        // Learn: TCS_BUTTONS moves the focus only (TCN_FOCUSCHANGE,
        // measured); otherwise it selects with TCN_SELCHANGING/SELCHANGE.
        const i32 index = static_cast<i32>(wParam);
        if (style & TCS_BUTTONS) tab_focus_notify(m, hwnd, index);
        else tab_select_notify(m, hwnd, index);
        return done(0);
    }
    default:
        break;
    }

    std::unique_lock lock(m_control_state_mutex);
    auto& model = tab_model(&m, hwnd);
    switch (msg) {
    case WM_SIZE_:
        tab_relayout(hwnd, model, false);
        present = true;
        break;
    case WM_STYLECHANGED_:
        // A new style changes the layout (TCS_FIXEDWIDTH widths, rows, sides).
        tab_relayout(hwnd, model, false);
        lock.unlock();
        tab_invalidate(hwnd);
        return false;
    case WM_HSCROLL_: {
        // The overflow arrows' scroll requests (Windows: from its
        // msctls_updown32 child): SB_THUMBPOSITION scrolls to HIWORD(wParam).
        const u32 code = static_cast<u32>(wParam & 0xFFFF);
        if (code == SB_THUMBPOSITION && model.arrows) {
            model.scroll_first = std::clamp(static_cast<i32>(static_cast<i16>((wParam >> 16) & 0xFFFF)), 0, model.max_scroll);
            arrange(model, style, model.client_w, model.client_h);
            present = true;
        } else if (code == SB_LINELEFT || code == SB_LINERIGHT) {
            present = scroll_by(model, style, code == SB_LINELEFT ? -1 : 1);
        }
        (void)SB_ENDSCROLL;
        break;
    }
    case WM_SETREDRAW_:
        model.redraw = wParam != 0;
        present = model.redraw;
        break;
    case WM_SETFONT_:
        if (win->hfont != wParam || !model.font_set) {
            win->hfont = wParam;
            model.font = wParam;
            const bool changed = !model.font_set || model.font != wParam;
            model.font_set = true;
            tab_relayout(hwnd, model, changed);
        }
        present = lParam != 0;
        break;
    case WM_GETFONT_:
        result = win->hfont ? win->hfont : (m_gdi_manager ? m_gdi_manager->get_stock_object(SYSTEM_FONT_ID) : 0);
        break;
    case WM_GETDLGCODE_:
        result = DLGC_WANTARROWS | DLGC_WANTCHARS;
        break;
    case CCM_SETUNICODEFORMAT:
        result = model.unicode ? 1 : 0;
        model.unicode = wParam != 0;
        break;
    case CCM_GETUNICODEFORMAT:
        result = model.unicode ? 1 : 0;
        break;
    case TCM_GETIMAGELIST:
        result = model.image_list;
        break;
    case TCM_SETIMAGELIST: {
        result = model.image_list;
        model.image_list = lParam;
        i32 cx = 0, cy = 0;
        const bool sized = lParam && m_image_list_size_query && m_image_list_size_query(lParam, cx, cy);
        model.image_cx = sized ? cx : 0;
        model.image_cy = sized ? cy : 0;
        tab_relayout(hwnd, model, false);
        present = true;
        break;
    }
    case TCM_GETITEMCOUNT:
        result = static_cast<u64>(count(model));
        break;
    case TCM_INSERTITEMA: case TCM_INSERTITEMW: {
        const i32 at = static_cast<i32>(wParam);
        if (p == 0 || at < 0) { result = static_cast<u64>(-1); break; }
        Item it;
        bool text_changed = false;
        if (!read_item(m, p, msg == TCM_INSERTITEMA, model.extra_bytes, true, it, text_changed)) {
            result = static_cast<u64>(-1);
            break;
        }
        const i32 index = std::min(at, count(model));
        model.items.insert(model.items.begin() + index, std::move(it));
        note_inserted(model, index);
        tab_relayout(hwnd, model, false);
        result = static_cast<u64>(index);
        present = true;
        break;
    }
    case TCM_SETITEMA: case TCM_SETITEMW: {
        const i32 index = static_cast<i32>(wParam);
        if (p == 0 || index < 0 || index >= count(model)) { result = 0; break; }
        Item& it = model.items[static_cast<usize>(index)];
        bool text_changed = false;
        if (!read_item(m, p, msg == TCM_SETITEMA, model.extra_bytes, false, it, text_changed)) { result = 0; break; }
        // TCIF_TEXT re-measures everything, minimum width and height included
        // (tab_control_probe relayout_setitem_text / _param).
        tab_relayout(hwnd, model, text_changed);
        result = 1;
        present = true;
        break;
    }
    case TCM_GETITEMA: case TCM_GETITEMW: {
        if (p == 0) { result = 0; break; }
        const u32 mask = m.read_u32(p + L.mask).value_or(0);
        const i32 index = static_cast<i32>(wParam);
        if (index < 0 || index >= count(model)) {
            // Measured (getitem_bad_index*): TCIF_TEXT clears pszText,
            // otherwise TCIF_IMAGE clears iImage.
            if (mask & TCIF_TEXT) write_ptr(m, p + L.text, 0);
            else if (mask & TCIF_IMAGE) (void)m.write_u32(p + L.image, 0);
            result = 0;
            break;
        }
        const Item& it = model.items[static_cast<usize>(index)];
        if (mask & TCIF_TEXT) {
            const GuestAddr buf = read_ptr(m, p + L.text);
            const i32 cch = static_cast<i32>(m.read_u32(p + L.cch).value_or(0));
            if (buf != 0 && cch > 0) {
                if (msg == TCM_GETITEMA) {
                    const std::string bytes = ansi_text::to_ansi(to_wide(it.text));
                    const usize n = std::min<usize>(bytes.size(), static_cast<usize>(cch - 1));
                    for (usize k = 0; k < n; ++k) (void)m.write_u8(buf + k, static_cast<u8>(bytes[k]));
                    (void)m.write_u8(buf + n, 0);
                } else {
                    const usize n = std::min<usize>(it.text.size(), static_cast<usize>(cch - 1));
                    for (usize k = 0; k < n; ++k) (void)m.write_u16(buf + k * 2, it.text[k]);
                    (void)m.write_u16(buf + n * 2, 0);
                }
            }
        }
        if (mask & TCIF_IMAGE) (void)m.write_u32(p + L.image, static_cast<u32>(it.image));
        if (mask & TCIF_PARAM)
            for (usize k = 0; k < it.extra.size(); ++k) (void)m.write_u8(p + L.lparam + k, it.extra[k]);
        if (mask & TCIF_STATE) {
            // The selected tab reports TCIS_BUTTONPRESSED (getitem0 state=1).
            const u32 smask = m.read_u32(p + L.state_mask).value_or(0);
            const u32 state = it.state | (index == model.selected ? TCIS_BUTTONPRESSED : 0u);
            (void)m.write_u32(p + L.state, state & smask);
        }
        result = 1;
        break;
    }
    case TCM_DELETEITEM: {
        const i32 index = static_cast<i32>(wParam);
        if (index < 0 || index >= count(model)) { result = 0; break; }
        model.items.erase(model.items.begin() + index);
        note_deleted(model, index);
        tab_relayout(hwnd, model, false);
        result = 1;
        present = true;
        break;
    }
    case TCM_DELETEALLITEMS:
        model.items.clear();
        model.selected = model.focused = model.hot = model.pressed = -1;
        model.scroll_first = 0;
        rearrange(model, win);
        result = 1;
        present = true;
        break;
    case TCM_GETITEMRECT: {
        const i32 index = static_cast<i32>(wParam);
        if (p == 0) { result = 0; break; }
        windowing::Rect r{0, 0, 0, tab_height(model, style)};  // measured: written on failure too
        const bool ok = index >= 0 && index < count(model);
        if (ok) r = item_rect(model, style, index);
        (void)m.write_u32(p + 0, static_cast<u32>(r.left));
        (void)m.write_u32(p + 4, static_cast<u32>(r.top));
        (void)m.write_u32(p + 8, static_cast<u32>(r.right));
        (void)m.write_u32(p + 12, static_cast<u32>(r.bottom));
        result = ok ? 1 : 0;
        break;
    }
    case TCM_GETCURSEL:
        result = static_cast<u64>(static_cast<i64>(model.selected));
        break;
    case TCM_GETCURFOCUS:
        result = static_cast<u64>(static_cast<i64>(model.focused));
        break;
    case TCM_SETCURSEL: {
        // Returns the previous selection, or -1 for an invalid index; sends no
        // TCN_SELCHANGING / TCN_SELCHANGE (Learn).
        const i32 index = static_cast<i32>(wParam);
        if (index < 0 || index >= count(model)) { result = static_cast<u64>(-1); break; }
        result = static_cast<u64>(static_cast<i64>(model.selected));
        model.selected = index;
        model.focused = index;
        rearrange(model, win);
        present = true;
        break;
    }
    case TCM_HITTEST: {
        if (p == 0) { result = static_cast<u64>(-1); break; }
        const i32 x = static_cast<i32>(m.read_u32(p).value_or(0));
        const i32 y = static_cast<i32>(m.read_u32(p + 4).value_or(0));
        u32 flags = 0;
        result = static_cast<u64>(static_cast<i64>(hit_test(model, style, x, y, &flags)));
        (void)m.write_u32(p + 8, flags);
        break;
    }
    case TCM_SETITEMEXTRA: {
        // Only while the control is empty, and not negative (measured).
        const i64 cb = static_cast<i64>(static_cast<i32>(wParam));
        if (!model.items.empty() || cb < 0) { result = 0; break; }
        model.extra_bytes = static_cast<u32>(cb);
        result = 1;
        break;
    }
    case TCM_ADJUSTRECT: {
        if (p == 0) break;
        windowing::Rect r{static_cast<i32>(m.read_u32(p).value_or(0)), static_cast<i32>(m.read_u32(p + 4).value_or(0)),
                          static_cast<i32>(m.read_u32(p + 8).value_or(0)), static_cast<i32>(m.read_u32(p + 12).value_or(0))};
        r = adjust_rect(model, style, wParam != 0, r);
        (void)m.write_u32(p + 0, static_cast<u32>(r.left));
        (void)m.write_u32(p + 4, static_cast<u32>(r.top));
        (void)m.write_u32(p + 8, static_cast<u32>(r.right));
        (void)m.write_u32(p + 12, static_cast<u32>(r.bottom));
        break;
    }
    case TCM_SETITEMSIZE: {
        result = (static_cast<u64>(static_cast<u16>(model.item_cy)) << 16) | static_cast<u16>(model.item_cx);
        model.item_cx = static_cast<i32>(lParam & 0xFFFF);
        model.item_cy = static_cast<i32>((lParam >> 16) & 0xFFFF);
        // The height applies at once, widths at the next layout (itemsize90x30).
        model.row_height = computed_height(model, tab_font_metrics(hwnd));
        if (style & TCS_FIXEDWIDTH) tab_relayout(hwnd, model, false);
        else rearrange(model, win);
        present = true;
        break;
    }
    case TCM_REMOVEIMAGE:
        remove_image(model, static_cast<i32>(wParam));
        present = true;
        break;
    case TCM_SETPADDING:
        // Applies at the next layout (tab_control_probe pad20x10 vs prepad20x10).
        model.pad_x = static_cast<i32>(lParam & 0xFFFF);
        model.pad_y = static_cast<i32>((lParam >> 16) & 0xFFFF);
        break;
    case TCM_GETROWCOUNT:
        result = static_cast<u64>(model.rows);
        break;
    case TCM_GETTOOLTIPS:
        result = model.tooltips;
        break;
    case TCM_SETTOOLTIPS:
        model.tooltips = wParam;
        if (wParam) unimplemented("SysTabControl32: TCM_SETTOOLTIPS tools (no TTM_ADDTOOL to the given control; tips are shown natively)");
        break;
    case TCM_SETMINTABWIDTH: {
        // Returns the previous minimum; -1 (the default) reads as the computed one.
        result = static_cast<u64>(static_cast<i64>(min_width(model)));
        model.min_tab_width = static_cast<i32>(lParam) < 0 ? -1 : static_cast<i32>(lParam);
        tab_relayout(hwnd, model, true);
        present = true;
        break;
    }
    case TCM_DESELECTALL:
        // TCS_BUTTONS: reset every pressed button, all but the selected one when wParam.
        for (i32 i = 0; i < count(model); ++i)
            if (!(wParam && i == model.selected)) model.items[static_cast<usize>(i)].state &= ~TCIS_BUTTONPRESSED;
        present = true;
        break;
    case TCM_HIGHLIGHTITEM: {
        const i32 index = static_cast<i32>(wParam);
        if (index < 0 || index >= count(model) || ((lParam >> 16) & 0xFFFF) != 0) { result = 0; break; }
        auto& st = model.items[static_cast<usize>(index)].state;
        st = (lParam & 0xFFFF) ? (st | TCIS_HIGHLIGHTED) : (st & ~TCIS_HIGHLIGHTED);
        result = 1;
        present = true;
        break;
    }
    case TCM_SETEXTENDEDSTYLE: {
        result = model.ex_style;
        const u32 mask = static_cast<u32>(wParam);
        model.ex_style = mask == 0 ? static_cast<u32>(lParam) : (model.ex_style & ~mask) | (static_cast<u32>(lParam) & mask);
        if (model.ex_style & TCS_EX_REGISTERDROP)
            unimplemented("SysTabControl32: TCS_EX_REGISTERDROP (no drop target is registered; TCN_GETOBJECT is never sent)");
        present = true;
        break;
    }
    case TCM_GETEXTENDEDSTYLE:
        result = model.ex_style;
        break;
    default: {
        char what[64];
        std::snprintf(what, sizeof what, "SysTabControl32 message 0x%x", msg);
        unimplemented(what);
        result = 0;
        break;
    }
    }
    (void)ansi;
    lock.unlock();
    if (present) tab_invalidate(hwnd);
    m.set_return(result);
    return true;
}

void MessageSendManager::tab_resized(windowing::HWND hwnd) {
    {
        std::lock_guard lock(m_control_state_mutex);
        auto it = m_tabs.find(hwnd);
        if (it == m_tabs.end()) return;
        tab_relayout(hwnd, it->second, false);
    }
    tab_invalidate(hwnd);
}

} // namespace vitreo::winapi::user32
