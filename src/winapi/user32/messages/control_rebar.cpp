// SPDX-License-Identifier: LGPL-2.1-only

/// @file control_rebar.cpp
/// @brief The ReBarWindow32 class procedure: bands, their child windows,
/// painting, band dragging and the RB_* / RBN_* contract.
///
/// Contract: Learn "Rebar Control Reference" (every RB_* message, RBN_*
/// notification, NM_CUSTOMDRAW / NM_NCHITTEST / NM_RELEASEDCAPTURE),
/// "Rebar Control Styles", REBARBANDINFO (RBBS_*, RBBIM_*), NMREBAR,
/// NMREBARCHILDSIZE, NMREBARCHEVRON, NMRBAUTOSIZE, RBHITTESTINFO and
/// "About Rebar Controls". Constants are CommCtrl.h's.
///
/// user32 owns the state; the class procedure paints the bands in GDI (the
/// guest-painted pixel view) and takes its own mouse input, so a subclass or
/// superclass (WTL's CReBarCtrl, ATL:ReBarWindow32) sees every message
/// first. Each band's child becomes a child of the rebar (RBX_INSERTBAND) and
/// is placed in the band's child rectangle with SetWindowPos.
///
/// Layout: bands flow along the bar (left to right; top to bottom with
/// CCS_VERT), a new row at RBBS_BREAK. A band is its header (gripper, image,
/// title -- or cxHeader), its child and, with RBBS_USECHEVRON while the
/// child is narrower than cxIdeal, a chevron. A band gets max(cx, header +
/// cxMinChild); bands past the bar's end give width back right to left
/// down to their minimum, and a row's last band takes what is left. A
/// band's height is cyMinChild (RBBS_VARIABLEHEIGHT: cyChild within
/// [cyMinChild, cyMaxChild]) plus 4 with RBBS_CHILDEDGE; with RBS_VARHEIGHT
/// a row is as high as its tallest band, without it every row is as high
/// as the tallest band of the bar.
///
/// Not stated by Learn and not yet measured (winoracle unreachable; pending
/// tools/oracle_probe/rebar_probe): the gripper width (10), the chevron
/// width (14), the RBS_BANDBORDERS gap (2), the header padding around the
/// image (4) and title (6), the gripper cursor (IDC_SIZEALL), the default
/// band colours (CLR_DEFAULT) and font (DEFAULT_GUI_FONT).

#include "winapi/user32/user32_internal.hpp"
#include "winapi/user32/messages/message_send_internal.hpp"
#include "winapi/user32/ansi_text.hpp"
#include "winapi/user32/painting/painting.hpp"
#include "winapi/user32/painting/sys_colors.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/graphics/gdi32/gdi32.hpp"
#include "core/memory/guest_memory.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <mutex>

