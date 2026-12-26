// SPDX-License-Identifier: LGPL-2.1-only

/// @file control_toolbar.cpp
/// @brief The ToolbarWindow32 class procedure: TB_* state, layout, GDI
/// painting and its own mouse/keyboard input.
///
/// user32 owns the control's state (control_toolbar.hpp). Like comctl32's
/// toolbar, the class procedure paints the buttons in GDI into BeginPaint's
/// DC (or WM_PAINT(hdc) / WM_PRINTCLIENT's), with NM_CUSTOMDRAW
/// (NMTBCUSTOMDRAW, TBCDRF_*), and takes its own WM_* mouse and keyboard
/// input: NM_LDOWN, TBN_DROPDOWN, WM_COMMAND, NM_CLICK / NM_RCLICK /
/// NM_DBLCLK / NM_RDBLCLK, TBN_HOTITEMCHANGE, tooltips (TBN_GETINFOTIP,
/// TTN_GETDISPINFO). Because every message reaches the HWND, a subclass or
/// a superclass (ATL's "ATL:ToolbarWindow32") sees it before this default
/// processing. The default look is a flat macOS toolbar per the native
/// presentation policy: no 3-D bevel; hot, pressed and checked buttons get
/// a soft rounded fill, a non-flat toolbar's buttons a hairline border.
///
/// Learn "Toolbar Control Reference"; geometry from
/// tools/oracle_probe/comctl_bars_probe, PENDING MEASUREMENT values listed
/// in control_toolbar.hpp. Order of the click notifications (Learn): the
/// TBN_DROPDOWN of a drop-down part comes first, then NM_LDOWN; WM_COMMAND
/// is sent before NM_CLICK. Chosen while winoracle was unreachable (PENDING
/// MEASUREMENT): NM_RELEASEDCAPTURE right after the capture is released on
/// WM_LBUTTONUP, before WM_COMMAND; TBDDRET_NODEFAULT ends the click like
/// TBDDRET_DEFAULT; WM_LBUTTONDBLCLK sends NM_DBLCLK and then acts as a
/// button-down; TB_GETITEMDROPDOWNRECT of a BTNS_DROPDOWN button without a
/// separate arrow gives the whole button; no TBN_BEGINDRAG / TBN_ENDDRAG on a
/// plain click; no TBN_DELETINGBUTTON at destruction; a left-button release
/// without a press of an enabled button (white space, a disabled button,
/// after a drop-down) still sends NM_CLICK (-1 off the buttons).

#include "winapi/user32/user32_internal.hpp"
#include "winapi/user32/messages/message_send_internal.hpp"
#include "winapi/user32/messages/control_toolbar.hpp"
#include "winapi/user32/ansi_text.hpp"
#include "winapi/user32/painting/painting.hpp"
#include "winapi/user32/painting/sys_colors.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/graphics/gdi32/gdi32.hpp"
#include "winapi/graphics/gdi32/bmp_decode.hpp"
#include "windowing/resources/resource_walker.hpp"
#include "core/memory/guest_memory.hpp"

#include <algorithm>
#include <cstdio>
#include <cwctype>
#include <mutex>
#include <string>

