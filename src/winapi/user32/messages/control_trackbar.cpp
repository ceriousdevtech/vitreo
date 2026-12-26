// SPDX-License-Identifier: LGPL-2.1-only

/// @file control_trackbar.cpp
/// @brief The msctls_trackbar32 class procedure.
///
/// Like comctl32's trackbar, user32 owns the control's state
/// (control_trackbar.hpp), paints the channel, tick marks and thumb in GDI
/// into BeginPaint's DC (or WM_PAINT(hdc) / WM_PRINTCLIENT's) after asking the
/// parent for the background with WM_CTLCOLORSTATIC and offering NM_CUSTOMDRAW,
/// and takes its own keyboard and mouse input, reporting with WM_HSCROLL /
/// WM_VSCROLL, TRBN_THUMBPOSCHANGING and NM_RELEASEDCAPTURE. Because every
/// message reaches the HWND, a subclass (MFC's CSliderCtrl, MPC-HC's volume
/// control) sees it before this default processing.

#include "winapi/user32/user32_internal.hpp"
#include "winapi/user32/messages/control_trackbar.hpp"
#include "winapi/user32/messages/message_send.hpp"
#include "winapi/user32/painting/painting.hpp"
#include "winapi/user32/painting/sys_colors.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/graphics/gdi32/gdi32.hpp"
#include "core/memory/guest_memory.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cwctype>
#include <mutex>
#include <unordered_map>

