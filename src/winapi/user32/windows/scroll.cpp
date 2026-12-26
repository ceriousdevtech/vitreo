// SPDX-License-Identifier: LGPL-2.1-only

/// @file scroll.cpp
/// @brief Scroll bars and scrolling a window's contents.
///
/// SetScrollInfo / GetScrollInfo and the older Pos/Range pairs, plus
/// ScrollWindow and ScrollWindowEx.
///
/// A Win32 scroll bar is part of the window's non-client area and its position
/// is state the guest sets and reads; AppKit's is a view that owns its own
/// state. What is here is the Win32 model, kept whether or not anything native
/// is drawing it.
///
/// Gathered from user32_ext.cpp. Closed in both directions before moving.

#include "winapi/user32/user32_ext.hpp"
#include "winapi/user32/user32_internal.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/user32/messages/message_send.hpp"
#include "winapi/user32/messages/message_loop.hpp"
#include "winapi/user32/windows/nc_metrics.hpp"
#include "winapi/user32/painting/painting.hpp"
#include "winapi/graphics/gdi32/gdi32.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "windowing/model/hwnd_manager.hpp"
#include "core/memory/guest_memory.hpp"
#include "vitreo/result.hpp"

#include <algorithm>
#include <array>
#include <cwctype>
#include <thread>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace vitreo::winapi::inline user32 {

void User32ExtManager::impl_EnableScrollBar(Marshaler& m) {
    static std::once_flag once;
    std::call_once(once, [] {
        std::fprintf(stderr, "[vitreo] UNIMPLEMENTED user32!EnableScrollBar: per-arrow enable state and native presentation\n");
    });
    m.set_return(0u);
}

namespace {
ClipRect region_of(i32 left, i32 top, i32 right, i32 bottom) {
    ClipRect r;
    r.valid = true;
    if (left < right && top < bottom) {
        r.left = left; r.top = top; r.right = right; r.bottom = bottom;
    }
    return r;
}
ClipRect offset_region(ClipRect r, i32 dx, i32 dy) {
    if (r.is_empty()) return r;
    r.left += dx; r.right += dx; r.top += dy; r.bottom += dy;
    for (auto& part : r.rectangles) { part[0] += dx; part[2] += dx; part[1] += dy; part[3] += dy; }
    return r;
}
i32 region_type(const ClipRect& r) {
    return r.is_empty() ? 1 : r.rectangles.empty() ? 2 : 3;  // NULLREGION / SIMPLEREGION / COMPLEXREGION
}
bool read_rect(Marshaler& m, GuestAddr at, windowing::Rect& out) {
    return at != 0 && m.memory().read_bytes(at, reinterpret_cast<u8*>(&out), sizeof(out)).is_ok();
}
} // namespace

