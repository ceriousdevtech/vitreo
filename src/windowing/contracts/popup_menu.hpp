// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file popup_menu.hpp
/// @brief TrackPopupMenu's host boundary: the menu content user32 hands the
/// host, the channel the host reports the user's actions back on, and the
/// placement rule (Win32 screen pixels) both sides share.
///
/// user32 owns the Win32 contract (the modal loop, every notification, the
/// return value). The host only shows a native menu built from
/// PopupMenuContent and reports what the user does with it. A submenu's
/// content is requested when it is about to open, because the owner fills it
/// in WM_INITMENUPOPUP; that request blocks the host until the tracking
/// thread answered it.

#include <vitreo/common.hpp>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace vitreo::windowing {

/// One item of a popup menu as the host shows it.
struct PopupMenuItem {
    enum class Kind : u8 { Command, Separator, Submenu };
    Kind kind = Kind::Command;
    u32 id = 0;        ///< command identifier (Command)
    u32 submenu = 0;   ///< HMENU of the submenu (Submenu)
    /// Item text as stored ('&' mnemonic markers included; the host strips
    /// them). Text after a tab is the accelerator column.
    std::wstring text;
    bool checked = false;
    bool radio = false;         ///< MFT_RADIOCHECK
    bool disabled = false;      ///< MFS_GRAYED / MFS_DISABLED
    bool is_default = false;    ///< MFS_DEFAULT (bold)
    bool hilite = false;        ///< MFS_HILITE
    bool right_order = false;   ///< MFT_RIGHTORDER
    bool column_break = false;  ///< MFT_MENUBREAK / MFT_MENUBARBREAK
    /// MFT_OWNERDRAW: the whole item is @ref image, which the owner drew in
    /// WM_DRAWITEM; @ref image_selected is its ODS_SELECTED rendering once
    /// the item was highlighted. @ref od_width / @ref od_height are what
    /// WM_MEASUREITEM answered.
    bool owner_draw = false;
    i32 od_width = 0, od_height = 0;
    /// MFT_BITMAP: the item is @ref image alone, with no text.
    bool image_only = false;
    /// hbmpItem, an MFT_BITMAP bitmap, an HBMMENU_CALLBACK rendering, or an
    /// owner-drawn item: top-down RGBA8, @ref image_cx x @ref image_cy.
    std::vector<u8> image;
    std::vector<u8> image_selected;
    i32 image_cx = 0, image_cy = 0;
    /// HBMMENU_SYSTEM .. HBMMENU_POPUP_MINIMIZE (1..11): a stock image the
    /// host supplies from its own artwork. 0 = none.
    u32 stock_image = 0;
    /// SetMenuItemBitmaps / MIIM_CHECKMARKS bitmaps (RGBA8), empty = default.
    std::vector<u8> check_on, check_off;
    i32 check_cx = 0, check_cy = 0;
};

/// The items of one HMENU, read when the menu is about to be shown.
struct PopupMenuContent {
    u32 hmenu = 0;
    bool no_check = false;  ///< MNS_NOCHECK: no check-mark column
    std::vector<PopupMenuItem> items;
};

/// The channel between the tracking thread (user32) and the host's UI thread
/// for one TrackPopupMenu call. Thread-safe; shared by both sides.
class PopupMenuTracker {
public:
    enum class EventKind : u8 {
        Highlight,        ///< the item at @c pos of @c hmenu is highlighted (pos -1: none)
        OpenSubmenu,      ///< request: @c hmenu (item @c pos of @c parent) opens
        CloseSubmenu,     ///< a submenu closed
        Choose,           ///< the user chose item @c pos of @c hmenu
        RenderOwnerDraw,  ///< request: draw @c hmenu's owner-drawn items @c width wide
        Ended,            ///< the host menu is gone (after Choose, or cancelled)
    };
    struct Event {
        EventKind kind = EventKind::Ended;
        u32 hmenu = 0;
        u32 parent = 0;
        i32 pos = -1;
        i32 width = 0;
        bool mouse = false;         ///< caused by the mouse (MF_MOUSESELECT)
        bool right_button = false;  ///< Choose by a right-button release
        u64 ticket = 0;
    };

    /// Wakes the tracking thread; set by user32 before the host sees the
    /// tracker. Called with no lock held.
    std::function<void()> wake;

    // ---- host side --------------------------------------------------------
    void post(Event e) {
        {
            std::lock_guard lock(m_mutex);
            if (e.kind == EventKind::Ended) m_host_ended = true;
            m_events.push_back(e);
        }
        if (wake) wake();
    }
    /// Queue a request (OpenSubmenu / RenderOwnerDraw); answered by reply().
    u64 request(Event e) {
        u64 ticket = 0;
        {
            std::lock_guard lock(m_mutex);
            ticket = ++m_next_ticket;
            e.ticket = ticket;
            m_events.push_back(e);
        }
        if (wake) wake();
        return ticket;
    }
    /// Wait up to @p slice for the answer to @p ticket. True with @p out
    /// filled when it arrived; also true (with @p out empty) once the
    /// tracking thread stopped answering because the session is over.
    bool wait_reply(u64 ticket, PopupMenuContent& out, std::chrono::milliseconds slice) {
        std::unique_lock lock(m_mutex);
        const auto ready = [&] { return m_replies.count(ticket) != 0 || m_session_over; };
        if (!m_cv.wait_for(lock, slice, ready)) return false;
        auto it = m_replies.find(ticket);
        if (it != m_replies.end()) {
            out = std::move(it->second);
            m_replies.erase(it);
        }
        return true;
    }
    /// Owner-drawn images re-rendered after a highlight change, to apply.
    std::vector<std::pair<u32, PopupMenuContent>> take_image_updates() {
        std::lock_guard lock(m_mutex);
        std::vector<std::pair<u32, PopupMenuContent>> out;
        out.swap(m_image_updates);
        return out;
    }
    [[nodiscard]] bool cancel_requested() const {
        std::lock_guard lock(m_mutex);
        return m_cancel;
    }

