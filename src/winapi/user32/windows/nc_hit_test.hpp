#pragma once

/// @file nc_hit_test.hpp
/// @brief DefWindowProc's WM_NCHITTEST: which part of a window a point is in
/// (https://learn.microsoft.com/en-us/windows/win32/inputdev/wm-nchittest).
///
/// Measured in window coordinates on Windows' own USER frame
/// (tools/oracle_probe/nchittest_probe.c, tests/oracle_data/
/// nchittest_probe{32,64}.expected; x86 and x64 agree):
///  * outside the window rectangle is HTNOWHERE; the client rectangle wins
///    over every frame part, so a window whose WM_NCCALCSIZE keeps the whole
///    rectangle is HTCLIENT throughout;
///  * a sizing frame is HTLEFT..HTBOTTOMRIGHT, a corner reaching SM_CYSIZE
///    past the frame along both edges (the oracle's SM_CXSIZE, SM_CYSIZE and
///    SM_CYCAPTION - 1 are all 22, so the metric is not separable there);
///    any other frame is HTBORDER, and so is every non-client point outside
///    the bands below (the client and static edges);
///  * the caption band (SM_CYCAPTION; SM_CYSMCAPTION for a tool window) has,
///    with WS_SYSMENU, the window-menu icon at the left (SM_CYSIZE wide;
///    none for a tool window, nor for WS_EX_DLGMODALFRAME unless the window
///    has an icon) and, from the right, close then maximize and minimize
///    (with WS_MINIMIZEBOX or WS_MAXIMIZEBOX) or help (WS_EX_CONTEXTHELP),
///    SM_CXSIZE wide each (a tool window has only close, SM_CXSMSIZE wide);
///    WS_EX_LAYOUTRTL mirrors the band about the window width;
///  * the menu bar (SM_CYMENU) follows the caption; scroll bars border the
///    client rectangle, the vertical one on its left for WS_EX_LEFTSCROLLBAR
///    xor WS_EX_LAYOUTRTL; the box between them sizes the window from that
///    corner (HTGROWBOX without a sizing frame), except with
///    WS_EX_LEFTSCROLLBAR alone, where it belongs to the horizontal bar;
///  * a minimized window is caption throughout, its icon and buttons laid
///    out in the rectangle inset by 4;
///  * WS_DISABLED, WS_VISIBLE and WS_MAXIMIZE change nothing, and a child
///    window's close button is HTCLOSE.
/// With visual styles on, DWM's caption buttons and resize corners differ by
/// a few pixels (nchittest_probe{32,64}.themed.expected); Vitreo draws no
/// DWM frame, so the USER geometry with Vitreo's metrics applies.

#include <vitreo/common.hpp>
#include "winapi/user32/windows/nc_metrics.hpp"

namespace vitreo::winapi::inline user32 {

// Hit test results
namespace HT {
    constexpr u64 ERROR_VAL   = static_cast<u64>(-2); // HTERROR
    constexpr u64 TRANSPARENT = static_cast<u64>(-1); // HTTRANSPARENT
    constexpr u64 NOWHERE     = 0;
    constexpr u64 CLIENT      = 1;
    constexpr u64 CAPTION     = 2;
    constexpr u64 SYSMENU     = 3;
    constexpr u64 GROWBOX     = 4;   // == HTSIZE
    constexpr u64 MENU        = 5;
    constexpr u64 HSCROLL     = 6;
    constexpr u64 VSCROLL     = 7;
    constexpr u64 MINBUTTON   = 8;
    constexpr u64 MAXBUTTON   = 9;
    // The sizing border codes. A guest that paints its own frame reports
    // these from its WM_NCHITTEST, and until they existed here every one of
    // them fell through handle_nclbuttondown's HTCAPTION test and did
    // nothing -- which is the whole of "the window cannot be resized".
    constexpr u64 LEFT        = 10;
    constexpr u64 RIGHT       = 11;
    constexpr u64 TOP         = 12;
    constexpr u64 TOPLEFT     = 13;
    constexpr u64 TOPRIGHT    = 14;
    constexpr u64 BOTTOM      = 15;
    constexpr u64 BOTTOMLEFT  = 16;
    constexpr u64 BOTTOMRIGHT = 17;
    constexpr u64 BORDER      = 18;
    constexpr u64 CLOSE       = 20;
    constexpr u64 HELP        = 21;

