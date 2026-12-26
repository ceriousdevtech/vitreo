// SPDX-License-Identifier: LGPL-2.1-only

/// @file control_treeview.cpp
/// @brief The SysTreeView32 class procedure.
///
/// user32 owns the control's state (control_treeview.hpp: items, caret,
/// expansion, scroll position, image lists). Like comctl32's tree view, the
/// class procedure paints the rows in GDI into BeginPaint's DC (or the DC of
/// WM_PRINTCLIENT / WM_PAINT(hdc)) with NM_CUSTOMDRAW around each item, takes
/// its own mouse and keyboard input as WM_* messages (so a subclass, such as
/// NSIS's components page, sees them first) and keeps real WS_VSCROLL /
/// WS_HSCROLL scroll bars. Notifications are sent in the order
/// tools/oracle_probe/treeview_probe measured (control_treeview.hpp).
///
/// Look (native presentation policy): rows as a macOS outline view draws
/// them -- disclosure chevrons in the button column, no connecting lines,
/// rounded accent selection (grey while the control is inactive), check
/// boxes from the host's own check box renderer. The geometry (columns,
/// row height, hit testing) is Windows' measured one, so a caller's
/// TVM_HITTEST / TVM_GETITEMRECT match what is drawn.
///
/// Chosen while unmeasured (PENDING MEASUREMENT on winoracle-gpu):
///  - TVS_HASLINES connecting lines are not drawn (presentation policy); the
///    line color is kept for TVM_GETLINECOLOR only;
///  - the button column with a normal image list starts 3 pixels in at every
///    indent width (measured at 19 only); TVS_EX_NOINDENTSTATE drops the root
///    level's extra indent;
///  - TVS_SINGLEEXPAND runs after TVN_SELCHANGED; a right click highlights
///    its item as the drop target while NM_RCLICK and WM_CONTEXTMENU run;
///  - TVN_BEGINDRAG / TVN_BEGINRDRAG after SM_CXDRAG / SM_CYDRAG (4) of
///    movement with the button held on an item's icon, state icon or label;
///  - label editing (TVS_EDITLABELS; TVM_EDITLABEL / F2): an Edit child over
///    the label rectangle, Enter / losing the focus accept, Esc cancels;
///  - incremental search restarts after one second without a character;
///    control characters end it;
///  - CDIS_SELECTED is reported for the selected item when the control has
///    the focus or TVS_SHOWSELALWAYS (measured only focused: 0x11).
/// Loud failures: TVS_EX_MULTISELECT, overlay images (TVIS_OVERLAYMASK
/// needs ImageList_SetOverlayImage's mapping), a click-to-edit timer on an
/// already selected label, and the tooltip control window (TVM_GETTOOLTIPS
/// is NULL until TVM_SETTOOLTIPS; tips are shown natively).

#include "winapi/user32/user32_internal.hpp"
#include "winapi/user32/messages/control_treeview.hpp"
#include "winapi/user32/messages/message_send_internal.hpp"
#include "winapi/user32/ansi_text.hpp"
#include "winapi/user32/painting/painting.hpp"
#include "winapi/user32/painting/sys_colors.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/graphics/gdi32/gdi32.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "core/memory/guest_memory.hpp"
#include "windowing/model/diag_flags.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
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

namespace tv {

i32 natural_item_height(i32 tm_height, bool noneven, i32 image_cy) {
    i32 h = std::max(tm_height + 3, image_cy);
    if (!noneven) h &= ~1;
    return std::max(h, 1);
}

std::optional<i32> set_item_height_value(i32 cy, bool noneven) {
    if (cy < 1) return std::nullopt;
    if (!noneven && cy > 1) cy &= ~1;
    return cy;
}

bool has_children(const TreeItem& item) {
    if (!item.children.empty()) return true;
    if (item.children_flag == I_CHILDRENCALLBACK) return true;
    return item.children_flag > 0;
}

i32 level_of(const TreeModel& model, u64 h) {
    i32 level = 0;
    for (const TreeItem* it = model.find(h); it && it->parent != 0; it = model.find(it->parent)) ++level;
    return level;
}

bool is_shown(const TreeModel& model, u64 h) {
    const TreeItem* it = model.find(h);
    if (!it) return false;
    for (const TreeItem* p = model.find(it->parent); p; p = model.find(p->parent))
        if (!(p->state & TVIS_EXPANDED)) return false;
    return true;
}

const std::vector<u64>& siblings_of(const TreeModel& model, u64 h) {
    static const std::vector<u64> empty;
    const TreeItem* it = model.find(h);
    if (!it) return empty;
    if (it->parent == 0) return model.roots;
    const TreeItem* p = model.find(it->parent);
    return p ? p->children : empty;
}

namespace {
void collect(const TreeModel& model, const std::vector<u64>& list, i32 level, i32& row, std::vector<Row>& out) {
    for (u64 h : list) {
        const TreeItem* it = model.find(h);
        if (!it) continue;
        const i32 rows = std::max(1, it->integral);
        out.push_back({h, level, row, rows});
        row += rows;
        if ((it->state & TVIS_EXPANDED) && !it->children.empty()) collect(model, it->children, level + 1, row, out);
    }
}
} // namespace

std::vector<Row> shown_rows(const TreeModel& model) {
    std::vector<Row> out;
    i32 row = 0;
    collect(model, model.roots, 0, row, out);
    return out;
}

i32 total_rows(const std::vector<Row>& rows) {
    return rows.empty() ? 0 : rows.back().row + rows.back().rows;
}

u64 next_visible(const TreeModel& model, u64 h) {
    // treeview_probe "nav": the expanded traversal from the item, whether or
    // not the item itself is shown.
    const TreeItem* it = model.find(h);
    if (!it) return 0;
    if ((it->state & TVIS_EXPANDED) && !it->children.empty()) return it->children.front();
    for (u64 cur = h; cur != 0;) {
        const auto& sib = siblings_of(model, cur);
        auto pos = std::find(sib.begin(), sib.end(), cur);
        if (pos != sib.end() && pos + 1 != sib.end()) return *(pos + 1);
        const TreeItem* c = model.find(cur);
        cur = c ? c->parent : 0;
    }
    return 0;
}

u64 prev_visible(const TreeModel& model, u64 h) {
    const TreeItem* it = model.find(h);
    if (!it) return 0;
    const auto& sib = siblings_of(model, h);
    auto pos = std::find(sib.begin(), sib.end(), h);
    if (pos == sib.end() || pos == sib.begin()) return it->parent;
    u64 cur = *(pos - 1);
    for (;;) {
        const TreeItem* c = model.find(cur);
        if (!c || !(c->state & TVIS_EXPANDED) || c->children.empty()) return cur;
        cur = c->children.back();
    }
}

u64 last_visible(const TreeModel& model) {
    if (model.roots.empty()) return 0;
    u64 cur = model.roots.back();
    for (;;) {
        const TreeItem* c = model.find(cur);
        if (!c || !(c->state & TVIS_EXPANDED) || c->children.empty()) return cur;
        cur = c->children.back();
    }
}

void link(TreeModel& model, u64 handle, u64 parent, u64 after, bool first) {
    TreeItem* p = parent ? model.find(parent) : nullptr;
    std::vector<u64>& list = p ? p->children : model.roots;
    if (first) {
        list.insert(list.begin(), handle);
        return;
    }
    auto pos = std::find(list.begin(), list.end(), after);
    if (pos == list.end()) list.push_back(handle);
    else list.insert(pos + 1, handle);
}

void unlink(TreeModel& model, u64 h) {
    TreeItem* it = model.find(h);
    if (!it) return;
    TreeItem* p = it->parent ? model.find(it->parent) : nullptr;
    std::vector<u64>& list = p ? p->children : model.roots;
    list.erase(std::remove(list.begin(), list.end(), h), list.end());
}

Columns columns(const LayoutParams& p, i32 level, bool button, i32 text_width) {
    Columns c;
    const bool root_indent = (p.style & TVS_LINESATROOT) && !(p.ex_style & TVS_EX_NOINDENTSTATE);
    const i32 content = kColumnMargin + p.indent * (level + (root_indent ? 1 : 0));
    if (button) {
        c.button_left = content - p.indent + (p.normal_list ? kImageGap : 0);
        c.button_right = content;
        c.indent_end = c.button_left;
    } else {
        c.indent_end = content;
    }
    i32 x = content;
    if (p.state_cx > 0) {
        c.state_left = x;
        c.state_right = x + p.state_cx;
        x = c.state_right;
    }
    if (p.normal_list) {
        c.image_left = x;
        c.image_right = x + p.image_cx + kImageGap;
        x = c.image_right;
    }
    c.text_left = x;
    c.text_right = x + text_width + kLabelPad;
    return c;
}

} // namespace tv

using namespace tv;

namespace {

constexpr u32 WM_CREATE_ = 0x0001, WM_DESTROY_ = 0x0002, WM_SIZE_ = 0x0005, WM_SETFOCUS_ = 0x0007,
              WM_KILLFOCUS_ = 0x0008, WM_ENABLE_ = 0x000A, WM_SETREDRAW_ = 0x000B, WM_PAINT_ = 0x000F,
              WM_ERASEBKGND_ = 0x0014, WM_SETCURSOR_ = 0x0020, WM_SETFONT_ = 0x0030, WM_GETFONT_ = 0x0031,
              WM_NOTIFY_ = 0x004E, WM_NOTIFYFORMAT_ = 0x0055, WM_CONTEXTMENU_ = 0x007B, WM_STYLECHANGED_ = 0x007D,
              WM_NCDESTROY_ = 0x0082, WM_GETDLGCODE_ = 0x0087, WM_KEYDOWN_ = 0x0100, WM_KEYUP_ = 0x0101,
              WM_CHAR_ = 0x0102, WM_HSCROLL_ = 0x0114, WM_VSCROLL_ = 0x0115, WM_MOUSEMOVE_ = 0x0200,
              WM_LBUTTONDOWN_ = 0x0201, WM_LBUTTONUP_ = 0x0202, WM_LBUTTONDBLCLK_ = 0x0203,
              WM_RBUTTONDOWN_ = 0x0204, WM_RBUTTONUP_ = 0x0205, WM_RBUTTONDBLCLK_ = 0x0206,
              WM_MOUSEWHEEL_ = 0x020A, WM_CAPTURECHANGED_ = 0x0215, WM_MOUSELEAVE_ = 0x02A3,
              WM_PRINTCLIENT_ = 0x0318, WM_SETTEXT_ = 0x000C, WM_GETTEXT_ = 0x000D,
              WM_GETTEXTLENGTH_ = 0x000E, EM_SETSEL_ = 0x00B1;
constexpr u32 NF_QUERY = 3, NF_REQUERY = 4, NFR_ANSI = 1, NFR_UNICODE = 2;
constexpr u32 DLGC_WANTARROWS = 0x1, DLGC_WANTALLKEYS = 0x4, DLGC_WANTCHARS = 0x80;
constexpr u32 CDDS_PREPAINT = 0x1, CDDS_POSTPAINT = 0x2, CDDS_ITEM = 0x10000;
constexpr u32 CDRF_NEWFONT = 0x2, CDRF_SKIPDEFAULT = 0x4, CDRF_NOTIFYPOSTPAINT = 0x10, CDRF_NOTIFYITEMDRAW = 0x20;
constexpr u32 CDIS_SELECTED = 0x1, CDIS_DISABLED = 0x4, CDIS_FOCUS = 0x10, CDIS_HOT = 0x40;
constexpr u32 VK_BACK = 0x08, VK_RETURN = 0x0D, VK_CONTROL = 0x11, VK_ESCAPE = 0x1B, VK_SPACE = 0x20,
              VK_PRIOR = 0x21, VK_NEXT = 0x22, VK_END = 0x23, VK_HOME = 0x24, VK_LEFT = 0x25, VK_UP = 0x26,
              VK_RIGHT = 0x27, VK_DOWN = 0x28, VK_MULTIPLY = 0x6A, VK_ADD = 0x6B, VK_SUBTRACT = 0x6D,
              VK_F2 = 0x71;
constexpr u32 WS_VSCROLL_ = 0x00200000, WS_HSCROLL_ = 0x00100000, WS_BORDER_ = 0x00800000,
              WS_CHILD_ = 0x40000000, WS_VISIBLE_ = 0x10000000, WS_DISABLED_ = 0x08000000;
constexpr u32 ES_AUTOHSCROLL_ = 0x80;
constexpr u32 SB_LINEUP = 0, SB_LINEDOWN = 1, SB_PAGEUP = 2, SB_PAGEDOWN = 3, SB_THUMBPOSITION = 4,
              SB_THUMBTRACK = 5, SB_TOP = 6, SB_BOTTOM = 7;
constexpr i32 SM_CXDRAG = 4;
constexpr u32 DT_LEFT = 0, DT_VCENTER = 4, DT_SINGLELINE = 0x20, DT_NOPREFIX = 0x800;
constexpr u32 TRANSPARENT_BK = 1;
constexpr u32 COLOR_WINDOW = 5, COLOR_WINDOWTEXT = 8, COLOR_HIGHLIGHT = 13, COLOR_HIGHLIGHTTEXT = 14,
              COLOR_GRAYTEXT = 17, COLOR_HOTLIGHT = 26;
constexpr u32 ILC_MASK = 0x1, ILC_COLOR32 = 0x20;
constexpr i32 kInfoTipSize = 1024;   ///< INFOTIPSIZE (CommCtrl.h)
constexpr i32 kDispInfoChars = 260;  ///< treeview_probe "sort": cch=260
// The macOS outline view's palette (light appearance), COLORREF.
constexpr u32 kChevron = 0x00808080u, kInactiveSelection = 0x00DCDCDCu, kInsertMark = 0x00000000u;

void unimplemented(const char* what) {
    static std::mutex mutex;
    static std::vector<std::string> seen;
    std::lock_guard lock(mutex);
    if (std::find(seen.begin(), seen.end(), what) != seen.end()) return;
    seen.emplace_back(what);
    std::fprintf(stderr, "[vitreo] UNIMPLEMENTED comctl32!%s\n", what);
}

/// TVITEM / TVITEMEX field offsets (A and W share them).
struct ItemLayout {
    u32 mask = 0, item, state, state_mask, text, cch, image, selected, children, lparam, integral, state_ex,
        expanded, size, size_ex;
    explicit ItemLayout(bool x64)
        : item(x64 ? 8 : 4), state(x64 ? 16 : 8), state_mask(x64 ? 20 : 12), text(x64 ? 24 : 16), cch(x64 ? 32 : 20),
          image(x64 ? 36 : 24), selected(x64 ? 40 : 28), children(x64 ? 44 : 32), lparam(x64 ? 48 : 36),
          integral(x64 ? 56 : 40), state_ex(x64 ? 60 : 44), expanded(x64 ? 72 : 52), size(x64 ? 56 : 40),
          size_ex(x64 ? 80 : 60) {}
};
u32 nmhdr_size(bool x64) { return x64 ? 24 : 12; }

/// Per-thread guest scratch for the notification structures.
struct Scratch {
    GuestAddr base = 0;
    u32 used = 0;
    const void* memory = nullptr;
};
thread_local Scratch t_scratch;
constexpr u32 kScratchSize = 0x8000;
struct ScratchFrame {
    u32 saved;
    ScratchFrame() : saved(t_scratch.used) {}
    ~ScratchFrame() { t_scratch.used = saved; }
};
GuestAddr scratch_alloc(Marshaler& m, u32 bytes) {
    if (t_scratch.base == 0 || t_scratch.memory != &m.memory() || !m.memory().is_mapped(t_scratch.base, kScratchSize)) {
        t_scratch.base = m.memory().map_first_fit(0x10600000, kScratchSize, MemoryProtection::ReadWrite);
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

u64 read_ptr(Marshaler& m, GuestAddr at) {
    return m.cpu_is_64bit() ? m.read_u64(at).value_or(0) : m.read_u32(at).value_or(0);
}
void write_ptr(Marshaler& m, GuestAddr at, u64 v) {
    if (m.cpu_is_64bit()) (void)m.write_u64(at, v);
    else (void)m.write_u32(at, static_cast<u32>(v));
}
bool is_text_callback(Marshaler& m, u64 p) {
    return m.cpu_is_64bit() ? p == ~u64{0} : p == 0xFFFFFFFFull;
}
u64 text_callback_value(bool x64) { return x64 ? ~u64{0} : 0xFFFFFFFFull; }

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
/// At most cch - 1 characters and a terminator; nothing for cch <= 0.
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

char16_t fold(char16_t c) { return static_cast<char16_t>(std::towlower(static_cast<wint_t>(c))); }
/// lstrcmpi-style ordering of two labels.
int compare_text(const std::u16string& a, const std::u16string& b) {
    const usize n = std::min(a.size(), b.size());
    for (usize i = 0; i < n; ++i) {
        const char16_t x = fold(a[i]), y = fold(b[i]);
        if (x != y) return x < y ? -1 : 1;
    }
    return a.size() == b.size() ? 0 : (a.size() < b.size() ? -1 : 1);
}
bool starts_with_fold(const std::u16string& text, const std::u16string& prefix) {
    if (prefix.size() > text.size()) return false;
    for (usize i = 0; i < prefix.size(); ++i)
        if (fold(text[i]) != fold(prefix[i])) return false;
    return true;
}

std::atomic<u64> g_next_handle{0x00A10000};

u64 now_ms() {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now().time_since_epoch())
                                .count());
}

} // namespace

