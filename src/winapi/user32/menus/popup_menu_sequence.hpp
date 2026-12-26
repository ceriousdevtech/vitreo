// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file popup_menu_sequence.hpp
/// @brief The notifications TrackPopupMenu sends its owner, in order, and
/// its outcome -- the Win32 side of the contract, independent of how the
/// host shows the menu.
///
/// Source: Learn (TrackPopupMenu, TrackPopupMenuEx, WM_ENTERMENULOOP,
/// WM_INITMENU, WM_INITMENUPOPUP, WM_MENUSELECT, WM_UNINITMENUPOPUP,
/// WM_EXITMENULOOP, WM_MENUCOMMAND, MENUINFO) and, for everything Learn leaves
/// open, Windows 11 as measured by tools/oracle_probe/menu_track_probe.c
/// (tests/oracle_data/menu_track_probe{32,64}.expected, identical on x86 and
/// x64):
///  * start: WM_ENTERMENULOOP(TRUE), the capture moves to the owner,
///    WM_INITMENU(root), WM_INITMENUPOPUP(root, MAKELONG(0, FALSE));
///  * a submenu opening: WM_INITMENUPOPUP(sub, MAKELONG(pos, FALSE)); closing:
///    WM_UNINITMENUPOPUP(sub, 0);
///  * highlighting: WM_MENUSELECT(MAKEWPARAM(id, flags), hmenu) -- the item's
///    position instead of its id for a submenu item; flags are the item's
///    MF_* state and type bits | MF_HILITE, | MF_POPUP for a submenu item,
///    | MF_MOUSESELECT when the mouse did it;
///  * end: open submenus close (innermost first), the capture is released
///    (WM_CAPTURECHANGED), WM_UNINITMENUPOPUP(root, 0),
///    WM_MENUSELECT(MAKEWPARAM(0, 0xFFFF), NULL), WM_EXITMENULOOP(TRUE);
///  * TPM_NONOTIFY drops WM_ENTERMENULOOP, WM_INITMENU, every
///    WM_INITMENUPOPUP, the root's WM_UNINITMENUPOPUP and WM_EXITMENULOOP; a
///    submenu's WM_UNINITMENUPOPUP, WM_MENUSELECT, WM_ENTERIDLE and the
///    command message after a choice are still sent;
///  * a choice without TPM_RETURNCMD returns TRUE and posts WM_COMMAND
///    (MAKEWPARAM(id, 0), 0) -- also for the window menu -- or, when the ROOT
///    menu has MNS_NOTIFYBYPOS, WM_MENUCOMMAND(position, menu holding the
///    item); with TPM_RETURNCMD it returns the id (the position under
///    MNS_NOTIFYBYPOS) and posts nothing. A cancelled menu returns TRUE, or 0
///    with TPM_RETURNCMD. The last error is 0 afterwards, or
///    ERROR_FILE_NOT_FOUND when the menu was made by CreateMenu;
///  * a menu with no items (after WM_INITMENUPOPUP) is not shown: the
///    capture is released, then WM_EXITMENULOOP, WM_UNINITMENUPOPUP; it
///    returns 0 with ERROR_FILE_NOT_FOUND, TPM_RETURNCMD or not;
///  * MNS_MODELESS: the call returns right after WM_INITMENUPOPUP (the
///    capture released, TRUE, 0 with TPM_RETURNCMD); the menu then runs in
///    the caller's own message loop and ends with WM_UNINITMENUPOPUP,
///    WM_MENUSELECT(0xFFFF) and WM_EXITMENULOOP; a choice posts its command
///    message unless TPM_RETURNCMD was given.

#include <vitreo/common.hpp>

#include <algorithm>
#include <vector>

