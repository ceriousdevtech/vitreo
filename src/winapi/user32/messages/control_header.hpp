#pragma once
/// @file control_header.hpp
/// @brief The SysHeader32 class's state and geometry (comctl32 v6).
///
/// Contract: Learn "Header Control Reference" (HDM_* messages, HDN_* / NM_*
/// notifications, HDITEM, HDLAYOUT, HDHITTESTINFO, NMHEADER, NMHDDISPINFO,
/// Header Control Styles). Constants are CommCtrl.h's. Everything Learn
/// leaves open was measured on Windows 11 by tools/oracle_probe/header_probe
/// (tests/oracle_data/header_probe{32,64}.expected; x86 and x64 differ only
/// in pointer-sized fields):
///  - HDM_INSERTITEM clamps an index past the end; -1, mask 0 or NULL fail
///    with -1. Without HDI_FORMAT an item with real text gets HDF_STRING;
///    HDI_IMAGE without HDI_FORMAT adds HDF_IMAGE. A negative width is 0.
///  - The display order is an array of item indexes: inserting at index i
///    (HDI_ORDER: at that position, clamped) shifts the indexes behind it;
///    HDM_SETITEM HDI_ORDER moves an item to a valid position and ignores an
///    out-of-range one; HDM_SETORDERARRAY needs exactly count entries and
///    moves item a[p] to position p in turn, skipping invalid indexes.
///  - Item rectangles run edge to edge in display order from x 0, top 0,
///    bottom = the client height.
///  - HDM_LAYOUT: max(24, tmHeight + 4) for a themed header (the theme's
///    minimum is 24), plus tmHeight + 5 for HDS_FILTERBAR, 0 for HDS_HIDDEN;
///    WINDOWPOS {NULL, prc->left, prc->top, prc width, height, 0x14}.
///  - HDM_HITTEST: an item's divider zone is [right - 8, right + 7]
///    (HHT_ONDIVIDER, reported for the item left of it); the zone behind a
///    zero-width item is HHT_ONDIVOPEN; right of the last zone HHT_NOWHERE;
///    outside the client HHT_ABOVE / BELOW / TOLEFT / TORIGHT, combined.

#include <vitreo/common.hpp>
#include "windowing/model/window_types.hpp"

#include <optional>
#include <string>
#include <vector>