// =============================================================================
// One class-procedure call
// =============================================================================

struct MessageSendManager::TreeViewCall {
    MessageSendManager& s;
    Marshaler& m;
    windowing::HWND hwnd;
    bool x64;
    ItemLayout L;
    Specials sp;

    TreeViewCall(MessageSendManager& self, Marshaler& marshaler, windowing::HWND h)
        : s(self), m(marshaler), hwnd(h), x64(marshaler.cpu_is_64bit()), L(x64), sp(x64) {}

    windowing::WindowData* win() { return s.window_data(hwnd); }
    u32 style() { auto* w = win(); return w ? w->style : 0; }
    i32 cw() { auto* w = win(); return w ? w->client_rect.right - w->client_rect.left : 0; }
    i32 ch() { auto* w = win(); return w ? w->client_rect.bottom - w->client_rect.top : 0; }

    template <class F>
    auto with(F&& f) {
        std::lock_guard lock(s.m_control_state_mutex);
        return f(s.m_treeviews[hwnd]);
    }
    TreeModel copy() {
        return with([](TreeModel& md) { return md; });
    }
    /// The model's handle for an HTREEITEM argument (TVI_ROOT / NULL = 0).
    u64 handle_arg(u64 v) { return v == sp.root ? 0 : v; }

    // ---- Fonts and metrics ----------------------------------------------------
    /// WM_SETFONT's font; the dialog manager's (it reaches the window
    /// record, not always this procedure), else the icon-title font.
    u64 font_of(const TreeModel& md) {
        if (md.font) return md.font;
        if (auto* w = win(); w && w->hfont) return w->hfont;
        return md.own_font;
    }
    /// WM_CREATE's setup, run on first use for a control whose creation did
    /// not pass through this procedure (dialog template controls), and the
    /// font metrics whenever the effective font changes.
    void prepare() {
        bool init = false;
        with([&](TreeModel& md) { init = !md.initialized; md.initialized = true; return 0; });
        if (init) {
            // The parent's notification format (treeview_probe "create":
            // parent msg 0055 lparam=3) and the 9 point Segoe UI font.
            const u64 r = s.send_message(s.control_notify_target(hwnd), WM_NOTIFYFORMAT_, hwnd, NF_QUERY);
            u64 own = 0;
            if (s.m_gdi_manager) own = s.m_gdi_manager->create_font_indirect(-12, 400, false, u"Segoe UI");
            const u32 st = style();
            with([&](TreeModel& md) {
                md.unicode = r != NFR_ANSI;
                md.own_font = own;
                md.checkbox_list_due = (st & TVS_CHECKBOXES) != 0;
                return 0;
            });
            if (!(st & TVS_NOTOOLTIPS))
                unimplemented("SysTreeView32: tooltips_class32 child (TVM_GETTOOLTIPS stays NULL; label tips are shown natively)");
        }
        const TreeModel md = copy();
        const u64 font = font_of(md);
        if (font != md.metrics_font || md.font_height == 0) {
            const i32 tm = font_tm_height(font);
            with([&](TreeModel& t) { t.font_height = tm; t.metrics_font = font; return 0; });
        }
    }
    i32 font_tm_height(u64 font) {
        if (!s.m_gdi_manager) return 0;
        auto& gdi = *s.m_gdi_manager;
        const u32 dc = gdi.create_compatible_dc(0);
        if (!dc) return 0;
        const u32 old = font ? gdi.select_object(dc, static_cast<u32>(font)) : 0;
        u8 tm[60] = {};
        i32 height = 0;
        if (gdi.text_metrics_bytes(dc, true, tm)) std::memcpy(&height, tm, 4);
        if (old) (void)gdi.select_object(dc, old);
        (void)gdi.delete_dc(dc);
        return height;
    }
    i32 image_cy(u64 list) {
        i32 cx = 0, cy = 0;
        if (list && s.m_image_list_services.size) (void)s.m_image_list_services.size(static_cast<u32>(list), cx, cy);
        return cy;
    }
    i32 image_cx(u64 list) {
        i32 cx = 0, cy = 0;
        if (list && s.m_image_list_services.size) (void)s.m_image_list_services.size(static_cast<u32>(list), cx, cy);
        return cx;
    }
    i32 item_height(const TreeModel& md) {
        if (md.item_height > 0) return md.item_height;
        const i32 images = std::max(image_cy(md.image_lists[0]), image_cy(md.image_lists[1]));
        return natural_item_height(md.font_height, (style() & TVS_NONEVENHEIGHT) != 0, images);
    }
    LayoutParams layout(const TreeModel& md) {
        LayoutParams p;
        p.style = style();
        p.ex_style = md.ex_style;
        p.indent = md.indent;
        p.normal_list = md.image_lists[0] != 0;
        p.image_cx = image_cx(md.image_lists[0]);
        p.state_cx = md.image_lists[1] ? image_cx(md.image_lists[1]) : 0;
        return p;
    }
    i32 text_width_of(u64 font, const std::u16string& text, bool bold) {
        if (!s.m_gdi_manager || text.empty()) return 0;
        auto& gdi = *s.m_gdi_manager;
        const u32 dc = gdi.create_compatible_dc(0);
        if (!dc) return 0;
        u32 bold_font = 0;
        if (bold) bold_font = make_bold(font);
        const u32 f = bold_font ? bold_font : static_cast<u32>(font);
        const u32 old = f ? gdi.select_object(dc, f) : 0;
        i32 w = 0, h = 0;
        (void)gdi.text_extent(dc, text, w, h);
        if (old) (void)gdi.select_object(dc, old);
        (void)gdi.delete_dc(dc);
        if (bold_font) (void)gdi.delete_object(bold_font);
        return w;
    }
    u32 make_bold(u64 font) {
        if (!s.m_gdi_manager || !font) return 0;
        const auto* info = GdiManager::lookup_font(static_cast<u32>(font));
        if (!info) return 0;
        GdiManager::FontInfo b = *info;
        b.weight = 700;
        b.lf_weight = 700;
        return s.m_gdi_manager->create_font(b);
    }

    // ---- Item text, images and children (callbacks ask the parent) ------------
    struct DispInfo {
        std::u16string text;
        i32 image = 0, selected = 0, children = 0;
        bool keep = false;
    };
    /// TVN_GETDISPINFO for @p mask of item @p h; @p buf / @p cch: the
    /// caller's buffer (0: a scratch buffer of kDispInfoChars).
    DispInfo dispinfo(u64 h, u32 mask, GuestAddr buf = 0, i32 cch = kDispInfoChars, GuestAddr* out_ptr = nullptr) {
        DispInfo d;
        auto* w = win();
        if (!w) return d;
        TreeItem item;
        bool unicode = true;
        bool found = with([&](TreeModel& md) {
            unicode = md.unicode;
            if (auto* it = md.find(h)) { item = *it; return true; }
            return false;
        });
        if (!found) return d;
        ScratchFrame frame;
        const u32 hdr = nmhdr_size(x64);
        const GuestAddr nm = scratch_alloc(m, hdr + L.size_ex + 16);
        if (nm == 0) return d;
        GuestAddr text_buf = buf;
        if ((mask & TVIF_TEXT) && text_buf == 0) {
            cch = kDispInfoChars;
            text_buf = scratch_alloc(m, static_cast<u32>(cch) * 2 + 2);
        }
        const GuestAddr it = nm + hdr;
        (void)m.write_u32(it + L.mask, mask);
        write_ptr(m, it + L.item, h);
        (void)m.write_u32(it + L.state, item.state);
        write_ptr(m, it + L.text, (mask & TVIF_TEXT) ? text_buf : 0);
        (void)m.write_u32(it + L.cch, (mask & TVIF_TEXT) ? static_cast<u32>(cch) : 0u);
        (void)m.write_u32(it + L.image, static_cast<u32>(item.image));
        (void)m.write_u32(it + L.selected, static_cast<u32>(item.selected_image));
        (void)m.write_u32(it + L.children, 0);
        write_ptr(m, it + L.lparam, item.lparam);
        (void)notify(nm, unicode ? TVN_GETDISPINFOW : TVN_GETDISPINFOA);
        const u32 back_mask = m.read_u32(it + L.mask).value_or(mask);
        if (mask & TVIF_TEXT) {
            const GuestAddr p = static_cast<GuestAddr>(read_ptr(m, it + L.text));
            if (out_ptr) *out_ptr = p;
            (void)read_text(m, p, !unicode, d.text);
        }
        d.image = static_cast<i32>(m.read_u32(it + L.image).value_or(0));
        d.selected = static_cast<i32>(m.read_u32(it + L.selected).value_or(0));
        d.children = static_cast<i32>(m.read_u32(it + L.children).value_or(0));
        d.keep = (back_mask & TVIF_DI_SETITEM) != 0;
        if (d.keep) {
            with([&](TreeModel& md) {
                if (auto* t = md.find(h)) {
                    if (mask & TVIF_TEXT) t->text = d.text;
                    if ((mask & TVIF_IMAGE) && t->image == I_IMAGECALLBACK) t->image = d.image;
                    if ((mask & TVIF_SELECTEDIMAGE) && t->selected_image == I_IMAGECALLBACK) t->selected_image = d.selected;
                    if ((mask & TVIF_CHILDREN) && t->children_flag == I_CHILDRENCALLBACK) t->children_flag = d.children;
                }
                return 0;
            });
        }
        return d;
    }
    std::u16string label(const TreeItem& it) {
        if (it.text) return *it.text;
        return dispinfo(it.handle, TVIF_TEXT).text;
    }
    bool children_now(const TreeItem& it) {
        if (!it.children.empty()) return true;
        if (it.children_flag == I_CHILDRENCALLBACK) return dispinfo(it.handle, TVIF_CHILDREN).children != 0;
        return it.children_flag > 0;
    }

    // ---- Notifications -------------------------------------------------------
    u64 notify(GuestAddr nm, i32 code) {
        auto* w = win();
        if (!w || nm == 0) return 0;
        write_ptr(m, nm, hwnd);
        write_ptr(m, nm + (x64 ? 8 : 4), w->ctrl_id);
        (void)m.write_u32(nm + (x64 ? 16 : 8), static_cast<u32>(code));
        return s.send_message(s.control_notify_target(hwnd), WM_NOTIFY_, w->ctrl_id, nm);
    }
    u64 notify_plain(i32 code) {
        ScratchFrame frame;
        return notify(scratch_alloc(m, 32), code);
    }
    bool unicode() { return with([](TreeModel& md) { return md.unicode; }); }
    i32 wide_or_ansi(i32 wide_code) { return unicode() ? wide_code : tvn_ansi(wide_code); }

    void write_item(GuestAddr p, const TreeItem* it, u32 mask) {
        if (!it) return;
        (void)m.write_u32(p + L.mask, mask);
        write_ptr(m, p + L.item, it->handle);
        if (mask & TVIF_STATE) (void)m.write_u32(p + L.state, it->state);
        if (mask & TVIF_PARAM) write_ptr(m, p + L.lparam, it->lparam);
        if (mask & TVIF_IMAGE) (void)m.write_u32(p + L.image, static_cast<u32>(it->image));
        if (mask & TVIF_SELECTEDIMAGE) (void)m.write_u32(p + L.selected, static_cast<u32>(it->selected_image));
        if (mask & TVIF_CHILDREN) (void)m.write_u32(p + L.children, has_children(*it) ? 1u : 0u);
    }
    /// NMTREEVIEW: itemOld / itemNew with @p old_mask / @p new_mask.
    u64 notify_tv(i32 wide_code, u32 action, u64 old_h, u32 old_mask, u64 new_h, u32 new_mask,
                  windowing::Point pt = {0, 0}, const TreeItem* old_copy = nullptr) {
        TreeItem old_item, new_item;
        bool have_old = false, have_new = false;
        with([&](TreeModel& md) {
            if (auto* o = md.find(old_h)) { old_item = *o; have_old = true; }
            if (auto* n = md.find(new_h)) { new_item = *n; have_new = true; }
            return 0;
        });
        if (old_copy) { old_item = *old_copy; have_old = true; }
        ScratchFrame frame;
        const u32 hdr = nmhdr_size(x64);
        const GuestAddr nm = scratch_alloc(m, x64 ? 152 : 104);
        if (nm == 0) return 0;
        (void)m.write_u32(nm + hdr, action);
        const GuestAddr old_at = nm + (x64 ? 32 : 16), new_at = old_at + L.size;
        if (have_old) write_item(old_at, &old_item, old_mask);
        if (have_new) write_item(new_at, &new_item, new_mask);
        (void)m.write_u32(new_at + L.size, static_cast<u32>(pt.x));
        (void)m.write_u32(new_at + L.size + 4, static_cast<u32>(pt.y));
        const i32 code = unicode() ? wide_code : tvn_ansi(wide_code);
        return notify(nm, code);
    }
    /// NMTVITEMCHANGE (TVN_ITEMCHANGING / TVN_ITEMCHANGED); A codes are one
    /// above the W ones.
    u64 notify_item_change(bool changing, u64 h, u32 new_state, u32 old_state, u64 lparam) {
        ScratchFrame frame;
        const u32 hdr = nmhdr_size(x64);
        const GuestAddr nm = scratch_alloc(m, x64 ? 56 : 32);
        if (nm == 0) return 0;
        (void)m.write_u32(nm + hdr, TVIF_STATE);
        write_ptr(m, nm + (x64 ? 32 : 16), h);
        (void)m.write_u32(nm + (x64 ? 40 : 20), new_state);
        (void)m.write_u32(nm + (x64 ? 44 : 24), old_state);
        write_ptr(m, nm + (x64 ? 48 : 28), lparam);
        const bool w = unicode();
        const i32 code = changing ? (w ? TVN_ITEMCHANGINGW : TVN_ITEMCHANGINGA) : (w ? TVN_ITEMCHANGEDW : TVN_ITEMCHANGEDA);
        return notify(nm, code);
    }