namespace vitreo::winapi::inline user32 {

namespace popup_menu {
inline constexpr u32 WM_CAPTURECHANGED = 0x0215;
inline constexpr u32 WM_ENTERMENULOOP = 0x0211;
inline constexpr u32 WM_EXITMENULOOP = 0x0212;
inline constexpr u32 WM_INITMENU = 0x0116;
inline constexpr u32 WM_INITMENUPOPUP = 0x0117;
inline constexpr u32 WM_MENUSELECT = 0x011F;
inline constexpr u32 WM_UNINITMENUPOPUP = 0x0125;
inline constexpr u32 WM_MENUCOMMAND = 0x0126;
inline constexpr u32 WM_COMMAND = 0x0111;
inline constexpr u32 WM_ENTERIDLE = 0x0121;
inline constexpr u32 WM_MEASUREITEM = 0x002C;
inline constexpr u32 WM_DRAWITEM = 0x002B;
inline constexpr u32 MSGF_MENU = 2;
inline constexpr u32 TPM_RECURSE = 0x0001, TPM_RIGHTBUTTON = 0x0002, TPM_NONOTIFY = 0x0080,
                     TPM_RETURNCMD = 0x0100, TPM_LAYOUTRTL = 0x8000, TPM_WORKAREA = 0x10000;
/// Every TPM_* bit winuser.h defines; any other bit is ERROR_INVALID_FLAGS
/// (measured for 0x200 and 0x20000).
inline constexpr u32 kTpmValid = 0x1FDFFu;
inline constexpr u32 MF_HILITE = 0x0080, MF_POPUP = 0x0010, MF_MOUSESELECT = 0x8000;
inline constexpr u32 MNS_NOTIFYBYPOS = 0x08000000u, MNS_MODELESS = 0x40000000u,
                     MNS_NOCHECK = 0x80000000u;
inline constexpr u32 ERROR_FILE_NOT_FOUND = 2;
}  // namespace popup_menu

class PopupMenuSequence {
public:
    struct Note {
        enum class Kind : u8 { Send, TakeCapture, ReleaseCapture };
        Kind kind = Kind::Send;
        u32 msg = 0;
        u64 wparam = 0;
        u64 lparam = 0;
        bool operator==(const Note&) const = default;
    };
    struct Config {
        u32 flags = 0;          ///< TPM_*
        u32 root = 0;           ///< HMENU
        u32 root_style = 0;     ///< the root's MENUINFO.dwStyle
        bool root_is_bar = false;  ///< made by CreateMenu
    };
    struct Outcome {
        std::vector<Note> notes;
        u64 ret = 0;
        u32 last_error = 0;
        bool post = false;      ///< post @c post_msg to the owner
        u32 post_msg = 0;
        u64 post_w = 0, post_l = 0;
    };

    explicit PopupMenuSequence(Config c) : m_c(c) {}

    [[nodiscard]] bool notify() const { return (m_c.flags & popup_menu::TPM_NONOTIFY) == 0; }
    [[nodiscard]] bool modeless() const { return (m_c.root_style & popup_menu::MNS_MODELESS) != 0; }

    std::vector<Note> begin() const {
        using namespace popup_menu;
        std::vector<Note> n;
        if (notify()) n.push_back(send(WM_ENTERMENULOOP, 1, 0));
        n.push_back({Note::Kind::TakeCapture});
        if (notify()) {
            n.push_back(send(WM_INITMENU, m_c.root, 0));
            n.push_back(send(WM_INITMENUPOPUP, m_c.root, 0));
        }
        return n;
    }

    /// The call returns here for MNS_MODELESS.
    Outcome modeless_return() const {
        Outcome o;
        o.notes.push_back({Note::Kind::ReleaseCapture});
        o.ret = (m_c.flags & popup_menu::TPM_RETURNCMD) ? 0 : 1;
        o.last_error = m_c.root_is_bar ? popup_menu::ERROR_FILE_NOT_FOUND : 0;
        return o;
    }