    // ---- tracking-thread side ---------------------------------------------
    bool next(Event& e) {
        std::lock_guard lock(m_mutex);
        if (m_events.empty()) return false;
        e = m_events.front();
        m_events.pop_front();
        return true;
    }
    void reply(u64 ticket, PopupMenuContent content) {
        {
            std::lock_guard lock(m_mutex);
            m_replies[ticket] = std::move(content);
        }
        m_cv.notify_all();
    }
    /// Images of @p hmenu's items to replace (only the items whose image
    /// fields are filled; the rest are empty).
    void push_image_update(u32 hmenu, PopupMenuContent content) {
        std::lock_guard lock(m_mutex);
        m_image_updates.emplace_back(hmenu, std::move(content));
    }
    /// EndMenu / WM_CANCELMODE: the host should close the menu.
    void request_cancel() {
        std::lock_guard lock(m_mutex);
        m_cancel = true;
    }
    /// The tracking thread answers no more requests.
    void finish() {
        {
            std::lock_guard lock(m_mutex);
            m_session_over = true;
        }
        m_cv.notify_all();
    }
    [[nodiscard]] bool host_ended() const {
        std::lock_guard lock(m_mutex);
        return m_host_ended;
    }

private:
    mutable std::mutex m_mutex;
    std::condition_variable m_cv;
    std::deque<Event> m_events;
    std::unordered_map<u64, PopupMenuContent> m_replies;
    std::vector<std::pair<u32, PopupMenuContent>> m_image_updates;
    u64 m_next_ticket = 0;
    bool m_cancel = false;
    bool m_session_over = false;
    bool m_host_ended = false;
};

/// What user32 asks the host to show.
struct PopupMenuRequest {
    u32 owner = 0;   ///< HWND
    i32 x = 0, y = 0;
    u32 flags = 0;   ///< TPM_*
    bool has_exclude = false;
    i32 exclude_left = 0, exclude_top = 0, exclude_right = 0, exclude_bottom = 0;
    PopupMenuContent root;
    std::shared_ptr<PopupMenuTracker> tracker;
};

/// TrackPopupMenu's placement of a @p w x @p h menu, in Win32 screen pixels,
/// measured on Windows 11 (menu_track_probe "rect ..." scenarios, x86 = x64):
///  * TPM_CENTERALIGN puts x at the middle (x - w/2), TPM_RIGHTALIGN at the
///    right edge (x - w); TPM_VCENTERALIGN / TPM_BOTTOMALIGN likewise for y;
///  * a menu that would overlap TPMPARAMS.rcExclude moves beside it: right of
///    it for TPM_HORIZONTAL (left of it when right-aligned or when it does not
///    fit), below it for TPM_VERTICAL (above when bottom-aligned or when it
///    does not fit);
///  * a menu past the right edge of the bounds is pushed back inside; one
///    past the bottom flips above y (its bottom at y);
///  * the bounds are the work area when TPM_WORKAREA is set or (x, y) lies in
///    it, else the monitor.
struct PopupMenuBounds { i32 left, top, right, bottom; };
[[nodiscard]] inline PopupMenuBounds popup_menu_place(i32 x, i32 y, i32 w, i32 h, u32 flags,
                                                     const PopupMenuBounds* exclude,
                                                     const PopupMenuBounds& bounds) {
    constexpr u32 kCenter = 0x4, kRight = 0x8, kVCenter = 0x10, kBottom = 0x20, kVertical = 0x40;
    i32 left = (flags & kRight) ? x - w : (flags & kCenter) ? x - w / 2 : x;
    i32 top = (flags & kBottom) ? y - h : (flags & kVCenter) ? y - h / 2 : y;
    if (exclude != nullptr && left < exclude->right && left + w > exclude->left &&
        top < exclude->bottom && top + h > exclude->top) {
        if (flags & kVertical) {
            const bool above = (flags & kBottom) != 0 || exclude->bottom + h > bounds.bottom;
            top = above ? exclude->top - h : exclude->bottom;
        } else {
            const bool before = (flags & kRight) != 0 || exclude->right + w > bounds.right;
            left = before ? exclude->left - w : exclude->right;
        }
    }
    if (left + w > bounds.right) left = bounds.right - w;
    if (left < bounds.left) left = bounds.left;
    if (top + h > bounds.bottom) top = std::max(bounds.top, y - h);
    if (top < bounds.top) top = bounds.top;
    return {left, top, left + w, top + h};
}

} // namespace vitreo::windowing