    // ---- Repaint and scroll bars --------------------------------------------
    void invalidate() {
        const bool redraw = with([](TreeModel& md) { return md.redraw; });
        if (redraw && s.m_paint_mgr) (void)s.m_paint_mgr->invalidate_rect(static_cast<u64>(hwnd), nullptr, true);
    }
    void update_scrollbars() {
        // Up to two passes: a bar appearing narrows the client area.
        for (int pass = 0; pass < 2; ++pass) {
            auto* w = win();
            if (!w) return;
            TreeModel md = copy();
            if (!md.redraw) return;
            const u32 st = w->style;
            const auto rows = shown_rows(md);
            const i32 ih = std::max(1, item_height(md));
            const i32 total = total_rows(rows);
            const i32 visible = std::max(0, ch() / ih);
            i32 content_w = 0;
            if (!(st & (TVS_NOSCROLL | TVS_NOHSCROLL)) && !(md.ex_style & TVS_EX_AUTOHSCROLL)) {
                const LayoutParams p = layout(md);
                const u64 font = font_of(md);
                for (const auto& r : rows) {
                    const TreeItem* it = md.find(r.item);
                    if (!it) continue;
                    const bool button = (st & TVS_HASBUTTONS) && has_children(*it) && (r.level > 0 || (st & TVS_LINESATROOT));
                    const auto c = columns(p, r.level, button, text_width_of(font, label(*it), (it->state & TVIS_BOLD) != 0));
                    content_w = std::max(content_w, c.text_right);
                }
            }
            const bool need_v = !(st & TVS_NOSCROLL) && total > visible;
            const bool need_h = !(st & (TVS_NOSCROLL | TVS_NOHSCROLL)) && !(md.ex_style & TVS_EX_AUTOHSCROLL) && content_w > cw();
            i32 top = md.top, hs = md.hscroll;
            top = std::clamp(top, 0, std::max(0, total - visible));
            hs = std::clamp(hs, 0, std::max(0, content_w - cw()));
            with([&](TreeModel& t) { t.top = top; t.hscroll = hs; return 0; });
            windowing::ScrollBarState v, h;
            v.initialized = h.initialized = true;
            v.minimum = 0; v.maximum = std::max(0, total - 1); v.page = static_cast<u32>(visible); v.position = top;
            v.visible = need_v; v.enabled = need_v;
            h.minimum = 0; h.maximum = std::max(0, content_w - 1); h.page = static_cast<u32>(std::max(0, cw()));
            h.position = hs; h.visible = need_h; h.enabled = need_h;
            const u32 want = (st & ~(WS_VSCROLL_ | WS_HSCROLL_)) | (need_v ? WS_VSCROLL_ : 0u) | (need_h ? WS_HSCROLL_ : 0u);
            (void)s.m_hwnd_mgr.update_geometry(hwnd, [&](windowing::WindowData& d) {
                d.style = want;
                d.scroll_bars[1] = v;
                d.scroll_bars[0] = h;
            });
            (void)s.m_bridge.update_window_scrollbar(hwnd, 1, v, true);
            (void)s.m_bridge.update_window_scrollbar(hwnd, 0, h, true);
            if (want == st) return;
            // The frame changed: the client area is recomputed (SWP_NOSIZE |
            // SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED).
            if (s.m_window_pos_hook) s.m_window_pos_hook(hwnd, 0, 0, 0, 0, 0x37);
        }
    }
    void changed_layout() {
        update_scrollbars();
        invalidate();
    }

    // ---- State changes ------------------------------------------------------
    /// Apply @p state under @p mask with TVN_ITEMCHANGING / TVN_ITEMCHANGED
    /// (treeview_probe "setitem": a veto keeps the old state).
    bool set_state(u64 h, u32 state, u32 mask, bool veto_allowed = true) {
        u32 old_state = 0, new_state = 0;
        u64 lp = 0;
        const bool found = with([&](TreeModel& md) {
            auto* it = md.find(h);
            if (!it) return false;
            old_state = it->state;
            new_state = (old_state & ~mask) | (state & mask);
            lp = it->lparam;
            return true;
        });
        if (!found || old_state == new_state) return false;
        if (notify_item_change(true, h, new_state, old_state, lp) != 0 && veto_allowed) return false;
        with([&](TreeModel& md) {
            if (auto* it = md.find(h)) it->state = (it->state & ~mask) | (state & mask);
            return 0;
        });
        (void)notify_item_change(false, h, new_state, old_state, lp);
        invalidate();
        return true;
    }

    bool is_descendant(const TreeModel& md, u64 h, u64 ancestor) {
        for (const TreeItem* it = md.find(h); it; it = md.find(it->parent))
            if (it->parent == ancestor && ancestor != 0) return true;
        return false;
    }

    // ---- Expansion ----------------------------------------------------------
    /// TVM_EXPAND (@p from_message) or a user / ensure-visible expansion.
    u64 expand(u64 h, u32 code, bool from_message, u32 action_override = 0) {
        TreeItem item;
        if (!with([&](TreeModel& md) { if (auto* it = md.find(h)) { item = *it; return true; } return false; }))
            return 0;
        const u32 op = code & 3;
        if (op == 0) return 0;
        const bool expanded = (item.state & TVIS_EXPANDED) != 0;
        if ((code & TVE_COLLAPSERESET) && op == TVE_COLLAPSE) {
            // The children go (TVN_DELETEITEM each); the item keeps a
            // button (treeview_probe "COLLAPSE|RESET": cChildren stays 1).
            for (u64 c : item.children) delete_item(c, false);
            with([&](TreeModel& md) {
                if (auto* it = md.find(h)) {
                    it->state &= ~(TVIS_EXPANDED | TVIS_EXPANDEDONCE | TVIS_EXPANDPARTIAL);
                    if (it->children_flag == I_CHILDRENAUTO) it->children_flag = 1;
                }
                return 0;
            });
            changed_layout();
            return 1;
        }
        const bool want = op == TVE_EXPAND ? true : op == TVE_COLLAPSE ? false : !expanded;
        const bool partial = (code & TVE_EXPANDPARTIAL) != 0;
        if (want && !children_now(item)) return 0;
        if (want == expanded && !(want && partial && !(item.state & TVIS_EXPANDPARTIAL))) return 1;
        const bool notify_it = !from_message || !(item.state & TVIS_EXPANDEDONCE);
        const u32 action = action_override ? action_override : (want ? TVE_EXPAND : TVE_COLLAPSE);
        constexpr u32 kMask = TVIF_IMAGE | TVIF_PARAM | TVIF_STATE | TVIF_HANDLE | TVIF_SELECTEDIMAGE;
        const u32 mask = kMask | (item.children_flag == I_CHILDRENCALLBACK ? TVIF_CHILDREN : 0u);
        if (notify_it && notify_tv(TVN_ITEMEXPANDINGW, action, 0, 0, h, mask) != 0) return 0;
        // A callback parent may add the children now; none: nothing opens
        // (treeview_probe "expand cb": no TVN_ITEMEXPANDED, 0).
        bool has_real = false;
        with([&](TreeModel& md) { if (auto* it = md.find(h)) has_real = !it->children.empty(); return 0; });
        if (want && !has_real) return 0;
        with([&](TreeModel& md) {
            if (auto* it = md.find(h)) {
                if (want) it->state |= TVIS_EXPANDED | (partial ? TVIS_EXPANDPARTIAL : 0u);
                else it->state &= ~(TVIS_EXPANDED | TVIS_EXPANDPARTIAL);
            }
            return 0;
        });
        if (notify_it) (void)notify_tv(TVN_ITEMEXPANDEDW, action, 0, 0, h, mask);
        u64 caret = 0;
        bool caret_hidden = false;
        with([&](TreeModel& md) {
            if (auto* it = md.find(h); it && want) it->state |= TVIS_EXPANDEDONCE;
            caret = md.caret;
            caret_hidden = !want && is_descendant(md, caret, h);
            return 0;
        });
        changed_layout();
        // A collapse that hides the caret moves it to the collapsed item.
        if (caret_hidden) (void)select(h, TVC_UNKNOWN, true);
        return 1;
    }
    /// Expand every collapsed ancestor (with notifications), then scroll the
    /// item into view. Returns true when only scrolling was needed.
    bool ensure_visible(u64 h) {
        std::vector<u64> chain;
        with([&](TreeModel& md) {
            const TreeItem* it = md.find(h);
            for (const TreeItem* p = it ? md.find(it->parent) : nullptr; p; p = md.find(p->parent))
                if (!(p->state & TVIS_EXPANDED)) chain.push_back(p->handle);
            return 0;
        });
        for (auto it = chain.rbegin(); it != chain.rend(); ++it) (void)expand(*it, TVE_EXPAND, false);
        const bool scrolled = scroll_into_view(h);
        return chain.empty() && scrolled;
    }
    bool scroll_into_view(u64 h) {
        TreeModel md = copy();
        const auto rows = shown_rows(md);
        const i32 ih = std::max(1, item_height(md));
        const i32 visible = std::max(1, ch() / ih);
        for (const auto& r : rows) {
            if (r.item != h) continue;
            i32 top = md.top;
            if (r.row < top) top = r.row;
            else if (r.row + r.rows > top + visible) top = r.row + r.rows - visible;
            if (top == md.top) return false;
            set_top(top);
            return true;
        }
        return false;
    }
    void set_top(i32 top) {
        TreeModel md = copy();
        const i32 ih = std::max(1, item_height(md));
        const i32 total = total_rows(shown_rows(md));
        const i32 visible = std::max(0, ch() / ih);
        top = std::clamp(top, 0, std::max(0, total - visible));
        with([&](TreeModel& t) { t.top = top; return 0; });
        update_scrollbars();
        invalidate();
    }
    void set_hscroll(i32 x) {
        with([&](TreeModel& t) { t.hscroll = std::max(0, x); return 0; });
        update_scrollbars();
        invalidate();
    }

    // ---- Selection ----------------------------------------------------------
    bool select(u64 h, u32 action, bool no_single_expand = false) {
        u64 old = 0;
        if (!with([&](TreeModel& md) { old = md.caret; return h == 0 || md.find(h) != nullptr; })) return false;
        if (h == old) {
            if (h) (void)ensure_visible(h);
            return true;
        }
        constexpr u32 kMask = TVIF_HANDLE | TVIF_STATE | TVIF_PARAM;
        if (notify_tv(TVN_SELCHANGINGW, action, old, kMask, h, kMask) != 0) return false;
        if (old) {
            u32 st = 0;
            with([&](TreeModel& md) { if (auto* it = md.find(old)) st = it->state; return 0; });
            (void)set_state(old, 0, TVIS_SELECTED, false);
            (void)st;
        }
        with([&](TreeModel& md) { md.caret = h; return 0; });
        if (h) {
            (void)set_state(h, TVIS_SELECTED, TVIS_SELECTED, false);
            (void)ensure_visible(h);
        }
        (void)notify_tv(TVN_SELCHANGEDW, action, old, kMask, h, kMask);
        if ((style() & TVS_SINGLEEXPAND) && !no_single_expand && h) single_expand(old, h, action);
        invalidate();
        return true;
    }
    void single_expand(u64 old, u64 h, u32 action) {
        // TVN_SINGLEEXPAND: TVNRET_SKIPOLD keeps the old item open,
        // TVNRET_SKIPNEW keeps the new one as it is. Ctrl keeps the old one.
        constexpr u32 kMask = TVIF_HANDLE | TVIF_STATE | TVIF_PARAM;
        const u64 r = notify_tv(TVN_SINGLEEXPAND, action, old, kMask, h, kMask);
        const bool ctrl = s.m_key_state && (s.m_key_state(VK_CONTROL) & 0x8000) != 0;
        bool collapse_old = old && !(r & TVNRET_SKIPOLD) && !ctrl;
        if (collapse_old) {
            // An ancestor of the new item stays open.
            collapse_old = with([&](TreeModel& md) { return !is_descendant(md, h, old); });
        }
        if (collapse_old) (void)expand(old, TVE_COLLAPSE, false);
        if (!(r & TVNRET_SKIPNEW)) (void)expand(h, TVE_EXPAND, false);
    }

    // ---- Deletion -----------------------------------------------------------
    void delete_subtree(u64 h, bool destroying) {
        std::vector<u64> children;
        TreeItem item;
        if (!with([&](TreeModel& md) {
                if (auto* it = md.find(h)) { children = it->children; item = *it; return true; }
                return false;
            }))
            return;
        for (u64 c : children) delete_subtree(c, destroying);
        // TVN_DELETEITEM: itemOld {TVIF_HANDLE | TVIF_PARAM, hItem, lParam}.
        (void)notify_tv(TVN_DELETEITEMW, 0, h, TVIF_HANDLE | TVIF_PARAM, 0, 0, {0, 0}, &item);
        with([&](TreeModel& md) {
            unlink(md, h);
            TreeItem* parent = item.parent ? md.find(item.parent) : nullptr;
            if (parent && parent->children.empty() && parent->children_flag == I_CHILDRENAUTO)
                parent->state &= ~TVIS_EXPANDED;
            md.items.erase(h);
            if (md.drop == h) md.drop = 0;
            if (md.hot == h) md.hot = 0;
            if (md.insert_mark == h) md.insert_mark = 0;
            if (md.tip_item == h) md.tip_item = 0;
            if (md.press_item == h) md.press_item = 0;
            return 0;
        });
        (void)destroying;
    }
    /// TVM_DELETEITEM of one item: children first, then a deleted caret moves
    /// to the next sibling, else the previous one, else the parent.
    void delete_item(u64 h, bool destroying) {
        u64 caret = 0, next = 0, prev = 0, parent = 0;
        bool caret_inside = false;
        TreeItem caret_item;
        if (!with([&](TreeModel& md) {
                const TreeItem* it = md.find(h);
                if (!it) return false;
                parent = it->parent;
                const auto& sib = siblings_of(md, h);
                auto pos = std::find(sib.begin(), sib.end(), h);
                if (pos != sib.end() && pos + 1 != sib.end()) next = *(pos + 1);
                if (pos != sib.end() && pos != sib.begin()) prev = *(pos - 1);
                caret = md.caret;
                caret_inside = caret != 0 && (caret == h || is_descendant(md, caret, h));
                if (caret_inside) {
                    // The caret's state as it will be when its subtree is gone.
                    if (auto* c = md.find(caret)) caret_item = *c;
                }
                if (md.edit_item != 0 && (md.edit_item == h || is_descendant(md, md.edit_item, h))) md.edit_item = 0;
                return true;
            }))
            return;
        if (caret_inside) with([&](TreeModel& md) { md.caret = 0; return 0; });
        delete_subtree(h, destroying);
        if (caret_inside) {
            // Its children went first: an automatic parent is no longer
            // expanded (treeview_probe "delete a": old=42).
            if (!caret_item.children.empty() && caret_item.children_flag == I_CHILDRENAUTO)
                caret_item.state &= ~TVIS_EXPANDED;
            const u32 old_state = caret_item.state;
            (void)notify_item_change(true, caret, old_state & ~TVIS_SELECTED, old_state, caret_item.lparam);
            (void)notify_item_change(false, caret, old_state & ~TVIS_SELECTED, old_state, caret_item.lparam);
            if (!destroying) {
                const u64 target = next ? next : prev ? prev : parent;
                if (target) (void)select(target, TVC_UNKNOWN);
            }
        }
    }
    void delete_all(bool destroying) {
        for (;;) {
            u64 first = with([](TreeModel& md) { return md.roots.empty() ? u64{0} : md.roots.front(); });
            if (first == 0) break;
            delete_item(first, destroying);
        }
        with([](TreeModel& md) { md.top = 0; md.hscroll = 0; return 0; });
    }