    Outcome empty() const {
        using namespace popup_menu;
        Outcome o;
        o.notes.push_back({Note::Kind::ReleaseCapture});
        if (notify()) {
            o.notes.push_back(send(WM_EXITMENULOOP, 1, 0));
            o.notes.push_back(send(WM_UNINITMENUPOPUP, m_c.root, 0));
        }
        o.ret = 0;
        o.last_error = ERROR_FILE_NOT_FOUND;
        return o;
    }

    std::vector<Note> open_submenu(u32 hmenu, u32 pos) {
        if (std::find(m_open.begin(), m_open.end(), hmenu) == m_open.end()) m_open.push_back(hmenu);
        if (!notify()) return {};
        return {send(popup_menu::WM_INITMENUPOPUP, hmenu, pos & 0xFFFFu)};
    }

    std::vector<Note> close_submenu(u32 hmenu) {
        auto it = std::find(m_open.begin(), m_open.end(), hmenu);
        if (it == m_open.end()) return {};
        // Closing a menu closes the ones opened from it too.
        std::vector<Note> n;
        for (usize i = m_open.size(); i-- > static_cast<usize>(it - m_open.begin());) {
            n.push_back(send(popup_menu::WM_UNINITMENUPOPUP, m_open[i], 0));
        }
        m_open.erase(it, m_open.end());
        return n;
    }

    /// @p item_word: the id, or the position for a submenu item; @p state:
    /// the item's MF_* bits (GetMenuState's low byte form).
    std::vector<Note> select(u32 hmenu, u32 item_word, u32 state, bool submenu, bool mouse) const {
        using namespace popup_menu;
        const u32 flags = (state | MF_HILITE | (submenu ? MF_POPUP : 0u) | (mouse ? MF_MOUSESELECT : 0u)) & 0xFFFFu;
        return {send(WM_MENUSELECT, (item_word & 0xFFFFu) | (static_cast<u64>(flags) << 16), hmenu)};
    }

    void choose(u32 hmenu, u32 pos, u32 id) {
        m_chosen = true;
        m_chosen_menu = hmenu;
        m_chosen_pos = pos;
        m_chosen_id = id;
    }
    [[nodiscard]] bool chosen() const { return m_chosen; }

    Outcome finish() {
        using namespace popup_menu;
        Outcome o;
        for (usize i = m_open.size(); i-- > 0;) o.notes.push_back(send(WM_UNINITMENUPOPUP, m_open[i], 0));
        m_open.clear();
        if (!modeless()) o.notes.push_back({Note::Kind::ReleaseCapture});
        if (notify()) o.notes.push_back(send(WM_UNINITMENUPOPUP, m_c.root, 0));
        o.notes.push_back(send(WM_MENUSELECT, u64{0xFFFF} << 16, 0));
        if (notify()) o.notes.push_back(send(WM_EXITMENULOOP, 1, 0));
        const bool retcmd = (m_c.flags & TPM_RETURNCMD) != 0;
        const bool bypos = (m_c.root_style & MNS_NOTIFYBYPOS) != 0;
        if (m_chosen && retcmd) {
            o.ret = bypos ? m_chosen_pos : m_chosen_id;
        } else {
            o.ret = retcmd ? 0 : 1;
            if (m_chosen) {
                o.post = true;
                o.post_msg = bypos ? WM_MENUCOMMAND : WM_COMMAND;
                o.post_w = bypos ? m_chosen_pos : (m_chosen_id & 0xFFFFu);
                o.post_l = bypos ? m_chosen_menu : 0;
            }
        }
        o.last_error = m_c.root_is_bar ? ERROR_FILE_NOT_FOUND : 0;
        return o;
    }

private:
    static Note send(u32 msg, u64 w, u64 l) { return {Note::Kind::Send, msg, w, l}; }
    Config m_c;
    std::vector<u32> m_open;
    bool m_chosen = false;
    u32 m_chosen_menu = 0, m_chosen_pos = 0, m_chosen_id = 0;
};

}  // namespace vitreo::winapi::user32
