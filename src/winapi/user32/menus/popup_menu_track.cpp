// SPDX-License-Identifier: LGPL-2.1-only

/// @file popup_menu_track.cpp
/// @brief TrackPopupMenu / TrackPopupMenuEx: the menu modal loop.
///
/// Contract: Learn TrackPopupMenu, TrackPopupMenuEx, TPMPARAMS, EndMenu and
/// the menu messages; the order of the owner's notifications, the outcome,
/// and the parameter failures Learn leaves open are measured on Windows 11 by
/// tools/oracle_probe/menu_track_probe.c (popup_menu_sequence.hpp lists them;
/// tests/oracle_data/menu_track_probe{32,64}.expected).
///
/// Presentation (menus): the menu is a native macOS menu the host pops up at
/// the Win32 point. The calling thread runs the Win32 menu loop meanwhile: it
/// services sent messages, passes every message it retrieves to WH_MSGFILTER
/// / WH_SYSMSGFILTER with MSGF_MENU, gives keyboard messages to the menu,
/// swallows mouse messages (the menu owns the mouse), dispatches the rest
/// (timers, paints, posted application messages) and sends
/// WM_ENTERIDLE(MSGF_MENU) when its queue runs dry. The host reports
/// highlights, submenus opening and closing, the choice and the end on a
/// PopupMenuTracker; each report runs here, on the calling thread, and
/// becomes the owner's notification. A submenu's content is read after its
/// WM_INITMENUPOPUP, so the owner can fill it then. Owner-drawn items
/// (MFT_OWNERDRAW, hbmpItem HBMMENU_CALLBACK) are measured with
/// WM_MEASUREITEM and drawn with WM_DRAWITEM into a memory DC whose pixels
/// the host shows in the item.
///
/// Gaps, logged once at the call that reaches them:
///  * no #32768 menu window exists: WM_ENTERIDLE's lParam is NULL and
///    FindWindow("#32768") finds nothing;
///  * keyboard mnemonics typed by the user are macOS type-select (AppKit
///    does not report menu keystrokes), so WM_MENUCHAR is never sent;
///  * multi-column menus (MFT_MENUBREAK / MFT_MENUBARBREAK) show as one
///    column; MFS_HILITE does not pre-highlight; GetMenuItemRect /
///    MenuItemFromPoint have no native item geometry.

#include "winapi/user32/menus/popup_menu_sequence.hpp"
#include "winapi/user32/user32_ext.hpp"
#include "winapi/user32/user32_internal.hpp"
#include "winapi/user32/messages/message_loop.hpp"
#include "winapi/user32/messages/message_send.hpp"
#include "winapi/user32/painting/sys_colors.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "winapi/graphics/gdi32/gdi32.hpp"
#include "windowing/model/hwnd_manager.hpp"
#include "winapi/user32/windows/draw_item_layout.hpp"

#include <algorithm>
#include <thread>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <mutex>