namespace vitreo::winapi::inline user32 {

namespace hdr {
// CommCtrl.h
inline constexpr u32 HDM_FIRST = 0x1200;
inline constexpr u32 HDM_GETITEMCOUNT = HDM_FIRST + 0, HDM_INSERTITEMA = HDM_FIRST + 1,
                     HDM_DELETEITEM = HDM_FIRST + 2, HDM_GETITEMA = HDM_FIRST + 3,
                     HDM_SETITEMA = HDM_FIRST + 4, HDM_LAYOUT = HDM_FIRST + 5,
                     HDM_HITTEST = HDM_FIRST + 6, HDM_GETITEMRECT = HDM_FIRST + 7,
                     HDM_SETIMAGELIST = HDM_FIRST + 8, HDM_GETIMAGELIST = HDM_FIRST + 9,
                     HDM_INSERTITEMW = HDM_FIRST + 10, HDM_GETITEMW = HDM_FIRST + 11,
                     HDM_SETITEMW = HDM_FIRST + 12, HDM_ORDERTOINDEX = HDM_FIRST + 15,
                     HDM_CREATEDRAGIMAGE = HDM_FIRST + 16, HDM_GETORDERARRAY = HDM_FIRST + 17,
                     HDM_SETORDERARRAY = HDM_FIRST + 18, HDM_SETHOTDIVIDER = HDM_FIRST + 19,
                     HDM_SETBITMAPMARGIN = HDM_FIRST + 20, HDM_GETBITMAPMARGIN = HDM_FIRST + 21,
                     HDM_SETFILTERCHANGETIMEOUT = HDM_FIRST + 22, HDM_EDITFILTER = HDM_FIRST + 23,
                     HDM_CLEARFILTER = HDM_FIRST + 24, HDM_GETITEMDROPDOWNRECT = HDM_FIRST + 25,
                     HDM_GETOVERFLOWRECT = HDM_FIRST + 26, HDM_GETFOCUSEDITEM = HDM_FIRST + 27,
                     HDM_SETFOCUSEDITEM = HDM_FIRST + 28;
inline constexpr u32 CCM_SETUNICODEFORMAT = 0x2005, CCM_GETUNICODEFORMAT = 0x2006,
                     CCM_SETVERSION = 0x2007, CCM_GETVERSION = 0x2008;
inline constexpr u32 HDI_WIDTH = 0x1, HDI_TEXT = 0x2, HDI_FORMAT = 0x4, HDI_LPARAM = 0x8,
                     HDI_BITMAP = 0x10, HDI_IMAGE = 0x20, HDI_DI_SETITEM = 0x40, HDI_ORDER = 0x80,
                     HDI_FILTER = 0x100, HDI_STATE = 0x200, HDI_VALID = 0x3FF;
inline constexpr u32 HDF_LEFT = 0, HDF_RIGHT = 1, HDF_CENTER = 2, HDF_JUSTIFYMASK = 3,
                     HDF_RTLREADING = 4, HDF_CHECKBOX = 0x40, HDF_CHECKED = 0x80,
                     HDF_FIXEDWIDTH = 0x100, HDF_SORTDOWN = 0x200, HDF_SORTUP = 0x400,
                     HDF_IMAGE = 0x800, HDF_BITMAP_ON_RIGHT = 0x1000, HDF_BITMAP = 0x2000,
                     HDF_STRING = 0x4000, HDF_OWNERDRAW = 0x8000, HDF_SPLITBUTTON = 0x1000000;
inline constexpr u32 HDS_HORZ = 0, HDS_BUTTONS = 0x2, HDS_HOTTRACK = 0x4, HDS_HIDDEN = 0x8,
                     HDS_DRAGDROP = 0x40, HDS_FULLDRAG = 0x80, HDS_FILTERBAR = 0x100,
                     HDS_FLAT = 0x200, HDS_CHECKBOXES = 0x400, HDS_NOSIZING = 0x800,
                     HDS_OVERFLOW = 0x1000;
inline constexpr u32 HHT_NOWHERE = 0x1, HHT_ONHEADER = 0x2, HHT_ONDIVIDER = 0x4,
                     HHT_ONDIVOPEN = 0x8, HHT_ABOVE = 0x100, HHT_BELOW = 0x200,
                     HHT_TORIGHT = 0x400, HHT_TOLEFT = 0x800;
inline constexpr u32 HDFT_ISSTRING = 0, HDFT_ISNUMBER = 1, HDFT_ISDATE = 2, HDFT_HASNOVALUE = 0x8000;
inline constexpr i32 HDN_ITEMCHANGINGA = -300, HDN_ITEMCHANGEDA = -301, HDN_ITEMCLICKA = -302,
                     HDN_ITEMDBLCLICKA = -303, HDN_DIVIDERDBLCLICKA = -305,
                     HDN_BEGINTRACKA = -306, HDN_ENDTRACKA = -307, HDN_TRACKA = -308,
                     HDN_GETDISPINFOA = -309, HDN_BEGINDRAG = -310, HDN_ENDDRAG = -311,
                     HDN_FILTERCHANGE = -312, HDN_BEGINFILTEREDIT = -314,
                     HDN_ENDFILTEREDIT = -315, HDN_ITEMKEYDOWN = -317,
                     HDN_ITEMCHANGINGW = -320, HDN_ITEMCHANGEDW = -321, HDN_ITEMCLICKW = -322,
                     HDN_ITEMDBLCLICKW = -323, HDN_DIVIDERDBLCLICKW = -325,
                     HDN_BEGINTRACKW = -326, HDN_ENDTRACKW = -327, HDN_TRACKW = -328,
                     HDN_GETDISPINFOW = -329;
/// The A code of a W notification (HDN_*W - HDN_*A = -20).
inline constexpr i32 hdn_ansi(i32 wide_code) { return wide_code + 20; }
inline constexpr i32 NM_RCLICK = -5, NM_SETFOCUS = -7, NM_CUSTOMDRAW = -12, NM_RELEASEDCAPTURE = -16;
inline constexpr u32 HDSIL_NORMAL = 0, HDSIL_STATE = 1;
/// Divider zone half widths (header_probe hittest scan: 92..107 around 100).
inline constexpr i32 kDividerLeft = 8, kDividerRight = 7;
inline constexpr i32 kThemedMinHeight = 24;
inline constexpr i32 kDefaultBitmapMargin = 6;
inline constexpr u32 kDefaultFilterTimeout = 1000;
} // namespace hdr

struct HeaderItem {
    i32 cxy = 0;
    /// nullopt = LPSTR_TEXTCALLBACK (HDN_GETDISPINFO asks the parent).
    std::optional<std::u16string> text = std::u16string{};
    u64 hbm = 0;
    u32 fmt = 0;
    u64 lparam = 0;
    i32 image = 0;
    u32 state = 0;
    u32 filter_type = hdr::HDFT_HASNOVALUE;
    std::u16string filter_text;
    i32 filter_number = 0;
    std::vector<u8> filter_date;  ///< SYSTEMTIME, 16 bytes
};

struct HeaderModel {
    std::vector<HeaderItem> items;
    std::vector<i32> order;          ///< item index at each display position
    u64 image_lists[2]{};            ///< HDSIL_NORMAL, HDSIL_STATE
    i32 bitmap_margin = hdr::kDefaultBitmapMargin;
    u32 filter_timeout = hdr::kDefaultFilterTimeout;
    bool unicode = true;             ///< HDM_SETUNICODEFORMAT
    u64 font = 0;                    ///< WM_SETFONT (NULL: the system font)
    i32 focused = 0;
    i32 hot_divider = -1;
    bool redraw = true;
    // Mouse state (the class procedure's tracking loop).
    enum class Mode { None, Press, Track, Drag } mode = Mode::None;
    i32 active = -1;                 ///< pressed / tracked / dragged item
    i32 down_x = 0, down_y = 0;
    i32 track_width = 0;
    i32 hot = -1;                    ///< HDS_HOTTRACK item under the pointer
    bool begin_drag_refused = false;

