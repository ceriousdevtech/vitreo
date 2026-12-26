// SPDX-License-Identifier: LGPL-2.1-only

/// @file control_comboex.cpp
/// @brief ComboBoxEx32: the CBEM_* / CB_* class procedure and its
/// notifications; AppKit presents it as an image + text field + drop-down
/// menu (CocoaBridge::comboex_*).
///
/// Contract: Learn "ComboBoxEx Control Reference" (CBEM_*, COMBOBOXEXITEM,
/// CBEN_*, NMCBEENDEDIT) and the CB_* / CBN_* messages it forwards. Values
/// Learn leaves open were measured by tools/oracle_probe/comboex_probe
/// (tests/oracle_data/comboex_probe{32,64}.expected):
///  - a CBS_DROPDOWN control has a "ComboBox" child whose child is an
///    "Edit"; CBS_DROPDOWNLIST has no edit (CBEM_GETEDITCONTROL NULL);
///  - CBEM_INSERTITEM past the end fails with -1; iItem -1 appends;
///  - CBEN_INSERTITEM / CBEN_DELETEITEM are sent per item (CBX_RESETCONTENT
///    deletes each);
///  - iItem -1 is the edit item: CBEM_SETITEM sets the edit text and image
///    without changing the selection; CBX_SETCURSEL copies the item's text;
///  - the window is the closed height (< the requested drop-down height).

#include "winapi/user32/user32_internal.hpp"
#include "winapi/user32/messages/message_send_internal.hpp"
#include "winapi/user32/ansi_text.hpp"
#include "winapi/core/marshaler.hpp"
#include "core/memory/guest_memory.hpp"

#include <algorithm>
#include <cstdio>
#include <mutex>