i32 User32ExtManager::scroll_window(windowing::HWND hwnd, i32 dx, i32 dy, const windowing::Rect* scroll,
                                    const windowing::Rect* clip, ClipRect& update, u32 flags,
                                    bool offset_invalid) {
    // The body ScrollWindowEx and ScrollWindow share. Returns the region type
    // and leaves the region the scroll invalidated (or would invalidate) in
    // @p update, client coordinates. Measured on Windows 11
    // (wine_staples_ui_probe scrollwindowex, x86 = x64):
    //  * the scrolled area R is prcScroll (NULL: the client area; an empty or
    //    inverted rectangle scrolls nothing) intersected with prcClip and the
    //    client area; bits move only inside R (rect_inval, clip_inval,
    //    rect_clip_inval), and what R does not refill is the update region:
    //    R minus R offset by (dx, dy) (up10, diag_inval COMPLEXREGION);
    //  * the window's pending update region inside R counts too, at its old
    //    place and offset by (dx, dy) (pre_inval_noflags / pre_inval_rect);
    //  * with WS_CLIPCHILDREN, the parts of R under visible children are
    //    invalid sources: they are invalidated where they land
    //    (clipchildren_inval [30,20,50,30]);
    //  * SW_INVALIDATE adds the region to the update region, marked for
    //    erasing when SW_ERASE is also given -- WM_ERASEBKGND comes from
    //    BeginPaint, not from the call (right10_inval_erase erase=0, then
    //    beginpaint erase_msgs=1); SW_ERASE alone invalidates nothing
    //    (erase_only upd=1); unknown flag bits are ignored;
    //  * SW_SCROLLCHILDREN moves every child whose rectangle meets prcScroll
    //    (or the client area) by (dx, dy), clip rectangle or not
    //    (children_scroll_clip), and moves the caret when it lies there
    //    (caret_children / caret_children_outside);
    //  * a hidden window scrolls nothing: NULLREGION (hidden_inval);
    //  * SW_SMOOTHSCROLL takes HIWORD(flags) milliseconds (200 when 0),
    //    erases the whole client area once, then scrolls one pixel per step;
    //    each SW_INVALIDATE | SW_ERASE step erases the region invalidated so
    //    far, and without SW_INVALIDATE the region reported is the last
    //    step's (smooth200, smooth0, smooth50_*).
    constexpr u32 SW_SCROLLCHILDREN = 0x0001, SW_INVALIDATE = 0x0002, SW_ERASE = 0x0004,
                  SW_SMOOTHSCROLL = 0x0010;
    update = region_of(0, 0, 0, 0);
    const windowing::WindowData* win = m_hwnd_mgr.find(hwnd);
    if (win == nullptr) return 1;
    if (m_paint_mgr != nullptr && !m_paint_mgr->paints_visible(hwnd)) return 1;
    const i32 cw = win->client_rect.width(), ch = win->client_rect.height();
    const ClipRect client = region_of(0, 0, cw, ch);
    const ClipRect area = scroll != nullptr
        ? ClipRect::combine(region_of(scroll->left, scroll->top, scroll->right, scroll->bottom), client, 1)
        : client;
    const ClipRect clip_area = clip != nullptr
        ? ClipRect::combine(region_of(clip->left, clip->top, clip->right, clip->bottom), client, 1)
        : client;
    const ClipRect r = ClipRect::combine(area, clip_area, 1);
    const bool invalidate = (flags & SW_INVALIDATE) != 0;
    const bool erase = invalidate && (flags & SW_ERASE) != 0;

    const auto invalidate_region = [&](const ClipRect& region, bool with_erase) {
        if (region.is_empty() || m_paint_mgr == nullptr || m_gdi_mgr == nullptr) return;
        const Handle rgn = m_gdi_mgr->create_rect_rgn(0, 0, 0, 0);
        (void)m_gdi_mgr->set_region(rgn, region);
        (void)m_paint_mgr->invalidate_rgn(hwnd, rgn, with_erase);
        (void)m_gdi_mgr->delete_object(rgn);
    };
    const auto send_erase = [&](const ClipRect& region) {
        if (m_gdi_mgr == nullptr || m_msgsend_mgr == nullptr || region.is_empty()) return;
        const Handle dc = m_gdi_mgr->get_dc(hwnd);
        m_gdi_mgr->set_dc_paint_region(dc, region);
        (void)m_msgsend_mgr->send_message(hwnd, windowing::WM::ERASEBKGND, dc, 0);
        (void)m_gdi_mgr->release_dc(hwnd, dc);
    };
    // What one step of (sx, sy) leaves to repaint, before any pixel moves.
    const auto step_region = [&](i32 sx, i32 sy) {
        ClipRect out = ClipRect::combine(r, offset_region(r, sx, sy), 4);
        if (offset_invalid && m_paint_mgr != nullptr) {
            ClipRect pending{};
            if (m_paint_mgr->get_update_region(hwnd, pending, false) > 1) {
                const ClipRect inside = ClipRect::combine(pending, r, 1);
                const ClipRect moved = ClipRect::combine(offset_region(inside, sx, sy), r, 1);
                out = ClipRect::combine(out, ClipRect::combine(inside, moved, 2), 2);
            }
        }
        if ((flags & SW_SCROLLCHILDREN) == 0 && (win->style & windowing::WS::CLIPCHILDREN) != 0) {
            for (const windowing::HWND child : m_hwnd_mgr.enum_children(hwnd)) {
                const windowing::WindowData* c = m_hwnd_mgr.find(child);
                if (c == nullptr || !c->visible) continue;
                const windowing::Rect cr = client_rect_of_child(child);
                const ClipRect under = ClipRect::combine(region_of(cr.left, cr.top, cr.right, cr.bottom), r, 1);
                ClipRect landed = ClipRect::combine(offset_region(under, sx, sy), r, 1);
                landed = ClipRect::combine(landed, under, 4);
                out = ClipRect::combine(out, landed, 2);
            }
        }
        return out;
    };

    if (!r.is_empty() && (dx != 0 || dy != 0)) {
        if ((flags & SW_SMOOTHSCROLL) != 0) {
            u32 duration = flags >> 16;
            if (duration == 0) duration = 200;
            send_erase(client);
            const i32 steps = std::max(std::abs(dx), std::abs(dy));
            ClipRect total = region_of(0, 0, 0, 0);
            i32 done_x = 0, done_y = 0;
            const auto t0 = std::chrono::steady_clock::now();
            for (i32 k = 1; k <= steps; ++k) {
                const i32 tx = static_cast<i32>(static_cast<i64>(dx) * k / steps);
                const i32 ty = static_cast<i32>(static_cast<i64>(dy) * k / steps);
                const i32 sx = tx - done_x, sy = ty - done_y;
                done_x = tx;
                done_y = ty;
                const ClipRect step = step_region(sx, sy);
                if (m_gdi_mgr != nullptr) {
                    (void)m_gdi_mgr->scroll_window_surface(hwnd, sx, sy, r.left, r.top, r.right, r.bottom);
                    m_gdi_mgr->flush_window(hwnd);
                }
                total = ClipRect::combine(total, step, 2);
                update = invalidate ? total : step;
                if (invalidate) invalidate_region(step, erase);
                if (erase) send_erase(total);
                std::this_thread::sleep_until(t0 + std::chrono::milliseconds(
                    static_cast<i64>(duration) * k / steps));
            }
        } else {
            update = step_region(dx, dy);
            if (m_gdi_mgr != nullptr) {
                (void)m_gdi_mgr->scroll_window_surface(hwnd, dx, dy, r.left, r.top, r.right, r.bottom);
                m_gdi_mgr->flush_window(hwnd);
            }
            if (invalidate) invalidate_region(update, erase);
        }
    }

    if ((flags & SW_SCROLLCHILDREN) != 0) {
        for (const windowing::HWND child : m_hwnd_mgr.enum_children(hwnd)) {
            const windowing::Rect cr = client_rect_of_child(child);
            const bool meets = cr.left < area.right && cr.right > area.left &&
                               cr.top < area.bottom && cr.bottom > area.top && !area.is_empty();
            if (!meets) continue;
            if (dx == 0 && dy == 0) {
                // Learn: WM_MOVE goes to every such child even when it does
                // not move.
                if (m_msgsend_mgr != nullptr) {
                    const u64 lp = (static_cast<u64>(static_cast<u16>(cr.top)) << 16) |
                                   static_cast<u16>(cr.left);
                    (void)m_msgsend_mgr->send_message(child, windowing::WM::MOVE, 0, lp);
                }
                continue;
            }
            constexpr u32 kSwpNoSizeNoZOrderNoActivate = 0x0001 | 0x0004 | 0x0010;
            (void)apply_set_window_pos(child, windowing::NULL_HWND, cr.left + dx, cr.top + dy, 0, 0,
                                       kSwpNoSizeNoZOrderNoActivate);
        }
        std::lock_guard lock(m_caret_mutex);
        for (auto& [thread, caret] : m_carets) {
            (void)thread;
            if (caret.hwnd != hwnd) continue;
            const bool meets = caret.x < area.right && caret.x + std::max(caret.width, 1) > area.left &&
                               caret.y < area.bottom && caret.y + std::max(caret.height, 1) > area.top &&
                               !area.is_empty();
            if (meets) {
                caret.x += dx;
                caret.y += dy;
            }
        }
    }
    return region_type(update);
}

