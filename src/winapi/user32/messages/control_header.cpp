// SPDX-License-Identifier: LGPL-2.1-only

/// @file control_header.cpp
/// @brief The SysHeader32 class procedure (a standalone header control).
///
/// user32 owns the control's state (control_header.hpp). Like comctl32's
/// header, the class procedure paints the items in GDI into BeginPaint's DC
/// (or the DC of WM_PRINTCLIENT / WM_PAINT(hdc)), with NM_CUSTOMDRAW and
/// HDF_OWNERDRAW's WM_DRAWITEM around each item, so a subclass or the parent
/// can take any part of it over; the default item look is the macOS table
/// header's (flat, light separators, sort chevrons) per the native
/// presentation policy. Mouse input reaches the HWND as WM_* messages, so a
/// subclass sees it first; the default processing runs the press / divider
/// track / drag loops with SetCapture and sends the HDN_* notifications in
/// the order tools/oracle_probe/header_probe measured.
///
/// A list view's own header (LVM_GETHEADER) is a view of the list view's
/// columns and stays in control_listview.cpp.

#include "winapi/user32/user32_internal.hpp"
#include "winapi/user32/messages/control_header.hpp"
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

namespace hdr {

i32 layout_height(i32 tm_height, u32 style) {
    if (style & HDS_HIDDEN) return 0;
    i32 h = std::max(kThemedMinHeight, tm_height + 4);
    if (style & HDS_FILTERBAR) h += tm_height + 5;
    return h;
}

i32 position_of(const HeaderModel& model, i32 index) {
    for (usize p = 0; p < model.order.size(); ++p)
        if (model.order[p] == index) return static_cast<i32>(p);
    return -1;
}

i32 order_to_index(const HeaderModel& model, i32 pos) {
    if (pos < 0 || pos >= model.count()) return pos;
    return model.order[static_cast<usize>(pos)];
}

i32 insert_item(HeaderModel& model, i32 index, HeaderItem item, std::optional<i32> order) {
    index = std::clamp(index, 0, model.count());
    for (auto& o : model.order)
        if (o >= index) ++o;
    model.items.insert(model.items.begin() + index, std::move(item));
    const i32 n = static_cast<i32>(model.order.size());
    const i32 pos = order ? std::clamp(*order, 0, n) : std::min(index, n);
    model.order.insert(model.order.begin() + pos, index);
    if (model.focused >= model.count()) model.focused = 0;
    return index;
}

bool delete_item(HeaderModel& model, i32 index) {
    if (index < 0 || index >= model.count()) return false;
    model.items.erase(model.items.begin() + index);
    model.order.erase(std::remove(model.order.begin(), model.order.end(), index), model.order.end());
    for (auto& o : model.order)
        if (o > index) --o;
    if (model.focused >= model.count()) model.focused = model.count() > 0 ? model.count() - 1 : 0;
    return true;
}

bool move_to(HeaderModel& model, i32 index, i32 pos) {
    const i32 from = position_of(model, index);
    if (from < 0 || pos < 0 || pos >= model.count()) return false;
    model.order.erase(model.order.begin() + from);
    model.order.insert(model.order.begin() + pos, index);
    return true;
}

bool set_order_array(HeaderModel& model, const std::vector<i32>& order) {
    if (static_cast<i32>(order.size()) != model.count()) return false;
    for (usize p = 0; p < order.size(); ++p) (void)move_to(model, order[p], static_cast<i32>(p));
    return true;
}

windowing::Rect item_rect(const HeaderModel& model, i32 index, i32 client_height, i32 override_index,
                          i32 override_width) {
    i32 x = 0;
    for (const i32 i : model.order) {
        const i32 w = i == override_index ? override_width : model.items[static_cast<usize>(i)].cxy;
        if (i == index) return {x, 0, x + w, client_height};
        x += w;
    }
    return {};
}

HitTest hit_test(const HeaderModel& model, i32 x, i32 y, i32 cw, i32 ch) {
    HitTest r;
    if (y < 0) r.flags |= HHT_ABOVE;
    else if (y >= ch) r.flags |= HHT_BELOW;
    if (x < 0) r.flags |= HHT_TOLEFT;
    else if (x >= cw) r.flags |= HHT_TORIGHT;
    if (r.flags != 0) return r;
    i32 left = 0;
    i32 prev = -1;  // the item left of the current edge
    for (const i32 i : model.order) {
        const i32 w = model.items[static_cast<usize>(i)].cxy;
        const i32 right = left + w;
        if (w == 0) {
            // A zero-width item owns the zone right of its edge.
            prev = i;
            continue;
        }
        if (prev >= 0 && x >= left && x < left + kDividerRight + 1) {
            // The zone right of the previous item's edge. Behind a zero-width
            // item it opens that item (header_probe 0-width scan: 100 is its
            // divider, 101..107 HHT_ONDIVOPEN).
            const i32 prev_width = model.items[static_cast<usize>(prev)].cxy;
            r.item = prev;
            r.flags = prev_width == 0 && x > left ? HHT_ONDIVOPEN : HHT_ONDIVIDER;
            return r;
        }
        if (x >= left && x < right) {
            r.item = i;
            r.flags = x >= right - kDividerLeft ? HHT_ONDIVIDER : HHT_ONHEADER;
            return r;
        }
        prev = i;
        left = right;
    }
    if (prev >= 0 && x >= left && x <= left + kDividerRight) {
        r.item = prev;
        r.flags = model.items[static_cast<usize>(prev)].cxy == 0 && x > left ? HHT_ONDIVOPEN : HHT_ONDIVIDER;
        return r;
    }
    r.flags = HHT_NOWHERE;
    return r;
}

i32 divider_from_x(const HeaderModel& model, i32 x) {
    i32 best = 0, best_distance = std::abs(x), edge = 0;
    for (usize p = 0; p < model.order.size(); ++p) {
        edge += model.items[static_cast<usize>(model.order[p])].cxy;
        const i32 d = std::abs(x - edge);
        if (d < best_distance) {
            best_distance = d;
            best = static_cast<i32>(p) + 1;
        }
    }
    return best;
}

i32 drop_position(const HeaderModel& model, i32 x) {
    i32 left = 0;
    for (usize p = 0; p < model.order.size(); ++p) {
        const i32 right = left + model.items[static_cast<usize>(model.order[p])].cxy;
        if (x < right) return static_cast<i32>(p);
        left = right;
    }
    return std::max(0, model.count() - 1);
}

} // namespace hdr

using namespace hdr;