namespace vitreo::winapi::inline user32 {

using namespace tb;

// =============================================================================
// Layout
// =============================================================================

bool toolbar_button_shows_text(const ToolbarModel& model, u32 style, const ToolbarButtonModel& b) {
    if (!b.has_text || b.text.empty() || model.max_text_rows == 0) return false;
    if ((style & TBSTYLE_LIST) && (model.ex_style & TBSTYLE_EX_MIXEDBUTTONS))
        return (b.style & BTNS_SHOWTEXT) != 0;
    return true;
}

bool toolbar_has_split_arrow(const ToolbarModel& model, const ToolbarButtonModel& b) {
    return !(b.style & BTNS_SEP) && (b.style & BTNS_DROPDOWN) && !(b.style & BTNS_WHOLEDROPDOWN) &&
           (model.ex_style & TBSTYLE_EX_DRAWDDARROWS);
}

bool toolbar_whole_dropdown(const ToolbarModel& model, const ToolbarButtonModel& b) {
    if (b.style & BTNS_SEP) return false;
    if (b.style & BTNS_WHOLEDROPDOWN) return true;
    return (b.style & BTNS_DROPDOWN) && !(model.ex_style & TBSTYLE_EX_DRAWDDARROWS);
}

ToolbarLayout toolbar_layout(const ToolbarModel& model, u32 style, i32 client_cx,
                             ToolbarTextWidth text_width, void* context) {
    ToolbarLayout out;
    const bool list = (style & TBSTYLE_LIST) != 0;
    const i32 pad_x = model.padding_cx, pad_y = model.padding_cy;
    i32 widest = 0;
    bool any_text = false;
    std::vector<i32> widths(model.buttons.size(), 0);
    for (usize i = 0; i < model.buttons.size(); ++i) {
        const auto& b = model.buttons[i];
        if (!toolbar_button_shows_text(model, style, b)) continue;
        widths[i] = text_width(b.text, context);
        any_text = true;
        widest = std::max(widest, widths[i]);
    }
    // Base button size (TB_GETBUTTONSIZE).
    i32 cx, cy;
    if (list) {
        cx = model.bitmap_cx + widest + pad_x + 4;
        cy = std::max(model.bitmap_cy, any_text ? model.text_height : 0) + pad_y;
    } else {
        cx = std::max(model.bitmap_cx, widest) + pad_x;
        cy = model.bitmap_cy + pad_y + (any_text ? model.text_height + 1 : 0);
    }
    if (model.button_size_explicit) {
        cx = std::max(cx, model.button_cx);
        cy = std::max(cy, model.button_cy);
        if (model.button_cx > 0 && !any_text) cx = model.button_cx;
        if (model.button_cy > 0 && !any_text) cy = model.button_cy;
    }
    if (model.min_width > 0) cx = std::max(cx, model.min_width);
    if (model.max_width > 0) cx = std::min(cx, model.max_width);
    out.base_cx = cx;
    out.base_cy = cy;

    const i32 left = model.indent + model.bar_pad_cx;
    i32 x = left, y = model.bar_pad_cy;
    i32 right = 0;
    bool row_start = true;
    out.rects.resize(model.buttons.size());
    out.arrows.resize(model.buttons.size());
    out.rows = model.buttons.empty() ? 0 : 1;
    const auto next_row = [&] {
        x = left;
        y += cy + model.spacing_cy;
        ++out.rows;
        row_start = true;
    };
    for (usize i = 0; i < model.buttons.size(); ++i) {
        const auto& b = model.buttons[i];
        if (b.state & TBSTATE_HIDDEN) continue;
        i32 w;
        if (b.style & BTNS_SEP) {
            // A separator's iBitmap is its width; zero gives the default.
            w = b.image > 0 ? b.image : 8;
        } else if (b.cx > 0) {
            w = b.cx;
        } else {
            if (b.style & BTNS_AUTOSIZE) {
                const bool text = toolbar_button_shows_text(model, style, b);
                const bool image = b.image != I_IMAGENONE;
                if (list) {
                    if (text && image) w = model.bitmap_cx + widths[i] + pad_x + 8;
                    else if (text) w = widths[i] + pad_x + 4;
                    else w = model.bitmap_cx + pad_x + 4;
                } else {
                    w = std::max(image ? model.bitmap_cx : 0, text ? widths[i] : 0) + pad_x;
                }
            } else {
                w = cx;
            }
            if (toolbar_has_split_arrow(model, b) || (b.style & BTNS_WHOLEDROPDOWN)) w += kDropArrowWidth;
        }
        if (!row_start) x += model.spacing_cx;
        if ((style & TBSTYLE_WRAPABLE) && !row_start && client_cx > 0 && x + w > client_cx) next_row();
        out.rects[i] = {x, y, x + w, y + cy};
        if (toolbar_has_split_arrow(model, b) && b.cx == 0)
            out.arrows[i] = {x + w - kDropArrowWidth, y, x + w, y + cy};
        else if (toolbar_has_split_arrow(model, b))
            out.arrows[i] = {std::max(x, x + w - kDropArrowWidth), y, x + w, y + cy};
        x += w;
        row_start = false;
        right = std::max(right, x);
        if (b.state & TBSTATE_WRAP) next_row();
    }
    out.width = right;
    out.height = out.rows * cy + std::max(0, out.rows - 1) * model.spacing_cy + 2 * model.bar_pad_cy;
    return out;
}

ToolbarHit toolbar_hit(const ToolbarLayout& layout, i32 x, i32 y) {
    ToolbarHit hit;
    for (usize i = 0; i < layout.rects.size(); ++i) {
        const auto& rc = layout.rects[i];
        if (rc.right <= rc.left) continue;
        if (x >= rc.left && x < rc.right && y >= rc.top && y < rc.bottom) {
            hit.index = static_cast<i32>(i);
            const auto& a = layout.arrows[i];
            hit.arrow = a.right > a.left && x >= a.left;
            return hit;
        }
    }
    return hit;
}

ToolbarInsertMark toolbar_insert_mark_hit(const ToolbarModel& model, const ToolbarLayout& layout, i32 x, i32 y) {
    (void)model;
    ToolbarInsertMark out;
    const ToolbarHit hit = toolbar_hit(layout, x, y);
    if (hit.index >= 0) {
        const auto& rc = layout.rects[static_cast<usize>(hit.index)];
        out.button = hit.index;
        out.flags = x >= (rc.left + rc.right) / 2 ? TBIMHT_AFTER : 0u;
        out.on_button = true;
        return out;
    }
    // Off every button (PENDING MEASUREMENT): the nearest button of the
    // row under the point, else of the whole bar, with TBIMHT_BACKGROUND.
    i32 best = -1, best_d = 0;
    for (int pass = 0; pass < 2 && best < 0; ++pass) {
        for (usize i = 0; i < layout.rects.size(); ++i) {
            const auto& rc = layout.rects[i];
            if (rc.right <= rc.left) continue;
            if (pass == 0 && !(y >= rc.top && y < rc.bottom)) continue;
            const i32 dx = x < rc.left ? rc.left - x : (x >= rc.right ? x - rc.right + 1 : 0);
            const i32 dy = y < rc.top ? rc.top - y : (y >= rc.bottom ? y - rc.bottom + 1 : 0);
            const i32 d = dx + dy;
            if (best < 0 || d < best_d) { best = static_cast<i32>(i); best_d = d; }
        }
    }
    out.flags = TBIMHT_BACKGROUND;
    if (best >= 0) {
        out.button = best;
        if (x >= layout.rects[static_cast<usize>(best)].right) out.flags |= TBIMHT_AFTER;
    }
    return out;
}

// =============================================================================
// Helpers
// =============================================================================

namespace {

constexpr u32 WM_USER = 0x400;
enum : u32 {
    TB_ENABLEBUTTON = WM_USER + 1, TB_CHECKBUTTON, TB_PRESSBUTTON, TB_HIDEBUTTON, TB_INDETERMINATE,
    TB_MARKBUTTON, TB_ISBUTTONENABLED = WM_USER + 9, TB_ISBUTTONCHECKED, TB_ISBUTTONPRESSED,
    TB_ISBUTTONHIDDEN, TB_ISBUTTONINDETERMINATE, TB_ISBUTTONHIGHLIGHTED,
    TB_SETSTATE = WM_USER + 17, TB_GETSTATE, TB_ADDBITMAP, TB_ADDBUTTONSA, TB_INSERTBUTTONA_,
    TB_DELETEBUTTON, TB_GETBUTTON, TB_BUTTONCOUNT, TB_COMMANDTOINDEX, TB_SAVERESTOREA, TB_CUSTOMIZE,
    TB_ADDSTRINGA, TB_GETITEMRECT, TB_BUTTONSTRUCTSIZE_, TB_SETBUTTONSIZE_, TB_SETBITMAPSIZE_,
    TB_AUTOSIZE_, TB_GETTOOLTIPS = WM_USER + 35, TB_SETTOOLTIPS, TB_SETPARENT,
    TB_SETROWS = WM_USER + 39, TB_GETROWS, TB_SETCMDID = WM_USER + 42, TB_CHANGEBITMAP, TB_GETBITMAP,
    TB_GETBUTTONTEXTA, TB_REPLACEBITMAP, TB_SETINDENT, TB_SETIMAGELIST, TB_GETIMAGELIST,
    TB_LOADIMAGES, TB_GETRECT, TB_SETHOTIMAGELIST, TB_GETHOTIMAGELIST, TB_SETDISABLEDIMAGELIST,
    TB_GETDISABLEDIMAGELIST, TB_SETSTYLE, TB_GETSTYLE, TB_GETBUTTONSIZE_, TB_SETBUTTONWIDTH,
    TB_SETMAXTEXTROWS, TB_GETTEXTROWS, TB_GETOBJECT, TB_GETBUTTONINFOW, TB_SETBUTTONINFOW,
    TB_GETBUTTONINFOA, TB_SETBUTTONINFOA, TB_INSERTBUTTONW, TB_ADDBUTTONSW_, TB_HITTEST,
    TB_SETDRAWTEXTFLAGS, TB_GETHOTITEM, TB_SETHOTITEM, TB_SETANCHORHIGHLIGHT, TB_GETANCHORHIGHLIGHT,
    TB_GETBUTTONTEXTW, TB_SAVERESTOREW, TB_ADDSTRINGW, TB_MAPACCELERATORA, TB_GETINSERTMARK,
    TB_SETINSERTMARK, TB_INSERTMARKHITTEST, TB_MOVEBUTTON, TB_GETMAXSIZE, TB_SETEXTENDEDSTYLE,
    TB_GETEXTENDEDSTYLE, TB_GETPADDING, TB_SETPADDING, TB_SETINSERTMARKCOLOR, TB_GETINSERTMARKCOLOR,
    TB_MAPACCELERATORW, TB_GETSTRINGW, TB_GETSTRINGA, TB_SETBOUNDINGSIZE, TB_SETHOTITEM2,
    TB_HASACCELERATOR, TB_SETLISTGAP, TB_GETIMAGELISTCOUNT = WM_USER + 98, TB_GETIDEALSIZE,
    TB_GETMETRICS = WM_USER + 101, TB_SETMETRICS, TB_GETITEMDROPDOWNRECT, TB_SETPRESSEDIMAGELIST,
    TB_GETPRESSEDIMAGELIST,
};
constexpr u32 CCM_SETUNICODEFORMAT = 0x2005, CCM_GETUNICODEFORMAT = 0x2006,
              CCM_SETVERSION = 0x2007, CCM_GETVERSION = 0x2008, CCM_SETWINDOWTHEME = 0x200B;
constexpr u32 WM_CREATE_ = 0x0001, WM_SIZE_ = 0x0005, WM_SETREDRAW_ = 0x000B, WM_PAINT_ = 0x000F,
              WM_ERASEBKGND_ = 0x0014, WM_SETFONT_ = 0x0030, WM_GETFONT_ = 0x0031,
              WM_NOTIFY_ = 0x004E, WM_NOTIFYFORMAT_ = 0x0055, WM_STYLECHANGED_ = 0x007D,
              WM_NCDESTROY_ = 0x0082, WM_KEYDOWN_ = 0x0100, WM_COMMAND_ = 0x0111,
              WM_MOUSEMOVE_ = 0x0200, WM_LBUTTONDOWN_ = 0x0201, WM_LBUTTONUP_ = 0x0202,
              WM_LBUTTONDBLCLK_ = 0x0203, WM_RBUTTONUP_ = 0x0205, WM_RBUTTONDBLCLK_ = 0x0206,
              WM_CAPTURECHANGED_ = 0x0215, WM_MOUSELEAVE_ = 0x02A3, WM_PRINT_ = 0x0317,
              WM_PRINTCLIENT_ = 0x0318;
constexpr u32 PRF_CLIENT = 0x4, PRF_ERASEBKGND = 0x8;
constexpr u32 NF_QUERY = 3, NF_REQUERY = 4, NFR_ANSI = 1, NFR_UNICODE = 2;
constexpr i32 NM_CLICK = -2, NM_DBLCLK = -3, NM_RCLICK = -5, NM_RDBLCLK = -6, NM_CUSTOMDRAW = -12,
              NM_RELEASEDCAPTURE = -16, NM_LDOWN = -20;
constexpr i32 TTN_GETDISPINFOA = -520, TTN_GETDISPINFOW = -530;
constexpr u32 CDDS_PREPAINT = 0x1, CDDS_POSTPAINT = 0x2, CDDS_PREERASE = 0x3, CDDS_POSTERASE = 0x4,
              CDDS_ITEM = 0x10000;
constexpr u32 CDRF_NEWFONT = 0x2, CDRF_SKIPDEFAULT = 0x4, CDRF_NOTIFYPOSTPAINT = 0x10,
              CDRF_NOTIFYITEMDRAW = 0x20, CDRF_NOTIFYPOSTERASE = 0x40;
constexpr u32 CDIS_SELECTED = 0x1, CDIS_DISABLED = 0x4, CDIS_CHECKED = 0x8, CDIS_HOT = 0x40,
              CDIS_MARKED = 0x80, CDIS_INDETERMINATE = 0x100;
constexpr u32 DT_CENTER = 0x1, DT_VCENTER = 0x4, DT_WORDBREAK = 0x10, DT_SINGLELINE = 0x20,
              DT_NOPREFIX = 0x800, DT_END_ELLIPSIS = 0x8000;
constexpr u32 COLOR_HIGHLIGHT = 13, COLOR_HIGHLIGHTTEXT = 14, COLOR_BTNFACE = 15, COLOR_GRAYTEXT = 17,
              COLOR_BTNTEXT = 18, COLOR_BTNHIGHLIGHT = 20;
constexpr i32 TRANSPARENT_BK = 1, OPAQUE_BK = 2;
constexpr u32 VK_RETURN = 0x0D, VK_SPACE = 0x20, VK_LEFT = 0x25, VK_UP = 0x26, VK_RIGHT = 0x27,
              VK_DOWN = 0x28, VK_SHIFT = 0x10, VK_MENU = 0x12;
constexpr i32 INFOTIPSIZE = 1024;
constexpr u64 kHinstCommctrl32 = 0xFFFFFFFFull, kHinstCommctrl64 = ~0ull;
constexpr u64 E_NOINTERFACE_ = 0x80004002ull;
// The macOS toolbar palette (light appearance).
constexpr u32 kSeparator = 0x00C8C8C8u, kHot = 0x00E4E4E4u, kPressed = 0x00C9C9C9u,
              kChecked = 0x00D7D7D7u, kHotChecked = 0x00CDCDCDu, kBorder = 0x00B9B9B9u;

void unimplemented(const char* what) {
    static std::mutex mutex;
    static std::vector<std::string> seen;
    std::lock_guard lock(mutex);
    if (std::find(seen.begin(), seen.end(), what) != seen.end()) return;
    seen.emplace_back(what);
    std::fprintf(stderr, "[vitreo] UNIMPLEMENTED comctl32!%s\n", what);
}

/// The text a TBBUTTON iString / TBBUTTONINFO pszText names.
std::u16string read_text(Marshaler& m, GuestAddr p, bool wide) {
    std::u16string out;
    if (wide) {
        for (u32 i = 0; i < 4096; ++i) {
            const u16 ch = m.read_u16(p + i * 2).value_or(0);
            if (ch == 0) break;
            out.push_back(ch);
        }
    } else {
        auto s = m.read_ansi_string(p);
        if (s.is_ok()) {
            const std::wstring w = ansi_text::text_from_acp(s.value());
            for (wchar_t c : w) out.push_back(static_cast<char16_t>(c));
        }
    }
    return out;
}

/// Write @p text to a caller buffer (wide or ANSI), NUL-terminated.
void write_text(Marshaler& m, GuestAddr p, const std::u16string& text, bool wide) {
    if (wide) {
        for (usize i = 0; i < text.size(); ++i) (void)m.write_u16(p + i * 2, text[i]);
        (void)m.write_u16(p + text.size() * 2, 0);
    } else {
        std::wstring w(text.begin(), text.end());
        const std::string a = ansi_text::text_to_acp(w);
        (void)m.memory().write_bytes(p, reinterpret_cast<const u8*>(a.data()), a.size());
        (void)m.write_u8(p + a.size(), 0);
    }
}

usize ansi_length(const std::u16string& text) {
    return ansi_text::text_to_acp(std::wstring(text.begin(), text.end())).size();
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

/// A button text as drawn: "&&" is "&", a lone "&" is dropped.
std::u16string strip_prefix(const std::u16string& text) {
    std::u16string out;
    for (usize i = 0; i < text.size(); ++i) {
        if (text[i] == u'&') {
            if (i + 1 < text.size() && text[i + 1] == u'&') { out.push_back(u'&'); ++i; }
            continue;
        }
        out.push_back(text[i]);
    }
    return out;
}

/// SF Symbols standing in for the HINST_COMMCTRL standard images
/// (commctrl.h STD_*, VIEW_*, HIST_* order). Vitreo's own art from AppKit:
/// no Windows-derived pixels.
const char* const kStdSymbols[] = {
    "scissors", "doc.on.doc", "doc.on.clipboard", "arrow.uturn.backward", "arrow.uturn.forward",
    "trash", "doc.badge.plus", "folder", "square.and.arrow.down", "doc.text.magnifyingglass",
    "info.circle", "questionmark.circle", "magnifyingglass", "arrow.left.arrow.right", "printer"};
const char* const kViewSymbols[] = {
    "square.grid.2x2", "square.grid.3x3", "list.bullet", "list.bullet.rectangle", "textformat",
    "arrow.up.arrow.down", "calendar", "doc.text", "arrow.turn.left.up", "network",
    "network.slash", "folder.badge.plus", "chevron.down"};
const char* const kHistSymbols[] = {"arrow.backward", "arrow.forward", "star", "star.circle",
                                    "sidebar.left"};

/// Per-thread guest scratch for the toolbar's notification structures.
struct Scratch {
    GuestAddr base = 0;
    u32 used = 0;
    const void* memory = nullptr;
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
        t_scratch.base = m.memory().map_first_fit(0x10700000, kScratchSize, MemoryProtection::ReadWrite);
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

void put_ptr(Marshaler& m, GuestAddr at, u64 v) {
    if (m.cpu_is_64bit()) (void)m.write_u64(at, v);
    else (void)m.write_u32(at, static_cast<u32>(v));
}
u64 get_ptr(Marshaler& m, GuestAddr at) {
    return m.cpu_is_64bit() ? m.read_u64(at).value_or(0) : m.read_u32(at).value_or(0);
}
void put_rect(Marshaler& m, GuestAddr p, const ToolbarRect& r) {
    (void)m.write_u32(p, static_cast<u32>(r.left)); (void)m.write_u32(p + 4, static_cast<u32>(r.top));
    (void)m.write_u32(p + 8, static_cast<u32>(r.right)); (void)m.write_u32(p + 12, static_cast<u32>(r.bottom));
}
ToolbarRect get_rect(Marshaler& m, GuestAddr p) {
    return {static_cast<i32>(m.read_u32(p).value_or(0)), static_cast<i32>(m.read_u32(p + 4).value_or(0)),
            static_cast<i32>(m.read_u32(p + 8).value_or(0)), static_cast<i32>(m.read_u32(p + 12).value_or(0))};
}

/// TBBUTTON {int iBitmap; int idCommand; BYTE fsState; BYTE fsStyle;
/// BYTE bReserved[2 x86 / 6 x64]; DWORD_PTR dwData; INT_PTR iString}.
void put_tbbutton(Marshaler& m, GuestAddr p, const ToolbarButtonModel& b) {
    const bool x64 = m.cpu_is_64bit();
    (void)m.write_u32(p, static_cast<u32>(b.image));
    (void)m.write_u32(p + 4, b.command);
    (void)m.write_u8(p + 8, b.state);
    (void)m.write_u8(p + 9, b.style);
    put_ptr(m, p + (x64 ? 16 : 12), b.data);
    put_ptr(m, p + (x64 ? 24 : 16), b.string_ref);
}

windowing::Point lparam_point(u64 lParam) {
    return {static_cast<i16>(lParam & 0xFFFF), static_cast<i16>((lParam >> 16) & 0xFFFF)};
}

bool visible(const ToolbarRect& rc) { return rc.right > rc.left && rc.bottom > rc.top; }

/// A filled rectangle with its four corner pixels left out (a soft round).
void fill_soft(GdiManager& gdi, u32 dc, const ToolbarRect& r, u32 color) {
    if (r.right - r.left < 3 || r.bottom - r.top < 3) {
        (void)gdi.fill_rect_gdi(dc, r.left, r.top, r.right, r.bottom, color);
        return;
    }
    (void)gdi.fill_rect_gdi(dc, r.left + 1, r.top, r.right - 1, r.bottom, color);
    (void)gdi.fill_rect_gdi(dc, r.left, r.top + 1, r.left + 1, r.bottom - 1, color);
    (void)gdi.fill_rect_gdi(dc, r.right - 1, r.top + 1, r.right, r.bottom - 1, color);
}
void frame_soft(GdiManager& gdi, u32 dc, const ToolbarRect& r, u32 color) {
    if (r.right - r.left < 3 || r.bottom - r.top < 3) return;
    (void)gdi.fill_rect_gdi(dc, r.left + 1, r.top, r.right - 1, r.top + 1, color);
    (void)gdi.fill_rect_gdi(dc, r.left + 1, r.bottom - 1, r.right - 1, r.bottom, color);
    (void)gdi.fill_rect_gdi(dc, r.left, r.top + 1, r.left + 1, r.bottom - 1, color);
    (void)gdi.fill_rect_gdi(dc, r.right - 1, r.top + 1, r.right, r.bottom - 1, color);
}
/// The drop-down glyph: a 7x4 downward triangle centred on (cx, cy).
void draw_arrow(GdiManager& gdi, u32 dc, i32 cx, i32 cy, u32 color) {
    for (i32 row = 0; row < 4; ++row)
        (void)gdi.fill_rect_gdi(dc, cx - 3 + row, cy - 2 + row, cx + 4 - row, cy - 1 + row, color);
}

} // namespace

// =============================================================================
// State and layout services
// =============================================================================

namespace {
struct TextContext { GdiManager* gdi; u32 dc; };
i32 gdi_text_width(const std::u16string& text, void* ctx) {
    auto* c = static_cast<TextContext*>(ctx);
    i32 w = 0, h = 0;
    if (c->gdi && c->dc) (void)c->gdi->text_extent(c->dc, text, w, h);
    else w = static_cast<i32>(text.size()) * 7;
    return w;
}
} // namespace

ToolbarModel& MessageSendManager::toolbar_model(windowing::HWND hwnd) {
    auto& model = m_toolbars[hwnd];
    if (!model.created) {
        model.created = true;
        if (auto* win = m_hwnd_mgr.find(hwnd)) model.unicode = win->unicode;
    }
    return model;
}

ToolbarLayout MessageSendManager::toolbar_layout_for(windowing::HWND hwnd, const ToolbarModel& model) {
    auto* win = m_hwnd_mgr.find(hwnd);
    const u32 style = win ? win->style : 0;
    const i32 client = win ? win->client_rect.right - win->client_rect.left : 0;
    TextContext ctx{m_gdi_manager, 0};
    u32 font = 0, old = 0;
    if (m_gdi_manager) {
        ctx.dc = m_gdi_manager->create_compatible_dc(0);
        font = win && win->hfont ? static_cast<u32>(win->hfont)
                                 : m_gdi_manager->get_stock_object(DEFAULT_GUI_FONT_ID);
        if (ctx.dc && font) old = m_gdi_manager->select_object(ctx.dc, font);
    }
    ToolbarModel copy = model;
    if (ctx.dc) {
        i32 w = 0, h = 0;
        (void)m_gdi_manager->text_extent(ctx.dc, u"Wy", w, h);
        copy.text_height = h;
    } else {
        copy.text_height = 15;
    }
    ToolbarLayout layout = toolbar_layout(copy, style, client, gdi_text_width, &ctx);
    if (ctx.dc) {
        if (old) (void)m_gdi_manager->select_object(ctx.dc, old);
        (void)m_gdi_manager->delete_dc(ctx.dc);
    }
    return layout;
}

void MessageSendManager::toolbar_invalidate(windowing::HWND hwnd) {
    bool redraw = true;
    {
        std::lock_guard lock(m_control_state_mutex);
        if (auto it = m_toolbars.find(hwnd); it != m_toolbars.end()) redraw = it->second.redraw;
    }
    if (redraw && m_paint_mgr) (void)m_paint_mgr->invalidate_rect(static_cast<u64>(hwnd), nullptr, true);
}

windowing::HWND MessageSendManager::toolbar_target(windowing::HWND hwnd) {
    windowing::HWND target = 0;
    {
        std::lock_guard lock(m_control_state_mutex);
        if (auto it = m_toolbars.find(hwnd); it != m_toolbars.end()) target = it->second.parent_override;
    }
    // TB_SETPARENT names the window notifications go to; otherwise the
    // parent (past a rebar hosting the toolbar as a band child).
    return target ? target : control_notify_target(hwnd);
}

void MessageSendManager::toolbar_set_exact_button_size(windowing::HWND hwnd, i32 cx, i32 cy) {
    {
        std::lock_guard lock(m_control_state_mutex);
        auto& model = toolbar_model(hwnd);
        model.button_cx = cx;
        model.button_cy = cy;
        model.button_size_explicit = true;
        // The exact size overrides the bitmap minimum: keep the bitmap no
        // larger than the button's content area.
        model.bitmap_cx = std::min(model.bitmap_cx, std::max(0, cx - model.padding_cx));
        model.bitmap_cy = std::min(model.bitmap_cy, std::max(0, cy - model.padding_cy));
    }
    toolbar_invalidate(hwnd);
}

void MessageSendManager::toolbar_resize_to_parent(windowing::HWND hwnd) {
    // TB_AUTOSIZE / WM_SIZE: the parent's client width, the buttons'
    // height (+2 for the divider), along the top (CCS_BOTTOM: the bottom).
    // CCS_NORESIZE keeps the given size; CCS_NOPARENTALIGN keeps the
    // position and width (Learn "Common Control Styles").
    auto* win = m_hwnd_mgr.find(hwnd);
    auto* parent = win ? m_hwnd_mgr.find(win->parent) : nullptr;
    if (!win || !parent || (win->style & CCS_NORESIZE)) return;
    ToolbarModel model;
    {
        std::lock_guard lock(m_control_state_mutex);
        model = toolbar_model(hwnd);
    }
    const ToolbarLayout layout = toolbar_layout_for(hwnd, model);
    const bool divider = (win->style & CCS_NODIVIDER) == 0;
    const i32 height = std::max(layout.height, layout.base_cy + 2 * model.bar_pad_cy) + (divider ? 2 : 0);
    const i32 pw = parent->client_rect.right - parent->client_rect.left;
    const i32 ph = parent->client_rect.bottom - parent->client_rect.top;
    i32 x = win->rect.left, y = win->rect.top, w = win->rect.right - win->rect.left;
    if (!(win->style & CCS_NOPARENTALIGN)) {
        x = 0;
        w = pw;
        const u32 align = win->style & 3u;
        if (align == CCS_BOTTOM) y = ph - height;
        else if (align != CCS_NOMOVEY) y = 0;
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
    toolbar_invalidate(hwnd);
}

i32 MessageSendManager::toolbar_add_bitmap(Marshaler& m, windowing::HWND hwnd, ToolbarModel& model,
                                           u32 count, u64 instance, u64 id) {
    (void)hwnd;
    // TB_ADDBITMAP: the images go into the toolbar's own image list (bitmap
    // size), which TB_GETIMAGELIST returns (comctl_bars_probe tbex_std:
    // IDB_STD_SMALL_COLOR -> 15 images at 16x16).
    const auto& svc = m_image_list_services;
    if (!svc.create || !svc.add_rgba) return -1;
    if (model.own_image_list == 0) {
        model.own_image_list = svc.create(model.bitmap_cx, model.bitmap_cy, 0x21u /*ILC_COLOR32|ILC_MASK*/);
        if (model.image_lists[0][0] == 0) model.image_lists[0][0] = model.own_image_list;
    }
    const u32 himl = static_cast<u32>(model.own_image_list);
    if (himl == 0) return -1;
    const bool commctrl = instance == kHinstCommctrl32 || instance == kHinstCommctrl64;
    if (commctrl) {
        const char* const* set = nullptr;
        usize n = 0;
        switch (id) {
            case 0: case 1: set = kStdSymbols; n = std::size(kStdSymbols); break;
            case 4: case 5: set = kViewSymbols; n = std::size(kViewSymbols); break;
            case 8: case 9: case 12: case 13: case 14: case 15:
                set = kHistSymbols; n = std::size(kHistSymbols); break;
            default: return -1;
        }
        i32 cx = model.bitmap_cx, cy = model.bitmap_cy;
        if (svc.size) (void)svc.size(himl, cx, cy);
        std::vector<u8> strip(static_cast<usize>(cx) * n * cy * 4, 0);
        for (usize i = 0; i < n; ++i) {
            std::vector<u8> glyph;
            if (!m_bridge.render_symbol_rgba(set[i], cx, cy, id == 14, glyph)) continue;
            for (i32 y = 0; y < cy; ++y)
                for (i32 x = 0; x < cx; ++x)
                    for (int c = 0; c < 4; ++c)
                        strip[((static_cast<usize>(y) * cx * n) + i * cx + x) * 4 + c] =
                            glyph[(static_cast<usize>(y) * cx + x) * 4 + c];
        }
        std::vector<u8> mask(static_cast<usize>(cx) * n * cy, 0);
        for (usize p = 0; p < mask.size(); ++p) mask[p] = strip[p * 4 + 3] == 0 ? 1 : 0;
        const i32 first = svc.add_rgba(himl, static_cast<i32>(cx * n), cy, strip, mask);
        if (first >= 0) model.own_bitmap_images += static_cast<i32>(n);
        return first;
    }
    if (instance == 0) {
        // nID is an HBITMAP.
        if (!svc.add_bitmap) return -1;
        const i32 first = svc.add_bitmap(himl, static_cast<u32>(id), 0);
        if (first >= 0) model.own_bitmap_images = svc.count ? svc.count(himl) : model.own_bitmap_images + static_cast<i32>(count);
        return first;
    }
    // A bitmap resource of module hInst: mapped like CreateMappedBitmap
    // (Learn TB_ADDBITMAP), light grey (the button face) transparent.
    if (id > 0xFFFF) return -1;
    auto dir = try_get_resource_dir_from_module(m.memory(), instance);
    if (!dir) return -1;
    auto res = windowing::find_resource(m.memory(), dir->image_base, dir->rsrc_rva, dir->rsrc_size,
                                        windowing::RT::BITMAP, static_cast<u16>(id));
    if (!res.data || !res.size) return -1;
    const auto file = dib_to_bmp_file(res.data, res.size);
    const auto bmp = decode_bmp_file(file);
    if (!bmp || bmp->width <= 0 || bmp->height <= 0) return -1;
    std::vector<u8> rgba = bmp->rgba;
    std::vector<u8> mask(static_cast<usize>(bmp->width) * bmp->height, 0);
    for (usize p = 0; p < mask.size(); ++p) {
        u8* px = rgba.data() + p * 4;
        if (px[0] == 192 && px[1] == 192 && px[2] == 192) { mask[p] = 1; px[0] = px[1] = px[2] = 0; }
        px[3] = 255;
    }
    const i32 width = bmp->width;
    const i32 first = svc.add_rgba(himl, width, bmp->height, rgba, mask);
    if (first >= 0) model.own_bitmap_images += width / std::max(1, model.bitmap_cx);
    return first;
}

bool MessageSendManager::toolbar_read_buttons(Marshaler& m, const ToolbarModel& model, GuestAddr at,
                                              u32 count, bool wide_text,
                                              std::vector<ToolbarButtonModel>& out) {
    // TBBUTTON {int iBitmap; int idCommand; BYTE fsState; BYTE fsStyle;
    // BYTE bReserved[2 x86 / 6 x64]; DWORD_PTR dwData; INT_PTR iString}.
    // The caller's TB_BUTTONSTRUCTSIZE is the stride; a smaller size gives
    // the leading fields only (comctl_bars_probe tbex_smallstruct).
    const bool x64 = m.cpu_is_64bit();
    const u32 full = x64 ? 32u : 20u;
    const u32 stride = model.struct_size;
    if (stride == 0 || at == 0) return false;
    for (u32 i = 0; i < count; ++i) {
        const GuestAddr p = at + static_cast<GuestAddr>(i) * stride;
        u8 raw[32]{};
        const u32 n = std::min(stride, full);
        if (m.memory().read_bytes(p, raw, n).is_err()) return false;
        auto rd32 = [&](u32 o) { return static_cast<u32>(raw[o] | raw[o + 1] << 8 | raw[o + 2] << 16 | static_cast<u32>(raw[o + 3]) << 24); };
        auto rd64 = [&](u32 o) { return static_cast<u64>(rd32(o)) | (static_cast<u64>(rd32(o + 4)) << 32); };
        ToolbarButtonModel b;
        b.image = static_cast<i32>(rd32(0));
        b.command = rd32(4);
        b.state = raw[8];
        b.style = raw[9];
        b.data = x64 ? rd64(16) : rd32(12);
        const u64 str = x64 ? rd64(24) : static_cast<u64>(static_cast<i64>(static_cast<i32>(rd32(16))));
        if (n < full) { b.data = 0; }
        const u64 sref = n < full ? static_cast<u64>(-1) : str;
        b.string_ref = sref;
        const bool is_ptr = x64 ? (sref > 0xFFFF && sref != ~0ull) : (sref > 0xFFFF && sref != 0xFFFFFFFFFFFFFFFFull);
        if (is_ptr) {
            b.text = read_text(m, static_cast<GuestAddr>(sref), wide_text);
            b.has_text = true;
        } else if (static_cast<i64>(sref) >= 0 && sref < model.strings.size()) {
            b.text = model.strings[sref];
            b.has_text = true;
        }
        out.push_back(std::move(b));
    }
    return true;
}

// =============================================================================
// Notifications
// =============================================================================

u64 MessageSendManager::toolbar_send_notify(Marshaler& m, windowing::HWND hwnd, i32 code, GuestAddr nm) {
    auto* win = window_data(hwnd);
    if (!win || nm == 0) return 0;
    const bool x64 = m.cpu_is_64bit();
    put_ptr(m, nm, hwnd);
    put_ptr(m, nm + (x64 ? 8 : 4), win->ctrl_id);
    (void)m.write_u32(nm + (x64 ? 16 : 8), static_cast<u32>(code));
    return send_message(toolbar_target(hwnd), WM_NOTIFY_, win->ctrl_id, nm);
}

u64 MessageSendManager::toolbar_mouse_notify(Marshaler& m, windowing::HWND hwnd, i32 code, i32 index,
                                             windowing::Point pt) {
    // NMMOUSE {NMHDR; DWORD_PTR dwItemSpec; DWORD_PTR dwItemData; POINT pt;
    // LPARAM dwHitInfo}: dwItemSpec the button's command identifier and
    // dwItemData its data, -1 on a separator or white space (Learn NM_LDOWN
    // / NM_RCLICK (toolbar)).
    u64 spec = ~0ull, data = 0;
    {
        std::lock_guard lock(m_control_state_mutex);
        auto& model = toolbar_model(hwnd);
        if (index >= 0 && static_cast<usize>(index) < model.buttons.size() &&
            !(model.buttons[static_cast<usize>(index)].style & BTNS_SEP)) {
            spec = model.buttons[static_cast<usize>(index)].command;
            data = model.buttons[static_cast<usize>(index)].data;
        }
    }
    ScratchFrame frame;
    const bool x64 = m.cpu_is_64bit();
    const GuestAddr nm = scratch_alloc(m, x64 ? 56 : 32);
    if (nm == 0) return 0;
    const u32 b = x64 ? 24 : 12;
    put_ptr(m, nm + b, x64 ? spec : (spec & 0xFFFFFFFFu));
    put_ptr(m, nm + b + (x64 ? 8 : 4), data);
    const u32 pt_off = b + (x64 ? 16 : 8);
    (void)m.write_u32(nm + pt_off, static_cast<u32>(pt.x));
    (void)m.write_u32(nm + pt_off + 4, static_cast<u32>(pt.y));
    return toolbar_send_notify(m, hwnd, code, nm);
}

u64 MessageSendManager::toolbar_custom_draw(Marshaler& m, windowing::HWND hwnd, u32 stage, u64 hdc,
                                            const ToolbarRect& rc, u64 spec, u32 state, u64 lparam,
                                            ToolbarCdColors* colors) {
    // NMTBCUSTOMDRAW {NMCUSTOMDRAW nmcd; HBRUSH hbrMonoDither; HBRUSH
    // hbrLines; HPEN hpenLines; COLORREF clrText, clrMark, clrTextHighlight,
    // clrBtnFace, clrBtnHighlight, clrHighlightHotTrack; RECT rcText; int
    // nStringBkMode, nHLStringBkMode, iListGap;} (commctrl.h): 160 bytes on
    // x64 (NMCUSTOMDRAW 80), 112 on x86 (NMCUSTOMDRAW 48).
    ScratchFrame frame;
    const bool x64 = m.cpu_is_64bit();
    const GuestAddr nm = scratch_alloc(m, x64 ? 160 : 112);
    if (nm == 0) return 0;
    const u32 b = x64 ? 24 : 12;
    (void)m.write_u32(nm + b, stage);
    put_ptr(m, nm + b + (x64 ? 8 : 4), hdc);
    const u32 r = b + (x64 ? 16 : 8);
    put_rect(m, nm + r, rc);
    put_ptr(m, nm + r + 16, spec);
    const u32 state_at = r + (x64 ? 24 : 20);
    (void)m.write_u32(nm + state_at, state);
    put_ptr(m, nm + r + (x64 ? 32 : 24), lparam);
    const u32 ext = x64 ? 80 : 48;
    const u32 clr = ext + (x64 ? 24 : 12);
    ToolbarCdColors defaults;
    ToolbarCdColors& c = colors ? *colors : defaults;
    (void)m.write_u32(nm + clr, c.text);
    (void)m.write_u32(nm + clr + 4, c.mark);
    (void)m.write_u32(nm + clr + 8, c.text_highlight);
    (void)m.write_u32(nm + clr + 12, c.face);
    (void)m.write_u32(nm + clr + 16, c.highlight);
    (void)m.write_u32(nm + clr + 20, c.hot_track);
    put_rect(m, nm + clr + 24, c.text_rect);
    (void)m.write_u32(nm + clr + 40, static_cast<u32>(c.string_bk_mode));
    (void)m.write_u32(nm + clr + 44, static_cast<u32>(c.hl_string_bk_mode));
    (void)m.write_u32(nm + clr + 48, static_cast<u32>(kDefaultListGap));
    const u64 ret = toolbar_send_notify(m, hwnd, NM_CUSTOMDRAW, nm);
    if (colors) {
        // The parent may change the item state and colours it is given.
        c.item_state = m.read_u32(nm + state_at).value_or(state);
        c.text = m.read_u32(nm + clr).value_or(c.text);
        c.mark = m.read_u32(nm + clr + 4).value_or(c.mark);
        c.text_highlight = m.read_u32(nm + clr + 8).value_or(c.text_highlight);
        c.face = m.read_u32(nm + clr + 12).value_or(c.face);
        c.highlight = m.read_u32(nm + clr + 16).value_or(c.highlight);
        c.hot_track = m.read_u32(nm + clr + 20).value_or(c.hot_track);
        c.text_rect = get_rect(m, nm + clr + 24);
        c.string_bk_mode = static_cast<i32>(m.read_u32(nm + clr + 40).value_or(1));
        c.hl_string_bk_mode = static_cast<i32>(m.read_u32(nm + clr + 44).value_or(2));
    }
    return ret;
}

bool MessageSendManager::toolbar_set_hot(Marshaler& m, windowing::HWND hwnd, i32 index, u32 flags) {
    // TBN_HOTITEMCHANGE {NMHDR; int idOld; int idNew; DWORD dwFlags}:
    // HICF_ENTERING when there was no hot item (idOld invalid),
    // HICF_LEAVING when there is none now (idNew invalid); a nonzero
    // return keeps the item from becoming hot (Learn).
    i32 old = -1;
    u32 old_id = 0, new_id = 0;
    {
        std::lock_guard lock(m_control_state_mutex);
        auto& model = toolbar_model(hwnd);
        if (index >= static_cast<i32>(model.buttons.size())) index = -1;
        old = model.hot_item;
        if (old == index) return true;
        if (old >= 0 && static_cast<usize>(old) < model.buttons.size()) old_id = model.buttons[static_cast<usize>(old)].command;
        if (index >= 0) new_id = model.buttons[static_cast<usize>(index)].command;
    }
    if (old < 0) flags |= HICF_ENTERING;
    if (index < 0) flags |= HICF_LEAVING;
    u64 veto = 0;
    {
        ScratchFrame frame;
        const bool x64 = m.cpu_is_64bit();
        const GuestAddr nm = scratch_alloc(m, x64 ? 40 : 24);
        const u32 b = x64 ? 24 : 12;
        if (nm) {
            (void)m.write_u32(nm + b, (flags & HICF_ENTERING) ? 0u : old_id);
            (void)m.write_u32(nm + b + 4, (flags & HICF_LEAVING) ? 0u : new_id);
            (void)m.write_u32(nm + b + 8, flags);
            veto = toolbar_send_notify(m, hwnd, TBN_HOTITEMCHANGE, nm);
        }
    }
    if (veto != 0) return false;
    {
        std::lock_guard lock(m_control_state_mutex);
        toolbar_model(hwnd).hot_item = index;
    }
    toolbar_invalidate(hwnd);
    return true;
}

void MessageSendManager::toolbar_activate(Marshaler& m, windowing::HWND hwnd, i32 index) {
    // A click on an enabled button: BTNS_CHECK toggles TBSTATE_CHECKED,
    // BTNS_CHECKGROUP checks it and unchecks the group's others; then the
    // owner gets WM_COMMAND(MAKEWPARAM(idCommand, BN_CLICKED), hwndToolbar)
    // (Learn "Toolbar Control" button styles, NM_CLICK (toolbar)).
    (void)m;
    u32 command = 0;
    {
        std::lock_guard lock(m_control_state_mutex);
        auto& model = toolbar_model(hwnd);
        if (index < 0 || static_cast<usize>(index) >= model.buttons.size()) return;
        auto& buttons = model.buttons;
        auto& b = buttons[static_cast<usize>(index)];
        if (!(b.state & TBSTATE_ENABLED) || (b.style & BTNS_SEP)) return;
        constexpr u8 group = BTNS_CHECK | BTNS_GROUP;
        if ((b.style & group) == group) {
            usize lo = static_cast<usize>(index), hi = lo;
            while (lo > 0 && (buttons[lo - 1].style & group) == group) --lo;
            while (hi + 1 < buttons.size() && (buttons[hi + 1].style & group) == group) ++hi;
            for (usize i = lo; i <= hi; ++i) buttons[i].state &= static_cast<u8>(~TBSTATE_CHECKED);
            b.state |= TBSTATE_CHECKED;
        } else if (b.style & BTNS_CHECK) {
            b.state ^= TBSTATE_CHECKED;
        }
        command = b.command;
    }
    toolbar_invalidate(hwnd);
    (void)send_message(toolbar_target(hwnd), WM_COMMAND_, command & 0xFFFFu, hwnd);
}

u32 MessageSendManager::toolbar_dropdown(Marshaler& m, windowing::HWND hwnd, i32 index) {
    // TBN_DROPDOWN (NMTOOLBAR {NMHDR; int iItem; TBBUTTON tbButton; int
    // cchText; LPTSTR pszText; RECT rcButton}): iItem is the button's
    // command identifier (only hdr and iItem are documented as valid). The
    // drop-down part shows pressed while the parent handles it.
    ToolbarButtonModel button;
    ToolbarModel copy;
    {
        std::lock_guard lock(m_control_state_mutex);
        auto& model = toolbar_model(hwnd);
        if (index < 0 || static_cast<usize>(index) >= model.buttons.size()) return TBDDRET_NODEFAULT;
        model.dropdown = index;
        button = model.buttons[static_cast<usize>(index)];
        copy = model;
    }
    toolbar_invalidate(hwnd);
    const ToolbarLayout layout = toolbar_layout_for(hwnd, copy);
    u64 r = 0;
    {
        ScratchFrame frame;
        const bool x64 = m.cpu_is_64bit();
        const GuestAddr nm = scratch_alloc(m, x64 ? 96 : 60);
        if (nm) {
            const u32 b = x64 ? 24 : 12;
            (void)m.write_u32(nm + b, button.command);
            put_tbbutton(m, nm + (x64 ? 32 : 16), button);
            put_rect(m, nm + (x64 ? 80 : 44), layout.rects[static_cast<usize>(index)]);
            r = toolbar_send_notify(m, hwnd, TBN_DROPDOWN, nm);
        }
    }
    {
        std::lock_guard lock(m_control_state_mutex);
        if (auto it = m_toolbars.find(hwnd); it != m_toolbars.end()) it->second.dropdown = -1;
    }
    toolbar_invalidate(hwnd);
    return static_cast<u32>(r);
}

void MessageSendManager::toolbar_release(Marshaler& m, windowing::HWND hwnd) {
    {
        std::lock_guard lock(m_control_state_mutex);
        auto& model = toolbar_model(hwnd);
        model.pressed = -1;
        model.press_inside = false;
    }
    if (m_hwnd_mgr.get_capture() == hwnd && m_capture_hook) m_capture_hook(windowing::NULL_HWND);
    {
        ScratchFrame frame;
        (void)toolbar_send_notify(m, hwnd, NM_RELEASEDCAPTURE, scratch_alloc(m, m.cpu_is_64bit() ? 24 : 12));
    }
    toolbar_invalidate(hwnd);
}

i32 MessageSendManager::toolbar_callback_image(Marshaler& m, windowing::HWND hwnd, i32 index) {
    // I_IMAGECALLBACK: TBN_GETDISPINFO (NMTBDISPINFO {NMHDR; DWORD dwMask;
    // int idCommand; DWORD_PTR lParam; int iImage; LPTSTR pszText; int
    // cchText}) with TBNF_IMAGE; TBNF_DI_SETITEM keeps the answer.
    ToolbarButtonModel b;
    bool unicode = true;
    {
        std::lock_guard lock(m_control_state_mutex);
        auto& model = toolbar_model(hwnd);
        if (index < 0 || static_cast<usize>(index) >= model.buttons.size()) return I_IMAGENONE;
        b = model.buttons[static_cast<usize>(index)];
        unicode = model.unicode;
    }
    ScratchFrame frame;
    const bool x64 = m.cpu_is_64bit();
    const GuestAddr nm = scratch_alloc(m, x64 ? 64 : 36);
    if (nm == 0) return I_IMAGENONE;
    const u32 base = x64 ? 24 : 12;
    (void)m.write_u32(nm + base, TBNF_IMAGE);
    (void)m.write_u32(nm + base + 4, b.command);
    put_ptr(m, nm + base + 8, b.data);
    const u32 image_at = base + (x64 ? 16 : 12);
    (void)m.write_u32(nm + image_at, static_cast<u32>(I_IMAGECALLBACK));
    (void)toolbar_send_notify(m, hwnd, unicode ? TBN_GETDISPINFOW : TBN_GETDISPINFOA, nm);
    const i32 image = static_cast<i32>(m.read_u32(nm + image_at).value_or(static_cast<u32>(I_IMAGENONE)));
    const u32 mask = m.read_u32(nm + base).value_or(0);
    if (mask & TBNF_DI_SETITEM) {
        std::lock_guard lock(m_control_state_mutex);
        auto& model = toolbar_model(hwnd);
        if (static_cast<usize>(index) < model.buttons.size()) model.buttons[static_cast<usize>(index)].image = image;
    }
    return image;
}

void MessageSendManager::toolbar_update_tip(Marshaler& m, windowing::HWND hwnd, i32 index) {
    // TBSTYLE_TOOLTIPS: TBN_GETINFOTIP first (NMTBGETINFOTIP {NMHDR; LPTSTR
    // pszText; int cchTextMax; int iItem; LPARAM lParam}, iItem the command
    // identifier, INFOTIPSIZE characters); then TTN_GETDISPINFO
    // (NMTTDISPINFO, idFrom the command identifier); else the button text
    // (Learn TBN_GETINFOTIP: "the toolbar will use the item's text").
    auto* win = window_data(hwnd);
    if (!win || !(win->style & TBSTYLE_TOOLTIPS)) return;
    ToolbarButtonModel b;
    bool unicode = true, already = false;
    u64 tooltip_hwnd = 0;
    ToolbarModel copy;
    {
        std::lock_guard lock(m_control_state_mutex);
        auto& model = toolbar_model(hwnd);
        already = model.tip_item == index;
        if (index >= 0 && static_cast<usize>(index) < model.buttons.size()) b = model.buttons[static_cast<usize>(index)];
        else index = -1;
        unicode = model.unicode;
        tooltip_hwnd = model.tooltips;
        copy = model;
    }
    if (already) return;
    if (index < 0 || (b.style & BTNS_SEP)) { toolbar_hide_tip(hwnd); return; }
    std::u16string tip;
    const bool x64 = m.cpu_is_64bit();
    {
        ScratchFrame frame;
        const u32 cb = unicode ? INFOTIPSIZE * 2 : INFOTIPSIZE;
        const GuestAddr nm = scratch_alloc(m, (x64 ? 48 : 28) + cb);
        if (nm) {
            const GuestAddr buf = nm + (x64 ? 48 : 28);
            const u32 base = x64 ? 24 : 12;
            put_ptr(m, nm + base, buf);
            (void)m.write_u32(nm + base + (x64 ? 8 : 4), static_cast<u32>(INFOTIPSIZE));
            (void)m.write_u32(nm + base + (x64 ? 12 : 8), b.command);
            put_ptr(m, nm + base + (x64 ? 16 : 12), b.data);
            (void)toolbar_send_notify(m, hwnd, unicode ? TBN_GETINFOTIPW : TBN_GETINFOTIPA, nm);
            const GuestAddr p = static_cast<GuestAddr>(get_ptr(m, nm + base));
            if (p) tip = read_text(m, p, unicode);
        }
    }
    if (tip.empty() && window_data(hwnd)) {
        // NMTTDISPINFO {NMHDR; LPTSTR lpszText; TCHAR szText[80]; HINSTANCE
        // hinst; UINT uFlags; LPARAM lParam}.
        ScratchFrame frame;
        const u32 chars = unicode ? 160 : 80;
        const u32 sz_at = x64 ? 32 : 16;
        const u32 hinst_at = sz_at + chars + (x64 ? 0 : 0);
        const u32 size = hinst_at + (x64 ? 24 : 12);
        const GuestAddr nm = scratch_alloc(m, size);
        if (nm) {
            put_ptr(m, nm + (x64 ? 24 : 12), nm + sz_at);
            auto* w = window_data(hwnd);
            put_ptr(m, nm, tooltip_hwnd ? tooltip_hwnd : hwnd);
            put_ptr(m, nm + (x64 ? 8 : 4), b.command);
            (void)m.write_u32(nm + (x64 ? 16 : 8), static_cast<u32>(unicode ? TTN_GETDISPINFOW : TTN_GETDISPINFOA));
            (void)send_message(toolbar_target(hwnd), WM_NOTIFY_, w ? w->ctrl_id : 0, nm);
            const u64 text = get_ptr(m, nm + (x64 ? 24 : 12));
            const u64 hinst = get_ptr(m, nm + hinst_at);
            if (text > 0xFFFF && text != (x64 ? ~0ull : 0xFFFFFFFFull)) {
                tip = read_text(m, static_cast<GuestAddr>(text), unicode);
            } else if (text != 0 && hinst != 0 && text <= 0xFFFF) {
                tip = load_string_resource(m, hinst, static_cast<u32>(text));
            }
        }
    }
    if (tip.empty()) tip = strip_prefix(b.text);
    if (!window_data(hwnd)) return;
    {
        std::lock_guard lock(m_control_state_mutex);
        toolbar_model(hwnd).tip_item = tip.empty() ? -2 : index;
    }
    if (tip.empty()) { m_bridge.hide_tooltip(hwnd); return; }
    const ToolbarLayout layout = toolbar_layout_for(hwnd, copy);
    const auto& rc = layout.rects[static_cast<usize>(index)];
    const auto origin = client_origin_to_desktop(m_hwnd_mgr, hwnd);
    m_bridge.show_tooltip(hwnd, std::wstring(tip.begin(), tip.end()), origin.x + rc.left, origin.y + rc.bottom + 2);
}

void MessageSendManager::toolbar_hide_tip(windowing::HWND hwnd) {
    bool shown = false;
    {
        std::lock_guard lock(m_control_state_mutex);
        if (auto it = m_toolbars.find(hwnd); it != m_toolbars.end()) {
            shown = it->second.tip_item != -2;
            it->second.tip_item = -2;
        }
    }
    if (shown) m_bridge.hide_tooltip(hwnd);
}

// =============================================================================
// Painting
// =============================================================================

void MessageSendManager::toolbar_erase(Marshaler& m, windowing::HWND hwnd, u64 hdc) {
    // WM_ERASEBKGND: TBSTYLE_CUSTOMERASE brackets it with CDDS_PREERASE /
    // CDDS_POSTERASE (Learn "Toolbar Control and Button Styles"). A flat or
    // transparent toolbar shows its parent's background (the parent erases
    // into the DC moved to the toolbar's origin); a plain one the face colour.
    auto* win = window_data(hwnd);
    if (!win || !m_gdi_manager || hdc == 0) return;
    const u32 style = win->style;
    const i32 cw = win->client_rect.right - win->client_rect.left;
    const i32 ch = win->client_rect.bottom - win->client_rect.top;
    const ToolbarRect client{0, 0, cw, ch};
    u64 pre = 0;
    if (style & TBSTYLE_CUSTOMERASE) {
        pre = toolbar_custom_draw(m, hwnd, CDDS_PREERASE, hdc, client, 0, 0, 0, nullptr);
        win = window_data(hwnd);
        if (!win) return;
    }
    if (!(pre & CDRF_SKIPDEFAULT)) {
        auto& gdi = *m_gdi_manager;
        const u32 dc = static_cast<u32>(hdc);
        bool erased = false;
        if ((style & (TBSTYLE_FLAT | TBSTYLE_TRANSPARENT)) && win->parent) {
            i32 ox = 0, oy = 0;
            if (gdi.get_viewport_org(dc, ox, oy)) {
                (void)gdi.set_viewport_org(dc, ox - win->rect.left, oy - win->rect.top);
                erased = send_message(win->parent, WM_ERASEBKGND_, hdc, 0) != 0;
                (void)gdi.set_viewport_org(dc, ox, oy);
            }
            win = window_data(hwnd);
            if (!win) return;
        }
        if (!erased) (void)gdi.fill_rect_gdi(dc, 0, 0, cw, ch, sys_colors::get(COLOR_BTNFACE));
    }
    if ((style & TBSTYLE_CUSTOMERASE) && (pre & CDRF_NOTIFYPOSTERASE))
        (void)toolbar_custom_draw(m, hwnd, CDDS_POSTERASE, hdc, client, 0, 0, 0, nullptr);
}

void MessageSendManager::toolbar_paint(Marshaler& m, windowing::HWND hwnd, u64 hdc) {
    auto* win = window_data(hwnd);
    if (!win || !m_gdi_manager || hdc == 0) return;
    const u32 style = win->style;
    const i32 cw = win->client_rect.right - win->client_rect.left;
    const i32 ch = win->client_rect.bottom - win->client_rect.top;
    const u64 font = win->hfont;
    ToolbarModel model;
    {
        std::lock_guard lock(m_control_state_mutex);
        model = toolbar_model(hwnd);
    }
    const ToolbarLayout layout = toolbar_layout_for(hwnd, model);
    const bool flat = (style & TBSTYLE_FLAT) != 0, list = (style & TBSTYLE_LIST) != 0;
    auto& gdi = *m_gdi_manager;
    const u32 dc = static_cast<u32>(hdc);
    const u32 f = font ? static_cast<u32>(font) : gdi.get_stock_object(DEFAULT_GUI_FONT_ID);
    const u32 old_font = f ? gdi.select_object(dc, f) : 0;
    const u32 old_color = gdi.set_text_color(dc, sys_colors::get(COLOR_BTNTEXT));
    const i32 old_mode = gdi.set_bk_mode(dc, TRANSPARENT_BK);
    const auto restore = [&] {
        (void)gdi.set_bk_mode(dc, old_mode);
        (void)gdi.set_text_color(dc, old_color);
        if (old_font) (void)gdi.select_object(dc, old_font);
    };

    const u64 pre = toolbar_custom_draw(m, hwnd, CDDS_PREPAINT, hdc, {0, 0, cw, ch}, 0, 0, 0, nullptr);
    if (!window_data(hwnd)) return;
    if (pre & CDRF_SKIPDEFAULT) { restore(); return; }
    if (!(style & CCS_NODIVIDER) && cw > 0) (void)gdi.fill_rect_gdi(dc, 0, 0, cw, 1, kSeparator);

    for (usize i = 0; i < model.buttons.size(); ++i) {
        const auto& b = model.buttons[i];
        const ToolbarRect rc = layout.rects[i];
        if (!visible(rc)) continue;
        if ((model.ex_style & TBSTYLE_EX_HIDECLIPPEDBUTTONS) && rc.right > cw) continue;
        if (b.style & BTNS_SEP) {
            // A separator: a hairline across the gap (vertical toolbars and
            // wrapped rows: along it).
            if (style & CCS_VERT) {
                const i32 y = (rc.top + rc.bottom) / 2;
                (void)gdi.fill_rect_gdi(dc, rc.left + 2, y, rc.right - 2, y + 1, kSeparator);
            } else {
                const i32 x = (rc.left + rc.right) / 2;
                (void)gdi.fill_rect_gdi(dc, x, rc.top + 3, x + 1, std::max(rc.top + 4, rc.bottom - 3), kSeparator);
            }
            continue;
        }
        const bool enabled = (b.state & TBSTATE_ENABLED) != 0;
        const bool pressing = model.pressed == static_cast<i32>(i) && model.press_inside;
        u32 state = 0;
        if ((b.state & TBSTATE_PRESSED) || pressing) state |= CDIS_SELECTED;
        if (!enabled) state |= CDIS_DISABLED;
        if (b.state & TBSTATE_CHECKED) state |= CDIS_CHECKED;
        if (model.hot_item == static_cast<i32>(i) && enabled) state |= CDIS_HOT;
        if (b.state & TBSTATE_MARKED) state |= CDIS_MARKED;
        if (b.state & TBSTATE_INDETERMINATE) state |= CDIS_INDETERMINATE;
        const ToolbarRect arrow = layout.arrows[i];
        const bool split = visible(arrow);
        // A whole-button drop-down shows pressed during its TBN_DROPDOWN.
        if (model.dropdown == static_cast<i32>(i) && !split) state |= CDIS_SELECTED;
        const bool whole = (b.style & BTNS_WHOLEDROPDOWN) != 0;
        ToolbarRect content = rc;
        if (split) content.right = arrow.left;
        if (whole) content.right = std::max(content.left, content.right - kDropArrowWidth);
        const bool shows_text = toolbar_button_shows_text(model, style, b);
        const bool has_image = b.image != I_IMAGENONE;
        ToolbarRect text_rc = content;
        if (has_image) {
            if (list) text_rc.left = content.left + model.padding_cx / 2 + model.bitmap_cx + kDefaultListGap;
            else text_rc.top = content.top + model.padding_cy / 2 + model.bitmap_cy + 1;
        } else if (list) {
            text_rc.left = content.left + model.padding_cx / 2;
        }
        ToolbarCdColors colors;
        colors.item_state = state;
        colors.text = sys_colors::get(COLOR_BTNTEXT);
        colors.mark = sys_colors::get(COLOR_HIGHLIGHT);
        colors.text_highlight = sys_colors::get(COLOR_HIGHLIGHTTEXT);
        colors.face = sys_colors::get(COLOR_BTNFACE);
        colors.highlight = sys_colors::get(COLOR_BTNHIGHLIGHT);
        colors.hot_track = sys_colors::get(COLOR_HIGHLIGHT);
        colors.string_bk_mode = TRANSPARENT_BK;
        colors.hl_string_bk_mode = OPAQUE_BK;
        colors.text_rect = text_rc;
        u64 item_ret = 0;
        if (pre & CDRF_NOTIFYITEMDRAW) {
            item_ret = toolbar_custom_draw(m, hwnd, CDDS_ITEM | CDDS_PREPAINT, hdc, rc, b.command, state,
                                           b.data, &colors);
            if (!window_data(hwnd)) return;
            state = colors.item_state;
            text_rc = colors.text_rect;
        }
        if (!(item_ret & CDRF_SKIPDEFAULT)) {
            const bool sel = (state & CDIS_SELECTED) != 0, hot = (state & CDIS_HOT) != 0;
            const bool checked = (state & CDIS_CHECKED) != 0, marked = (state & CDIS_MARKED) != 0;
            const bool disabled = (state & CDIS_DISABLED) != 0;
            const bool arrow_down = model.dropdown == static_cast<i32>(i);
            // Background.
            if (!(item_ret & TBCDRF_NOBACKGROUND)) {
                const ToolbarRect face = rc;
                if (marked && !(item_ret & TBCDRF_NOMARK)) fill_soft(gdi, dc, face, colors.mark);
                else if (sel && !(split && arrow_down)) fill_soft(gdi, dc, split ? content : face, kPressed);
                else if (checked) fill_soft(gdi, dc, face, hot ? kHotChecked : kChecked);
                else if (hot && (item_ret & TBCDRF_HILITEHOTTRACK)) fill_soft(gdi, dc, face, colors.hot_track);
                else if (hot) fill_soft(gdi, dc, face, kHot);
                else if (!flat && colors.face != sys_colors::get(COLOR_BTNFACE)) fill_soft(gdi, dc, face, colors.face);
                if (split && arrow_down) fill_soft(gdi, dc, arrow, kPressed);
            }
            // Edges: a non-flat toolbar's buttons are bordered; a flat
            // one's only while hot, pressed or checked.
            if (!(item_ret & TBCDRF_NOEDGES) && (!flat || sel || checked || (split && (hot || arrow_down)))) {
                frame_soft(gdi, dc, rc, kBorder);
                if (split) (void)gdi.fill_rect_gdi(dc, arrow.left, rc.top + 3, arrow.left + 1, rc.bottom - 3, kBorder);
            } else if (split && !flat) {
                (void)gdi.fill_rect_gdi(dc, arrow.left, rc.top + 3, arrow.left + 1, rc.bottom - 3, kBorder);
            }
            const i32 off = (sel && !(item_ret & TBCDRF_NOOFFSET)) ? 1 : 0;
            // Image.
            if (has_image) {
                i32 image = b.image;
                if (image == I_IMAGECALLBACK) {
                    image = toolbar_callback_image(m, hwnd, static_cast<i32>(i));
                    if (!window_data(hwnd)) return;
                }
                const auto& svc = m_image_list_services;
                if (image >= 0 && svc.display_rgba) {
                    const u32 list_index = (static_cast<u32>(image) >> 16) & 7u;
                    const i32 index = static_cast<i32>(static_cast<u32>(image) & 0xFFFFu);
                    u64 himl = 0;
                    bool dim = false;
                    if (sel && model.image_lists[3][list_index]) himl = model.image_lists[3][list_index];
                    else if (hot && model.image_lists[1][list_index]) himl = model.image_lists[1][list_index];
                    else if (disabled && model.image_lists[2][list_index]) himl = model.image_lists[2][list_index];
                    else {
                        himl = model.image_lists[0][list_index];
                        if (himl == 0 && list_index == 0) himl = model.own_image_list;
                        dim = (disabled && !(item_ret & TBCDRF_NOETCHEDEFFECT)) ||
                              (state & CDIS_INDETERMINATE);
                    }
                    std::vector<u8> rgba;
                    i32 iw = 0, ih = 0;
                    if (himl && svc.display_rgba(static_cast<u32>(himl), index, rgba, iw, ih) && iw > 0 && ih > 0) {
                        i32 x, y;
                        if (list || !shows_text) {
                            x = list && shows_text ? content.left + model.padding_cx / 2
                                                   : content.left + (content.right - content.left - iw) / 2;
                            y = content.top + (content.bottom - content.top - ih) / 2;
                        } else {
                            x = content.left + (content.right - content.left - iw) / 2;
                            y = content.top + model.padding_cy / 2;
                        }
                        const u32 bmp = gdi.create_bitmap_from_rgba(iw, ih, rgba);
                        const u32 mem = gdi.create_compatible_dc(dc);
                        if (bmp && mem) {
                            const u32 old = gdi.select_object(mem, bmp);
                            const u8 alpha = (item_ret & TBCDRF_BLENDICON) ? 128 : (dim ? 96 : 255);
                            (void)gdi.alpha_blend(dc, x + off, y + off, iw, ih, mem, 0, 0, iw, ih, alpha, true);
                            if (old) (void)gdi.select_object(mem, old);
                        }
                        if (mem) (void)gdi.delete_dc(mem);
                        if (bmp) (void)gdi.delete_object(bmp);
                    }
                }
            }
            // Text.
            if (shows_text) {
                u32 fmt = list ? (DT_VCENTER | DT_SINGLELINE)
                               : (DT_CENTER | (model.max_text_rows > 1 ? DT_WORDBREAK : DT_SINGLELINE));
                if (!has_image && !list) fmt |= DT_VCENTER | DT_SINGLELINE;
                if (b.style & BTNS_NOPREFIX) fmt |= DT_NOPREFIX;
                if (b.state & TBSTATE_ELLIPSES) fmt |= DT_END_ELLIPSIS;
                fmt = (fmt & ~model.draw_text_mask) | (model.draw_text_flags & model.draw_text_mask);
                const bool highlight = (hot && (item_ret & TBCDRF_HILITEHOTTRACK)) ||
                                       (marked && !(item_ret & TBCDRF_NOMARK));
                u32 color = disabled ? sys_colors::get(COLOR_GRAYTEXT)
                                     : (highlight ? colors.text_highlight : colors.text);
                if (disabled && (item_ret & TBCDRF_USECDCOLORS)) color = colors.text;
                (void)gdi.set_text_color(dc, color);
                (void)gdi.set_bk_mode(dc, highlight ? colors.hl_string_bk_mode : colors.string_bk_mode);
                i32 l = text_rc.left + off, t = text_rc.top + off, r = text_rc.right - 2 + off, btm = text_rc.bottom + off;
                if (!list) { l += 1; r = text_rc.right - 1 + off; }
                (void)gdi.draw_text_ex(dc, b.text, l, t, r, btm, fmt, nullptr);
                (void)gdi.set_bk_mode(dc, TRANSPARENT_BK);
            }
            // The drop-down glyph.
            if (split || whole) {
                const ToolbarRect a = split ? arrow : ToolbarRect{content.right, rc.top, rc.right, rc.bottom};
                const u32 color = disabled ? sys_colors::get(COLOR_GRAYTEXT) : colors.text;
                const i32 aoff = split ? ((split && arrow_down && !(item_ret & TBCDRF_NOOFFSET)) ? 1 : 0) : off;
                draw_arrow(gdi, dc, (a.left + a.right) / 2 + aoff, (a.top + a.bottom) / 2 + aoff, color);
            }
        }
        if ((pre & CDRF_NOTIFYITEMDRAW) && (item_ret & CDRF_NOTIFYPOSTPAINT)) {
            (void)toolbar_custom_draw(m, hwnd, CDDS_ITEM | CDDS_POSTPAINT, hdc, rc, b.command, state, b.data, nullptr);
            if (!window_data(hwnd)) return;
        }
        if (item_ret & CDRF_NEWFONT) {
            // The parent selected a font for that item only.
            if (f) (void)gdi.select_object(dc, f);
        }
        (void)gdi.set_text_color(dc, sys_colors::get(COLOR_BTNTEXT));
    }
    // The insertion mark (TB_SETINSERTMARK): a bar at the button's leading
    // or (TBIMHT_AFTER) trailing edge.
    if (model.mark_button >= 0 && static_cast<usize>(model.mark_button) < layout.rects.size()) {
        const auto& rc = layout.rects[static_cast<usize>(model.mark_button)];
        if (visible(rc)) {
            const i32 x = (model.mark_flags & TBIMHT_AFTER) ? rc.right : rc.left;
            (void)gdi.fill_rect_gdi(dc, x - 1, rc.top, x + 1, rc.bottom, model.mark_color & 0xFFFFFFu);
        }
    }
    if (pre & CDRF_NOTIFYPOSTPAINT) {
        (void)toolbar_custom_draw(m, hwnd, CDDS_POSTPAINT, hdc, {0, 0, cw, ch}, 0, 0, 0, nullptr);
        if (!window_data(hwnd)) return;
    }
    restore();
}

// =============================================================================
// Input
// =============================================================================

bool MessageSendManager::toolbar_input(Marshaler& m, windowing::HWND hwnd, u32 msg, u64 wParam, u64 lParam) {
    const auto done = [&](u64 v) { m.set_return(v); return true; };
    switch (msg) {
    case WM_MOUSEMOVE_: case WM_MOUSELEAVE_: case WM_LBUTTONDOWN_: case WM_LBUTTONDBLCLK_:
    case WM_LBUTTONUP_: case WM_RBUTTONUP_: case WM_RBUTTONDBLCLK_: case WM_CAPTURECHANGED_:
    case WM_KEYDOWN_:
        break;
    default:
        return false;
    }
    auto* win = window_data(hwnd);
    if (!win) return false;
    const u32 style = win->style;
    const auto pt = lparam_point(lParam);
    ToolbarModel model;
    {
        std::lock_guard lock(m_control_state_mutex);
        model = toolbar_model(hwnd);
    }
    const ToolbarLayout layout = toolbar_layout_for(hwnd, model);
    const auto usable = [&](i32 i) {
        if (i < 0 || static_cast<usize>(i) >= model.buttons.size()) return false;
        const auto& b = model.buttons[static_cast<usize>(i)];
        return !(b.style & BTNS_SEP) && (b.state & TBSTATE_ENABLED) && !(b.state & TBSTATE_HIDDEN);
    };

    switch (msg) {
    case WM_MOUSEMOVE_: {
        const ToolbarHit hit = toolbar_hit(layout, pt.x, pt.y);
        bool track = false, repaint = false;
        {
            std::lock_guard lock(m_control_state_mutex);
            auto& live = toolbar_model(hwnd);
            if (live.pressed >= 0) {
                const bool inside = hit.index == live.pressed;
                if (inside != live.press_inside) { live.press_inside = inside; repaint = true; }
            }
            if (!live.tracking_leave) { live.tracking_leave = true; track = true; }
        }
        if (track && m_track_leave_hook) m_track_leave_hook(hwnd);
        if (repaint) toolbar_invalidate(hwnd);
        // Hot tracking: TBSTYLE_FLAT (Learn "Toolbar Control and Button
        // Styles"), not while a button is held.
        if ((style & TBSTYLE_FLAT) && model.pressed < 0) {
            const i32 target = usable(hit.index) ? hit.index : -1;
            if (target != model.hot_item && !(target < 0 && model.anchor_highlight))
                (void)toolbar_set_hot(m, hwnd, target, HICF_MOUSE);
        }
        if (model.pressed < 0) toolbar_update_tip(m, hwnd, hit.index);
        return done(0);
    }
    case WM_MOUSELEAVE_: {
        {
            std::lock_guard lock(m_control_state_mutex);
            toolbar_model(hwnd).tracking_leave = false;
        }
        toolbar_hide_tip(hwnd);
        // TB_SETANCHORHIGHLIGHT keeps the hot item when the pointer leaves.
        if (model.hot_item >= 0 && !model.anchor_highlight && model.pressed < 0)
            (void)toolbar_set_hot(m, hwnd, -1, HICF_MOUSE);
        return done(0);
    }
    case WM_LBUTTONDOWN_: case WM_LBUTTONDBLCLK_: {
        toolbar_hide_tip(hwnd);
        const ToolbarHit hit = toolbar_hit(layout, pt.x, pt.y);
        if ((style & (CCS_ADJUSTABLE | TBSTYLE_ALTDRAG)) && m_key_state &&
            (((style & CCS_ADJUSTABLE) && (m_key_state(VK_SHIFT) & 0x8000)) ||
             ((style & TBSTYLE_ALTDRAG) && (m_key_state(VK_MENU) & 0x8000)))) {
            unimplemented("ToolbarWindow32: drag customisation (Shift/Alt+drag of CCS_ADJUSTABLE / TBSTYLE_ALTDRAG buttons)");
        }
        if (msg == WM_LBUTTONDBLCLK_) {
            (void)toolbar_mouse_notify(m, hwnd, NM_DBLCLK, hit.index, pt);
            if (!window_data(hwnd)) return done(0);
            if ((style & CCS_ADJUSTABLE) && hit.index < 0)
                unimplemented("TB_CUSTOMIZE: the Customize Toolbar dialog (double-click on a CCS_ADJUSTABLE toolbar)");
        }
        const bool ok = usable(hit.index);
        if (ok) {
            const auto& b = model.buttons[static_cast<usize>(hit.index)];
            if (hit.arrow || toolbar_whole_dropdown(model, b)) {
                // Learn TBN_DROPDOWN: a separate arrow sends it only from the
                // arrow; the other drop-down styles from the whole button.
                // NM_LDOWN follows it (Learn NM_LDOWN (toolbar)).
                const u32 r = toolbar_dropdown(m, hwnd, hit.index);
                if (!window_data(hwnd)) return done(0);
                const u64 stop = toolbar_mouse_notify(m, hwnd, NM_LDOWN, hit.index, pt);
                if (r != TBDDRET_TREATPRESSED || stop != 0 || !window_data(hwnd)) return done(0);
            } else {
                if (toolbar_mouse_notify(m, hwnd, NM_LDOWN, hit.index, pt) != 0 || !window_data(hwnd))
                    return done(0);
            }
        } else {
            (void)toolbar_mouse_notify(m, hwnd, NM_LDOWN, hit.index, pt);
            return done(0);
        }
        {
            std::lock_guard lock(m_control_state_mutex);
            auto& live = toolbar_model(hwnd);
            live.pressed = hit.index;
            live.press_inside = true;
        }
        if (m_capture_hook) m_capture_hook(hwnd);
        toolbar_invalidate(hwnd);
        return done(0);
    }
    case WM_LBUTTONUP_: {
        const ToolbarHit hit = toolbar_hit(layout, pt.x, pt.y);
        const i32 pressed = model.pressed;
        if (pressed < 0) {
            (void)toolbar_mouse_notify(m, hwnd, NM_CLICK, hit.index, pt);
            return done(0);
        }
        const bool inside = hit.index == pressed;
        toolbar_release(m, hwnd);
        if (!window_data(hwnd)) return done(0);
        if (inside) {
            // Learn NM_CLICK (toolbar): WM_COMMAND first, then NM_CLICK.
            toolbar_activate(m, hwnd, pressed);
            if (!window_data(hwnd)) return done(0);
            (void)toolbar_mouse_notify(m, hwnd, NM_CLICK, pressed, pt);
        }
        return done(0);
    }
    case WM_RBUTTONUP_: case WM_RBUTTONDBLCLK_: {
        toolbar_hide_tip(hwnd);
        const ToolbarHit hit = toolbar_hit(layout, pt.x, pt.y);
        const u64 r = toolbar_mouse_notify(m, hwnd, msg == WM_RBUTTONUP_ ? NM_RCLICK : NM_RDBLCLK, hit.index, pt);
        // FALSE lets the default processing run (DefWindowProc's WM_CONTEXTMENU).
        if (r == 0) return false;
        return done(0);
    }
    case WM_CAPTURECHANGED_: {
        if (static_cast<windowing::HWND>(lParam) == hwnd || model.pressed < 0) return false;
        {
            std::lock_guard lock(m_control_state_mutex);
            auto& live = toolbar_model(hwnd);
            live.pressed = -1;
            live.press_inside = false;
        }
        toolbar_invalidate(hwnd);
        return done(0);
    }
    case WM_KEYDOWN_: {
        // With the focus: the arrow keys move the hot item over the enabled
        // buttons (HICF_ARROWKEYS); Return / Space press the hot one.
        const u32 vk = static_cast<u32>(wParam);
        const i32 n = static_cast<i32>(model.buttons.size());
        if (vk == VK_LEFT || vk == VK_UP || vk == VK_RIGHT || vk == VK_DOWN) {
            const i32 step = (vk == VK_LEFT || vk == VK_UP) ? -1 : 1;
            i32 i = model.hot_item;
            if (i < 0) i = step > 0 ? -1 : n;
            for (i += step; i >= 0 && i < n; i += step) {
                if (usable(i)) { (void)toolbar_set_hot(m, hwnd, i, HICF_ARROWKEYS); break; }
            }
            return done(0);
        }
        if (vk == VK_RETURN || vk == VK_SPACE) {
            const i32 hot = model.hot_item;
            if (!usable(hot)) return false;
            const auto& b = model.buttons[static_cast<usize>(hot)];
            if (toolbar_whole_dropdown(model, b) || toolbar_has_split_arrow(model, b)) {
                if (toolbar_dropdown(m, hwnd, hot) != TBDDRET_TREATPRESSED) return done(0);
            }
            toolbar_activate(m, hwnd, hot);
            return done(0);
        }
        return false;
    }
    default:
        return false;
    }
}

// =============================================================================
// The class procedure
// =============================================================================

bool MessageSendManager::dispatch_toolbar_control(Marshaler& m, windowing::HWND hwnd, u32 msg,
                                                  u64 wParam, u64 lParam) {
    auto* win = window_data(hwnd);
    if (!win) return false;
    {
        auto name = win->control_class_name();
        for (auto& c : name) c = static_cast<wchar_t>(std::towlower(c));
        if (name != L"toolbarwindow32") return false;
    }
    if (toolbar_input(m, hwnd, msg, wParam, lParam)) return true;
    const auto done = [&](u64 v) { m.set_return(v); return true; };
    const bool x64 = m.cpu_is_64bit();
    const u32 ps = x64 ? 8u : 4u;

    // ---- Messages that call back into the guest (no state lock held) ----
    switch (msg) {
    case WM_CREATE_: {
        {
            std::lock_guard lock(m_control_state_mutex);
            (void)toolbar_model(hwnd);
        }
        if (win->style & TBSTYLE_TOOLTIPS)
            unimplemented("ToolbarWindow32: TBSTYLE_TOOLTIPS tooltip control window (TB_GETTOOLTIPS stays NULL; tips are shown natively)");
        if (win->style & TBSTYLE_REGISTERDROP)
            unimplemented("ToolbarWindow32: TBSTYLE_REGISTERDROP (TBN_GETOBJECT / IDropTarget)");
        return false;  // the default WM_CREATE processing continues
    }
    case WM_NCDESTROY_:
        toolbar_hide_tip(hwnd);
        {
            std::lock_guard lock(m_control_state_mutex);
            m_toolbars.erase(hwnd);
        }
        return false;
    case WM_NOTIFYFORMAT_: {
        if (lParam == NF_REQUERY) {
            const u64 r = send_message(toolbar_target(hwnd), WM_NOTIFYFORMAT_, hwnd, NF_QUERY);
            std::lock_guard lock(m_control_state_mutex);
            toolbar_model(hwnd).unicode = r != NFR_ANSI;
            return done(r);
        }
        std::lock_guard lock(m_control_state_mutex);
        return done(toolbar_model(hwnd).unicode ? NFR_UNICODE : NFR_ANSI);
    }
    case WM_PAINT_:
        if (wParam != 0) {
            toolbar_paint(m, hwnd, wParam);
        } else if (m_paint_mgr) {
            PaintStruct paint{};
            const u64 dc = m_paint_mgr->begin_paint(static_cast<u64>(hwnd), paint);
            if (dc != 0) {
                toolbar_paint(m, hwnd, dc);
                (void)m_paint_mgr->end_paint(static_cast<u64>(hwnd), paint);
            }
        } else {
            return false;
        }
        return done(0);
    case WM_PRINTCLIENT_: case WM_PRINT_:
        if (msg == WM_PRINT_ && !(lParam & PRF_CLIENT)) return false;
        if (lParam & PRF_ERASEBKGND) toolbar_erase(m, hwnd, wParam);
        toolbar_paint(m, hwnd, wParam);
        return done(0);
    case WM_ERASEBKGND_:
        toolbar_erase(m, hwnd, wParam);
        return done(1);
    case WM_SIZE_: case TB_AUTOSIZE_:
        toolbar_resize_to_parent(hwnd);
        toolbar_invalidate(hwnd);
        return done(0);
    case WM_STYLECHANGED_:
        toolbar_invalidate(hwnd);
        return false;
    case TB_SETSTYLE:
        win->style = (win->style & 0xFFFF0000u) | (static_cast<u32>(lParam) & 0xFFFFu);
        toolbar_invalidate(hwnd);
        return done(0);
    case TB_SETHOTITEM: case TB_SETHOTITEM2: {
        // Learn: returns the previous hot item's index (-1 none); the change
        // is notified with HICF_OTHER (TB_SETHOTITEM) or the given flags.
        i32 old = -1;
        {
            std::lock_guard lock(m_control_state_mutex);
            old = toolbar_model(hwnd).hot_item;
        }
        const i32 index = static_cast<i32>(static_cast<u32>(wParam));
        (void)toolbar_set_hot(m, hwnd, index < 0 ? -1 : index,
                              msg == TB_SETHOTITEM2 ? static_cast<u32>(lParam) : HICF_OTHER);
        return done(static_cast<u64>(static_cast<i64>(old)));
    }
    case TB_DELETEBUTTON: {
        // TBN_DELETINGBUTTON (NMTOOLBAR, iItem the command identifier)
        // before the button goes (Learn).
        ToolbarButtonModel b;
        {
            std::lock_guard lock(m_control_state_mutex);
            auto& model = toolbar_model(hwnd);
            if (wParam >= model.buttons.size()) return done(0);
            b = model.buttons[wParam];
        }
        {
            ScratchFrame frame;
            const GuestAddr nm = scratch_alloc(m, x64 ? 96 : 60);
            if (nm) {
                (void)m.write_u32(nm + (x64 ? 24 : 12), b.command);
                put_tbbutton(m, nm + (x64 ? 32 : 16), b);
                (void)toolbar_send_notify(m, hwnd, TBN_DELETINGBUTTON, nm);
            }
        }
        {
            std::lock_guard lock(m_control_state_mutex);
            auto& model = toolbar_model(hwnd);
            if (wParam >= model.buttons.size()) return done(0);
            model.buttons.erase(model.buttons.begin() + static_cast<std::ptrdiff_t>(wParam));
            const i32 n = static_cast<i32>(model.buttons.size());
            if (model.hot_item >= n) model.hot_item = -1;
            if (model.pressed >= n) { model.pressed = -1; model.press_inside = false; }
            if (model.mark_button >= n) model.mark_button = -1;
        }
        toolbar_resize_to_parent(hwnd);
        toolbar_invalidate(hwnd);
        return done(1);
    }
    case WM_SETREDRAW_: {
        {
            std::lock_guard lock(m_control_state_mutex);
            toolbar_model(hwnd).redraw = wParam != 0;
        }
        if (wParam) toolbar_invalidate(hwnd);
        return done(0);
    }
    default:
        break;
    }

    std::unique_lock lock(m_control_state_mutex);
    auto& model = toolbar_model(hwnd);
    bool relayout = false;
    u64 result = 0;
    auto find_command = [&](u64 id) -> i32 {
        for (usize i = 0; i < model.buttons.size(); ++i)
            if (model.buttons[i].command == static_cast<u32>(id)) return static_cast<i32>(i);
        return -1;
    };
    auto set_state_bit = [&](u8 bit, bool on) {
        const i32 i = find_command(wParam);
        if (i < 0) return 0ull;
        auto& st = model.buttons[static_cast<usize>(i)].state;
        const u8 next = on ? static_cast<u8>(st | bit) : static_cast<u8>(st & ~bit);
        if (next != st) { st = next; relayout = true; }
        return 1ull;
    };
    auto get_state_bit = [&](u8 bit) -> u64 {
        const i32 i = find_command(wParam);
        return i < 0 ? 0ull : ((model.buttons[static_cast<usize>(i)].state & bit) ? 1ull : 0ull);
    };
    auto layout_now = [&]() {
        const ToolbarModel copy = model;
        lock.unlock();
        ToolbarLayout l = toolbar_layout_for(hwnd, copy);
        lock.lock();
        return l;
    };
    auto image_list_slot = [&](u32 kind) -> u64& { return model.image_lists[kind][wParam & 7u]; };

    switch (msg) {
    case TB_ENABLEBUTTON: result = set_state_bit(TBSTATE_ENABLED, (lParam & 0xFFFF) != 0); break;
    case TB_CHECKBUTTON: result = set_state_bit(TBSTATE_CHECKED, (lParam & 0xFFFF) != 0); break;
    case TB_PRESSBUTTON: result = set_state_bit(TBSTATE_PRESSED, (lParam & 0xFFFF) != 0); break;
    case TB_HIDEBUTTON: result = set_state_bit(TBSTATE_HIDDEN, (lParam & 0xFFFF) != 0); break;
    case TB_INDETERMINATE: result = set_state_bit(TBSTATE_INDETERMINATE, (lParam & 0xFFFF) != 0); break;
    case TB_MARKBUTTON: result = set_state_bit(TBSTATE_MARKED, (lParam & 0xFFFF) != 0); break;
    case TB_ISBUTTONENABLED: result = get_state_bit(TBSTATE_ENABLED); break;
    case TB_ISBUTTONCHECKED: result = get_state_bit(TBSTATE_CHECKED); break;
    case TB_ISBUTTONPRESSED: result = get_state_bit(TBSTATE_PRESSED); break;
    case TB_ISBUTTONHIDDEN: result = get_state_bit(TBSTATE_HIDDEN); break;
    case TB_ISBUTTONINDETERMINATE: result = get_state_bit(TBSTATE_INDETERMINATE); break;
    case TB_ISBUTTONHIGHLIGHTED: result = get_state_bit(TBSTATE_MARKED); break;
    case TB_SETSTATE: {
        const i32 i = find_command(wParam);
        if (i >= 0) { model.buttons[static_cast<usize>(i)].state = static_cast<u8>(lParam & 0xFF); relayout = true; result = 1; }
        break;
    }
    case TB_GETSTATE: {
        const i32 i = find_command(wParam);
        result = i < 0 ? ~0ull : model.buttons[static_cast<usize>(i)].state;
        break;
    }
    case TB_ADDBITMAP: {
        if (lParam == 0) { result = ~0ull; break; }
        const u64 inst = x64 ? m.read_u64(lParam).value_or(0) : m.read_u32(lParam).value_or(0);
        u64 id = x64 ? m.read_u64(lParam + 8).value_or(0) : m.read_u32(lParam + 4).value_or(0);
        const u64 inst_norm = (!x64 && inst == 0xFFFFFFFFull) ? kHinstCommctrl32 : inst;
        result = static_cast<u64>(static_cast<i64>(
            toolbar_add_bitmap(m, hwnd, model, static_cast<u32>(wParam), inst_norm, id)));
        relayout = true;
        break;
    }
    case TB_LOADIMAGES: {
        // Learn: wParam IDB_*, lParam HINST_COMMCTRL; adds the standard
        // images to the toolbar's image list.
        const i32 r = toolbar_add_bitmap(m, hwnd, model, 0, x64 ? kHinstCommctrl64 : kHinstCommctrl32, wParam);
        result = r < 0 ? 0 : static_cast<u64>(model.own_bitmap_images);
        relayout = true;
        break;
    }
    case TB_ADDBUTTONSA: case TB_ADDBUTTONSW_: case TB_INSERTBUTTONA_: case TB_INSERTBUTTONW: {
        const bool insert = msg == TB_INSERTBUTTONA_ || msg == TB_INSERTBUTTONW;
        const bool wide = msg == TB_ADDBUTTONSW_ || msg == TB_INSERTBUTTONW;
        const u32 count = insert ? 1u : static_cast<u32>(wParam);
        std::vector<ToolbarButtonModel> added;
        if (count > 0x10000 || !toolbar_read_buttons(m, model, lParam, count, wide, added)) break;
        usize at = model.buttons.size();
        if (insert && static_cast<i64>(wParam) >= 0 && wParam < model.buttons.size()) at = wParam;
        model.buttons.insert(model.buttons.begin() + static_cast<std::ptrdiff_t>(at), added.begin(), added.end());
        relayout = true;
        result = 1;
        break;
    }
    case TB_MOVEBUTTON:
        if (wParam < model.buttons.size() && lParam < model.buttons.size()) {
            auto b = model.buttons[wParam];
            model.buttons.erase(model.buttons.begin() + static_cast<std::ptrdiff_t>(wParam));
            model.buttons.insert(model.buttons.begin() + static_cast<std::ptrdiff_t>(lParam), b);
            relayout = true; result = 1;
        }
        break;
    case TB_GETBUTTON: {
        if (wParam >= model.buttons.size() || lParam == 0) break;
        const auto& b = model.buttons[wParam];
        (void)m.write_u32(lParam, static_cast<u32>(b.image));
        (void)m.write_u32(lParam + 4, b.command);
        (void)m.write_u8(lParam + 8, b.state);
        (void)m.write_u8(lParam + 9, b.style);
        // comctl_bars_probe tbex_std: a pointer iString comes back as the
        // pool index the control stored the text under.
        u64 sref = b.string_ref;
        if (b.has_text && (x64 ? (sref > 0xFFFF && sref != ~0ull) : (sref > 0xFFFF))) {
            auto it = std::find(model.strings.begin(), model.strings.end(), b.text);
            if (it == model.strings.end()) { model.strings.push_back(b.text); it = model.strings.end() - 1; }
            sref = static_cast<u64>(it - model.strings.begin());
        }
        if (x64) { (void)m.write_u64(lParam + 16, b.data); (void)m.write_u64(lParam + 24, sref); }
        else { (void)m.write_u32(lParam + 12, static_cast<u32>(b.data)); (void)m.write_u32(lParam + 16, static_cast<u32>(sref)); }
        result = 1;
        break;
    }
    case TB_BUTTONCOUNT: result = model.buttons.size(); break;
    case TB_COMMANDTOINDEX: result = static_cast<u64>(static_cast<i64>(find_command(wParam))); break;
    case TB_ADDSTRINGA: case TB_ADDSTRINGW: {
        const bool wide = msg == TB_ADDSTRINGW;
        std::vector<std::u16string> add;
        if (wParam == 0) {
            if (lParam == 0) { result = ~0ull; break; }
            GuestAddr p = lParam;
            for (u32 guard = 0; guard < 1024; ++guard) {
                std::u16string s = read_text(m, p, wide);
                if (s.empty()) break;
                p += wide ? (s.size() + 1) * 2 : ansi_length(s) + 1;
                add.push_back(std::move(s));
            }
        } else {
            // A string resource: its first character separates the strings.
            const std::u16string text = load_string_resource(m, wParam, static_cast<u32>(lParam & 0xFFFF));
            if (text.empty()) { result = ~0ull; break; }
            const char16_t sep = text[0];
            std::u16string cur;
            for (usize k = 1; k < text.size(); ++k) {
                if (text[k] == sep) { add.push_back(cur); cur.clear(); } else cur.push_back(text[k]);
            }
            if (!cur.empty()) add.push_back(cur);
        }
        if (add.empty()) { result = ~0ull; break; }
        result = model.strings.size();
        model.strings.insert(model.strings.end(), add.begin(), add.end());
        break;
    }
    case TB_GETSTRINGA: case TB_GETSTRINGW: {
        const u32 cch = static_cast<u32>(wParam >> 16) & 0xFFFF;  // MAKEWPARAM(cchMax, iString)
        const u32 index = static_cast<u32>(wParam & 0xFFFF);
        if (index >= model.strings.size()) { result = ~0ull; break; }
        const auto& s = model.strings[index];
        const bool wide = msg == TB_GETSTRINGW;
        const usize len = wide ? s.size() : ansi_length(s);
        if (lParam != 0 && cch > 0) {
            std::u16string t = s;
            if (t.size() >= cch) t.resize(cch - 1);
            write_text(m, lParam, t, wide);
        }
        result = len;
        break;
    }
    case TB_GETITEMRECT: case TB_GETRECT: {
        const i32 i = msg == TB_GETRECT ? find_command(wParam) : static_cast<i32>(wParam);
        if (i < 0 || static_cast<usize>(i) >= model.buttons.size() || lParam == 0) break;
        if (model.buttons[static_cast<usize>(i)].state & TBSTATE_HIDDEN) break;
        const ToolbarLayout l = layout_now();
        put_rect(m, lParam, l.rects[static_cast<usize>(i)]);
        result = 1;
        break;
    }
    case TB_GETITEMDROPDOWNRECT: {
        // Learn: always nonzero; the item must have BTNS_DROPDOWN. The
        // separate arrow part, or the whole button (PENDING MEASUREMENT).
        result = 1;
        if (wParam >= model.buttons.size() || lParam == 0) break;
        const auto b = model.buttons[wParam];
        if (!(b.style & (BTNS_DROPDOWN | BTNS_WHOLEDROPDOWN))) break;
        const ToolbarLayout l = layout_now();
        const auto& a = l.arrows[wParam];
        put_rect(m, lParam, visible(a) ? a : l.rects[wParam]);
        break;
    }
    case TB_BUTTONSTRUCTSIZE_: model.struct_size = static_cast<u32>(wParam); break;
    case TB_SETBUTTONSIZE_: {
        // comctl_bars_probe order*: never below bitmap + padding.
        const i32 w = static_cast<i32>(lParam & 0xFFFF), h = static_cast<i32>((lParam >> 16) & 0xFFFF);
        model.button_cx = std::max(w, model.bitmap_cx + model.padding_cx);
        model.button_cy = std::max(h, model.bitmap_cy + model.padding_cy);
        model.button_size_explicit = true;
        relayout = true;
        result = 1;
        break;
    }
    case TB_SETBITMAPSIZE_: {
        const i32 w = static_cast<i32>(lParam & 0xFFFF), h = static_cast<i32>((lParam >> 16) & 0xFFFF);
        model.bitmap_cx = w; model.bitmap_cy = h;
        // comctl_bars_probe order1: the button follows the new bitmap.
        model.button_cx = w + model.padding_cx;
        model.button_cy = h + model.padding_cy;
        model.button_size_explicit = false;
        relayout = true;
        result = 1;
        break;
    }
    case TB_GETBUTTONSIZE_: {
        const ToolbarLayout l = layout_now();
        result = (static_cast<u32>(l.base_cx) & 0xFFFF) | (static_cast<u32>(l.base_cy) << 16);
        break;
    }
    case TB_SETBUTTONWIDTH:
        model.min_width = static_cast<i32>(lParam & 0xFFFF);
        model.max_width = static_cast<i32>((lParam >> 16) & 0xFFFF);
        relayout = true; result = 1;
        break;
    case TB_SETINDENT: model.indent = static_cast<i32>(wParam); relayout = true; result = 1; break;
    case TB_SETMAXTEXTROWS: model.max_text_rows = static_cast<i32>(wParam); relayout = true; result = 1; break;
    case TB_GETTEXTROWS: result = static_cast<u64>(model.max_text_rows); break;
    case TB_GETPADDING: result = static_cast<u32>(model.padding_cx) | (static_cast<u32>(model.padding_cy) << 16); break;
    case TB_SETPADDING:
        result = static_cast<u32>(model.padding_cx) | (static_cast<u32>(model.padding_cy) << 16);
        model.padding_cx = static_cast<i32>(lParam & 0xFFFF);
        model.padding_cy = static_cast<i32>((lParam >> 16) & 0xFFFF);
        relayout = true;
        break;
    case TB_GETMAXSIZE: case TB_GETIDEALSIZE: {
        const ToolbarLayout l = layout_now();
        const GuestAddr p = lParam;
        if (p == 0) break;
        if (msg == TB_GETIDEALSIZE) {
            if (wParam) (void)m.write_u32(p + 4, static_cast<u32>(l.height));
            else (void)m.write_u32(p, static_cast<u32>(l.width));
        } else {
            (void)m.write_u32(p, static_cast<u32>(l.width));
            (void)m.write_u32(p + 4, static_cast<u32>(std::max(l.height, l.base_cy)));
        }
        result = 1;
        break;
    }
    case TB_SETIMAGELIST: result = image_list_slot(0); image_list_slot(0) = lParam; goto image_list_set;
    case TB_SETHOTIMAGELIST: result = image_list_slot(1); image_list_slot(1) = lParam; goto image_list_set;
    case TB_SETDISABLEDIMAGELIST: result = image_list_slot(2); image_list_slot(2) = lParam; goto image_list_set;
    case TB_SETPRESSEDIMAGELIST: result = image_list_slot(3); image_list_slot(3) = lParam;
    image_list_set:
        if (msg == TB_SETIMAGELIST && (wParam & 7u) == 0 && lParam != 0 && m_image_list_services.size) {
            // The bitmap size becomes the list's image size.
            i32 cx = 0, cy = 0;
            if (m_image_list_services.size(static_cast<u32>(lParam), cx, cy)) {
                model.bitmap_cx = cx; model.bitmap_cy = cy;
                model.button_size_explicit = false;
            }
        }
        relayout = true;
        break;
    case TB_GETIMAGELIST: result = image_list_slot(0); break;
    case TB_GETHOTIMAGELIST: result = image_list_slot(1); break;
    case TB_GETDISABLEDIMAGELIST: result = image_list_slot(2); break;
    case TB_GETPRESSEDIMAGELIST: result = image_list_slot(3); break;
    case TB_GETIMAGELISTCOUNT: {
        u32 n = 0;
        for (u32 i = 0; i < 8; ++i) if (model.image_lists[0][i]) n = i + 1;
        result = n;
        break;
    }
    case TB_GETBITMAP: {
        const i32 i = find_command(wParam);
        result = i < 0 ? 0 : static_cast<u64>(static_cast<i64>(model.buttons[static_cast<usize>(i)].image));
        break;
    }
    case TB_CHANGEBITMAP: {
        const i32 i = find_command(wParam);
        if (i >= 0) { model.buttons[static_cast<usize>(i)].image = static_cast<i32>(lParam); relayout = true; result = 1; }
        break;
    }
    case TB_SETCMDID:
        if (wParam < model.buttons.size()) { model.buttons[wParam].command = static_cast<u32>(lParam); result = 1; }
        break;
    case TB_GETBUTTONTEXTA: case TB_GETBUTTONTEXTW: {
        const i32 i = find_command(wParam);
        const bool wide = msg == TB_GETBUTTONTEXTW;
        if (i < 0 || !model.buttons[static_cast<usize>(i)].has_text) { result = ~0ull; break; }  // probe text102 len=-1
        const auto& s = model.buttons[static_cast<usize>(i)].text;
        if (lParam) write_text(m, lParam, s, wide);
        result = wide ? s.size() : ansi_length(s);
        break;
    }
    case TB_GETBUTTONINFOA: case TB_GETBUTTONINFOW: case TB_SETBUTTONINFOA: case TB_SETBUTTONINFOW: {
        // TBBUTTONINFO {UINT cbSize; DWORD dwMask; int idCommand; int iImage;
        // BYTE fsState; BYTE fsStyle; WORD cx; DWORD_PTR lParam; LPTSTR
        // pszText; int cchText;}
        const bool wide = msg == TB_GETBUTTONINFOW || msg == TB_SETBUTTONINFOW;
        const bool get = msg == TB_GETBUTTONINFOA || msg == TB_GETBUTTONINFOW;
        const u32 cb = lParam ? m.read_u32(lParam).value_or(0) : 0;
        const u32 need = x64 ? 48u : 32u;
        if (cb < need) { result = ~0ull; break; }
        const u32 mask = m.read_u32(lParam + 4).value_or(0);
        constexpr u32 TBIF_IMAGE = 1, TBIF_TEXT = 2, TBIF_STATE = 4, TBIF_STYLE = 8, TBIF_LPARAM = 0x10,
                      TBIF_COMMAND = 0x20, TBIF_SIZE = 0x40, TBIF_BYINDEX = 0x80000000u;
        const i32 i = (mask & TBIF_BYINDEX) ? (wParam < model.buttons.size() ? static_cast<i32>(wParam) : -1)
                                            : find_command(wParam);
        if (i < 0) { result = ~0ull; break; }
        const GuestAddr lp_at = lParam + (x64 ? 24u : 20u);
        const GuestAddr text_at = lp_at + ps;
        const GuestAddr cch_at = text_at + ps;
        if (get) {
            const auto& b = model.buttons[static_cast<usize>(i)];
            if (mask & TBIF_COMMAND) (void)m.write_u32(lParam + 8, b.command);
            if (mask & TBIF_IMAGE) (void)m.write_u32(lParam + 12, static_cast<u32>(b.image));
            if (mask & TBIF_STATE) (void)m.write_u8(lParam + 16, b.state);
            if (mask & TBIF_STYLE) (void)m.write_u8(lParam + 17, b.style);
            if (mask & TBIF_LPARAM) (void)m.write_ptr(lp_at, b.data);
            if (mask & TBIF_TEXT) {
                const GuestAddr buf = static_cast<GuestAddr>(m.read_ptr(text_at).value_or(0));
                const i32 cch = static_cast<i32>(m.read_u32(cch_at).value_or(0));
                if (buf && cch > 0) {
                    std::u16string t = b.text;
                    if (static_cast<i32>(t.size()) >= cch) t.resize(static_cast<usize>(cch - 1));
                    write_text(m, buf, t, wide);
                }
            }
            if (mask & TBIF_SIZE) {
                const ToolbarLayout l = layout_now();
                (void)m.write_u16(lParam + 18, static_cast<u16>(l.rects[static_cast<usize>(i)].right - l.rects[static_cast<usize>(i)].left));
            }
            result = static_cast<u64>(i);
        } else {
            auto& b = model.buttons[static_cast<usize>(i)];
            if (mask & TBIF_COMMAND) b.command = m.read_u32(lParam + 8).value_or(b.command);
            if (mask & TBIF_IMAGE) b.image = static_cast<i32>(m.read_u32(lParam + 12).value_or(0));
            if (mask & TBIF_STATE) b.state = m.read_u8(lParam + 16).value_or(b.state);
            if (mask & TBIF_STYLE) b.style = m.read_u8(lParam + 17).value_or(b.style);
            if (mask & TBIF_SIZE) b.cx = m.read_u16(lParam + 18).value_or(0);
            if (mask & TBIF_LPARAM) b.data = m.read_ptr(lp_at).value_or(0);
            if (mask & TBIF_TEXT) {
                const GuestAddr p = static_cast<GuestAddr>(m.read_ptr(text_at).value_or(0));
                if (p > 0xFFFF) { b.text = read_text(m, p, wide); b.has_text = true; b.string_ref = p; }
                else { b.text.clear(); b.has_text = false; b.string_ref = static_cast<u64>(-1); }
            }
            relayout = true;
            result = 1;
        }
        break;
    }
    case TB_GETSTYLE: result = win->style & 0xFFFFu; break;
    case TB_SETEXTENDEDSTYLE:
        result = model.ex_style;
        model.ex_style = wParam ? ((model.ex_style & ~static_cast<u32>(wParam)) | (static_cast<u32>(lParam) & static_cast<u32>(wParam)))
                                : static_cast<u32>(lParam);
        if (model.ex_style & (TBSTYLE_EX_MULTICOLUMN | TBSTYLE_EX_VERTICAL))
            unimplemented("ToolbarWindow32: TBSTYLE_EX_MULTICOLUMN / TBSTYLE_EX_VERTICAL layout");
        relayout = true;
        break;
    case TB_GETEXTENDEDSTYLE: result = model.ex_style; break;
    case TB_HITTEST: {
        // Learn: the button's index; a separator's index negated; a point
        // on no button a negative value.
        if (lParam == 0) { result = ~0ull; break; }
        const i32 px = static_cast<i32>(m.read_u32(lParam).value_or(0));
        const i32 py = static_cast<i32>(m.read_u32(lParam + 4).value_or(0));
        const ToolbarLayout l = layout_now();
        const ToolbarHit hit = toolbar_hit(l, px, py);
        i64 r = -1;
        if (hit.index >= 0)
            r = (model.buttons[static_cast<usize>(hit.index)].style & BTNS_SEP) ? -static_cast<i64>(hit.index)
                                                                              : static_cast<i64>(hit.index);
        result = static_cast<u64>(r);
        break;
    }
    case TB_SETDRAWTEXTFLAGS:
        result = model.draw_text_flags;
        model.draw_text_mask = static_cast<u32>(wParam);
        model.draw_text_flags = (model.draw_text_flags & ~static_cast<u32>(wParam)) | (static_cast<u32>(lParam) & static_cast<u32>(wParam));
        relayout = true;
        break;
    case TB_GETHOTITEM: result = static_cast<u64>(static_cast<i64>(model.hot_item)); break;
    case TB_SETANCHORHIGHLIGHT: result = model.anchor_highlight; model.anchor_highlight = wParam != 0; break;
    case TB_GETANCHORHIGHLIGHT: result = model.anchor_highlight; break;
    case TB_SETPARENT: result = model.parent_override ? model.parent_override : win->parent; model.parent_override = static_cast<u32>(wParam); break;
    case TB_SETTOOLTIPS: model.tooltips = wParam; break;
    case TB_GETTOOLTIPS: result = model.tooltips; break;
    case TB_SETROWS: {
        // Learn: MAKEWPARAM(cRows, fLarger); lParam receives the bounding RECT.
        const ToolbarLayout l = layout_now();
        if (lParam) put_rect(m, lParam, {0, 0, l.width, l.height});
        break;
    }
    case TB_GETROWS: { const ToolbarLayout l = layout_now(); result = static_cast<u64>(l.rows); break; }
    case TB_MAPACCELERATORA: case TB_MAPACCELERATORW: {
        const char16_t key = static_cast<char16_t>(std::towlower(static_cast<wchar_t>(wParam)));
        for (usize i = 0; i < model.buttons.size(); ++i) {
            const auto& t = model.buttons[i].text;
            for (usize k = 0; k + 1 < t.size(); ++k)
                if (t[k] == u'&' && t[k + 1] != u'&' && std::towlower(static_cast<wchar_t>(t[k + 1])) == static_cast<wchar_t>(key)) {
                    if (lParam) (void)m.write_u32(lParam, model.buttons[i].command);
                    result = 1;
                    break;
                }
            if (result) break;
        }
        break;
    }
    case TB_HASACCELERATOR: {
        if (lParam) (void)m.write_u32(lParam, 0);
        break;
    }
    case TB_GETMETRICS: case TB_SETMETRICS: {
        // TBMETRICS {UINT cbSize; DWORD dwMask; int cxPad, cyPad, cxBarPad,
        // cyBarPad, cxButtonSpacing, cyButtonSpacing}.
        if (lParam == 0) break;
        const u32 mask = m.read_u32(lParam + 4).value_or(0);
        if (msg == TB_GETMETRICS) {
            if (mask & TBMF_PAD) { (void)m.write_u32(lParam + 8, static_cast<u32>(model.padding_cx)); (void)m.write_u32(lParam + 12, static_cast<u32>(model.padding_cy)); }
            if (mask & TBMF_BARPAD) { (void)m.write_u32(lParam + 16, static_cast<u32>(model.bar_pad_cx)); (void)m.write_u32(lParam + 20, static_cast<u32>(model.bar_pad_cy)); }
            if (mask & TBMF_BUTTONSPACING) { (void)m.write_u32(lParam + 24, static_cast<u32>(model.spacing_cx)); (void)m.write_u32(lParam + 28, static_cast<u32>(model.spacing_cy)); }
        } else {
            const auto rd = [&](u32 o) { return static_cast<i32>(m.read_u32(lParam + o).value_or(0)); };
            if (mask & TBMF_PAD) { model.padding_cx = rd(8); model.padding_cy = rd(12); }
            if (mask & TBMF_BARPAD) { model.bar_pad_cx = rd(16); model.bar_pad_cy = rd(20); }
            if (mask & TBMF_BUTTONSPACING) { model.spacing_cx = rd(24); model.spacing_cy = rd(28); }
            relayout = (mask & (TBMF_PAD | TBMF_BARPAD | TBMF_BUTTONSPACING)) != 0;
        }
        break;
    }
    case TB_GETINSERTMARK:
        // TBINSERTMARK {int iButton; DWORD dwFlags}.
        if (lParam) {
            (void)m.write_u32(lParam, static_cast<u32>(model.mark_button));
            (void)m.write_u32(lParam + 4, model.mark_flags);
        }
        result = 1;
        break;
    case TB_SETINSERTMARK:
        if (lParam) {
            model.mark_button = static_cast<i32>(m.read_u32(lParam).value_or(static_cast<u32>(-1)));
            model.mark_flags = m.read_u32(lParam + 4).value_or(0);
            if (model.mark_button < -1) model.mark_button = -1;
            relayout = true;
        }
        break;
    case TB_INSERTMARKHITTEST: {
        if (wParam == 0 || lParam == 0) break;
        const i32 px = static_cast<i32>(m.read_u32(wParam).value_or(0));
        const i32 py = static_cast<i32>(m.read_u32(wParam + 4).value_or(0));
        const ToolbarLayout l = layout_now();
        const ToolbarInsertMark mark = toolbar_insert_mark_hit(model, l, px, py);
        (void)m.write_u32(lParam, static_cast<u32>(mark.button));
        (void)m.write_u32(lParam + 4, mark.flags);
        result = mark.on_button ? 1 : 0;
        break;
    }
    case TB_SETINSERTMARKCOLOR:
        result = model.mark_color;
        model.mark_color = static_cast<u32>(lParam);
        relayout = true;
        break;
    case TB_GETINSERTMARKCOLOR: result = model.mark_color; break;
    case TB_SETLISTGAP: case TB_SETBOUNDINGSIZE:
        unimplemented(msg == TB_SETLISTGAP ? "TB_SETLISTGAP" : "TB_SETBOUNDINGSIZE");
        break;
    case TB_CUSTOMIZE: unimplemented("TB_CUSTOMIZE: the Customize Toolbar dialog"); break;
    case TB_SAVERESTOREA: case TB_SAVERESTOREW:
        unimplemented("TB_SAVERESTORE: registry persistence (no registry boundary from the user32 class procedure)");
        break;
    case TB_GETOBJECT:
        // Learn: on error a NULL pointer is placed in *lParam.
        unimplemented("TB_GETOBJECT: IDropTarget");
        if (lParam) put_ptr(m, lParam, 0);
        result = E_NOINTERFACE_;
        break;
    case TB_REPLACEBITMAP: unimplemented("TB_REPLACEBITMAP"); result = 0; break;
    case CCM_SETUNICODEFORMAT: result = model.unicode; model.unicode = wParam != 0; break;
    case CCM_GETUNICODEFORMAT: result = model.unicode; break;
    case CCM_SETVERSION: result = static_cast<u64>(model.version); model.version = static_cast<i32>(wParam); break;
    case CCM_GETVERSION: result = static_cast<u64>(model.version); break;
    case CCM_SETWINDOWTHEME: result = 0; break;
    case WM_SETFONT_:
        win->hfont = wParam;
        relayout = true;
        break;
    case WM_GETFONT_: result = win->hfont; break;
    default:
        if (msg >= WM_USER && msg <= WM_USER + 0x80) {
            char what[64];
            std::snprintf(what, sizeof what, "ToolbarWindow32 message 0x%x", msg);
            unimplemented(what);
            result = 0;
            break;
        }
        return false;
    }
    lock.unlock();
    if (relayout) {
        if (!(win->style & CCS_NORESIZE) && (msg == TB_ADDBUTTONSW_ || msg == TB_ADDBUTTONSA ||
                                              msg == TB_INSERTBUTTONA_ || msg == TB_INSERTBUTTONW ||
                                              msg == TB_SETBITMAPSIZE_ || msg == TB_SETBUTTONSIZE_ ||
                                              msg == TB_SETIMAGELIST || msg == WM_SETFONT_))
            toolbar_resize_to_parent(hwnd);
        toolbar_invalidate(hwnd);
    }
    m.set_return(result);
    return true;
}

} // namespace vitreo::winapi::user32
