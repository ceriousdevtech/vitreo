#pragma once
/// @file control_trackbar.hpp
/// @brief The msctls_trackbar32 class's state and geometry (comctl32 v6).
///
/// Contract: Learn "Trackbar Control Reference" (every TBM_* message,
/// TRBN_THUMBPOSCHANGING, NM_CUSTOMDRAW with TBCD_*, WM_HSCROLL/WM_VSCROLL
/// codes, TBS_* styles); constants are CommCtrl.h's. Values Learn does not
/// state were measured on Windows 11 (interactive desktop; x86 = x64):
///  - tools/oracle_probe/trackbar_probe.c -> trackbar_probe{32,64}.expected
///    (defaults, value rules, keyboard, mouse, custom draw);
///  - trackbar_geometry_probe.c -> trackbar_geometry_probe{32,64}.expected
///    (thumb length, channel and thumb rectangles for every style, size,
///    fixed length and position);
///  - trackbar_ticks_redraw_probe.c -> trackbar_ticks_redraw_probe{32,64}
///    (tick marks, selection, TBM_SETPOSNOTIFY, buddies, channel clicks).
/// The geometry functions below reproduce every row of the geometry probe
/// except TBS_BOTH | TBS_ENABLESELRANGE's automatic thumb length.

#include <vitreo/common.hpp>

#include <vector>

namespace vitreo::winapi::inline user32 {

namespace tbar {
// CommCtrl.h (WM_USER = 0x400)
inline constexpr u32 TBM_GETPOS = 0x400, TBM_GETRANGEMIN = 0x401, TBM_GETRANGEMAX = 0x402, TBM_GETTIC = 0x403,
                     TBM_SETTIC = 0x404, TBM_SETPOS = 0x405, TBM_SETRANGE = 0x406, TBM_SETRANGEMIN = 0x407,
                     TBM_SETRANGEMAX = 0x408, TBM_CLEARTICS = 0x409, TBM_SETSEL = 0x40A, TBM_SETSELSTART = 0x40B,
                     TBM_SETSELEND = 0x40C, TBM_GETPTICS = 0x40E, TBM_GETTICPOS = 0x40F, TBM_GETNUMTICS = 0x410,
                     TBM_GETSELSTART = 0x411, TBM_GETSELEND = 0x412, TBM_CLEARSEL = 0x413, TBM_SETTICFREQ = 0x414,
                     TBM_SETPAGESIZE = 0x415, TBM_GETPAGESIZE = 0x416, TBM_SETLINESIZE = 0x417,
                     TBM_GETLINESIZE = 0x418, TBM_GETTHUMBRECT = 0x419, TBM_GETCHANNELRECT = 0x41A,
                     TBM_SETTHUMBLENGTH = 0x41B, TBM_GETTHUMBLENGTH = 0x41C, TBM_SETTOOLTIPS = 0x41D,
                     TBM_GETTOOLTIPS = 0x41E, TBM_SETTIPSIDE = 0x41F, TBM_SETBUDDY = 0x420, TBM_GETBUDDY = 0x421,
                     TBM_SETPOSNOTIFY = 0x422;
inline constexpr u32 TBM_SETUNICODEFORMAT = 0x2005, TBM_GETUNICODEFORMAT = 0x2006;
inline constexpr u32 TBS_AUTOTICKS = 0x1, TBS_VERT = 0x2, TBS_TOP = 0x4, TBS_BOTH = 0x8, TBS_NOTICKS = 0x10,
                     TBS_ENABLESELRANGE = 0x20, TBS_FIXEDLENGTH = 0x40, TBS_NOTHUMB = 0x80, TBS_TOOLTIPS = 0x100,
                     TBS_REVERSED = 0x200, TBS_DOWNISLEFT = 0x400, TBS_NOTIFYBEFOREMOVE = 0x800,
                     TBS_TRANSPARENTBKGND = 0x1000;
inline constexpr u32 TB_LINEUP = 0, TB_LINEDOWN = 1, TB_PAGEUP = 2, TB_PAGEDOWN = 3, TB_THUMBPOSITION = 4,
                     TB_THUMBTRACK = 5, TB_TOP = 6, TB_BOTTOM = 7, TB_ENDTRACK = 8;
inline constexpr u32 TBCD_TICS = 1, TBCD_THUMB = 2, TBCD_CHANNEL = 3;
inline constexpr i32 TRBN_THUMBPOSCHANGING = -1502;  // TRBN_FIRST (0U-1501U) - 1
inline constexpr i32 NM_RELEASEDCAPTURE = -16, NM_CUSTOMDRAW = -12;
/// The default thumb length: SM_CYHSCROLL + 2 (19 measured with 17).
inline constexpr i32 kDefaultThumbLength = 19;
} // namespace tbar

struct TrackRect {
    i32 left = 0, top = 0, right = 0, bottom = 0;
    bool operator==(const TrackRect&) const = default;
};

struct TrackbarModel {
    i32 min = 0, max = 100, pos = 0;
    i32 page = 20, line = 1;
    i32 sel_start = 0, sel_end = 0;
    i32 freq = 1;
    std::vector<i32> ticks;    ///< TBM_SETTIC values (or TBS_AUTOTICKS' min+1..max-1)
    i32 fixed_length = 0;      ///< TBM_SETTHUMBLENGTH with TBS_FIXEDLENGTH
    u64 buddy_left = 0, buddy_right = 0;
    u64 tooltips = 0;
    u32 tip_side = 0;
    bool unicode = true;
    // Mouse tracking.
    bool dragging = false;     ///< the thumb is being dragged
    bool paging = false;       ///< a channel click is held
    i32 grab_offset = 0;       ///< the press point minus the thumb's leading edge
    GuestAddr ptics = 0;       ///< TBM_GETPTICS buffer (guest memory, one page)
};

namespace tbar {
struct Geometry {
    i32 length = 0;        ///< TBM_GETTHUMBLENGTH
    i32 thumb_width = 0;   ///< the thumb's extent along the channel
    TrackRect channel;     ///< TBM_GETCHANNELRECT (always in horizontal coordinates)
    TrackRect thumb;       ///< TBM_GETTHUMBRECT (client coordinates)
    i32 span = 0;          ///< the thumb's travel in pixels
};
/// The control's geometry for a client of @p cx x @p cy.
Geometry geometry(u32 style, i32 cx, i32 cy, const TrackbarModel& model);
/// The pixel offset of value @p v along the channel (thumb leading edge).
i32 value_offset(const Geometry& g, const TrackbarModel& model, i32 v);
/// TBM_GETTICPOS: the client coordinate of the tick at value @p v.
i32 tick_position(const Geometry& g, const TrackbarModel& model, i32 v);
/// The value for a thumb leading edge at offset @p off from the channel's start.
i32 value_at(const Geometry& g, const TrackbarModel& model, i32 off);
/// TBM_GETNUMTICS.
i32 num_tics(u32 style, const TrackbarModel& model);
/// Measured range-change rules: the position and the selection clamp.
void clamp_after_range(TrackbarModel& model, u32 style);
/// TBS_AUTOTICKS' tick array (min+1 .. max-1).
void auto_ticks(TrackbarModel& model);
/// TBM_SETSEL / TBM_SETSELSTART / TBM_SETSELEND with TBS_ENABLESELRANGE.
void set_selection(TrackbarModel& model, i32 start, i32 end);
} // namespace tbar

} // namespace vitreo::winapi::inline user32