    // ---- Check boxes ----------------------------------------------------------
    bool checkboxes(const TreeModel& md) { return (style() & TVS_CHECKBOXES) || (md.ex_style & TVS_EX_CHECKBOXES); }
    /// The control's own check box state image list (treeview_probe:
    /// blank, unchecked, checked, then partial, dimmed, exclusion for the
    /// TVS_EX_* bits set; 13 x 13), drawn by the host's check box renderer.
    u64 build_checkbox_list(u32 ex) {
        auto& svc = s.m_image_list_services;
        if (!svc.create || !svc.add_rgba) return 0;
        const i32 n = kCheckBoxSize;
        const u32 list = svc.create(n, n, ILC_COLOR32 | ILC_MASK);
        if (!list) return 0;
        const u32 window = sys_colors::get(COLOR_WINDOW);
        auto add = [&](int kind) {
            // kind: 0 blank, 1 unchecked, 2 checked, 3 partial, 4 dimmed, 5 exclusion
            std::vector<u8> rgba(static_cast<usize>(n) * n * 4, 0);
            if (kind != 0) {
                windowing::BitmapHost::ButtonGlyph g;
                g.checked = kind == 2 || kind == 3 || kind == 4;
                g.mixed = kind == 3;
                g.enabled = kind != 4;
                if (!static_cast<windowing::BitmapHost&>(s.m_bridge).render_button_glyph(g, n, n, rgba)) rgba.assign(rgba.size(), 0);
                if (kind == 5) {
                    // An X across the box (the exclusion mark).
                    for (i32 i = 3; i < n - 3; ++i) {
                        for (i32 p : {i * n + i, i * n + (n - 1 - i)}) {
                            rgba[static_cast<usize>(p) * 4 + 0] = 0xC0;
                            rgba[static_cast<usize>(p) * 4 + 1] = 0x20;
                            rgba[static_cast<usize>(p) * 4 + 2] = 0x20;
                            rgba[static_cast<usize>(p) * 4 + 3] = 0xFF;
                        }
                    }
                }
            }
            // The store keeps no per-pixel alpha: blend over the window
            // color and mask the fully transparent pixels.
            std::vector<u8> mask(static_cast<usize>(n) * n, 0);
            for (usize p = 0; p < mask.size(); ++p) {
                const u32 a = rgba[p * 4 + 3];
                mask[p] = a < 8 ? 1 : 0;
                const u32 bg[3] = {window & 0xFF, (window >> 8) & 0xFF, (window >> 16) & 0xFF};
                for (int c = 0; c < 3; ++c)
                    rgba[p * 4 + c] = static_cast<u8>((rgba[p * 4 + c] * a + bg[c] * (255 - a)) / 255);
                rgba[p * 4 + 3] = 255;
            }
            (void)svc.add_rgba(list, n, n, rgba, mask);
        };
        add(0);
        add(1);
        add(2);
        if (ex & TVS_EX_PARTIALCHECKBOXES) add(3);
        if (ex & TVS_EX_DIMMEDCHECKBOXES) add(4);
        if (ex & TVS_EX_EXCLUSIONCHECKBOXES) add(5);
        return list;
    }
    void install_checkbox_list() {
        const u32 ex = with([](TreeModel& md) { return md.ex_style; });
        const u64 list = build_checkbox_list(ex);
        std::vector<u64> needing;
        with([&](TreeModel& md) {
            md.checkbox_list_due = false;
            if (list) {
                md.own_state_list = list;
                md.image_lists[1] = list;
            }
            for (auto& [h, it] : md.items)
                if (((it.state >> 12) & 0xF) == 0) needing.push_back(h);
            return 0;
        });
        for (u64 h : needing) (void)set_state(h, 0x1000, TVIS_STATEIMAGEMASK, false);
        changed_layout();
    }
    void toggle_check(u64 h) {
        u32 state = 0;
        if (!with([&](TreeModel& md) { if (auto* it = md.find(h)) { state = it->state; return true; } return false; })) return;
        const u32 old_index = (state >> 12) & 0xF;
        const u32 new_index = toggled_check(old_index);
        ScratchFrame frame;
        const u32 hdr = nmhdr_size(x64);
        const GuestAddr nm = scratch_alloc(m, x64 ? 40 : 24);
        if (nm == 0) return;
        write_ptr(m, nm + hdr, h);
        (void)m.write_u32(nm + (x64 ? 32 : 16), old_index);
        (void)m.write_u32(nm + (x64 ? 36 : 20), new_index);
        if (notify(nm, NM_TVSTATEIMAGECHANGING) != 0) return;
        (void)set_state(h, new_index << 12, TVIS_STATEIMAGEMASK);
    }

    // ---- Insertion ----------------------------------------------------------
    u64 insert(GuestAddr p, bool ansi) {
        if (p == 0) return 0;
        const u32 P = x64 ? 8 : 4;
        const u64 parent = handle_arg(read_ptr(m, p));
        const u64 after = read_ptr(m, p + P);
        const GuestAddr it = p + 2 * P;
        const u32 mask = m.read_u32(it + L.mask).value_or(0);
        TreeItem item;
        if (mask & TVIF_TEXT) {
            const u64 t = read_ptr(m, it + L.text);
            if (is_text_callback(m, t)) item.text.reset();
            else {
                std::u16string str;
                if (!read_text(m, static_cast<GuestAddr>(t), ansi, str)) return 0;
                item.text = std::move(str);
            }
        }
        if (mask & TVIF_IMAGE) item.image = static_cast<i32>(m.read_u32(it + L.image).value_or(0));
        if (mask & TVIF_SELECTEDIMAGE) item.selected_image = static_cast<i32>(m.read_u32(it + L.selected).value_or(0));
        if (mask & TVIF_CHILDREN) item.children_flag = static_cast<i32>(m.read_u32(it + L.children).value_or(0));
        if (mask & TVIF_PARAM) item.lparam = read_ptr(m, it + L.lparam);
        if (mask & TVIF_INTEGRAL) item.integral = std::max(1, static_cast<i32>(m.read_u32(it + L.integral).value_or(1)));
        if (mask & TVIF_STATEEX) item.state_ex = m.read_u32(it + L.state_ex).value_or(0);
        if (mask & TVIF_EXPANDEDIMAGE) item.expanded_image = static_cast<i32>(m.read_u32(it + L.expanded).value_or(0));
        u32 state_mask = 0, state = 0;
        if (mask & TVIF_STATE) {
            state = m.read_u32(it + L.state).value_or(0);
            state_mask = m.read_u32(it + L.state_mask).value_or(0);
        }
        // TVI_SORT: before the first sibling whose label sorts after the new
        // one (treeview_probe "insert": Bilberry before a first Cherry).
        u64 sort_after = 0;
        bool sort_first = false;
        if (after == sp.sort) {
            std::vector<u64> sib;
            with([&](TreeModel& md) {
                if (parent == 0) sib = md.roots;
                else if (auto* pi = md.find(parent)) sib = pi->children;
                return 0;
            });
            const std::u16string mine = item.text ? *item.text : std::u16string{};
            u64 prev = 0;
            sort_first = true;
            for (u64 h : sib) {
                TreeItem other;
                if (!with([&](TreeModel& md) { if (auto* o = md.find(h)) { other = *o; return true; } return false; }))
                    continue;
                if (compare_text(label(other), mine) > 0) break;
                prev = h;
                sort_first = false;
            }
            sort_after = prev;
        }
        const bool checkbox_style = (style() & TVS_CHECKBOXES) != 0;
        return with([&](TreeModel& md) -> u64 {
            if (parent != 0 && !md.find(parent)) return 0;
            const u64 h = g_next_handle.fetch_add(0x20);
            item.handle = h;
            item.parent = parent;
            item.accid = md.next_accid++;
            item.state = state & state_mask;
            if ((checkbox_style || (md.ex_style & TVS_EX_CHECKBOXES)) && !(state_mask & TVIS_STATEIMAGEMASK))
                item.state |= 0x1000;
            md.items.emplace(h, std::move(item));
            if (after == sp.sort) link(md, h, parent, sort_after, sort_first);
            else if (after == sp.first) link(md, h, parent, 0, true);
            else link(md, h, parent, after == sp.last ? 0 : after, false);
            return h;
        });
    }

    // ---- TVITEM get / set ------------------------------------------------------
    u64 get_item(GuestAddr p, bool ansi) {
        if (p == 0) return 0;
        const u64 h = read_ptr(m, p + L.item);
        TreeItem item;
        if (!with([&](TreeModel& md) { if (auto* it = md.find(h)) { item = *it; return true; } return false; })) return 0;
        const u32 mask = m.read_u32(p + L.mask).value_or(0);
        u32 callbacks = 0;
        if ((mask & TVIF_TEXT) && !item.text) callbacks |= TVIF_TEXT;
        if ((mask & TVIF_IMAGE) && item.image == I_IMAGECALLBACK) callbacks |= TVIF_IMAGE;
        if ((mask & TVIF_SELECTEDIMAGE) && item.selected_image == I_IMAGECALLBACK) callbacks |= TVIF_SELECTEDIMAGE;
        if ((mask & TVIF_CHILDREN) && item.children_flag == I_CHILDRENCALLBACK) callbacks |= TVIF_CHILDREN;
        DispInfo d;
        GuestAddr returned_text = 0;
        const GuestAddr buf = static_cast<GuestAddr>(read_ptr(m, p + L.text));
        const i32 cch = static_cast<i32>(m.read_u32(p + L.cch).value_or(0));
        if (callbacks) d = dispinfo(h, callbacks, (callbacks & TVIF_TEXT) ? buf : 0, cch, &returned_text);
        if (mask & TVIF_TEXT) {
            if (item.text) write_text(m, buf, cch, *item.text, ansi);
            else if (returned_text != buf) {
                // The parent pointed pszText at its own buffer.
                write_ptr(m, p + L.text, returned_text);
            } else if (ansi != !unicode()) {
                write_text(m, buf, cch, d.text, ansi);
            }
        }
        if (mask & TVIF_IMAGE) (void)m.write_u32(p + L.image, static_cast<u32>((callbacks & TVIF_IMAGE) ? d.image : item.image));
        if (mask & TVIF_SELECTEDIMAGE)
            (void)m.write_u32(p + L.selected, static_cast<u32>((callbacks & TVIF_SELECTEDIMAGE) ? d.selected : item.selected_image));
        // TVIF_STATE writes the whole state (treeview_probe "getitem":
        // stateMask TVIS_BOLD returned state=2112).
        if (mask & TVIF_STATE) (void)m.write_u32(p + L.state, item.state);
        if (mask & TVIF_PARAM) write_ptr(m, p + L.lparam, item.lparam);
        if (mask & TVIF_CHILDREN) {
            const i32 c = (callbacks & TVIF_CHILDREN) ? d.children : (has_children(item) ? 1 : 0);
            (void)m.write_u32(p + L.children, static_cast<u32>(c));
        }
        if (mask & TVIF_INTEGRAL) (void)m.write_u32(p + L.integral, static_cast<u32>(item.integral));
        if (mask & TVIF_STATEEX) (void)m.write_u32(p + L.state_ex, item.state_ex);
        if (mask & TVIF_EXPANDEDIMAGE) (void)m.write_u32(p + L.expanded, static_cast<u32>(item.expanded_image));
        return 1;
    }
    u64 set_item(GuestAddr p, bool ansi) {
        if (p == 0) return 0;
        const u64 h = read_ptr(m, p + L.item);
        if (!with([&](TreeModel& md) { return md.find(h) != nullptr; })) return 0;
        const u32 mask = m.read_u32(p + L.mask).value_or(0);
        std::optional<std::optional<std::u16string>> text;
        if (mask & TVIF_TEXT) {
            const u64 t = read_ptr(m, p + L.text);
            if (is_text_callback(m, t)) text = std::optional<std::u16string>{};
            else {
                std::u16string str;
                if (!read_text(m, static_cast<GuestAddr>(t), ansi, str)) return 0;
                text = std::optional<std::u16string>{std::move(str)};
            }
        }
        const i32 image = static_cast<i32>(m.read_u32(p + L.image).value_or(0));
        const i32 selected = static_cast<i32>(m.read_u32(p + L.selected).value_or(0));
        const i32 children = static_cast<i32>(m.read_u32(p + L.children).value_or(0));
        const u64 lparam = read_ptr(m, p + L.lparam);
        const i32 integral = (mask & TVIF_INTEGRAL) ? static_cast<i32>(m.read_u32(p + L.integral).value_or(1)) : 1;
        const u32 state_ex = (mask & TVIF_STATEEX) ? m.read_u32(p + L.state_ex).value_or(0) : 0;
        const i32 expanded_image = (mask & TVIF_EXPANDEDIMAGE) ? static_cast<i32>(m.read_u32(p + L.expanded).value_or(0)) : 0;
        with([&](TreeModel& md) {
            if (auto* it = md.find(h)) {
                if (text) it->text = *text;
                if (mask & TVIF_IMAGE) it->image = image;
                if (mask & TVIF_SELECTEDIMAGE) it->selected_image = selected;
                if (mask & TVIF_CHILDREN) it->children_flag = children;
                if (mask & TVIF_PARAM) it->lparam = lparam;
                if (mask & TVIF_INTEGRAL) it->integral = std::max(1, integral);
                if (mask & TVIF_STATEEX) it->state_ex = state_ex;
                if (mask & TVIF_EXPANDEDIMAGE) it->expanded_image = expanded_image;
            }
            return 0;
        });
        if (mask & TVIF_STATE) {
            const u32 state = m.read_u32(p + L.state).value_or(0);
            const u32 smask = m.read_u32(p + L.state_mask).value_or(0);
            (void)set_state(h, state, smask);
        }
        changed_layout();
        return 1;
    }

    // ---- Geometry queries -------------------------------------------------------
    struct ItemBox {
        bool shown = false;
        i32 top = 0, bottom = 0;
        Columns cols;
        i32 level = 0;
    };
    ItemBox box_of(u64 h) {
        ItemBox b;
        TreeModel md = copy();
        const auto rows = shown_rows(md);
        const i32 ih = std::max(1, item_height(md));
        const LayoutParams p = layout(md);
        const u32 st = style();
        for (const auto& r : rows) {
            if (r.item != h) continue;
            const TreeItem* it = md.find(h);
            if (!it) break;
            const bool button = (st & TVS_HASBUTTONS) && has_children(*it) && (r.level > 0 || (st & TVS_LINESATROOT));
            b.cols = columns(p, r.level, button, text_width_of(font_of(md), label(*it), (it->state & TVIS_BOLD) != 0));
            b.shown = true;
            b.top = (r.row - md.top) * ih;
            b.bottom = b.top + r.rows * ih;
            b.level = r.level;
            const i32 dx = -md.hscroll;
            for (i32* v : {&b.cols.indent_end, &b.cols.button_left, &b.cols.button_right, &b.cols.state_left,
                           &b.cols.state_right, &b.cols.image_left, &b.cols.image_right, &b.cols.text_left,
                           &b.cols.text_right})
                *v += dx;
            break;
        }
        return b;
    }
    HitTest hit(i32 x, i32 y) {
        TreeModel md = copy();
        const auto rows = shown_rows(md);
        const LayoutParams p = layout(md);
        const u64 font = font_of(md);
        auto width = [&](u64 h) {
            const TreeItem* it = md.find(h);
            return it ? text_width_of(font, label(*it), (it->state & TVIS_BOLD) != 0) : 0;
        };
        return hit_test(md, rows, p, std::max(1, item_height(md)), cw(), ch(), x, y, width);
    }

    // ---- Painting ---------------------------------------------------------------
    u64 custom_draw(u32 stage, u64 hdc, const windowing::Rect& rc, u64 spec, u32 state, u64 lparam, u32& text,
                    u32& bk, i32 level) {
        ScratchFrame frame;
        const GuestAddr nm = scratch_alloc(m, x64 ? 96 : 60);
        if (nm == 0) return 0;
        const u32 b = nmhdr_size(x64);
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
        const u32 colors = x64 ? 80 : 48;
        (void)m.write_u32(nm + colors, text);
        (void)m.write_u32(nm + colors + 4, bk);
        (void)m.write_u32(nm + colors + 8, static_cast<u32>(level));
        const u64 ret = notify(nm, NM_CUSTOMDRAW);
        text = m.read_u32(nm + colors).value_or(text);
        bk = m.read_u32(nm + colors + 4).value_or(bk);
        return ret;
    }

