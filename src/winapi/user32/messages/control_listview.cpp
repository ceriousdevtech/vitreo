// SPDX-License-Identifier: LGPL-2.1-only

/// @file control_listview.cpp
/// @brief SysListView32: the LVM_* class procedure, its notifications, and
/// the presentation the AppKit table draws.
///
/// The model (control_listview.hpp) answers every LVM_*. AppKit draws the
/// rows it is given and queues the user's actions (selection, clicks, keys,
/// column clicks, scrolling); the owner thread applies them and sends the
/// notifications Learn documents when it next enters GetMessage /
/// PeekMessage (flush_listviews), the point where Windows' list view would
/// be processing the corresponding input message. Callback text
/// (LPSTR_TEXTCALLBACK / I_IMAGECALLBACK / LVS_OWNERDATA) is asked for with
/// LVN_GETDISPINFO for the rows on screen, as Windows asks while painting.

#include "winapi/user32/user32_internal.hpp"
#include "winapi/user32/messages/message_send_internal.hpp"
#include "winapi/user32/messages/control_listview.hpp"
#include "winapi/user32/ansi_text.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/graphics/gdi32/gdi32.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "core/memory/guest_memory.hpp"

#include "windowing/model/diag_flags.hpp"
#include <algorithm>
#include <cstdio>
#include <mutex>
#include <string>
#include <unordered_set>