namespace vitreo::winapi::inline user32 {

namespace tbar {

namespace {
i32 auto_length(u32 style, i32 cross) {
    if (style & TBS_BOTH) return cross >= 22 ? 22 : std::max(cross - 6, 4);
    const i32 threshold = (style & TBS_NOTICKS) ? 23 : 26;
    const i32 margin = (style & TBS_NOTICKS) ? 4 : 7;
    if (cross >= threshold) return kDefaultThumbLength;
    const i32 len = cross - margin;
    return len >= 4 ? len : kDefaultThumbLength;
}
i64 round_div(i64 num, i64 den) {
    // floor(num / den + 0.5), den > 0
    return static_cast<i64>(std::floor(static_cast<double>(num) / static_cast<double>(den) + 0.5));
}
} // namespace

Geometry geometry(u32 style, i32 cx, i32 cy, const TrackbarModel& model) {
    Geometry g;
    const bool vert = (style & TBS_VERT) != 0;
    const i32 along = vert ? cy : cx, cross = vert ? cx : cy;
    const bool fixed = (style & TBS_FIXEDLENGTH) && model.fixed_length > 0;
    const i32 len = fixed ? std::max(model.fixed_length, 4) : auto_length(style, cross);
    const i32 w = (fixed || (style & TBS_BOTH)) ? 2 * (len / 4) + 1 : len * 11 / 19;
    const i32 left = (w + 1) / 2 + 2;
    i32 right = along - (w / 2 + 3);
    i32 thumb_top = 2, k = -2;
    if (style & TBS_BOTH) {
        thumb_top = 10;
        k = -1;
    } else if (style & TBS_TOP) {  // TBS_LEFT for a vertical trackbar
        thumb_top = 10;
        k = 0;
    }
    i32 span = right - left - w;
    if (span == -1) {
        ++right;
        span = 0;
    }
    i32 channel_top = 0, channel_height = 4;
    if (style & TBS_ENABLESELRANGE) {
        channel_height = 3 * (len / 4);
        channel_top = thumb_top + (len - channel_height) / 2 - 1 + (k + 2);
    } else {
        channel_top = thumb_top + (len - 2) / 2 + k;
    }
    g.length = len;
    g.thumb_width = w;
    g.span = span;
    g.channel = {left, channel_top, right, channel_top + channel_height};
    const i32 lead = left + value_offset(g, model, model.pos);
    g.thumb = vert ? TrackRect{thumb_top, lead, thumb_top + len, lead + w}
                   : TrackRect{lead, thumb_top, lead + w, thumb_top + len};
    return g;
}

i32 value_offset(const Geometry& g, const TrackbarModel& model, i32 v) {
    const i64 range = static_cast<i64>(model.max) - model.min;
    if (range <= 0) return 0;
    return static_cast<i32>(round_div(static_cast<i64>(g.span) * (static_cast<i64>(v) - model.min), range));
}

i32 tick_position(const Geometry& g, const TrackbarModel& model, i32 v) {
    return g.channel.left + g.thumb_width / 2 + value_offset(g, model, v);
}

i32 value_at(const Geometry& g, const TrackbarModel& model, i32 off) {
    const i64 range = static_cast<i64>(model.max) - model.min;
    if (g.span <= 0 || range <= 0) return model.min;
    const i64 v = model.min + round_div(static_cast<i64>(off) * range, g.span);
    return static_cast<i32>(std::clamp<i64>(v, model.min, model.max));
}

i32 num_tics(u32 style, const TrackbarModel& model) {
    if (style & TBS_NOTICKS) return 0;
    return 2 + static_cast<i32>(model.ticks.size()) / std::max(model.freq, 1);
}

void auto_ticks(TrackbarModel& model) {
    model.ticks.clear();
    for (i64 v = static_cast<i64>(model.min) + 1; v < model.max && model.ticks.size() < 0x10000; ++v) {
        model.ticks.push_back(static_cast<i32>(v));
    }
}

void clamp_after_range(TrackbarModel& model, u32 style) {
    // Measured order: above the maximum first, then below the minimum
    // ("min40_max30 pos=40").
    if (model.pos > model.max) model.pos = model.max;
    if (model.pos < model.min) model.pos = model.min;
    model.sel_start = std::max(model.sel_start, model.min);
    model.sel_end = std::min(model.sel_end, model.max);
    if (style & TBS_AUTOTICKS) auto_ticks(model);
}

void set_selection(TrackbarModel& model, i32 start, i32 end) {
    const auto clamp = [&](i32 v) { return std::max(model.min, std::min(v, model.max)); };
    model.sel_start = clamp(start);
    model.sel_end = clamp(end);
    if (model.sel_end < model.sel_start) model.sel_end = model.sel_start;
}

} // namespace tbar

using namespace tbar;

namespace {

constexpr u32 WM_CREATE_ = 0x0001, WM_SIZE_ = 0x0005, WM_SETFOCUS_ = 0x0007, WM_KILLFOCUS_ = 0x0008,
              WM_ENABLE_ = 0x000A, WM_PAINT_ = 0x000F, WM_ERASEBKGND_ = 0x0014, WM_NOTIFY_ = 0x004E,
              WM_GETDLGCODE_ = 0x0087, WM_NCDESTROY_ = 0x0082, WM_KEYDOWN_ = 0x0100, WM_KEYUP_ = 0x0101,
              WM_HSCROLL_ = 0x0114, WM_VSCROLL_ = 0x0115, WM_CTLCOLORSTATIC_ = 0x0138,
              WM_MOUSEMOVE_ = 0x0200, WM_LBUTTONDOWN_ = 0x0201, WM_LBUTTONUP_ = 0x0202,
              WM_LBUTTONDBLCLK_ = 0x0203, WM_CAPTURECHANGED_ = 0x0215, WM_PRINTCLIENT_ = 0x0318,
              WM_STYLECHANGED_ = 0x007D;
constexpr u32 VK_PRIOR = 0x21, VK_NEXT = 0x22, VK_END = 0x23, VK_HOME = 0x24, VK_LEFT = 0x25, VK_UP = 0x26,
              VK_RIGHT = 0x27, VK_DOWN = 0x28;
constexpr u32 DLGC_WANTARROWS = 0x1;
constexpr u32 CDDS_PREPAINT = 0x1, CDDS_POSTPAINT = 0x2, CDDS_ITEM = 0x10000;
constexpr u64 CDRF_SKIPDEFAULT = 0x4, CDRF_NOTIFYPOSTPAINT = 0x10, CDRF_NOTIFYITEMDRAW = 0x20;
constexpr u32 CDIS_FOCUS = 0x10, CDIS_DISABLED = 0x4;
constexpr u32 COLOR_BTNFACE = 15, COLOR_HIGHLIGHT = 13, COLOR_BTNTEXT = 18, COLOR_GRAYTEXT = 17;
// The trackbar's own look (Windows 10/11 visual style colours).
constexpr u32 kChannelFill = 0x00E7EAEAu, kChannelEdge = 0x00D6D6D6u, kThumb = 0x00D77800u,
              kThumbDisabled = 0x00CCCCCCu, kTic = 0x00808080u;

std::mutex g_mutex;
std::unordered_map<windowing::HWND, TrackbarModel> g_models;

TrackbarModel& model_of(windowing::HWND hwnd) { return g_models[hwnd]; }

windowing::Point lparam_point(u64 lParam) {
    return {static_cast<i16>(lParam & 0xFFFF), static_cast<i16>((lParam >> 16) & 0xFFFF)};
}

void put_rect(Marshaler& m, GuestAddr p, const TrackRect& r) {
    (void)m.write_u32(p, static_cast<u32>(r.left));
    (void)m.write_u32(p + 4, static_cast<u32>(r.top));
    (void)m.write_u32(p + 8, static_cast<u32>(r.right));
    (void)m.write_u32(p + 12, static_cast<u32>(r.bottom));
}

void put_ptr(Marshaler& m, GuestAddr p, u64 v) {
    if (m.cpu_is_64bit()) (void)m.write_u64(p, v);
    else (void)m.write_u32(p, static_cast<u32>(v));
}

/// One page of guest scratch for NMHDR-based notifications, per call.
struct NotifyScratch {
    GuestMemory& memory;
    GuestAddr base = 0;
    explicit NotifyScratch(GuestMemory& mem) : memory(mem) {
        base = memory.map_first_fit(0x10700000, 4096, MemoryProtection::ReadWrite);
    }
    ~NotifyScratch() { if (base) (void)memory.unmap_region(base, 4096); }
    NotifyScratch(const NotifyScratch&) = delete;
    NotifyScratch& operator=(const NotifyScratch&) = delete;
};

bool is_trackbar_name(std::wstring name) {
    for (auto& c : name) c = static_cast<wchar_t>(std::towlower(c));
    return name == L"msctls_trackbar32";
}

} // namespace

bool MessageSendManager::dispatch_trackbar_control(Marshaler& m, windowing::HWND hwnd, u32 msg, u64 wParam,
                                                   u64 lParam) {
    auto* win = window_data(hwnd);
    if (!win || !is_trackbar_name(win->control_class_name())) return false;
    const auto done = [&](u64 v) { m.set_return(v); return true; };
    const auto style = [&] { const auto* w = window_data(hwnd); return w ? w->style : 0u; };
    const auto client = [&](i32& cx, i32& cy) {
        const auto* w = window_data(hwnd);
        cx = w ? w->client_rect.right - w->client_rect.left : 0;
        cy = w ? w->client_rect.bottom - w->client_rect.top : 0;
    };
    const auto snapshot = [&] {
        std::lock_guard lock(g_mutex);
        return model_of(hwnd);
    };
    const auto geom = [&](const TrackbarModel& model) {
        i32 cx = 0, cy = 0;
        client(cx, cy);
        return geometry(style(), cx, cy, model);
    };
    const auto invalidate = [&] {
        if (m_paint_mgr) (void)m_paint_mgr->invalidate_rect(static_cast<u64>(hwnd), nullptr, true);
    };
    // Invalidate and paint at once (UpdateWindow), as the measured
    // notifications show the repaint between them.
    const auto repaint_now = [&] {
        if (!m_paint_mgr) return;
        (void)m_paint_mgr->invalidate_rect(static_cast<u64>(hwnd), nullptr, true);
        if (m_paint_mgr->needs_paint(static_cast<u64>(hwnd))) (void)send_message(hwnd, WM_PAINT_, 0, 0);
    };
    const auto parent = [&]() -> windowing::HWND {
        const auto* w = window_data(hwnd);
        return w ? w->parent : windowing::NULL_HWND;
    };
    const auto ctrl_id = [&]() -> u64 {
        const auto* w = window_data(hwnd);
        return w ? w->ctrl_id : 0;
    };
    // NMHDR {HWND hwndFrom; UINT_PTR idFrom; UINT code;}: 24 / 12 bytes.
    const bool x64 = m.cpu_is_64bit();
    const u32 nmhdr = x64 ? 24u : 12u;
    const auto notify = [&](GuestAddr nm, i32 code) -> u64 {
        put_ptr(m, nm, hwnd);
        put_ptr(m, nm + (x64 ? 8 : 4), ctrl_id());
        (void)m.write_u32(nm + (x64 ? 16 : 8), static_cast<u32>(code));
        return send_message(parent(), WM_NOTIFY_, ctrl_id(), nm);
    };
    const auto scroll = [&](u32 code, u32 hiword) {
        const u32 message = (style() & TBS_VERT) ? WM_VSCROLL_ : WM_HSCROLL_;
        (void)send_message(parent(), message, (code & 0xFFFF) | (static_cast<u64>(hiword & 0xFFFF) << 16),
                           static_cast<u64>(hwnd));
    };
    // TRBN_THUMBPOSCHANGING {NMHDR hdr; DWORD dwPos; int nReason;} before a
    // move with TBS_NOTIFYBEFOREMOVE; a nonzero return keeps the position.
    const auto allow_move = [&](i32 pos, u32 reason) -> bool {
        if (!(style() & TBS_NOTIFYBEFOREMOVE)) return true;
        NotifyScratch scratch(m.memory());
        if (!scratch.base) return true;
        (void)m.write_u32(scratch.base + nmhdr, static_cast<u32>(pos));
        (void)m.write_u32(scratch.base + nmhdr + 4, reason);
        return notify(scratch.base, TRBN_THUMBPOSCHANGING) == 0;
    };
    // Measured order for a keyboard / click step: TRBN_THUMBPOSCHANGING, the
    // repaint, then WM_HSCROLL(code, 0); TB_ENDTRACK on the key or button up.
    const auto move_to = [&](i32 pos, u32 code, bool send_scroll, u32 hiword) {
        i32 target = 0;
        {
            std::lock_guard lock(g_mutex);
            auto& model = model_of(hwnd);
            target = std::clamp(pos, std::min(model.min, model.max), std::max(model.min, model.max));
        }
        if (!allow_move(target, code)) return;
        {
            std::lock_guard lock(g_mutex);
            model_of(hwnd).pos = target;
        }
        invalidate();
        if (m_paint_mgr && m_paint_mgr->needs_paint(static_cast<u64>(hwnd))) {
            (void)send_message(hwnd, WM_PAINT_, 0, 0);
        }
        if (send_scroll) scroll(code, hiword == 0xFFFFFFFFu ? static_cast<u32>(target) : hiword);
    };

    switch (msg) {
    case WM_CREATE_: {
        std::lock_guard lock(g_mutex);
        model_of(hwnd) = TrackbarModel{};
        model_of(hwnd).unicode = win->unicode;
        if (win->style & TBS_TOOLTIPS) {
            static bool logged = false;
            if (!logged) {
                logged = true;
                std::fprintf(stderr, "[vitreo] UNIMPLEMENTED comctl32!msctls_trackbar32: TBS_TOOLTIPS "
                                     "(the position tooltip window is not created)\n");
            }
        }
        return done(0);
    }
    case WM_NCDESTROY_: {
        GuestAddr ptics = 0;
        {
            std::lock_guard lock(g_mutex);
            if (auto it = g_models.find(hwnd); it != g_models.end()) {
                ptics = it->second.ptics;
                g_models.erase(it);
            }
        }
        if (ptics) (void)m.memory().unmap_region(ptics, 0x10000 * 4 + 4096);
        return false;
    }
    case WM_SIZE_: case WM_ENABLE_: case WM_SETFOCUS_: case WM_KILLFOCUS_: case WM_STYLECHANGED_:
        invalidate();
        return false;
    case WM_GETDLGCODE_:
        return done(DLGC_WANTARROWS);  // measured dlgcode=0x1
    case WM_ERASEBKGND_:
        return done(1);  // WM_PAINT fills the background
    case WM_PAINT_: case WM_PRINTCLIENT_: {
        u64 dc = wParam;
        PaintStruct ps{};
        bool began = false;
        if (dc == 0) {
            if (!m_paint_mgr) return done(0);
            dc = m_paint_mgr->begin_paint(static_cast<u64>(hwnd), ps);
            began = dc != 0;
            if (!began) return done(0);
        }
        trackbar_paint(m, hwnd, dc);
        if (began && window_data(hwnd)) (void)m_paint_mgr->end_paint(static_cast<u64>(hwnd), ps);
        return done(0);
    }
    case WM_KEYDOWN_: {
        const TrackbarModel model = snapshot();
        i32 pos = model.pos;
        u32 code = 0;
        switch (static_cast<u32>(wParam)) {
        case VK_RIGHT: case VK_DOWN: pos += model.line; code = TB_LINEDOWN; break;
        case VK_LEFT: case VK_UP: pos -= model.line; code = TB_LINEUP; break;
        case VK_NEXT: pos += model.page; code = TB_PAGEDOWN; break;
        case VK_PRIOR: pos -= model.page; code = TB_PAGEUP; break;
        case VK_HOME: pos = model.min; code = TB_TOP; break;
        case VK_END: pos = model.max; code = TB_BOTTOM; break;
        default: return false;
        }
        move_to(pos, code, true, 0);
        return done(0);
    }
    case WM_KEYUP_:
        switch (static_cast<u32>(wParam)) {
        case VK_RIGHT: case VK_DOWN: case VK_LEFT: case VK_UP: case VK_NEXT: case VK_PRIOR: case VK_HOME:
        case VK_END:
            scroll(TB_ENDTRACK, 0);
            return done(0);
        default:
            return false;
        }
    case WM_LBUTTONDOWN_: case WM_LBUTTONDBLCLK_: {
        const auto pt = lparam_point(lParam);
        if (m_focus_hook) m_focus_hook(hwnd);
        const TrackbarModel model = snapshot();
        const Geometry g = geom(model);
        const bool vert = (style() & TBS_VERT) != 0;
        const i32 along = vert ? pt.y : pt.x;
        const i32 lead = vert ? g.thumb.top : g.thumb.left;
        const bool on_thumb = !(style() & TBS_NOTHUMB) && pt.x >= g.thumb.left && pt.x < g.thumb.right &&
                              pt.y >= g.thumb.top && pt.y < g.thumb.bottom;
        if (m_capture_hook) m_capture_hook(hwnd);
        if (on_thumb) {
            std::lock_guard lock(g_mutex);
            auto& live = model_of(hwnd);
            live.dragging = true;
            live.grab_offset = along - lead;
        } else {
            // A click on the channel pages toward the point (measured: one
            // TB_PAGEUP / TB_PAGEDOWN per click on either side).
            {
                std::lock_guard lock(g_mutex);
                model_of(hwnd).paging = true;
            }
            if (along < lead) move_to(model.pos - model.page, TB_PAGEUP, true, 0);
            else move_to(model.pos + model.page, TB_PAGEDOWN, true, 0);
        }
        return done(0);
    }
    case WM_MOUSEMOVE_: {
        const TrackbarModel model = snapshot();
        if (!model.dragging) return done(0);
        const Geometry g = geom(model);
        const auto pt = lparam_point(lParam);
        const i32 along = (style() & TBS_VERT) ? pt.y : pt.x;
        const i32 pos = value_at(g, model, along - model.grab_offset - g.channel.left);
        if (pos != model.pos) move_to(pos, TB_THUMBTRACK, true, 0xFFFFFFFFu);
        return done(0);
    }
    case WM_LBUTTONUP_: {
        TrackbarModel model = snapshot();
        if (!model.dragging && !model.paging) return done(0);
        {
            std::lock_guard lock(g_mutex);
            auto& live = model_of(hwnd);
            live.dragging = false;
            live.paging = false;
        }
        // Measured order: TB_THUMBPOSITION (after a drag), TB_ENDTRACK, the
        // capture released and the control repainted (twice: the capture
        // change, then the released state), NM_RELEASEDCAPTURE last.
        if (model.dragging) scroll(TB_THUMBPOSITION, static_cast<u32>(model.pos));
        scroll(TB_ENDTRACK, 0);
        if (m_capture_hook && m_hwnd_mgr.get_capture() == hwnd) m_capture_hook(windowing::NULL_HWND);
        repaint_now();
        repaint_now();
        {
            NotifyScratch scratch(m.memory());
            if (scratch.base) (void)notify(scratch.base, NM_RELEASEDCAPTURE);
        }
        return done(0);
    }
    case WM_CAPTURECHANGED_: {
        std::lock_guard lock(g_mutex);
        auto& live = model_of(hwnd);
        live.dragging = false;
        live.paging = false;
        return done(0);
    }
    default:
        break;
    }

    if (!((msg >= TBM_GETPOS && msg <= TBM_SETPOSNOTIFY) || msg == TBM_SETUNICODEFORMAT ||
          msg == TBM_GETUNICODEFORMAT)) {
        return false;
    }
    const bool redraw_flag = wParam != 0;
    const u32 st = style();
    u64 result = 0;
    bool repaint = false;
    bool notify_position = false;
    {
        std::unique_lock lock(g_mutex);
        auto& model = model_of(hwnd);
        const auto lparam_i32 = static_cast<i32>(static_cast<u32>(lParam));
        switch (msg) {
        case TBM_GETPOS: result = static_cast<u32>(model.pos); break;
        case TBM_GETRANGEMIN: result = static_cast<u32>(model.min); break;
        case TBM_GETRANGEMAX: result = static_cast<u32>(model.max); break;
        case TBM_SETPOS: case TBM_SETPOSNOTIFY: {
            i32 pos = lparam_i32;
            if (pos > model.max) pos = model.max;
            if (pos < model.min) pos = model.min;
            model.pos = pos;
            repaint = msg == TBM_SETPOSNOTIFY || redraw_flag;
            // Measured: TBM_SETPOSNOTIFY reports with WM_HSCROLL(TB_ENDTRACK, pos).
            notify_position = msg == TBM_SETPOSNOTIFY;
            break;
        }
        case TBM_SETRANGE:
            model.min = static_cast<i16>(lParam & 0xFFFF);
            model.max = static_cast<i16>((lParam >> 16) & 0xFFFF);
            clamp_after_range(model, st);
            repaint = redraw_flag;
            break;
        case TBM_SETRANGEMIN:
            model.min = lparam_i32;
            clamp_after_range(model, st);
            repaint = redraw_flag;
            break;
        case TBM_SETRANGEMAX:
            model.max = lparam_i32;
            clamp_after_range(model, st);
            repaint = redraw_flag;
            break;
        case TBM_SETPAGESIZE: result = static_cast<u32>(model.page); model.page = lparam_i32; break;
        case TBM_GETPAGESIZE: result = static_cast<u32>(model.page); break;
        case TBM_SETLINESIZE: result = static_cast<u32>(model.line); model.line = lparam_i32; break;
        case TBM_GETLINESIZE: result = static_cast<u32>(model.line); break;
        case TBM_SETTIC:
            // Measured: TRUE inside [min, max] (duplicates kept), FALSE
            // outside; stored even with TBS_NOTICKS.
            if (lparam_i32 < model.min || lparam_i32 > model.max) break;
            model.ticks.push_back(lparam_i32);
            result = 1;
            repaint = true;
            break;
        case TBM_SETTICFREQ:
            model.freq = std::max(static_cast<i32>(wParam), 1);
            if (st & TBS_AUTOTICKS) auto_ticks(model);
            repaint = true;
            break;
        case TBM_CLEARTICS: model.ticks.clear(); repaint = redraw_flag; break;
        case TBM_GETNUMTICS: result = static_cast<u32>(num_tics(st, model)); break;
        case TBM_GETTIC: {
            const i64 i = static_cast<i64>(wParam);
            result = (i >= 0 && i < static_cast<i64>(model.ticks.size()))
                         ? static_cast<u32>(model.ticks[static_cast<usize>(i)])
                         : 0xFFFFFFFFu;
            break;
        }
        case TBM_GETTICPOS: {
            const i64 i = static_cast<i64>(wParam);
            if (i < 0 || i >= static_cast<i64>(model.ticks.size())) { result = 0xFFFFFFFFu; break; }
            i32 cx = 0, cy = 0;
            lock.unlock();
            client(cx, cy);
            lock.lock();
            auto& live = model_of(hwnd);
            const Geometry g = geometry(st, cx, cy, live);
            result = static_cast<u32>(tick_position(g, live, live.ticks[static_cast<usize>(i)]));
            break;
        }
        case TBM_GETPTICS: {
            // The control's own array of TBM_SETTIC positions (NULL when none).
            if (model.ticks.empty()) break;
            const u32 bytes = static_cast<u32>(model.ticks.size()) * 4;
            if (!model.ptics) {
                model.ptics = m.memory().map_first_fit(0x10800000, 0x10000 * 4 + 4096, MemoryProtection::ReadWrite);
            }
            if (!model.ptics) break;
            for (u32 i = 0; i < bytes / 4; ++i) (void)m.write_u32(model.ptics + i * 4, static_cast<u32>(model.ticks[i]));
            result = model.ptics;
            break;
        }
        case TBM_SETSEL:
            if (st & TBS_ENABLESELRANGE) {
                set_selection(model, static_cast<i16>(lParam & 0xFFFF), static_cast<i16>((lParam >> 16) & 0xFFFF));
                repaint = redraw_flag;
            }
            break;
        case TBM_SETSELSTART:
            if (st & TBS_ENABLESELRANGE) {
                set_selection(model, lparam_i32, model.sel_end);
                repaint = redraw_flag;
            }
            break;
        case TBM_SETSELEND:
            if (st & TBS_ENABLESELRANGE) {
                set_selection(model, model.sel_start, lparam_i32);
                repaint = redraw_flag;
            }
            break;
        case TBM_GETSELSTART: result = static_cast<u32>(model.sel_start); break;
        case TBM_GETSELEND: result = static_cast<u32>(model.sel_end); break;
        case TBM_CLEARSEL: model.sel_start = model.sel_end = -1; repaint = redraw_flag; break;
        case TBM_SETTHUMBLENGTH:
            // Only with TBS_FIXEDLENGTH (measured: ignored otherwise, 0).
            if (st & TBS_FIXEDLENGTH) {
                model.fixed_length = static_cast<i32>(wParam);
                repaint = true;
            }
            break;
        case TBM_GETTHUMBLENGTH: case TBM_GETTHUMBRECT: case TBM_GETCHANNELRECT: {
            i32 cx = 0, cy = 0;
            lock.unlock();
            client(cx, cy);
            lock.lock();
            const Geometry g = geometry(st, cx, cy, model_of(hwnd));
            if (msg == TBM_GETTHUMBLENGTH) {
                result = static_cast<u32>(g.length);
            } else if (lParam != 0) {
                put_rect(m, static_cast<GuestAddr>(lParam), msg == TBM_GETTHUMBRECT ? g.thumb : g.channel);
            }
            break;
        }
        case TBM_SETTOOLTIPS: model.tooltips = wParam; break;
        case TBM_GETTOOLTIPS: result = model.tooltips; break;
        case TBM_SETTIPSIDE: result = model.tip_side; model.tip_side = static_cast<u32>(wParam); break;
        case TBM_SETBUDDY: {
            u64& slot = wParam ? model.buddy_left : model.buddy_right;
            result = slot;
            slot = lParam;
            break;
        }
        case TBM_GETBUDDY: result = wParam ? model.buddy_left : model.buddy_right; break;
        case TBM_SETUNICODEFORMAT: result = model.unicode ? 1 : 0; model.unicode = wParam != 0; break;
        case TBM_GETUNICODEFORMAT: result = model.unicode ? 1 : 0; break;
        default: break;
        }
    }
    if (msg == TBM_SETBUDDY && lParam != 0) trackbar_place_buddies(hwnd);
    if (repaint) invalidate();
    if (notify_position) {
        const TrackbarModel model = snapshot();
        scroll(TB_ENDTRACK, static_cast<u32>(model.pos));
    }
    return done(result);
}

void MessageSendManager::trackbar_place_buddies(windowing::HWND hwnd) {
    // Measured (trackbar_ticks_redraw_probe "buddy*"): a horizontal
    // trackbar's left buddy ends 2 pixels before it and its right buddy
    // starts 2 pixels after it; both are centred on the channel's centre
    // line, in the parent's client coordinates.
    const auto* win = window_data(hwnd);
    if (!win) return;
    TrackbarModel model;
    {
        std::lock_guard lock(g_mutex);
        model = model_of(hwnd);
    }
    const i32 cx = win->client_rect.right - win->client_rect.left;
    const i32 cy = win->client_rect.bottom - win->client_rect.top;
    const Geometry g = geometry(win->style, cx, cy, model);
    const bool vert = (win->style & TBS_VERT) != 0;
    const i32 centre = (g.channel.top + g.channel.bottom) / 2;
    const windowing::Rect r = win->rect;
    constexpr u32 SWP_NOSIZE = 0x1, SWP_NOZORDER = 0x4, SWP_NOACTIVATE = 0x10;
    for (const bool left : {true, false}) {
        const u64 buddy = left ? model.buddy_left : model.buddy_right;
        const auto* b = buddy ? window_data(static_cast<windowing::HWND>(buddy)) : nullptr;
        if (!b) continue;
        const i32 bw = b->rect.right - b->rect.left, bh = b->rect.bottom - b->rect.top;
        i32 x = 0, y = 0;
        if (!vert) {
            x = left ? r.left - bw - 2 : r.right + 2;
            y = r.top + centre - bh / 2;
        } else {
            x = r.left + centre - bw / 2;
            y = left ? r.top - bh - 2 : r.bottom + 2;
        }
        if (m_window_pos_hook) {
            m_window_pos_hook(static_cast<windowing::HWND>(buddy), x, y, 0, 0,
                              SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
        }
    }
}

void MessageSendManager::trackbar_paint(Marshaler& m, windowing::HWND hwnd, u64 hdc) {
    auto* win = window_data(hwnd);
    if (!win || !m_gdi_manager || hdc == 0) return;
    auto& gdi = *m_gdi_manager;
    const u32 dc = static_cast<u32>(hdc);
    const u32 st = win->style;
    const bool enabled = win->enabled;
    const i32 cx = win->client_rect.right - win->client_rect.left;
    const i32 cy = win->client_rect.bottom - win->client_rect.top;
    const windowing::HWND parent = win->parent;
    const u64 id = win->ctrl_id;
    const bool focused = m_bridge.keyboard_focus_hwnd() == hwnd;
    TrackbarModel model;
    {
        std::lock_guard lock(g_mutex);
        model = model_of(hwnd);
    }
    // Measured order: WM_CTLCOLORSTATIC for the background, then
    // NM_CUSTOMDRAW CDDS_PREPAINT (rc empty, uItemState CDIS_FOCUS when it has
    // the focus); comctl32 v6 sends no item stages; CDDS_POSTPAINT on request.
    const u64 brush = send_message(parent, WM_CTLCOLORSTATIC_, hdc, static_cast<u64>(hwnd));
    if (!window_data(hwnd)) return;
    const bool x64 = m.cpu_is_64bit();
    const auto custom_draw = [&](u32 stage, u64 spec, const TrackRect& rc, u32 state) -> u64 {
        NotifyScratch scratch(m.memory());
        if (!scratch.base) return 0;
        const GuestAddr nm = scratch.base;
        put_ptr(m, nm, hwnd);
        put_ptr(m, nm + (x64 ? 8 : 4), id);
        (void)m.write_u32(nm + (x64 ? 16 : 8), static_cast<u32>(NM_CUSTOMDRAW));
        const u32 b = x64 ? 24 : 12;
        (void)m.write_u32(nm + b, stage);
        put_ptr(m, nm + b + (x64 ? 8 : 4), hdc);
        const u32 r = b + (x64 ? 16 : 8);
        put_rect(m, nm + r, rc);
        put_ptr(m, nm + r + 16, spec);
        (void)m.write_u32(nm + r + (x64 ? 24 : 20), state);
        put_ptr(m, nm + r + (x64 ? 32 : 24), 0);
        return send_message(parent, WM_NOTIFY_, id, nm);
    };
    const u32 state = (focused ? CDIS_FOCUS : 0u) | (enabled ? 0u : CDIS_DISABLED);
    const u64 pre = custom_draw(CDDS_PREPAINT, 0, {}, state);
    if (!window_data(hwnd)) return;
    if (!(pre & CDRF_SKIPDEFAULT)) {
        u32 back = sys_colors::get(COLOR_BTNFACE);
        if (brush != 0) (void)gdi.lookup_brush_color(static_cast<Handle>(brush), &back);
        (void)gdi.fill_rect_gdi(dc, 0, 0, cx, cy, back);
        const Geometry g = geometry(st, cx, cy, model);
        const bool vert = (st & TBS_VERT) != 0;
        const auto rotate = [&](const TrackRect& r) {
            return vert ? TrackRect{r.top, r.left, r.bottom, r.right} : r;
        };
        const auto fill = [&](const TrackRect& r, u32 color) {
            (void)gdi.fill_rect_gdi(dc, r.left, r.top, r.right, r.bottom, color);
        };
        // Item stages are a pre-v6 (classic) protocol (Learn TBCD_*).
        const bool items = !m_common_controls_v6 && (pre & CDRF_NOTIFYITEMDRAW);
        const auto item = [&](u32 part, const TrackRect& rc) -> bool {
            if (!items) return true;
            return !(custom_draw(CDDS_ITEM | CDDS_PREPAINT, part, rc, state) & CDRF_SKIPDEFAULT);
        };
        // The channel, with the selection range highlighted.
        const TrackRect channel = rotate(g.channel);
        if (item(TBCD_CHANNEL, channel)) {
            fill(channel, kChannelEdge);
            fill({channel.left + 1, channel.top + 1, channel.right - 1, channel.bottom - 1}, kChannelFill);
            if ((st & TBS_ENABLESELRANGE) && model.sel_start >= 0 && model.sel_end > model.sel_start) {
                const i32 a = tick_position(g, model, model.sel_start), z = tick_position(g, model, model.sel_end);
                fill(rotate({a, g.channel.top + 1, z, g.channel.bottom - 1}), sys_colors::get(COLOR_HIGHLIGHT));
            }
        }
        // Tick marks: the first and last always, then every TBM_SETTIC tick
        // (TBS_AUTOTICKS: every freq-th value), on the TBS_TOP / TBS_BOTTOM side.
        if (!(st & TBS_NOTICKS) && item(TBCD_TICS, rotate({0, 0, cx, cy}))) {
            // In horizontal coordinates: the thumb spans [edge, edge + length).
            const i32 edge = vert ? g.thumb.left : g.thumb.top;
            const auto tic = [&](i32 at) {
                const bool before = (st & (TBS_TOP | TBS_BOTH)) != 0;
                const bool after = (st & TBS_TOP) == 0 || (st & TBS_BOTH) != 0;
                if (after) fill(rotate({at, edge + g.length + 1, at + 1, edge + g.length + 4}), kTic);
                if (before) fill(rotate({at, edge - 7, at + 1, edge - 4}), kTic);
            };
            tic(tick_position(g, model, model.min));
            tic(tick_position(g, model, model.max));
            const i32 step = std::max(model.freq, 1);
            for (usize i = 0; i < model.ticks.size(); i += static_cast<usize>(step)) {
                tic(tick_position(g, model, model.ticks[i]));
            }
        }
        // The thumb.
        if (!(st & TBS_NOTHUMB) && item(TBCD_THUMB, g.thumb)) {
            fill(g.thumb, enabled ? kThumb : kThumbDisabled);
        }
        (void)COLOR_BTNTEXT;
        (void)COLOR_GRAYTEXT;
        if (items) (void)custom_draw(CDDS_ITEM | CDDS_POSTPAINT, 0, {}, state);
    }
    if (pre & CDRF_NOTIFYPOSTPAINT) (void)custom_draw(CDDS_POSTPAINT, 0, {}, state);
}

} // namespace vitreo::winapi::inline user32