namespace {

constexpr u32 WM_CREATE_ = 0x0001, WM_SIZE_ = 0x0005, WM_SETFOCUS_ = 0x0007, WM_KILLFOCUS_ = 0x0008,
              WM_SETREDRAW_ = 0x000B, WM_PAINT_ = 0x000F, WM_ERASEBKGND_ = 0x0014, WM_SETCURSOR_ = 0x0020,
              WM_DRAWITEM_ = 0x002B, WM_SETFONT_ = 0x0030, WM_GETFONT_ = 0x0031, WM_NOTIFY_ = 0x004E,
              WM_NOTIFYFORMAT_ = 0x0055, WM_CONTEXTMENU_ = 0x007B, WM_NCDESTROY_ = 0x0082,
              WM_KEYDOWN_ = 0x0100, WM_MOUSEMOVE_ = 0x0200, WM_LBUTTONDOWN_ = 0x0201,
              WM_LBUTTONUP_ = 0x0202, WM_LBUTTONDBLCLK_ = 0x0203, WM_RBUTTONUP_ = 0x0205,
              WM_RBUTTONDBLCLK_ = 0x0206, WM_CAPTURECHANGED_ = 0x0215, WM_MOUSELEAVE_ = 0x02A3,
              WM_PRINTCLIENT_ = 0x0318;
constexpr u32 NF_QUERY = 3, NF_REQUERY = 4, NFR_ANSI = 1, NFR_UNICODE = 2;
constexpr u32 CDDS_PREPAINT = 0x1, CDDS_POSTPAINT = 0x2, CDDS_ITEM = 0x10000;
constexpr u32 CDRF_SKIPDEFAULT = 0x4, CDRF_NOTIFYPOSTPAINT = 0x10, CDRF_NOTIFYITEMDRAW = 0x20;
/// uItemState of every item (header_probe painting: state=0200); a pressed
/// item adds CDIS_SELECTED, the hot one CDIS_HOT (Learn NMCUSTOMDRAW).
constexpr u32 CDIS_SELECTED = 0x1, CDIS_HOT = 0x40, CDIS_SHOWKEYBOARDCUES = 0x200;
constexpr u32 ODT_HEADER = 100, ODA_DRAWENTIRE = 1, ODS_SELECTED = 1;
constexpr u32 VK_ESCAPE = 0x1B;
constexpr i32 SYSTEM_FONT_ID = 13;
constexpr i32 SM_CXDRAG = 4;  ///< header_probe "cxdrag=4"
constexpr u32 IDC_SIZEWE = 32644;
constexpr u32 DT_LEFT = 0, DT_CENTER = 1, DT_RIGHT = 2, DT_VCENTER = 4, DT_SINGLELINE = 0x20,
              DT_NOPREFIX = 0x800, DT_END_ELLIPSIS = 0x8000;
constexpr u32 TRANSPARENT_BK = 1;
// The macOS table header's palette (light appearance).
constexpr u32 kSeparator = 0x00DCDCDCu, kBottomLine = 0x00D4D4D4u, kPressed = 0x00E6E6E6u,
              kHot = 0x00F3F3F3u, kChevron = 0x007F7F7Fu;

void unimplemented(const char* what) {
    static std::mutex mutex;
    static std::vector<std::string> seen;
    std::lock_guard lock(mutex);
    if (std::find(seen.begin(), seen.end(), what) != seen.end()) return;
    seen.emplace_back(what);
    std::fprintf(stderr, "[vitreo] UNIMPLEMENTED comctl32!%s\n", what);
}

/// HDITEM field offsets (W and A share them).
struct ItemLayout {
    u32 mask = 0, cxy = 4, text = 8, hbm, cch, fmt, lparam, image, order, type, filter, state, size;
    explicit ItemLayout(bool x64)
        : hbm(x64 ? 16 : 12), cch(x64 ? 24 : 16), fmt(x64 ? 28 : 20), lparam(x64 ? 32 : 24),
          image(x64 ? 40 : 28), order(x64 ? 44 : 32), type(x64 ? 48 : 36), filter(x64 ? 56 : 40),
          state(x64 ? 64 : 44), size(x64 ? 72 : 48) {}
};

/// Per-thread guest scratch for NMHEADER / NMCUSTOMDRAW / DRAWITEMSTRUCT.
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
        t_scratch.base = m.memory().map_first_fit(0x10500000, kScratchSize, MemoryProtection::ReadWrite);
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

GuestAddr read_ptr(Marshaler& m, GuestAddr at) {
    return m.cpu_is_64bit() ? static_cast<GuestAddr>(m.read_u64(at).value_or(0))
                            : static_cast<GuestAddr>(m.read_u32(at).value_or(0));
}
void write_ptr(Marshaler& m, GuestAddr at, u64 v) {
    if (m.cpu_is_64bit()) (void)m.write_u64(at, v);
    else (void)m.write_u32(at, static_cast<u32>(v));
}
bool is_text_callback(Marshaler& m, GuestAddr p) {
    return m.cpu_is_64bit() ? p == ~GuestAddr{0} : p == 0xFFFFFFFFu;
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

/// Copy @p text into a guest buffer of @p cch characters: at most cch - 1
/// and a terminator; nothing for cch <= 0 or a NULL buffer (header_probe
/// getitem TEXT cch=3 "Na", cch=1 "", cch=0 / -1 / NULL untouched).
void write_text(Marshaler& m, GuestAddr buf, i32 cch, const std::u16string& text, bool ansi) {
    if (buf == 0 || cch <= 0) return;
    if (ansi) {
        std::string bytes = ansi_text::to_ansi(to_wide(text));
        if (bytes.size() > static_cast<usize>(cch - 1)) bytes.resize(static_cast<usize>(cch - 1));
        for (usize i = 0; i < bytes.size(); ++i) (void)m.write_u8(buf + i, static_cast<u8>(bytes[i]));
        (void)m.write_u8(buf + bytes.size(), 0);
        return;
    }
    const usize n = std::min(text.size(), static_cast<usize>(cch - 1));
    for (usize i = 0; i < n; ++i) (void)m.write_u16(buf + i * 2, static_cast<u16>(text[i]));
    (void)m.write_u16(buf + n * 2, 0);
}

windowing::Point lparam_point(u64 lParam) {
    return {static_cast<i16>(lParam & 0xFFFF), static_cast<i16>((lParam >> 16) & 0xFFFF)};
}

} // namespace

// =============================================================================
// State
// =============================================================================

bool MessageSendManager::is_header_control(windowing::HWND hwnd) {
    auto* win = window_data(hwnd);
    if (!win) return false;
    auto name = win->control_class_name();
    for (auto& c : name) c = static_cast<wchar_t>(std::towlower(c));
    return name == L"sysheader32";
}

HeaderModel& MessageSendManager::header_model(windowing::HWND hwnd) {
    return m_headers[hwnd];
}

i32 MessageSendManager::header_font_height(windowing::HWND hwnd, u64 font) {
    if (!m_gdi_manager) return 0;
    const u32 dc = m_gdi_manager->create_compatible_dc(0);
    if (!dc) return 0;
    const u32 f = font ? static_cast<u32>(font) : m_gdi_manager->get_stock_object(SYSTEM_FONT_ID);
    const u32 old = f ? m_gdi_manager->select_object(dc, f) : 0;
    u8 tm[60] = {};
    i32 height = 0;
    if (m_gdi_manager->text_metrics_bytes(dc, true, tm)) std::memcpy(&height, tm, 4);
    if (old) (void)m_gdi_manager->select_object(dc, old);
    (void)m_gdi_manager->delete_dc(dc);
    (void)hwnd;
    return height;
}

void MessageSendManager::header_invalidate(windowing::HWND hwnd) {
    bool redraw = true;
    {
        std::lock_guard lock(m_control_state_mutex);
        if (auto it = m_headers.find(hwnd); it != m_headers.end()) redraw = it->second.redraw;
    }
    if (redraw && m_paint_mgr) (void)m_paint_mgr->invalidate_rect(static_cast<u64>(hwnd), nullptr, true);
}

// =============================================================================
// Notifications
// =============================================================================

u64 MessageSendManager::header_notify(Marshaler& m, windowing::HWND hwnd, i32 code, i32 item, i32 button,
                                      GuestAddr pitem) {
    auto* win = window_data(hwnd);
    if (!win) return 0;
    ScratchFrame frame;
    const bool x64 = m.cpu_is_64bit();
    const GuestAddr nm = scratch_alloc(m, 48);
    if (nm == 0) return 0;
    write_ptr(m, nm, hwnd);
    write_ptr(m, nm + (x64 ? 8 : 4), win->ctrl_id);
    (void)m.write_u32(nm + (x64 ? 16 : 8), static_cast<u32>(code));
    const u32 base = x64 ? 24 : 12;
    (void)m.write_u32(nm + base, static_cast<u32>(item));
    (void)m.write_u32(nm + base + 4, static_cast<u32>(button));
    write_ptr(m, nm + base + 8, pitem);
    return send_message(control_notify_target(hwnd), WM_NOTIFY_, win->ctrl_id, nm);
}

u64 MessageSendManager::header_item_notify(Marshaler& m, windowing::HWND hwnd, i32 wide_code, i32 item,
                                           i32 button, u32 mask, i32 width, i32 order) {
    // NMHEADER.pitem carries only the fields the event is about
    // (header_probe: pitem.mask=1 cxy=..., HDN_ENDDRAG mask=80 order=...).
    bool unicode = true;
    {
        std::lock_guard lock(m_control_state_mutex);
        unicode = header_model(hwnd).unicode;
    }
    ScratchFrame frame;
    const ItemLayout L(m.cpu_is_64bit());
    const GuestAddr it = scratch_alloc(m, L.size);
    if (it == 0) return 0;
    (void)m.write_u32(it + L.mask, mask);
    (void)m.write_u32(it + L.cxy, static_cast<u32>(width));
    (void)m.write_u32(it + L.order, static_cast<u32>(order));
    const i32 code = unicode || wide_code == HDN_BEGINDRAG || wide_code == HDN_ENDDRAG ? wide_code
                                                                                         : hdn_ansi(wide_code);
    return header_notify(m, hwnd, code, item, button, it);
}

bool MessageSendManager::header_change_width(Marshaler& m, windowing::HWND hwnd, i32 item, i32 width) {
    // The end of a track: HDN_ITEMCHANGING (a veto keeps the old width),
    // the change, HDN_ITEMCHANGED (header_probe "divider track").
    if (header_item_notify(m, hwnd, HDN_ITEMCHANGINGW, item, 0, HDI_WIDTH, width, 0) != 0) return false;
    {
        std::lock_guard lock(m_control_state_mutex);
        auto& model = header_model(hwnd);
        if (item < 0 || item >= model.count()) return false;
        model.items[static_cast<usize>(item)].cxy = std::max(0, width);
    }
    header_invalidate(hwnd);
    (void)header_item_notify(m, hwnd, HDN_ITEMCHANGEDW, item, 0, HDI_WIDTH, width, 0);
    return true;
}

void MessageSendManager::header_release(Marshaler& m, windowing::HWND hwnd) {
    {
        std::lock_guard lock(m_control_state_mutex);
        auto& model = header_model(hwnd);
        model.mode = HeaderModel::Mode::None;
        model.active = -1;
    }
    if (m_hwnd_mgr.get_capture() == hwnd && m_capture_hook) m_capture_hook(windowing::NULL_HWND);
    (void)header_notify(m, hwnd, NM_RELEASEDCAPTURE, 0, 0, 0);
    header_invalidate(hwnd);
}

// =============================================================================
// Painting
// =============================================================================

u64 MessageSendManager::header_custom_draw(Marshaler& m, windowing::HWND hwnd, u32 stage, u64 hdc,
                                           const windowing::Rect& rc, u64 spec, u32 state, u64 lparam) {
    auto* win = window_data(hwnd);
    if (!win) return 0;
    ScratchFrame frame;
    const bool x64 = m.cpu_is_64bit();
    const GuestAddr nm = scratch_alloc(m, 80);
    if (nm == 0) return 0;
    write_ptr(m, nm, hwnd);
    write_ptr(m, nm + (x64 ? 8 : 4), win->ctrl_id);
    (void)m.write_u32(nm + (x64 ? 16 : 8), static_cast<u32>(NM_CUSTOMDRAW));
    const u32 b = x64 ? 24 : 12;
    (void)m.write_u32(nm + b, stage);
    write_ptr(m, nm + b + (x64 ? 8 : 4), hdc);
    const u32 r = b + (x64 ? 16 : 8);
    (void)m.write_u32(nm + r, static_cast<u32>(rc.left));
    (void)m.write_u32(nm + r + 4, static_cast<u32>(rc.top));
    (void)m.write_u32(nm + r + 8, static_cast<u32>(rc.right));
    (void)m.write_u32(nm + r + 12, static_cast<u32>(rc.bottom));
    write_ptr(m, nm + r + 16, spec);
    (void)m.write_u32(nm + r + (x64 ? 24 : 20), state);
    write_ptr(m, nm + r + (x64 ? 32 : 24), lparam);
    return send_message(control_notify_target(hwnd), WM_NOTIFY_, win->ctrl_id, nm);
}

void MessageSendManager::header_paint(Marshaler& m, windowing::HWND hwnd, u64 hdc, const windowing::Rect& paint) {
    auto* win = window_data(hwnd);
    if (!win || !m_gdi_manager || hdc == 0) return;
    const windowing::HWND parent = win->parent;
    const u32 id = win->ctrl_id;
    const u32 style = win->style;
    const i32 cw = win->client_rect.right - win->client_rect.left;
    const i32 ch = win->client_rect.bottom - win->client_rect.top;
    struct Draw {
        i32 index;
        windowing::Rect rc;
        HeaderItem item;
        u32 state;
    };
    std::vector<Draw> draws;
    u64 font = 0, image_list = 0;
    i32 margin = kDefaultBitmapMargin;
    {
        std::lock_guard lock(m_control_state_mutex);
        auto& model = header_model(hwnd);
        font = model.font;
        image_list = model.image_lists[HDSIL_NORMAL];
        margin = model.bitmap_margin;
        const bool tracking = model.mode == HeaderModel::Mode::Track;
        for (const i32 i : model.order) {
            const auto rc = item_rect(model, i, ch, tracking ? model.active : -1, model.track_width);
            u32 state = CDIS_SHOWKEYBOARDCUES;
            if (model.mode == HeaderModel::Mode::Press && model.active == i) state |= CDIS_SELECTED;
            if ((style & HDS_HOTTRACK) && model.hot == i) state |= CDIS_HOT;
            draws.push_back({i, rc, model.items[static_cast<usize>(i)], state});
        }
    }
    auto& gdi = *m_gdi_manager;
    const u32 dc = static_cast<u32>(hdc);
    const u32 f = font ? static_cast<u32>(font) : gdi.get_stock_object(SYSTEM_FONT_ID);
    const u32 old_font = f ? gdi.select_object(dc, f) : 0;
    const u32 old_color = gdi.set_text_color(dc, sys_colors::get(18 /*COLOR_BTNTEXT*/));
    const i32 old_mode = gdi.set_bk_mode(dc, static_cast<i32>(TRANSPARENT_BK));

    const u64 pre = header_custom_draw(m, hwnd, CDDS_PREPAINT, hdc, paint, 0, 0, 0);
    if (!window_data(hwnd)) return;
    if (!(pre & CDRF_SKIPDEFAULT)) {
        // Background and the bottom rule.
        (void)gdi.fill_rect_gdi(dc, 0, 0, cw, ch, sys_colors::get(5 /*COLOR_WINDOW*/));
        if (ch > 0) (void)gdi.fill_rect_gdi(dc, 0, ch - 1, cw, ch, kBottomLine);
        const bool x64 = m.cpu_is_64bit();
        const auto& layout = x64 ? detail::draw_item_layout64 : detail::draw_item_layout32;
        for (const auto& d : draws) {
            if (d.rc.right <= d.rc.left || d.rc.right <= 0 || d.rc.left >= cw) continue;
            if (d.item.fmt & HDF_OWNERDRAW) {
                // WM_DRAWITEM replaces the item's custom draw (header_probe
                // "owner draw item 1"); itemState ODS_SELECTED while pressed.
                ScratchFrame frame;
                const GuestAddr dis = scratch_alloc(m, layout.size);
                if (dis == 0) break;
                (void)m.write_u32(dis + layout.CtlType, ODT_HEADER);
                (void)m.write_u32(dis + layout.CtlID, id);
                (void)m.write_u32(dis + layout.itemID, static_cast<u32>(d.index));
                (void)m.write_u32(dis + layout.itemAction, ODA_DRAWENTIRE);
                (void)m.write_u32(dis + layout.itemState, (d.state & CDIS_SELECTED) ? ODS_SELECTED : 0u);
                (void)m.write_u32(dis + layout.rcItem_left, static_cast<u32>(d.rc.left));
                (void)m.write_u32(dis + layout.rcItem_top, static_cast<u32>(d.rc.top));
                (void)m.write_u32(dis + layout.rcItem_right, static_cast<u32>(d.rc.right));
                (void)m.write_u32(dis + layout.rcItem_bottom, static_cast<u32>(d.rc.bottom));
                write_ptr(m, dis + layout.hwndItem, hwnd);
                write_ptr(m, dis + layout.hDC, hdc);
                write_ptr(m, dis + layout.itemData, d.item.lparam);
                (void)send_message(parent, WM_DRAWITEM_, id, dis);
                if (!window_data(hwnd)) return;
                continue;
            }
            u64 item_ret = 0;
            if (pre & CDRF_NOTIFYITEMDRAW) {
                item_ret = header_custom_draw(m, hwnd, CDDS_ITEM | CDDS_PREPAINT, hdc, d.rc,
                                              static_cast<u64>(d.index), d.state, d.item.lparam);
                if (!window_data(hwnd)) return;
            }
            if (!(item_ret & CDRF_SKIPDEFAULT)) header_draw_item(m, hwnd, dc, d.rc, d.item, d.state, image_list, margin);
            if ((pre & CDRF_NOTIFYITEMDRAW) && (item_ret & CDRF_NOTIFYPOSTPAINT)) {
                (void)header_custom_draw(m, hwnd, CDDS_ITEM | CDDS_POSTPAINT, hdc, d.rc, static_cast<u64>(d.index),
                                         d.state, d.item.lparam);
                if (!window_data(hwnd)) return;
            }
        }
        if (pre & CDRF_NOTIFYPOSTPAINT) (void)header_custom_draw(m, hwnd, CDDS_POSTPAINT, hdc, paint, 0, 0, 0);
    }
    if (!window_data(hwnd)) return;
    (void)gdi.set_bk_mode(dc, old_mode);
    (void)gdi.set_text_color(dc, old_color);
    if (old_font) (void)gdi.select_object(dc, old_font);
    if (style & HDS_FILTERBAR) unimplemented("SysHeader32: HDS_FILTERBAR filter row drawing and editing");
}

void MessageSendManager::header_draw_item(Marshaler& m, windowing::HWND hwnd, u32 dc, const windowing::Rect& rc,
                                          const HeaderItem& item, u32 state, u64 image_list, i32 margin) {
    auto& gdi = *m_gdi_manager;
    if (state & CDIS_SELECTED) (void)gdi.fill_rect_gdi(dc, rc.left, rc.top, rc.right, rc.bottom - 1, kPressed);
    else if (state & CDIS_HOT) (void)gdi.fill_rect_gdi(dc, rc.left, rc.top, rc.right, rc.bottom - 1, kHot);
    // The separator at the item's right edge, inset like AppKit's.
    const i32 inset = std::max(0, (rc.bottom - rc.top) / 5);
    if (rc.right - 1 >= rc.left)
        (void)gdi.fill_rect_gdi(dc, rc.right - 1, rc.top + inset, rc.right, rc.bottom - inset, kSeparator);
    i32 left = rc.left + margin, right = rc.right - margin;
    // Sort chevron (HDF_SORTUP / HDF_SORTDOWN) on the right.
    if (item.fmt & (HDF_SORTUP | HDF_SORTDOWN)) {
        const i32 cx = right - 4, cy = (rc.top + rc.bottom) / 2;
        for (i32 row = 0; row < 4; ++row) {
            const i32 half = (item.fmt & HDF_SORTUP) ? row : 3 - row;
            (void)gdi.fill_rect_gdi(dc, cx - half, cy - 2 + row, cx + half + 1, cy - 1 + row, kChevron);
        }
        right -= 12;
    }
    if (item.fmt & HDF_SPLITBUTTON) unimplemented("SysHeader32: HDF_SPLITBUTTON drop-down arrow drawing");
    if (item.fmt & HDF_CHECKBOX) unimplemented("SysHeader32: HDF_CHECKBOX check box drawing");
    // HDF_IMAGE: the image list image, left of the text (right with
    // HDF_BITMAP_ON_RIGHT).
    if ((item.fmt & HDF_IMAGE) && image_list && item.image >= 0 && m_image_list_services.display_rgba) {
        std::vector<u8> rgba;
        i32 w = 0, h = 0;
        if (m_image_list_services.display_rgba(static_cast<u32>(image_list), item.image, rgba, w, h) && w > 0 &&
            h > 0 && static_cast<i32>(rgba.size()) >= w * h * 4) {
            const u32 bmp = gdi.create_bitmap_from_rgba(w, h, rgba);
            const u32 mem = gdi.create_compatible_dc(dc);
            if (bmp && mem) {
                const u32 old = gdi.select_object(mem, bmp);
                const bool on_right = (item.fmt & HDF_BITMAP_ON_RIGHT) != 0;
                const i32 x = on_right ? right - w : left;
                const i32 y = rc.top + (rc.bottom - rc.top - h) / 2;
                if (x >= rc.left && x + w <= rc.right)
                    (void)gdi.alpha_blend(dc, x, y, w, h, mem, 0, 0, w, h, 255, true);
                if (on_right) right -= w + margin;
                else left += w + margin;
                if (old) (void)gdi.select_object(mem, old);
            }
            if (mem) (void)gdi.delete_dc(mem);
            if (bmp) (void)gdi.delete_object(bmp);
        }
    }
    // HDF_BITMAP: the item's HBITMAP.
    if ((item.fmt & HDF_BITMAP) && item.hbm) {
        GdiManager::BitmapRgbaCopy copy;
        if (gdi.copy_bitmap_rgba(static_cast<u32>(item.hbm), copy) && copy.width > 0 && copy.height > 0) {
            const u32 mem = gdi.create_compatible_dc(dc);
            if (mem) {
                const u32 old = gdi.select_object(mem, static_cast<u32>(item.hbm));
                const i32 w = std::min(copy.width, std::max(0, right - left));
                const i32 h = std::min(copy.height, rc.bottom - rc.top);
                const bool on_right = (item.fmt & HDF_BITMAP_ON_RIGHT) != 0;
                const i32 x = on_right ? right - w : left;
                (void)gdi.bit_blt(dc, x, rc.top + (rc.bottom - rc.top - h) / 2, w, h, mem, 0, 0, 0x00CC0020);
                if (on_right) right -= w + margin;
                else left += w + margin;
                if (old) (void)gdi.select_object(mem, old);
                (void)gdi.delete_dc(mem);
            }
        }
    }
    if ((item.fmt & HDF_STRING) || !(item.fmt & (HDF_BITMAP | HDF_IMAGE | HDF_OWNERDRAW))) {
        std::u16string text;
        if (item.text) {
            text = *item.text;
        } else {
            unimplemented("SysHeader32: LPSTR_TEXTCALLBACK text while painting (HDN_GETDISPINFO is sent by HDM_GETITEM only)");
        }
        if (!text.empty() && right > left) {
            u32 align = DT_LEFT;
            if ((item.fmt & HDF_JUSTIFYMASK) == HDF_RIGHT) align = DT_RIGHT;
            else if ((item.fmt & HDF_JUSTIFYMASK) == HDF_CENTER) align = DT_CENTER;
            i32 l = left, t = rc.top, r = right, b = rc.bottom - 1;
            (void)gdi.draw_text_ex(dc, text, l, t, r, b,
                                   align | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS, nullptr);
        }
    }
    (void)m;
    (void)hwnd;
}

// =============================================================================
// HDITEM marshalling
// =============================================================================

bool MessageSendManager::header_read_item(Marshaler& m, GuestAddr p, bool ansi, bool insert, HeaderItem& it,
                                          u32& mask, std::optional<i32>& order) {
    const ItemLayout L(m.cpu_is_64bit());
    mask = m.read_u32(p + L.mask).value_or(0);
    order.reset();
    if (mask & HDI_WIDTH) it.cxy = std::max(0, static_cast<i32>(m.read_u32(p + L.cxy).value_or(0)));
    bool real_text = false;
    if (mask & HDI_TEXT) {
        const GuestAddr t = read_ptr(m, p + L.text);
        if (is_text_callback(m, t)) {
            it.text.reset();
            real_text = true;
        } else {
            std::u16string s;
            if (!read_text(m, t, ansi, s)) return false;
            it.text = std::move(s);
            real_text = t != 0;
        }
    }
    if (mask & HDI_FORMAT) it.fmt = m.read_u32(p + L.fmt).value_or(0);
    else if (insert && real_text) it.fmt |= HDF_STRING;
    if (mask & HDI_LPARAM) it.lparam = m.cpu_is_64bit() ? m.read_u64(p + L.lparam).value_or(0)
                                                        : m.read_u32(p + L.lparam).value_or(0);
    if (mask & HDI_BITMAP) it.hbm = read_ptr(m, p + L.hbm);
    if (mask & HDI_IMAGE) {
        it.image = static_cast<i32>(m.read_u32(p + L.image).value_or(0));
        if (!(mask & HDI_FORMAT)) it.fmt |= HDF_IMAGE;
    }
    if (mask & HDI_ORDER) order = static_cast<i32>(m.read_u32(p + L.order).value_or(0));
    if (mask & HDI_STATE) it.state = m.read_u32(p + L.state).value_or(0);
    if (mask & HDI_FILTER) {
        it.filter_type = m.read_u32(p + L.type).value_or(HDFT_HASNOVALUE);
        const GuestAddr f = read_ptr(m, p + L.filter);
        switch (it.filter_type & ~HDFT_HASNOVALUE) {
        case HDFT_ISSTRING: {
            // HD_TEXTFILTER {LPTSTR pszText; INT cchTextMax}
            std::u16string s;
            if (f && !read_text(m, read_ptr(m, f), ansi, s)) return false;
            it.filter_text = std::move(s);
            break;
        }
        case HDFT_ISNUMBER:
            it.filter_number = f ? static_cast<i32>(m.read_u32(f).value_or(0)) : 0;
            break;
        case HDFT_ISDATE:
            it.filter_date.assign(16, 0);
            for (u32 k = 0; f && k < 16; ++k) it.filter_date[k] = m.read_u8(f + k).value_or(0);
            break;
        default:
            return false;
        }
    }
    return true;
}

// =============================================================================
// Class procedure
// =============================================================================

bool MessageSendManager::dispatch_header_control(Marshaler& m, windowing::HWND hwnd, u32 msg, u64 wParam,
                                                 u64 lParam, bool ansi) {
    const bool hdm = msg >= HDM_FIRST && msg <= HDM_FIRST + 0xFF;
    switch (msg) {
    case WM_CREATE_: case WM_SIZE_: case WM_SETFOCUS_: case WM_KILLFOCUS_: case WM_SETREDRAW_: case WM_PAINT_:
    case WM_ERASEBKGND_: case WM_SETCURSOR_: case WM_SETFONT_: case WM_GETFONT_: case WM_NOTIFYFORMAT_:
    case WM_CONTEXTMENU_: case WM_NCDESTROY_: case WM_KEYDOWN_: case WM_MOUSEMOVE_: case WM_LBUTTONDOWN_:
    case WM_LBUTTONUP_: case WM_LBUTTONDBLCLK_: case WM_RBUTTONUP_: case WM_RBUTTONDBLCLK_:
    case WM_CAPTURECHANGED_: case WM_MOUSELEAVE_: case WM_PRINTCLIENT_: case CCM_SETUNICODEFORMAT:
    case CCM_GETUNICODEFORMAT: case CCM_SETVERSION: case CCM_GETVERSION:
        break;
    default:
        if (!hdm) return false;
    }
    if (!is_header_control(hwnd)) return false;
    // A list view's own header is the list view's (control_listview.cpp).
    if (m_listview_header_owner.contains(hwnd)) return false;
    auto* win = window_data(hwnd);
    const u32 style = win->style;
    const i32 cw = win->client_rect.right - win->client_rect.left;
    const i32 ch = win->client_rect.bottom - win->client_rect.top;
    const bool x64 = m.cpu_is_64bit();
    const ItemLayout L(x64);
    const GuestAddr p = static_cast<GuestAddr>(lParam);
    const auto done = [&](u64 v) { m.set_return(v); return true; };

    // ---- Messages that call back into the guest (no state lock held) ----
    switch (msg) {
    case WM_CREATE_: {
        // The header asks its parent which notification format it wants
        // (header_probe "create header": parent msg 0055 lparam=3).
        const u64 r = send_message(control_notify_target(hwnd), WM_NOTIFYFORMAT_, hwnd, NF_QUERY);
        std::lock_guard lock(m_control_state_mutex);
        header_model(hwnd).unicode = r != NFR_ANSI;
        return false;  // the default WM_CREATE processing continues
    }
    case WM_NCDESTROY_: {
        std::lock_guard lock(m_control_state_mutex);
        m_headers.erase(hwnd);
        return false;
    }
    case WM_NOTIFYFORMAT_: {
        if (lParam == NF_REQUERY) {
            const u64 r = send_message(control_notify_target(hwnd), WM_NOTIFYFORMAT_, hwnd, NF_QUERY);
            std::lock_guard lock(m_control_state_mutex);
            header_model(hwnd).unicode = r != NFR_ANSI;
            return done(r);
        }
        std::lock_guard lock(m_control_state_mutex);
        return done(header_model(hwnd).unicode ? NFR_UNICODE : NFR_ANSI);
    }
    case WM_PAINT_: {
        if (wParam != 0) {
            header_paint(m, hwnd, wParam, {0, 0, cw, ch});
        } else if (m_paint_mgr) {
            PaintStruct ps{};
            const u64 dc = m_paint_mgr->begin_paint(static_cast<u64>(hwnd), ps);
            if (dc != 0) {
                header_paint(m, hwnd, dc, {ps.rcPaint.left, ps.rcPaint.top, ps.rcPaint.right, ps.rcPaint.bottom});
                (void)m_paint_mgr->end_paint(static_cast<u64>(hwnd), ps);
            }
        }
        return done(0);
    }
    case WM_PRINTCLIENT_:
        header_paint(m, hwnd, wParam, {0, 0, cw, ch});
        return done(0);
    case WM_ERASEBKGND_:
        // The items cover the client area; WM_PAINT fills it.
        return done(1);
    case WM_CONTEXTMENU_:
        // DefWindowProc: a child passes WM_CONTEXTMENU to its parent
        // (header_probe: the parent gets 007b with wParam = the header).
        return done(send_message(win->parent, WM_CONTEXTMENU_, wParam, lParam));
    case WM_SETCURSOR_: {
        const i32 hit = static_cast<i16>(lParam & 0xFFFF);
        if (hit == 1 /*HTCLIENT*/ && !(style & HDS_NOSIZING) && m_cursor_hook) {
            windowing::Point pt{-1, -1};
            if (m_cursor_query) {
                const auto screen = m_cursor_query();
                const auto origin = client_origin_to_desktop(m_hwnd_mgr, hwnd);
                pt = {screen.x - origin.x, screen.y - origin.y};
            }
            HitTest h;
            {
                std::lock_guard lock(m_control_state_mutex);
                h = hit_test(header_model(hwnd), pt.x, pt.y, cw, ch);
            }
            if (h.flags & (HHT_ONDIVIDER | HHT_ONDIVOPEN)) {
                m_cursor_hook(IDC_SIZEWE);
                return done(1);
            }
        }
        return false;  // DefWindowProc: the class cursor (the arrow)
    }
    case WM_LBUTTONDOWN_: {
        const auto pt = lparam_point(lParam);
        HitTest h;
        i32 width = 0;
        bool fixed = false;
        {
            std::lock_guard lock(m_control_state_mutex);
            auto& model = header_model(hwnd);
            h = hit_test(model, pt.x, pt.y, cw, ch);
            if (h.item >= 0) {
                width = model.items[static_cast<usize>(h.item)].cxy;
                fixed = (model.items[static_cast<usize>(h.item)].fmt & HDF_FIXEDWIDTH) != 0;
            }
            model.down_x = pt.x;
            model.down_y = pt.y;
            model.begin_drag_refused = false;
        }
        if ((h.flags & (HHT_ONDIVIDER | HHT_ONDIVOPEN)) && !(style & HDS_NOSIZING) && !fixed) {
            // HDN_BEGINTRACK; a nonzero return ends the track at once.
            if (header_item_notify(m, hwnd, HDN_BEGINTRACKW, h.item, 0, HDI_WIDTH, width, 0) != 0) {
                header_release(m, hwnd);
                return done(0);
            }
            {
                std::lock_guard lock(m_control_state_mutex);
                auto& model = header_model(hwnd);
                model.mode = HeaderModel::Mode::Track;
                model.active = h.item;
                model.track_width = width;
            }
            if (m_capture_hook) m_capture_hook(hwnd);
        } else if (h.flags & HHT_ONHEADER) {
            {
                std::lock_guard lock(m_control_state_mutex);
                auto& model = header_model(hwnd);
                model.mode = HeaderModel::Mode::Press;
                model.active = h.item;
            }
            if (m_capture_hook) m_capture_hook(hwnd);
            header_invalidate(hwnd);
        }
        return done(0);
    }
    case WM_MOUSEMOVE_: {
        const auto pt = lparam_point(lParam);
        HeaderModel::Mode mode;
        i32 active, item_left = 0, down_x, down_y, hot_before, hot_after;
        {
            std::lock_guard lock(m_control_state_mutex);
            auto& model = header_model(hwnd);
            mode = model.mode;
            active = model.active;
            down_x = model.down_x;
            down_y = model.down_y;
            if (active >= 0) item_left = item_rect(model, active, ch).left;
            hot_before = model.hot;
            const auto h = hit_test(model, pt.x, pt.y, cw, ch);
            model.hot = mode == HeaderModel::Mode::None && (h.flags & HHT_ONHEADER) ? h.item : -1;
            hot_after = model.hot;
        }
        if ((style & HDS_HOTTRACK) && hot_before != hot_after) header_invalidate(hwnd);
        if (mode == HeaderModel::Mode::Track) {
            const i32 width = std::max(0, pt.x - item_left);
            {
                std::lock_guard lock(m_control_state_mutex);
                header_model(hwnd).track_width = width;
            }
            (void)header_item_notify(m, hwnd, HDN_TRACKW, active, 0, HDI_WIDTH, width, 0);
            header_invalidate(hwnd);
        } else if (mode == HeaderModel::Mode::Press && (style & HDS_DRAGDROP) &&
                   (std::abs(pt.x - down_x) > SM_CXDRAG || std::abs(pt.y - down_y) > SM_CXDRAG)) {
            // HDN_BEGINDRAG for the item under the pointer; a refusal is
            // asked again on the next move (header_probe "drag with
            // BEGINDRAG veto": two HDN_BEGINDRAG, no reorder).
            HitTest h;
            {
                std::lock_guard lock(m_control_state_mutex);
                h = hit_test(header_model(hwnd), pt.x, pt.y, cw, ch);
            }
            const i32 item = h.item >= 0 ? h.item : active;
            if (header_notify(m, hwnd, HDN_BEGINDRAG, item, 1, 0) == 0) {
                std::lock_guard lock(m_control_state_mutex);
                auto& model = header_model(hwnd);
                model.mode = HeaderModel::Mode::Drag;
            }
            header_invalidate(hwnd);
        }
        if (style & HDS_HOTTRACK) unimplemented("SysHeader32: HDS_HOTTRACK WM_MOUSELEAVE tracking (hot item kept until the next move)");
        return done(0);
    }
    case WM_LBUTTONUP_: {
        const auto pt = lparam_point(lParam);
        HeaderModel::Mode mode;
        i32 active, width;
        HitTest h;
        {
            std::lock_guard lock(m_control_state_mutex);
            auto& model = header_model(hwnd);
            mode = model.mode;
            active = model.active;
            width = model.track_width;
            h = hit_test(model, pt.x, pt.y, cw, ch);
        }
        if (mode == HeaderModel::Mode::Track) {
            (void)header_item_notify(m, hwnd, HDN_ENDTRACKW, active, 0, HDI_WIDTH, width, 0);
            (void)header_change_width(m, hwnd, active, width);
            header_release(m, hwnd);
        } else if (mode == HeaderModel::Mode::Drag) {
            i32 pos = 0;
            {
                std::lock_guard lock(m_control_state_mutex);
                pos = drop_position(header_model(hwnd), pt.x);
            }
            // HDN_ENDDRAG: FALSE lets the control place the item.
            if (header_item_notify(m, hwnd, HDN_ENDDRAG, active, 0, HDI_ORDER, 0, pos) == 0) {
                std::lock_guard lock(m_control_state_mutex);
                (void)move_to(header_model(hwnd), active, pos);
            }
            header_release(m, hwnd);
        } else if (mode == HeaderModel::Mode::Press) {
            if (h.item == active && (h.flags & HHT_ONHEADER) && (style & HDS_BUTTONS))
                (void)header_notify(m, hwnd, ansi_or_wide(hwnd, HDN_ITEMCLICKW), active, 0, 0);
            header_release(m, hwnd);
        }
        return done(0);
    }
    case WM_LBUTTONDBLCLK_: {
        const auto pt = lparam_point(lParam);
        HitTest h;
        {
            std::lock_guard lock(m_control_state_mutex);
            h = hit_test(header_model(hwnd), pt.x, pt.y, cw, ch);
        }
        if (h.flags & (HHT_ONDIVIDER | HHT_ONDIVOPEN))
            (void)header_notify(m, hwnd, ansi_or_wide(hwnd, HDN_DIVIDERDBLCLICKW), h.item, 0, 0);
        else if (h.flags & HHT_ONHEADER)
            (void)header_notify(m, hwnd, ansi_or_wide(hwnd, HDN_ITEMDBLCLICKW), h.item, 0, 0);
        return done(0);
    }
    case WM_RBUTTONDBLCLK_:
        // Nothing until the button comes up (header_probe "WM_RBUTTONDBLCLK
        // at 170": DBLCLK + UP send one NM_RCLICK).
        return done(0);
    case WM_RBUTTONUP_: {
        // NM_RCLICK, then the context menu (header_probe "right click").
        if (header_notify(m, hwnd, NM_RCLICK, 0, 0, 0) == 0) {
            const auto pt = lparam_point(lParam);
            const auto origin = client_origin_to_desktop(m_hwnd_mgr, hwnd);
            const u32 sx = static_cast<u16>(pt.x + origin.x), sy = static_cast<u16>(pt.y + origin.y);
            // To the header itself, so a subclass sees it; without one the
            // class procedure's DefWindowProc hands it to the parent.
            const windowing::HWND to = wndproc_for(hwnd) != 0 ? hwnd : win->parent;
            (void)send_message(to, WM_CONTEXTMENU_, hwnd, sx | (sy << 16));
        }
        return done(0);
    }
    case WM_KEYDOWN_: {
        i32 item = 0;
        {
            std::lock_guard lock(m_control_state_mutex);
            auto& model = header_model(hwnd);
            item = model.active >= 0 ? model.active : model.focused;
        }
        // HDN_ITEMKEYDOWN; Escape does not end a track (header_probe "divider
        // track then WM_KEYDOWN VK_ESCAPE": tracking continues to the button up).
        (void)header_notify(m, hwnd, HDN_ITEMKEYDOWN, item, static_cast<i32>(wParam), 0);
        (void)VK_ESCAPE;
        return done(0);
    }
    case WM_CAPTURECHANGED_: {
        HeaderModel::Mode mode;
        {
            std::lock_guard lock(m_control_state_mutex);
            mode = header_model(hwnd).mode;
        }
        if (mode != HeaderModel::Mode::None && static_cast<windowing::HWND>(lParam) != hwnd) header_release(m, hwnd);
        return done(0);
    }
    case WM_MOUSELEAVE_: {
        bool changed = false;
        {
            std::lock_guard lock(m_control_state_mutex);
            auto& model = header_model(hwnd);
            changed = model.hot != -1;
            model.hot = -1;
        }
        if (changed) header_invalidate(hwnd);
        return done(0);
    }
    case HDM_INSERTITEMA: case HDM_INSERTITEMW: {
        if (p == 0) return done(static_cast<u64>(static_cast<i64>(-1)));
        const i32 index = static_cast<i32>(wParam);
        HeaderItem item;
        u32 mask = 0;
        std::optional<i32> order;
        if (index < 0 || !header_read_item(m, p, msg == HDM_INSERTITEMA, true, item, mask, order) || mask == 0)
            return done(static_cast<u64>(static_cast<i64>(-1)));
        i32 r;
        {
            std::lock_guard lock(m_control_state_mutex);
            r = insert_item(header_model(hwnd), index, std::move(item), order);
        }
        header_invalidate(hwnd);
        return done(static_cast<u64>(static_cast<i64>(r)));
    }
    case HDM_GETITEMA: case HDM_GETITEMW: {
        const bool a = msg == HDM_GETITEMA;
        if (p == 0) return done(0);
        HeaderItem item;
        i32 pos = -1;
        {
            std::lock_guard lock(m_control_state_mutex);
            auto& model = header_model(hwnd);
            const i32 index = static_cast<i32>(wParam);
            if (index < 0 || index >= model.count()) return done(0);
            item = model.items[static_cast<usize>(index)];
            pos = position_of(model, index);
        }
        u32 mask = m.read_u32(p + L.mask).value_or(0);
        // Bits outside HDI_* make it the classic five fields (header_probe
        // getitem 0xffffffff -> mask=1f).
        if (mask & ~HDI_VALID) {
            mask = HDI_WIDTH | HDI_TEXT | HDI_FORMAT | HDI_LPARAM | HDI_BITMAP;
            (void)m.write_u32(p + L.mask, mask);
        }
        u64 ok = 1;
        if (mask & HDI_WIDTH) (void)m.write_u32(p + L.cxy, static_cast<u32>(item.cxy));
        if (mask & HDI_TEXT) {
            const GuestAddr buf = read_ptr(m, p + L.text);
            const i32 cch = static_cast<i32>(m.read_u32(p + L.cch).value_or(0));
            if (item.text) {
                write_text(m, buf, cch, *item.text, a);
            } else if (buf != 0 && cch > 0) {
                // LPSTR_TEXTCALLBACK: HDN_GETDISPINFO fills the caller's buffer.
                std::u16string text;
                bool keep = false;
                header_get_dispinfo(m, hwnd, static_cast<i32>(wParam), cch, text, keep);
                write_text(m, buf, cch, text, a);
                if (keep) {
                    std::lock_guard lock(m_control_state_mutex);
                    auto& model = header_model(hwnd);
                    if (static_cast<i32>(wParam) < model.count())
                        model.items[static_cast<usize>(wParam)].text = text;
                }
            }
        }
        if (mask & HDI_FORMAT) (void)m.write_u32(p + L.fmt, item.fmt);
        if (mask & HDI_LPARAM) write_ptr(m, p + L.lparam, item.lparam);
        if (mask & HDI_BITMAP) write_ptr(m, p + L.hbm, item.hbm);
        if (mask & HDI_IMAGE) (void)m.write_u32(p + L.image, static_cast<u32>(item.image));
        if (mask & HDI_ORDER) (void)m.write_u32(p + L.order, static_cast<u32>(pos));
        if (mask & HDI_FILTER) {
            // HDITEM.type names the caller's buffer; only the stored type
            // can be copied (an unknown type fails, header_probe HDI_FILTER).
            const u32 type = m.read_u32(p + L.type).value_or(0xFFFFFFFFu);
            const GuestAddr f = read_ptr(m, p + L.filter);
            switch (type & ~HDFT_HASNOVALUE) {
            case HDFT_ISSTRING:
                if (f) write_text(m, read_ptr(m, f), static_cast<i32>(m.read_u32(f + (x64 ? 8 : 4)).value_or(0)),
                                  item.filter_text, a);
                (void)m.write_u32(p + L.type, item.filter_type);
                break;
            case HDFT_ISNUMBER:
                if (f) (void)m.write_u32(f, static_cast<u32>(item.filter_number));
                (void)m.write_u32(p + L.type, item.filter_type);
                break;
            case HDFT_ISDATE:
                for (u32 k = 0; f && k < 16 && k < item.filter_date.size(); ++k) (void)m.write_u8(f + k, item.filter_date[k]);
                (void)m.write_u32(p + L.type, item.filter_type);
                break;
            default:
                ok = 0;
            }
        }
        // HDI_STATE / HDI_DI_SETITEM write nothing (header_probe).
        return done(ok);
    }
    case HDM_SETITEMA: case HDM_SETITEMW: {
        const bool a = msg == HDM_SETITEMA;
        const i32 index = static_cast<i32>(wParam);
        if (p == 0) return done(0);
        HeaderItem item;
        {
            std::lock_guard lock(m_control_state_mutex);
            auto& model = header_model(hwnd);
            if (index < 0 || index >= model.count()) return done(0);
            item = model.items[static_cast<usize>(index)];
        }
        const u32 mask_in = m.read_u32(p + L.mask).value_or(0);
        if (mask_in == 0) return done(1);
        // HDN_ITEMCHANGING with the caller's HDITEM (a W copy for an A call
        // to a Unicode parent, and the other way round); nonzero vetoes.
        bool unicode = true;
        {
            std::lock_guard lock(m_control_state_mutex);
            unicode = header_model(hwnd).unicode;
        }
        GuestAddr pitem = p;
        ScratchFrame frame;
        if (a == unicode && (mask_in & HDI_TEXT)) {
            const GuestAddr copy = scratch_alloc(m, L.size + 520);
            if (copy != 0) {
                for (u32 k = 0; k < L.size; k += 4) (void)m.write_u32(copy + k, m.read_u32(p + k).value_or(0));
                std::u16string s;
                const GuestAddr t = read_ptr(m, p + L.text);
                if (!is_text_callback(m, t) && t != 0 && read_text(m, t, a, s)) {
                    if (s.size() > 255) s.resize(255);
                    write_text(m, copy + L.size, 256, s, !a);
                    write_ptr(m, copy + L.text, copy + L.size);
                }
                pitem = copy;
            }
        }
        const i32 changing = unicode ? HDN_ITEMCHANGINGW : HDN_ITEMCHANGINGA;
        const i32 changed = unicode ? HDN_ITEMCHANGEDW : HDN_ITEMCHANGEDA;
        if (header_notify(m, hwnd, changing, index, 0, pitem) != 0) return done(0);
        u32 mask = 0;
        std::optional<i32> order;
        if (!header_read_item(m, p, a, false, item, mask, order)) return done(0);
        {
            std::lock_guard lock(m_control_state_mutex);
            auto& model = header_model(hwnd);
            if (index >= model.count()) return done(0);
            model.items[static_cast<usize>(index)] = item;
            if (order) (void)move_to(model, index, *order);
            if ((mask & HDI_STATE) && (item.state & 1 /*HDIS_FOCUSED*/)) model.focused = index;
        }
        header_invalidate(hwnd);
        (void)header_notify(m, hwnd, changed, index, 0, pitem);
        return done(1);
    }
    case HDM_SETFOCUSEDITEM: {
        // Measured: CHANGING new, CHANGING old, CHANGED old, CHANGED new,
        // each with pitem mask HDI_STATE.
        const i32 index = static_cast<i32>(lParam);
        i32 old = 0;
        {
            std::lock_guard lock(m_control_state_mutex);
            auto& model = header_model(hwnd);
            if (index < 0 || index >= model.count()) return done(0);
            old = model.focused;
        }
        (void)header_item_notify(m, hwnd, HDN_ITEMCHANGINGW, index, 0, HDI_STATE, 0, 0);
        (void)header_item_notify(m, hwnd, HDN_ITEMCHANGINGW, old, 0, HDI_STATE, 0, 0);
        {
            std::lock_guard lock(m_control_state_mutex);
            header_model(hwnd).focused = index;
        }
        (void)header_item_notify(m, hwnd, HDN_ITEMCHANGEDW, old, 0, HDI_STATE, 0, 0);
        (void)header_item_notify(m, hwnd, HDN_ITEMCHANGEDW, index, 0, HDI_STATE, 0, 0);
        header_invalidate(hwnd);
        return done(1);
    }
    case HDM_EDITFILTER: case HDM_CLEARFILTER: {
        unimplemented("SysHeader32: HDM_EDITFILTER / HDM_CLEARFILTER (filter bar editing)");
        return done(0);
    }
    case HDM_CREATEDRAGIMAGE: {
        unimplemented("SysHeader32: HDM_CREATEDRAGIMAGE");
        return done(0);
    }
    default:
        break;
    }

    // ---- State-only messages ----
    u64 result = 0;
    bool repaint = false;
    {
        std::lock_guard lock(m_control_state_mutex);
        auto& model = header_model(hwnd);
        switch (msg) {
        case WM_SIZE_: case WM_SETFOCUS_: case WM_KILLFOCUS_:
            repaint = true;
            break;
        case WM_SETREDRAW_:
            model.redraw = wParam != 0;
            repaint = model.redraw;
            break;
        case WM_SETFONT_:
            model.font = wParam;
            repaint = lParam != 0;
            break;
        case WM_GETFONT_:
            result = model.font;
            break;
        case CCM_SETUNICODEFORMAT:
            result = model.unicode ? 1 : 0;
            model.unicode = wParam != 0;
            break;
        case CCM_GETUNICODEFORMAT:
            result = model.unicode ? 1 : 0;
            break;
        case CCM_SETVERSION: case CCM_GETVERSION:
            result = 6;  // header_probe: SETVERSION(5/6/7) returns 6 and changes nothing
            break;
        case HDM_GETITEMCOUNT:
            result = static_cast<u64>(model.count());
            break;
        case HDM_DELETEITEM:
            result = delete_item(model, static_cast<i32>(wParam)) ? 1 : 0;
            repaint = result != 0;
            break;
        case HDM_GETITEMRECT: {
            const i32 index = static_cast<i32>(wParam);
            if (index < 0 || index >= model.count() || p == 0) break;
            const auto rc = item_rect(model, index, ch);
            (void)m.write_u32(p, static_cast<u32>(rc.left));
            (void)m.write_u32(p + 4, static_cast<u32>(rc.top));
            (void)m.write_u32(p + 8, static_cast<u32>(rc.right));
            (void)m.write_u32(p + 12, static_cast<u32>(rc.bottom));
            VITREO_TRACE("[header] HDM_GETITEMRECT %d -> (%d,%d,%d,%d)\n", index, rc.left, rc.top, rc.right,
                         rc.bottom);
            result = 1;
            break;
        }
        case HDM_LAYOUT: {
            if (p == 0) break;
            const GuestAddr prc = read_ptr(m, p);
            const GuestAddr wp = read_ptr(m, p + (x64 ? 8 : 4));
            if (prc == 0 || wp == 0) break;
            const i32 l = static_cast<i32>(m.read_u32(prc).value_or(0));
            const i32 t = static_cast<i32>(m.read_u32(prc + 4).value_or(0));
            const i32 r = static_cast<i32>(m.read_u32(prc + 8).value_or(0));
            const u64 font = model.font;
            m_control_state_mutex.unlock();
            const i32 h = layout_height(header_font_height(hwnd, font), style);
            m_control_state_mutex.lock();
            write_ptr(m, wp, hwnd);
            write_ptr(m, wp + (x64 ? 8 : 4), 0);
            const u32 xo = x64 ? 16 : 8;
            (void)m.write_u32(wp + xo, static_cast<u32>(l));
            (void)m.write_u32(wp + xo + 4, static_cast<u32>(t));
            (void)m.write_u32(wp + xo + 8, static_cast<u32>(r - l));
            (void)m.write_u32(wp + xo + 12, static_cast<u32>(h));
            (void)m.write_u32(wp + xo + 16, 0x14);  // SWP_NOZORDER | SWP_NOACTIVATE
            (void)m.write_u32(prc + 4, static_cast<u32>(t + h));
            result = 1;
            break;
        }
        case HDM_HITTEST: {
            if (p == 0) { result = static_cast<u64>(static_cast<i64>(-1)); break; }
            const i32 x = static_cast<i32>(m.read_u32(p).value_or(0));
            const i32 y = static_cast<i32>(m.read_u32(p + 4).value_or(0));
            const auto h = hit_test(model, x, y, cw, ch);
            (void)m.write_u32(p + 8, h.flags);
            (void)m.write_u32(p + 12, static_cast<u32>(h.item));
            result = static_cast<u64>(static_cast<i64>(h.item));
            break;
        }
        case HDM_SETIMAGELIST: {
            const u32 slot = wParam == HDSIL_STATE ? 1u : 0u;
            result = model.image_lists[slot];
            model.image_lists[slot] = lParam;
            repaint = true;
            break;
        }
        case HDM_GETIMAGELIST:
            result = model.image_lists[wParam == HDSIL_STATE ? 1 : 0];
            break;
        case HDM_ORDERTOINDEX:
            result = static_cast<u64>(static_cast<i64>(order_to_index(model, static_cast<i32>(wParam))));
            break;
        case HDM_GETORDERARRAY: {
            const i32 n = static_cast<i32>(wParam);
            if (n != model.count() || (n > 0 && p == 0)) break;
            for (i32 i = 0; i < n; ++i) (void)m.write_u32(p + 4 * i, static_cast<u32>(model.order[static_cast<usize>(i)]));
            result = 1;
            break;
        }
        case HDM_SETORDERARRAY: {
            const i32 n = static_cast<i32>(wParam);
            if (n != model.count() || (n > 0 && p == 0)) break;
            std::vector<i32> order(static_cast<usize>(n));
            for (i32 i = 0; i < n; ++i) order[static_cast<usize>(i)] = static_cast<i32>(m.read_u32(p + 4 * i).value_or(0));
            result = set_order_array(model, order) ? 1 : 0;
            repaint = true;
            break;
        }
        case HDM_SETHOTDIVIDER:
            // TRUE: lParam is a client point, the nearest divider; FALSE:
            // lParam is the divider index, echoed (header_probe).
            model.hot_divider = wParam ? divider_from_x(model, static_cast<i16>(lParam & 0xFFFF))
                                       : static_cast<i32>(lParam);
            result = static_cast<u64>(static_cast<i64>(model.hot_divider));
            repaint = true;
            break;
        case HDM_SETBITMAPMARGIN:
            model.bitmap_margin = static_cast<i32>(wParam);
            result = 1;
            repaint = true;
            break;
        case HDM_GETBITMAPMARGIN:
            result = static_cast<u64>(static_cast<i64>(model.bitmap_margin));
            break;
        case HDM_SETFILTERCHANGETIMEOUT:
            result = model.filter_timeout;
            model.filter_timeout = static_cast<u32>(lParam);
            break;
        case HDM_GETFOCUSEDITEM:
            result = static_cast<u64>(static_cast<i64>(model.focused));
            break;
        case HDM_GETITEMDROPDOWNRECT: {
            // A split item's drop-down part: the right 15 pixels less one
            // (header_probe: 83,0,98,24 for an item 0..100).
            const i32 index = static_cast<i32>(wParam);
            if (index < 0 || index >= model.count() || p == 0) break;
            if (!(model.items[static_cast<usize>(index)].fmt & HDF_SPLITBUTTON)) {
                // No split button: the rectangle is emptied (header_probe
                // "no split ret=0 rect=0,0,0,0").
                for (u32 k = 0; k < 16; k += 4) (void)m.write_u32(p + k, 0);
                break;
            }
            const auto rc = item_rect(model, index, ch);
            (void)m.write_u32(p, static_cast<u32>(rc.right - 17));
            (void)m.write_u32(p + 4, static_cast<u32>(rc.top));
            (void)m.write_u32(p + 8, static_cast<u32>(rc.right - 2));
            (void)m.write_u32(p + 12, static_cast<u32>(rc.bottom));
            result = 1;
            break;
        }
        case HDM_GETOVERFLOWRECT: {
            // The overflow button's place at the right of the client area
            // (header_probe: 490,3,498,24 at width 500; returned without
            // HDS_OVERFLOW too).
            if (p == 0) break;
            const i32 edge = cw;
            (void)m.write_u32(p, static_cast<u32>(edge - 10));
            (void)m.write_u32(p + 4, 3);
            (void)m.write_u32(p + 8, static_cast<u32>(edge - 2));
            (void)m.write_u32(p + 12, static_cast<u32>(ch));
            if (style & HDS_OVERFLOW) unimplemented("SysHeader32: HDS_OVERFLOW button drawing and HDN_OVERFLOWCLICK");
            result = 1;
            break;
        }
        default:
            if (hdm) {
                char what[96];
                std::snprintf(what, sizeof what, "SysHeader32 message HDM_FIRST+0x%x", msg - HDM_FIRST);
                unimplemented(what);
            }
            break;
        }
    }
    if (repaint) header_invalidate(hwnd);
    return done(result);
}

i32 MessageSendManager::ansi_or_wide(windowing::HWND hwnd, i32 wide_code) {
    std::lock_guard lock(m_control_state_mutex);
    return header_model(hwnd).unicode ? wide_code : hdn_ansi(wide_code);
}

void MessageSendManager::header_get_dispinfo(Marshaler& m, windowing::HWND hwnd, i32 index, i32 cch,
                                             std::u16string& text, bool& keep) {
    // NMHDDISPINFO {NMHDR; int iItem; UINT mask; LPTSTR pszText; int
    // cchTextMax; int iImage; LPARAM lParam}.
    auto* win = window_data(hwnd);
    keep = false;
    if (!win) return;
    bool unicode = true;
    u64 lparam = 0;
    {
        std::lock_guard lock(m_control_state_mutex);
        auto& model = header_model(hwnd);
        unicode = model.unicode;
        if (index >= 0 && index < model.count()) lparam = model.items[static_cast<usize>(index)].lparam;
    }
    const bool x64 = m.cpu_is_64bit();
    ScratchFrame frame;
    const i32 n = std::clamp(cch, 1, 1024);
    const GuestAddr nm = scratch_alloc(m, 64 + static_cast<u32>(n) * 2);
    if (nm == 0) return;
    const GuestAddr buf = nm + 64;
    write_ptr(m, nm, hwnd);
    write_ptr(m, nm + (x64 ? 8 : 4), win->ctrl_id);
    (void)m.write_u32(nm + (x64 ? 16 : 8), static_cast<u32>(unicode ? HDN_GETDISPINFOW : HDN_GETDISPINFOA));
    const u32 b = x64 ? 24 : 12;
    (void)m.write_u32(nm + b, static_cast<u32>(index));
    (void)m.write_u32(nm + b + 4, HDI_TEXT);
    write_ptr(m, nm + b + 8, buf);
    (void)m.write_u32(nm + b + (x64 ? 16 : 12), static_cast<u32>(n));
    (void)m.write_u32(nm + b + (x64 ? 20 : 16), static_cast<u32>(-1));
    write_ptr(m, nm + b + (x64 ? 24 : 20), lparam);
    (void)send_message(control_notify_target(hwnd), WM_NOTIFY_, win->ctrl_id, nm);
    const GuestAddr out = read_ptr(m, nm + b + 8);
    (void)read_text(m, out, !unicode, text);
    keep = (m.read_u32(nm + b + 4).value_or(0) & HDI_DI_SETITEM) != 0;
}

} // namespace vitreo::winapi::user32