namespace vitreo::winapi::inline user32 {

namespace {

constexpr u32 CBEM_INSERTITEMA = 0x401, CBEM_SETIMAGELIST = 0x402, CBEM_GETIMAGELIST = 0x403,
              CBEM_GETITEMA = 0x404, CBEM_SETITEMA = 0x405, CBEM_GETCOMBOCONTROL = 0x406,
              CBEM_GETEDITCONTROL = 0x407, CBEM_SETEXSTYLE = 0x408, CBEM_GETEXSTYLE = 0x409,
              CBEM_HASEDITCHANGED = 0x40A, CBEM_INSERTITEMW = 0x40B, CBEM_SETITEMW = 0x40C,
              CBEM_GETITEMW = 0x40D, CBEM_SETEXTENDEDSTYLE = 0x40E;
constexpr u32 CBX_GETEDITSEL = 0x140, CBX_LIMITTEXT = 0x141, CBX_SETEDITSEL = 0x142, CBX_DELETESTRING = 0x144,
              CBX_GETCOUNT = 0x146, CBX_GETCURSEL = 0x147, CBX_GETLBTEXT = 0x148, CBX_GETLBTEXTLEN = 0x149,
              CBX_RESETCONTENT = 0x14B, CBX_FINDSTRING = 0x14C, CBX_SETCURSEL = 0x14E,
              CBX_SHOWDROPDOWN = 0x14F, CBX_GETITEMDATA = 0x150, CBX_SETITEMDATA = 0x151,
              CBX_GETDROPPEDCONTROLRECT = 0x152, CBX_SETITEMHEIGHT = 0x153, CBX_GETITEMHEIGHT = 0x154,
              CBX_GETDROPPEDSTATE = 0x157, CBX_FINDSTRINGEXACT = 0x158, CBX_GETDROPPEDWIDTH = 0x15F,
              CBX_SETDROPPEDWIDTH = 0x160;
constexpr u32 CBEIF_TEXT = 1, CBEIF_IMAGE = 2, CBEIF_SELECTEDIMAGE = 4, CBEIF_OVERLAY = 8, CBEIF_INDENT = 0x10,
              CBEIF_LPARAM = 0x20, CBEIF_DI_SETITEM = 0x10000000;
constexpr i32 CBEN_GETDISPINFOA = -800, CBEN_INSERTITEM = -801, CBEN_DELETEITEM = -802, CBEN_BEGINEDIT = -804,
              CBEN_ENDEDITA = -805, CBEN_ENDEDITW = -806, CBEN_GETDISPINFOW = -807;
constexpr u32 CBN_SELCHANGE = 1, CBN_EDITCHANGE = 5, CBN_EDITUPDATE = 6, CBN_DROPDOWN = 7, CBN_CLOSEUP = 8,
              CBN_SELENDOK = 9, CBN_SELENDCANCEL = 10;
constexpr u32 CBS_TYPEMASK = 3, CBS_DROPDOWNLIST = 3;
constexpr i32 kClosedHeight = 23;

void unimplemented(const char* what) {
    static std::mutex mutex;
    static std::vector<std::string> seen;
    std::lock_guard lock(mutex);
    if (std::find(seen.begin(), seen.end(), what) != seen.end()) return;
    seen.emplace_back(what);
    std::fprintf(stderr, "[vitreo] UNIMPLEMENTED comctl32!%s\n", what);
}

std::u16string read_text(Marshaler& m, GuestAddr p, bool wide) {
    std::u16string out;
    if (p == 0) return out;
    if (wide) {
        for (u32 i = 0; i < 32768; ++i) {
            const u16 ch = m.read_u16(p + i * 2).value_or(0);
            if (ch == 0) break;
            out.push_back(ch);
        }
    } else if (auto s = m.read_ansi_string(p); s.is_ok()) {
        for (wchar_t c : ansi_text::text_from_acp(s.value())) out.push_back(static_cast<char16_t>(c));
    }
    return out;
}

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

/// COMBOBOXEXITEM offsets.
struct ItemLayout {
    u32 mask = 0, item, text, cch, image, selimage, overlay, indent, lparam, size;
    explicit ItemLayout(bool x64)
        : item(x64 ? 8 : 4), text(x64 ? 16 : 8), cch(x64 ? 24 : 12), image(x64 ? 28 : 16),
          selimage(x64 ? 32 : 20), overlay(x64 ? 36 : 24), indent(x64 ? 40 : 28), lparam(x64 ? 48 : 32),
          size(x64 ? 56 : 36) {}
};

thread_local GuestAddr t_cbex_scratch = 0;
GuestAddr cbex_scratch(Marshaler& m) {
    if (t_cbex_scratch == 0)
        t_cbex_scratch = m.memory().map_first_fit(0x10000000, 0x2000, MemoryProtection::ReadWrite);
    return t_cbex_scratch;
}

} // namespace

namespace {
/// The edit text is the window text (SetWindowText reaches the window
/// without a message): take it from there.
void refresh_edit_text(windowing::HwndManager& mgr, windowing::HWND hwnd, ComboExModel& model) {
    if (auto* w = mgr.find(hwnd)) model.edit_text.assign(w->title.begin(), w->title.end());
}
} // namespace

bool MessageSendManager::is_comboex(windowing::HWND hwnd) {
    auto* win = window_data(hwnd);
    if (!win) return false;
    auto name = win->control_class_name();
    for (auto& c : name) c = static_cast<wchar_t>(std::towlower(c));
    return name == L"comboboxex32";
}

void MessageSendManager::comboex_command(windowing::HWND hwnd, u32 code) {
    auto* win = m_hwnd_mgr.find(hwnd);
    if (!win) return;
    (void)send_message(control_notify_target(hwnd), windowing::WM::COMMAND,
                       (static_cast<u64>(code) << 16) | (win->ctrl_id & 0xFFFF), hwnd);
}

u64 MessageSendManager::comboex_notify_item(Marshaler& m, windowing::HWND hwnd, i32 code, i32 index) {
    // NMCOMBOBOXEX {NMHDR hdr; COMBOBOXEXITEM ceItem;}
    auto* win = m_hwnd_mgr.find(hwnd);
    const GuestAddr nm = cbex_scratch(m);
    if (!win || nm == 0) return 0;
    const bool x64 = m.cpu_is_64bit();
    const ItemLayout L(x64);
    for (u32 i = 0; i < 0x200; i += 4) (void)m.write_u32(nm + i, 0);
    const u32 hdr = x64 ? 24u : 12u;
    if (x64) { (void)m.write_u64(nm, hwnd); (void)m.write_u64(nm + 8, win->ctrl_id); (void)m.write_u32(nm + 16, static_cast<u32>(code)); }
    else { (void)m.write_u32(nm, hwnd); (void)m.write_u32(nm + 4, win->ctrl_id); (void)m.write_u32(nm + 8, static_cast<u32>(code)); }
    const GuestAddr it = nm + hdr;
    (void)m.write_ptr(it + L.item, static_cast<u64>(static_cast<i64>(index)));
    {
        std::lock_guard lock(m_control_state_mutex);
        auto& model = m_comboexes[hwnd];
        if (index >= 0 && index < static_cast<i32>(model.items.size())) {
            const auto& item = model.items[index];
            (void)m.write_u32(it + L.mask, CBEIF_IMAGE | CBEIF_SELECTEDIMAGE | CBEIF_OVERLAY | CBEIF_INDENT | CBEIF_LPARAM);
            (void)m.write_u32(it + L.image, static_cast<u32>(item.image));
            (void)m.write_u32(it + L.selimage, static_cast<u32>(item.selected_image));
            (void)m.write_u32(it + L.overlay, static_cast<u32>(item.overlay));
            (void)m.write_u32(it + L.indent, static_cast<u32>(item.indent));
            (void)m.write_ptr(it + L.lparam, item.lparam);
        }
    }
    return send_message(control_notify_target(hwnd), windowing::WM::NOTIFY, win->ctrl_id, nm);
}

void MessageSendManager::comboex_resolve(Marshaler& m, windowing::HWND hwnd) {
    // CBEN_GETDISPINFO (NMCOMBOBOXEX) for each item whose text or images are
    // callbacks (LPSTR_TEXTCALLBACK / I_IMAGECALLBACK), as Windows asks
    // before drawing them (Learn CBEN_GETDISPINFO).
    auto* win = m_hwnd_mgr.find(hwnd);
    if (!win) return;
    const bool x64 = m.cpu_is_64bit();
    const ItemLayout L(x64);
    const u32 hdr = x64 ? 24u : 12u;
    for (usize i = 0;; ++i) {
        u32 mask = 0;
        bool unicode = true;
        u64 lparam = 0;
        {
            std::lock_guard lock(m_control_state_mutex);
            auto& model = m_comboexes[hwnd];
            if (i >= model.items.size()) break;
            auto& item = model.items[i];
            if (item.resolved) continue;
            if (!item.text) mask |= CBEIF_TEXT;
            if (item.image == -1) mask |= CBEIF_IMAGE;
            if (item.selected_image == -1) mask |= CBEIF_SELECTEDIMAGE;
            if (mask == 0) { item.shown_text = item.text.value_or(u""); item.shown_image = item.image;
                             item.shown_selected_image = item.selected_image; item.resolved = true; continue; }
            unicode = model.unicode;
            lparam = item.lparam;
        }
        const GuestAddr nm = cbex_scratch(m);
        if (!nm) return;
        for (u32 k = 0; k < 0x400; k += 4) (void)m.write_u32(nm + k, 0);
        const i32 code = unicode ? CBEN_GETDISPINFOW : CBEN_GETDISPINFOA;
        if (x64) { (void)m.write_u64(nm, hwnd); (void)m.write_u64(nm + 8, win->ctrl_id); (void)m.write_u32(nm + 16, static_cast<u32>(code)); }
        else { (void)m.write_u32(nm, hwnd); (void)m.write_u32(nm + 4, win->ctrl_id); (void)m.write_u32(nm + 8, static_cast<u32>(code)); }
        const GuestAddr it = nm + hdr;
        const GuestAddr buf = nm + 0x100;
        (void)m.write_u32(it + L.mask, mask);
        (void)m.write_ptr(it + L.item, i);
        (void)m.write_ptr(it + L.text, buf);
        (void)m.write_u32(it + L.cch, 260);
        (void)m.write_ptr(it + L.lparam, lparam);
        (void)send_message(control_notify_target(hwnd), windowing::WM::NOTIFY, win->ctrl_id, nm);
        std::u16string text;
        if (mask & CBEIF_TEXT) text = read_text(m, static_cast<GuestAddr>(m.read_ptr(it + L.text).value_or(0)), unicode);
        const i32 image = static_cast<i32>(m.read_u32(it + L.image).value_or(0));
        const i32 sel = static_cast<i32>(m.read_u32(it + L.selimage).value_or(0));
        const bool keep = (m.read_u32(it + L.mask).value_or(0) & CBEIF_DI_SETITEM) != 0;
        std::lock_guard lock(m_control_state_mutex);
        auto& model = m_comboexes[hwnd];
        if (i >= model.items.size()) break;
        auto& item = model.items[i];
        item.shown_text = (mask & CBEIF_TEXT) ? text : item.text.value_or(u"");
        item.shown_image = (mask & CBEIF_IMAGE) ? image : item.image;
        item.shown_selected_image = (mask & CBEIF_SELECTEDIMAGE) ? sel : item.selected_image;
        if (keep) {
            if (mask & CBEIF_TEXT) item.text = text;
            if (mask & CBEIF_IMAGE) item.image = image;
            if (mask & CBEIF_SELECTEDIMAGE) item.selected_image = sel;
        }
        item.resolved = true;
    }
}

void MessageSendManager::present_comboex(windowing::HWND hwnd) {
    windowing::CocoaBridge::ComboExPresentation view;
    u64 himl = 0;
    i32 image = -1;
    {
        std::lock_guard lock(m_control_state_mutex);
        auto& model = m_comboexes[hwnd];
        refresh_edit_text(m_hwnd_mgr, hwnd, model);
        view.text = model.edit_text;
        view.editable = !model.dropdown_list;
        auto sel_image = [](const ComboExItem& it) { return it.resolved ? it.shown_selected_image : it.selected_image; };
        image = model.cur_sel >= 0 && model.cur_sel < static_cast<i32>(model.items.size())
            ? sel_image(model.items[model.cur_sel]) : model.edit_image;
        himl = model.image_list;
        for (const auto& item : model.items) {
            windowing::CocoaBridge::ComboExMenuItem mi;
            mi.text = item.text ? *item.text : item.shown_text;
            mi.indent = item.indent;
            mi.image = item.resolved ? item.shown_image : item.image;
            view.items.push_back(std::move(mi));
        }
        view.selected = model.cur_sel;
    }
    if (himl && m_image_list_services.display_rgba) {
        if (image >= 0) (void)m_image_list_services.display_rgba(static_cast<u32>(himl), image, view.rgba, view.image_cx, view.image_cy);
        for (auto& mi : view.items)
            if (mi.image >= 0) (void)m_image_list_services.display_rgba(static_cast<u32>(himl), mi.image, mi.rgba, mi.image_cx, mi.image_cy);
    }
    m_bridge.comboex_present(hwnd, view);
}

void MessageSendManager::comboex_select(Marshaler& m, windowing::HWND hwnd, i32 index, bool notify) {
    (void)m;
    {
        std::lock_guard lock(m_control_state_mutex);
        auto& model = m_comboexes[hwnd];
        if (index < -1 || index >= static_cast<i32>(model.items.size())) return;
        model.cur_sel = index;
        if (index >= 0) model.edit_text = model.items[index].text ? *model.items[index].text : model.items[index].shown_text;
        model.edit_changed = false;
    }
    sync_comboex_edit(hwnd);
    present_comboex(hwnd);
    if (notify) comboex_command(hwnd, CBN_SELCHANGE);
}

void MessageSendManager::sync_comboex_edit(windowing::HWND hwnd) {
    windowing::HWND edit = 0;
    std::u16string text;
    {
        std::lock_guard lock(m_control_state_mutex);
        auto& model = m_comboexes[hwnd];
        edit = model.edit_hwnd;
        text = model.edit_text;
    }
    if (auto* w = edit ? m_hwnd_mgr.find(edit) : nullptr) w->title.assign(text.begin(), text.end());
    if (auto* w = m_hwnd_mgr.find(hwnd)) w->title.assign(text.begin(), text.end());
}

void MessageSendManager::comboex_apply_event(Marshaler& m, windowing::HWND hwnd,
                                             const windowing::CocoaBridge::ComboExEvent& e) {
    using E = windowing::CocoaBridge::ComboExEvent;
    auto* win = m_hwnd_mgr.find(hwnd);
    if (!win) return;
    switch (e.kind) {
    case E::DropDown: {
        comboex_command(hwnd, CBN_DROPDOWN);  // the owner may fill the list now
        comboex_resolve(m, hwnd);
        present_comboex(hwnd);
        m_bridge.comboex_popup(hwnd);
        {
            std::lock_guard lock(m_control_state_mutex);
            m_comboexes[hwnd].dropped = true;
        }
        break;
    }
    case E::Select:
        comboex_select(m, hwnd, e.index, true);
        comboex_command(hwnd, CBN_SELENDOK);
        {
            std::lock_guard lock(m_control_state_mutex);
            m_comboexes[hwnd].dropped = false;
        }
        comboex_command(hwnd, CBN_CLOSEUP);
        break;
    case E::Cancel:
        comboex_command(hwnd, CBN_SELENDCANCEL);
        {
            std::lock_guard lock(m_control_state_mutex);
            m_comboexes[hwnd].dropped = false;
        }
        comboex_command(hwnd, CBN_CLOSEUP);
        break;
    case E::EditChange:
        {
            std::lock_guard lock(m_control_state_mutex);
            auto& model = m_comboexes[hwnd];
            if (!model.edit_changed) {
                model.edit_changed = true;
            }
            model.edit_text = e.text;
        }
        sync_comboex_edit(hwnd);
        comboex_command(hwnd, CBN_EDITUPDATE);
        comboex_command(hwnd, CBN_EDITCHANGE);
        break;
    case E::BeginEdit: {
        const GuestAddr nm = cbex_scratch(m);
        if (!nm) break;
        const bool x64 = m.cpu_is_64bit();
        if (x64) { (void)m.write_u64(nm, hwnd); (void)m.write_u64(nm + 8, win->ctrl_id); (void)m.write_u32(nm + 16, static_cast<u32>(CBEN_BEGINEDIT)); }
        else { (void)m.write_u32(nm, hwnd); (void)m.write_u32(nm + 4, win->ctrl_id); (void)m.write_u32(nm + 8, static_cast<u32>(CBEN_BEGINEDIT)); }
        (void)send_message(control_notify_target(hwnd), windowing::WM::NOTIFY, win->ctrl_id, nm);
        break;
    }
    case E::EndEdit: {
        // NMCBEENDEDIT {NMHDR hdr; BOOL fChanged; int iNewSelection;
        // TCHAR szText[260]; int iWhy;}
        bool changed, unicode;
        i32 sel;
        {
            std::lock_guard lock(m_control_state_mutex);
            auto& model = m_comboexes[hwnd];
            model.edit_text = e.text;
            changed = model.edit_changed;
            unicode = model.unicode;
            sel = -1;
            for (usize i = 0; i < model.items.size(); ++i)
                if (model.items[i].text && *model.items[i].text == e.text) { sel = static_cast<i32>(i); break; }
        }
        sync_comboex_edit(hwnd);
        const GuestAddr nm = cbex_scratch(m);
        if (!nm) break;
        const bool x64 = m.cpu_is_64bit();
        const u32 hdr = x64 ? 24u : 12u;
        for (u32 i = 0; i < 0x240; i += 4) (void)m.write_u32(nm + i, 0);
        const i32 code = unicode ? CBEN_ENDEDITW : CBEN_ENDEDITA;
        if (x64) { (void)m.write_u64(nm, hwnd); (void)m.write_u64(nm + 8, win->ctrl_id); (void)m.write_u32(nm + 16, static_cast<u32>(code)); }
        else { (void)m.write_u32(nm, hwnd); (void)m.write_u32(nm + 4, win->ctrl_id); (void)m.write_u32(nm + 8, static_cast<u32>(code)); }
        (void)m.write_u32(nm + hdr, changed ? 1u : 0u);
        (void)m.write_u32(nm + hdr + 4, static_cast<u32>(sel));
        const u32 why_at = unicode ? hdr + 8 + 520 : hdr + 8 + 260;
        (void)write_text(m, nm + hdr + 8, e.text, 260, unicode);
        (void)m.write_u32(nm + ((why_at + 3) & ~3u), e.why);
        (void)send_message(control_notify_target(hwnd), windowing::WM::NOTIFY, win->ctrl_id, nm);
        {
            std::lock_guard lock(m_control_state_mutex);
            m_comboexes[hwnd].edit_changed = false;
        }
        break;
    }
    }
}

void MessageSendManager::flush_comboexes(Marshaler& m, u32 tid) {
    std::vector<windowing::HWND> mine;
    {
        std::lock_guard lock(m_control_state_mutex);
        for (auto& [hwnd, model] : m_comboexes) {
            auto owner = m_hwnd_mgr.owner_thread_id(hwnd);
            if (owner && *owner == tid) mine.push_back(hwnd);
        }
    }
    for (auto hwnd : mine) {
        std::vector<windowing::CocoaBridge::ComboExEvent> events;
        if (!m_bridge.comboex_take_events(hwnd, events)) continue;
        for (const auto& e : events) comboex_apply_event(m, hwnd, e);
    }
}

bool MessageSendManager::comboex_child_info(Marshaler& m, windowing::HWND combo, GuestAddr info) {
    // COMBOBOXINFO {DWORD cbSize; RECT rcItem; RECT rcButton; DWORD
    // stateButton; HWND hwndCombo; HWND hwndItem; HWND hwndList;}: the
    // child combo of a ComboBoxEx reports its edit (NULL for
    // CBS_DROPDOWNLIST) and a drop-down list window (Learn GetComboBoxInfo).
    windowing::HWND owner = 0, edit = 0;
    {
        std::lock_guard lock(m_control_state_mutex);
        auto it = m_comboex_combo_owner.find(combo);
        if (it == m_comboex_combo_owner.end()) return false;
        owner = it->second;
        auto& model = m_comboexes[owner];
        edit = model.edit_hwnd;
        if (model.list_hwnd == 0) {
            windowing::WindowData list;
            list.class_name = L"ComboLBox";
            list.parent = combo;
            list.style = 0x44A00000u;  // WS_CHILD|WS_CLIPSIBLINGS|WS_BORDER|WS_VSCROLL, hidden
            if (auto* w = m_hwnd_mgr.find(owner)) list.owner_thread_id = w->owner_thread_id;
            model.list_hwnd = m_hwnd_mgr.create(list);
        }
    }
    auto* win = m_hwnd_mgr.find(combo);
    if (!win) return false;
    const bool x64 = m.cpu_is_64bit();
    const i32 w = win->client_rect.right - win->client_rect.left;
    const i32 h = win->client_rect.bottom - win->client_rect.top;
    const i32 button = 17;  // SM_CXVSCROLL
    auto rect = [&](GuestAddr p, i32 l, i32 t, i32 r, i32 b) {
        (void)m.write_u32(p, static_cast<u32>(l)); (void)m.write_u32(p + 4, static_cast<u32>(t));
        (void)m.write_u32(p + 8, static_cast<u32>(r)); (void)m.write_u32(p + 12, static_cast<u32>(b));
    };
    rect(info + 4, 3, 3, std::max(3, w - button - 3), std::max(3, h - 3));
    rect(info + 20, std::max(0, w - button - 2), 2, std::max(0, w - 2), std::max(2, h - 2));
    (void)m.write_u32(info + 36, 0);
    const GuestAddr hw = x64 ? info + 40 : info + 40;
    const u32 ps = x64 ? 8u : 4u;
    windowing::HWND list = 0;
    {
        std::lock_guard lock(m_control_state_mutex);
        list = m_comboexes[owner].list_hwnd;
    }
    (void)m.write_ptr(hw, combo);
    (void)m.write_ptr(hw + ps, edit);
    (void)m.write_ptr(hw + 2 * ps, list);
    return true;
}

void MessageSendManager::comboex_created(windowing::HWND hwnd) {
    // The CBS_DROPDOWN ComboBoxEx's "ComboBox" child and its "Edit" child
    // (comboex_probe: combo parent is the control, edit parent the combo).
    auto* win = m_hwnd_mgr.find(hwnd);
    if (!win) return;
    {
        std::lock_guard lock(m_control_state_mutex);
        if (m_comboexes.contains(hwnd)) return;
        auto& model = m_comboexes[hwnd];
        model.dropdown_list = (win->style & CBS_TYPEMASK) == CBS_DROPDOWNLIST;
        model.unicode = win->unicode;
    }
    windowing::WindowData combo;
    combo.class_name = L"ComboBox";
    combo.parent = hwnd;
    combo.style = 0x50000000u | (win->style & 0xFFFFu);
    combo.rect = {0, 0, win->rect.right - win->rect.left, kClosedHeight};
    combo.client_rect = combo.rect;
    combo.owner_thread_id = win->owner_thread_id;
    const windowing::HWND combo_hwnd = m_hwnd_mgr.create(combo);
    windowing::HWND edit_hwnd = 0;
    if ((win->style & CBS_TYPEMASK) != CBS_DROPDOWNLIST && combo_hwnd) {
        windowing::WindowData edit;
        edit.class_name = L"Edit";
        edit.parent = combo_hwnd;
        edit.style = 0x50000080u;  // WS_CHILD|WS_VISIBLE|ES_AUTOHSCROLL
        edit.rect = {0, 0, win->rect.right - win->rect.left, kClosedHeight};
        edit.client_rect = edit.rect;
        edit.owner_thread_id = win->owner_thread_id;
        edit_hwnd = m_hwnd_mgr.create(edit);
    }
    {
        std::lock_guard lock(m_control_state_mutex);
        auto& model = m_comboexes[hwnd];
        model.combo_hwnd = combo_hwnd;
        model.edit_hwnd = edit_hwnd;
        if (edit_hwnd) m_comboex_edit_owner[edit_hwnd] = hwnd;
        if (combo_hwnd) m_comboex_combo_owner[combo_hwnd] = hwnd;
    }
    // The window keeps the closed height; the drop-down height is the list's.
    win->rect.bottom = win->rect.top + kClosedHeight;
    win->client_rect = {0, 0, win->rect.right - win->rect.left, kClosedHeight};
    m_bridge.set_control_frame(hwnd, win->rect);
}

bool MessageSendManager::dispatch_comboex_control(Marshaler& m, windowing::HWND hwnd, u32 msg, u64 wParam,
                                                  u64 lParam, bool ansi) {
    constexpr u32 WM_KEYDOWN_ = 0x100, WM_KEYUP_ = 0x101, WM_CHAR_ = 0x102;
    constexpr u64 VK_RETURN_ = 0x0D, VK_ESCAPE_ = 0x1B;
    {
        // The ComboBoxEx's edit: Enter and Esc end the edit with
        // CBEN_ENDEDIT (CBENF_RETURN / CBENF_ESCAPE); their WM_CHARs are
        // consumed (Learn CBEN_ENDEDIT).
        windowing::HWND owner = 0;
        {
            std::lock_guard lock(m_control_state_mutex);
            if (auto it = m_comboex_edit_owner.find(hwnd); it != m_comboex_edit_owner.end()) owner = it->second;
        }
        if (owner) {
            if (msg == WM_KEYDOWN_ && (wParam == VK_RETURN_ || wParam == VK_ESCAPE_)) {
                windowing::CocoaBridge::ComboExEvent e;
                e.kind = windowing::CocoaBridge::ComboExEvent::EndEdit;
                e.why = wParam == VK_RETURN_ ? 2u : 3u;
                if (auto* w = m_hwnd_mgr.find(owner)) e.text.assign(w->title.begin(), w->title.end());
                comboex_apply_event(m, owner, e);
                m.set_return(0u);
                return true;
            }
            if (msg == WM_CHAR_ && (wParam == '\r' || wParam == 0x1B)) { m.set_return(0u); return true; }
            return false;
        }
    }
    if (!is_comboex(hwnd)) return false;
    if (msg == WM_KEYDOWN_ || msg == WM_KEYUP_ || msg == WM_CHAR_) {
        // Keyboard input belongs to the edit (where the focus is on Windows):
        // through its window procedure, so a subclass sees it.
        windowing::HWND edit = 0;
        {
            std::lock_guard lock(m_control_state_mutex);
            edit = m_comboexes[hwnd].edit_hwnd;
        }
        if (edit) {
            const u64 r = wndproc_for(edit) != 0 ? send_message(edit, msg, wParam, lParam) : 0;
            if (wndproc_for(edit) == 0) (void)dispatch_comboex_control(m, edit, msg, wParam, lParam, ansi);
            m.set_return(r);
            return true;
        }
    }
    comboex_created(hwnd);
    auto* win = window_data(hwnd);
    const bool x64 = m.cpu_is_64bit();
    const ItemLayout L(x64);
    u64 result = 0;
    bool present = false;
    std::unique_lock lock(m_control_state_mutex);
    auto& model = m_comboexes[hwnd];
    refresh_edit_text(m_hwnd_mgr, hwnd, model);
    const i32 count = static_cast<i32>(model.items.size());
    auto read_item = [&](GuestAddr p, bool wide, ComboExItem& item) {
        const u32 mask = m.read_u32(p + L.mask).value_or(0);
        if (mask & CBEIF_TEXT) {
            const GuestAddr t = static_cast<GuestAddr>(m.read_ptr(p + L.text).value_or(0));
            const bool cb = x64 ? t == static_cast<GuestAddr>(~0ull) : t == 0xFFFFFFFFull;
            if (cb) item.text = std::nullopt;
            else item.text = read_text(m, t, wide);
        }
        if (mask & CBEIF_IMAGE) item.image = static_cast<i32>(m.read_u32(p + L.image).value_or(0));
        if (mask & CBEIF_SELECTEDIMAGE) item.selected_image = static_cast<i32>(m.read_u32(p + L.selimage).value_or(0));
        if (mask & CBEIF_OVERLAY) item.overlay = static_cast<i32>(m.read_u32(p + L.overlay).value_or(0));
        if (mask & CBEIF_INDENT) item.indent = static_cast<i32>(m.read_u32(p + L.indent).value_or(0));
        if (mask & CBEIF_LPARAM) item.lparam = m.read_ptr(p + L.lparam).value_or(0);
        item.resolved = false;
        return mask;
    };
    switch (msg) {
    case CBEM_INSERTITEMA: case CBEM_INSERTITEMW: {
        if (lParam == 0) { result = ~0ull; break; }
        i64 at = static_cast<i64>(m.read_ptr(lParam + L.item).value_or(0));
        if (!x64) at = static_cast<i32>(at);
        if (at == -1) at = count;
        if (at < 0 || at > count) { result = ~0ull; break; }  // comboex_probe insert_9
        ComboExItem item;
        (void)read_item(lParam, msg == CBEM_INSERTITEMW, item);
        model.items.insert(model.items.begin() + at, std::move(item));
        if (model.cur_sel >= at) ++model.cur_sel;
        result = static_cast<u64>(at);
        lock.unlock();
        (void)comboex_notify_item(m, hwnd, CBEN_INSERTITEM, static_cast<i32>(at));
        comboex_resolve(m, hwnd);
        present_comboex(hwnd);
        m.set_return(result);
        return true;
    }
    case CBEM_SETITEMA: case CBEM_SETITEMW: {
        if (lParam == 0) break;
        i64 at = static_cast<i64>(m.read_ptr(lParam + L.item).value_or(0));
        if (!x64) at = static_cast<i32>(at);
        if (at == -1) {
            // The edit item (comboex_probe setitem_m1: selection unchanged).
            ComboExItem edit;
            edit.text = model.edit_text;
            edit.image = edit.selected_image = model.edit_image;
            const u32 mask = read_item(lParam, msg == CBEM_SETITEMW, edit);
            if (mask & CBEIF_TEXT) model.edit_text = edit.text.value_or(u"");
            if (mask & (CBEIF_IMAGE | CBEIF_SELECTEDIMAGE)) model.edit_image = (mask & CBEIF_SELECTEDIMAGE) ? edit.selected_image : edit.image;
            model.cur_sel = -1;
            model.edit_changed = false;
            result = 1;
            lock.unlock();
            sync_comboex_edit(hwnd);
            present_comboex(hwnd);
            m.set_return(result);
            return true;
        }
        if (at < 0 || at >= count) break;
        (void)read_item(lParam, msg == CBEM_SETITEMW, model.items[at]);
        present = true;
        result = 1;
        break;
    }
    case CBEM_GETITEMA: case CBEM_GETITEMW: {
        if (lParam == 0) break;
        i64 at = static_cast<i64>(m.read_ptr(lParam + L.item).value_or(0));
        if (!x64) at = static_cast<i32>(at);
        const u32 mask = m.read_u32(lParam + L.mask).value_or(0);
        ComboExItem item;
        if (at == -1) {
            item.text = model.edit_text;
            item.image = item.selected_image = model.edit_image;
            if (model.cur_sel >= 0 && model.cur_sel < count) {
                const auto& s = model.items[model.cur_sel];
                item.image = s.image; item.selected_image = s.selected_image; item.overlay = s.overlay; item.lparam = s.lparam;
            }
            item.indent = 0;
        } else if (at >= 0 && at < count) {
            item = model.items[at];
        } else break;  // comboex_probe getitem_oob: 0
        const bool wide = msg == CBEM_GETITEMW;
        if (mask & CBEIF_TEXT) (void)write_text(m, static_cast<GuestAddr>(m.read_ptr(lParam + L.text).value_or(0)),
                                                item.text.value_or(u""), static_cast<i32>(m.read_u32(lParam + L.cch).value_or(0)), wide);
        if (mask & CBEIF_IMAGE) (void)m.write_u32(lParam + L.image, static_cast<u32>(item.image));
        if (mask & CBEIF_SELECTEDIMAGE) (void)m.write_u32(lParam + L.selimage, static_cast<u32>(item.selected_image));
        if (mask & CBEIF_OVERLAY) (void)m.write_u32(lParam + L.overlay, static_cast<u32>(item.overlay));
        if (mask & CBEIF_INDENT) (void)m.write_u32(lParam + L.indent, static_cast<u32>(item.indent));
        if (mask & CBEIF_LPARAM) (void)m.write_ptr(lParam + L.lparam, item.lparam);
        result = 1;
        break;
    }
    case CBX_DELETESTRING: {  // CBEM_DELETEITEM
        const i32 i = static_cast<i32>(wParam);
        if (i < 0 || i >= count) { result = ~0ull; break; }  // comboex_probe delete_oob: CBX_ERR
        lock.unlock();
        (void)comboex_notify_item(m, hwnd, CBEN_DELETEITEM, i);
        lock.lock();
        auto& md = m_comboexes[hwnd];
        if (i < static_cast<i32>(md.items.size())) md.items.erase(md.items.begin() + i);
        if (md.cur_sel > i) --md.cur_sel;
        else if (md.cur_sel == i) md.cur_sel = -1;
        result = md.items.size();
        present = true;
        break;
    }
    case CBX_RESETCONTENT: {
        for (i32 i = count - 1; i >= 0; --i) {
            lock.unlock();
            (void)comboex_notify_item(m, hwnd, CBEN_DELETEITEM, i);
            lock.lock();
        }
        auto& md = m_comboexes[hwnd];
        md.items.clear();
        md.cur_sel = -1;
        present = true;
        result = 1;
        break;
    }
    case CBEM_SETIMAGELIST: result = model.image_list; model.image_list = lParam; present = true; break;
    case CBEM_GETIMAGELIST: result = model.image_list; break;
    case CBEM_GETCOMBOCONTROL: result = model.combo_hwnd; break;
    case CBEM_GETEDITCONTROL: result = model.edit_hwnd; break;
    case CBEM_SETEXSTYLE: result = model.ex_style; model.ex_style = static_cast<u32>(lParam); break;
    case CBEM_SETEXTENDEDSTYLE:
        result = model.ex_style;
        model.ex_style = wParam ? ((model.ex_style & ~static_cast<u32>(wParam)) | (static_cast<u32>(lParam) & static_cast<u32>(wParam)))
                                : static_cast<u32>(lParam);
        if (model.ex_style & ~0x3Cu) unimplemented("ComboBoxEx: CBES_EX_NOEDITIMAGE*/CASESENSITIVE/NOSIZELIMIT/TEXTENDELLIPSIS");
        break;
    case CBEM_GETEXSTYLE: result = model.ex_style; break;
    case CBEM_HASEDITCHANGED: result = model.edit_changed; break;
    case CBX_GETCOUNT: result = static_cast<u64>(count); break;
    case CBX_GETCURSEL: result = static_cast<u64>(static_cast<i64>(model.cur_sel)); break;
    case CBX_SETCURSEL: {
        const i32 i = static_cast<i32>(wParam);
        lock.unlock();
        comboex_resolve(m, hwnd);
        if (i >= -1 && i < count) comboex_select(m, hwnd, i, false);
        m.set_return(i >= 0 && i < count ? static_cast<u64>(i) : ~0ull);
        return true;
    }
    case CBX_GETLBTEXT: case CBX_GETLBTEXTLEN: {
        const i32 i = static_cast<i32>(wParam);
        if (i < 0 || i >= count) { result = ~0ull; break; }
        const auto t = model.items[i].text.value_or(u"");
        if (msg == CBX_GETLBTEXT) (void)write_text(m, static_cast<GuestAddr>(lParam), t, 0x7FFFFFFF, !ansi);
        result = ansi ? ansi_text::text_to_acp(std::wstring(t.begin(), t.end())).size() : t.size();
        break;
    }
    case CBX_GETITEMDATA: result = static_cast<i32>(wParam) >= 0 && static_cast<i32>(wParam) < count ? model.items[wParam].lparam : ~0ull; break;
    case CBX_SETITEMDATA:
        if (static_cast<i32>(wParam) >= 0 && static_cast<i32>(wParam) < count) { model.items[wParam].lparam = lParam; result = 1; }
        else result = ~0ull;
        break;
    case CBX_FINDSTRING: case CBX_FINDSTRINGEXACT: {
        const std::u16string want = read_text(m, static_cast<GuestAddr>(lParam), !ansi);
        auto lower = [](std::u16string s) { for (auto& c : s) c = static_cast<char16_t>(std::towlower(static_cast<wchar_t>(c))); return s; };
        const auto wl = lower(want);
        result = ~0ull;
        for (i32 k = 0; k < count; ++k) {
            const i32 i = (static_cast<i32>(wParam) + 1 + k) % std::max(1, count);
            const auto t = lower(model.items[i].text.value_or(u""));
            if (msg == CBX_FINDSTRINGEXACT ? t == wl : t.rfind(wl, 0) == 0) { result = static_cast<u64>(i); break; }
        }
        break;
    }
    case CBX_SHOWDROPDOWN:
        lock.unlock();
        if (wParam) {
            windowing::CocoaBridge::ComboExEvent e;
            e.kind = windowing::CocoaBridge::ComboExEvent::DropDown;
            comboex_apply_event(m, hwnd, e);
        }
        m.set_return(1u);
        return true;
    case CBX_GETDROPPEDSTATE: result = model.dropped; break;
    case CBX_SETITEMHEIGHT: model.item_height = static_cast<i32>(lParam); result = 0; break;
    case CBX_GETITEMHEIGHT: result = static_cast<u64>(static_cast<i32>(wParam) == -1 ? kClosedHeight - 6 : model.item_height); break;
    case CBX_LIMITTEXT: model.limit = static_cast<u32>(wParam); result = 1; break;
    case CBX_GETEDITSEL: case CBX_SETEDITSEL:
        unimplemented("ComboBoxEx: CBX_GETEDITSEL/CBX_SETEDITSEL (the edit selection is AppKit's)");
        result = msg == CBX_SETEDITSEL ? 1 : 0;
        break;
    case CBX_GETDROPPEDWIDTH: case CBX_SETDROPPEDWIDTH: case CBX_GETDROPPEDCONTROLRECT:
        unimplemented("ComboBoxEx: drop-down list geometry (the list is an AppKit menu)");
        break;
    case 0x2005: result = model.unicode; model.unicode = wParam != 0; break;  // CCM_SETUNICODEFORMAT
    case 0x2006: result = model.unicode; break;
    case 0x200B: result = 0; break;  // CCM_SETWINDOWTHEME
    case windowing::WM::SETTEXT: {
        // comboex_probe settext: the edit text; the selection stays.
        model.edit_text = read_text(m, static_cast<GuestAddr>(lParam), !ansi);
        result = 1;
        lock.unlock();
        sync_comboex_edit(hwnd);
        present_comboex(hwnd);
        m.set_return(result);
        return true;
    }
    case windowing::WM::GETTEXT: {
        result = static_cast<u64>(write_text(m, static_cast<GuestAddr>(lParam), model.edit_text,
                                             static_cast<i32>(wParam), !ansi));
        break;
    }
    case windowing::WM::GETTEXTLENGTH:
        result = ansi ? ansi_text::text_to_acp(std::wstring(model.edit_text.begin(), model.edit_text.end())).size()
                      : model.edit_text.size();
        break;
    case windowing::WM::SIZE:
        if (win) {
            win->rect.bottom = win->rect.top + kClosedHeight;
            win->client_rect = {0, 0, win->rect.right - win->rect.left, kClosedHeight};
        }
        return false;
    case 0x0317u: case 0x0318u:  // WM_PRINT / WM_PRINTCLIENT
        if (wParam == 0) break;
        lock.unlock();
        print_native_control(hwnd, static_cast<u32>(wParam));
        m.set_return(0u);
        return true;
    case 0x0082u:  // WM_NCDESTROY
        if (model.edit_hwnd) m_comboex_edit_owner.erase(model.edit_hwnd);
        if (model.combo_hwnd) m_comboex_combo_owner.erase(model.combo_hwnd);
        m_comboexes.erase(hwnd);
        return false;
    default:
        if ((msg >= 0x401 && msg <= 0x40F) || (msg >= 0x140 && msg <= 0x165)) {
            char what[64];
            std::snprintf(what, sizeof what, "ComboBoxEx32 message 0x%x", msg);
            unimplemented(what);
            break;
        }
        return false;
    }
    lock.unlock();
    if (present) {
        comboex_resolve(m, hwnd);
        present_comboex(hwnd);
    }
    m.set_return(result);
    return true;
}

} // namespace vitreo::winapi::user32