    [[nodiscard]] i32 count() const { return static_cast<i32>(items.size()); }
};

namespace hdr {

/// Header height HDM_LAYOUT reports for a font of @p tm_height.
[[nodiscard]] i32 layout_height(i32 tm_height, u32 style);

/// HDM_INSERTITEM after validation: @p index clamped, @p order the HDI_ORDER
/// position or nullopt. Returns the new item's index.
i32 insert_item(HeaderModel& model, i32 index, HeaderItem item, std::optional<i32> order);
/// HDM_DELETEITEM. False for an invalid index.
bool delete_item(HeaderModel& model, i32 index);
/// Move @p index to display position @p pos; false when either is invalid.
bool move_to(HeaderModel& model, i32 index, i32 pos);
/// HDM_SETORDERARRAY. False unless @p order has exactly count entries.
bool set_order_array(HeaderModel& model, const std::vector<i32>& order);
/// Display position of @p index (-1 when invalid).
[[nodiscard]] i32 position_of(const HeaderModel& model, i32 index);
/// HDM_ORDERTOINDEX: the item at @p pos; @p pos itself when out of range.
[[nodiscard]] i32 order_to_index(const HeaderModel& model, i32 pos);

/// HDM_GETITEMRECT's rectangle (bottom = @p client_height); the width of
/// @p override_index is @p override_width when not -1 (a live track).
[[nodiscard]] windowing::Rect item_rect(const HeaderModel& model, i32 index, i32 client_height,
                                        i32 override_index = -1, i32 override_width = 0);

struct HitTest {
    u32 flags = 0;
    i32 item = -1;
};
/// HDM_HITTEST at client point (@p x, @p y) in a client of @p cw x @p ch.
[[nodiscard]] HitTest hit_test(const HeaderModel& model, i32 x, i32 y, i32 cw, i32 ch);

/// HDM_SETHOTDIVIDER(TRUE, pt): the divider (0..count, in display order)
/// nearest @p x.
[[nodiscard]] i32 divider_from_x(const HeaderModel& model, i32 x);
/// The display position an item dropped at @p x takes (HDN_ENDDRAG's iOrder).
[[nodiscard]] i32 drop_position(const HeaderModel& model, i32 x);

} // namespace hdr

} // namespace vitreo::winapi::user32