namespace vitreo::winapi::inline user32 {

using windowing::PopupMenuContent;
using windowing::PopupMenuItem;
using windowing::PopupMenuTracker;

namespace {

constexpr u32 MFT_SEPARATOR = 0x0800, MFT_BITMAP = 0x0004, MFT_OWNERDRAW = 0x0100,
              MFT_RADIOCHECK = 0x0200, MFT_MENUBREAK = 0x0040, MFT_MENUBARBREAK = 0x0020,
              MFT_RIGHTORDER = 0x2000;
constexpr u32 MFS_GRAYED = 0x0003, MFS_CHECKED = 0x0008, MFS_HILITE = 0x0080, MFS_DEFAULT = 0x1000;
constexpr u32 ODT_MENU = 1, ODA_DRAWENTIRE = 1, ODA_SELECT = 2;
constexpr u32 ODS_SELECTED = 0x1, ODS_GRAYED = 0x2, ODS_DISABLED = 0x4, ODS_CHECKED = 0x8,
              ODS_DEFAULT = 0x20;
constexpr u32 COLOR_MENU = 4, COLOR_MENUTEXT = 7;
constexpr u64 HBMMENU_CALLBACK_32 = 0xFFFFFFFFull, HBMMENU_CALLBACK_64 = ~0ull;
constexpr u32 ERROR_POPUP_ALREADY_ACTIVE = 1446;
/// WM_MEASUREITEM's itemHeight on entry (measured 22 at 96 DPI, x86 = x64).
constexpr u32 kMeasureItemHeightIn = 22;

void unimplemented_once(std::atomic<u32>& bits, u32 bit, const char* what) {
    if ((bits.fetch_or(bit) & bit) == 0) {
        std::fprintf(stderr, "[vitreo] UNIMPLEMENTED user32!TrackPopupMenu: %s\n", what);
    }
}
std::atomic<u32> g_logged{0};

bool is_callback_bitmap(u64 h) { return h == HBMMENU_CALLBACK_32 || h == HBMMENU_CALLBACK_64; }

}  // namespace

struct User32ExtManager::PopupSession {
    u32 thread_id = 0;
    windowing::HWND owner = 0;
    u32 root = 0;
    u32 flags = 0;
    bool is64 = false;
    PopupMenuSequence seq{{}};
    std::shared_ptr<PopupMenuTracker> tracker;
    bool done = false;        ///< the host's Ended arrived
    bool finished = false;    ///< the outcome was applied
    bool modeless = false;
    u32 hl_menu = 0;          ///< the highlighted item, for owner-drawn redraws
    i32 hl_pos = -1;
    std::unordered_map<u32, i32> od_width;  ///< width owner-drawn items of a menu are drawn at
    /// WM_MEASUREITEM's answers per menu, by item position.
    std::unordered_map<u32, std::vector<std::pair<i32, i32>>> measures;
};

namespace {
PopupMenuContent sizes_only(const User32ExtManager::PopupSession& s, u32 hmenu);
}

// ---------------------------------------------------------------------------
// Content
// ---------------------------------------------------------------------------

std::vector<u8> User32ExtManager::popup_item_rgba(u64 hbitmap, i32& cx, i32& cy) {
    cx = cy = 0;
    if (m_gdi_mgr == nullptr || hbitmap == 0) return {};
    GdiManager::BitmapRgbaCopy copy;
    if (!m_gdi_mgr->copy_bitmap_rgba(static_cast<Handle>(hbitmap), copy) || copy.width <= 0 ||
        copy.height <= 0) {
        return {};
    }
    // A 32-bpp bitmap's alpha is used when it has any (Learn MENUITEMINFO
    // hbmpItem: "a 32-bit bitmap with an alpha channel"); otherwise the
    // bitmap is opaque.
    bool any_alpha = false;
    if (copy.bpp == 32) {
        for (usize i = 3; i < copy.rgba.size(); i += 4) any_alpha = any_alpha || copy.rgba[i] != 0;
    }
    if (!any_alpha) {
        for (usize i = 3; i < copy.rgba.size(); i += 4) copy.rgba[i] = 0xFF;
    }
    cx = copy.width;
    cy = copy.height;
    return std::move(copy.rgba);
}

bool User32ExtManager::popup_send(PopupSession& s, u32 msg, u64 wparam, u64 lparam) {
    if (m_msgsend_mgr == nullptr || !m_hwnd_mgr.is_valid(s.owner)) return false;
    (void)m_msgsend_mgr->send_message(s.owner, msg, wparam, lparam);
    return m_hwnd_mgr.is_valid(s.owner);
}

PopupMenuContent User32ExtManager::popup_menu_content(PopupSession& s, u32 hmenu) {
    PopupMenuContent out;
    out.hmenu = hmenu;
    std::vector<MenuItemRecord> items;
    {
        std::lock_guard lock(m_menu_mutex);
        const MenuRecord* rec = menu_record(hmenu);
        if (rec == nullptr) return out;
        items = rec->items;
        out.no_check = (rec->style & popup_menu::MNS_NOCHECK) != 0;
    }
    const bool is64 = s.is64;
    for (const MenuItemRecord& it : items) {
        PopupMenuItem p;
        if (it.type & MFT_SEPARATOR) {
            p.kind = PopupMenuItem::Kind::Separator;
            out.items.push_back(std::move(p));
            continue;
        }
        p.kind = it.submenu ? PopupMenuItem::Kind::Submenu : PopupMenuItem::Kind::Command;
        VITREO_TRACE("[popupmenu] item hmenu=0x%x id=%u type=0x%x state=0x%x sub=0x%x text='%s'\n", hmenu,
                     it.id, it.type, it.state, it.submenu, wstring_to_utf8(it.text).c_str());
        p.id = it.id;
        p.submenu = it.submenu;
        p.text = it.text;
        p.checked = (it.state & MFS_CHECKED) != 0;
        p.radio = (it.type & MFT_RADIOCHECK) != 0;
        p.disabled = (it.state & MFS_GRAYED) != 0;
        p.is_default = (it.state & MFS_DEFAULT) != 0;
        p.hilite = (it.state & MFS_HILITE) != 0;
        p.right_order = (it.type & MFT_RIGHTORDER) != 0;
        p.column_break = (it.type & (MFT_MENUBREAK | MFT_MENUBARBREAK)) != 0;
        if (p.column_break) {
            unimplemented_once(g_logged, 1, "multi-column menu (MFT_MENUBREAK / MFT_MENUBARBREAK) shown as one column");
        }
        if (p.hilite) unimplemented_once(g_logged, 2, "MFS_HILITE does not pre-highlight the item");
        const bool owner_draw = (it.type & MFT_OWNERDRAW) != 0;
        const bool callback = !owner_draw && is_callback_bitmap(it.bitmap_item);
        if (owner_draw || callback) {
            // WM_MEASUREITEM(0, MEASUREITEMSTRUCT): CtlType ODT_MENU, CtlID 0,
            // itemID, itemWidth 0, itemHeight 22 on entry, itemData.
            const GuestAddr mis = m_memory.map_first_fit(0x3E200000, 4096, MemoryProtection::ReadWrite);
            if (mis != 0) {
                (void)m_memory.write_u32(mis + 0, ODT_MENU);
                (void)m_memory.write_u32(mis + 4, 0);
                (void)m_memory.write_u32(mis + 8, it.id);
                (void)m_memory.write_u32(mis + 12, 0);
                (void)m_memory.write_u32(mis + 16, kMeasureItemHeightIn);
                if (is64) (void)m_memory.write_u64(mis + 24, it.data);
                else (void)m_memory.write_u32(mis + 20, static_cast<u32>(it.data));
                (void)popup_send(s, popup_menu::WM_MEASUREITEM, 0, mis);
                p.od_width = static_cast<i32>(m_memory.read_u32(mis + 12).value_or(0));
                p.od_height = static_cast<i32>(m_memory.read_u32(mis + 16).value_or(0));
                (void)m_memory.unmap_region(mis, 4096);
            }
            if (owner_draw) {
                p.owner_draw = true;
            } else {
                // The callback's measured box is the item's image.
                p.image_cx = p.od_width;
                p.image_cy = p.od_height;
                p.stock_image = 0;
            }
        } else if (it.type & MFT_BITMAP) {
            p.image_only = true;
            p.image = popup_item_rgba(it.bitmap, p.image_cx, p.image_cy);
        }
        if (!owner_draw && !callback && it.bitmap_item != 0) {
            if (it.bitmap_item <= 11) p.stock_image = static_cast<u32>(it.bitmap_item);
            else p.image = popup_item_rgba(it.bitmap_item, p.image_cx, p.image_cy);
        }
        if (it.checked_bitmap) p.check_on = popup_item_rgba(it.checked_bitmap, p.check_cx, p.check_cy);
        if (it.unchecked_bitmap) {
            i32 cx = 0, cy = 0;
            p.check_off = popup_item_rgba(it.unchecked_bitmap, cx, cy);
            if (p.check_cx == 0) { p.check_cx = cx; p.check_cy = cy; }
        }
        out.items.push_back(std::move(p));
    }
    auto& sizes = s.measures[hmenu];
    sizes.clear();
    for (const auto& it : out.items) sizes.emplace_back(it.od_width, it.od_height);
    return out;
}

void User32ExtManager::popup_render_owner_draw(PopupSession& s, u32 hmenu, i32 width,
                                               PopupMenuContent& out, i32 only_pos, bool selected) {
    // WM_DRAWITEM(0, DRAWITEMSTRUCT) per owner-drawn item, in item order:
    // CtlType ODT_MENU, CtlID 0, itemID, itemAction ODA_DRAWENTIRE (ODA_SELECT
    // for a highlight change), itemState ODS_*, hwndItem = the HMENU, rcItem
    // the item (the menu's width for MFT_OWNERDRAW, the measured box for an
    // HBMMENU_CALLBACK bitmap), itemData. The DC holds the menu background
    // and the menu font (NONCLIENTMETRICS.lfMenuFont: Segoe UI -12 at 96 DPI).
    std::vector<MenuItemRecord> items;
    {
        std::lock_guard lock(m_menu_mutex);
        const MenuRecord* rec = menu_record(hmenu);
        if (rec == nullptr || m_gdi_mgr == nullptr) return;
        items = rec->items;
    }
    out.hmenu = hmenu;
    out.items.resize(items.size());
    const auto& L = s.is64 ? detail::draw_item_layout64 : detail::draw_item_layout32;
    for (usize i = 0; i < items.size(); ++i) {
        if (only_pos >= 0 && static_cast<i32>(i) != only_pos) continue;
        const MenuItemRecord& it = items[i];
        const bool owner_draw = (it.type & MFT_OWNERDRAW) != 0;
        const bool callback = !owner_draw && !(it.type & MFT_SEPARATOR) && is_callback_bitmap(it.bitmap_item);
        if (!owner_draw && !callback) continue;
        if (callback && only_pos >= 0) continue;  // only the item itself redraws on a highlight
        // The size comes from WM_MEASUREITEM, kept in the content the host has.
        PopupMenuItem& p = out.items[i];
        const i32 h = p.od_height > 0 ? p.od_height : static_cast<i32>(kMeasureItemHeightIn);
        const i32 w = owner_draw ? std::max(width, 1) : std::max(p.od_width, 1);
        const Handle dc = m_gdi_mgr->create_compatible_dc(0);
        GuestAddr bits = 0;
        const Handle bmp = m_gdi_mgr->create_runtime_dib_section(w, h, false, 32, &bits);
        const GuestAddr dis = m_memory.map_first_fit(0x3E200000, 4096, MemoryProtection::ReadWrite);
        if (dc == 0 || bmp == 0 || dis == 0) {
            if (dis) (void)m_memory.unmap_region(dis, 4096);
            if (bmp) (void)m_gdi_mgr->delete_object(bmp);
            if (dc) (void)m_gdi_mgr->delete_dc(dc);
            continue;
        }
        const Handle old_bmp = m_gdi_mgr->select_object(dc, bmp);
        const Handle font = m_gdi_mgr->create_font_indirect(-12, 400, false, u"Segoe UI");
        const Handle old_font = m_gdi_mgr->select_object(dc, font);
        (void)m_gdi_mgr->fill_rect_gdi(dc, 0, 0, w, h, sys_colors::get(COLOR_MENU));
        (void)m_gdi_mgr->set_text_color(dc, sys_colors::get(COLOR_MENUTEXT));
        (void)m_gdi_mgr->set_bk_color(dc, sys_colors::get(COLOR_MENU));
        for (u32 off = 0; off < L.size; off += 4) (void)m_memory.write_u32(dis + off, 0);
        u32 state = 0;
        if (selected && owner_draw) state |= ODS_SELECTED;
        if (it.state & 0x1) state |= ODS_GRAYED;
        if (it.state & 0x2) state |= ODS_DISABLED;
        if (it.state & MFS_CHECKED) state |= ODS_CHECKED;
        if (it.state & MFS_DEFAULT) state |= ODS_DEFAULT;
        (void)m_memory.write_u32(dis + L.CtlType, ODT_MENU);
        (void)m_memory.write_u32(dis + L.itemID, it.id);
        (void)m_memory.write_u32(dis + L.itemAction, only_pos >= 0 ? ODA_SELECT : ODA_DRAWENTIRE);
        (void)m_memory.write_u32(dis + L.itemState, state);
        if (s.is64) {
            (void)m_memory.write_u64(dis + L.hwndItem, hmenu);
            (void)m_memory.write_u64(dis + L.hDC, dc);
            (void)m_memory.write_u64(dis + L.itemData, it.data);
        } else {
            (void)m_memory.write_u32(dis + L.hwndItem, hmenu);
            (void)m_memory.write_u32(dis + L.hDC, static_cast<u32>(dc));
            (void)m_memory.write_u32(dis + L.itemData, static_cast<u32>(it.data));
        }
        (void)m_memory.write_u32(dis + L.rcItem_right, static_cast<u32>(w));
        (void)m_memory.write_u32(dis + L.rcItem_bottom, static_cast<u32>(h));
        (void)popup_send(s, popup_menu::WM_DRAWITEM, 0, dis);
        (void)m_memory.unmap_region(dis, 4096);
        (void)m_gdi_mgr->select_object(dc, old_font);
        (void)m_gdi_mgr->delete_object(font);
        (void)m_gdi_mgr->select_object(dc, old_bmp);
        i32 cx = 0, cy = 0;
        std::vector<u8> rgba = popup_item_rgba(bmp, cx, cy);
        // The DC is opaque: a 32-bpp DIB's reserved byte is not alpha here.
        for (usize k = 3; k < rgba.size(); k += 4) rgba[k] = 0xFF;
        (void)m_gdi_mgr->delete_object(bmp);
        (void)m_gdi_mgr->delete_dc(dc);
        if (owner_draw && selected) p.image_selected = std::move(rgba);
        else p.image = std::move(rgba);
        p.owner_draw = owner_draw;
        p.image_cx = cx;
        p.image_cy = cy;
    }
}

// ---------------------------------------------------------------------------
// Events from the host
// ---------------------------------------------------------------------------

void User32ExtManager::popup_session_events(const std::shared_ptr<PopupSession>& sp) {
    PopupSession& s = *sp;
    if (s.finished) return;
    PopupMenuTracker::Event e;
    while (s.tracker->next(e)) {
        using K = PopupMenuTracker::EventKind;
        VITREO_TRACE("[popupmenu] event kind=%u hmenu=0x%x pos=%d mouse=%d right=%d\n",
                     static_cast<u32>(e.kind), e.hmenu, e.pos, e.mouse ? 1 : 0, e.right_button ? 1 : 0);
        switch (e.kind) {
        case K::Highlight: {
            if (e.pos < 0) break;
            MenuItemRecord item;
            u32 state = 0;
            {
                std::lock_guard lock(m_menu_mutex);
                const MenuRecord* rec = menu_record(e.hmenu);
                if (rec == nullptr || static_cast<usize>(e.pos) >= rec->items.size()) break;
                item = rec->items[static_cast<usize>(e.pos)];
                state = menu_item_state_flags(item);
            }
            if (item.type & MFT_SEPARATOR) break;
            // Measured order: the old item redraws unselected, the new one
            // selected, then WM_MENUSELECT.
            const auto redraw = [&](u32 hmenu, i32 pos, bool selected) {
                bool od = false;
                {
                    std::lock_guard lock(m_menu_mutex);
                    const MenuRecord* rec = menu_record(hmenu);
                    od = rec && pos >= 0 && static_cast<usize>(pos) < rec->items.size() &&
                         (rec->items[static_cast<usize>(pos)].type & MFT_OWNERDRAW) != 0;
                }
                if (!od) return;
                PopupMenuContent c = sizes_only(s, hmenu);
                popup_render_owner_draw(s, hmenu, s.od_width[hmenu], c, pos, selected);
                s.tracker->push_image_update(hmenu, std::move(c));
                m_host.refresh_popup_menu(s.tracker);
            };
            if (s.hl_menu != 0 && (s.hl_menu != e.hmenu || s.hl_pos != e.pos)) {
                redraw(s.hl_menu, s.hl_pos, false);
            }
            if (s.hl_menu != e.hmenu || s.hl_pos != e.pos) redraw(e.hmenu, e.pos, true);
            s.hl_menu = e.hmenu;
            s.hl_pos = e.pos;
            const bool sub = item.submenu != 0;
            for (const auto& n : s.seq.select(e.hmenu, sub ? static_cast<u32>(e.pos) : item.id, state, sub, e.mouse)) {
                (void)popup_send(s, n.msg, n.wparam, n.lparam);
            }
            break;
        }
        case K::OpenSubmenu: {
            for (const auto& n : s.seq.open_submenu(e.hmenu, static_cast<u32>(std::max(e.pos, 0)))) {
                (void)popup_send(s, n.msg, n.wparam, n.lparam);
            }
            s.tracker->reply(e.ticket, popup_menu_content(s, e.hmenu));
            break;
        }
        case K::RenderOwnerDraw: {
            s.od_width[e.hmenu] = e.width;
            PopupMenuContent c = sizes_only(s, e.hmenu);
            popup_render_owner_draw(s, e.hmenu, e.width, c, -1, false);
            s.tracker->reply(e.ticket, std::move(c));
            break;
        }
        case K::CloseSubmenu:
            for (const auto& n : s.seq.close_submenu(e.hmenu)) (void)popup_send(s, n.msg, n.wparam, n.lparam);
            if (s.hl_menu == e.hmenu) { s.hl_menu = 0; s.hl_pos = -1; }
            break;
        case K::Choose: {
            u32 id = 0;
            bool ok = false;
            {
                std::lock_guard lock(m_menu_mutex);
                const MenuRecord* rec = menu_record(e.hmenu);
                if (rec && e.pos >= 0 && static_cast<usize>(e.pos) < rec->items.size()) {
                    const MenuItemRecord& it = rec->items[static_cast<usize>(e.pos)];
                    // A grayed or disabled item, a separator or a submenu
                    // item is not a choice (measured: Return on a grayed item
                    // does nothing).
                    ok = it.submenu == 0 && !(it.type & MFT_SEPARATOR) && !(it.state & MFS_GRAYED);
                    id = it.id;
                }
            }
            if (e.right_button && (s.flags & popup_menu::TPM_RIGHTBUTTON) == 0) {
                // Learn WM_MENURBUTTONUP: the right button released on an item.
                (void)popup_send(s, 0x0122, static_cast<u64>(e.pos), e.hmenu);
            }
            if (ok) s.seq.choose(e.hmenu, static_cast<u32>(e.pos), id);
            break;
        }
        case K::Ended:
            s.done = true;
            break;
        }
    }
}

namespace {
PopupMenuContent sizes_only(const User32ExtManager::PopupSession& s, u32 hmenu) {
    // The owner-drawn sizes WM_MEASUREITEM answered when the menu opened; a
    // redraw is not a re-measure.
    PopupMenuContent c;
    c.hmenu = hmenu;
    auto it = s.measures.find(hmenu);
    if (it != s.measures.end()) {
        c.items.resize(it->second.size());
        for (usize i = 0; i < it->second.size(); ++i) {
            c.items[i].od_width = it->second[i].first;
            c.items[i].od_height = it->second[i].second;
        }
    }
    return c;
}
}  // namespace

// ---------------------------------------------------------------------------
// The call
// ---------------------------------------------------------------------------

bool User32ExtManager::end_thread_popup_menus(u32 thread_id) {
    std::vector<std::shared_ptr<PopupSession>> sessions;
    {
        std::lock_guard lock(m_popup_mutex);
        auto it = m_popup_sessions.find(thread_id);
        if (it == m_popup_sessions.end() || it->second.empty()) return false;
        sessions = it->second;
    }
    for (auto& s : sessions) {
        s->tracker->request_cancel();
        m_host.cancel_popup_menu(s->tracker);
    }
    return true;
}

void User32ExtManager::track_popup_menu(Marshaler& m, bool ex) {
    // TrackPopupMenu(hMenu, uFlags, x, y, nReserved, hWnd, prcRect: ignored)
    // TrackPopupMenuEx(hMenu, uFlags, x, y, hWnd, lptpm)
    const u32 hmenu = static_cast<u32>(m.arg(0));
    const u32 flags = static_cast<u32>(m.arg(1));
    const i32 x = static_cast<i32>(m.arg32(2));
    const i32 y = static_cast<i32>(m.arg32(3));
    const auto hwnd = static_cast<windowing::HWND>(m.arg(ex ? 4 : 5));
    const GuestAddr tpm = ex ? m.arg_ptr(5) : 0;
    const auto fail = [&](u32 error) {
        set_last_error(error);
        m.set_return(0u);
    };
    // Measured order and errors (menu_track_probe "errors"): the menu first
    // (ERROR_INVALID_MENU_HANDLE), then the window (ERROR_INVALID_WINDOW_HANDLE),
    // undefined TPM_* bits (ERROR_INVALID_FLAGS), a window of another thread
    // or a TPMPARAMS whose cbSize is not 20 (ERROR_INVALID_PARAMETER), a menu
    // already active on this thread without TPM_RECURSE
    // (ERROR_POPUP_ALREADY_ACTIVE). Nothing is sent on failure.
    if (!is_menu_handle(hmenu)) return fail(error_codes::ERROR_INVALID_MENU_HANDLE);
    if (hwnd == windowing::NULL_HWND || !m_hwnd_mgr.is_valid(hwnd)) {
        return fail(error_codes::ERROR_INVALID_WINDOW_HANDLE);
    }
    if (flags & ~popup_menu::kTpmValid) return fail(error_codes::ERROR_INVALID_FLAGS);
    const u32 tid = ThreadManager::get_current_thread_id_static();
    const auto owner_tid = m_hwnd_mgr.owner_thread_id(hwnd);
    if (owner_tid && *owner_tid != tid) return fail(error_codes::ERROR_INVALID_PARAMETER);
    windowing::PopupMenuRequest req;
    if (tpm != 0) {
        // TPMPARAMS: cbSize, rcExclude (20 bytes on x86 and x64).
        if (m_memory.read_u32(tpm).value_or(0) != 20) return fail(error_codes::ERROR_INVALID_PARAMETER);
        req.has_exclude = true;
        req.exclude_left = static_cast<i32>(m_memory.read_u32(tpm + 4).value_or(0));
        req.exclude_top = static_cast<i32>(m_memory.read_u32(tpm + 8).value_or(0));
        req.exclude_right = static_cast<i32>(m_memory.read_u32(tpm + 12).value_or(0));
        req.exclude_bottom = static_cast<i32>(m_memory.read_u32(tpm + 16).value_or(0));
    }
    {
        std::lock_guard lock(m_popup_mutex);
        auto it = m_popup_sessions.find(tid);
        if (it != m_popup_sessions.end() && !it->second.empty() &&
            (flags & popup_menu::TPM_RECURSE) == 0) {
            return fail(ERROR_POPUP_ALREADY_ACTIVE);
        }
    }
    auto s = std::make_shared<PopupSession>();
    s->thread_id = tid;
    s->owner = hwnd;
    s->root = hmenu;
    s->flags = flags;
    s->is64 = m.cpu_is_64bit();
    PopupMenuSequence::Config cfg;
    cfg.flags = flags;
    cfg.root = hmenu;
    {
        std::lock_guard lock(m_menu_mutex);
        const MenuRecord* rec = menu_record(hmenu);
        cfg.root_style = rec ? rec->style : 0;
        cfg.root_is_bar = rec ? !rec->popup : false;
    }
    s->seq = PopupMenuSequence(cfg);
    s->modeless = s->seq.modeless();
    s->tracker = std::make_shared<PopupMenuTracker>();
    req.owner = hwnd;
    req.x = x;
    req.y = y;
    req.flags = flags;
    req.tracker = s->tracker;
    VITREO_TRACE("[popupmenu] TrackPopupMenu%s hmenu=0x%x flags=0x%x pt=%d,%d hwnd=0x%x tpm=%d\n",
                 ex ? "Ex" : "", hmenu, flags, x, y, static_cast<u32>(hwnd), tpm != 0 ? 1 : 0);
    run_popup_session(m, s, req);
}

void User32ExtManager::run_popup_session(Marshaler& m, const std::shared_ptr<PopupSession>& s,
                                         windowing::PopupMenuRequest req) {
    using Note = PopupMenuSequence::Note;
    const auto apply = [&](const std::vector<Note>& notes) {
        for (const Note& n : notes) {
            // The Win32 capture moves to the owner for the menu's lifetime
            // (WM_CAPTURECHANGED to a previous holder, and to the owner when
            // the menu ends). The host's pointer is not captured: the native
            // menu owns the mouse while it tracks.
            if (n.kind == Note::Kind::TakeCapture) {
                const windowing::HWND old = m_hwnd_mgr.get_capture();
                if (old != windowing::NULL_HWND) m_host.set_mouse_capture(windowing::NULL_HWND);
                (void)m_hwnd_mgr.set_capture(s->owner);
                if (old != windowing::NULL_HWND && m_hwnd_mgr.is_valid(old) && m_msgsend_mgr != nullptr) {
                    (void)m_msgsend_mgr->send_message(old, popup_menu::WM_CAPTURECHANGED, 0, s->owner);
                }
            } else if (n.kind == Note::Kind::ReleaseCapture) {
                if (m_hwnd_mgr.get_capture() == s->owner) {
                    m_hwnd_mgr.release_capture();
                    (void)popup_send(*s, popup_menu::WM_CAPTURECHANGED, 0, 0);
                }
            } else {
                (void)popup_send(*s, n.msg, n.wparam, n.lparam);
            }
        }
    };
    {
        std::lock_guard lock(m_popup_mutex);
        m_popup_sessions[s->thread_id].push_back(s);
    }
    const auto unregister = [&] {
        std::lock_guard lock(m_popup_mutex);
        auto& v = m_popup_sessions[s->thread_id];
        v.erase(std::remove(v.begin(), v.end(), s), v.end());
        if (v.empty()) m_popup_sessions.erase(s->thread_id);
    };
    const auto conclude = [&](const PopupMenuSequence::Outcome& o) {
        apply(o.notes);
        if (o.post && m_msgsend_mgr != nullptr && m_hwnd_mgr.is_valid(s->owner)) {
            (void)m_msgsend_mgr->post_message(s->owner, o.post_msg, o.post_w, o.post_l);
        }
    };

    apply(s->seq.begin());
    bool empty = true;
    {
        std::lock_guard lock(m_menu_mutex);
        const MenuRecord* rec = menu_record(s->root);
        empty = rec == nullptr || rec->items.empty();
    }
    if (empty || !m_hwnd_mgr.is_valid(s->owner)) {
        const auto o = s->seq.empty();
        apply(o.notes);
        unregister();
        set_last_error(o.last_error);
        m.set_return(o.ret);
        return;
    }

    req.root = popup_menu_content(*s, s->root);
    // Reports from the host run on this thread, inside its message
    // retrieval (also inside a nested loop the owner runs meanwhile).
    std::weak_ptr<PopupSession> weak = s;
    const u32 tid = s->thread_id;
    s->tracker->wake = [this, weak, tid] {
        (void)m_queue.post_thread_task(tid, [this, weak] {
            if (auto sp = weak.lock()) popup_session_events(sp);
        });
        m_queue.notify_thread(tid);
    };

    if (!m_host.show_popup_menu(req)) {
        unimplemented_once(g_logged, 4, "the host has no popup menus; the menu is not shown");
        s->tracker->finish();
        (void)s->seq.finish();
        unregister();
        set_last_error(error_codes::ERROR_CALL_NOT_IMPLEMENTED);
        m.set_return(0u);
        return;
    }

    if (s->modeless) {
        // MNS_MODELESS: the caller's own loop runs the menu; the outcome is
        // applied when the host reports the end.
        const auto o = s->seq.modeless_return();
        apply(o.notes);
        set_last_error(o.last_error);
        m.set_return(o.ret);
        s->tracker->wake = [this, weak, tid] {
            (void)m_queue.post_thread_task(tid, [this, weak] {
                auto sp = weak.lock();
                if (!sp || sp->finished) return;
                popup_session_events(sp);
                if (sp->done) {
                    sp->finished = true;
                    sp->tracker->finish();
                    const auto out = sp->seq.finish();
                    for (const auto& n : out.notes) {
                        if (n.kind == PopupMenuSequence::Note::Kind::Send) (void)popup_send(*sp, n.msg, n.wparam, n.lparam);
                    }
                    if (out.post && (sp->flags & popup_menu::TPM_RETURNCMD) == 0 && m_msgsend_mgr &&
                        m_hwnd_mgr.is_valid(sp->owner)) {
                        (void)m_msgsend_mgr->post_message(sp->owner, out.post_msg, out.post_w, out.post_l);
                    }
                    std::lock_guard lock(m_popup_mutex);
                    auto& v = m_popup_sessions[sp->thread_id];
                    v.erase(std::remove(v.begin(), v.end(), sp), v.end());
                    if (v.empty()) m_popup_sessions.erase(sp->thread_id);
                }
            });
            m_queue.notify_thread(tid);
        };
        return;
    }

    // The menu loop.
    using Clock = std::chrono::steady_clock;
    bool idle_sent = false;
    while (!s->done) {
        popup_session_events(s);
        if (s->done) break;
        if (!m_hwnd_mgr.is_valid(s->owner) && !s->tracker->cancel_requested()) {
            s->tracker->request_cancel();
            m_host.cancel_popup_menu(s->tracker);
        }
        windowing::MSG msg{};
        const bool got = m_msgloop_mgr != nullptr &&
                         m_msgloop_mgr->get_message(msg, 0, 0, 0, Clock::now() + std::chrono::milliseconds(15));
        if (!got) {
            if (msg.message == windowing::WM::QUIT) {
                // WM_QUIT ends the menu and stays for the caller's loop.
                m_queue.post_quit(static_cast<int>(msg.wParam), tid);
                if (!s->tracker->cancel_requested()) {
                    s->tracker->request_cancel();
                    m_host.cancel_popup_menu(s->tracker);
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
                continue;
            }
            if (!idle_sent && !s->done) {
                idle_sent = true;
                unimplemented_once(g_logged, 8, "no #32768 menu window: WM_ENTERIDLE lParam is NULL");
                (void)popup_send(*s, popup_menu::WM_ENTERIDLE, popup_menu::MSGF_MENU, 0);
            }
            continue;
        }
        idle_sent = false;
        if (call_msg_filter(msg, static_cast<i32>(popup_menu::MSGF_MENU))) continue;
        const u32 id = msg.message;
        if (id == windowing::WM::KEYDOWN || id == 0x0104 /* WM_SYSKEYDOWN */) {
            m_host.popup_menu_key(s->tracker, static_cast<u32>(msg.wParam));
            continue;
        }
        if (id == windowing::WM::KEYUP || id == 0x0105 || id == 0x0102 || id == 0x0106 ||
            id == 0x0103 || id == 0x0107) {
            continue;  // the rest of the menu's keyboard input
        }
        if ((id >= 0x0200 && id <= 0x020E) || (id >= 0x00A0 && id <= 0x00AD)) {
            continue;  // the menu owns the mouse
        }
        (void)m_msgloop_mgr->translate_message(msg);
        (void)m_msgloop_mgr->dispatch_message(msg);
    }
    s->finished = true;
    s->tracker->finish();
    const auto o = s->seq.finish();
    unregister();
    conclude(o);
    VITREO_TRACE("[popupmenu] end ret=0x%llx err=%u post=0x%x w=0x%llx\n",
                 static_cast<unsigned long long>(o.ret), o.last_error, o.post ? o.post_msg : 0u,
                 static_cast<unsigned long long>(o.post_w));
    set_last_error(o.last_error);
    m.set_return(o.ret);
}

void User32ExtManager::impl_TrackPopupMenu(Marshaler& m) { track_popup_menu(m, false); }

}  // namespace vitreo::winapi::user32