    void draw_image(u32 dc, u64 list, i32 index, i32 x, i32 y_top, i32 row_h) {
        auto& svc = s.m_image_list_services;
        if (!list || index < 0 || !svc.display_rgba || !s.m_gdi_manager) return;
        auto& gdi = *s.m_gdi_manager;
        std::vector<u8> rgba;
        i32 w = 0, h = 0;
        if (!svc.display_rgba(static_cast<u32>(list), index, rgba, w, h) || w <= 0 || h <= 0 ||
            static_cast<i32>(rgba.size()) < w * h * 4)
            return;
        const u32 bmp = gdi.create_bitmap_from_rgba(w, h, rgba);
        const u32 mem = gdi.create_compatible_dc(dc);
        if (bmp && mem) {
            const u32 old = gdi.select_object(mem, bmp);
            (void)gdi.alpha_blend(dc, x, y_top + (row_h - h) / 2, w, h, mem, 0, 0, w, h, 255, true);
            if (old) (void)gdi.select_object(mem, old);
        }
        if (mem) (void)gdi.delete_dc(mem);
        if (bmp) (void)gdi.delete_object(bmp);
    }

    void draw_chevron(u32 dc, i32 cx, i32 cy, bool open, u32 color) {
        auto& gdi = *s.m_gdi_manager;
        // A macOS disclosure chevron: two 2-pixel strokes, 4 x 7 (closed,
        // pointing right) or 7 x 4 (open, pointing down).
        for (i32 i = 0; i < 4; ++i) {
            if (open) {
                (void)gdi.fill_rect_gdi(dc, cx - 3 + i, cy - 2 + i, cx - 1 + i, cy - 1 + i, color);
                (void)gdi.fill_rect_gdi(dc, cx + 2 - i, cy - 2 + i, cx + 4 - i, cy - 1 + i, color);
            } else {
                (void)gdi.fill_rect_gdi(dc, cx - 2 + i, cy - 3 + i, cx - 1 + i, cy - 1 + i, color);
                (void)gdi.fill_rect_gdi(dc, cx - 2 + i, cy + 2 - i, cx - 1 + i, cy + 4 - i, color);
            }
        }
    }

    void fill_rounded(u32 dc, i32 l, i32 t, i32 r, i32 b, u32 color) {
        auto& gdi = *s.m_gdi_manager;
        if (r - l < 4 || b - t < 4) {
            (void)gdi.fill_rect_gdi(dc, l, t, r, b, color);
            return;
        }
        (void)gdi.fill_rect_gdi(dc, l + 2, t, r - 2, b, color);
        (void)gdi.fill_rect_gdi(dc, l, t + 2, l + 2, b - 2, color);
        (void)gdi.fill_rect_gdi(dc, r - 2, t + 2, r, b - 2, color);
        (void)gdi.fill_rect_gdi(dc, l + 1, t + 1, l + 2, t + 2, color);
        (void)gdi.fill_rect_gdi(dc, r - 2, t + 1, r - 1, t + 2, color);
        (void)gdi.fill_rect_gdi(dc, l + 1, b - 2, l + 2, b - 1, color);
        (void)gdi.fill_rect_gdi(dc, r - 2, b - 2, r - 1, b - 1, color);
    }

    void paint(u64 hdc, const windowing::Rect& rc_paint) {
        auto* w = win();
        if (!w || !s.m_gdi_manager || hdc == 0) return;
        if (with([](TreeModel& md) { return md.checkbox_list_due; })) install_checkbox_list();
        TreeModel md = copy();
        const u32 st = style();
        const i32 width = cw(), height = ch();
        const auto rows = shown_rows(md);
        const i32 ih = std::max(1, item_height(md));
        const LayoutParams p = layout(md);
        const u64 font = font_of(md);
        if (windowing::diag::win_diag())
            std::fprintf(stderr, "[tv] paint hwnd=0x%x client=%dx%d item_height=%d font_tm=%d rows=%zu state_cx=%d image_cx=%d\n",
                         hwnd, width, height, ih, md.font_height, rows.size(), p.state_cx, p.image_cx);
        const bool focused = s.m_focus_query && s.m_focus_query() == hwnd;
        const bool enabled = !(w->style & WS_DISABLED_);
        auto& gdi = *s.m_gdi_manager;
        const u32 dc = static_cast<u32>(hdc);
        const u32 old_font = font ? gdi.select_object(dc, static_cast<u32>(font)) : 0;
        const i32 old_mode = gdi.set_bk_mode(dc, static_cast<i32>(TRANSPARENT_BK));
        const u32 window_bk = md.bk_color == CLR_NONE ? sys_colors::get(COLOR_WINDOW) : md.bk_color;
        const u32 window_text = md.text_color == CLR_NONE ? sys_colors::get(COLOR_WINDOWTEXT) : md.text_color;
        const u32 old_color = gdi.set_text_color(dc, window_text);
        u32 t0 = 0, b0 = 0;
        const u64 pre = custom_draw(CDDS_PREPAINT, hdc, rc_paint, 0, 0, 0, t0, b0, 0);
        if (!win()) return;
        if (!(pre & CDRF_SKIPDEFAULT)) {
            (void)gdi.fill_rect_gdi(dc, 0, 0, width, height, window_bk);
            const i32 dx = -md.hscroll;
            u32 bold_font = 0;
            for (const auto& r : rows) {
                const i32 y = (r.row - md.top) * ih;
                const i32 h = r.rows * ih;
                if (y + h <= 0) continue;
                if (y >= height) break;
                const TreeItem* item = md.find(r.item);
                if (!item) continue;
                const bool button = (st & TVS_HASBUTTONS) && has_children(*item) && (r.level > 0 || (st & TVS_LINESATROOT));
                const bool bold = (item->state & TVIS_BOLD) != 0;
                const std::u16string text = label(*item);
                const Columns c = columns(p, r.level, button, text_width_of(font, text, bold));
                const bool selected = (item->state & TVIS_SELECTED) != 0;
                const bool dropped = md.drop == r.item || (item->state & TVIS_DROPHILITED);
                const bool shows_selection = selected && (focused || (st & TVS_SHOWSELALWAYS));
                const bool disabled = !enabled || (item->state_ex & TVIS_EX_DISABLED);
                u32 state = 0;
                if (shows_selection) state |= CDIS_SELECTED;
                if (focused && md.caret == r.item) state |= CDIS_FOCUS;
                if ((st & TVS_TRACKSELECT) && md.hot == r.item) state |= CDIS_HOT;
                if (disabled) state |= CDIS_DISABLED;
                const bool accent = (shows_selection && focused) || dropped;
                u32 text_color = disabled ? sys_colors::get(COLOR_GRAYTEXT)
                                 : accent ? sys_colors::get(COLOR_HIGHLIGHTTEXT)
                                 : (item->state & TVIS_CUT) ? sys_colors::get(COLOR_GRAYTEXT) : window_text;
                u32 bk_color = accent ? sys_colors::get(COLOR_HIGHLIGHT) : shows_selection ? kInactiveSelection : window_bk;
                const windowing::Rect row_rc{0, y, width, y + h};
                u64 item_ret = 0;
                u32 cd_text = text_color, cd_bk = bk_color;
                if (pre & CDRF_NOTIFYITEMDRAW) {
                    item_ret = custom_draw(CDDS_ITEM | CDDS_PREPAINT, hdc, row_rc, r.item, state, item->lparam, cd_text,
                                           cd_bk, r.level);
                    if (!win()) return;
                    text_color = cd_text;
                    bk_color = cd_bk;
                }
                if (!(item_ret & CDRF_SKIPDEFAULT)) {
                    // A background other than the window's: the selection, a
                    // drop target, or a custom draw clrTextBk.
                    if (bk_color != window_bk) {
                        if (st & TVS_FULLROWSELECT) fill_rounded(dc, 2, y, width - 2, y + h, bk_color);
                        else fill_rounded(dc, c.text_left + dx, y, c.text_right + dx, y + h, bk_color);
                    }
                    if (c.button_right > c.button_left) {
                        const bool open = (item->state & TVIS_EXPANDED) != 0;
                        draw_chevron(dc, (c.button_left + c.button_right) / 2 + dx, y + ih / 2, open, kChevron);
                    }
                    const u32 state_index = (item->state >> 12) & 0xF;
                    if (c.state_right > c.state_left && state_index)
                        draw_image(dc, md.image_lists[1], static_cast<i32>(state_index), c.state_left + dx, y, ih);
                    if (c.image_right > c.image_left && !(item_ret & TVCDRF_NOIMAGES)) {
                        i32 index = selected ? item->selected_image : item->image;
                        if ((item->state & TVIS_EXPANDED) && item->expanded_image != I_IMAGENONE && !selected)
                            index = item->expanded_image;
                        if (index == I_IMAGECALLBACK) {
                            const auto d = dispinfo(r.item, selected ? TVIF_SELECTEDIMAGE : TVIF_IMAGE);
                            index = selected ? d.selected : d.image;
                        }
                        if (index != I_IMAGENONE) draw_image(dc, md.image_lists[0], index, c.image_left + dx, y, ih);
                        if (item->state & TVIS_OVERLAYMASK)
                            unimplemented("SysTreeView32: overlay images (TVIS_OVERLAYMASK; ImageList_SetOverlayImage mapping)");
                    }
                    if (!text.empty()) {
                        if (bold && !bold_font) bold_font = make_bold(font);
                        const u32 prev_font = bold && bold_font ? gdi.select_object(dc, bold_font) : 0;
                        (void)gdi.set_text_color(dc, (st & TVS_TRACKSELECT) && md.hot == r.item && !accent
                                                         ? sys_colors::get(COLOR_HOTLIGHT)
                                                         : text_color);
                        i32 l = c.text_left + dx + 2, t = y, rr = c.text_right + dx, bb = y + ih;
                        (void)gdi.draw_text_ex(dc, text, l, t, rr, bb, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX, nullptr);
                        if ((st & TVS_TRACKSELECT) && md.hot == r.item)
                            (void)gdi.fill_rect_gdi(dc, c.text_left + dx + 2, y + ih - 3, c.text_right + dx - 2, y + ih - 2,
                                                    sys_colors::get(COLOR_HOTLIGHT));
                        if (prev_font) (void)gdi.select_object(dc, prev_font);
                    }
                    if (md.insert_mark == r.item) {
                        const i32 my = md.insert_mark_after ? y + h - 1 : y;
                        const u32 mc = md.insert_mark_color == CLR_DEFAULT ? kInsertMark : md.insert_mark_color;
                        (void)gdi.fill_rect_gdi(dc, c.text_left + dx, my - 1, width, my + 1, mc);
                    }
                }
                if ((pre & CDRF_NOTIFYITEMDRAW) && (item_ret & CDRF_NOTIFYPOSTPAINT)) {
                    (void)custom_draw(CDDS_ITEM | CDDS_POSTPAINT, hdc, row_rc, r.item, state, item->lparam, cd_text, cd_bk,
                                      r.level);
                    if (!win()) return;
                }
                (void)CDRF_NEWFONT;
            }
            if (bold_font) (void)gdi.delete_object(bold_font);
            if (pre & CDRF_NOTIFYPOSTPAINT) {
                u32 t1 = 0, b1 = 0;
                (void)custom_draw(CDDS_POSTPAINT, hdc, rc_paint, 0, 0, 0, t1, b1, 0);
            }
        }
        if (!win()) return;
        (void)gdi.set_text_color(dc, old_color);
        (void)gdi.set_bk_mode(dc, old_mode);
        if (old_font) (void)gdi.select_object(dc, old_font);
        if (md.ex_style & TVS_EX_MULTISELECT) unimplemented("SysTreeView32: TVS_EX_MULTISELECT");
    }

    // ---- Tooltips -------------------------------------------------------------
    void hide_tip() {
        const bool shown = with([](TreeModel& md) { const bool v = md.tip_item != 0; md.tip_item = 0; return v; });
        if (shown) s.m_bridge.hide_tooltip(hwnd);
    }
    void show_tip(u64 h, bool force) {
        const u32 st = style();
        if ((st & TVS_NOTOOLTIPS) && !force) return;
        TreeItem item;
        if (!with([&](TreeModel& md) { if (auto* it = md.find(h)) { item = *it; return true; } return false; })) return;
        const ItemBox b = box_of(h);
        if (!b.shown) return;
        std::u16string tip;
        if (st & TVS_INFOTIP) {
            // TVN_GETINFOTIP {pszText, cchTextMax, hItem, lParam}.
            ScratchFrame frame;
            const GuestAddr nm = scratch_alloc(m, (x64 ? 56 : 28) + kInfoTipSize * 2);
            if (nm != 0) {
                const GuestAddr buf = nm + (x64 ? 56 : 28);
                const u32 hdr = nmhdr_size(x64);
                const bool w = unicode();
                write_text(m, buf, kInfoTipSize, label(item), !w);
                write_ptr(m, nm + hdr, buf);
                (void)m.write_u32(nm + hdr + (x64 ? 8 : 4), static_cast<u32>(kInfoTipSize));
                write_ptr(m, nm + (x64 ? 40 : 20), h);
                write_ptr(m, nm + (x64 ? 48 : 24), item.lparam);
                (void)notify(nm, w ? TVN_GETINFOTIPW : TVN_GETINFOTIPA);
                (void)read_text(m, static_cast<GuestAddr>(read_ptr(m, nm + hdr)), !w, tip);
            }
        } else if (b.cols.text_right > cw() || b.cols.text_left < 0 || force) {
            tip = label(item);  // a label the client area cuts off
        }
        if (tip.empty()) return;
        with([&](TreeModel& md) { md.tip_item = h; return 0; });
        const auto origin = client_origin_to_desktop(s.m_hwnd_mgr, hwnd);
        s.m_bridge.show_tooltip(hwnd, to_wide(tip), origin.x + b.cols.text_left, origin.y + b.bottom + 2);
    }