windowing::Rect User32ExtManager::client_rect_of_child(windowing::HWND child) const {
    // A child's rectangle is kept in its parent's client coordinates.
    const windowing::WindowData* c = m_hwnd_mgr.find(child);
    return c != nullptr ? c->rect : windowing::Rect{};
}

void User32ExtManager::impl_ScrollWindowEx(Marshaler& m) {
    // int ScrollWindowEx(HWND, int dx, int dy, const RECT* prcScroll,
    // const RECT* prcClip, HRGN hrgnUpdate, LPRECT prcUpdate, UINT flags).
    // Learn: SIMPLEREGION / COMPLEXREGION / NULLREGION, ERROR on failure;
    // client coordinates throughout. A bad window: ERROR /
    // ERROR_INVALID_WINDOW_HANDLE; a bad hrgnUpdate: ERROR /
    // ERROR_INVALID_HANDLE (bad_hwnd, bad_hrgn); success leaves the last
    // error alone. hrgnUpdate and prcUpdate receive the region whether or not
    // SW_INVALIDATE applied it (up10_noflags rc=0,190,200,200; empty: 0,0,0,0).
    const auto hwnd = static_cast<windowing::HWND>(m.arg(0));
    const i32 dx = static_cast<i32>(m.arg32(1));
    const i32 dy = static_cast<i32>(m.arg32(2));
    const GuestAddr scroll_ptr = m.arg_ptr(3);
    const GuestAddr clip_ptr = m.arg_ptr(4);
    const auto hrgn = static_cast<Handle>(m.arg(5));
    const GuestAddr update_ptr = m.arg_ptr(6);
    const u32 flags = m.arg32(7);
    if (hwnd == windowing::NULL_HWND || !m_hwnd_mgr.is_valid(hwnd)) {
        set_last_error(error_codes::ERROR_INVALID_WINDOW_HANDLE);
        m.set_return(0u);
        return;
    }
    ClipRect probe{};
    if (hrgn != 0 && (m_gdi_mgr == nullptr || !m_gdi_mgr->get_region_rect(hrgn, probe))) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0u);
        return;
    }
    windowing::Rect scroll{}, clip{};
    const bool has_scroll = read_rect(m, scroll_ptr, scroll);
    const bool has_clip = read_rect(m, clip_ptr, clip);
    ClipRect update{};
    const i32 type = scroll_window(hwnd, dx, dy, has_scroll ? &scroll : nullptr,
                                   has_clip ? &clip : nullptr, update, flags, true);
    if (hrgn != 0) (void)m_gdi_mgr->set_region(hrgn, update);
    if (update_ptr != 0) {
        const bool empty = update.is_empty();
        const std::array<i32, 4> box{empty ? 0 : update.left, empty ? 0 : update.top,
                                     empty ? 0 : update.right, empty ? 0 : update.bottom};
        (void)m.memory().write_bytes(update_ptr, reinterpret_cast<const u8*>(box.data()), sizeof(box));
    }
    VITREO_TRACE("[u32ext] ScrollWindowEx hwnd=0x%x dx=%d dy=%d flags=0x%x -> %d\n", hwnd, dx, dy,
                 flags, type);
    m.set_return(static_cast<u32>(type));
}

