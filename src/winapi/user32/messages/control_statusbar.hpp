#pragma once
/// @file control_statusbar.hpp
/// @brief The msctls_statusbar32 class's state and geometry (comctl32 v6).
///
/// Contract: Learn "Status Bar Reference" (every SB_* message, SBN_SIMPLE-
/// MODECHANGE, NM_CLICK / NM_DBLCLK / NM_RCLICK / NM_RDBLCLK with NMMOUSE),
/// "About Status Bars" (default position, owner-drawn parts, simple mode,
/// tab alignment, default message processing) and "Common Control Styles"
/// (CCS_*). Constants are CommCtrl.h's.
///
/// Learn defines: SB_SETTEXT wParam = LOBYTE(LOWORD) part index (SB_SIMPLEID
/// for the simple part), HIBYTE(LOWORD) drawing type, HIWORD ignored;
/// SB_GETTEXT / SB_GETTEXTLENGTH return MAKELONG(length, type), except
/// SB_GETTEXT of an owner-drawn part returns its 32-bit value; at most 256
/// parts; SB_SETMINHEIGHT's minimum is wParam + 2 x the vertical border; the
/// simple part's text is kept apart from the parts'; SBT_OWNERDRAW is refused
/// in simple mode; SB_SETICON does not take ownership of the icon.
///
/// Not stated by Learn and not yet measured (winoracle unreachable while this
/// was written; tools/oracle_probe/statusbar_probe.c measures each one --
/// replace these with its .expected values):
///  - SB_GETBORDERS {0, 2, 2}; the bar height formula
///    max(tmHeight, 16) + 2 x vertical border + 2, min-height variant;
///  - SB_GETRECT top/bottom insets and the gap between parts;
///  - the part a click reports outside every part (-1), and SB_SIMPLEID in
///    simple mode;
///  - the size grip square's width (the bar height);
///  - SB_SETPARTS with 0 parts (refused) and which texts survive a re-split
///    (each index keeps its text).

#include <vitreo/common.hpp>
#include "windowing/model/window_types.hpp"

#include <optional>
#include <string>
#include <vector>

namespace vitreo::winapi::inline user32 {

namespace sb {
// CommCtrl.h (WM_USER = 0x400)
inline constexpr u32 SB_SETTEXTA = 0x401, SB_GETTEXTA = 0x402, SB_GETTEXTLENGTHA = 0x403,
                     SB_SETPARTS = 0x404, SB_GETPARTS = 0x406, SB_GETBORDERS = 0x407,
                     SB_SETMINHEIGHT = 0x408, SB_SIMPLE = 0x409, SB_GETRECT = 0x40A,
                     SB_SETTEXTW = 0x40B, SB_GETTEXTLENGTHW = 0x40C, SB_GETTEXTW = 0x40D,
                     SB_ISSIMPLE = 0x40E, SB_SETICON = 0x40F, SB_SETTIPTEXTA = 0x410,
                     SB_SETTIPTEXTW = 0x411, SB_GETTIPTEXTA = 0x412, SB_GETTIPTEXTW = 0x413,
                     SB_GETICON = 0x414;
inline constexpr u32 CCM_SETBKCOLOR = 0x2001, CCM_SETUNICODEFORMAT = 0x2005,
                     CCM_GETUNICODEFORMAT = 0x2006, CCM_SETVERSION = 0x2007,
                     CCM_GETVERSION = 0x2008;
inline constexpr u32 SB_SETBKCOLOR = CCM_SETBKCOLOR;
inline constexpr u32 SBT_NOBORDERS = 0x100, SBT_POPOUT = 0x200, SBT_RTLREADING = 0x400,
                     SBT_NOTABPARSING = 0x800, SBT_OWNERDRAW = 0x1000;
inline constexpr u32 SBARS_SIZEGRIP = 0x100, SBARS_TOOLTIPS = 0x800;
inline constexpr u32 SB_SIMPLEID = 0xFF;
inline constexpr u32 CLR_DEFAULT = 0xFF000000u;
inline constexpr u32 CCS_TOP = 0x1, CCS_NOMOVEY = 0x2, CCS_BOTTOM = 0x3, CCS_NORESIZE = 0x4,
                     CCS_NOPARENTALIGN = 0x8, CCS_NODIVIDER = 0x40, CCS_VERT = 0x80;
inline constexpr i32 SBN_SIMPLEMODECHANGE = -880;
inline constexpr i32 NM_CLICK = -2, NM_DBLCLK = -3, NM_RCLICK = -5, NM_RDBLCLK = -6;
inline constexpr usize kMaxParts = 256;
inline constexpr u32 kMaxTextLength = 0xFFFF;
// Pending measurement (see the file comment).
inline constexpr i32 kHorzBorder = 0, kVertBorder = 2, kGapBorder = 2;
inline constexpr i32 kSmallIcon = 16;
} // namespace sb

struct StatusPart {
    i32 right = -1;            ///< SB_SETPARTS edge; -1 = to the window's right
    std::u16string text;
    u32 type = 0;              ///< SBT_* drawing type
    u64 owner_data = 0;        ///< SBT_OWNERDRAW lParam
    u64 icon = 0;              ///< SB_SETICON (not owned)
    std::u16string tip;        ///< SB_SETTIPTEXT
};

struct StatusModel {
    std::vector<StatusPart> parts = std::vector<StatusPart>(1);
    StatusPart simple_part;
    bool simple = false;
    u32 bk_color = sb::CLR_DEFAULT;
    bool unicode = true;
    u64 font = 0;              ///< WM_SETFONT (NULL: the default GUI font)
    i32 min_height = 0;        ///< SB_SETMINHEIGHT wParam
    bool redraw = true;
    i32 tip_part = -2;         ///< part whose tip is up (-2 none)
    bool tracking_leave = false;
};

namespace sb {
/// The bar's height for a font of @p tm_height (and SB_SETMINHEIGHT).
[[nodiscard]] i32 bar_height(i32 tm_height, i32 min_height);
/// SB_GETRECT of part @p index (SB_SIMPLEID / simple mode: the whole part).
[[nodiscard]] std::optional<windowing::Rect> part_rect(const StatusModel& model, u32 index, i32 cw,
                                                       i32 ch);
/// The part under client x (simple mode: SB_SIMPLEID); -1 outside every part.
[[nodiscard]] i32 part_at(const StatusModel& model, i32 x, i32 cw, i32 ch);
/// The size grip's square (SBARS_SIZEGRIP), right-bottom aligned.
[[nodiscard]] windowing::Rect grip_rect(i32 cw, i32 ch);
/// "About Status Bars": the text before the first tab is left aligned, the
/// text after it centred, after a second tab right aligned.
struct TabSegments { std::u16string left, center, right; };
[[nodiscard]] TabSegments split_tabs(const std::u16string& text, bool parse_tabs);
/// SB_SETPARTS: apply @p edges, each existing index keeping its part data.
bool set_parts(StatusModel& model, const std::vector<i32>& edges);
} // namespace sb

} // namespace vitreo::winapi::user32