    // ---- Label editing ----------------------------------------------------------
    u64 edit_label(u64 h) {
        if (!(style() & TVS_EDITLABELS)) return 0;  // treeview_probe "editlabel": NULL without the style
        if (!with([&](TreeModel& md) { return md.find(h) != nullptr; })) return 0;
        (void)end_edit(false);
        (void)select(h, TVC_UNKNOWN);
        TreeItem item;
        if (!with([&](TreeModel& md) { if (auto* it = md.find(h)) { item = *it; return true; } return false; })) return 0;
        const std::u16string text = label(item);
        {
            ScratchFrame frame;
            const u32 hdr = nmhdr_size(x64);
            const GuestAddr nm = scratch_alloc(m, hdr + L.size + 16 + static_cast<u32>(text.size() + 1) * 2);
            if (nm == 0) return 0;
            const GuestAddr it = nm + hdr, buf = it + L.size + 16;
            const bool w = unicode();
            write_text(m, buf, static_cast<i32>(text.size() + 1), text, !w);
            write_item(it, &item, TVIF_HANDLE | TVIF_STATE | TVIF_PARAM | TVIF_TEXT);
            write_ptr(m, it + L.text, buf);
            if (notify(nm, w ? TVN_BEGINLABELEDITW : TVN_BEGINLABELEDITA) != 0) return 0;
        }
        if (!s.m_create_window_hook) {
            unimplemented("SysTreeView32: label edit control (no window creation hook)");
            return 0;
        }
        const ItemBox b = box_of(h);
        const i32 left = std::max(0, b.cols.text_left), right = std::max(left + 40, std::min(cw(), b.cols.text_right + 40));
        const windowing::HWND edit = s.m_create_window_hook(&m, 0, L"Edit", to_wide(text),
                                                            WS_CHILD_ | WS_VISIBLE_ | WS_BORDER_ | ES_AUTOHSCROLL_, left,
                                                            b.top, right - left, b.bottom - b.top, hwnd, 0);
        if (!edit) return 0;
        const u64 font = with([&](TreeModel& md) {
            md.edit = edit;
            md.edit_item = h;
            return font_of(md);
        });
        {
            std::lock_guard lock(s.m_control_state_mutex);
            s.m_treeview_edit_owner[edit] = hwnd;
        }
        if (font) (void)s.send_message(edit, WM_SETFONT_, font, 0);
        (void)s.send_message(edit, EM_SETSEL_, 0, static_cast<u64>(-1));
        if (s.m_focus_hook) s.m_focus_hook(edit);
        return edit;
    }
    u64 end_edit(bool cancel) {
        windowing::HWND edit = 0;
        u64 h = 0;
        with([&](TreeModel& md) {
            edit = md.edit;
            h = md.edit_item;
            md.edit = 0;
            md.edit_item = 0;
            return 0;
        });
        if (!edit) return 1;  // treeview_probe "endeditlabelnow": 1 with nothing to end
        {
            std::lock_guard lock(s.m_control_state_mutex);
            s.m_treeview_edit_owner.erase(edit);
        }
        std::u16string text;
        if (auto* ew = s.window_data(edit)) text = to_u16(ew->title);
        TreeItem item;
        const bool exists = h && with([&](TreeModel& md) { if (auto* it = md.find(h)) { item = *it; return true; } return false; });
        if (exists) {
            ScratchFrame frame;
            const u32 hdr = nmhdr_size(x64);
            const GuestAddr nm = scratch_alloc(m, hdr + L.size + 16 + static_cast<u32>(text.size() + 1) * 2);
            if (nm != 0) {
                const GuestAddr it = nm + hdr, buf = it + L.size + 16;
                const bool w = unicode();
                write_item(it, &item, TVIF_HANDLE | TVIF_STATE | TVIF_PARAM | TVIF_TEXT);
                if (cancel) write_ptr(m, it + L.text, 0);
                else {
                    write_text(m, buf, static_cast<i32>(text.size() + 1), text, !w);
                    write_ptr(m, it + L.text, buf);
                    (void)m.write_u32(it + L.cch, static_cast<u32>(text.size() + 1));
                }
                // TRUE accepts the new label (Learn TVN_ENDLABELEDIT).
                if (notify(nm, w ? TVN_ENDLABELEDITW : TVN_ENDLABELEDITA) != 0 && !cancel) {
                    with([&](TreeModel& md) { if (auto* t = md.find(h)) t->text = text; return 0; });
                }
            }
        }
        if (s.m_destroy_window_hook) s.m_destroy_window_hook(edit);
        if (s.m_focus_hook && s.window_data(hwnd)) s.m_focus_hook(hwnd);
        changed_layout();
        return 1;
    }

    // ---- Drag image -----------------------------------------------------------------
    u64 create_drag_image(u64 h) {
        TreeModel md = copy();
        const TreeItem* item = md.find(h);
        // Learn TVM_CREATEDRAGIMAGE: needs a normal image list
        // (treeview_probe "dragimage_nonnull=0" without one).
        if (!item || !md.image_lists[0] || !s.m_gdi_manager || !s.m_image_list_services.create ||
            !s.m_image_list_services.add_rgba)
            return 0;
        auto& gdi = *s.m_gdi_manager;
        const u64 font = font_of(md);
        const std::u16string text = label(*item);
        const i32 icx = image_cx(md.image_lists[0]);
        const i32 ih = std::max(1, item_height(md));
        const i32 tw = text_width_of(font, text, (item->state & TVIS_BOLD) != 0);
        const i32 width = icx + kImageGap + tw + kLabelPad;
        std::vector<u8> blank(static_cast<usize>(width) * ih * 4, 0xFF);
        const u32 bmp = gdi.create_bitmap_from_rgba(width, ih, blank);
        const u32 dc = gdi.create_compatible_dc(0);
        if (!bmp || !dc) {
            if (bmp) (void)gdi.delete_object(bmp);
            if (dc) (void)gdi.delete_dc(dc);
            return 0;
        }
        const u32 old = gdi.select_object(dc, bmp);
        draw_image(dc, md.image_lists[0], item->image, 0, 0, ih);
        const u32 old_font = font ? gdi.select_object(dc, static_cast<u32>(font)) : 0;
        (void)gdi.set_bk_mode(dc, static_cast<i32>(TRANSPARENT_BK));
        (void)gdi.set_text_color(dc, sys_colors::get(COLOR_WINDOWTEXT));
        i32 l = icx + kImageGap + 2, t = 0, r = width, b = ih;
        (void)gdi.draw_text_ex(dc, text, l, t, r, b, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX, nullptr);
        if (old_font) (void)gdi.select_object(dc, old_font);
        if (old) (void)gdi.select_object(dc, old);
        (void)gdi.delete_dc(dc);
        GdiManager::BitmapRgbaCopy copy_out;
        const bool ok = gdi.copy_bitmap_rgba(bmp, copy_out);
        (void)gdi.delete_object(bmp);
        if (!ok) return 0;
        const u32 list = s.m_image_list_services.create(width, ih, ILC_COLOR32 | ILC_MASK);
        if (!list) return 0;
        std::vector<u8> mask(static_cast<usize>(width) * ih, 0);
        (void)s.m_image_list_services.add_rgba(list, width, ih, copy_out.rgba, mask);
        return list;
    }

    // ---- Sorting ----------------------------------------------------------------------
    void sort_children(u64 parent, bool recurse, GuestAddr compare, u64 sort_lparam) {
        std::vector<u64> list;
        with([&](TreeModel& md) {
            if (parent == 0) list = md.roots;
            else if (auto* p = md.find(parent)) list = p->children;
            return 0;
        });
        if (list.size() > 1) {
            std::vector<std::pair<u64, std::u16string>> keyed;
            std::vector<std::pair<u64, u64>> params;
            for (u64 h : list) {
                TreeItem it;
                if (!with([&](TreeModel& md) { if (auto* t = md.find(h)) { it = *t; return true; } return false; })) continue;
                if (compare) params.emplace_back(h, it.lparam);
                else keyed.emplace_back(h, label(it));
            }
            std::vector<u64> sorted;
            if (compare) {
                // PFNTVCOMPARE(lParam1, lParam2, lParamSort): negative when
                // the first goes first. A stable insertion sort keeps the
                // guest calls in a predictable order.
                std::vector<std::pair<u64, u64>> out;
                for (const auto& e : params) {
                    usize pos = out.size();
                    while (pos > 0) {
                        const u64 args[3] = {out[pos - 1].second, e.second, sort_lparam};
                        const i32 r = static_cast<i32>(s.m_guest_call ? s.m_guest_call(compare, args, 3, x64) : 0);
                        if (r <= 0) break;
                        --pos;
                    }
                    out.insert(out.begin() + static_cast<std::ptrdiff_t>(pos), e);
                }
                for (const auto& e : out) sorted.push_back(e.first);
            } else {
                std::stable_sort(keyed.begin(), keyed.end(),
                                 [](const auto& a, const auto& b) { return compare_text(a.second, b.second) < 0; });
                for (const auto& e : keyed) sorted.push_back(e.first);
            }
            with([&](TreeModel& md) {
                if (parent == 0) md.roots = sorted;
                else if (auto* p = md.find(parent)) p->children = sorted;
                return 0;
            });
        }
        if (recurse)
            for (u64 h : list) sort_children(h, true, compare, sort_lparam);
    }

    // ---- Keyboard -----------------------------------------------------------------------
    void key_select(u64 h) {
        if (!h) return;
        (void)select(h, TVC_BYKEYBOARD);
        (void)ensure_visible(h);
    }
    void keydown(u32 vk, u32 key_flags) {
        {
            ScratchFrame frame;
            const GuestAddr nm = scratch_alloc(m, 32);
            if (nm != 0) {
                const u32 hdr = nmhdr_size(x64);
                (void)m.write_u16(nm + hdr, static_cast<u16>(vk));
                (void)m.write_u32(nm + hdr + 2, 0);  // treeview_probe: flags=0
                (void)notify(nm, TVN_KEYDOWN);
            }
            (void)key_flags;
        }
        if (!win()) return;
        TreeModel md = copy();
        const bool ctrl = s.m_key_state && (s.m_key_state(VK_CONTROL) & 0x8000) != 0;
        const i32 ih = std::max(1, item_height(md));
        const i32 page = std::max(1, ch() / ih - 1);
        u64 caret = md.caret;
        if (!caret && vk != VK_RETURN && vk != VK_F2) caret = md.roots.empty() ? 0 : md.roots.front();
        const TreeItem* item = md.find(caret);
        if (ctrl && (vk == VK_UP || vk == VK_DOWN || vk == VK_PRIOR || vk == VK_NEXT || vk == VK_HOME || vk == VK_END)) {
            // Ctrl scrolls without moving the caret.
            const i32 total = total_rows(shown_rows(md));
            if (vk == VK_UP) set_top(md.top - 1);
            else if (vk == VK_DOWN) set_top(md.top + 1);
            else if (vk == VK_PRIOR) set_top(md.top - page);
            else if (vk == VK_NEXT) set_top(md.top + page);
            else if (vk == VK_HOME) set_top(0);
            else set_top(total);
            return;
        }
        switch (vk) {
        case VK_UP: key_select(md.caret ? prev_visible(md, caret) : caret); break;
        case VK_DOWN: key_select(md.caret ? next_visible(md, caret) : caret); break;
        case VK_HOME: key_select(md.roots.empty() ? 0 : md.roots.front()); break;
        case VK_END: key_select(last_visible(md)); break;
        case VK_PRIOR: case VK_NEXT: {
            u64 h = caret;
            for (i32 i = 0; i < page && h; ++i) {
                const u64 n = vk == VK_PRIOR ? prev_visible(md, h) : next_visible(md, h);
                if (!n) break;
                h = n;
            }
            key_select(h);
            break;
        }
        case VK_LEFT:
            if (!item) break;
            if ((item->state & TVIS_EXPANDED) && has_children(*item)) (void)expand(caret, TVE_COLLAPSE, false);
            else key_select(item->parent);
            break;
        case VK_BACK:
            if (item) key_select(item->parent);
            break;
        case VK_RIGHT:
            if (!item || !has_children(*item)) break;
            if (!(item->state & TVIS_EXPANDED)) (void)expand(caret, TVE_EXPAND, false);
            else if (!item->children.empty()) key_select(item->children.front());
            break;
        case VK_ADD:
            if (item) (void)expand(caret, TVE_EXPAND, false);
            break;
        case VK_SUBTRACT:
            if (item) (void)expand(caret, TVE_COLLAPSE, false);
            break;
        case VK_MULTIPLY:
            if (item) expand_all(caret);
            break;
        case VK_SPACE:
            if (item && checkboxes(md)) toggle_check(caret);
            break;
        case VK_RETURN:
            (void)notify_plain(NM_RETURN);
            break;
        case VK_F2:
            if (md.caret) (void)edit_label(md.caret);
            break;
        default:
            break;
        }
    }
    void expand_all(u64 h) {
        (void)expand(h, TVE_EXPAND, false);
        std::vector<u64> children;
        with([&](TreeModel& md) { if (auto* it = md.find(h)) children = it->children; return 0; });
        for (u64 c : children) expand_all(c);
    }
    void character(u32 ch) {
        TreeModel md = copy();
        if (ch < 0x20 || (ch == ' ' && checkboxes(md))) {
            with([](TreeModel& t) { t.isearch.clear(); return 0; });
            return;
        }
        const u64 now = now_ms();
        std::u16string search;
        bool fresh = false;
        with([&](TreeModel& t) {
            if (now - t.isearch_time > 1000) { t.isearch.clear(); fresh = true; }
            t.isearch.push_back(static_cast<char16_t>(ch));
            t.isearch_time = now;
            search = t.isearch;
            return 0;
        });
        if (md.roots.empty()) return;
        // From the caret (the next item for a new search) through the shown
        // items, wrapping once.
        const auto rows = shown_rows(md);
        if (rows.empty()) return;
        usize start = 0;
        for (usize i = 0; i < rows.size(); ++i) if (rows[i].item == md.caret) start = i;
        if (fresh || search.size() == 1) start += 1;
        for (usize k = 0; k < rows.size(); ++k) {
            const auto& r = rows[(start + k) % rows.size()];
            const TreeItem* it = md.find(r.item);
            if (it && starts_with_fold(label(*it), search)) {
                key_select(r.item);
                return;
            }
        }
    }

    // ---- Mouse ----------------------------------------------------------------------------
    void button_down(windowing::Point pt, bool right) {
        hide_tip();
        (void)end_edit(false);
        if (s.m_focus_hook && !(s.m_focus_query && s.m_focus_query() == hwnd)) s.m_focus_hook(hwnd);
        if (!win()) return;
        const HitTest h = hit(pt.x, pt.y);
        with([&](TreeModel& md) {
            md.pressing = true;
            md.press_right = right;
            md.dragging = false;
            md.press_item = h.item;
            md.press_flags = h.flags;
            md.down_x = pt.x;
            md.down_y = pt.y;
            return 0;
        });
        if (s.m_capture_hook) s.m_capture_hook(hwnd);
    }
    void release_capture() {
        if (s.m_hwnd_mgr.get_capture() == hwnd && s.m_capture_hook) s.m_capture_hook(windowing::NULL_HWND);
    }
    void left_up(windowing::Point pt) {
        bool pressing = false;
        u64 item = 0;
        u32 flags = 0;
        with([&](TreeModel& md) {
            pressing = md.pressing && !md.press_right;
            item = md.press_item;
            flags = md.press_flags;
            md.pressing = false;
            return 0;
        });
        if (!pressing) return;
        release_capture();
        (void)pt;
        // NM_CLICK first; nonzero stops the default processing
        // (treeview_probe "click beta label": NM_CLICK, then the selection).
        if (notify_plain(NM_CLICK) != 0 || !win()) return;
        if (!item) return;
        const u32 st = style();
        const TreeModel md = copy();
        if (flags & TVHT_ONITEMBUTTON) {
            (void)expand(item, TVE_TOGGLE, false);
            return;
        }
        if ((flags & TVHT_ONITEMSTATEICON) && checkboxes(md)) {
            toggle_check(item);
            return;
        }
        const bool on_item = (flags & (TVHT_ONITEMLABEL | TVHT_ONITEMICON | TVHT_ONITEMSTATEICON)) != 0 ||
                             ((st & TVS_FULLROWSELECT) && (flags & (TVHT_ONITEMRIGHT | TVHT_ONITEMINDENT)));
        if (!on_item) return;
        const TreeItem* it = md.find(item);
        if (it && (it->state_ex & TVIS_EX_DISABLED)) return;
        const bool was_caret = md.caret == item;
        (void)select(item, TVC_BYMOUSE);
        if (was_caret && (st & TVS_SINGLEEXPAND) && it && !(it->state & TVIS_EXPANDED))
            (void)expand(item, TVE_EXPAND, false);
        if (was_caret && (st & TVS_EDITLABELS) && (flags & TVHT_ONITEMLABEL))
            unimplemented("SysTreeView32: click-to-edit on the selected label (use F2 / TVM_EDITLABEL)");
    }
    void double_click(windowing::Point pt) {
        const HitTest h = hit(pt.x, pt.y);
        if (notify_plain(NM_DBLCLK) != 0 || !win()) return;
        const u32 st = style();
        const bool on_item = (h.flags & (TVHT_ONITEMLABEL | TVHT_ONITEMICON)) != 0 ||
                             ((st & TVS_FULLROWSELECT) && (h.flags & (TVHT_ONITEMRIGHT | TVHT_ONITEMINDENT)));
        if (h.item && (on_item || (h.flags & TVHT_ONITEMBUTTON))) (void)expand(h.item, TVE_TOGGLE, false);
    }
    void right_up(windowing::Point pt) {
        bool pressing = false;
        u64 item = 0;
        with([&](TreeModel& md) {
            pressing = md.pressing && md.press_right;
            item = md.press_item;
            md.pressing = false;
            return 0;
        });
        release_capture();
        if (!pressing) return;
        // The item under the click is drawn as the drop target while the
        // parent handles it.
        const u64 old_drop = with([&](TreeModel& md) { const u64 d = md.drop; if (item) md.drop = item; return d; });
        if (item) invalidate();
        const u64 r = notify_plain(NM_RCLICK);
        if (r == 0 && win()) {
            const auto origin = client_origin_to_desktop(s.m_hwnd_mgr, hwnd);
            const u32 sx = static_cast<u16>(pt.x + origin.x), sy = static_cast<u16>(pt.y + origin.y);
            auto* w = win();
            const windowing::HWND to = s.wndproc_for(hwnd) != 0 ? hwnd : (w ? w->parent : 0);
            if (to) (void)s.send_message(to, WM_CONTEXTMENU_, hwnd, sx | (sy << 16));
        }
        if (!win()) return;
        with([&](TreeModel& md) { if (md.drop == item) md.drop = old_drop; return 0; });
        invalidate();
    }
    void mouse_move(windowing::Point pt) {
        TreeModel md = copy();
        const u32 st = style();
        if (md.pressing && !md.dragging && md.press_item &&
            (std::abs(pt.x - md.down_x) > SM_CXDRAG || std::abs(pt.y - md.down_y) > SM_CXDRAG)) {
            const bool draggable = !(st & TVS_DISABLEDRAGDROP) &&
                                   (md.press_flags & (TVHT_ONITEMLABEL | TVHT_ONITEMICON | TVHT_ONITEMSTATEICON));
            with([&](TreeModel& t) { t.dragging = true; t.pressing = !draggable && t.pressing; return 0; });
            if (draggable) {
                release_capture();
                constexpr u32 kMask = TVIF_HANDLE | TVIF_STATE | TVIF_PARAM;
                (void)notify_tv(md.press_right ? TVN_BEGINRDRAGW : TVN_BEGINDRAGW, 0, 0, 0, md.press_item, kMask,
                                {md.down_x, md.down_y});
                return;
            }
        }
        if (!md.tracking_leave && s.m_track_leave_hook) {
            s.m_track_leave_hook(hwnd);
            with([](TreeModel& t) { t.tracking_leave = true; return 0; });
        }
        const HitTest h = hit(pt.x, pt.y);
        const u64 hot = (h.flags & (TVHT_ONITEMLABEL | TVHT_ONITEMICON)) ? h.item : 0;
        if ((st & TVS_TRACKSELECT) && hot != md.hot) {
            with([&](TreeModel& t) { t.hot = hot; return 0; });
            invalidate();
        }
        if (md.pressing) return;
        if (hot != md.tip_item) {
            hide_tip();
            if (hot) show_tip(hot, false);
        }
    }
    void mouse_leave() {
        bool repaint = false;
        with([&](TreeModel& md) {
            repaint = md.hot != 0 && (style() & TVS_TRACKSELECT);
            md.hot = 0;
            md.tracking_leave = false;
            return 0;
        });
        hide_tip();
        if (repaint) invalidate();
    }