void User32ExtManager::impl_ScrollWindow(Marshaler& m) {
    // BOOL ScrollWindow(HWND, int XAmount, int YAmount, const RECT* lpRect,
    // const RECT* lpClipRect). Learn: the uncovered area joins the update
    // region; with lpRect NULL the child windows and the invalid areas are
    // offset too and the caret follows, with lpRect set neither happens.
    // ScrollWindowEx's body with SW_INVALIDATE | SW_ERASE, plus
    // SW_SCROLLCHILDREN for a NULL lpRect (scrollwindow_null moves all three
    // children; scrollwindow_rect none; scrollwindow_clip all three).
    constexpr u32 SW_SCROLLCHILDREN = 0x0001, SW_INVALIDATE = 0x0002, SW_ERASE = 0x0004;
    const auto hwnd = static_cast<windowing::HWND>(m.arg(0));
    const i32 dx = static_cast<i32>(m.arg32(1));
    const i32 dy = static_cast<i32>(m.arg32(2));
    if (hwnd == windowing::NULL_HWND || !m_hwnd_mgr.is_valid(hwnd)) {
        set_last_error(error_codes::ERROR_INVALID_WINDOW_HANDLE);
        m.set_return(0u);
        return;
    }
    windowing::Rect scroll{}, clip{};
    const bool has_scroll = read_rect(m, m.arg_ptr(3), scroll);
    const bool has_clip = read_rect(m, m.arg_ptr(4), clip);
    ClipRect update{};
    (void)scroll_window(hwnd, dx, dy, has_scroll ? &scroll : nullptr, has_clip ? &clip : nullptr,
                        update, SW_INVALIDATE | SW_ERASE | (has_scroll ? 0u : SW_SCROLLCHILDREN),
                        !has_scroll);
    VITREO_TRACE("[u32ext] ScrollWindow hwnd=0x%x dx=%d dy=%d -> TRUE\n", hwnd, dx, dy);
    m.set_return(1u);
}


namespace {
enum class ScrollPart : u32 {
    LineFirst = 0, LineLast = 1, PageFirst = 2, PageLast = 3,
    ThumbPosition = 4, ThumbTrack = 5, End = 8, None,
};

i64 round_scroll_ratio(i64 value, i64 multiplier, i64 divisor) noexcept {
    return (value * multiplier + divisor / 2) / divisor;
}

bool scroll_rect_contains(const windowing::Rect& rect, windowing::Point point) noexcept {
    return point.x >= rect.left && point.x < rect.right &&
           point.y >= rect.top && point.y < rect.bottom;
}

struct NcScrollGeometry {
    windowing::Rect bounds;
    bool vertical = false;
    bool mirrored = false;
    i32 line = 0;
    i32 travel = 0;
    i32 thumb_first = 0;
    i32 thumb_size = 0;
    i64 span = 0;
    i32 minimum = 0;

    NcScrollGeometry(windowing::Rect bounds_in, bool vertical_in,
                     bool mirrored_in, const windowing::ScrollBarState& state)
        : bounds(bounds_in), vertical(vertical_in), mirrored(mirrored_in),
          minimum(state.minimum) {
        const i32 length = vertical ? bounds.height() : bounds.width();
        line = std::clamp(length / 2, 0, nc_metrics::kScrollBar);
        const i32 track = std::max(0, length - 2 * line);
        const i64 count = std::max<i64>(1, static_cast<i64>(state.maximum) - state.minimum + 1);
        const i64 page = std::min<i64>(state.page, count);
        span = std::max<i64>(0, count - std::max<i64>(1, page));
        constexpr i32 minimum_thumb = 8;
        thumb_size = std::min(track, page == 0 ? nc_metrics::kScrollBar
            : std::max(minimum_thumb, static_cast<i32>(round_scroll_ratio(page, track, count))));
        travel = track - thumb_size;
        thumb_first = line;
        if (span > 0) {
            thumb_first += static_cast<i32>(round_scroll_ratio(
                std::clamp<i64>(static_cast<i64>(state.position) - minimum, 0, span), travel, span));
        }
    }

    [[nodiscard]] i32 axis(windowing::Point point) const noexcept {
        if (vertical) return point.y - bounds.top;
        return mirrored ? bounds.right - 1 - point.x : point.x - bounds.left;
    }

    [[nodiscard]] ScrollPart part(windowing::Point point) const noexcept {
        if (!scroll_rect_contains(bounds, point)) return ScrollPart::None;
        const i32 position = axis(point);
        if (position < line) return ScrollPart::LineFirst;
        if (position >= (vertical ? bounds.height() : bounds.width()) - line)
            return ScrollPart::LineLast;
        if (position < thumb_first) return ScrollPart::PageFirst;
        if (position >= thumb_first + thumb_size) return ScrollPart::PageLast;
        return ScrollPart::ThumbTrack;
    }