    /// True for the eight sizing borders/corners above.
    [[nodiscard]] constexpr bool is_sizing_border(u64 ht) noexcept {
        return ht >= LEFT && ht <= BOTTOMRIGHT;
    }
}

/// The system metrics the hit test is laid out from.
struct NcHitMetrics {
    i32 caption = nc_metrics::kCaption;                    ///< SM_CYCAPTION
    i32 small_caption = nc_metrics::kSmallCaption;         ///< SM_CYSMCAPTION
    i32 button_width = nc_metrics::kCaptionButtonWidth;    ///< SM_CXSIZE
    i32 button_height = nc_metrics::kCaptionButtonHeight;  ///< SM_CYSIZE
    i32 small_button_width = nc_metrics::kSmallCaptionButton;  ///< SM_CXSMSIZE
    i32 menu = nc_metrics::kMenu;                          ///< SM_CYMENU
    i32 vscroll = nc_metrics::kScrollBar;                  ///< SM_CXVSCROLL
    i32 hscroll = nc_metrics::kScrollBar;                  ///< SM_CYHSCROLL
};

/// One window, in window coordinates (0,0 is the window's top-left corner).
struct NcHitWindow {
    i32 width = 0, height = 0;
    i32 client_left = 0, client_top = 0, client_right = 0, client_bottom = 0;
    u32 style = 0, ex_style = 0;
    bool has_menu = false;
    bool has_icon = false;  ///< a class or WM_SETICON icon
};

namespace nc_hit {

constexpr u32 kWsMinimize = 0x20000000u;
constexpr u32 kWsChild = 0x40000000u;
constexpr u32 kWsSysMenu = 0x00080000u;
constexpr u32 kWsMinimizeBox = 0x00020000u;
constexpr u32 kWsMaximizeBox = 0x00010000u;
constexpr u32 kWsExContextHelp = 0x00000400u;  ///< Learn, Extended Window Styles
constexpr i32 kIconicInset = 4;

/// The caption band between @p left and @p right (physical x).
[[nodiscard]] inline u64 caption_part(const NcHitWindow& w, const NcHitMetrics& m, i32 x,
                                      i32 left, i32 right) noexcept {
    if ((w.style & kWsSysMenu) == 0) return HT::CAPTION;
    if (w.ex_style & nc_metrics::kWsExLayoutRtl) x = w.width - x;
    const bool tool = (w.ex_style & nc_metrics::kWsExToolWindow) != 0;
    const bool icon = !tool && (w.has_icon || (w.ex_style & nc_metrics::kWsExDlgModalFrame) == 0);
    if (icon && x >= left && x < left + m.button_height) return HT::SYSMENU;
    const i32 bw = tool ? m.small_button_width : m.button_width;
    if (x >= right - bw && x < right) return HT::CLOSE;
    if (tool) return HT::CAPTION;
    const bool boxes = (w.style & (kWsMinimizeBox | kWsMaximizeBox)) != 0;
    if (x >= right - 2 * bw && x < right - bw) {
        if (boxes) return HT::MAXBUTTON;
        if (w.ex_style & kWsExContextHelp) return HT::HELP;
    }
    if (boxes && x >= right - 3 * bw && x < right - 2 * bw) return HT::MINBUTTON;
    return HT::CAPTION;
}

/// A point in a sizing frame @p f thick.
[[nodiscard]] inline u64 sizing_part(const NcHitWindow& w, const NcHitMetrics& m, i32 x, i32 y,
                                     i32 f) noexcept {
    const i32 reach = f + m.button_height;
    const auto across = [&](u64 near, u64 mid, u64 far) {
        return x < reach ? near : (x >= w.width - reach ? far : mid);
    };
    if (y < f) return across(HT::TOPLEFT, HT::TOP, HT::TOPRIGHT);
    if (y >= w.height - f) return across(HT::BOTTOMLEFT, HT::BOTTOM, HT::BOTTOMRIGHT);
    const bool left = x < f;
    if (y < reach) return left ? HT::TOPLEFT : HT::TOPRIGHT;
    if (y >= w.height - reach) return left ? HT::BOTTOMLEFT : HT::BOTTOMRIGHT;
    return left ? HT::LEFT : HT::RIGHT;
}

/// The scroll bars beside the client rectangle; HTNOWHERE when not in one.
[[nodiscard]] inline u64 scroll_part(const NcHitWindow& w, const NcHitMetrics& m, i32 x,
                                     i32 y) noexcept {
    const bool rtl = (w.ex_style & nc_metrics::kWsExLayoutRtl) != 0;
    const bool left_bar = (w.ex_style & nc_metrics::kWsExLeftScrollBar) != 0;
    const bool v_on_left = nc_metrics::vscroll_on_left(w.ex_style);
    const i32 v0 = v_on_left ? w.client_left - m.vscroll : w.client_right;
    const bool in_v = (w.style & nc_metrics::kWsVScroll) && x >= v0 && x < v0 + m.vscroll;
    const bool in_h = (w.style & nc_metrics::kWsHScroll) && y >= w.client_bottom &&
                      y < w.client_bottom + m.hscroll;
    if (in_v && y >= w.client_top && y < w.client_bottom) return HT::VSCROLL;
    if (in_h && x >= w.client_left && x < w.client_right) return HT::HSCROLL;
    if (!in_v || !in_h) return HT::NOWHERE;
    if (left_bar && !rtl) return HT::HSCROLL;
    if ((w.style & nc_metrics::kWsThickFrame) == 0) return HT::GROWBOX;
    return v_on_left ? HT::BOTTOMLEFT : HT::BOTTOMRIGHT;
}

} // namespace nc_hit

/// DefWindowProc's WM_NCHITTEST answer for the window-relative point (x, y).
[[nodiscard]] inline u64 nc_hit_test(const NcHitWindow& w, const NcHitMetrics& m, i32 x,
                                     i32 y) noexcept {
    using namespace nc_hit;
    if (x < 0 || y < 0 || x >= w.width || y >= w.height) return HT::NOWHERE;
    if (w.style & kWsMinimize) {
        const i32 d = kIconicInset;
        const bool inside = x >= d && x < w.width - d && y >= d && y < w.height - d;
        return inside ? caption_part(w, m, x, d, w.width - d) : HT::CAPTION;
    }
    if (x >= w.client_left && x < w.client_right && y >= w.client_top && y < w.client_bottom) {
        return HT::CLIENT;
    }
    const u32 frame_ex = w.ex_style & ~(nc_metrics::kWsExClientEdge | nc_metrics::kWsExStaticEdge);
    const i32 f = nc_metrics::frame_thickness(w.style, frame_ex);
    if (x < f || y < f || x >= w.width - f || y >= w.height - f) {
        return (w.style & nc_metrics::kWsThickFrame) ? sizing_part(w, m, x, y, f) : HT::BORDER;
    }
    i32 band = f;
    if ((w.style & nc_metrics::kWsCaption) == nc_metrics::kWsCaption) {
        band += (w.ex_style & nc_metrics::kWsExToolWindow) ? m.small_caption : m.caption;
        if (y < band) return caption_part(w, m, x, f, w.width - f);
    }
    if (w.has_menu && (w.style & kWsChild) == 0 && y < band + m.menu) return HT::MENU;
    const u64 scroll = scroll_part(w, m, x, y);
    return scroll != HT::NOWHERE ? scroll : HT::BORDER;
}

} // namespace vitreo::winapi::inline user32