namespace vitreo::winapi::inline user32 {

using namespace lv;

// =============================================================================
// Model helpers
// =============================================================================

i32 ListViewModel::count() const {
    return owner_data_flag ? owner_data_count : static_cast<i32>(items.size());
}

u32 ListViewModel::item_state(i32 i) const {
    if (i < 0 || i >= count()) return 0;
    if (owner_data_flag) return static_cast<usize>(i) < owner_data_state.size() ? owner_data_state[i] : 0;
    return items[i].state;
}

void ListViewModel::set_item_state(i32 i, u32 state) {
    if (i < 0 || i >= count()) return;
    if (owner_data_flag) {
        if (owner_data_state.size() < static_cast<usize>(owner_data_count)) owner_data_state.resize(owner_data_count, 0);
        owner_data_state[i] = state;
    } else {
        items[i].state = state;
    }
}

i32 listview_next_item(const ListViewModel& model, i32 start, u32 flags) {
    // LVNI_ALL 0, FOCUSED 1, SELECTED 2, CUT 4, DROPHILITED 8, PREVIOUS 0x20;
    // ABOVE/BELOW/TOLEFT/TORIGHT 0x100..0x800 move in the report layout (one
    // column of rows): above = previous row, below = next row.
    const u32 need = flags & 0xF;
    const i32 n = model.count();
    const bool backward = (flags & 0x20) || (flags & 0x100) || (flags & 0x400);
    const bool directional = (flags & 0xF00) != 0;
    auto matches = [&](i32 i) {
        const u32 s = model.item_state(i);
        if ((need & 1) && !(s & LVIS_FOCUSED)) return false;
        if ((need & 2) && !(s & LVIS_SELECTED)) return false;
        if ((need & 4) && !(s & LVIS_CUT)) return false;
        if ((need & 8) && !(s & LVIS_DROPHILITED)) return false;
        return true;
    };
    if (directional && (flags & 0xC00) && !(flags & 0x300)) return -1;  // left/right: one column
    if (start < -1 || start >= n) return -1;  // listview_probe next_oob
    if (backward) {
        if (start < 0) return -1;  // listview_probe next_above_m1
        for (i32 i = start - 1; i >= 0; --i) if (matches(i)) return i;
        return -1;
    }
    for (i32 i = start + 1; i < n; ++i) if (matches(i)) return i;
    return -1;
}

// =============================================================================
// Guest-structure helpers
// =============================================================================

namespace {

constexpr u32 LVM_FIRST = 0x1000;
constexpr u32 HDM_FIRST = 0x1200;
constexpr i32 LVN_ITEMCHANGING = -100, LVN_ITEMCHANGED = -101, LVN_INSERTITEM = -102,
              LVN_DELETEITEM = -103, LVN_DELETEALLITEMS = -104, LVN_COLUMNCLICK = -108,
              LVN_ITEMACTIVATE = -114, LVN_GETDISPINFOA = -150, LVN_GETDISPINFOW = -177,
              LVN_KEYDOWN = -155, LVN_ODCACHEHINT = -113;
constexpr i32 NM_CLICK = -2, NM_DBLCLK = -3, NM_RETURN = -4, NM_RCLICK = -5, NM_SETFOCUS = -7,
              NM_KILLFOCUS = -8;
constexpr u32 LVIF_TEXT = 1, LVIF_IMAGE = 2, LVIF_PARAM = 4, LVIF_STATE = 8, LVIF_INDENT = 0x10,
              LVIF_DI_SETITEM = 0x1000;
constexpr u32 LVCF_FMT = 1, LVCF_WIDTH = 2, LVCF_TEXT = 4, LVCF_SUBITEM = 8, LVCF_IMAGE = 0x10,
              LVCF_ORDER = 0x20, LVCF_MINWIDTH = 0x40, LVCF_DEFAULTWIDTH = 0x80, LVCF_IDEALWIDTH = 0x100;
constexpr u32 WM_NOTIFY_ = 0x004E, WM_CONTEXTMENU_ = 0x007B;

void unimplemented(const char* what) {
    static std::mutex mutex;
    static std::vector<std::string> seen;
    std::lock_guard lock(mutex);
    if (std::find(seen.begin(), seen.end(), what) != seen.end()) return;
    seen.emplace_back(what);
    std::fprintf(stderr, "[vitreo] UNIMPLEMENTED comctl32!%s\n", what);
}

std::u16string read_text(Marshaler& m, GuestAddr p, bool wide, i32 max = 0x7FFFFFFF) {
    std::u16string out;
    if (p == 0) return out;
    if (wide) {
        for (i32 i = 0; i < max && i < 65536; ++i) {
            const u16 ch = m.read_u16(p + static_cast<GuestAddr>(i) * 2).value_or(0);
            if (ch == 0) break;
            out.push_back(ch);
        }
    } else {
        auto s = m.read_ansi_string(p);
        if (s.is_ok()) for (wchar_t c : ansi_text::text_from_acp(s.value())) out.push_back(static_cast<char16_t>(c));
    }
    return out;
}

/// Copy into a caller buffer of @p cch characters; returns characters written.
i32 write_text(Marshaler& m, GuestAddr p, const std::u16string& text, i32 cch, bool wide) {
    if (p == 0 || cch <= 0) return 0;
    if (wide) {
        const i32 n = std::min<i32>(static_cast<i32>(text.size()), cch - 1);
        for (i32 i = 0; i < n; ++i) (void)m.write_u16(p + static_cast<GuestAddr>(i) * 2, text[i]);
        (void)m.write_u16(p + static_cast<GuestAddr>(n) * 2, 0);
        return n;
    }
    std::string a = ansi_text::text_to_acp(std::wstring(text.begin(), text.end()));
    if (static_cast<i32>(a.size()) >= cch) a.resize(static_cast<usize>(cch - 1));
    (void)m.memory().write_bytes(p, reinterpret_cast<const u8*>(a.data()), a.size());
    (void)m.write_u8(p + a.size(), 0);
    return static_cast<i32>(a.size());
}

/// LVITEM field offsets (W and A share the layout).
struct LvItemLayout {
    u32 mask = 0, item = 4, subitem = 8, state = 12, state_mask = 16, text, cch, image, lparam, indent;
    explicit LvItemLayout(bool x64)
        : text(x64 ? 24 : 20), cch(x64 ? 32 : 24), image(x64 ? 36 : 28), lparam(x64 ? 40 : 32),
          indent(x64 ? 48 : 36) {}
};

/// LVCOLUMN field offsets.
struct LvColumnLayout {
    u32 mask = 0, fmt = 4, cx = 8, text, cch, subitem, image, order, cx_min, cx_default, cx_ideal;
    explicit LvColumnLayout(bool x64)
        : text(x64 ? 16 : 12), cch(x64 ? 24 : 16), subitem(x64 ? 28 : 20), image(x64 ? 32 : 24),
          order(x64 ? 36 : 28), cx_min(x64 ? 40 : 32), cx_default(x64 ? 44 : 36),
          cx_ideal(x64 ? 48 : 40) {}
};

/// Per-thread guest scratch for notification structures (nested sends
/// stack their allocations).
struct Scratch {
    GuestAddr base = 0;
    u32 used = 0;
    const void* memory = nullptr;  ///< the GuestMemory base was mapped in
};
thread_local Scratch t_scratch;
constexpr u32 kScratchSize = 0x10000;

struct ScratchFrame {
    u32 saved;
    ScratchFrame() : saved(t_scratch.used) {}
    ~ScratchFrame() { t_scratch.used = saved; }
};

GuestAddr scratch_alloc(Marshaler& m, u32 bytes) {
    // A thread can serve another guest address space later (one per test);
    // the scratch belongs to the one it was mapped in.
    if (t_scratch.base == 0 || t_scratch.memory != &m.memory() ||
        !m.memory().is_mapped(t_scratch.base, kScratchSize)) {
        t_scratch.base = m.memory().map_first_fit(0x10000000, kScratchSize, MemoryProtection::ReadWrite);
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

thread_local int t_flush_depth = 0;
/// List views whose owner thread was woken for a cross-thread change.
std::mutex g_listview_wake_mutex;
std::unordered_set<windowing::HWND> g_listview_wake_pending;

} // namespace

// =============================================================================
// Notifications
// =============================================================================

namespace {
u32 nmhdr_size(bool x64) { return x64 ? 24u : 12u; }
} // namespace

u64 MessageSendManager::listview_notify(Marshaler& m, windowing::HWND hwnd, GuestAddr nm, i32 code) {
    auto* win = m_hwnd_mgr.find(hwnd);
    if (!win || nm == 0) return 0;
    const bool x64 = m.cpu_is_64bit();
    if (x64) {
        (void)m.write_u64(nm, hwnd);
        (void)m.write_u64(nm + 8, win->ctrl_id);
        (void)m.write_u32(nm + 16, static_cast<u32>(code));
    } else {
        (void)m.write_u32(nm, hwnd);
        (void)m.write_u32(nm + 4, win->ctrl_id);
        (void)m.write_u32(nm + 8, static_cast<u32>(code));
    }
    return send_message(control_notify_target(hwnd), WM_NOTIFY_, win->ctrl_id, nm);
}

/// NMLISTVIEW / NMITEMACTIVATE: iItem, iSubItem, uNewState, uOldState,
/// uChanged, ptAction, lParam (+ uKeyFlags).
u64 MessageSendManager::listview_notify_item(Marshaler& m, windowing::HWND hwnd, i32 code, i32 item,
                                             i32 subitem, u32 new_state, u32 old_state, u32 changed,
                                             i32 x, i32 y, u64 lparam, u32 key_flags) {
    ScratchFrame frame;
    const bool x64 = m.cpu_is_64bit();
    const GuestAddr nm = scratch_alloc(m, 80);
    if (nm == 0) return 0;
    const GuestAddr b = nm + nmhdr_size(x64);
    (void)m.write_u32(b, static_cast<u32>(item));
    (void)m.write_u32(b + 4, static_cast<u32>(subitem));
    (void)m.write_u32(b + 8, new_state);
    (void)m.write_u32(b + 12, old_state);
    (void)m.write_u32(b + 16, changed);
    (void)m.write_u32(b + 20, static_cast<u32>(x));
    (void)m.write_u32(b + 24, static_cast<u32>(y));
    if (x64) { (void)m.write_u64(nm + 56, lparam); (void)m.write_u32(nm + 64, key_flags); }
    else { (void)m.write_u32(nm + 40, static_cast<u32>(lparam)); (void)m.write_u32(nm + 44, key_flags); }
    return listview_notify(m, hwnd, nm, code);
}

bool MessageSendManager::listview_change_state(Marshaler& m, windowing::HWND hwnd, i32 index,
                                               u32 state, u32 mask) {
    // LVN_ITEMCHANGING (TRUE vetoes) then the change, then LVN_ITEMCHANGED
    // (Learn LVM_SETITEMSTATE / LVN_ITEMCHANGED). The single-selection
    // style drops other selections first.
    u32 old_state, new_state;
    u64 lparam;
    bool single;
    {
        std::lock_guard lock(m_control_state_mutex);
        auto it = m_listviews.find(hwnd);
        if (it == m_listviews.end() || index < 0 || index >= it->second.count()) return false;
        old_state = it->second.item_state(index);
        new_state = (old_state & ~mask) | (state & mask);
        lparam = it->second.owner_data() ? 0 : it->second.items[index].lparam;
        auto* win = m_hwnd_mgr.find(hwnd);
        single = win && (win->style & LVS_SINGLESEL);
    }
    if (new_state == old_state) return true;
    // listview_probe setstate_focus0: LVN_ITEMCHANGING for the new state,
    // then the item that loses the focus (or, single-select, the selection)
    // changes with both its notifications, then this item changes and
    // LVN_ITEMCHANGED follows.
    if (listview_notify_item(m, hwnd, LVN_ITEMCHANGING, index, 0, new_state, old_state, LVIF_STATE, 0, 0,
                             lparam, 0) != 0)
        return false;
    if (single && (new_state & LVIS_SELECTED) && !(old_state & LVIS_SELECTED)) {
        i32 other = -1;
        for (;;) {
            {
                std::lock_guard lock(m_control_state_mutex);
                other = listview_next_item(m_listviews[hwnd], other, 2);
                while (other == index) other = listview_next_item(m_listviews[hwnd], other, 2);
            }
            if (other < 0) break;
            (void)listview_change_state(m, hwnd, other, 0, LVIS_SELECTED);
        }
    }
    if ((new_state & LVIS_FOCUSED) && !(old_state & LVIS_FOCUSED)) {
        i32 other = -1;
        {
            std::lock_guard lock(m_control_state_mutex);
            other = listview_next_item(m_listviews[hwnd], -1, 1);
        }
        if (other >= 0 && other != index) (void)listview_change_state(m, hwnd, other, 0, LVIS_FOCUSED);
    }
    {
        std::lock_guard lock(m_control_state_mutex);
        auto& model = m_listviews[hwnd];
        if (index >= model.count()) return false;
        model.set_item_state(index, new_state);
        if ((new_state & LVIS_FOCUSED) && (new_state & LVIS_SELECTED) && model.selection_mark < 0)
            model.selection_mark = index;
        model.rows_dirty = true;
        m_listview_selection_dirty.insert(hwnd);
    }
    (void)listview_notify_item(m, hwnd, LVN_ITEMCHANGED, index, 0, new_state, old_state, LVIF_STATE, 0, 0,
                               lparam, 0);
    return true;
}

// =============================================================================
// Presentation
// =============================================================================

void MessageSendManager::listview_resolve_rows(Marshaler& m, windowing::HWND hwnd, i32 first, i32 last) {
    // LVN_GETDISPINFO for every callback field of rows [first, last].
    const bool x64 = m.cpu_is_64bit();
    const LvItemLayout L(x64);
    for (i32 i = first; i <= last; ++i) {
        bool owner, unicode;
        i32 ncols;
        std::vector<i32> callback_subitems;
        bool image_callback = false;
        u32 state_mask = 0;
        u64 lparam = 0;
        {
            std::lock_guard lock(m_control_state_mutex);
            auto& model = m_listviews[hwnd];
            if (i >= model.count()) break;
            owner = model.owner_data();
            unicode = model.unicode;
            ncols = std::max<i32>(1, model.column_count());
            state_mask = model.callback_mask;
            if (!owner) {
                auto& item = model.items[i];
                if (item.resolved) continue;
                item.shown.assign(static_cast<usize>(ncols), {});
                for (i32 c = 0; c < ncols; ++c) {
                    // Column c shows subitem c; a subitem never set is a
                    // callback (listview_probe plain1: LVN_GETDISPINFO).
                    const i32 sub = c;
                    if (static_cast<usize>(sub) >= item.text.size() || !item.text[sub]) callback_subitems.push_back(sub);
                    else item.shown[c] = *item.text[sub];
                }
                image_callback = item.image == I_IMAGECALLBACK;
                item.shown_image = image_callback ? -1 : item.image;
                lparam = item.lparam;
            } else {
                for (i32 c = 0; c < ncols; ++c)
                    callback_subitems.push_back(c);
                image_callback = true;
            }
        }
        std::vector<std::u16string> texts(callback_subitems.size());
        i32 image = -1;
        // One LVN_GETDISPINFO per callback field; an image callback rides on
        // subitem 0's request, or gets its own when the label is stored.
        const bool image_alone = image_callback &&
            std::find(callback_subitems.begin(), callback_subitems.end(), 0) == callback_subitems.end();
        const usize requests = callback_subitems.size() + (image_alone ? 1u : 0u);
        for (usize k = 0; k < requests; ++k) {
            const i32 sub = k < callback_subitems.size() ? callback_subitems[k] : 0;
            ScratchFrame frame;
            const u32 hdr = nmhdr_size(x64);
            const GuestAddr nm = scratch_alloc(m, hdr + 96 + 1040);
            if (nm == 0) break;
            const GuestAddr item = nm + hdr;
            const GuestAddr buf = nm + hdr + 96;
            u32 mask = k < callback_subitems.size() ? LVIF_TEXT : 0;
            if (sub == 0 && image_callback) mask |= LVIF_IMAGE;
            if (sub == 0 && state_mask) mask |= LVIF_STATE;
            (void)m.write_u32(item + L.mask, mask);
            (void)m.write_u32(item + L.item, static_cast<u32>(i));
            (void)m.write_u32(item + L.subitem, static_cast<u32>(sub));
            (void)m.write_u32(item + L.state_mask, state_mask);
            (void)m.write_ptr(item + L.text, buf);
            (void)m.write_u32(item + L.cch, 520);
            (void)m.write_ptr(item + L.lparam, lparam);
            (void)listview_notify(m, hwnd, nm, unicode ? LVN_GETDISPINFOW : LVN_GETDISPINFOA);
            if (mask & LVIF_TEXT) {
                const GuestAddr p = static_cast<GuestAddr>(m.read_ptr(item + L.text).value_or(0));
                const bool callback_ptr = x64 ? p == static_cast<GuestAddr>(~0ull) : p == 0xFFFFFFFFull;
                if (p != 0 && !callback_ptr && k < texts.size()) texts[k] = read_text(m, p, unicode);
            }
            if (mask & LVIF_IMAGE) image = static_cast<i32>(m.read_u32(item + L.image).value_or(0));
            const u32 out_mask = m.read_u32(item + L.mask).value_or(0);
            if ((out_mask & LVIF_DI_SETITEM) && !owner) {
                std::lock_guard lock(m_control_state_mutex);
                auto& model = m_listviews[hwnd];
                if (i < model.count() && static_cast<usize>(sub) < model.items[i].text.size()) {
                    if ((mask & LVIF_TEXT) && k < texts.size()) model.items[i].text[sub] = texts[k];
                    if (mask & LVIF_IMAGE) model.items[i].image = image;
                }
            }
        }
        {
            std::lock_guard lock(m_control_state_mutex);
            auto& model = m_listviews[hwnd];
            if (i >= model.count()) break;
            if (!owner) {
                auto& it = model.items[i];
                for (usize k = 0; k < callback_subitems.size(); ++k) {
                    const i32 c = callback_subitems[k];
                    if (static_cast<usize>(c) < it.shown.size()) it.shown[c] = texts[k];
                }
                if (image_callback) it.shown_image = image;
                it.resolved = true;
            } else {
                // Owner data rows are cached in the owner-data row store.
                ListViewItem row;
                row.shown.assign(static_cast<usize>(ncols), {});
                for (usize k = 0; k < callback_subitems.size() && k < row.shown.size(); ++k) row.shown[k] = texts[k];
                row.shown_image = image;
                row.resolved = true;
                m_listview_owner_rows[hwnd][i] = std::move(row);
            }
        }
    }
}

void MessageSendManager::present_listview(Marshaler& m, windowing::HWND hwnd) {
    auto* win = m_hwnd_mgr.find(hwnd);
    if (!win) return;
    bool structure_dirty;
    windowing::CocoaBridge::ListViewStructure structure;
    i32 count, first, last;
    {
        std::lock_guard lock(m_control_state_mutex);
        auto& model = m_listviews[hwnd];
        structure_dirty = model.structure_dirty;
        model.structure_dirty = false;
        const i32 view = model.view >= 0 ? model.view : static_cast<i32>(win->style & LVS_TYPEMASK);
        structure.report = view == LVS_REPORT;
        structure.header = structure.report && !(win->style & LVS_NOCOLUMNHEADER);
        structure.single_select = (win->style & LVS_SINGLESEL) != 0;
        structure.grid = (model.ex_style & LVS_EX_GRIDLINES) != 0;
        structure.sortable_header = !(win->style & LVS_NOSORTHEADER);
        structure.row_height = model.row_height;
        structure.count = model.count();
        std::vector<i32> order(model.columns.size());
        for (usize c = 0; c < order.size(); ++c) order[c] = static_cast<i32>(c);
        std::stable_sort(order.begin(), order.end(), [&](i32 a, i32 b) { return model.columns[a].order < model.columns[b].order; });
        if (structure.report) {
            for (i32 c : order) structure.columns.push_back({model.columns[c].text, model.columns[c].cx, model.columns[c].fmt, c});
        }
        if (structure.columns.empty()) structure.columns.push_back({u"", std::max(100, win->client_rect.right - win->client_rect.left), 0, 0});
        count = model.count();
        first = std::max(0, model.top_index - 4);
        last = std::min(count - 1, model.top_index + std::max(model.visible_rows, 40) + 4);
        if (m_image_list_services.size && model.image_lists[1])
            (void)m_image_list_services.size(static_cast<u32>(model.image_lists[1]), structure.image_cx, structure.image_cy);
    }
    if (structure_dirty) m_bridge.listview_set_structure(hwnd, structure);
    if (count <= 0) return;
    listview_resolve_rows(m, hwnd, first, last);
    std::vector<windowing::CocoaBridge::ListViewRow> rows;
    std::vector<i32> images_used;
    u64 small_list = 0;
    {
        std::lock_guard lock(m_control_state_mutex);
        auto& model = m_listviews[hwnd];
        small_list = model.image_lists[1];
        const i32 n = model.count();
        last = std::min(last, n - 1);
        for (i32 i = first; i <= last; ++i) {
            windowing::CocoaBridge::ListViewRow row;
            const ListViewItem* item = nullptr;
            if (model.owner_data()) {
                auto& rows_map = m_listview_owner_rows[hwnd];
                auto it = rows_map.find(i);
                if (it != rows_map.end()) item = &it->second;
            } else {
                item = &model.items[i];
            }
            if (item) {
                std::vector<i32> order(model.columns.size());
                for (usize c = 0; c < order.size(); ++c) order[c] = static_cast<i32>(c);
                std::stable_sort(order.begin(), order.end(), [&](i32 a, i32 b) { return model.columns[a].order < model.columns[b].order; });
                if (order.empty()) order.push_back(0);
                for (i32 c : order) row.texts.push_back(static_cast<usize>(c) < item->shown.size() ? item->shown[c] : u"");
                row.image = item->shown_image;
            }
            row.state = model.item_state(i);
            if (row.image >= 0) images_used.push_back(row.image);
            rows.push_back(std::move(row));
        }
    }
    // Images the rows use, from the small image list (report view).
    if (small_list && m_image_list_services.display_rgba) {
        const u64 generation = m_image_list_services.generation ? m_image_list_services.generation(static_cast<u32>(small_list)) : 0;
        bool reset = false;
        {
            std::lock_guard lock(m_control_state_mutex);
            auto& model = m_listviews[hwnd];
            if (model.presented_image_generation != (generation ^ small_list)) {
                reset = true;
                model.presented_image_generation = generation ^ small_list;
                m_listview_images_sent[hwnd].clear();
            }
        }
        std::vector<std::pair<i32, windowing::CocoaBridge::ListViewImage>> images;
        std::sort(images_used.begin(), images_used.end());
        images_used.erase(std::unique(images_used.begin(), images_used.end()), images_used.end());
        for (i32 index : images_used) {
            {
                std::lock_guard lock(m_control_state_mutex);
                if (!m_listview_images_sent[hwnd].insert(index).second) continue;
            }
            windowing::CocoaBridge::ListViewImage image;
            if (m_image_list_services.display_rgba(static_cast<u32>(small_list), index, image.rgba, image.cx, image.cy))
                images.emplace_back(index, std::move(image));
        }
        if (reset || !images.empty()) m_bridge.listview_set_images(hwnd, std::move(images), reset);
    }
    m_bridge.listview_set_rows(hwnd, first, std::move(rows));
}

void MessageSendManager::flush_listviews(Marshaler& m) {
    if (t_flush_depth > 0) return;
    ++t_flush_depth;
    const u32 tid = ThreadManager::get_current_thread_id_static();
    std::vector<windowing::HWND> mine;
    {
        std::lock_guard lock(m_control_state_mutex);
        for (auto& [hwnd, model] : m_listviews) {
            auto owner = m_hwnd_mgr.owner_thread_id(hwnd);
            if (owner && *owner == tid) mine.push_back(hwnd);
        }
    }
    flush_comboexes(m, tid);
    for (windowing::HWND hwnd : mine) {
        {
            std::lock_guard lock(g_listview_wake_mutex);
            g_listview_wake_pending.erase(hwnd);
        }
        std::vector<windowing::CocoaBridge::ListViewEvent> events;
        (void)m_bridge.listview_take_events(hwnd, events);
        for (const auto& e : events) listview_apply_event(m, hwnd, e);
        bool dirty;
        {
            std::lock_guard lock(m_control_state_mutex);
            auto it = m_listviews.find(hwnd);
            if (it == m_listviews.end()) continue;
            dirty = it->second.structure_dirty || it->second.rows_dirty;
            it->second.rows_dirty = false;
        }
        if (dirty && windowing::diag::win_diag()) std::fprintf(stderr, "[lv] present hwnd=0x%x tid=%u\n", hwnd, tid);
        if (dirty) present_listview(m, hwnd);
        bool selection_dirty = false;
        std::vector<i32> selected;
        i32 focus = -1;
        {
            std::lock_guard lock(m_control_state_mutex);
            selection_dirty = m_listview_selection_dirty.erase(hwnd) != 0;
            if (selection_dirty) {
                auto& model = m_listviews[hwnd];
                for (i32 i = listview_next_item(model, -1, 2); i >= 0; i = listview_next_item(model, i, 2)) selected.push_back(i);
                focus = listview_next_item(model, -1, 1);
            }
        }
        if (selection_dirty) m_bridge.listview_set_selection(hwnd, selected, focus);
    }
    --t_flush_depth;
}

void MessageSendManager::listview_apply_event(Marshaler& m, windowing::HWND hwnd,
                                              const windowing::CocoaBridge::ListViewEvent& e) {
    using E = windowing::CocoaBridge::ListViewEvent;
    auto* win = m_hwnd_mgr.find(hwnd);
    if (!win) return;
    auto subitem_of = [&](i32 column) {
        std::lock_guard lock(m_control_state_mutex);
        auto& model = m_listviews[hwnd];
        std::vector<i32> order(model.columns.size());
        for (usize c = 0; c < order.size(); ++c) order[c] = static_cast<i32>(c);
        std::stable_sort(order.begin(), order.end(), [&](i32 a, i32 b) { return model.columns[a].order < model.columns[b].order; });
        return column >= 0 && static_cast<usize>(column) < order.size() ? order[column] : 0;
    };
    auto lparam_of = [&](i32 row) -> u64 {
        std::lock_guard lock(m_control_state_mutex);
        auto& model = m_listviews[hwnd];
        return (!model.owner_data() && row >= 0 && row < model.count()) ? model.items[row].lparam : 0;
    };
    switch (e.kind) {
    case E::Selection: {
        // The user changed the selection: deselect what left it, select
        // what joined it, move the focus -- each with its notifications.
        std::vector<i32> current;
        {
            std::lock_guard lock(m_control_state_mutex);
            auto& model = m_listviews[hwnd];
            for (i32 i = listview_next_item(model, -1, 2); i >= 0; i = listview_next_item(model, i, 2)) current.push_back(i);
        }
        for (i32 i : current)
            if (std::find(e.selection.begin(), e.selection.end(), i) == e.selection.end())
                (void)listview_change_state(m, hwnd, i, 0, LVIS_SELECTED);
        for (i32 i : e.selection) {
            const u32 bits = LVIS_SELECTED | (i == e.focus ? LVIS_FOCUSED : 0u);
            (void)listview_change_state(m, hwnd, i, bits, bits);
        }
        if (e.focus >= 0) (void)listview_change_state(m, hwnd, e.focus, LVIS_FOCUSED, LVIS_FOCUSED);
        {
            std::lock_guard lock(m_control_state_mutex);
            m_listviews[hwnd].selection_mark = e.focus;
            m_listview_selection_dirty.erase(hwnd);  // AppKit already shows it
        }
        break;
    }
    case E::Click:
        (void)listview_notify_item(m, hwnd, NM_CLICK, e.row, subitem_of(e.column), 0, 0, 0, e.x, e.y,
                                   lparam_of(e.row), e.modifiers);
        break;
    case E::DoubleClick:
        (void)listview_notify_item(m, hwnd, NM_DBLCLK, e.row, subitem_of(e.column), 0, 0, 0, e.x, e.y,
                                   lparam_of(e.row), e.modifiers);
        if (e.row >= 0)
            (void)listview_notify_item(m, hwnd, LVN_ITEMACTIVATE, e.row, subitem_of(e.column), 0, 0, 0, e.x, e.y,
                                       lparam_of(e.row), e.modifiers);
        break;
    case E::RightClick: {
        // NM_RCLICK and WM_CONTEXTMENU come from the list view's own
        // WM_RBUTTONDOWN handling, in order with the message: a subclass
        // that takes WM_RBUTTONDOWN itself (and never calls the class
        // procedure) gets neither, as on Windows. AppKit saw the click
        // first; keep where it landed for that message.
        std::lock_guard lock(m_control_state_mutex);
        m_listview_pending_rclick[hwnd] = e;
        break;
    }
    case E::ColumnClick: {
        // Learn LVS_NOSORTHEADER: "column headers do not work like buttons";
        // a click on one carries out no action, so no LVN_COLUMNCLICK.
        bool sorting_header = true;
        if (auto* w = m_hwnd_mgr.find(hwnd)) sorting_header = !(w->style & LVS_NOSORTHEADER);
        if (sorting_header)
            (void)listview_notify_item(m, hwnd, LVN_COLUMNCLICK, -1, subitem_of(e.column), 0, 0, 0, 0, 0, 0, 0);
        break;
    }
    case E::Key: {
        // The list view's WM_KEYDOWN goes through the window procedure
        // (subclasses see it), which sends LVN_KEYDOWN and, for Enter,
        // NM_RETURN (Learn LVN_KEYDOWN / NM_RETURN (list view)).
        listview_send_to_control(m, hwnd, windowing::WM::KEYDOWN, e.vk, 1);
        break;
    }
    case E::Scrolled: {
        std::lock_guard lock(m_control_state_mutex);
        auto& model = m_listviews[hwnd];
        model.top_index = e.first;
        model.visible_rows = std::max(1, e.last - e.first + 1);
        model.rows_dirty = true;
        break;
    }
    case E::NeedRows: {
        std::lock_guard lock(m_control_state_mutex);
        auto& model = m_listviews[hwnd];
        model.top_index = std::max(0, e.first);
        model.visible_rows = std::max(1, e.last - e.first + 1);
        model.rows_dirty = true;
        break;
    }
    case E::ColumnResized: {
        std::lock_guard lock(m_control_state_mutex);
        auto& model = m_listviews[hwnd];
        const i32 c = subitem_of_locked(model, e.column);
        if (c >= 0 && c < model.column_count()) model.columns[c].cx = e.width;
        break;
    }
    case E::FocusIn: {
        ScratchFrame frame;
        (void)listview_notify(m, hwnd, scratch_alloc(m, 32), NM_SETFOCUS);
        break;
    }
    case E::FocusOut: {
        ScratchFrame frame;
        (void)listview_notify(m, hwnd, scratch_alloc(m, 32), NM_KILLFOCUS);
        break;
    }
    }
}

void MessageSendManager::listview_right_click(Marshaler& m, windowing::HWND hwnd,
                                              const windowing::CocoaBridge::ListViewEvent& e) {
    i32 sub = 0;
    u64 item_lparam = 0;
    {
        std::lock_guard lock(m_control_state_mutex);
        auto& model = m_listviews[hwnd];
        sub = std::max(0, subitem_of_locked(model, e.column));
        if (!model.owner_data() && e.row >= 0 && e.row < model.count()) item_lparam = model.items[e.row].lparam;
    }
    VITREO_TRACE("[listview] NM_RCLICK hwnd=0x%x row=%d column=%d at %d,%d\n", hwnd, e.row, e.column, e.x, e.y);
    const u64 r = listview_notify_item(m, hwnd, NM_RCLICK, e.row, sub, 0, 0, 0, e.x, e.y, item_lparam,
                                       e.modifiers);
    if (r == 0) {
        // DefWindowProc: WM_CONTEXTMENU(hwnd, screen point) after an
        // unhandled right click (Learn WM_CONTEXTMENU).
        const auto origin = client_origin_to_desktop(m_hwnd_mgr, hwnd);
        const u64 lp = (static_cast<u32>(e.x + origin.x) & 0xFFFF) |
                       ((static_cast<u32>(e.y + origin.y) & 0xFFFF) << 16);
        listview_send_to_control(m, hwnd, WM_CONTEXTMENU_, hwnd, lp);
    }
}

void MessageSendManager::listview_send_to_control(Marshaler& m, windowing::HWND hwnd, u32 msg, u64 wParam,
                                                  u64 lParam) {
    // Through the window procedure when one is installed (a subclass sees
    // it and calls the class procedure), else straight to the class.
    if (wndproc_for(hwnd) != 0) { (void)send_message(hwnd, msg, wParam, lParam); return; }
    const u64 saved = m.return_value();
    (void)dispatch_listview_control(m, hwnd, msg, wParam, lParam);
    m.set_return(saved);
}

i32 MessageSendManager::subitem_of_locked(const ListViewModel& model, i32 column) {
    std::vector<i32> order(model.columns.size());
    for (usize c = 0; c < order.size(); ++c) order[c] = static_cast<i32>(c);
    std::stable_sort(order.begin(), order.end(), [&](i32 a, i32 b) { return model.columns[a].order < model.columns[b].order; });
    return column >= 0 && static_cast<usize>(column) < order.size() ? order[column] : -1;
}

i32 MessageSendManager::listview_ask_text(Marshaler& m, windowing::HWND hwnd, i32 item, i32 sub,
                                          GuestAddr buf, i32 cch, bool wide) {
    // A callback field read through LVM_GETITEM / LVM_GETITEMTEXT: the
    // control asks the parent with the caller's buffer and size
    // (listview_probe cb1: mask LVIF_TEXT, cchTextMax = the caller's), then
    // copies a returned string pointer into that buffer.
    const bool x64 = m.cpu_is_64bit();
    const LvItemLayout L(x64);
    bool unicode = true;
    u64 lparam = 0;
    {
        std::lock_guard lock(m_control_state_mutex);
        auto& model = m_listviews[hwnd];
        unicode = model.unicode;
        if (!model.owner_data() && item >= 0 && item < model.count()) lparam = model.items[item].lparam;
    }
    ScratchFrame frame;
    const u32 hdr = nmhdr_size(x64);
    const GuestAddr nm = scratch_alloc(m, hdr + 96);
    if (nm == 0) return 0;
    const GuestAddr it = nm + hdr;
    (void)m.write_u32(it + L.mask, LVIF_TEXT);
    (void)m.write_u32(it + L.item, static_cast<u32>(item));
    (void)m.write_u32(it + L.subitem, static_cast<u32>(sub));
    (void)m.write_ptr(it + L.text, buf);
    (void)m.write_u32(it + L.cch, static_cast<u32>(cch));
    (void)m.write_ptr(it + L.lparam, lparam);
    (void)listview_notify(m, hwnd, nm, unicode ? LVN_GETDISPINFOW : LVN_GETDISPINFOA);
    const GuestAddr p = static_cast<GuestAddr>(m.read_ptr(it + L.text).value_or(0));
    if (p == 0 || buf == 0 || cch <= 0) return 0;
    const std::u16string t = read_text(m, p, unicode, cch);
    return write_text(m, buf, t, cch, wide);
}

// =============================================================================
// The class procedure
// =============================================================================

bool MessageSendManager::dispatch_listview_control(Marshaler& m, windowing::HWND hwnd, u32 msg,
                                                   u64 wParam, u64 lParam) {
    auto* win = window_data(hwnd);
    if (!win) return false;
    auto name = win->control_class_name();
    for (auto& c : name) c = static_cast<wchar_t>(std::towlower(c));
    if (name == L"sysheader32") return dispatch_listview_header(m, hwnd, msg, wParam, lParam);
    if (name != L"syslistview32") return false;
    const bool x64 = m.cpu_is_64bit();
    const LvItemLayout L(x64);
    const LvColumnLayout C(x64);
    u64 result = 0;
    bool present = false;
    std::unique_lock lock(m_control_state_mutex);
    auto& model = m_listviews[hwnd];
    if (model.items.empty() && model.columns.empty() && !model.owner_data_flag && (win->style & LVS_OWNERDATA))
        model.owner_data_flag = true;
    const bool ansi_msg_text = false;
    (void)ansi_msg_text;
    auto read_item_into = [&](GuestAddr p, bool wide, ListViewItem& item, i32 sub, bool insert) {
        const u32 mask = m.read_u32(p + L.mask).value_or(0);
        if (mask & LVIF_TEXT) {
            const GuestAddr t = static_cast<GuestAddr>(m.read_ptr(p + L.text).value_or(0));
            const bool cb = x64 ? t == static_cast<GuestAddr>(~0ull) : t == 0xFFFFFFFFull;
            // Subitems never set stay callbacks (listview_probe plain1).
            if (static_cast<usize>(sub) >= item.text.size()) item.text.resize(static_cast<usize>(sub) + 1, std::nullopt);
            if (cb) item.text[sub] = std::nullopt;
            else item.text[sub] = read_text(m, t, wide);
        } else if (insert && item.text.empty()) {
            item.text.resize(1, std::u16string{});  // LVIF_TEXT absent: empty label
        }
        if (sub == 0) {
            if (mask & LVIF_IMAGE) item.image = static_cast<i32>(m.read_u32(p + L.image).value_or(0));
            if (mask & LVIF_PARAM) item.lparam = m.read_ptr(p + L.lparam).value_or(0);
            if (mask & LVIF_INDENT) item.indent = static_cast<i32>(m.read_u32(p + L.indent).value_or(0));
        }
        item.resolved = false;
        return mask;
    };

    switch (msg) {
    case LVM_FIRST + 0x00: result = model.bk_color; break;                          // GETBKCOLOR
    case LVM_FIRST + 0x01: model.bk_color = static_cast<u32>(lParam); result = 1; break;  // SETBKCOLOR
    case LVM_FIRST + 0x02: result = wParam < 3 ? model.image_lists[wParam] : 0; break;    // GETIMAGELIST
    case LVM_FIRST + 0x03:                                                            // SETIMAGELIST
        if (wParam < 3) {
            result = model.image_lists[wParam];
            model.image_lists[wParam] = lParam;
            model.presented_image_generation = ~0ull;
            if (wParam == 1 && m_image_list_services.size) {
                i32 cx = 16, cy = 16;
                lock.unlock();
                (void)m_image_list_services.size(static_cast<u32>(lParam), cx, cy);
                lock.lock();
                m_listviews[hwnd].row_height = std::max(17, cy + 3);
            }
            m_listviews[hwnd].structure_dirty = true;
            present = true;
        }
        break;
    case LVM_FIRST + 0x04: result = static_cast<u64>(model.count()); break;           // GETITEMCOUNT
    case LVM_FIRST + 0x05: case LVM_FIRST + 0x4B: {                                    // GETITEMA/W
        const bool wide = msg == LVM_FIRST + 0x4B;
        if (lParam == 0) break;
        const i32 i = static_cast<i32>(m.read_u32(lParam + L.item).value_or(0));
        const i32 sub = static_cast<i32>(m.read_u32(lParam + L.subitem).value_or(0));
        if (i < 0 || i >= model.count()) break;
        const u32 mask = m.read_u32(lParam + L.mask).value_or(0);
        if (mask & LVIF_STATE) {
            const u32 sm = m.read_u32(lParam + L.state_mask).value_or(0);
            (void)m.write_u32(lParam + L.state, model.item_state(i) & sm);
        }
        if (!model.owner_data()) {
            const auto& item = model.items[i];
            if (mask & LVIF_TEXT) {
                const GuestAddr buf = static_cast<GuestAddr>(m.read_ptr(lParam + L.text).value_or(0));
                const i32 cch = static_cast<i32>(m.read_u32(lParam + L.cch).value_or(0));
                if (static_cast<usize>(sub) >= item.text.size() || !item.text[sub]) {
                    lock.unlock();
                    (void)listview_ask_text(m, hwnd, i, sub, buf, cch, wide);
                    lock.lock();
                } else {
                    write_text(m, buf, *item.text[sub], cch, wide);
                }
            }
            if (sub == 0) {
                if (mask & LVIF_IMAGE) (void)m.write_u32(lParam + L.image, static_cast<u32>(item.image));
                if (mask & LVIF_PARAM) (void)m.write_ptr(lParam + L.lparam, item.lparam);
                if (mask & LVIF_INDENT) (void)m.write_u32(lParam + L.indent, static_cast<u32>(item.indent));
            }
        } else if (mask & LVIF_TEXT) {
            // LVS_OWNERDATA keeps no item data: the owner is asked
            // (listview_probe od2).
            const GuestAddr buf = static_cast<GuestAddr>(m.read_ptr(lParam + L.text).value_or(0));
            const i32 cch = static_cast<i32>(m.read_u32(lParam + L.cch).value_or(0));
            lock.unlock();
            (void)listview_ask_text(m, hwnd, i, sub, buf, cch, wide);
            lock.lock();
        }
        result = 1;
        break;
    }
    case LVM_FIRST + 0x06: case LVM_FIRST + 0x4C: {                                    // SETITEMA/W
        const bool wide = msg == LVM_FIRST + 0x4C;
        if (lParam == 0) break;
        const i32 i = static_cast<i32>(m.read_u32(lParam + L.item).value_or(0));
        const i32 sub = static_cast<i32>(m.read_u32(lParam + L.subitem).value_or(0));
        if (i < 0 || i >= model.count() || sub < 0) break;
        const u32 mask = m.read_u32(lParam + L.mask).value_or(0);
        if (!model.owner_data()) (void)read_item_into(lParam, wide, model.items[i], sub, false);
        model.rows_dirty = true;
        present = true;
        result = 1;
        if (mask & LVIF_STATE) {
            const u32 st = m.read_u32(lParam + L.state).value_or(0);
            const u32 sm = m.read_u32(lParam + L.state_mask).value_or(0);
            lock.unlock();
            (void)listview_change_state(m, hwnd, i, st, sm);
            lock.lock();
        }
        break;
    }
    case LVM_FIRST + 0x07: case LVM_FIRST + 0x4D: {                                    // INSERTITEMA/W
        const bool wide = msg == LVM_FIRST + 0x4D;
        if (lParam == 0 || model.owner_data()) { result = ~0ull; break; }
        i32 i = static_cast<i32>(m.read_u32(lParam + L.item).value_or(0));
        if (m.read_u32(lParam + L.subitem).value_or(0) != 0) { result = ~0ull; break; }
        ListViewItem item;
        const u32 mask = read_item_into(lParam, wide, item, 0, true);
        u32 st = 0, sm = 0;
        if (mask & LVIF_STATE) {
            st = m.read_u32(lParam + L.state).value_or(0);
            sm = m.read_u32(lParam + L.state_mask).value_or(0);
        }
        item.text.resize(std::max<usize>(item.text.size(), model.columns.size()), std::nullopt);
        if (i < 0 || i > model.count()) i = model.count();
        if ((win->style & (LVS_SORTASCENDING | LVS_SORTDESCENDING)) && item.text[0]) {
            const bool desc = (win->style & LVS_SORTDESCENDING) != 0;
            i = 0;
            while (i < model.count()) {
                const auto& other = model.items[i].text.empty() ? std::optional<std::u16string>{} : model.items[i].text[0];
                if (!other) { ++i; continue; }
                if (desc ? *other < *item.text[0] : *item.text[0] < *other) break;
                ++i;
            }
        }
        model.items.insert(model.items.begin() + i, std::move(item));
        if (model.selection_mark >= i) ++model.selection_mark;
        model.structure_dirty = true;
        model.rows_dirty = true;
        for (auto& it : model.items) it.resolved = it.resolved;  // indices shift: rows re-sent
        for (i32 k = i; k < model.count(); ++k) model.items[k].resolved = false;
        result = static_cast<u64>(i);
        lock.unlock();
        (void)listview_notify_item(m, hwnd, LVN_INSERTITEM, i, 0, 0, 0, 0, 0, 0, 0, 0);
        if (sm) (void)listview_change_state(m, hwnd, i, st, sm);
        lock.lock();
        present = true;
        break;
    }
    case LVM_FIRST + 0x08: {                                                           // DELETEITEM
        // listview_probe deleteitem0: a selected item is deselected and the
        // focus moves to the next item (each with LVN_ITEMCHANGING/CHANGED),
        // then LVN_DELETEITEM, then the item goes.
        const i32 i = static_cast<i32>(wParam);
        if (i < 0 || i >= model.count()) break;
        const u64 lp = model.owner_data() ? 0 : model.items[i].lparam;
        const u32 st = model.item_state(i);
        const i32 n = model.count();
        lock.unlock();
        if (st & LVIS_SELECTED) (void)listview_change_state(m, hwnd, i, 0, LVIS_SELECTED);
        if (st & LVIS_FOCUSED) {
            const i32 next = i + 1 < n ? i + 1 : i - 1;
            if (next >= 0) (void)listview_change_state(m, hwnd, next, LVIS_FOCUSED, LVIS_FOCUSED);
            else (void)listview_change_state(m, hwnd, i, 0, LVIS_FOCUSED);
        }
        (void)listview_notify_item(m, hwnd, LVN_DELETEITEM, i, 0, 0, 0, 0, 0, 0, lp, 0);
        lock.lock();
        auto& md = m_listviews[hwnd];
        if (md.owner_data()) { if (md.owner_data_count > 0) --md.owner_data_count; }
        else if (i < md.count()) md.items.erase(md.items.begin() + i);
        if (md.selection_mark > i) --md.selection_mark;
        else if (md.selection_mark == i) md.selection_mark = std::min(i, md.count() - 1);
        for (i32 k = i; k < md.count() && !md.owner_data(); ++k) md.items[k].resolved = false;
        m_listview_owner_rows[hwnd].clear();
        md.structure_dirty = md.rows_dirty = true;
        m_listview_selection_dirty.insert(hwnd);
        present = true;
        result = 1;
        break;
    }
    case LVM_FIRST + 0x09: {                                                           // DELETEALLITEMS
        lock.unlock();
        ScratchFrame frame;
        const u64 skip = listview_notify_item(m, hwnd, LVN_DELETEALLITEMS, -1, 0, 0, 0, 0, 0, 0, 0, 0);
        if (skip == 0) {
            // listview_probe deleteall: LVN_DELETEITEM last item first.
            i32 n = 0;
            {
                std::lock_guard g(m_control_state_mutex);
                auto& md = m_listviews[hwnd];
                n = md.owner_data() ? 0 : md.count();
            }
            for (i32 i = n - 1; i >= 0; --i) {
                u64 lp = 0;
                {
                    std::lock_guard g(m_control_state_mutex);
                    auto& md = m_listviews[hwnd];
                    if (i >= md.count()) continue;
                    lp = md.items[i].lparam;
                }
                (void)listview_notify_item(m, hwnd, LVN_DELETEITEM, i, 0, 0, 0, 0, 0, 0, lp, 0);
            }
        }
        lock.lock();
        auto& md = m_listviews[hwnd];
        md.items.clear();
        md.owner_data_count = 0;
        md.owner_data_state.clear();
        md.selection_mark = -1;
        md.top_index = 0;
        m_listview_owner_rows[hwnd].clear();
        md.structure_dirty = md.rows_dirty = true;
        m_listview_selection_dirty.insert(hwnd);
        present = true;
        result = 1;
        break;
    }
    case LVM_FIRST + 0x0A: result = model.callback_mask; break;                         // GETCALLBACKMASK
    case LVM_FIRST + 0x0B: model.callback_mask = static_cast<u32>(wParam); result = 1; break;  // SETCALLBACKMASK
    case LVM_FIRST + 0x0C:                                                             // GETNEXTITEM
        result = static_cast<u64>(static_cast<i64>(listview_next_item(model, static_cast<i32>(wParam), static_cast<u32>(lParam))));
        break;
    case LVM_FIRST + 0x0D: case LVM_FIRST + 0x53: {                                    // FINDITEMA/W
        // LVFINDINFO {UINT flags; LPCTSTR psz; LPARAM lParam; POINT pt; UINT vkDirection}
        const bool wide = msg == LVM_FIRST + 0x53;
        result = ~0ull;
        if (lParam == 0) break;
        const u32 flags = m.read_u32(lParam).value_or(0);
        const u32 ps = x64 ? 8u : 4u;
        const GuestAddr psz = static_cast<GuestAddr>(m.read_ptr(lParam + ps).value_or(0));
        const u64 want_lp = m.read_ptr(lParam + 2 * ps).value_or(0);
        const std::u16string want = (flags & 0x2 || flags & 0x8 || flags & 0x4) ? read_text(m, psz, wide) : u"";
        auto lower = [](std::u16string s) { for (auto& c : s) c = static_cast<char16_t>(std::towlower(static_cast<wchar_t>(c))); return s; };
        const std::u16string wl = lower(want);
        const i32 n = model.count();
        const i32 start = static_cast<i32>(wParam);
        if (model.owner_data()) { unimplemented("LVM_FINDITEM on LVS_OWNERDATA (LVN_ODFINDITEM)"); break; }
        for (i32 k = 0; k < n; ++k) {
            const i32 i = start + 1 + k;
            if (i >= n && !(flags & 0x20)) break;  // LVFI_WRAP
            const i32 idx = i % n;
            const auto& item = model.items[idx];
            bool hit = false;
            if (flags & 0x1) hit = item.lparam == want_lp;
            else if (flags & (0x2 | 0x4 | 0x8)) {
                const std::u16string t = lower(!item.text.empty() && item.text[0] ? *item.text[0]
                                               : (!item.shown.empty() ? item.shown[0] : u""));
                hit = (flags & (0x8 | 0x4)) ? t.rfind(wl, 0) == 0 : t == wl;
            }
            if (flags & 0x40) unimplemented("LVM_FINDITEM: LVFI_NEARESTXY");
            if (hit) { result = static_cast<u64>(idx); break; }
        }
        break;
    }
    case LVM_FIRST + 0x0E: case LVM_FIRST + 0x38: {                                    // GETITEMRECT / GETSUBITEMRECT
        const i32 i = static_cast<i32>(wParam);
        if (lParam == 0 || i < 0 || i >= model.count()) break;
        const i32 code = static_cast<i32>(m.read_u32(lParam).value_or(0));
        const i32 sub = msg == LVM_FIRST + 0x38 ? static_cast<i32>(m.read_u32(lParam + 4).value_or(0)) : 0;
        const i32 top = model.header_height * ((win->style & LVS_NOCOLUMNHEADER) ? 0 : 1) +
                        (i - model.top_index) * model.row_height;
        i32 left = 0, right = 0;
        if (msg == LVM_FIRST + 0x38 && sub > 0) {
            for (usize c = 0; c < model.columns.size(); ++c) {
                if (static_cast<i32>(c) == sub) { right = left + model.columns[c].cx; break; }
                left += model.columns[c].cx;
            }
        } else {
            for (const auto& c : model.columns) right += c.cx;
            if (model.columns.empty()) right = win->client_rect.right - win->client_rect.left;
        }
        i32 icon_cx = 16;
        if (m_image_list_services.size && model.image_lists[1]) { i32 cy = 0; (void)m_image_list_services.size(static_cast<u32>(model.image_lists[1]), icon_cx, cy); }
        const i32 col0 = model.columns.empty() ? right : model.columns[0].cx;
        if (code == 1) right = left + 2 + icon_cx;                                // LVIR_ICON
        else if (code == 2) { left = 2 + icon_cx; if (msg != LVM_FIRST + 0x38 || sub == 0) right = col0; }  // LVIR_LABEL
        (void)m.write_u32(lParam, static_cast<u32>(left));
        (void)m.write_u32(lParam + 4, static_cast<u32>(top));
        (void)m.write_u32(lParam + 8, static_cast<u32>(right));
        (void)m.write_u32(lParam + 12, static_cast<u32>(top + model.row_height));
        result = 1;
        break;
    }
    case LVM_FIRST + 0x12: case LVM_FIRST + 0x39: {                                    // HITTEST / SUBITEMHITTEST
        if (lParam == 0) { result = ~0ull; break; }
        const i32 px = static_cast<i32>(m.read_u32(lParam).value_or(0));
        const i32 py = static_cast<i32>(m.read_u32(lParam + 4).value_or(0));
        const i32 head = (win->style & LVS_NOCOLUMNHEADER) ? 0 : model.header_height;
        i32 item = -1, sub = 0;
        u32 flags = 0x1;  // LVHT_NOWHERE
        if (py < 0) flags = 0x8;  // LVHT_ABOVE
        else if (py >= head) {
            const i32 row = model.top_index + (py - head) / std::max(1, model.row_height);
            if (row < model.count()) {
                i32 x = 0, total = 0;
                for (const auto& c : model.columns) total += c.cx;
                if (model.columns.empty() || px < total) {
                    item = row;
                    flags = px < 18 ? 0x2 : 0x4;  // ONITEMICON / ONITEMLABEL
                    for (usize c = 0; c < model.columns.size(); ++c) {
                        if (px >= x && px < x + model.columns[c].cx) { sub = static_cast<i32>(c); break; }
                        x += model.columns[c].cx;
                    }
                } else flags = 0x20;  // LVHT_TORIGHT
            } else flags = 0x1;
        }
        (void)m.write_u32(lParam + 8, flags);
        (void)m.write_u32(lParam + 12, static_cast<u32>(item));
        (void)m.write_u32(lParam + 16, static_cast<u32>(msg == LVM_FIRST + 0x39 ? sub : 0));
        result = static_cast<u64>(static_cast<i64>(item));
        break;
    }
    case LVM_FIRST + 0x13:                                                             // ENSUREVISIBLE
        if (static_cast<i32>(wParam) >= 0 && static_cast<i32>(wParam) < model.count()) {
            const i32 i = static_cast<i32>(wParam);
            lock.unlock();
            m_bridge.listview_ensure_visible(hwnd, i);
            lock.lock();
            result = 1;
        }
        break;
    case LVM_FIRST + 0x14: {                                                           // SCROLL
        const i32 dy = static_cast<i32>(lParam);
        const i32 target = std::clamp(model.top_index + dy / std::max(1, model.row_height) +
                                      (dy > 0 ? model.visible_rows : 0), 0, std::max(0, model.count() - 1));
        lock.unlock();
        m_bridge.listview_ensure_visible(hwnd, target);
        lock.lock();
        result = 1;
        break;
    }
    case LVM_FIRST + 0x15: {                                                           // REDRAWITEMS
        const i32 a = static_cast<i32>(wParam), b = static_cast<i32>(lParam);
        for (i32 i = std::max(0, a); i <= b && i < model.count(); ++i)
            if (!model.owner_data()) model.items[i].resolved = false;
            else m_listview_owner_rows[hwnd].erase(i);
        model.rows_dirty = true;
        present = true;
        result = 1;
        break;
    }
    case LVM_FIRST + 0x2A: {                                                           // UPDATE
        const i32 i = static_cast<i32>(wParam);
        if (i >= 0 && i < model.count()) {
            if (!model.owner_data()) model.items[i].resolved = false;
            else m_listview_owner_rows[hwnd].erase(i);
            model.rows_dirty = true;
            present = true;
            result = 1;
        }
        break;
    }
    case LVM_FIRST + 0x16: result = 1; break;  // ARRANGE: report/list layouts are always arranged
    case LVM_FIRST + 0x18: result = 0; break;  // GETEDITCONTROL: no label is being edited
    case LVM_FIRST + 0x17: case LVM_FIRST + 0x76:                                      // EDITLABEL
        unimplemented("LVM_EDITLABEL: in-place label editing");
        result = 0;
        break;
    case LVM_FIRST + 0xB3: result = 1; break;  // CANCELEDITLABEL: nothing is being edited
    case LVM_FIRST + 0x19: case LVM_FIRST + 0x5F: {                                    // GETCOLUMNA/W
        const bool wide = msg == LVM_FIRST + 0x5F;
        const i32 c = static_cast<i32>(wParam);
        if (lParam == 0 || c < 0 || c >= model.column_count()) break;
        const auto& col = model.columns[c];
        const u32 mask = m.read_u32(lParam + C.mask).value_or(0);
        // listview_probe col2 / col0: the header's HDF_STRING (0x4000)
        // comes back with the stored format.
        if (mask & LVCF_FMT) (void)m.write_u32(lParam + C.fmt, col.fmt | 0x4000u);
        if (mask & LVCF_WIDTH) (void)m.write_u32(lParam + C.cx, static_cast<u32>(col.cx));
        if (mask & LVCF_TEXT) write_text(m, static_cast<GuestAddr>(m.read_ptr(lParam + C.text).value_or(0)), col.text,
                                         static_cast<i32>(m.read_u32(lParam + C.cch).value_or(0)), wide);
        if (mask & LVCF_SUBITEM) (void)m.write_u32(lParam + C.subitem, static_cast<u32>(col.subitem));
        if (mask & LVCF_IMAGE) (void)m.write_u32(lParam + C.image, static_cast<u32>(col.image));
        if (mask & LVCF_ORDER) (void)m.write_u32(lParam + C.order, static_cast<u32>(col.order));
        if (mask & LVCF_MINWIDTH) (void)m.write_u32(lParam + C.cx_min, static_cast<u32>(col.cx_min));
        if (mask & LVCF_DEFAULTWIDTH) (void)m.write_u32(lParam + C.cx_default, static_cast<u32>(col.cx_default));
        if (mask & LVCF_IDEALWIDTH) (void)m.write_u32(lParam + C.cx_ideal, static_cast<u32>(col.cx_ideal));
        result = 1;
        break;
    }
    case LVM_FIRST + 0x1A: case LVM_FIRST + 0x60: case LVM_FIRST + 0x1B: case LVM_FIRST + 0x61: {  // SET/INSERTCOLUMN
        const bool wide = msg == LVM_FIRST + 0x60 || msg == LVM_FIRST + 0x61;
        const bool insert = msg == LVM_FIRST + 0x1B || msg == LVM_FIRST + 0x61;
        i32 c = static_cast<i32>(wParam);
        if (lParam == 0) { result = insert ? ~0ull : 0; break; }
        if (!insert && (c < 0 || c >= model.column_count())) break;
        ListViewColumn col = insert ? ListViewColumn{} : model.columns[c];
        const u32 mask = m.read_u32(lParam + C.mask).value_or(0);
        if (mask & LVCF_FMT) col.fmt = m.read_u32(lParam + C.fmt).value_or(0);
        if (mask & LVCF_WIDTH) col.cx = static_cast<i32>(m.read_u32(lParam + C.cx).value_or(0));
        if (mask & LVCF_TEXT) col.text = read_text(m, static_cast<GuestAddr>(m.read_ptr(lParam + C.text).value_or(0)), wide);
        if (mask & LVCF_SUBITEM) col.subitem = static_cast<i32>(m.read_u32(lParam + C.subitem).value_or(0));
        if (mask & LVCF_IMAGE) col.image = static_cast<i32>(m.read_u32(lParam + C.image).value_or(0));
        if (mask & LVCF_MINWIDTH) col.cx_min = static_cast<i32>(m.read_u32(lParam + C.cx_min).value_or(0));
        if (mask & LVCF_DEFAULTWIDTH) col.cx_default = static_cast<i32>(m.read_u32(lParam + C.cx_default).value_or(0));
        if (mask & LVCF_IDEALWIDTH) col.cx_ideal = static_cast<i32>(m.read_u32(lParam + C.cx_ideal).value_or(0));
        if (insert) {
            if (c < 0) { result = ~0ull; break; }
            c = std::min(c, model.column_count());
            // listview_probe col2: iSubItem reads back 0 unless given.
            for (auto& other : model.columns) if (other.order >= c) ++other.order;
            col.order = (mask & LVCF_ORDER) ? static_cast<i32>(m.read_u32(lParam + C.order).value_or(c)) : c;
            model.columns.insert(model.columns.begin() + c, col);
            result = static_cast<u64>(c);
        } else {
            if (mask & LVCF_ORDER) col.order = static_cast<i32>(m.read_u32(lParam + C.order).value_or(0));
            model.columns[c] = col;
            result = 1;
        }
        for (auto& item : model.items) item.resolved = false;
        m_listview_owner_rows[hwnd].clear();
        model.structure_dirty = model.rows_dirty = true;
        present = true;
        break;
    }
    case LVM_FIRST + 0x1C: {                                                           // DELETECOLUMN
        const i32 c = static_cast<i32>(wParam);
        if (c < 0 || c >= model.column_count()) break;
        const i32 order = model.columns[c].order;
        model.columns.erase(model.columns.begin() + c);
        for (auto& other : model.columns) if (other.order > order) --other.order;
        for (auto& item : model.items) item.resolved = false;
        m_listview_owner_rows[hwnd].clear();
        model.structure_dirty = model.rows_dirty = true;
        present = true;
        result = 1;
        break;
    }
    case LVM_FIRST + 0x1D:                                                             // GETCOLUMNWIDTH
        if (static_cast<i32>(wParam) >= 0 && static_cast<i32>(wParam) < model.column_count())
            result = static_cast<u64>(model.columns[wParam].cx);
        break;
    case LVM_FIRST + 0x1E: {                                                           // SETCOLUMNWIDTH
        const i32 c = static_cast<i32>(wParam);
        if (c < 0 || c >= model.column_count()) break;
        i32 cx = static_cast<i32>(static_cast<i16>(lParam & 0xFFFF));
        if (cx == -1 || cx == -2) {
            // LVSCW_AUTOSIZE / LVSCW_AUTOSIZE_USEHEADER: fit the widest text.
            i32 widest = 0;
            const i32 sub = c;
            std::vector<std::u16string> texts;
            if (cx == -2) texts.push_back(model.columns[c].text);
            for (const auto& item : model.items) {
                if (static_cast<usize>(sub) < item.text.size() && item.text[sub]) texts.push_back(*item.text[sub]);
                else if (static_cast<usize>(c) < item.shown.size()) texts.push_back(item.shown[c]);
            }
            lock.unlock();
            for (const auto& t : texts) widest = std::max(widest, listview_text_width(hwnd, t));
            lock.lock();
            cx = widest + 12 + (c == 0 ? 20 : 0);
        }
        auto& md = m_listviews[hwnd];
        md.columns[c].cx = cx;
        md.structure_dirty = true;
        present = true;
        result = 1;
        break;
    }
    case LVM_FIRST + 0x1F: {                                                           // GETHEADER
        if (model.header_hwnd == 0) {
            windowing::WindowData data;
            data.class_name = L"SysHeader32";
            data.parent = hwnd;
            data.style = 0x50000000u | 0x2u;  // WS_CHILD|WS_VISIBLE|HDS_BUTTONS
            data.wndproc = 0;
            data.rect = {0, 0, win->client_rect.right - win->client_rect.left, model.header_height};
            data.client_rect = data.rect;
            // The header belongs to the list view's thread, as every child
            // window belongs to its creator: messages sent to it from that
            // thread are calls, not cross-thread sends.
            data.owner_thread_id = win->owner_thread_id;
            lock.unlock();
            const windowing::HWND h = m_hwnd_mgr.create(data);
            lock.lock();
            m_listviews[hwnd].header_hwnd = h;
            m_listview_header_owner[h] = hwnd;
        }
        result = m_listviews[hwnd].header_hwnd;
        break;
    }
    case LVM_FIRST + 0x21:                                                             // CREATEDRAGIMAGE
        unimplemented("LVM_CREATEDRAGIMAGE");
        break;
    case LVM_FIRST + 0x22: {                                                           // GETVIEWRECT
        if (lParam == 0) break;
        i32 w = 0;
        for (const auto& c : model.columns) w += c.cx;
        (void)m.write_u32(lParam, 0); (void)m.write_u32(lParam + 4, 0);
        (void)m.write_u32(lParam + 8, static_cast<u32>(w));
        (void)m.write_u32(lParam + 12, static_cast<u32>(model.count() * model.row_height));
        result = 1;
        break;
    }
    case LVM_FIRST + 0x23: result = model.text_color; break;
    case LVM_FIRST + 0x24: model.text_color = static_cast<u32>(lParam); result = 1; break;
    case LVM_FIRST + 0x25: result = model.text_bk_color; break;
    case LVM_FIRST + 0x26: model.text_bk_color = static_cast<u32>(lParam); result = 1; break;
    case LVM_FIRST + 0x27: result = static_cast<u64>(std::max(0, std::min(model.top_index, model.count() - 1))); break;  // GETTOPINDEX
    case LVM_FIRST + 0x28: {                                                           // GETCOUNTPERPAGE
        const i32 h = win->client_rect.bottom - win->client_rect.top -
                      ((win->style & LVS_NOCOLUMNHEADER) ? 0 : model.header_height);
        result = static_cast<u64>(std::max(0, h / std::max(1, model.row_height)));
        break;
    }
    case LVM_FIRST + 0x29:                                                             // GETORIGIN
        if (lParam) { (void)m.write_u32(lParam, 0); (void)m.write_u32(lParam + 4, 0); }
        result = (win->style & LVS_TYPEMASK) == LVS_REPORT || (win->style & LVS_TYPEMASK) == LVS_LIST ? 0 : 1;
        break;
    case LVM_FIRST + 0x2B: {                                                           // SETITEMSTATE
        if (lParam == 0) break;
        const u32 st = m.read_u32(lParam + L.state).value_or(0);
        const u32 sm = m.read_u32(lParam + L.state_mask).value_or(0);
        const i32 i = static_cast<i32>(wParam);
        const i32 n = model.count();
        if (i == -1 && model.owner_data()) {
            // listview_probe od_setstate_all: one LVN_ITEMCHANGED, iItem -1.
            model.owner_data_state.resize(static_cast<usize>(n), 0);
            for (auto& v : model.owner_data_state) v = (v & ~sm) | (st & sm);
            model.rows_dirty = true;
            m_listview_selection_dirty.insert(hwnd);
            lock.unlock();
            (void)listview_notify_item(m, hwnd, LVN_ITEMCHANGED, -1, 0, st & sm, 0, LVIF_STATE, 0, 0, 0, 0);
            lock.lock();
            result = 1;
            present = true;
            break;
        }
        lock.unlock();
        if (i == -1) for (i32 k = 0; k < n; ++k) (void)listview_change_state(m, hwnd, k, st, sm);
        else (void)listview_change_state(m, hwnd, i, st, sm);
        lock.lock();
        result = (i == -1 || (i >= 0 && i < n)) ? 1 : 0;
        present = true;
        break;
    }
    case LVM_FIRST + 0x2C: result = model.item_state(static_cast<i32>(wParam)) & static_cast<u32>(lParam); break;  // GETITEMSTATE
    case LVM_FIRST + 0x2D: case LVM_FIRST + 0x73: {                                    // GETITEMTEXTA/W
        const bool wide = msg == LVM_FIRST + 0x73;
        const i32 i = static_cast<i32>(wParam);
        if (lParam == 0 || i < 0 || i >= model.count()) break;  // listview_probe gettextoob: 0
        const i32 sub = static_cast<i32>(m.read_u32(lParam + L.subitem).value_or(0));
        const GuestAddr buf = static_cast<GuestAddr>(m.read_ptr(lParam + L.text).value_or(0));
        const i32 cch = static_cast<i32>(m.read_u32(lParam + L.cch).value_or(0));
        if (!model.owner_data() && sub >= 0 && static_cast<usize>(sub) < model.items[i].text.size() &&
            model.items[i].text[sub]) {
            result = static_cast<u64>(write_text(m, buf, *model.items[i].text[sub], cch, wide));
            break;
        }
        lock.unlock();
        result = static_cast<u64>(listview_ask_text(m, hwnd, i, sub, buf, cch, wide));
        lock.lock();
        break;
    }
    case LVM_FIRST + 0x2E: case LVM_FIRST + 0x74: {                                    // SETITEMTEXTA/W
        const bool wide = msg == LVM_FIRST + 0x74;
        const i32 i = static_cast<i32>(wParam);
        if (lParam == 0 || i < 0 || i >= model.count() || model.owner_data()) break;
        const i32 sub = static_cast<i32>(m.read_u32(lParam + L.subitem).value_or(0));
        if (sub < 0) break;
        auto& item = model.items[i];
        if (static_cast<usize>(sub) >= item.text.size()) item.text.resize(static_cast<usize>(sub) + 1, std::nullopt);
        const GuestAddr t = static_cast<GuestAddr>(m.read_ptr(lParam + L.text).value_or(0));
        const bool cb = x64 ? t == static_cast<GuestAddr>(~0ull) : t == 0xFFFFFFFFull;
        if (cb) item.text[sub] = std::nullopt; else item.text[sub] = read_text(m, t, wide);
        item.resolved = false;
        model.rows_dirty = true;
        present = true;
        result = 1;
        break;
    }
    case LVM_FIRST + 0x2F: {                                                           // SETITEMCOUNT
        if (model.owner_data()) {
            model.owner_data_count = static_cast<i32>(wParam);
            model.owner_data_state.resize(static_cast<usize>(model.owner_data_count), 0);
            m_listview_owner_rows[hwnd].clear();
            model.structure_dirty = model.rows_dirty = true;
            m_listview_selection_dirty.insert(hwnd);
            present = true;
        } else {
            model.items.reserve(static_cast<usize>(wParam));
        }
        result = 1;
        break;
    }
    case LVM_FIRST + 0x30: case LVM_FIRST + 0x51: {                                    // SORTITEMS / SORTITEMSEX
        const bool ex = msg == LVM_FIRST + 0x51;
        const GuestAddr fn = static_cast<GuestAddr>(lParam);
        if (fn == 0 || model.owner_data() || !m_guest_call) break;
        std::vector<ListViewItem> items = model.items;
        lock.unlock();
        std::vector<i32> index(items.size());
        for (usize k = 0; k < index.size(); ++k) index[k] = static_cast<i32>(k);
        auto compare = [&](i32 a, i32 b) {
            const u64 args[3] = {ex ? static_cast<u64>(a) : items[a].lparam, ex ? static_cast<u64>(b) : items[b].lparam, wParam};
            const u64 r = m_guest_call(fn, args, 3, x64);
            return static_cast<i32>(static_cast<u32>(r)) < 0;
        };
        std::stable_sort(index.begin(), index.end(), compare);
        lock.lock();
        auto& md = m_listviews[hwnd];
        if (md.items.size() == items.size()) {
            std::vector<ListViewItem> sorted;
            sorted.reserve(items.size());
            for (i32 k : index) sorted.push_back(std::move(md.items[k]));
            md.items = std::move(sorted);
            for (auto& it : md.items) it.resolved = false;
        }
        md.rows_dirty = true;
        m_listview_selection_dirty.insert(hwnd);
        present = true;
        result = 1;
        break;
    }
    case LVM_FIRST + 0x32: {                                                           // GETSELECTEDCOUNT
        i32 n = 0;
        for (i32 i = listview_next_item(model, -1, 2); i >= 0; i = listview_next_item(model, i, 2)) ++n;
        result = static_cast<u64>(n);
        break;
    }
    case LVM_FIRST + 0x33: result = (static_cast<u32>(model.row_height) << 16) | 16u; break;  // GETITEMSPACING (small)
    case LVM_FIRST + 0x34: case LVM_FIRST + 0x75: result = 0; break;  // GETISEARCHSTRING: no incremental search active
    case LVM_FIRST + 0x36:                                                             // SETEXTENDEDLISTVIEWSTYLE
        result = model.ex_style;
        model.ex_style = wParam ? ((model.ex_style & ~static_cast<u32>(wParam)) | (static_cast<u32>(lParam) & static_cast<u32>(wParam)))
                                : static_cast<u32>(lParam);
        model.structure_dirty = true;
        present = true;
        break;
    case LVM_FIRST + 0x37: result = model.ex_style; break;
    case LVM_FIRST + 0x3A: {                                                           // SETCOLUMNORDERARRAY
        const i32 n = static_cast<i32>(wParam);
        if (lParam == 0 || n != model.column_count()) break;
        for (i32 k = 0; k < n; ++k) {
            const i32 c = static_cast<i32>(m.read_u32(lParam + static_cast<GuestAddr>(k) * 4).value_or(0));
            if (c >= 0 && c < n) model.columns[c].order = k;
        }
        for (auto& item : model.items) item.resolved = false;
        m_listview_owner_rows[hwnd].clear();
        model.structure_dirty = model.rows_dirty = true;
        present = true;
        result = 1;
        break;
    }
    case LVM_FIRST + 0x3B: {                                                           // GETCOLUMNORDERARRAY
        const i32 n = static_cast<i32>(wParam);
        if (lParam == 0 || n < model.column_count()) break;
        for (i32 c = 0; c < model.column_count(); ++c)
            (void)m.write_u32(lParam + static_cast<GuestAddr>(model.columns[c].order) * 4, static_cast<u32>(c));
        result = 1;
        break;
    }
    case LVM_FIRST + 0x3C: result = static_cast<u64>(static_cast<i64>(model.hot_item)); model.hot_item = static_cast<i32>(wParam); break;
    case LVM_FIRST + 0x3D: result = static_cast<u64>(static_cast<i64>(model.hot_item)); break;
    case LVM_FIRST + 0x42: result = static_cast<u64>(static_cast<i64>(model.selection_mark)); break;
    case LVM_FIRST + 0x43: result = static_cast<u64>(static_cast<i64>(model.selection_mark)); model.selection_mark = static_cast<i32>(lParam); break;
    case LVM_FIRST + 0x47: result = model.hover_time; model.hover_time = static_cast<u32>(lParam); break;
    case LVM_FIRST + 0x48: result = model.hover_time; break;
    case LVM_FIRST + 0x4A: result = model.tooltips; model.tooltips = wParam; break;
    case LVM_FIRST + 0x4E: result = model.tooltips; break;
    case LVM_FIRST + 0x57: case LVM_FIRST + 0x11: {                                    // GETSTRINGWIDTH
        const std::u16string t = read_text(m, static_cast<GuestAddr>(lParam), msg == LVM_FIRST + 0x57);
        lock.unlock();
        result = static_cast<u64>(listview_text_width(hwnd, t));
        lock.lock();
        break;
    }
    case LVM_FIRST + 0x8C: model.selected_column = static_cast<i32>(wParam); result = 0; break;  // SETSELECTEDCOLUMN
    case LVM_FIRST + 0xAE: result = static_cast<u64>(static_cast<i64>(model.selected_column)); break;
    case LVM_FIRST + 0x8E:                                                             // SETVIEW
        if (wParam <= 3) { model.view = static_cast<i32>(wParam); model.structure_dirty = true; present = true; result = 1; }
        else { unimplemented("LVM_SETVIEW: LV_VIEW_TILE"); result = ~0ull; }
        break;
    case LVM_FIRST + 0x8F: result = static_cast<u64>(model.view >= 0 ? model.view : static_cast<i32>(win->style & LVS_TYPEMASK)); break;
    case LVM_FIRST + 0xAF: result = 0; break;  // ISGROUPVIEWENABLED: group view is never enabled
    case LVM_FIRST + 0x9D:                                                             // ENABLEGROUPVIEW
        if (wParam) { unimplemented("LVM_ENABLEGROUPVIEW: groups"); result = ~0ull; } else result = 0;
        break;
    case LVM_FIRST + 0xB6:                                                             // ISITEMVISIBLE
        result = static_cast<i32>(wParam) >= model.top_index && static_cast<i32>(wParam) < model.top_index + model.visible_rows;
        break;
    case LVM_FIRST + 0xB4: case LVM_FIRST + 0xB5: result = wParam; break;              // MAPINDEXTOID/IDTOINDEX
    case 0x2005: result = model.unicode; model.unicode = wParam != 0; break;            // CCM_SETUNICODEFORMAT
    case 0x2006: result = model.unicode; break;
    case 0x2007: result = static_cast<u64>(model.version); model.version = static_cast<i32>(wParam); break;
    case 0x2008: result = static_cast<u64>(model.version); break;
    case 0x200B: result = 0; break;                                                    // CCM_SETWINDOWTHEME
    case WM_CONTEXTMENU_:
        // DefWindowProc: a child window passes WM_CONTEXTMENU to its parent.
        lock.unlock();
        m.set_return(send_message(win->parent, WM_CONTEXTMENU_, wParam, lParam));
        return true;
    case windowing::WM::RBUTTONDOWN: {
        // The list view's right click: the item under the point (the host
        // already selected it), NM_RCLICK, then WM_CONTEXTMENU (Learn
        // NM_RCLICK (list view)). The host recorded the row it hit; a
        // WM_RBUTTONDOWN the host did not see is hit-tested here.
        windowing::CocoaBridge::ListViewEvent e;
        e.kind = windowing::CocoaBridge::ListViewEvent::RightClick;
        e.x = static_cast<i16>(lParam & 0xFFFFu);
        e.y = static_cast<i16>((lParam >> 16) & 0xFFFFu);
        e.row = -1;
        e.column = 0;
        VITREO_TRACE("[listview] WM_RBUTTONDOWN hwnd=0x%x count=%d top=%d row_height=%d header=%d pending=%d\n",
                     hwnd, model.count(), model.top_index, model.row_height, model.header_height,
                     m_listview_pending_rclick.count(hwnd) ? 1 : 0);
        if (auto pending = m_listview_pending_rclick.find(hwnd); pending != m_listview_pending_rclick.end()) {
            e = pending->second;
            m_listview_pending_rclick.erase(pending);
        } else {
            const i32 head = (win->style & LVS_NOCOLUMNHEADER) ? 0 : model.header_height;
            if (e.y >= head) {
                const i32 row = model.top_index + (e.y - head) / std::max(1, model.row_height);
                if (row < model.count()) e.row = row;
            }
            e.modifiers = static_cast<u32>(((wParam & 0x4u) ? 1u : 0u) | ((wParam & 0x8u) ? 2u : 0u));
        }
        lock.unlock();
        listview_right_click(m, hwnd, e);
        m.set_return(0u);
        return true;
    }
    case windowing::WM::RBUTTONUP:
        // Taken by the WM_RBUTTONDOWN handling above (Windows' list view
        // tracks the button inside it); nothing for DefWindowProc.
        lock.unlock();
        m.set_return(0u);
        return true;
    case windowing::WM::KEYDOWN: {
        // The list view's own WM_KEYDOWN: LVN_KEYDOWN, then NM_RETURN for
        // Enter (Learn). AppKit already moved the selection for arrows.
        lock.unlock();
        {
            ScratchFrame frame;
            const GuestAddr nm = scratch_alloc(m, 48);
            if (nm) {
                (void)m.write_u16(nm + nmhdr_size(x64), static_cast<u16>(wParam));
                (void)m.write_u32(nm + nmhdr_size(x64) + 2, 0);
                (void)listview_notify(m, hwnd, nm, LVN_KEYDOWN);
            }
        }
        if (wParam == 0x0D) {
            ScratchFrame frame;
            (void)listview_notify(m, hwnd, scratch_alloc(m, 32), NM_RETURN);
        }
        m.set_return(0u);
        return true;
    }
    case 0x0317u: case 0x0318u:                                                        // WM_PRINT / WM_PRINTCLIENT
        if (wParam == 0) break;
        lock.unlock();
        print_native_control(hwnd, static_cast<u32>(wParam));
        m.set_return(0u);
        return true;
    case 0x007Du:                                                                      // WM_STYLECHANGED
        // SetWindowLong(GWL_STYLE) changes the view, LVS_NOCOLUMNHEADER,
        // LVS_NOSORTHEADER, LVS_SINGLESEL: present the new structure.
        // DefWindowProc has nothing to add.
        if (static_cast<i32>(wParam) == -16 /*GWL_STYLE*/) model.structure_dirty = true;
        result = 0;
        break;
    case 0x0082u:                                                                      // WM_NCDESTROY
        m_listviews.erase(hwnd);
        m_listview_owner_rows.erase(hwnd);
        m_listview_images_sent.erase(hwnd);
        return false;
    default:
        if (msg >= LVM_FIRST && msg < LVM_FIRST + 0x100) {
            char what[64];
            std::snprintf(what, sizeof what, "SysListView32 message LVM_FIRST+0x%x", msg - LVM_FIRST);
            unimplemented(what);
            result = 0;
            break;
        }
        return false;
    }
    const bool changed = model.structure_dirty || model.rows_dirty;
    lock.unlock();
    (void)present;
    if (changed) listview_wake_owner(hwnd);
    m.set_return(result);
    return true;
}

void MessageSendManager::listview_wake_owner(windowing::HWND hwnd) {
    // The model is presented by the thread that owns the list view, when it
    // next asks for a message (flush_listviews). A change sent from another
    // thread (NSIS's install thread adds the details lines while the dialog
    // thread waits in GetMessage) wakes that thread once; flush_listviews
    // clears the request.
    const auto owner = m_hwnd_mgr.owner_thread_id(hwnd);
    if (windowing::diag::win_diag())
        std::fprintf(stderr, "[lv] change hwnd=0x%x owner=%u caller=%u\n", hwnd, owner ? *owner : 0u,
                     ThreadManager::get_current_thread_id_static());
    if (!owner || *owner == ThreadManager::get_current_thread_id_static()) return;
    {
        std::lock_guard lock(g_listview_wake_mutex);
        if (!g_listview_wake_pending.insert(hwnd).second) return;
    }
    m_bridge.post_window_message(hwnd, 0 /*WM_NULL*/, 0, 0);
}

i32 MessageSendManager::listview_text_width(windowing::HWND hwnd, const std::u16string& text) {
    if (!m_gdi_manager) return static_cast<i32>(text.size()) * 7;
    auto* win = m_hwnd_mgr.find(hwnd);
    const u32 dc = m_gdi_manager->create_compatible_dc(0);
    if (!dc) return static_cast<i32>(text.size()) * 7;
    const u32 font = win && win->hfont ? static_cast<u32>(win->hfont) : m_gdi_manager->get_stock_object(DEFAULT_GUI_FONT_ID);
    const u32 old = font ? m_gdi_manager->select_object(dc, font) : 0;
    i32 w = 0, h = 0;
    (void)m_gdi_manager->text_extent(dc, text, w, h);
    if (old) (void)m_gdi_manager->select_object(dc, old);
    (void)m_gdi_manager->delete_dc(dc);
    return w;
}

bool MessageSendManager::dispatch_listview_header(Marshaler& m, windowing::HWND hwnd, u32 msg, u64 wParam,
                                                  u64 lParam) {
    // The SysHeader32 LVM_GETHEADER returns: its items are the list view's
    // columns (Learn: the header control of a report-view list view).
    windowing::HWND list = 0;
    {
        std::lock_guard lock(m_control_state_mutex);
        auto it = m_listview_header_owner.find(hwnd);
        if (it == m_listview_header_owner.end()) return false;
        list = it->second;
    }
    const bool x64 = m.cpu_is_64bit();
    // HDITEM {UINT mask; int cxy; LPTSTR pszText; HBITMAP hbm; int cchTextMax;
    // int fmt; LPARAM lParam; int iImage; int iOrder; UINT type; void*
    // pvFilter; UINT state}.
    const u32 o_text = 8, o_hbm = x64 ? 16 : 12, o_cch = x64 ? 24 : 16, o_fmt = x64 ? 28 : 20,
              o_lparam = x64 ? 32 : 24, o_image = x64 ? 40 : 28, o_order = x64 ? 44 : 32;
    (void)o_hbm;
    u64 result = 0;
    std::unique_lock lock(m_control_state_mutex);
    auto& model = m_listviews[list];
    const i32 i = static_cast<i32>(wParam);
    switch (msg) {
    case HDM_FIRST + 0: result = static_cast<u64>(model.column_count()); break;           // GETITEMCOUNT
    case HDM_FIRST + 3: case HDM_FIRST + 11: case HDM_FIRST + 4: case HDM_FIRST + 12: {    // GETITEMA/W, SETITEMA/W
        const bool wide = msg == HDM_FIRST + 11 || msg == HDM_FIRST + 12;
        const bool get = msg == HDM_FIRST + 3 || msg == HDM_FIRST + 11;
        if (lParam == 0 || i < 0 || i >= model.column_count()) break;
        auto& col = model.columns[i];
        const u32 mask = m.read_u32(lParam).value_or(0);
        if (get) {
            if (mask & 0x1) (void)m.write_u32(lParam + 4, static_cast<u32>(col.cx));
            if (mask & 0x2) write_text(m, static_cast<GuestAddr>(m.read_ptr(lParam + o_text).value_or(0)), col.text,
                                       static_cast<i32>(m.read_u32(lParam + o_cch).value_or(0)), wide);
            if (mask & 0x4) (void)m.write_u32(lParam + o_fmt, col.fmt);
            if (mask & 0x8) (void)m.write_ptr(lParam + o_lparam, 0);
            if (mask & 0x20) (void)m.write_u32(lParam + o_image, static_cast<u32>(col.image));
            if (mask & 0x80) (void)m.write_u32(lParam + o_order, static_cast<u32>(col.order));
        } else {
            if (mask & 0x1) col.cx = static_cast<i32>(m.read_u32(lParam + 4).value_or(0));
            if (mask & 0x2) col.text = read_text(m, static_cast<GuestAddr>(m.read_ptr(lParam + o_text).value_or(0)), wide);
            if (mask & 0x4) col.fmt = m.read_u32(lParam + o_fmt).value_or(0);
            if (mask & 0x20) col.image = static_cast<i32>(m.read_u32(lParam + o_image).value_or(0));
            if (mask & 0x80) col.order = static_cast<i32>(m.read_u32(lParam + o_order).value_or(0));
            model.structure_dirty = true;
        }
        result = 1;
        break;
    }
    case HDM_FIRST + 7: {                                                                  // GETITEMRECT
        if (lParam == 0 || i < 0 || i >= model.column_count()) break;
        i32 left = 0;
        for (const auto& c : model.columns) if (c.order < model.columns[i].order) left += c.cx;
        (void)m.write_u32(lParam, static_cast<u32>(left)); (void)m.write_u32(lParam + 4, 0);
        (void)m.write_u32(lParam + 8, static_cast<u32>(left + model.columns[i].cx));
        (void)m.write_u32(lParam + 12, static_cast<u32>(model.header_height));
        result = 1;
        break;
    }
    case HDM_FIRST + 15:                                                                    // ORDERTOINDEX
        result = wParam;
        for (i32 c = 0; c < model.column_count(); ++c) if (model.columns[c].order == i) result = static_cast<u64>(c);
        break;
    case HDM_FIRST + 17:                                                                    // GETORDERARRAY
        if (lParam == 0 || i < model.column_count()) break;
        for (i32 c = 0; c < model.column_count(); ++c)
            (void)m.write_u32(lParam + static_cast<GuestAddr>(model.columns[c].order) * 4, static_cast<u32>(c));
        result = 1;
        break;
    default:
        if (msg >= HDM_FIRST && msg < HDM_FIRST + 0x100) {
            char what[64];
            std::snprintf(what, sizeof what, "SysHeader32 message HDM_FIRST+0x%x", msg - HDM_FIRST);
            unimplemented(what);
            break;
        }
        return false;
    }
    lock.unlock();
    m.set_return(result);
    return true;
}

} // namespace vitreo::winapi::user32