    [[nodiscard]] i32 dragged(windowing::Point point, i32 grip, i32 fallback) const noexcept {
        // Windows extends the drag rectangle by eight scrollbar widths
        // across the bar and two arrow lengths along it.
        auto drag = bounds;
        const i32 across = (vertical ? bounds.width() : bounds.height()) * 8;
        const i32 along = line * 2;
        drag.left -= vertical ? across : along;
        drag.right += vertical ? across : along;
        drag.top -= vertical ? along : across;
        drag.bottom += vertical ? along : across;
        if (travel == 0 || !scroll_rect_contains(drag, point)) return fallback;
        const i32 offset = std::clamp(axis(point) - grip - line, 0, travel);
        return static_cast<i32>(minimum + round_scroll_ratio(offset, span, travel));
    }
};

windowing::Rect scroll_bounds(windowing::HwndManager& manager, windowing::HWND hwnd,
                              const windowing::WindowData& window, bool vertical) {
    const auto origin = client_origin_to_desktop(manager, hwnd);
    const i32 right = origin.x + window.client_rect.width();
    const i32 bottom = origin.y + window.client_rect.height();
    if (vertical) {
        const i32 left = nc_metrics::vscroll_on_left(window.ex_style)
            ? origin.x - nc_metrics::kScrollBar : right;
        return {left, origin.y, left + nc_metrics::kScrollBar, bottom};
    }
    return {origin.x, bottom, right, bottom + nc_metrics::kScrollBar};
}

void clamp_scroll(windowing::ScrollBarState& s) {
    if (s.maximum < s.minimum) s.maximum = s.minimum;
    const i64 count = static_cast<i64>(s.maximum) - s.minimum + 1;
    s.page = static_cast<u32>(std::min<i64>(s.page, count));
    const i64 limit = static_cast<i64>(s.maximum) - std::max<i64>(s.page - (s.page != 0), 0);
    s.position = static_cast<i32>(std::clamp<i64>(s.position, s.minimum, limit));
}
void sync_scroll(User32ExtManager& manager, windowing::User32Host& host,
                 windowing::HwndManager& windows, u32 hwnd, u32 bar,
                 windowing::ScrollBarState state, bool redraw) {
    auto* window = windows.find(hwnd);
    if (!window) return;
    const u32 bit = bar ? windowing::WS::VSCROLL : windowing::WS::HSCROLL;
    u32 previous=0;
    const auto geometry=windows.update_geometry(hwnd,[&](auto& data) {
        previous=data.style;data.style=state.visible?previous|bit:previous&~bit;
    });
    if(!geometry)return;
    host.update_window_scrollbar(hwnd,bar,state,redraw);
    if(geometry->style!=previous)
        (void)manager.apply_set_window_pos(hwnd, 0, 0, 0, 0, 0, 0x37); // frame changed, no move/size/z/activate
}
windowing::ScrollBarState* scroll_state(windowing::HwndManager& manager, u32 hwnd, u32 bar) {
    auto* window = manager.find(hwnd);
    if (!window || bar > 1) return nullptr;
    auto& s = window->scroll_bars[bar];
    if (!s.initialized) {
        s.initialized = true;
        s.visible = (window->style & (bar ? 0x00200000 : 0x00100000)) != 0;
    }
    return &s;
}
}

void User32ExtManager::track_nc_scroll(windowing::HWND hwnd, bool vertical,
                                       windowing::Point pressed) {
    using Clock = std::chrono::steady_clock;
    using namespace std::chrono_literals;
    constexpr u32 wm_hscroll = 0x0114, wm_vscroll = 0x0115;
    constexpr i32 msgf_scrollbar = 5;
    const u32 bar = vertical ? 1 : 0;
    const auto state = [&]() -> windowing::ScrollBarState* {
        return scroll_state(m_hwnd_mgr, hwnd, bar);
    };
    const auto geometry = [&]() -> std::optional<NcScrollGeometry> {
        const auto* window = m_hwnd_mgr.find(hwnd);
        const auto* scroll = state();
        if (!window || !scroll || !scroll->visible || !scroll->enabled) return std::nullopt;
        return NcScrollGeometry{scroll_bounds(m_hwnd_mgr, hwnd, *window, vertical), vertical,
                                (window->ex_style & nc_metrics::kWsExLayoutRtl) != 0, *scroll};
    };
    const auto initial = geometry();
    if (!initial || m_msgloop_mgr == nullptr || m_msgsend_mgr == nullptr) return;
    const ScrollPart part = initial->part(pressed);
    if (part == ScrollPart::None) return;

    const auto send_scroll = [&](ScrollPart code, i32 position = 0) {
        if (!m_hwnd_mgr.is_valid(hwnd)) return;
        const u64 wparam = static_cast<u32>(code) | (static_cast<u64>(static_cast<u16>(position)) << 16);
        (void)m_msgsend_mgr->send_message(hwnd, vertical ? wm_vscroll : wm_hscroll, wparam, 0);
    };
    const bool thumb = part == ScrollPart::ThumbTrack;
    // GetScrollBarInfo reports the held arrow button or page region as
    // STATE_SYSTEM_PRESSED until the button is released.
    const u32 pressed_index = part == ScrollPart::LineFirst ? 1u : part == ScrollPart::PageFirst ? 2u
        : part == ScrollPart::PageLast ? 4u : part == ScrollPart::LineLast ? 5u : 0u;
    {
        std::lock_guard lock(m_scroll_pressed_mutex);
        m_scroll_pressed = ScrollPressed{hwnd, bar, pressed_index};
    }
    struct ClearPressed {
        User32ExtManager& self;
        ~ClearPressed() {
            std::lock_guard lock(self.m_scroll_pressed_mutex);
            self.m_scroll_pressed = ScrollPressed{};
        }
    } clear_pressed{*this};
    const i32 start_position = state()->position;
    i32 track_position = thumb ? start_position : 0;
    state()->track_position = track_position;
    set_queue_mouse_capture(hwnd);
    if (m_hwnd_mgr.get_capture() != hwnd) return;
    send_scroll(part, track_position);
    if (thumb && m_hwnd_mgr.get_capture() == hwnd) set_queue_mouse_capture(hwnd, true);

    const i32 grip = initial->axis(pressed) - initial->thumb_first;
    windowing::Point pointer = pressed;
    auto repeat = Clock::now() + 400ms;
    bool released = false;
    while (m_hwnd_mgr.get_capture() == hwnd && m_hwnd_mgr.is_valid(hwnd)) {
        windowing::MSG msg{};
        const auto deadline = thumb ? Clock::time_point::max() : repeat;
        if (!m_msgloop_mgr->get_message(msg, 0, 0, 0, deadline, hwnd)) {
            if (msg.message == windowing::WM::QUIT) {
                if (!m_queue.shutdown_requested()) {
                    m_queue.post_quit(static_cast<int>(msg.wParam),
                                      ThreadManager::get_current_thread_id_static());
                }
                break;
            }
            if (!thumb && m_hwnd_mgr.get_capture() == hwnd) {
                if (const auto current = geometry(); current && current->part(pointer) == part) {
                    send_scroll(part);
                }
                repeat = Clock::now() + 62500us;
            }
            continue;
        }
        if (call_msg_filter(msg, msgf_scrollbar)) continue;
        if (msg.message == windowing::WM::LBUTTONUP) {
            released = true;
            break;
        }
        if (msg.message == windowing::WM::MOUSEMOVE) {
            pointer = msg.pt;
            if (!thumb) continue;
            const i32 new_position = initial->dragged(pointer, grip, start_position);
            if (new_position != track_position) {
                track_position = new_position;
                if (auto* scroll = state()) scroll->track_position = track_position;
                send_scroll(ScrollPart::ThumbTrack, track_position);
            }
        } else {
            (void)m_msgloop_mgr->translate_message(msg);
            (void)m_msgloop_mgr->dispatch_message(msg);
        }
    }
    const bool still_captured = m_hwnd_mgr.get_capture() == hwnd;
    if (still_captured) set_queue_mouse_capture(windowing::NULL_HWND);
    if (thumb && (released || !still_captured)) {
        send_scroll(ScrollPart::ThumbPosition, released ? track_position : start_position);
    }
    send_scroll(ScrollPart::End);
}