    // ---- Scrolling ---------------------------------------------------------------------
    void vscroll(u32 code) {
        TreeModel md = copy();
        const i32 ih = std::max(1, item_height(md));
        const i32 page = std::max(1, ch() / ih - 1);
        const i32 total = total_rows(shown_rows(md));
        switch (code) {
        case SB_LINEUP: set_top(md.top - 1); break;
        case SB_LINEDOWN: set_top(md.top + 1); break;
        case SB_PAGEUP: set_top(md.top - page); break;
        case SB_PAGEDOWN: set_top(md.top + page); break;
        case SB_TOP: set_top(0); break;
        case SB_BOTTOM: set_top(total); break;
        case SB_THUMBPOSITION: case SB_THUMBTRACK: {
            // The scroll bar's tracking position (treeview_probe: a sent
            // SB_THUMBPOSITION without a drag leaves the position alone).
            i32 track = md.top;
            (void)s.m_bridge.get_scrollbar_tracking(hwnd, 1, track);
            set_top(track);
            break;
        }
        default: break;
        }
    }
    void hscroll(u32 code) {
        TreeModel md = copy();
        const i32 page = std::max(1, cw());
        switch (code) {
        case SB_LINEUP: set_hscroll(md.hscroll - kLineScroll); break;
        case SB_LINEDOWN: set_hscroll(md.hscroll + kLineScroll); break;
        case SB_PAGEUP: set_hscroll(md.hscroll - page); break;
        case SB_PAGEDOWN: set_hscroll(md.hscroll + page); break;
        case SB_TOP: set_hscroll(0); break;
        case SB_BOTTOM: set_hscroll(1 << 20); break;
        case SB_THUMBPOSITION: case SB_THUMBTRACK: {
            i32 track = md.hscroll;
            (void)s.m_bridge.get_scrollbar_tracking(hwnd, 0, track);
            set_hscroll(track);
            break;
        }
        default: break;
        }
    }

};

// =============================================================================
// State
// =============================================================================

bool MessageSendManager::is_treeview_control(windowing::HWND hwnd) {
    auto* win = window_data(hwnd);
    if (!win) return false;
    auto name = win->control_class_name();
    for (auto& c : name) c = static_cast<wchar_t>(std::towlower(c));
    return name == L"systreeview32";
}

// =============================================================================
// Class procedure
// =============================================================================