namespace vitreo::winapi::inline user32 {

namespace {

constexpr u32 RBX_INSERTBANDA = 0x401, RBX_DELETEBAND = 0x402, RBX_GETBARINFO = 0x403, RBX_SETBARINFO = 0x404,
              RBX_GETBANDINFOOLD = 0x405, RBX_SETBANDINFOA = 0x406, RBX_SETPARENT = 0x407, RBX_HITTEST = 0x408,
              RBX_GETRECT = 0x409, RBX_INSERTBANDW = 0x40A, RBX_SETBANDINFOW = 0x40B, RBX_GETBANDCOUNT = 0x40C,
              RBX_GETROWCOUNT = 0x40D, RBX_GETROWHEIGHT = 0x40E, RBX_IDTOINDEX = 0x410, RBX_GETTOOLTIPS = 0x411,
              RBX_SETTOOLTIPS = 0x412, RBX_SETBKCOLOR = 0x413, RBX_GETBKCOLOR = 0x414, RBX_SETTEXTCOLOR = 0x415,
              RBX_GETTEXTCOLOR = 0x416, RBX_SIZETORECT = 0x417, RBX_BEGINDRAG = 0x418, RBX_ENDDRAG = 0x419,
              RBX_DRAGMOVE = 0x41A, RBX_GETBARHEIGHT = 0x41B, RBX_GETBANDINFOW = 0x41C, RBX_GETBANDINFOA = 0x41D,
              RBX_MINIMIZEBAND = 0x41E, RBX_MAXIMIZEBAND = 0x41F, RBX_GETBANDBORDERS = 0x422, RBX_SHOWBAND = 0x423,
              RBX_SETPALETTE = 0x425, RBX_GETPALETTE = 0x426, RBX_MOVEBAND = 0x427, RBX_GETBANDMARGINS = 0x428,
              RBX_SETEXTENDEDSTYLE = 0x429, RBX_GETEXTENDEDSTYLE = 0x42A, RBX_PUSHCHEVRON = 0x42B,
              RBX_SETBANDWIDTH = 0x42C;
constexpr u32 CCM_SETBKCOLOR = 0x2001, CCM_SETCOLORSCHEME = 0x2002, CCM_GETCOLORSCHEME = 0x2003,
              CCM_GETDROPTARGET = 0x2004, CCM_SETUNICODEFORMAT = 0x2005, CCM_GETUNICODEFORMAT = 0x2006,
              CCM_SETVERSION = 0x2007, CCM_GETVERSION = 0x2008, CCM_SETWINDOWTHEME = 0x200B;
constexpr u32 RBBIM_STYLE = 1, RBBIM_COLORS = 2, RBBIM_TEXT = 4, RBBIM_IMAGE = 8, RBBIM_CHILD = 0x10,
              RBBIM_CHILDSIZE = 0x20, RBBIM_SIZE = 0x40, RBBIM_BACKGROUND = 0x80, RBBIM_ID = 0x100,
              RBBIM_IDEALSIZE = 0x200, RBBIM_LPARAM = 0x400, RBBIM_HEADERSIZE = 0x800,
              RBBIM_CHEVRONLOCATION = 0x1000, RBBIM_CHEVRONSTATE = 0x2000;
constexpr u32 RBBS_BREAK = 1, RBBS_FIXEDSIZE = 2, RBBS_CHILDEDGE = 4, RBBS_HIDDEN = 8, RBBS_NOVERT = 0x10,
              RBBS_FIXEDBMP = 0x20, RBBS_VARIABLEHEIGHT = 0x40, RBBS_GRIPPERALWAYS = 0x80,
              RBBS_NOGRIPPER = 0x100, RBBS_USECHEVRON = 0x200, RBBS_HIDETITLE = 0x400;
constexpr u32 RBS_VARHEIGHT = 0x200, RBS_BANDBORDERS = 0x400, RBS_REGISTERDROP = 0x1000,
              RBS_AUTOSIZE = 0x2000, RBS_DBLCLKTOGGLE = 0x8000;
constexpr u32 CCS_NORESIZE = 0x4, CCS_NOPARENTALIGN = 0x8, CCS_VERT = 0x80, CCS_TOPALIGN_MASK = 0x3;
constexpr u32 RBHT_NOWHERE = 1, RBHT_CAPTION = 2, RBHT_CLIENT = 3, RBHT_GRABBER = 4, RBHT_CHEVRON = 8;
constexpr i32 RBN_HEIGHTCHANGE = -831, RBN_LAYOUTCHANGED = -833, RBN_AUTOSIZE = -834,
              RBN_BEGINDRAG = -835, RBN_ENDDRAG = -836, RBN_DELETINGBAND = -837, RBN_DELETEDBAND = -838,
              RBN_CHILDSIZE = -839, RBN_CHEVRONPUSHED = -841, RBN_MINMAX = -852;
constexpr i32 NM_CUSTOMDRAW = -12, NM_NCHITTEST = -14, NM_RELEASEDCAPTURE = -16;
constexpr u32 RBNM_ID = 1, RBNM_STYLE = 2, RBNM_LPARAM = 4;
constexpr u32 CDDS_PREPAINT = 0x1, CDDS_POSTPAINT = 0x2, CDDS_ITEM = 0x10000;
constexpr u32 CDRF_NEWFONT = 0x2, CDRF_SKIPDEFAULT = 0x4, CDRF_NOTIFYPOSTPAINT = 0x10, CDRF_NOTIFYITEMDRAW = 0x20;
constexpr u32 CLR_DEFAULT = 0xFF000000u, CLR_NONE = 0xFFFFFFFFu;
constexpr u32 WM_SIZE_ = 0x0005, WM_SETREDRAW_ = 0x000B, WM_PAINT_ = 0x000F, WM_ERASEBKGND_ = 0x0014,
              WM_SETCURSOR_ = 0x0020, WM_DRAWITEM_ = 0x002B, WM_MEASUREITEM_ = 0x002C, WM_DELETEITEM_ = 0x002D,
              WM_VKEYTOITEM_ = 0x002E, WM_CHARTOITEM_ = 0x002F, WM_SETFONT_ = 0x0030, WM_GETFONT_ = 0x0031,
              WM_COMPAREITEM_ = 0x0039, WM_NOTIFY_ = 0x004E, WM_NCDESTROY_ = 0x0082, WM_NCHITTEST_ = 0x0084,
              WM_COMMAND_ = 0x0111, WM_CTLCOLORMSGBOX_ = 0x0132, WM_CTLCOLORSTATIC_ = 0x0138,
              WM_MOUSEMOVE_ = 0x0200, WM_LBUTTONDOWN_ = 0x0201, WM_LBUTTONUP_ = 0x0202,
              WM_LBUTTONDBLCLK_ = 0x0203, WM_CAPTURECHANGED_ = 0x0215, WM_PRINT_ = 0x0317,
              WM_PRINTCLIENT_ = 0x0318;
constexpr u32 IDC_SIZEALL = 32646;
constexpr i32 DEFAULT_GUI_FONT_ID = 17;
constexpr u32 COLOR_BTNFACE = 15, COLOR_BTNSHADOW = 16, COLOR_BTNTEXT = 18, COLOR_BTNHIGHLIGHT = 20;
constexpr u32 DT_LEFT = 0, DT_VCENTER = 4, DT_SINGLELINE = 0x20, DT_NOPREFIX = 0x800, DT_END_ELLIPSIS = 0x8000;
// Pending measurement (file comment).
constexpr i32 kGripper = 10, kChevron = 14, kBandBorder = 2, kImagePad = 4, kTitlePad = 6;

/// REBARBANDINFO offsets (W and A share them).
struct BandLayout {
    u32 cb = 0, mask = 4, style = 8, fore = 12, back = 16, text, cch, image, child, cx_min, cy_min, cx, bitmap,
        id, cy_child, cy_max, cy_integral, cx_ideal, lparam, cx_header, chevron_rc, chevron_state, v3_size;
    explicit BandLayout(bool x64)
        : text(x64 ? 24 : 20), cch(x64 ? 32 : 24), image(x64 ? 36 : 28), child(x64 ? 40 : 32),
          cx_min(x64 ? 48 : 36), cy_min(x64 ? 52 : 40), cx(x64 ? 56 : 44), bitmap(x64 ? 64 : 48),
          id(x64 ? 72 : 52), cy_child(x64 ? 76 : 56), cy_max(x64 ? 80 : 60), cy_integral(x64 ? 84 : 64),
          cx_ideal(x64 ? 88 : 68), lparam(x64 ? 96 : 72), cx_header(x64 ? 104 : 76),
          chevron_rc(x64 ? 108 : 80), chevron_state(x64 ? 124 : 96), v3_size(x64 ? 76 : 56) {}
};

/// Per-thread guest scratch for the notification structures.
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
        t_scratch.base = m.memory().map_first_fit(0x10680000, kScratchSize, MemoryProtection::ReadWrite);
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

template <class R>
void write_rect(Marshaler& m, GuestAddr at, const R& r) {
    (void)m.write_u32(at, static_cast<u32>(r.left));
    (void)m.write_u32(at + 4, static_cast<u32>(r.top));
    (void)m.write_u32(at + 8, static_cast<u32>(r.right));
    (void)m.write_u32(at + 12, static_cast<u32>(r.bottom));
}

template <class R>
bool inside(const R& r, i32 x, i32 y) {
    return x >= r.left && x < r.right && y >= r.top && y < r.bottom;
}

template <class B>
bool gripper_shown(const B& b, i32 visible) {
    if (b.style & RBBS_GRIPPERALWAYS) return true;
    if (b.style & (RBBS_NOGRIPPER | RBBS_FIXEDSIZE)) return false;
    return visible > 1;
}

} // namespace

// =============================================================================
// Layout
// =============================================================================

i32 MessageSendManager::rebar_text_width(const RebarModel& model, const std::u16string& text) const {
    if (text.empty() || !m_gdi_manager) return 0;
    const u32 dc = m_gdi_manager->create_compatible_dc(0);
    if (!dc) return 0;
    const u32 f = model.font ? static_cast<u32>(model.font) : m_gdi_manager->get_stock_object(DEFAULT_GUI_FONT_ID);
    const u32 old = f ? m_gdi_manager->select_object(dc, f) : 0;
    i32 w = 0, h = 0;
    (void)m_gdi_manager->text_extent(dc, text, w, h);
    if (old) (void)m_gdi_manager->select_object(dc, old);
    (void)m_gdi_manager->delete_dc(dc);
    return w;
}

std::vector<MessageSendManager::RebarBandRect> MessageSendManager::rebar_layout(windowing::HWND hwnd,
                                                                                 const RebarModel& model,
                                                                                 i32& height) const {
    auto* win = m_hwnd_mgr.find(hwnd);
    const u32 style = win ? win->style : 0;
    const bool vert = (style & CCS_VERT) != 0;
    // Lay out along the bar's length; CCS_VERT transposes at the end.
    const i32 length = win ? std::max(0, vert ? win->client_rect.bottom - win->client_rect.top
                                              : win->client_rect.right - win->client_rect.left)
                           : 0;
    const i32 border = (style & RBS_BANDBORDERS) ? kBandBorder : 0;
    std::vector<RebarBandRect> out(model.bands.size());
    const auto shown = [&](const RebarBand& b) { return !(b.style & RBBS_HIDDEN) && !(vert && (b.style & RBBS_NOVERT)); };
    i32 visible = 0;
    for (const auto& b : model.bands) if (shown(b)) ++visible;
    i32 img_w = 0, img_h = 0;
    if (model.image_list && m_image_list_services.size)
        (void)m_image_list_services.size(static_cast<u32>(model.image_list), img_w, img_h);
    // Header widths and band heights.
    std::vector<i32> header(model.bands.size(), 0), band_h(model.bands.size(), 0), grip(model.bands.size(), 0);
    i32 tallest = 0;
    for (usize i = 0; i < model.bands.size(); ++i) {
        const auto& b = model.bands[i];
        if (!shown(b)) continue;
        grip[i] = gripper_shown(b, visible) ? kGripper : 0;
        if (b.header_set) {
            header[i] = b.cx_header;
        } else {
            i32 h = grip[i];
            if (b.image >= 0 && model.image_list && img_w > 0) h += img_w + kImagePad;
            if (!b.text.empty() && !(b.style & RBBS_HIDETITLE)) h += rebar_text_width(model, b.text) + kTitlePad;
            header[i] = h;
        }
        i32 cy = static_cast<i32>(b.cy_min);
        if (b.style & RBBS_VARIABLEHEIGHT) {
            cy = std::max(cy, static_cast<i32>(b.cy_child));
            if (b.cy_max > 0) cy = std::min(cy, std::max(static_cast<i32>(b.cy_max), static_cast<i32>(b.cy_min)));
        }
        if (b.image >= 0 && model.image_list) cy = std::max(cy, img_h);
        band_h[i] = cy + ((b.style & RBBS_CHILDEDGE) ? 4 : 0);
        tallest = std::max(tallest, band_h[i]);
    }
    // Rows.
    std::vector<std::vector<usize>> rows;
    for (usize i = 0; i < model.bands.size(); ++i) {
        if (!shown(model.bands[i])) continue;
        if (rows.empty() || (model.bands[i].style & RBBS_BREAK)) rows.emplace_back();
        rows.back().push_back(i);
    }
    i32 y = 0;
    for (usize r = 0; r < rows.size(); ++r) {
        const auto& row = rows[r];
        i32 row_h = 0;
        if (style & RBS_VARHEIGHT) {
            for (usize i : row) row_h = std::max(row_h, band_h[i]);
        } else {
            row_h = tallest;
        }
        // Widths: max(cx, header + cxMinChild), then give back from the
        // right down to the minimum; the last band takes the rest.
        std::vector<i32> minw(row.size()), w(row.size());
        i32 sum = 0;
        for (usize k = 0; k < row.size(); ++k) {
            const auto& b = model.bands[row[k]];
            minw[k] = header[row[k]] + static_cast<i32>(b.cx_min);
            w[k] = std::max(static_cast<i32>(b.cx), minw[k]);
            if (k + 1 < row.size()) sum += w[k] + border;
        }
        i32 excess = sum + minw.back() - length;
        for (usize k = row.size() - 1; excess > 0 && k-- > 0;) {
            const i32 give = std::min(excess, w[k] - minw[k]);
            w[k] -= give;
            excess -= give;
        }
        i32 x = 0;
        for (usize k = 0; k < row.size(); ++k) {
            const usize i = row[k];
            const auto& b = model.bands[i];
            const bool last = k + 1 == row.size();
            const i32 right = last ? std::max(length, x + minw[k]) : x + w[k];
            auto& rr = out[i];
            rr.visible = true;
            rr.row = static_cast<i32>(r);
            rr.band = {x, y, right, y + row_h};
            rr.gripper = {x, y, x + grip[i], y + row_h};
            rr.caption = {x + grip[i], y, x + std::max(header[i], grip[i]), y + row_h};
            const i32 child_left = x + header[i];
            i32 child_right = right;
            if ((b.style & RBBS_USECHEVRON) && b.cx_ideal > 0 &&
                child_right - child_left < static_cast<i32>(b.cx_ideal)) {
                rr.has_chevron = true;
                child_right = std::max(child_left, right - kChevron);
                rr.chevron = {child_right, y, right, y + row_h};
            }
            const i32 edge = (b.style & RBBS_CHILDEDGE) ? 2 : 0;
            const i32 avail = row_h - 2 * edge;
            const i32 child_h = (b.style & RBBS_VARIABLEHEIGHT) ? avail
                              : std::min(avail, std::max<i32>(static_cast<i32>(b.cy_min), 1));
            const i32 top = y + edge + (avail - child_h) / 2;
            rr.child = {child_left, top, child_right, top + child_h};
            x = right + (last ? 0 : border);
        }
        y += row_h + (r + 1 < rows.size() ? border : 0);
    }
    height = y;
    if (vert) {
        const auto t = [](RebarRect& q) { q = {q.top, q.left, q.bottom, q.right}; };
        for (auto& rr : out) { t(rr.band); t(rr.child); t(rr.gripper); t(rr.caption); t(rr.chevron); }
    }
    return out;
}

void MessageSendManager::rebar_invalidate(windowing::HWND hwnd) {
    bool redraw = true;
    {
        std::lock_guard lock(m_control_state_mutex);
        if (auto it = m_rebars.find(hwnd); it != m_rebars.end()) redraw = it->second.redraw;
    }
    if (redraw && m_paint_mgr) (void)m_paint_mgr->invalidate_rect(static_cast<u64>(hwnd), nullptr, true);
}

u64 MessageSendManager::rebar_notify(Marshaler& m, windowing::HWND hwnd, i32 code, i32 band, bool band_fields) {
    // NMREBAR {NMHDR; DWORD dwMask; UINT uBand; UINT fStyle; UINT wID; LPARAM lParam}.
    auto* win = window_data(hwnd);
    if (!win) return 0;
    ScratchFrame frame;
    const bool x64 = m.cpu_is_64bit();
    const GuestAddr nm = scratch_alloc(m, x64 ? 48 : 32);
    if (nm == 0) return 0;
    write_ptr(m, nm, hwnd);
    write_ptr(m, nm + (x64 ? 8 : 4), win->ctrl_id);
    (void)m.write_u32(nm + (x64 ? 16 : 8), static_cast<u32>(code));
    windowing::HWND target = win->parent;
    if (band_fields) {
        const u32 b = x64 ? 24 : 12;
        std::lock_guard lock(m_control_state_mutex);
        auto& model = m_rebars[hwnd];
        if (model.notify_parent) target = model.notify_parent;
        (void)m.write_u32(nm + b + 4, static_cast<u32>(band));
        if (band >= 0 && band < static_cast<i32>(model.bands.size())) {
            const auto& bd = model.bands[static_cast<usize>(band)];
            (void)m.write_u32(nm + b, RBNM_ID | RBNM_STYLE | RBNM_LPARAM);
            (void)m.write_u32(nm + b + 8, bd.style);
            (void)m.write_u32(nm + b + 12, bd.id);
            write_ptr(m, nm + b + 16, bd.lparam);
        }
    } else {
        std::lock_guard lock(m_control_state_mutex);
        if (auto it = m_rebars.find(hwnd); it != m_rebars.end() && it->second.notify_parent)
            target = it->second.notify_parent;
    }
    return send_message(target, WM_NOTIFY_, win->ctrl_id, nm);
}

void MessageSendManager::rebar_apply_layout(Marshaler* m, windowing::HWND hwnd, bool notify_height) {
    RebarModel model;
    {
        std::lock_guard lock(m_control_state_mutex);
        model = m_rebars[hwnd];
    }
    i32 height = 0;
    const auto rects = rebar_layout(hwnd, model, height);
    auto* win = m_hwnd_mgr.find(hwnd);
    if (!win) return;
    const windowing::HWND target = model.notify_parent ? model.notify_parent : win->parent;
    for (usize i = 0; i < model.bands.size(); ++i) {
        const auto& b = model.bands[i];
        if (!b.child) continue;
        auto* child = m_hwnd_mgr.find(b.child);
        if (!child) continue;
        if (!rects[i].visible) { m_bridge.set_visible(b.child, false); continue; }
        RebarRect r = rects[i].child;
        if (child->rect.left == r.left && child->rect.top == r.top && child->rect.right == r.right &&
            child->rect.bottom == r.bottom)
            continue;
        if (m) {
            // RBN_CHILDSIZE: NMREBARCHILDSIZE {NMHDR; UINT uBand; UINT wID;
            // RECT rcChild; RECT rcBand}; the parent may edit rcChild.
            ScratchFrame frame;
            const bool x64 = m->cpu_is_64bit();
            const GuestAddr nm = scratch_alloc(*m, x64 ? 64 : 52);
            if (nm) {
                const u32 o = x64 ? 24 : 12;
                write_ptr(*m, nm, hwnd);
                write_ptr(*m, nm + (x64 ? 8 : 4), win->ctrl_id);
                (void)m->write_u32(nm + (x64 ? 16 : 8), static_cast<u32>(RBN_CHILDSIZE));
                (void)m->write_u32(nm + o, static_cast<u32>(i));
                (void)m->write_u32(nm + o + 4, b.id);
                write_rect(*m, nm + o + 8, r);
                write_rect(*m, nm + o + 24, rects[i].band);
                (void)send_message(target, WM_NOTIFY_, win->ctrl_id, nm);
                r = {static_cast<i32>(m->read_u32(nm + o + 8).value_or(0)),
                     static_cast<i32>(m->read_u32(nm + o + 12).value_or(0)),
                     static_cast<i32>(m->read_u32(nm + o + 16).value_or(0)),
                     static_cast<i32>(m->read_u32(nm + o + 20).value_or(0))};
            }
            child = m_hwnd_mgr.find(b.child);
            if (!child) continue;
        }
        VITREO_TRACE("[rebar] layout hwnd=0x%x band=%zu child=0x%x rect=(%d,%d,%d,%d)\n", hwnd, i, b.child,
                     r.left, r.top, r.right, r.bottom);
        if (m_window_pos_hook) {
            constexpr u32 SWP_NOZORDER = 0x4, SWP_NOACTIVATE = 0x10;
            m_window_pos_hook(b.child, r.left, r.top, r.right - r.left, r.bottom - r.top,
                              SWP_NOZORDER | SWP_NOACTIVATE);
        } else {
            child->rect = {r.left, r.top, r.right, r.bottom};
            child->client_rect = {0, 0, r.right - r.left, r.bottom - r.top};
            m_bridge.set_control_frame(b.child, child->rect);
            (void)send_message(b.child, windowing::WM::SIZE, 0,
                               (static_cast<u32>(r.right - r.left) & 0xFFFF) |
                                   ((static_cast<u32>(r.bottom - r.top) & 0xFFFF) << 16));
        }
    }
    win = m_hwnd_mgr.find(hwnd);
    if (!win) return;
    const bool vert = (win->style & CCS_VERT) != 0;
    const i32 old_h = vert ? win->rect.right - win->rect.left : win->rect.bottom - win->rect.top;
    if (!(win->style & CCS_NORESIZE) && height != old_h) {
        // The rebar keeps itself as thick as its rows (CCS_* alignment as
        // for every common control: along the parent's top unless
        // CCS_NOPARENTALIGN).
        auto* parent = m_hwnd_mgr.find(win->parent);
        RebarRect nr{win->rect.left, win->rect.top, win->rect.right, win->rect.bottom};
        if (!(win->style & CCS_NOPARENTALIGN) && parent) {
            const i32 pw = parent->client_rect.right - parent->client_rect.left;
            const i32 ph = parent->client_rect.bottom - parent->client_rect.top;
            const bool bottom = (win->style & CCS_TOPALIGN_MASK) == 3u;  // CCS_BOTTOM
            if (vert) nr = bottom ? RebarRect{pw - height, 0, pw, ph} : RebarRect{0, 0, height, ph};
            else nr = bottom ? RebarRect{0, ph - height, pw, ph} : RebarRect{0, 0, pw, height};
        } else if (vert) {
            nr.right = nr.left + height;
        } else {
            nr.bottom = nr.top + height;
        }
        if (m_window_pos_hook) {
            constexpr u32 SWP_NOZORDER = 0x4, SWP_NOACTIVATE = 0x10;
            m_window_pos_hook(hwnd, nr.left, nr.top, nr.right - nr.left, nr.bottom - nr.top,
                              SWP_NOZORDER | SWP_NOACTIVATE);
        } else {
            win->rect = {nr.left, nr.top, nr.right, nr.bottom};
            win->client_rect = {0, 0, nr.right - nr.left, nr.bottom - nr.top};
            m_bridge.set_control_frame(hwnd, win->rect);
        }
    }
    bool height_changed = false;
    {
        std::lock_guard lock(m_control_state_mutex);
        auto& live = m_rebars[hwnd];
        height_changed = live.last_height != height;
        live.last_height = height;
    }
    if (height_changed && notify_height && m) (void)rebar_notify(*m, hwnd, RBN_HEIGHTCHANGE, -1, false);
    rebar_invalidate(hwnd);
}

windowing::HWND MessageSendManager::control_notify_target(windowing::HWND hwnd) {
    // A control's notifications go to its parent; a rebar relays its band
    // children's WM_NOTIFY / WM_COMMAND to its own parent (Learn "Rebar
    // Controls": the rebar forwards child notifications), or to the window
    // RBX_SETPARENT named.
    auto* win = m_hwnd_mgr.find(hwnd);
    windowing::HWND target = win ? win->parent : 0;
    for (int guard = 0; guard < 8 && target; ++guard) {
        bool rebar = false;
        windowing::HWND next = 0;
        {
            std::lock_guard lock(m_control_state_mutex);
            if (auto it = m_rebars.find(target); it != m_rebars.end()) {
                rebar = true;
                next = it->second.notify_parent;
            }
        }
        if (!rebar) break;
        if (!next) { auto* r = m_hwnd_mgr.find(target); next = r ? r->parent : 0; }
        target = next;
    }
    return target;
}

void MessageSendManager::native_control_resized(windowing::HWND hwnd) {
    bool rebar = false, toolbar = false;
    {
        std::lock_guard lock(m_control_state_mutex);
        rebar = m_rebars.contains(hwnd);
        toolbar = m_toolbars.contains(hwnd);
    }
    if (rebar) rebar_apply_layout(nullptr, hwnd, false);
    if (toolbar) toolbar_invalidate(hwnd);
    tab_resized(hwnd);
}

void MessageSendManager::adjust_common_control_size(windowing::HWND hwnd, i32& width, i32& height) const {
    combobox_adjust_size(hwnd, height);
    // A rebar without CCS_NORESIZE keeps the height its rows need.
    auto* win = m_hwnd_mgr.find(hwnd);
    if (!win || (win->style & CCS_NORESIZE)) return;
    RebarModel model;
    {
        std::lock_guard lock(m_control_state_mutex);
        auto it = m_rebars.find(hwnd);
        if (it == m_rebars.end()) return;
        model = it->second;
    }
    i32 h = 0;
    (void)rebar_layout(hwnd, model, h);
    if (win->style & CCS_VERT) width = h;
    else height = h;
}

// =============================================================================
// Painting
// =============================================================================

void MessageSendManager::rebar_paint(Marshaler& m, windowing::HWND hwnd, u64 hdc) {
    auto* win = window_data(hwnd);
    if (!win || !m_gdi_manager || hdc == 0) return;
    RebarModel model;
    {
        std::lock_guard lock(m_control_state_mutex);
        model = m_rebars[hwnd];
    }
    i32 height = 0;
    const auto rects = rebar_layout(hwnd, model, height);
    const u32 style = win->style;
    const bool vert = (style & CCS_VERT) != 0;
    const i32 cw = win->client_rect.right - win->client_rect.left;
    const i32 ch = win->client_rect.bottom - win->client_rect.top;
    auto& gdi = *m_gdi_manager;
    const u32 dc = static_cast<u32>(hdc);
    // RBX_SETBKCOLOR / RBX_SETCOLORSCHEME "have no effect when visual styles
    // are enabled" (Learn): a comctl32 v6 rebar keeps the face colours.
    const bool themed = m_common_controls_v6;
    const auto pick = [&](u32 c, u32 fallback) { return (c == CLR_DEFAULT || c == CLR_NONE) ? fallback : (c & 0xFFFFFFu); };
    const u32 hilite = themed ? sys_colors::get(COLOR_BTNHIGHLIGHT) : pick(model.scheme_highlight, sys_colors::get(COLOR_BTNHIGHLIGHT));
    const u32 shadow = themed ? sys_colors::get(COLOR_BTNSHADOW) : pick(model.scheme_shadow, sys_colors::get(COLOR_BTNSHADOW));
    const u32 text_default = pick(model.text_color, sys_colors::get(COLOR_BTNTEXT));
    const u32 f = model.font ? static_cast<u32>(model.font) : gdi.get_stock_object(DEFAULT_GUI_FONT_ID);
    const u32 old_font = f ? gdi.select_object(dc, f) : 0;
    const i32 old_mode = gdi.set_bk_mode(dc, 1 /*TRANSPARENT*/);
    const u32 old_color = gdi.get_text_color(dc);

    // NM_CUSTOMDRAW: NMCUSTOMDRAW {NMHDR; DWORD dwDrawStage; HDC hdc; RECT rc;
    // DWORD_PTR dwItemSpec; UINT uItemState; LPARAM lItemlParam}.
    const bool x64 = m.cpu_is_64bit();
    const auto custom_draw = [&](u32 stage, const RebarRect& rc, u64 spec, u64 lparam) -> u64 {
        ScratchFrame frame;
        const GuestAddr nm = scratch_alloc(m, 80);
        if (nm == 0) return 0;
        write_ptr(m, nm, hwnd);
        write_ptr(m, nm + (x64 ? 8 : 4), win->ctrl_id);
        (void)m.write_u32(nm + (x64 ? 16 : 8), static_cast<u32>(NM_CUSTOMDRAW));
        const u32 b = x64 ? 24 : 12;
        (void)m.write_u32(nm + b, stage);
        write_ptr(m, nm + b + (x64 ? 8 : 4), hdc);
        const u32 r = b + (x64 ? 16 : 8);
        write_rect(m, nm + r, rc);
        write_ptr(m, nm + r + 16, spec);
        write_ptr(m, nm + r + (x64 ? 32 : 24), lparam);
        const windowing::HWND target = model.notify_parent ? model.notify_parent : win->parent;
        return send_message(target, WM_NOTIFY_, win->ctrl_id, nm);
    };
    const RebarRect whole{0, 0, cw, ch};
    const u64 pre = custom_draw(CDDS_PREPAINT, whole, 0, 0);
    if (!window_data(hwnd)) return;
    if (!(pre & CDRF_SKIPDEFAULT)) {
        // The face and the band colours are WM_ERASEBKGND's (rebar_erase);
        // WM_PAINT / WM_PRINTCLIENT draw over them (rebar_erase_probe:
        // printclient touched only the gripper, ret=0).
        i32 img_w = 0, img_h = 0;
        if (model.image_list && m_image_list_services.size)
            (void)m_image_list_services.size(static_cast<u32>(model.image_list), img_w, img_h);
        for (usize i = 0; i < model.bands.size(); ++i) {
            const auto& rr = rects[i];
            if (!rr.visible) continue;
            const auto& b = model.bands[i];
            u64 item = 0;
            if (pre & CDRF_NOTIFYITEMDRAW) {
                item = custom_draw(CDDS_ITEM | CDDS_PREPAINT, rr.band, b.id, b.lparam);
                if (!window_data(hwnd)) return;
                if (item & CDRF_SKIPDEFAULT) continue;
            }
            const RebarRect& bd = rr.band;
            if (b.bitmap) {
                // hbmBack tiles the band; RBBS_FIXEDBMP anchors the tiles to
                // the rebar instead of the band.
                GdiManager::BitmapRgbaCopy copy;
                if (gdi.copy_bitmap_rgba(static_cast<u32>(b.bitmap), copy) && copy.width > 0 && copy.height > 0) {
                    const u32 mem = gdi.create_compatible_dc(dc);
                    if (mem) {
                        const u32 old = gdi.select_object(mem, static_cast<u32>(b.bitmap));
                        const i32 ox = (b.style & RBBS_FIXEDBMP) ? 0 : bd.left;
                        const i32 oy = (b.style & RBBS_FIXEDBMP) ? 0 : bd.top;
                        for (i32 ty = oy + ((bd.top - oy) / copy.height) * copy.height; ty < bd.bottom; ty += copy.height) {
                            for (i32 tx = ox + ((bd.left - ox) / copy.width) * copy.width; tx < bd.right; tx += copy.width) {
                                const i32 x0 = std::max(tx, bd.left), y0 = std::max(ty, bd.top);
                                const i32 x1 = std::min(tx + copy.width, bd.right), y1 = std::min(ty + copy.height, bd.bottom);
                                if (x1 > x0 && y1 > y0)
                                    (void)gdi.bit_blt(dc, x0, y0, x1 - x0, y1 - y0, mem, x0 - tx, y0 - ty, 0x00CC0020);
                            }
                        }
                        if (old) (void)gdi.select_object(mem, old);
                        (void)gdi.delete_dc(mem);
                    }
                }
            }
            // Gripper: two etched lines along the band.
            if (rr.gripper.right > rr.gripper.left || rr.gripper.bottom > rr.gripper.top) {
                const auto& g = rr.gripper;
                if (!vert) {
                    const i32 x = g.left + 3;
                    (void)gdi.fill_rect_gdi(dc, x, g.top + 2, x + 1, g.bottom - 2, hilite);
                    (void)gdi.fill_rect_gdi(dc, x + 1, g.top + 2, x + 2, g.bottom - 2, shadow);
                } else {
                    const i32 y = g.top + 3;
                    (void)gdi.fill_rect_gdi(dc, g.left + 2, y, g.right - 2, y + 1, hilite);
                    (void)gdi.fill_rect_gdi(dc, g.left + 2, y + 1, g.right - 2, y + 2, shadow);
                }
            }
            // Image and title in the header.
            i32 cx = vert ? rr.caption.top : rr.caption.left;
            if (b.image >= 0 && model.image_list && img_w > 0 && m_image_list_services.display_rgba) {
                std::vector<u8> rgba;
                i32 w = 0, h = 0;
                if (m_image_list_services.display_rgba(static_cast<u32>(model.image_list), b.image, rgba, w, h) &&
                    w > 0 && h > 0 && static_cast<i32>(rgba.size()) >= w * h * 4) {
                    const u32 bmp = gdi.create_bitmap_from_rgba(w, h, rgba);
                    const u32 mem = gdi.create_compatible_dc(dc);
                    if (bmp && mem) {
                        const u32 old = gdi.select_object(mem, bmp);
                        const i32 x = vert ? bd.left + (bd.right - bd.left - w) / 2 : cx + kImagePad / 2;
                        const i32 y = vert ? cx + kImagePad / 2 : bd.top + (bd.bottom - bd.top - h) / 2;
                        (void)gdi.alpha_blend(dc, x, y, w, h, mem, 0, 0, w, h, 255, true);
                        if (old) (void)gdi.select_object(mem, old);
                    }
                    if (mem) (void)gdi.delete_dc(mem);
                    if (bmp) (void)gdi.delete_object(bmp);
                }
                cx += img_w + kImagePad;
            }
            if (!b.text.empty() && !(b.style & RBBS_HIDETITLE)) {
                const u32 color = (!themed && b.fore != CLR_DEFAULT && b.fore != CLR_NONE) ? (b.fore & 0xFFFFFFu) : text_default;
                (void)gdi.set_text_color(dc, color);
                i32 l = vert ? bd.left : cx + kTitlePad / 2, t = vert ? cx : bd.top;
                i32 r = vert ? bd.right : rr.caption.right, btm = vert ? rr.caption.bottom : bd.bottom;
                if (r > l && btm > t)
                    (void)gdi.draw_text_ex(dc, b.text, l, t, r, btm,
                                           DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS, nullptr);
            }
            // Chevron: a "»" glyph.
            if (rr.has_chevron) {
                const auto& c = rr.chevron;
                const i32 mx = (c.left + c.right) / 2, my = (c.top + c.bottom) / 2;
                for (i32 k = 0; k < 2; ++k)
                    for (i32 d = 0; d < 3; ++d) {
                        const i32 x = mx - 3 + k * 4 + d, y0 = my - 3 + d, y1 = my + 3 - d;
                        (void)gdi.fill_rect_gdi(dc, x, y0, x + 1, y0 + 1, sys_colors::get(COLOR_BTNTEXT));
                        (void)gdi.fill_rect_gdi(dc, x, y1, x + 1, y1 + 1, sys_colors::get(COLOR_BTNTEXT));
                    }
            }
            // RBS_BANDBORDERS: an etched line after the band and under its row.
            if (style & RBS_BANDBORDERS) {
                if (!vert) {
                    if (bd.right < cw) {
                        (void)gdi.fill_rect_gdi(dc, bd.right, bd.top, bd.right + 1, bd.bottom, shadow);
                        (void)gdi.fill_rect_gdi(dc, bd.right + 1, bd.top, bd.right + 2, bd.bottom, hilite);
                    }
                    if (bd.bottom < ch) {
                        (void)gdi.fill_rect_gdi(dc, bd.left, bd.bottom, bd.right, bd.bottom + 1, shadow);
                        (void)gdi.fill_rect_gdi(dc, bd.left, bd.bottom + 1, bd.right, bd.bottom + 2, hilite);
                    }
                } else {
                    if (bd.bottom < ch) {
                        (void)gdi.fill_rect_gdi(dc, bd.left, bd.bottom, bd.right, bd.bottom + 1, shadow);
                        (void)gdi.fill_rect_gdi(dc, bd.left, bd.bottom + 1, bd.right, bd.bottom + 2, hilite);
                    }
                    if (bd.right < cw) {
                        (void)gdi.fill_rect_gdi(dc, bd.right, bd.top, bd.right + 1, bd.bottom, shadow);
                        (void)gdi.fill_rect_gdi(dc, bd.right + 1, bd.top, bd.right + 2, bd.bottom, hilite);
                    }
                }
            }
            if ((pre & CDRF_NOTIFYITEMDRAW) && (item & CDRF_NOTIFYPOSTPAINT)) {
                (void)custom_draw(CDDS_ITEM | CDDS_POSTPAINT, rr.band, b.id, b.lparam);
                if (!window_data(hwnd)) return;
            }
            if ((item & CDRF_NEWFONT) && f) (void)gdi.select_object(dc, f);
        }
        if (pre & CDRF_NOTIFYPOSTPAINT) (void)custom_draw(CDDS_POSTPAINT, whole, 0, 0);
    }
    if (!window_data(hwnd)) return;
    (void)gdi.set_text_color(dc, old_color);
    (void)gdi.set_bk_mode(dc, old_mode);
    if (old_font) (void)gdi.select_object(dc, old_font);
}

void MessageSendManager::rebar_erase(windowing::HWND hwnd, u64 hdc) {
    // WM_ERASEBKGND fills the whole client area in the caller's DC (its
    // viewport as set: a band child asking for its parent's background moves
    // the origin onto itself), measured by tools/oracle_probe/
    // rebar_erase_probe.c (tests/oracle_data/rebar_erase_probe{32,64}.expected,
    // comctl32 v5 and v6 alike): ret=1; every pixel COLOR_BTNFACE; a band's
    // RBBIM_COLORS clrBack fills that band; RB_SETBKCOLOR sent after the band
    // was inserted changes nothing there.
    auto* win = window_data(hwnd);
    if (!win || !m_gdi_manager || hdc == 0) return;
    RebarModel model;
    {
        std::lock_guard lock(m_control_state_mutex);
        model = m_rebars[hwnd];
    }
    i32 height = 0;
    const auto rects = rebar_layout(hwnd, model, height);
    const i32 cw = win->client_rect.right - win->client_rect.left;
    const i32 ch = win->client_rect.bottom - win->client_rect.top;
    auto& gdi = *m_gdi_manager;
    const u32 dc = static_cast<u32>(hdc);
    const u32 btnface = sys_colors::get(COLOR_BTNFACE);
    // Outside every band: the rebar's own background. Learn RB_SETBKCOLOR:
    // no effect with visual styles. Without them the colour applies where
    // no band covers the client area (pending measurement: the probe's band
    // covers the whole client area).
    const bool themed = m_common_controls_v6;
    const u32 face = (themed || model.bk_color == CLR_DEFAULT || model.bk_color == CLR_NONE)
                         ? btnface : (model.bk_color & 0xFFFFFFu);
    (void)gdi.fill_rect_gdi(dc, 0, 0, cw, ch, face);
    for (usize i = 0; i < model.bands.size() && i < rects.size(); ++i) {
        if (!rects[i].visible) continue;
        const auto& b = model.bands[i];
        const RebarRect& bd = rects[i].band;
        const u32 back = (b.back == CLR_DEFAULT || b.back == CLR_NONE) ? btnface : (b.back & 0xFFFFFFu);
        (void)gdi.fill_rect_gdi(dc, bd.left, bd.top, bd.right, bd.bottom, back);
    }
}

// =============================================================================
// Band sizing
// =============================================================================

void MessageSendManager::rebar_toggle_band(Marshaler& m, windowing::HWND hwnd, i32 band) {
    // A click on the caption (or a double click with RBS_DBLCLKTOGGLE)
    // toggles the band between maximized and minimized, after RBN_MINMAX
    // (nonzero prevents it).
    if (rebar_notify(m, hwnd, RBN_MINMAX, band, true) != 0) return;
    {
        std::lock_guard lock(m_control_state_mutex);
        auto& model = m_rebars[hwnd];
        if (band < 0 || band >= static_cast<i32>(model.bands.size())) return;
        auto& b = model.bands[static_cast<usize>(band)];
        if (b.style & RBBS_FIXEDSIZE) return;
        const u32 full = b.cx_ideal ? std::max(b.cx_ideal, b.cx_min) : 0xFFFFu;
        b.cx = b.cx > b.cx_min ? b.cx_min : full;
    }
    rebar_apply_layout(&m, hwnd, true);
    (void)rebar_notify(m, hwnd, RBN_LAYOUTCHANGED, -1, false);
}

void MessageSendManager::rebar_drag_move(Marshaler* m, windowing::HWND hwnd, i32 x, i32 y) {
    // Dragging a band's gripper along the bar moves the band's leading edge
    // (the band before it in the row gives or takes the width); across a
    // row edge it moves the band to the end of the row before or the start
    // of the row after -- the band order stays (RBS_FIXEDORDER allows this).
    RebarModel model;
    {
        std::lock_guard lock(m_control_state_mutex);
        model = m_rebars[hwnd];
    }
    auto* win = m_hwnd_mgr.find(hwnd);
    const i32 band = model.drag_band;
    if (!win || band < 0 || band >= static_cast<i32>(model.bands.size())) return;
    if (model.bands[static_cast<usize>(band)].style & RBBS_FIXEDSIZE) return;
    const bool vert = (win->style & CCS_VERT) != 0;
    i32 height = 0;
    const auto rects = rebar_layout(hwnd, model, height);
    const i32 along = vert ? y : x, across = vert ? x : y;
    const i32 d_along = along - (vert ? model.drag_y : model.drag_x);
    const auto& me = rects[static_cast<usize>(band)];
    const i32 row_lo = vert ? me.band.left : me.band.top, row_hi = vert ? me.band.right : me.band.bottom;
    bool changed = false;
    if (across < row_lo || across >= row_hi) {
        const bool up = across < row_lo;
        // Rows: first band of each row.
        auto& bands = model.bands;
        const auto first_in_row = [&](i32 i) {
            while (i > 0 && !rects[static_cast<usize>(i)].visible) --i;
            return rects[static_cast<usize>(i)].row;
        };
        (void)first_in_row;
        const bool row_start = band == 0 || (bands[static_cast<usize>(band)].style & RBBS_BREAK) ||
                               rects[static_cast<usize>(band)].row != rects[static_cast<usize>(band) - 1].row;
        i32 next = band + 1;
        while (next < static_cast<i32>(bands.size()) && !rects[static_cast<usize>(next)].visible) ++next;
        const bool row_end = next >= static_cast<i32>(bands.size()) || rects[static_cast<usize>(next)].row != me.row;
        if (up && row_start && me.row > 0) {
            bands[static_cast<usize>(band)].style &= ~RBBS_BREAK;
            if (!row_end) bands[static_cast<usize>(next)].style |= RBBS_BREAK;
            changed = true;
        } else if (!up && row_end) {
            bands[static_cast<usize>(band)].style |= RBBS_BREAK;
            if (row_start && !row_end && next < static_cast<i32>(bands.size())) bands[static_cast<usize>(next)].style |= RBBS_BREAK;
            changed = true;
        }
    } else if (d_along != 0) {
        i32 prev = band - 1;
        while (prev >= 0 && !rects[static_cast<usize>(prev)].visible) --prev;
        if (prev >= 0 && rects[static_cast<usize>(prev)].row == me.row) {
            auto& p = model.bands[static_cast<usize>(prev)];
            const auto& pr = rects[static_cast<usize>(prev)];
            const i32 cur = vert ? pr.band.bottom - pr.band.top : pr.band.right - pr.band.left;
            const i32 minw = (vert ? pr.child.top - pr.band.top : pr.child.left - pr.band.left) + static_cast<i32>(p.cx_min);
            const i32 want = std::max(minw, cur + d_along);
            if (want != cur && !(p.style & RBBS_FIXEDSIZE)) {
                p.cx = static_cast<u32>(want);
                changed = true;
            }
        }
    }
    {
        std::lock_guard lock(m_control_state_mutex);
        auto& live = m_rebars[hwnd];
        if (changed) live.bands = model.bands;
        live.drag_x = x;
        live.drag_y = y;
        if (changed) live.drag_moved = true;
    }
    if (changed) rebar_apply_layout(m, hwnd, true);
}

// =============================================================================
// Class procedure
// =============================================================================

bool MessageSendManager::dispatch_rebar_control(Marshaler& m, windowing::HWND hwnd, u32 msg, u64 wParam,
                                                u64 lParam) {
    auto* win = window_data(hwnd);
    if (!win) return false;
    {
        auto name = win->control_class_name();
        for (auto& c : name) c = static_cast<wchar_t>(std::towlower(c));
        if (name != L"rebarwindow32") return false;
    }
    const bool x64 = m.cpu_is_64bit();
    const BandLayout L(x64);
    const auto done = [&](u64 v) { m.set_return(v); return true; };
    const auto pt = [&] { return std::pair<i32, i32>{static_cast<i16>(lParam & 0xFFFF), static_cast<i16>((lParam >> 16) & 0xFFFF)}; };
    const auto layout_now = [&](i32& height) {
        RebarModel copy;
        {
            std::lock_guard lock(m_control_state_mutex);
            copy = m_rebars[hwnd];
        }
        return std::pair{rebar_layout(hwnd, copy, height), copy};
    };
    const auto hit = [&](i32 x, i32 y, u32& flags) {
        i32 h = 0;
        auto [rects, copy] = layout_now(h);
        flags = RBHT_NOWHERE;
        for (usize i = 0; i < rects.size(); ++i) {
            const auto& r = rects[i];
            if (!r.visible || !inside(r.band, x, y)) continue;
            if (inside(r.gripper, x, y)) flags = RBHT_GRABBER;
            else if (r.has_chevron && inside(r.chevron, x, y)) flags = RBHT_CHEVRON;
            else if (inside(r.caption, x, y)) flags = RBHT_CAPTION;
            else flags = RBHT_CLIENT;
            return static_cast<i32>(i);
        }
        return -1;
    };

    // ---- Messages that call back into the guest (no state lock held) ----
    switch (msg) {
    case WM_COMMAND_: case WM_NOTIFY_: case WM_DRAWITEM_: case WM_MEASUREITEM_: case WM_DELETEITEM_:
    case WM_VKEYTOITEM_: case WM_CHARTOITEM_: case WM_COMPAREITEM_: {
        // "About Rebar Controls": the rebar forwards its band children's
        // notifications and messages to its parent (or RBX_SETPARENT's).
        windowing::HWND target = win->parent;
        {
            std::lock_guard lock(m_control_state_mutex);
            if (auto it = m_rebars.find(hwnd); it != m_rebars.end() && it->second.notify_parent)
                target = it->second.notify_parent;
        }
        return done(target ? send_message(target, msg, wParam, lParam) : 0);
    }
    case WM_PAINT_:
        if (wParam != 0) {
            rebar_paint(m, hwnd, wParam);
        } else if (m_paint_mgr) {
            PaintStruct ps{};
            const u64 dc = m_paint_mgr->begin_paint(static_cast<u64>(hwnd), ps);
            if (dc != 0) {
                rebar_paint(m, hwnd, dc);
                (void)m_paint_mgr->end_paint(static_cast<u64>(hwnd), ps);
            }
        }
        return done(0);
    case WM_PRINTCLIENT_:
        rebar_paint(m, hwnd, wParam);
        return done(0);
    case WM_ERASEBKGND_:
        rebar_erase(hwnd, wParam);
        return done(1);
    case WM_SIZE_: {
        rebar_apply_layout(&m, hwnd, true);
        if (win->style & RBS_AUTOSIZE) {
            // RBN_AUTOSIZE: NMRBAUTOSIZE {NMHDR; BOOL fChanged; RECT
            // rcTarget; RECT rcActual}.
            auto* w = window_data(hwnd);
            if (w) {
                ScratchFrame frame;
                const GuestAddr nm = scratch_alloc(m, x64 ? 64 : 48);
                if (nm) {
                    const u32 o = x64 ? 24 : 12;
                    write_ptr(m, nm, hwnd);
                    write_ptr(m, nm + (x64 ? 8 : 4), w->ctrl_id);
                    (void)m.write_u32(nm + (x64 ? 16 : 8), static_cast<u32>(RBN_AUTOSIZE));
                    const RebarRect target{0, 0, static_cast<i32>(lParam & 0xFFFF), static_cast<i32>((lParam >> 16) & 0xFFFF)};
                    const RebarRect actual{0, 0, w->client_rect.right - w->client_rect.left,
                                           w->client_rect.bottom - w->client_rect.top};
                    (void)m.write_u32(nm + o, (target.right != actual.right || target.bottom != actual.bottom) ? 1u : 0u);
                    write_rect(m, nm + o + 4, target);
                    write_rect(m, nm + o + 20, actual);
                    windowing::HWND t = w->parent;
                    {
                        std::lock_guard lock(m_control_state_mutex);
                        if (m_rebars[hwnd].notify_parent) t = m_rebars[hwnd].notify_parent;
                    }
                    (void)send_message(t, WM_NOTIFY_, w->ctrl_id, nm);
                }
            }
        }
        return done(0);
    }
    case WM_NCHITTEST_: {
        // NM_NCHITTEST (NMMOUSE: dwItemSpec = the band, pt): a nonzero
        // answer replaces the default hit test.
        const auto origin = client_origin_to_desktop(m_hwnd_mgr, hwnd);
        const auto [sx, sy] = pt();
        const i32 x = sx - origin.x, y = sy - origin.y;
        u32 flags = 0;
        const i32 band = hit(x, y, flags);
        ScratchFrame frame;
        const GuestAddr nm = scratch_alloc(m, x64 ? 56 : 32);
        if (nm == 0) return false;
        write_ptr(m, nm, hwnd);
        write_ptr(m, nm + (x64 ? 8 : 4), win->ctrl_id);
        (void)m.write_u32(nm + (x64 ? 16 : 8), static_cast<u32>(NM_NCHITTEST));
        const u32 b = x64 ? 24 : 12;
        write_ptr(m, nm + b, static_cast<u64>(static_cast<i64>(band)));
        (void)m.write_u32(nm + b + (x64 ? 16 : 8), static_cast<u32>(x));
        (void)m.write_u32(nm + b + (x64 ? 20 : 12), static_cast<u32>(y));
        windowing::HWND t = win->parent;
        {
            std::lock_guard lock(m_control_state_mutex);
            if (m_rebars[hwnd].notify_parent) t = m_rebars[hwnd].notify_parent;
        }
        const u64 r = send_message(t, WM_NOTIFY_, win->ctrl_id, nm);
        if (r != 0) return done(r);
        return false;
    }
    case WM_SETCURSOR_: {
        const i32 ht = static_cast<i16>(lParam & 0xFFFF);
        if (ht == 1 /*HTCLIENT*/ && m_cursor_hook && m_cursor_query) {
            const auto screen = m_cursor_query();
            const auto origin = client_origin_to_desktop(m_hwnd_mgr, hwnd);
            u32 flags = 0;
            const i32 band = hit(screen.x - origin.x, screen.y - origin.y, flags);
            bool fixed = true;
            {
                std::lock_guard lock(m_control_state_mutex);
                auto& model = m_rebars[hwnd];
                if (band >= 0 && band < static_cast<i32>(model.bands.size()))
                    fixed = (model.bands[static_cast<usize>(band)].style & RBBS_FIXEDSIZE) != 0;
            }
            if (band >= 0 && flags == RBHT_GRABBER && !fixed) {
                m_cursor_hook(IDC_SIZEALL);
                return done(1);
            }
        }
        return false;
    }
    case WM_LBUTTONDOWN_: {
        const auto [x, y] = pt();
        u32 flags = 0;
        const i32 band = hit(x, y, flags);
        if (band < 0) return done(0);
        if (flags == RBHT_CHEVRON) {
            std::lock_guard lock(m_control_state_mutex);
            m_rebars[hwnd].pressed_chevron = band;
            return done(0);
        }
        if (flags != RBHT_GRABBER && flags != RBHT_CAPTION) return done(0);
        if (rebar_notify(m, hwnd, RBN_BEGINDRAG, band, true) != 0) return done(0);  // nonzero aborts
        {
            std::lock_guard lock(m_control_state_mutex);
            auto& model = m_rebars[hwnd];
            model.drag_band = band;
            model.drag_x = x;
            model.drag_y = y;
            model.drag_moved = false;
            model.drag_user = true;
        }
        if (m_capture_hook) m_capture_hook(hwnd);
        return done(0);
    }
    case WM_MOUSEMOVE_: {
        bool dragging = false;
        {
            std::lock_guard lock(m_control_state_mutex);
            auto it = m_rebars.find(hwnd);
            dragging = it != m_rebars.end() && it->second.drag_band >= 0 && it->second.drag_user;
        }
        if (dragging) {
            const auto [x, y] = pt();
            rebar_drag_move(&m, hwnd, x, y);
        }
        return done(0);
    }
    case WM_LBUTTONUP_: {
        const auto [x, y] = pt();
        i32 band = -1, chevron = -1;
        bool moved = false;
        {
            std::lock_guard lock(m_control_state_mutex);
            auto& model = m_rebars[hwnd];
            if (model.drag_user) band = model.drag_band;
            moved = model.drag_moved;
            chevron = model.pressed_chevron;
            model.pressed_chevron = -1;
            if (model.drag_user) { model.drag_band = -1; model.drag_user = false; }
        }
        if (chevron >= 0) {
            u32 flags = 0;
            if (hit(x, y, flags) == chevron && flags == RBHT_CHEVRON)
                (void)send_message(hwnd, RBX_PUSHCHEVRON, static_cast<u64>(chevron), 0);
            return done(0);
        }
        if (band < 0) return done(0);
        if (m_hwnd_mgr.get_capture() == hwnd && m_capture_hook) m_capture_hook(windowing::NULL_HWND);
        (void)rebar_notify(m, hwnd, RBN_ENDDRAG, band, true);
        (void)rebar_notify(m, hwnd, NM_RELEASEDCAPTURE, -1, false);
        if (moved) (void)rebar_notify(m, hwnd, RBN_LAYOUTCHANGED, -1, false);
        else if (!(win->style & RBS_DBLCLKTOGGLE)) rebar_toggle_band(m, hwnd, band);
        return done(0);
    }
    case WM_LBUTTONDBLCLK_: {
        if (!(win->style & RBS_DBLCLKTOGGLE)) return done(0);
        const auto [x, y] = pt();
        u32 flags = 0;
        const i32 band = hit(x, y, flags);
        if (band >= 0 && (flags == RBHT_GRABBER || flags == RBHT_CAPTION)) rebar_toggle_band(m, hwnd, band);
        return done(0);
    }
    case WM_CAPTURECHANGED_: {
        i32 band = -1;
        {
            std::lock_guard lock(m_control_state_mutex);
            auto& model = m_rebars[hwnd];
            if (model.drag_user && static_cast<windowing::HWND>(lParam) != hwnd) {
                band = model.drag_band;
                model.drag_band = -1;
                model.drag_user = false;
            }
        }
        if (band >= 0) (void)rebar_notify(m, hwnd, RBN_ENDDRAG, band, true);
        return false;
    }
    case RBX_DELETEBAND: {
        const i32 i = static_cast<i32>(wParam);
        {
            std::lock_guard lock(m_control_state_mutex);
            if (i < 0 || i >= static_cast<i32>(m_rebars[hwnd].bands.size())) return done(0);
        }
        (void)rebar_notify(m, hwnd, RBN_DELETINGBAND, i, true);
        windowing::HWND child = 0;
        {
            std::lock_guard lock(m_control_state_mutex);
            auto& model = m_rebars[hwnd];
            if (i >= static_cast<i32>(model.bands.size())) return done(0);
            child = model.bands[static_cast<usize>(i)].child;
            model.bands.erase(model.bands.begin() + i);
        }
        if (child) m_bridge.set_visible(child, false);  // the child is hidden, not destroyed
        // RBN_DELETEDBAND: uBand still names the deleted index.
        {
            ScratchFrame frame;
            const GuestAddr nm = scratch_alloc(m, x64 ? 48 : 32);
            if (nm) {
                write_ptr(m, nm, hwnd);
                write_ptr(m, nm + (x64 ? 8 : 4), win->ctrl_id);
                (void)m.write_u32(nm + (x64 ? 16 : 8), static_cast<u32>(RBN_DELETEDBAND));
                (void)m.write_u32(nm + (x64 ? 28 : 16), static_cast<u32>(i));
                windowing::HWND t = win->parent;
                {
                    std::lock_guard lock(m_control_state_mutex);
                    if (m_rebars[hwnd].notify_parent) t = m_rebars[hwnd].notify_parent;
                }
                (void)send_message(t, WM_NOTIFY_, win->ctrl_id, nm);
            }
        }
        rebar_apply_layout(&m, hwnd, true);
        return done(1);
    }
    case RBX_PUSHCHEVRON: {
        // RBN_CHEVRONPUSHED: NMREBARCHEVRON {NMHDR; UINT uBand; UINT wID;
        // LPARAM lParam; RECT rc; LPARAM lParamNM}.
        const i32 i = static_cast<i32>(wParam);
        i32 h = 0;
        auto [rects, copy] = layout_now(h);
        if (i < 0 || i >= static_cast<i32>(copy.bands.size())) return done(0);
        ScratchFrame frame;
        const GuestAddr nm = scratch_alloc(m, x64 ? 64 : 44);
        if (nm == 0) return done(0);
        const u32 o = x64 ? 24 : 12;
        write_ptr(m, nm, hwnd);
        write_ptr(m, nm + (x64 ? 8 : 4), win->ctrl_id);
        (void)m.write_u32(nm + (x64 ? 16 : 8), static_cast<u32>(RBN_CHEVRONPUSHED));
        (void)m.write_u32(nm + o, static_cast<u32>(i));
        (void)m.write_u32(nm + o + 4, copy.bands[static_cast<usize>(i)].id);
        write_ptr(m, nm + o + 8, copy.bands[static_cast<usize>(i)].lparam);
        const u32 rc = o + (x64 ? 16 : 12);
        write_rect(m, nm + rc, rects[static_cast<usize>(i)].has_chevron ? rects[static_cast<usize>(i)].chevron
                                                                         : rects[static_cast<usize>(i)].band);
        write_ptr(m, nm + rc + 16, lParam);
        windowing::HWND t = copy.notify_parent ? copy.notify_parent : win->parent;
        (void)send_message(t, WM_NOTIFY_, win->ctrl_id, nm);
        return done(0);
    }
    case RBX_BEGINDRAG: {
        // Programmatic drag (IDropTarget): no RBN_BEGINDRAG. (DWORD)-1 =
        // the last message's position, which the caller's thread knows.
        u32 coords = static_cast<u32>(lParam);
        if (coords == 0xFFFFFFFFu) {
            const auto screen = m_cursor_query ? m_cursor_query() : windowing::Point{0, 0};
            const auto origin = client_origin_to_desktop(m_hwnd_mgr, hwnd);
            coords = (static_cast<u32>(static_cast<u16>(screen.x - origin.x))) |
                     (static_cast<u32>(static_cast<u16>(screen.y - origin.y)) << 16);
        }
        std::lock_guard lock(m_control_state_mutex);
        auto& model = m_rebars[hwnd];
        if (static_cast<i32>(wParam) >= 0 && static_cast<i32>(wParam) < static_cast<i32>(model.bands.size())) {
            model.drag_band = static_cast<i32>(wParam);
            model.drag_x = static_cast<i16>(coords & 0xFFFF);
            model.drag_y = static_cast<i16>(coords >> 16);
            model.drag_moved = false;
            model.drag_user = false;
        }
        return done(0);
    }
    case RBX_DRAGMOVE: {
        u32 coords = static_cast<u32>(lParam);
        if (coords == 0xFFFFFFFFu) {
            const auto screen = m_cursor_query ? m_cursor_query() : windowing::Point{0, 0};
            const auto origin = client_origin_to_desktop(m_hwnd_mgr, hwnd);
            coords = (static_cast<u32>(static_cast<u16>(screen.x - origin.x))) |
                     (static_cast<u32>(static_cast<u16>(screen.y - origin.y)) << 16);
        }
        rebar_drag_move(&m, hwnd, static_cast<i16>(coords & 0xFFFF), static_cast<i16>(coords >> 16));
        return done(0);
    }
    case RBX_ENDDRAG: {
        std::lock_guard lock(m_control_state_mutex);
        auto& model = m_rebars[hwnd];
        if (!model.drag_user) model.drag_band = -1;  // no RBN_ENDDRAG
        return done(0);
    }
    case WM_SETFONT_: {
        {
            std::lock_guard lock(m_control_state_mutex);
            m_rebars[hwnd].font = wParam;
        }
        rebar_apply_layout(&m, hwnd, true);
        if (lParam) rebar_invalidate(hwnd);
        return done(0);
    }
    case WM_PRINT_:
        return false;  // DefWindowProc: WM_PRINTCLIENT to this window
    case WM_NCDESTROY_: {
        std::lock_guard lock(m_control_state_mutex);
        m_rebars.erase(hwnd);
        return false;
    }
    default:
        break;
    }
    if (msg >= WM_CTLCOLORMSGBOX_ && msg <= WM_CTLCOLORSTATIC_) {
        windowing::HWND target = win->parent;
        {
            std::lock_guard lock(m_control_state_mutex);
            if (auto it = m_rebars.find(hwnd); it != m_rebars.end() && it->second.notify_parent)
                target = it->second.notify_parent;
        }
        return done(target ? send_message(target, msg, wParam, lParam) : 0);
    }

    u64 result = 0;
    bool relayout = false, repaint = false;
    std::unique_lock lock(m_control_state_mutex);
    auto& model = m_rebars[hwnd];
    const i32 count = static_cast<i32>(model.bands.size());
    // REBARBANDINFO: fields past cbSize are not read or written.
    const auto has = [&](u32 cb, u32 offset, u32 bytes) { return cb >= offset + bytes; };
    auto read_band = [&](GuestAddr p, bool wide, RebarBand& b) -> bool {
        const u32 cb = m.read_u32(p + L.cb).value_or(0);
        if (cb < L.v3_size) {
            VITREO_TRACE("[rebar] band info rejected cbSize=%u\n", cb);
            return false;
        }
        const u32 mask = m.read_u32(p + L.mask).value_or(0);
        if (mask & RBBIM_STYLE) b.style = m.read_u32(p + L.style).value_or(0);
        if (mask & RBBIM_COLORS) { b.fore = m.read_u32(p + L.fore).value_or(0); b.back = m.read_u32(p + L.back).value_or(0); }
        if (mask & RBBIM_TEXT) {
            const GuestAddr t = static_cast<GuestAddr>(m.read_ptr(p + L.text).value_or(0));
            b.text.clear();
            if (t) {
                if (wide) { for (u32 i = 0; i < 1024; ++i) { const u16 ch = m.read_u16(t + i * 2).value_or(0); if (!ch) break; b.text.push_back(ch); } }
                else if (auto a = m.read_ansi_string(t); a.is_ok()) for (wchar_t c : ansi_text::text_from_acp(a.value())) b.text.push_back(static_cast<char16_t>(c));
            }
        }
        if (mask & RBBIM_IMAGE) b.image = static_cast<i32>(m.read_u32(p + L.image).value_or(0));
        if (mask & RBBIM_CHILD) b.child = static_cast<windowing::HWND>(m.read_ptr(p + L.child).value_or(0));
        if (mask & RBBIM_CHILDSIZE) {
            b.cx_min = m.read_u32(p + L.cx_min).value_or(0);
            b.cy_min = m.read_u32(p + L.cy_min).value_or(0);
            if (has(cb, L.cy_child, 4)) b.cy_child = m.read_u32(p + L.cy_child).value_or(0);
            if (has(cb, L.cy_max, 4)) b.cy_max = m.read_u32(p + L.cy_max).value_or(0);
            if (has(cb, L.cy_integral, 4)) b.cy_integral = m.read_u32(p + L.cy_integral).value_or(0);
        }
        if (mask & RBBIM_SIZE) b.cx = m.read_u32(p + L.cx).value_or(0);
        if (mask & RBBIM_BACKGROUND) b.bitmap = m.read_ptr(p + L.bitmap).value_or(0);
        if (mask & RBBIM_ID) b.id = m.read_u32(p + L.id).value_or(0);
        if ((mask & RBBIM_IDEALSIZE) && has(cb, L.cx_ideal, 4)) b.cx_ideal = m.read_u32(p + L.cx_ideal).value_or(0);
        if ((mask & RBBIM_LPARAM) && has(cb, L.lparam, x64 ? 8 : 4)) b.lparam = m.read_ptr(p + L.lparam).value_or(0);
        if ((mask & RBBIM_HEADERSIZE) && has(cb, L.cx_header, 4)) {
            b.cx_header = static_cast<i32>(m.read_u32(p + L.cx_header).value_or(0));
            b.header_set = true;
        }
        if ((mask & RBBIM_CHEVRONSTATE) && has(cb, L.chevron_state, 4))
            b.chevron_state = m.read_u32(p + L.chevron_state).value_or(0);
        return true;
    };
    VITREO_TRACE("[rebar] msg=0x%x hwnd=0x%x wParam=0x%llx\n", msg, hwnd, static_cast<unsigned long long>(wParam));
    switch (msg) {
    case RBX_INSERTBANDA: case RBX_INSERTBANDW: {
        i32 at = static_cast<i32>(wParam);
        if (at == -1 || at > count) at = count;
        if (at < 0 || lParam == 0) break;
        RebarBand b;
        if (!read_band(lParam, msg == RBX_INSERTBANDW, b)) break;
        model.bands.insert(model.bands.begin() + at, b);
        VITREO_TRACE("[rebar] insert hwnd=0x%x at=%d style=0x%x child=0x%x cxMin=%u cyMin=%u cx=%u cyChild=%u header=%d\n",
                     hwnd, at, b.style, b.child, b.cx_min, b.cy_min, b.cx, b.cy_child, b.cx_header);
        lock.unlock();
        if (b.child) {
            // RBX_INSERTBAND makes the band's child a child of the rebar.
            windowing::HWND previous = 0;
            (void)m_hwnd_mgr.set_parent(b.child, hwnd, previous);
            (void)m_bridge.rebar_attach_child(hwnd, b.child);
            if (!(b.style & RBBS_HIDDEN)) m_bridge.set_visible(b.child, true);
        }
        rebar_apply_layout(&m, hwnd, true);
        return done(1);
    }
    case RBX_SETBANDINFOA: case RBX_SETBANDINFOW: {
        const i32 i = static_cast<i32>(wParam);
        if (i < 0 || i >= count || lParam == 0) break;
        RebarBand b = model.bands[static_cast<usize>(i)];
        const windowing::HWND old_child = b.child;
        if (!read_band(lParam, msg == RBX_SETBANDINFOW, b)) break;
        model.bands[static_cast<usize>(i)] = b;
        lock.unlock();
        if (b.child != old_child) {
            if (old_child) m_bridge.set_visible(old_child, false);
            if (b.child) {
                windowing::HWND previous = 0;
                (void)m_hwnd_mgr.set_parent(b.child, hwnd, previous);
                (void)m_bridge.rebar_attach_child(hwnd, b.child);
            }
        }
        if (b.child) m_bridge.set_visible(b.child, !(b.style & RBBS_HIDDEN));
        rebar_apply_layout(&m, hwnd, true);
        return done(1);
    }
    case RBX_GETBANDINFOA: case RBX_GETBANDINFOW: case RBX_GETBANDINFOOLD: {
        const i32 i = static_cast<i32>(wParam);
        if (i < 0 || i >= count || lParam == 0) break;
        const u32 cb = m.read_u32(lParam).value_or(0);
        if (cb < L.v3_size) break;
        const u32 mask = m.read_u32(lParam + L.mask).value_or(0);
        const auto b = model.bands[static_cast<usize>(i)];
        const RebarModel copy = model;
        lock.unlock();
        if (mask & RBBIM_STYLE) (void)m.write_u32(lParam + L.style, b.style);
        if (mask & RBBIM_COLORS) { (void)m.write_u32(lParam + L.fore, b.fore); (void)m.write_u32(lParam + L.back, b.back); }
        if (mask & RBBIM_IMAGE) (void)m.write_u32(lParam + L.image, static_cast<u32>(b.image));
        if (mask & RBBIM_CHILD) (void)m.write_ptr(lParam + L.child, b.child);
        if (mask & RBBIM_CHILDSIZE) {
            (void)m.write_u32(lParam + L.cx_min, b.cx_min);
            (void)m.write_u32(lParam + L.cy_min, b.cy_min);
            if (has(cb, L.cy_child, 4)) (void)m.write_u32(lParam + L.cy_child, b.cy_child);
            if (has(cb, L.cy_max, 4)) (void)m.write_u32(lParam + L.cy_max, b.cy_max);
            if (has(cb, L.cy_integral, 4)) (void)m.write_u32(lParam + L.cy_integral, b.cy_integral);
        }
        if (mask & RBBIM_SIZE) (void)m.write_u32(lParam + L.cx, b.cx);
        if (mask & RBBIM_BACKGROUND) (void)m.write_ptr(lParam + L.bitmap, b.bitmap);
        if (mask & RBBIM_ID) (void)m.write_u32(lParam + L.id, b.id);
        if ((mask & RBBIM_IDEALSIZE) && has(cb, L.cx_ideal, 4)) (void)m.write_u32(lParam + L.cx_ideal, b.cx_ideal);
        if ((mask & RBBIM_LPARAM) && has(cb, L.lparam, x64 ? 8 : 4)) (void)m.write_ptr(lParam + L.lparam, b.lparam);
        if ((mask & RBBIM_HEADERSIZE) && has(cb, L.cx_header, 4)) {
            i32 h = 0;
            const auto rects = rebar_layout(hwnd, copy, h);
            const auto& r = rects[static_cast<usize>(i)];
            const bool vert = (win->style & CCS_VERT) != 0;
            const i32 header = b.header_set ? b.cx_header
                             : (r.visible ? (vert ? r.child.top - r.band.top : r.child.left - r.band.left) : 0);
            (void)m.write_u32(lParam + L.cx_header, static_cast<u32>(header));
        }
        if ((mask & RBBIM_CHEVRONLOCATION) && has(cb, L.chevron_rc, 16)) {
            i32 h = 0;
            const auto rects = rebar_layout(hwnd, copy, h);
            write_rect(m, lParam + L.chevron_rc, rects[static_cast<usize>(i)].has_chevron ? rects[static_cast<usize>(i)].chevron
                                                                                       : RebarRect{});
        }
        if ((mask & RBBIM_CHEVRONSTATE) && has(cb, L.chevron_state, 4))
            (void)m.write_u32(lParam + L.chevron_state, b.chevron_state);
        if (mask & RBBIM_TEXT) {
            const GuestAddr t = static_cast<GuestAddr>(m.read_ptr(lParam + L.text).value_or(0));
            const i32 cch = static_cast<i32>(m.read_u32(lParam + L.cch).value_or(0));
            if (t && cch > 0) {
                if (msg == RBX_GETBANDINFOW) {
                    const usize n = std::min<usize>(b.text.size(), static_cast<usize>(cch - 1));
                    for (usize k = 0; k < n; ++k) (void)m.write_u16(t + k * 2, b.text[k]);
                    (void)m.write_u16(t + n * 2, 0);
                } else {
                    std::wstring w;
                    for (char16_t c : b.text) w.push_back(static_cast<wchar_t>(c));
                    std::string a = ansi_text::to_ansi(w);
                    if (a.size() > static_cast<usize>(cch - 1)) a.resize(static_cast<usize>(cch - 1));
                    for (usize k = 0; k < a.size(); ++k) (void)m.write_u8(t + k, static_cast<u8>(a[k]));
                    (void)m.write_u8(t + a.size(), 0);
                }
            }
        }
        return done(1);
    }
    case RBX_GETBARINFO: case RBX_SETBARINFO: {
        // REBARINFO {UINT cbSize; UINT fMask; HIMAGELIST himl;}; RBIM_IMAGELIST 1.
        if (lParam == 0) break;
        const u32 cb = m.read_u32(lParam).value_or(0);
        if (cb < (x64 ? 16u : 12u)) break;
        const u32 mask = m.read_u32(lParam + 4).value_or(0);
        if (msg == RBX_SETBARINFO) {
            if (mask & 1) { model.image_list = m.read_ptr(lParam + 8).value_or(0); relayout = true; }
        } else if (mask & 1) {
            (void)m.write_ptr(lParam + 8, model.image_list);
        }
        result = 1;
        break;
    }
    case RBX_SETPARENT:
        // Changes only where notifications go (Learn RBX_SETPARENT).
        result = model.notify_parent ? model.notify_parent : win->parent;
        model.notify_parent = static_cast<windowing::HWND>(wParam);
        break;
    case RBX_GETBANDCOUNT: result = static_cast<u64>(count); break;
    case RBX_IDTOINDEX: {
        result = static_cast<u64>(static_cast<i64>(-1));
        for (i32 i = 0; i < count; ++i)
            if (model.bands[static_cast<usize>(i)].id == static_cast<u32>(wParam)) { result = static_cast<u64>(i); break; }
        if (!x64) result &= 0xFFFFFFFFu;
        break;
    }
    case RBX_GETROWCOUNT: case RBX_GETBARHEIGHT: case RBX_GETROWHEIGHT: case RBX_GETRECT: case RBX_HITTEST:
    case RBX_GETBANDBORDERS: case RBX_SIZETORECT: {
        const RebarModel copy = model;
        lock.unlock();
        i32 height = 0;
        const auto rects = rebar_layout(hwnd, copy, height);
        const bool vert = (win->style & CCS_VERT) != 0;
        const i32 i = static_cast<i32>(wParam);
        if (msg == RBX_GETBARHEIGHT) {
            result = static_cast<u64>(height);
        } else if (msg == RBX_GETROWCOUNT) {
            i32 rows = 0;
            for (const auto& r : rects) if (r.visible) rows = std::max(rows, r.row + 1);
            result = static_cast<u64>(rows);
        } else if (msg == RBX_GETROWHEIGHT) {
            if (i >= 0 && i < static_cast<i32>(rects.size()) && rects[static_cast<usize>(i)].visible) {
                const auto& r = rects[static_cast<usize>(i)].band;
                result = static_cast<u64>(vert ? r.right - r.left : r.bottom - r.top);
            }
        } else if (msg == RBX_GETRECT) {
            if (i >= 0 && i < static_cast<i32>(rects.size()) && lParam) {
                write_rect(m, lParam, rects[static_cast<usize>(i)].band);
                result = 1;
            }
        } else if (msg == RBX_GETBANDBORDERS) {
            // RBS_BANDBORDERS: every side; otherwise only the left (the
            // header before the child).
            if (i >= 0 && i < static_cast<i32>(rects.size()) && lParam) {
                const auto& r = rects[static_cast<usize>(i)];
                RebarRect out{r.child.left - r.band.left, 0, 0, 0};
                if (vert) out = {r.child.top - r.band.top, 0, 0, 0};
                if (win->style & RBS_BANDBORDERS) {
                    out = vert ? RebarRect{r.child.top - r.band.top, r.child.left - r.band.left,
                                           r.band.bottom - r.child.bottom, r.band.right - r.child.right}
                               : RebarRect{r.child.left - r.band.left, r.child.top - r.band.top,
                                           r.band.right - r.child.right, r.band.bottom - r.child.bottom};
                }
                write_rect(m, lParam, out);
            }
        } else if (msg == RBX_SIZETORECT) {
            if (!lParam) return done(0);
            const i32 l = static_cast<i32>(m.read_u32(lParam).value_or(0)), t = static_cast<i32>(m.read_u32(lParam + 4).value_or(0));
            const i32 r = static_cast<i32>(m.read_u32(lParam + 8).value_or(0)), b = static_cast<i32>(m.read_u32(lParam + 12).value_or(0));
            const i32 cur_w = win->client_rect.right - win->client_rect.left;
            const i32 cur_h = win->client_rect.bottom - win->client_rect.top;
            // RBBS_VARIABLEHEIGHT bands share the height evenly.
            bool changed = false;
            {
                std::lock_guard relock(m_control_state_mutex);
                auto& live = m_rebars[hwnd];
                i32 rows = 0, var = 0;
                for (const auto& rr : rects) if (rr.visible) rows = std::max(rows, rr.row + 1);
                for (usize k = 0; k < live.bands.size(); ++k)
                    if (rects[k].visible && (live.bands[k].style & RBBS_VARIABLEHEIGHT)) ++var;
                const i32 target = vert ? r - l : b - t;
                if (var > 0 && rows > 0 && target > height) {
                    const i32 extra = (target - height) / std::max(1, rows);
                    for (usize k = 0; k < live.bands.size(); ++k) {
                        auto& bd = live.bands[k];
                        if (!rects[k].visible || !(bd.style & RBBS_VARIABLEHEIGHT)) continue;
                        u32 cy = bd.cy_child + static_cast<u32>(extra);
                        if (bd.cy_integral > 1) cy -= (cy - bd.cy_min) % bd.cy_integral;
                        if (bd.cy_max) cy = std::min(cy, bd.cy_max);
                        if (cy != bd.cy_child) { bd.cy_child = cy; changed = true; }
                    }
                }
            }
            changed = changed || (r - l) != cur_w || (b - t) != cur_h;
            if (auto* w = window_data(hwnd)) w->client_rect = {0, 0, r - l, w->client_rect.bottom};
            rebar_apply_layout(&m, hwnd, true);
            return done(changed ? 1u : 0u);
        } else {  // RBX_HITTEST: RBHITTESTINFO {POINT pt; UINT flags; int iBand;}
            if (!lParam) return done(static_cast<u64>(static_cast<i64>(-1)) & (x64 ? ~0ull : 0xFFFFFFFFull));
            const i32 px = static_cast<i32>(m.read_u32(lParam).value_or(0));
            const i32 py = static_cast<i32>(m.read_u32(lParam + 4).value_or(0));
            i32 band = -1;
            u32 flags = RBHT_NOWHERE;
            for (usize k = 0; k < rects.size(); ++k) {
                const auto& rr = rects[k];
                if (!rr.visible || !inside(rr.band, px, py)) continue;
                band = static_cast<i32>(k);
                if (inside(rr.gripper, px, py)) flags = RBHT_GRABBER;
                else if (rr.has_chevron && inside(rr.chevron, px, py)) flags = RBHT_CHEVRON;
                else if (inside(rr.caption, px, py)) flags = RBHT_CAPTION;
                else flags = RBHT_CLIENT;
                break;
            }
            (void)m.write_u32(lParam + 8, flags);
            (void)m.write_u32(lParam + 12, static_cast<u32>(band));
            result = static_cast<u64>(static_cast<i64>(band));
            if (!x64) result &= 0xFFFFFFFFu;
        }
        return done(result);
    }
    case RBX_SHOWBAND: {
        const i32 i = static_cast<i32>(wParam);
        if (i < 0 || i >= count) break;
        auto& b = model.bands[static_cast<usize>(i)];
        if (lParam) b.style &= ~RBBS_HIDDEN; else b.style |= RBBS_HIDDEN;
        const windowing::HWND child = b.child;
        lock.unlock();
        if (child) m_bridge.set_visible(child, lParam != 0);
        rebar_apply_layout(&m, hwnd, true);
        return done(1);
    }
    case RBX_MOVEBAND: {
        const i32 from = static_cast<i32>(wParam), to = static_cast<i32>(lParam);
        if (from < 0 || from >= count || to < 0 || to >= count) break;
        auto b = model.bands[static_cast<usize>(from)];
        model.bands.erase(model.bands.begin() + from);
        model.bands.insert(model.bands.begin() + to, b);
        relayout = true;
        result = 1;
        break;
    }
    case RBX_SETBANDWIDTH: {
        const i32 i = static_cast<i32>(wParam);
        if (i < 0 || i >= count) break;
        model.bands[static_cast<usize>(i)].cx = static_cast<u32>(lParam);
        relayout = true;
        result = 1;
        break;
    }
    case RBX_MINIMIZEBAND: case RBX_MAXIMIZEBAND: {
        // MINIMIZE: the band's minimum; MAXIMIZE: cxIdeal when lParam is
        // nonzero, else as large as the row allows.
        const i32 i = static_cast<i32>(wParam);
        if (i < 0 || i >= count) break;
        auto& b = model.bands[static_cast<usize>(i)];
        if (msg == RBX_MINIMIZEBAND) b.cx = b.cx_min;
        else b.cx = lParam ? std::max(b.cx_ideal, b.cx_min) : 0xFFFFu;
        relayout = true;
        break;
    }
    case RBX_SETBKCOLOR: result = model.bk_color; model.bk_color = static_cast<u32>(lParam); repaint = true; break;
    case RBX_GETBKCOLOR: result = model.bk_color; break;
    case RBX_SETTEXTCOLOR: result = model.text_color; model.text_color = static_cast<u32>(lParam); repaint = true; break;
    case RBX_GETTEXTCOLOR: result = model.text_color; break;
    case RBX_SETTOOLTIPS: model.tooltips = wParam; break;
    case RBX_GETTOOLTIPS: result = model.tooltips; break;
    case RBX_SETPALETTE: result = model.palette; model.palette = lParam; break;
    case RBX_GETPALETTE: result = model.palette; break;
    case RBX_SETEXTENDEDSTYLE:
        result = model.ex_style;
        model.ex_style = (model.ex_style & ~static_cast<u32>(wParam)) | (static_cast<u32>(lParam) & static_cast<u32>(wParam));
        break;
    case RBX_GETEXTENDEDSTYLE: result = model.ex_style; break;
    case RBX_GETBANDMARGINS:
        // MARGINS {cxLeftWidth, cxRightWidth, cyTopHeight, cyBottomHeight}:
        // this layout puts no margin around a band's child.
        if (lParam) for (u32 k = 0; k < 16; k += 4) (void)m.write_u32(lParam + k, 0);
        break;
    case CCM_SETCOLORSCHEME:
        // COLORSCHEME {DWORD dwSize; COLORREF clrBtnHighlight, clrBtnShadow}.
        if (lParam && m.read_u32(lParam).value_or(0) >= 12) {
            model.scheme_highlight = m.read_u32(lParam + 4).value_or(CLR_DEFAULT);
            model.scheme_shadow = m.read_u32(lParam + 8).value_or(CLR_DEFAULT);
            repaint = true;
        }
        break;
    case CCM_GETCOLORSCHEME:
        if (lParam && m.read_u32(lParam).value_or(0) >= 12) {
            (void)m.write_u32(lParam + 4, model.scheme_highlight);
            (void)m.write_u32(lParam + 8, model.scheme_shadow);
            result = 1;
        }
        break;
    case CCM_GETDROPTARGET: {
        static std::once_flag once;
        std::call_once(once, [] {
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED comctl32!ReBarWindow32: RBX_GETDROPTARGET (IDropTarget)\n");
        });
        if (lParam) (void)m.write_ptr(lParam, 0);
        break;
    }
    case CCM_SETUNICODEFORMAT: result = model.unicode ? 1 : 0; model.unicode = wParam != 0; break;
    case CCM_GETUNICODEFORMAT: result = model.unicode ? 1 : 0; break;
    case CCM_SETVERSION: case CCM_GETVERSION: result = 6; break;  // header_probe: comctl32 v6 answers 6
    case CCM_SETWINDOWTHEME: result = 0; break;  // the bands keep the host look (presentation policy)
    case CCM_SETBKCOLOR: result = model.bk_color; model.bk_color = static_cast<u32>(lParam); repaint = true; break;
    case WM_GETFONT_: result = model.font; break;
    case WM_SETREDRAW_: model.redraw = wParam != 0; repaint = model.redraw; break;
    default:
        return false;
    }
    if (msg == RBX_INSERTBANDA || msg == RBX_INSERTBANDW || msg == RBX_SETBANDINFOA || msg == RBX_SETBANDINFOW) {
        lock.unlock();
        return done(0);  // the band info was rejected
    }
    lock.unlock();
    if (relayout) rebar_apply_layout(&m, hwnd, true);
    else if (repaint) rebar_invalidate(hwnd);
    if (win->style & RBS_REGISTERDROP) {
        static std::once_flag once;
        std::call_once(once, [] {
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED comctl32!ReBarWindow32: RBS_REGISTERDROP (RBN_GETOBJECT drop target)\n");
        });
    }
    return done(result);
}

} // namespace vitreo::winapi::user32