void User32ExtManager::impl_GetScrollBarInfo(Marshaler& m) {
    // BOOL GetScrollBarInfo(HWND, LONG idObject, PSCROLLBARINFO psbi).
    // Learn: OBJID_VSCROLL / OBJID_HSCROLL describe the window's own bars;
    // OBJID_CLIENT a scroll bar control, or any other window through
    // SBM_GETSCROLLBARINFO (the message's result is returned). SCROLLBARINFO
    // is 60 bytes on x86 and x64: cbSize, rcScrollBar (screen), dxyLineButton,
    // xyThumbTop, xyThumbBottom (from the bar's top or left edge), reserved,
    // rgstate[6]. Measured on Windows 11 (wine_staples_ui_probe
    // getscrollbarinfo, x86 = x64):
    //  * a bad or NULL hwnd: ERROR_INVALID_WINDOW_HANDLE; NULL psbi:
    //    ERROR_NOACCESS; cbSize != 60 or another idObject:
    //    ERROR_INVALID_PARAMETER; nothing is written on failure;
    //  * success leaves the last error untouched;
    //  * a bar the window does not have (no WS_VSCROLL, ShowScrollBar FALSE):
    //    TRUE with an empty rectangle and rgstate[0] STATE_SYSTEM_INVISIBLE;
    //    a bar with no room in the window: rgstate[0] STATE_SYSTEM_OFFSCREEN;
    //  * a disabled bar: STATE_SYSTEM_UNAVAILABLE on every part but the thumb;
    //    an enabled one marks an empty page region STATE_SYSTEM_INVISIBLE;
    //  * a bar too short for the minimum thumb centres an 8-pixel thumb
    //    (tiny_v: 21-pixel bar, line 10, thumb 6..14).
    constexpr i32 kObjIdClient = -4, kObjIdVScroll = -5, kObjIdHScroll = -6;
    constexpr u32 kInvisible = 0x8000, kOffscreen = 0x10000, kUnavailable = 0x1, kPressed = 0x8;
    constexpr u32 kSbmGetScrollBarInfo = 0x00EB;
    constexpr u32 kSize = 60;
    const auto hwnd = static_cast<windowing::HWND>(m.arg(0));
    const i32 id = static_cast<i32>(m.arg32(1));
    const GuestAddr info = m.arg_ptr(2);
    const windowing::WindowData* window = m_hwnd_mgr.find(hwnd);
    if (hwnd == windowing::NULL_HWND || window == nullptr) {
        set_last_error(error_codes::ERROR_INVALID_WINDOW_HANDLE);
        m.set_return(0u);
        return;
    }
    if (info == 0) {
        set_last_error(error_codes::ERROR_NOACCESS);
        m.set_return(0u);
        return;
    }
    const auto cb = m.read_u32(info);
    if (!cb.is_ok()) {
        set_last_error(error_codes::ERROR_NOACCESS);
        m.set_return(0u);
        return;
    }
    if (cb.value() != kSize || (id != kObjIdClient && id != kObjIdVScroll && id != kObjIdHScroll)) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0u);
        return;
    }
    if (id == kObjIdClient) {
        std::wstring cls = window->control_class_name();
        for (auto& ch : cls) ch = static_cast<wchar_t>(std::towlower(ch));
        if (cls == L"scrollbar") {
            // SB_CTL state is not modelled (GetScrollInfo / SetScrollInfo
            // fail the same way), so the control's geometry is unknown.
            static std::once_flag once;
            std::call_once(once, [] {
                std::fprintf(stderr, "[vitreo] UNIMPLEMENTED user32!GetScrollBarInfo: OBJID_CLIENT on a scroll bar control (SB_CTL)\n");
            });
            set_last_error(error_codes::ERROR_CALL_NOT_IMPLEMENTED);
            m.set_return(0u);
            return;
        }
        // "objid_client ret=77": the procedure's answer is the result.
        const u64 result = m_msgsend_mgr != nullptr
            ? m_msgsend_mgr->send_message(hwnd, kSbmGetScrollBarInfo, 0, info) : 0;
        m.set_return(m.cpu_is_64bit() ? result : static_cast<u32>(result));
        return;
    }
    const bool vertical = id == kObjIdVScroll;
    const u32 bar = vertical ? 1u : 0u;
    std::array<u32, 6> state{};
    windowing::Rect rect{};
    i32 line = 0, thumb_top = 0, thumb_bottom = 0;
    const windowing::ScrollBarState* sb = scroll_state(m_hwnd_mgr, hwnd, bar);
    const u32 style_bit = vertical ? windowing::WS::VSCROLL : windowing::WS::HSCROLL;
    if (sb == nullptr || !sb->visible || (window->style & style_bit) == 0) {
        state[0] = kInvisible;
    } else {
        const windowing::Rect bounds = scroll_bounds(m_hwnd_mgr, hwnd, *window, vertical);
        if (bounds.width() <= 0 || bounds.height() <= 0 || window->client_rect.height() <= 0 ||
            window->client_rect.width() <= 0) {
            state[0] = kOffscreen;
        } else {
            rect = bounds;
            const NcScrollGeometry g{bounds, vertical, false, *sb};
            const i32 length = vertical ? bounds.height() : bounds.width();
            const i32 track = std::max(0, length - 2 * g.line);
            constexpr i32 minimum_thumb = 8;
            line = g.line;
            if (track < minimum_thumb) {
                thumb_top = (length - minimum_thumb) / 2;
                thumb_bottom = thumb_top + minimum_thumb;
            } else {
                thumb_top = g.thumb_first;
                thumb_bottom = g.thumb_first + g.thumb_size;
            }
            if (!sb->enabled) {
                for (u32 i : {0u, 1u, 2u, 4u, 5u}) state[i] = kUnavailable;
            } else {
                if (thumb_top <= line) state[2] = kInvisible;
                if (thumb_bottom >= length - line) state[4] = kInvisible;
                std::lock_guard lock(m_scroll_pressed_mutex);
                if (m_scroll_pressed.hwnd == hwnd && m_scroll_pressed.bar == bar &&
                    m_scroll_pressed.index != 0) {
                    state[m_scroll_pressed.index] |= kPressed;
                }
            }
        }
    }
    std::array<u32, 15> out{};
    out[0] = kSize;
    out[1] = static_cast<u32>(rect.left);
    out[2] = static_cast<u32>(rect.top);
    out[3] = static_cast<u32>(rect.right);
    out[4] = static_cast<u32>(rect.bottom);
    out[5] = static_cast<u32>(line);
    out[6] = static_cast<u32>(thumb_top);
    out[7] = static_cast<u32>(thumb_bottom);
    out[8] = 0;  // reserved ("res=00000000" for a window's own bars)
    for (usize i = 0; i < state.size(); ++i) out[9 + i] = state[i];
    if (m.memory().write_bytes(info, reinterpret_cast<const u8*>(out.data()), sizeof(out)).is_err()) {
        set_last_error(error_codes::ERROR_NOACCESS);
        m.set_return(0u);
        return;
    }
    m.set_return(1u);
}