bool MessageSendManager::dispatch_treeview_control(Marshaler& m, windowing::HWND hwnd, u32 msg, u64 wParam,
                                                   u64 lParam, bool ansi) {
    // The label-editing Edit child: Enter accepts, Esc cancels, losing the
    // focus accepts (Learn "Tree-View Controls", label editing).
    windowing::HWND edit_owner = 0;
    {
        std::lock_guard lock(m_control_state_mutex);
        if (auto it = m_treeview_edit_owner.find(hwnd); it != m_treeview_edit_owner.end()) edit_owner = it->second;
    }
    if (edit_owner) {
        TreeViewCall owner(*this, m, edit_owner);
        if (msg == WM_KEYDOWN_ && (wParam == VK_RETURN || wParam == VK_ESCAPE)) {
            (void)owner.end_edit(wParam == VK_ESCAPE);
            m.set_return(0u);
            return true;
        }
        if (msg == WM_CHAR_ && (wParam == '\r' || wParam == 0x1B)) { m.set_return(0u); return true; }
        if (msg == WM_GETDLGCODE_) { m.set_return(DLGC_WANTALLKEYS | DLGC_WANTCHARS | DLGC_WANTARROWS | 0x2 /*DLGC_WANTTAB*/); return true; }
        if (msg == WM_KILLFOCUS_) (void)owner.end_edit(false);
        return false;
    }
    const bool tvm = msg >= TV_FIRST && msg <= TV_FIRST + 0xFF;
    switch (msg) {
    case WM_CREATE_: case WM_DESTROY_: case WM_SIZE_: case WM_SETFOCUS_: case WM_KILLFOCUS_: case WM_ENABLE_:
    case WM_SETREDRAW_: case WM_PAINT_: case WM_ERASEBKGND_: case WM_SETFONT_: case WM_GETFONT_:
    case WM_NOTIFYFORMAT_: case WM_CONTEXTMENU_: case WM_STYLECHANGED_: case WM_NCDESTROY_: case WM_GETDLGCODE_:
    case WM_KEYDOWN_: case WM_CHAR_: case WM_HSCROLL_: case WM_VSCROLL_: case WM_MOUSEMOVE_: case WM_LBUTTONDOWN_:
    case WM_LBUTTONUP_: case WM_LBUTTONDBLCLK_: case WM_RBUTTONDOWN_: case WM_RBUTTONUP_: case WM_RBUTTONDBLCLK_:
    case WM_MOUSEWHEEL_: case WM_CAPTURECHANGED_: case WM_MOUSELEAVE_: case WM_PRINTCLIENT_:
    case CCM_SETUNICODEFORMAT: case CCM_GETUNICODEFORMAT: case CCM_SETVERSION: case CCM_GETVERSION:
        break;
    default:
        if (!tvm) return false;
    }
    if (!is_treeview_control(hwnd)) return false;
    auto* win = window_data(hwnd);
    if (!win) return false;
    if (windowing::diag::win_diag() && (tvm || msg == WM_PAINT_)) {
        std::fprintf(stderr, "[tv] msg=0x%x hwnd=0x%x wParam=0x%llx lParam=0x%llx\n", msg, hwnd,
                     static_cast<unsigned long long>(wParam), static_cast<unsigned long long>(lParam));
    }
    TreeViewCall c(*this, m, hwnd);
    if (msg != WM_NCDESTROY_ && msg != WM_DESTROY_) c.prepare();
    const GuestAddr p = static_cast<GuestAddr>(lParam);
    const auto done = [&](u64 v) { m.set_return(v); return true; };

    switch (msg) {
    // ---- Window messages ------------------------------------------------------
    case WM_CREATE_:
        // prepare() above did the creation work (the parent's notification
        // format, the icon-title font, a TVS_CHECKBOXES list due at the
        // first paint).
        return false;  // the default WM_CREATE processing continues
    case WM_DESTROY_: {
        // TVN_DELETEITEM for every item (treeview_probe: DestroyWindow sends
        // them root by root, children first).
        c.hide_tip();
        (void)c.end_edit(true);
        c.with([](TreeModel& md) { md.redraw = false; return 0; });
        c.delete_all(true);
        return false;
    }
    case WM_NCDESTROY_: {
        u64 own_font = 0;
        {
            std::lock_guard lock(m_control_state_mutex);
            if (auto it = m_treeviews.find(hwnd); it != m_treeviews.end()) own_font = it->second.own_font;
            // The check box state image list stays alive (Learn
            // TVS_CHECKBOXES: the application destroys it).
            m_treeviews.erase(hwnd);
        }
        if (own_font && m_gdi_manager) (void)m_gdi_manager->delete_object(static_cast<u32>(own_font));
        return false;
    }
    case WM_NOTIFYFORMAT_: {
        if (lParam == NF_REQUERY) {
            const u64 r = send_message(control_notify_target(hwnd), WM_NOTIFYFORMAT_, hwnd, NF_QUERY);
            c.with([&](TreeModel& md) { md.unicode = r != NFR_ANSI; return 0; });
            return done(r);
        }
        return done(c.unicode() ? NFR_UNICODE : NFR_ANSI);
    }
    case WM_PAINT_: {
        const i32 cw = c.cw(), ch = c.ch();
        if (wParam != 0) {
            c.paint(wParam, {0, 0, cw, ch});
        } else if (m_paint_mgr) {
            PaintStruct ps{};
            const u64 dc = m_paint_mgr->begin_paint(static_cast<u64>(hwnd), ps);
            if (dc != 0) {
                c.paint(dc, {ps.rcPaint.left, ps.rcPaint.top, ps.rcPaint.right, ps.rcPaint.bottom});
                (void)m_paint_mgr->end_paint(static_cast<u64>(hwnd), ps);
            }
        }
        return done(0);
    }
    case WM_PRINTCLIENT_:
        c.paint(wParam, {0, 0, c.cw(), c.ch()});
        return done(0);
    case WM_ERASEBKGND_:
        // WM_PAINT fills the whole client area.
        return done(1);
    case WM_SIZE_:
        c.changed_layout();
        return done(0);
    case WM_ENABLE_:
        c.invalidate();
        return done(0);
    case WM_SETREDRAW_: {
        c.with([&](TreeModel& md) { md.redraw = wParam != 0; return 0; });
        if (wParam) c.changed_layout();
        return done(0);
    }
    case WM_SETFONT_: {
        c.with([&](TreeModel& md) { md.font = wParam; return 0; });
        win->hfont = wParam;
        c.prepare();
        c.update_scrollbars();
        if (lParam) c.invalidate();
        return done(0);
    }
    case WM_GETFONT_:
        return done(c.with([&](TreeModel& md) { return c.font_of(md); }));
    case WM_STYLECHANGED_: {
        if (static_cast<i32>(wParam) == -16 /*GWL_STYLE*/ && p != 0) {
            const u32 old_style = m.read_u32(p).value_or(0), new_style = m.read_u32(p + 4).value_or(0);
            // TVS_CHECKBOXES added with SetWindowLong builds the list at once
            // (treeview_probe "setwindowlong checkboxes list=1").
            if ((new_style & TVS_CHECKBOXES) && !(old_style & TVS_CHECKBOXES)) c.install_checkbox_list();
        }
        c.changed_layout();
        return done(0);
    }
    case WM_GETDLGCODE_:
        return done(DLGC_WANTARROWS | DLGC_WANTCHARS);  // treeview_probe "dlgcode=81"
    case WM_SETFOCUS_: {
        // Without a caret the first item is selected (treeview_probe: action
        // 0x1000), then NM_SETFOCUS.
        const u64 first = c.with([](TreeModel& md) {
            return md.caret == 0 && !md.roots.empty() ? md.roots.front() : u64{0};
        });
        if (first) (void)c.select(first, kFocusSelectAction);
        (void)c.notify_plain(NM_SETFOCUS);
        c.invalidate();
        return done(0);
    }
    case WM_KILLFOCUS_:
        (void)c.notify_plain(NM_KILLFOCUS);
        c.invalidate();
        return done(0);
    case WM_CONTEXTMENU_:
        // DefWindowProc: a child passes WM_CONTEXTMENU to its parent.
        return done(send_message(win->parent, WM_CONTEXTMENU_, wParam, lParam));
    case WM_KEYDOWN_:
        c.keydown(static_cast<u32>(wParam), static_cast<u32>((lParam >> 16) & 0xFFFF));
        return done(0);
    case WM_CHAR_:
        c.character(static_cast<u32>(wParam & 0xFFFF));
        return done(0);
    case WM_VSCROLL_:
        c.vscroll(static_cast<u32>(wParam & 0xFFFF));
        return done(0);
    case WM_HSCROLL_:
        c.hscroll(static_cast<u32>(wParam & 0xFFFF));
        return done(0);
    case WM_MOUSEWHEEL_: {
        const i32 delta = static_cast<i16>((wParam >> 16) & 0xFFFF);
        const i32 rows = -delta * kWheelRows / 120;  // treeview_probe "after wheel down": 3 rows
        if (!(win->style & TVS_NOSCROLL)) c.set_top(c.with([](TreeModel& md) { return md.top; }) + rows);
        return done(0);
    }
    case WM_LBUTTONDOWN_:
        c.button_down(lparam_point(lParam), false);
        return done(0);
    case WM_RBUTTONDOWN_:
        c.button_down(lparam_point(lParam), true);
        return done(0);
    case WM_LBUTTONUP_:
        c.left_up(lparam_point(lParam));
        return done(0);
    case WM_RBUTTONUP_:
        c.right_up(lparam_point(lParam));
        return done(0);
    case WM_LBUTTONDBLCLK_:
        c.double_click(lparam_point(lParam));
        return done(0);
    case WM_RBUTTONDBLCLK_:
        (void)c.notify_plain(NM_RDBLCLK);
        return done(0);
    case WM_MOUSEMOVE_:
        c.mouse_move(lparam_point(lParam));
        return done(0);
    case WM_MOUSELEAVE_:
        c.mouse_leave();
        return done(0);
    case WM_CAPTURECHANGED_:
        if (static_cast<windowing::HWND>(lParam) != hwnd)
            c.with([](TreeModel& md) { md.pressing = false; return 0; });
        return done(0);
    case CCM_SETUNICODEFORMAT:
        // Returns the previous format; treeview_probe "misc": the format
        // stays what the parent's WM_NOTIFYFORMAT chose.
        return done(c.unicode() ? 1 : 0);
    case CCM_GETUNICODEFORMAT:
        return done(c.unicode() ? 1 : 0);
    case CCM_SETVERSION: case CCM_GETVERSION:
        return done(6);  // treeview_probe "defaults": version=6

    // ---- Items ------------------------------------------------------------------------
    case TVM_INSERTITEMA: case TVM_INSERTITEMW: {
        const u64 h = c.insert(p, msg == TVM_INSERTITEMA);
        if (h) c.changed_layout();
        return done(h);
    }
    case TVM_DELETEITEM: {
        const u64 h = c.handle_arg(lParam);
        if (h == 0) {
            c.delete_all(false);
            c.changed_layout();
            return done(1);
        }
        if (!c.with([&](TreeModel& md) { return md.find(h) != nullptr; })) return done(0);
        c.delete_item(h, false);
        c.changed_layout();
        return done(1);
    }
    case TVM_EXPAND:
        return done(c.expand(lParam, static_cast<u32>(wParam), true));
    case TVM_GETITEMRECT: {
        if (p == 0) return done(0);
        const u64 h = read_ptr(m, p);
        if (!c.with([&](TreeModel& md) { return md.find(h) != nullptr; })) return done(0);
        const auto b = c.box_of(h);
        if (!b.shown) return done(0);
        const bool text_only = wParam != 0;
        (void)m.write_u32(p, static_cast<u32>(text_only ? b.cols.text_left : 0));
        (void)m.write_u32(p + 4, static_cast<u32>(b.top));
        (void)m.write_u32(p + 8, static_cast<u32>(text_only ? b.cols.text_right : c.cw()));
        (void)m.write_u32(p + 12, static_cast<u32>(b.bottom));
        return done(1);
    }
    case TVM_GETCOUNT:
        return done(c.with([](TreeModel& md) { return static_cast<u64>(md.items.size()); }));
    case TVM_GETINDENT:
        return done(static_cast<u64>(static_cast<i64>(c.with([](TreeModel& md) { return md.indent; }))));
    case TVM_SETINDENT: {
        const i32 v = static_cast<i32>(wParam);
        c.with([&](TreeModel& md) { md.indent = v == 0 ? kZeroIndent : v; return 0; });
        c.changed_layout();
        return done(0);
    }
    case TVM_GETIMAGELIST: {
        if (wParam != TVSIL_NORMAL && wParam != TVSIL_STATE) return done(0);
        return done(c.with([&](TreeModel& md) { return md.image_lists[wParam == TVSIL_STATE ? 1 : 0]; }));
    }
    case TVM_SETIMAGELIST: {
        if (wParam != TVSIL_NORMAL && wParam != TVSIL_STATE) return done(0);
        const u64 prev = c.with([&](TreeModel& md) {
            auto& slot = md.image_lists[wParam == TVSIL_STATE ? 1 : 0];
            const u64 old = slot;
            slot = lParam;
            return old;
        });
        c.changed_layout();
        return done(prev);
    }
    case TVM_GETNEXTITEM: {
        TreeModel md = c.copy();
        const u64 h = c.handle_arg(lParam);
        const TreeItem* it = md.find(h);
        u64 r = 0;
        switch (static_cast<u32>(wParam)) {
        case TVGN_ROOT: r = md.roots.empty() ? 0 : md.roots.front(); break;
        case TVGN_NEXT: case TVGN_PREVIOUS: {
            if (!it) break;
            const auto& sib = siblings_of(md, h);
            auto pos = std::find(sib.begin(), sib.end(), h);
            if (pos == sib.end()) break;
            if (wParam == TVGN_NEXT) r = pos + 1 != sib.end() ? *(pos + 1) : 0;
            else r = pos != sib.begin() ? *(pos - 1) : 0;
            break;
        }
        case TVGN_PARENT: r = it ? it->parent : 0; break;
        case TVGN_CHILD:
            // NULL / TVI_ROOT: the first root (treeview_probe "child_of_null").
            if (h == 0) r = md.roots.empty() ? 0 : md.roots.front();
            else r = it && !it->children.empty() ? it->children.front() : 0;
            break;
        case TVGN_FIRSTVISIBLE: {
            for (const auto& row : shown_rows(md)) {
                if (row.row + row.rows > md.top) { r = row.item; break; }
            }
            break;
        }
        case TVGN_NEXTVISIBLE: r = it ? next_visible(md, h) : 0; break;
        case TVGN_PREVIOUSVISIBLE: r = it ? prev_visible(md, h) : 0; break;
        case TVGN_DROPHILITE: r = md.drop; break;
        case TVGN_CARET: r = md.caret; break;
        case TVGN_LASTVISIBLE: r = last_visible(md); break;
        case TVGN_NEXTSELECTED: r = 0; break;  // no multiple selection (treeview_probe "nextsel=NULL")
        default: break;
        }
        return done(r);
    }
    case TVM_SELECTITEM: {
        const u32 code = static_cast<u32>(wParam) & ~TVSI_NOSINGLEEXPAND;
        const u64 h = c.handle_arg(lParam);
        if (h && !c.with([&](TreeModel& md) { return md.find(h) != nullptr; })) return done(0);
        switch (code) {
        case TVGN_CARET:
            return done(c.select(h, TVC_UNKNOWN, (wParam & TVSI_NOSINGLEEXPAND) != 0) ? 1 : 0);
        case TVGN_DROPHILITE:
            c.with([&](TreeModel& md) { md.drop = h; return 0; });
            c.invalidate();
            return done(1);
        case TVGN_FIRSTVISIBLE: {
            if (h) {
                (void)c.ensure_visible(h);
                TreeModel md = c.copy();
                for (const auto& row : shown_rows(md))
                    if (row.item == h) { c.set_top(row.row); break; }
            }
            return done(1);
        }
        default:
            return done(0);
        }
    }
    case TVM_GETITEMA: case TVM_GETITEMW:
        return done(c.get_item(p, msg == TVM_GETITEMA));
    case TVM_SETITEMA: case TVM_SETITEMW:
        return done(c.set_item(p, msg == TVM_SETITEMA));
    case TVM_GETITEMSTATE: {
        const u64 h = wParam;
        return done(c.with([&](TreeModel& md) -> u64 {
            const TreeItem* it = md.find(h);
            return it ? (it->state & static_cast<u32>(lParam)) : 0;
        }));
    }
    case TVM_EDITLABELA: case TVM_EDITLABELW:
        return done(c.edit_label(lParam));
    case TVM_GETEDITCONTROL:
        return done(c.with([](TreeModel& md) { return static_cast<u64>(md.edit); }));
    case TVM_ENDEDITLABELNOW:
        return done(c.end_edit(wParam != 0));
    case TVM_GETVISIBLECOUNT: {
        const TreeModel md = c.copy();
        return done(static_cast<u64>(std::max(0, c.ch() / std::max(1, c.item_height(md)))));
    }
    case TVM_HITTEST: {
        if (p == 0) return done(0);
        const i32 x = static_cast<i32>(m.read_u32(p).value_or(0)), y = static_cast<i32>(m.read_u32(p + 4).value_or(0));
        const HitTest h = c.hit(x, y);
        (void)m.write_u32(p + 8, h.flags);
        write_ptr(m, p + (c.x64 ? 16 : 12), h.item);
        return done(h.item);
    }
    case TVM_CREATEDRAGIMAGE:
        return done(c.create_drag_image(lParam));
    case TVM_SORTCHILDREN:
        c.sort_children(c.handle_arg(lParam), wParam != 0, 0, 0);
        c.changed_layout();
        return done(1);
    case TVM_SORTCHILDRENCB: {
        if (p == 0) return done(0);
        const u32 P = c.x64 ? 8 : 4;
        const u64 parent = c.handle_arg(read_ptr(m, p));
        const GuestAddr fn = static_cast<GuestAddr>(read_ptr(m, p + P));
        const u64 sort_lparam = read_ptr(m, p + 2 * P);
        if (fn == 0) return done(0);
        c.sort_children(parent, wParam != 0, fn, sort_lparam);
        c.changed_layout();
        return done(1);
    }
    case TVM_ENSUREVISIBLE: {
        const u64 h = lParam;
        if (!c.with([&](TreeModel& md) { return md.find(h) != nullptr; })) return done(0);
        return done(c.ensure_visible(h) ? 1 : 0);
    }
    case TVM_GETISEARCHSTRINGA: case TVM_GETISEARCHSTRINGW: {
        const std::u16string text = c.with([](TreeModel& md) {
            return now_ms() - md.isearch_time > 1000 ? std::u16string{} : md.isearch;
        });
        if (p != 0) write_text(m, p, static_cast<i32>(text.size() + 1), text, msg == TVM_GETISEARCHSTRINGA);
        return done(text.size());
    }
    case TVM_SETTOOLTIPS:
        return done(c.with([&](TreeModel& md) { const u64 old = md.tooltips; md.tooltips = wParam; return old; }));
    case TVM_GETTOOLTIPS:
        return done(c.with([](TreeModel& md) { return md.tooltips; }));
    case TVM_SETINSERTMARK: {
        const u64 h = c.handle_arg(lParam);
        c.with([&](TreeModel& md) { md.insert_mark = h; md.insert_mark_after = wParam != 0; return 0; });
        c.invalidate();
        return done(1);
    }
    case TVM_SETITEMHEIGHT: {
        const i32 cy = static_cast<i32>(static_cast<i16>(wParam & 0xFFFF));
        const TreeModel md = c.copy();
        const i32 prev = c.item_height(md);
        if (cy == -1) c.with([](TreeModel& t) { t.item_height = 0; return 0; });
        else if (auto v = set_item_height_value(cy, (win->style & TVS_NONEVENHEIGHT) != 0))
            c.with([&](TreeModel& t) { t.item_height = *v; return 0; });
        c.changed_layout();
        return done(static_cast<u64>(static_cast<i64>(prev)));
    }
    case TVM_GETITEMHEIGHT: {
        const TreeModel md = c.copy();
        return done(static_cast<u64>(static_cast<i64>(c.item_height(md))));
    }
    case TVM_SETBKCOLOR: case TVM_SETTEXTCOLOR: case TVM_SETLINECOLOR: case TVM_SETINSERTMARKCOLOR: {
        const u64 prev = c.with([&](TreeModel& md) {
            u32* slot = msg == TVM_SETBKCOLOR ? &md.bk_color
                        : msg == TVM_SETTEXTCOLOR ? &md.text_color
                        : msg == TVM_SETLINECOLOR ? &md.line_color
                                                  : &md.insert_mark_color;
            // treeview_probe "defaults": the background reads COLOR_WINDOW
            // while it is the default.
            u32 old = *slot;
            if (msg == TVM_SETBKCOLOR && old == CLR_NONE) old = sys_colors::get(COLOR_WINDOW);
            *slot = static_cast<u32>(lParam);
            return static_cast<u64>(old);
        });
        c.invalidate();
        return done(prev);
    }
    case TVM_GETBKCOLOR:
        return done(c.with([](TreeModel& md) {
            return static_cast<u64>(md.bk_color == CLR_NONE ? sys_colors::get(COLOR_WINDOW) : md.bk_color);
        }));
    case TVM_GETTEXTCOLOR:
        return done(c.with([](TreeModel& md) { return static_cast<u64>(md.text_color); }));
    case TVM_GETLINECOLOR:
        return done(c.with([](TreeModel& md) { return static_cast<u64>(md.line_color); }));
    case TVM_GETINSERTMARKCOLOR:
        return done(c.with([](TreeModel& md) { return static_cast<u64>(md.insert_mark_color); }));
    case TVM_SETSCROLLTIME:
        return done(static_cast<u64>(static_cast<i64>(
            c.with([&](TreeModel& md) { const i32 old = md.scroll_time; md.scroll_time = static_cast<i32>(wParam); return old; }))));
    case TVM_GETSCROLLTIME:
        return done(static_cast<u64>(static_cast<i64>(c.with([](TreeModel& md) { return md.scroll_time; }))));
    case TVM_SETBORDER: {
        return done(c.with([&](TreeModel& md) {
            const u32 old = md.border;
            u32 x = old & 0xFFFF, y = old >> 16;
            if (wParam & TVSBF_XBORDER) x = static_cast<u32>(lParam & 0xFFFF);
            if (wParam & TVSBF_YBORDER) y = static_cast<u32>((lParam >> 16) & 0xFFFF);
            md.border = x | (y << 16);
            return static_cast<u64>(old);
        }));
    }
    case TVM_MAPACCIDTOHTREEITEM:
        return done(c.with([&](TreeModel& md) {
            for (const auto& [h, it] : md.items) if (it.accid == static_cast<u32>(wParam)) return h;
            return u64{0};
        }));
    case TVM_MAPHTREEITEMTOACCID:
        return done(c.with([&](TreeModel& md) -> u64 {
            const TreeItem* it = md.find(wParam);
            return it ? it->accid : 0;
        }));
    case TVM_SETEXTENDEDSTYLE: {
        const u32 mask = static_cast<u32>(wParam) ? static_cast<u32>(wParam) : 0xFFFFFFFFu;
        u32 old = 0, now = 0;
        c.with([&](TreeModel& md) {
            old = md.ex_style;
            md.ex_style = (md.ex_style & ~mask) | (static_cast<u32>(lParam) & mask);
            now = md.ex_style;
            return 0;
        });
        if ((now & TVS_EX_CHECKBOXES) != (old & TVS_EX_CHECKBOXES) && (now & TVS_EX_CHECKBOXES)) c.install_checkbox_list();
        if (now & TVS_EX_MULTISELECT) unimplemented("SysTreeView32: TVS_EX_MULTISELECT");
        c.changed_layout();
        return done(old);
    }
    case TVM_GETEXTENDEDSTYLE:
        return done(c.with([](TreeModel& md) { return static_cast<u64>(md.ex_style); }));
    case TVM_SETHOT: {
        const u64 h = lParam;
        c.with([&](TreeModel& md) { md.hot = md.find(h) ? h : 0; return 0; });
        c.invalidate();
        return done(1);
    }
    case TVM_SETAUTOSCROLLINFO:
        c.with([&](TreeModel& md) { md.autoscroll_pps = static_cast<u32>(wParam); md.autoscroll_time = static_cast<u32>(lParam); return 0; });
        return done(1);
    case TVM_GETSELECTEDCOUNT:
        return done(c.with([](TreeModel& md) {
            u64 n = 0;
            for (const auto& [h, it] : md.items) if (it.state & TVIS_SELECTED) ++n;
            return n;
        }));
    case TVM_SHOWINFOTIP:
        c.hide_tip();
        c.show_tip(lParam, true);
        return done(0);
    case TVM_GETITEMPARTRECT: {
        if (p == 0) return done(0);
        const u32 P = c.x64 ? 8 : 4;
        const u64 h = read_ptr(m, p);
        const GuestAddr prc = static_cast<GuestAddr>(read_ptr(m, p + P));
        const u32 part = m.read_u32(p + 2 * P).value_or(0);
        if (part != TVGIPR_BUTTON || prc == 0) return done(0);
        const auto b = c.box_of(h);
        if (!b.shown || b.cols.button_right <= b.cols.button_left) return done(0);
        (void)m.write_u32(prc, static_cast<u32>(b.cols.button_left));
        (void)m.write_u32(prc + 4, static_cast<u32>(b.top));
        (void)m.write_u32(prc + 8, static_cast<u32>(b.cols.button_right));
        (void)m.write_u32(prc + 12, static_cast<u32>(b.bottom));
        return done(1);
    }
    default:
        break;
    }
    if (tvm) {
        char what[64];
        std::snprintf(what, sizeof what, "SysTreeView32 message TV_FIRST+0x%x", msg - TV_FIRST);
        unimplemented(what);
        return done(0);
    }
    (void)ansi;
    (void)WM_SETTEXT_;
    (void)WM_GETTEXT_;
    (void)WM_GETTEXTLENGTH_;
    (void)WM_KEYUP_;
    (void)text_callback_value;
    return false;
}

} // namespace vitreo::winapi::user32