void User32ExtManager::impl_SetScrollRange(Marshaler& m) {
    if (m.arg(1) == 2) {
        static std::once_flag once;
        std::call_once(once, [] {
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED user32!SetScrollRange: SB_CTL control dispatch\n");
        });
        m.set_return(0u);
        return;
    }
    const u32 hwnd = m.arg(0), bar = m.arg(1);
    auto* s = scroll_state(m_hwnd_mgr, hwnd, bar);
    if (!s) { m.set_return(0u); return; }
    s->minimum = static_cast<i32>(m.arg(2)); s->maximum = static_cast<i32>(m.arg(3));
    clamp_scroll(*s); s->visible = s->minimum != s->maximum;
    sync_scroll(*this, m_host, m_hwnd_mgr, hwnd, bar, *s, m.arg(4) != 0);
    m.set_return(1u);
}

void User32ExtManager::impl_GetScrollRange(Marshaler& m) {
    if (m.arg(1) == 2) {
        static std::once_flag once;
        std::call_once(once, [] {
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED user32!GetScrollRange: SB_CTL control dispatch\n");
        });
        m.set_return(0u);
        return;
    }
    auto* s = scroll_state(m_hwnd_mgr, m.arg(0), m.arg(1));
    if (!s) { m.set_return(0u); return; }
    const bool ok = m.write_u32(m.arg_ptr(2), static_cast<u32>(s->minimum)).is_ok() &&
                    m.write_u32(m.arg_ptr(3), static_cast<u32>(s->maximum)).is_ok();
    m.set_return(ok ? 1u : 0u);
}

void User32ExtManager::impl_ShowScrollBar(Marshaler& m) {
    if (m.arg(1) == 2) {
        static std::once_flag once;
        std::call_once(once, [] {
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED user32!ShowScrollBar: SB_CTL control dispatch\n");
        });
        m.set_return(0u);
        return;
    }
    const u32 hwnd = m.arg(0), bar = m.arg(1);
    if (bar != 0 && bar != 1 && bar != 3) { m.set_return(0u); return; }
    bool ok = true;
    for (u32 i = 0; i < 2; ++i) if (bar == i || bar == 3) {
        auto* s = scroll_state(m_hwnd_mgr, hwnd, i);
        if (!s) { ok = false; continue; }
        s->visible = m.arg(2) != 0;
        sync_scroll(*this, m_host, m_hwnd_mgr, hwnd, i, *s, true);
    }
    m.set_return(ok ? 1u : 0u);
}

void User32ExtManager::impl_GetScrollInfo(Marshaler& m) {
    if (m.arg(1) == 2) {
        static std::once_flag once;
        std::call_once(once, [] {
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED user32!GetScrollInfo: SB_CTL control dispatch\n");
        });
        m.set_return(0u);
        return;
    }
    const u32 hwnd = m.arg(0), bar = m.arg(1);
    const GuestAddr p = m.arg_ptr(2);
    auto cb = m.read_u32(p); auto mask = m.read_u32(p + 4);
    if (!p || !cb.is_ok() || cb.value() != 28 || !mask.is_ok()) { m.set_return(0u); return; }
    auto* s = scroll_state(m_hwnd_mgr, hwnd, bar);
    windowing::HostScrollInfo native{};
    const bool native_control = (!s || !s->visible) && bar == 1 && m_host.get_control_scroll_info(hwnd, native);
    if (!s && !native_control) { m.set_return(0u); return; }
    i32 track = native_control ? native.n_track_pos : s->track_position;
    if (!native_control) m_host.get_scrollbar_tracking(hwnd, bar, track);
    const u32 flags = mask.value();
    if (flags & 1) {
        (void)m.write_u32(p + 8, native_control ? native.n_min : s->minimum);
        (void)m.write_u32(p + 12, native_control ? native.n_max : s->maximum);
    }
    if (flags & 2) (void)m.write_u32(p + 16, native_control ? native.n_page : s->page);
    if (flags & 4) (void)m.write_u32(p + 20, native_control ? native.n_pos : s->position);
    if (flags & 16) (void)m.write_u32(p + 24, track);
    VITREO_TRACE("[scroll] GetScrollInfo hwnd=0x%x bar=%u mask=0x%x native=%d min=%d max=%d page=%u pos=%d\n",
                 hwnd, bar, flags, native_control ? 1 : 0, native_control ? native.n_min : s->minimum,
                 native_control ? native.n_max : s->maximum, native_control ? native.n_page : s->page,
                 native_control ? native.n_pos : s->position);
    m.set_return(1u);
}

void User32ExtManager::impl_SetScrollInfo(Marshaler& m) {
    const u32 hwnd = m.arg(0), bar = m.arg(1);
    // Learn requires SBM_SETSCROLLINFO dispatch for SB_CTL. Until that
    // control path exists, fail instead of treating it as a window axis.
    if (bar == 2) {
        static std::once_flag once;
        std::call_once(once, [] {
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED user32!SetScrollInfo: SB_CTL control dispatch\n");
        });
        m.set_return(0u);
        return;
    }
    const GuestAddr p = m.arg_ptr(2);
    auto cb = m.read_u32(p); auto mask = m.read_u32(p + 4);
    auto* s = scroll_state(m_hwnd_mgr, hwnd, bar);
    if (!s || !p || !cb.is_ok() || cb.value() != 28 || !mask.is_ok()) { m.set_return(0u); return; }
    const u32 flags = mask.value();
    if ((flags & ~0x1fu) || !m.read_u32(p + 24).is_ok()) { m.set_return(0u); return; }
    if (flags & 1) { s->minimum = static_cast<i32>(m.read_u32(p + 8).value()); s->maximum = static_cast<i32>(m.read_u32(p + 12).value()); }
    if (flags & 2) s->page = m.read_u32(p + 16).value();
    if (flags & 4) s->position = static_cast<i32>(m.read_u32(p + 20).value());
    clamp_scroll(*s);
    if (flags & 3) {
        const bool needed = static_cast<i64>(s->maximum) - s->minimum + 1 > std::max<u32>(s->page, 1);
        s->visible = needed || (flags & 8); s->enabled = needed;
    }
    sync_scroll(*this, m_host, m_hwnd_mgr, hwnd, bar, *s, m.arg(3) != 0);
    m.set_return(static_cast<u32>(s->position));
}

void User32ExtManager::impl_GetScrollPos(Marshaler& m) {
    if (m.arg(1) == 2) {
        static std::once_flag once;
        std::call_once(once, [] {
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED user32!GetScrollPos: SB_CTL control dispatch\n");
        });
        m.set_return(0u);
        return;
    }
    auto* s = scroll_state(m_hwnd_mgr, m.arg(0), m.arg(1));
    m.set_return(static_cast<u32>(s ? s->position : 0));
}

void User32ExtManager::impl_SetScrollPos(Marshaler& m) {
    if (m.arg(1) == 2) {
        static std::once_flag once;
        std::call_once(once, [] {
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED user32!SetScrollPos: SB_CTL control dispatch\n");
        });
        m.set_return(0u);
        return;
    }
    const u32 hwnd = m.arg(0), bar = m.arg(1);
    auto* s = scroll_state(m_hwnd_mgr, hwnd, bar);
    if (!s) { m.set_return(0u); return; }
    const i32 previous = s->position;
    s->position = static_cast<i32>(m.arg(2)); clamp_scroll(*s);
    sync_scroll(*this, m_host, m_hwnd_mgr, hwnd, bar, *s, m.arg(3) != 0);
    m.set_return(static_cast<u32>(previous));
}

} // namespace vitreo::winapi::user32
