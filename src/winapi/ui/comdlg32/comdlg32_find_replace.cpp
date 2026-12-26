// SPDX-License-Identifier: LGPL-2.1-only

/// @file comdlg32_find_replace.cpp
/// @brief FindTextW/A and ReplaceTextW/A: the modeless Find / Replace dialog.
///
/// Contract: Learn FindTextW, ReplaceTextW, FINDREPLACEW, LPFRHOOKPROC,
/// FINDMSGSTRING, HELPMSGSTRING; constants from commdlg.h / dlgs.h (SDK
/// 10.0.26100). Everything Learn leaves open was measured on Windows 11 by
/// tools/oracle_probe/wine_staples_batch2_probe.c ("-- comdlg32": argument
/// validation) and tools/oracle_probe/comdlg_dialogs_probe.c ("-- find
/// layout / state / actions"; tests/oracle_data/comdlg_dialogs_probe{32,64}
/// .expected):
///   - The dialog is a guest "#32770" popup owned by hwndOwner, built from an
///     in-code template with the measured control set, ids, styles and DLU
///     geometry ("Find" 236x74 at 30,73; "Replace" 230x94 at 36,44, both
///     "MS Shell Dlg" 8). FR_ENABLETEMPLATE (checked first, even with
///     FR_ENABLETEMPLATEHANDLE) loads hInstance's RT_DIALOG resource
///     lpTemplateName (failure CDERR_FINDRESFAILURE); FR_ENABLETEMPLATEHANDLE
///     takes hInstance as the template itself (NULL: CDERR_NOHINSTANCE). A
///     template user32 cannot create returns NULL with no extended error.
///   - Initialisation: edt1 (edt2) gets lpstrFindWhat (lpstrReplaceWith) and
///     EM_LIMITTEXT(wFindWhatLen - 1) -- the length is used as characters by
///     both W and A; chx1/chx2/chx3 = FR_WHOLEWORD / FR_MATCHCASE /
///     FR_WRAPAROUND, rad2 (else rad1) = FR_DOWN. FR_NO* disables the
///     control (both radios for FR_NOUPDOWN, the group stays enabled);
///     FR_HIDE* hides and disables it (FR_HIDEUPDOWN also hides the group).
///     The wrap-around box is hidden and disabled unless FR_SHOWWRAPAROUND
///     (FR_NOWRAPAROUND then disables it); Help likewise unless FR_SHOWHELP.
///     Find Next / Replace / Replace All are enabled only while edt1 has text.
///   - The hook gets WM_INITDIALOG after the library with lParam = the
///     caller's FINDREPLACE, and every other message first; a non-zero
///     answer ends processing. The dialog is shown (SW_SHOWNORMAL) unless the
///     hook answered WM_INITDIALOG with FALSE.
///   - IDOK / psh1 / psh2 copy edt1 (and, for Replace / Replace All, edt2)
///     into the caller's buffers (at most length - 1 units, terminated), set
///     Flags = (Flags & ~(FINDNEXT|REPLACE|REPLACEALL|DOWN|WHOLEWORD|
///     MATCHCASE|WRAPAROUND of present controls)) | the control states |
///     FR_FINDNEXT / FR_REPLACE / FR_REPLACEALL -- the Replace dialog always
///     reports FR_DOWN, bits of controls a custom template lacks are kept --
///     and send FINDMSGSTRING (wParam 0, lParam = the caller's structure) to
///     hwndOwner. IDCANCEL, IDABORT and WM_CLOSE send it with FR_DIALOGTERM
///     and then destroy the dialog; DestroyWindow by the application sends
///     nothing. pshHelp sends HELPMSGSTRING (wParam = the dialog, lParam =
///     the structure) to hwndOwner. A successful call leaves last error 0.
///   - FindTextA / ReplaceTextA make the same Unicode dialog and convert the
///     text through the process ANSI code page.

#include "winapi/ui/comdlg32/comdlg32.hpp"
#include "winapi/ui/comdlg32/comdlg32_guest_ui.hpp"

#include "ipc/hwnd_registry.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"

#include <map>
#include <memory>
#include <mutex>
#include <string>

namespace vitreo::winapi::inline comdlg32 {

namespace {

using namespace guest_ui;

constexpr u32 FR_DOWN = 0x1, FR_WHOLEWORD = 0x2, FR_MATCHCASE = 0x4, FR_FINDNEXT = 0x8, FR_REPLACE = 0x10,
              FR_REPLACEALL = 0x20, FR_DIALOGTERM = 0x40, FR_SHOWHELP = 0x80, FR_ENABLEHOOK = 0x100,
              FR_ENABLETEMPLATE = 0x200, FR_NOUPDOWN = 0x400, FR_NOMATCHCASE = 0x800, FR_NOWHOLEWORD = 0x1000,
              FR_ENABLETEMPLATEHANDLE = 0x2000, FR_HIDEUPDOWN = 0x4000, FR_HIDEMATCHCASE = 0x8000,
              FR_HIDEWHOLEWORD = 0x10000, FR_SHOWWRAPAROUND = 0x40000, FR_NOWRAPAROUND = 0x80000,
              FR_WRAPAROUND = 0x100000;
constexpr u32 FRERR_BUFFERLENGTHZERO = 0x4001;
constexpr u32 ERROR_RESOURCE_DATA_NOT_FOUND = 1812;

/// FINDREPLACE offsets (commdlg.h; FINDREPLACEA has the same layout).
struct FrLayout {
    u32 size, owner, instance, flags, find, with, find_len, with_len, cust, hook, templ;
};
constexpr FrLayout kFr32{40, 4, 8, 12, 16, 20, 24, 26, 28, 32, 36};
constexpr FrLayout kFr64{80, 8, 16, 24, 32, 40, 48, 50, 56, 64, 72};

struct FindDialog {
    bool replace{false};
    bool wide{true};
    GuestAddr fr{0};
    GuestAddr hook{0};
    u64 hwnd{0};
    u32 find_msg{0}, help_msg{0};
};

std::mutex g_mutex;
std::map<u64, std::shared_ptr<FindDialog>> g_pending;  ///< by cookie, until WM_INITDIALOG
std::map<u64, std::shared_ptr<FindDialog>> g_dialogs;  ///< by HWND
u64 g_next_cookie = 0x46524431;

const FrLayout& layout(Marshaler& m) { return m.cpu_is_64bit() ? kFr64 : kFr32; }

constexpr u32 kChild = 0x40000000, kVisible = 0x10000000, kDisabled = 0x08000000, kGroup = 0x00020000,
              kTabStop = 0x00010000;
constexpr u32 kEsAutoHScroll = 0x80, kWsExClientEdge = 0x200, kWsExControlParent = 0x10000;
constexpr u32 kDialogStyle = 0x84C800C4;  // POPUP|CLIPSIBLINGS|CAPTION|SYSMENU|MODALFRAME|SETFONT|3DLOOK

/// The measured Find template (comdlg_dialogs_probe "dlg find").
std::vector<u8> find_template() {
    const u32 vis = kChild | kVisible;
    const std::vector<TemplateItem> items = {
        {kStatic, vis | kGroup, 0, 4, 8, 42, 8, 0xFFFF, u"Fi&nd what:"},
        {kEdit, vis | kGroup | kTabStop | kEsAutoHScroll, kWsExClientEdge, 47, 7, 128, 12, edt1, u""},
        {kButton, vis | kGroup | kTabStop | 3, 0, 4, 26, 100, 12, chx1, u"Match &whole word only"},
        {kButton, vis | kTabStop | 3, 0, 4, 42, 64, 12, chx2, u"Match &case"},
        {kButton, kChild | kDisabled | kTabStop | 3, 0, 4, 58, 64, 12, chx3, u"W&rap around"},
        {kButton, vis | kGroup | 7, 0, 107, 26, 68, 28, grp1, u"Direction"},
        {kButton, vis | kGroup | 9, 0, 111, 38, 25, 12, rad1, u"&Up"},
        {kButton, vis | kTabStop | 9, 0, 138, 38, 35, 12, rad2, u"&Down"},
        {kButton, vis | kGroup | kTabStop | 1, 0, 182, 5, 50, 14, IDOK, u"&Find Next"},
        {kButton, vis | kTabStop, 0, 182, 23, 50, 14, IDCANCEL, u"Cancel"},
        {kButton, kChild | kDisabled | kTabStop, 0, 182, 45, 50, 14, pshHelp, u"&Help"},
        {kStatic, kChild | kGroup, 0, 4, 56, 1, 1, stc1, u""},
    };
    return build_template(kDialogStyle, kWsExControlParent, 30, 73, 236, 74, u"Find", items);
}

/// The measured Replace template (comdlg_dialogs_probe "dlg replace").
std::vector<u8> replace_template() {
    const u32 vis = kChild | kVisible;
    const std::vector<TemplateItem> items = {
        {kStatic, vis | kGroup, 0, 4, 9, 48, 8, 0xFFFF, u"Fi&nd what:"},
        {kEdit, vis | kGroup | kTabStop | kEsAutoHScroll, kWsExClientEdge, 54, 7, 114, 12, edt1, u""},
        {kStatic, vis | kGroup, 0, 4, 26, 48, 8, 0xFFFF, u"Re&place with:"},
        {kEdit, vis | kGroup | kTabStop | kEsAutoHScroll, kWsExClientEdge, 54, 24, 114, 12, edt2, u""},
        {kButton, vis | kGroup | kTabStop | 3, 0, 4, 46, 104, 12, chx1, u"Match &whole word only"},
        {kButton, vis | kTabStop | 3, 0, 4, 62, 59, 12, chx2, u"Match &case"},
        {kButton, kChild | kDisabled | kTabStop | 3, 0, 4, 78, 64, 12, chx3, u"W&rap around"},
        {kButton, vis | kGroup | kTabStop | 1, 0, 174, 4, 50, 14, IDOK, u"&Find Next"},
        {kButton, vis | kTabStop, 0, 174, 21, 50, 14, psh1, u"&Replace"},
        {kButton, vis | kTabStop, 0, 174, 38, 50, 14, psh2, u"Replace &All"},
        {kButton, vis | kTabStop, 0, 174, 55, 50, 14, IDCANCEL, u"Cancel"},
        {kButton, kChild | kDisabled | kTabStop, 0, 174, 75, 50, 14, pshHelp, u"&Help"},
        {kStatic, kChild | kGroup, 0, 4, 76, 1, 1, stc1, u""},
    };
    return build_template(kDialogStyle, kWsExControlParent, 36, 44, 230, 94, u"Replace", items);
}

std::u16string read_buffer(Marshaler& m, GuestAddr at, u32 cap, bool wide) {
    if (at == 0 || cap == 0) return {};
    if (wide) return read_wide(m, at, cap);
    std::string bytes;
    for (u32 i = 0; i < cap; ++i) {
        const u8 c = m.read_u8(at + i).value_or(0);
        if (c == 0) break;
        bytes.push_back(static_cast<char>(c));
    }
    return from_ansi(bytes);
}

/// At most cap - 1 units (bytes for A), then the terminator.
void write_buffer(Marshaler& m, GuestAddr at, u32 cap, bool wide, const std::u16string& s) {
    if (at == 0 || cap == 0) return;
    if (wide) {
        const usize n = std::min<usize>(s.size(), cap - 1);
        for (usize i = 0; i < n; ++i) (void)m.write_u16(at + i * 2, s[i]);
        (void)m.write_u16(at + n * 2, 0);
        return;
    }
    std::string bytes = to_ansi(s);
    if (bytes.size() > cap - 1) {
        bytes.resize(cap - 1);
        // Never end on a partial UTF-8 sequence (the only multi-byte ANSI
        // page Vitreo implements).
        while (!bytes.empty() && (static_cast<u8>(bytes.back()) & 0xC0) == 0x80) bytes.pop_back();
        if (!bytes.empty() && static_cast<u8>(bytes.back()) >= 0xC0) bytes.pop_back();
    }
    for (usize i = 0; i < bytes.size(); ++i) (void)m.write_u8(at + i, static_cast<u8>(bytes[i]));
    (void)m.write_u8(at + bytes.size(), 0);
}

void update_buttons(Marshaler& m, FindDialog& d) {
    const u64 edit = item(m, d.hwnd, edt1);
    const bool has_text = edit != 0 && (call(m, "user32.dll", "GetWindowTextLengthW", {edit}) & 0xFFFFFFFFu) != 0;
    enable(m, d.hwnd, IDOK, has_text);
    if (d.replace) {
        enable(m, d.hwnd, psh1, has_text);
        enable(m, d.hwnd, psh2, has_text);
    }
}

void init_dialog(Marshaler& m, FindDialog& d) {
    const FrLayout& L = layout(m);
    const u32 flags = m.read_u32(d.fr + L.flags).value_or(0);
    const GuestAddr find = static_cast<GuestAddr>(m.read_ptr(d.fr + L.find).value_or(0));
    const u32 find_len = m.read_u16(d.fr + L.find_len).value_or(0);
    if (const u64 e = item(m, d.hwnd, edt1)) {
        (void)send(m, e, EM_LIMITTEXT, find_len == 0 ? 0 : find_len - 1, 0);
        set_window_text(m, e, read_buffer(m, find, find_len, d.wide));
    }
    if (d.replace) {
        const GuestAddr with = static_cast<GuestAddr>(m.read_ptr(d.fr + L.with).value_or(0));
        const u32 with_len = m.read_u16(d.fr + L.with_len).value_or(0);
        if (const u64 e = item(m, d.hwnd, edt2)) {
            (void)send(m, e, EM_LIMITTEXT, with_len == 0 ? 0 : with_len - 1, 0);
            set_window_text(m, e, read_buffer(m, with, with_len, d.wide));
        }
    }
    set_check(m, d.hwnd, chx1, (flags & FR_WHOLEWORD) != 0);
    set_check(m, d.hwnd, chx2, (flags & FR_MATCHCASE) != 0);
    set_check(m, d.hwnd, chx3, (flags & FR_WRAPAROUND) != 0);
    if (!d.replace) {
        set_check(m, d.hwnd, rad1, (flags & FR_DOWN) == 0);
        set_check(m, d.hwnd, rad2, (flags & FR_DOWN) != 0);
    }
    if (flags & FR_NOWHOLEWORD) enable(m, d.hwnd, chx1, false);
    if (flags & FR_NOMATCHCASE) enable(m, d.hwnd, chx2, false);
    if (flags & FR_HIDEWHOLEWORD) { show(m, d.hwnd, chx1, false); enable(m, d.hwnd, chx1, false); }
    if (flags & FR_HIDEMATCHCASE) { show(m, d.hwnd, chx2, false); enable(m, d.hwnd, chx2, false); }
    if (!d.replace) {
        if (flags & FR_NOUPDOWN) { enable(m, d.hwnd, rad1, false); enable(m, d.hwnd, rad2, false); }
        if (flags & FR_HIDEUPDOWN) {
            show(m, d.hwnd, grp1, false);
            for (u32 id : {rad1, rad2}) { show(m, d.hwnd, id, false); enable(m, d.hwnd, id, false); }
        }
    }
    if (flags & FR_SHOWWRAPAROUND) {
        show(m, d.hwnd, chx3, true);
        enable(m, d.hwnd, chx3, (flags & FR_NOWRAPAROUND) == 0);
    }
    if (flags & FR_SHOWHELP) {
        show(m, d.hwnd, pshHelp, true);
        enable(m, d.hwnd, pshHelp, true);
    }
    update_buttons(m, d);
}

/// FINDMSGSTRING to the owner with the dialog's state and @p event.
void report(Marshaler& m, FindDialog& d, u32 event) {
    const FrLayout& L = layout(m);
    u32 flags = m.read_u32(d.fr + L.flags).value_or(0) & ~(FR_FINDNEXT | FR_REPLACE | FR_REPLACEALL);
    const auto take = [&](u32 id, u32 bit) {
        if (item(m, d.hwnd, id) == 0) return;
        flags = checked(m, d.hwnd, id) ? (flags | bit) : (flags & ~bit);
    };
    take(chx1, FR_WHOLEWORD);
    take(chx2, FR_MATCHCASE);
    take(chx3, FR_WRAPAROUND);
    if (d.replace) {
        flags |= FR_DOWN;
    } else if (item(m, d.hwnd, rad2) != 0) {
        flags = checked(m, d.hwnd, rad2) ? (flags | FR_DOWN) : (flags & ~FR_DOWN);
    }
    if (event != FR_DIALOGTERM) {
        const GuestAddr find = static_cast<GuestAddr>(m.read_ptr(d.fr + L.find).value_or(0));
        const u32 find_len = m.read_u16(d.fr + L.find_len).value_or(0);
        write_buffer(m, find, find_len, d.wide, window_text(m, item(m, d.hwnd, edt1)));
        if (d.replace && event != FR_FINDNEXT) {
            const GuestAddr with = static_cast<GuestAddr>(m.read_ptr(d.fr + L.with).value_or(0));
            const u32 with_len = m.read_u16(d.fr + L.with_len).value_or(0);
            write_buffer(m, with, with_len, d.wide, window_text(m, item(m, d.hwnd, edt2)));
        }
    }
    (void)m.write_u32(d.fr + L.flags, flags | event);
    const u64 owner = m.read_ptr(d.fr + L.owner).value_or(0);
    (void)send(m, owner, d.find_msg, 0, d.fr);
}

void terminate(Marshaler& m, FindDialog& d) {
    const u64 hwnd = d.hwnd;
    report(m, d, FR_DIALOGTERM);
    (void)call(m, "user32.dll", "DestroyWindow", {hwnd});
}

std::shared_ptr<FindDialog> find_dialog(u64 hwnd) {
    std::lock_guard lock(g_mutex);
    auto it = g_dialogs.find(hwnd);
    return it == g_dialogs.end() ? nullptr : it->second;
}

/// INT_PTR CALLBACK (HWND, UINT, WPARAM, LPARAM): the dialog procedure
/// (internal export VitreoFindReplaceDlgProc).
void comdlg32_FindReplaceDlgProc(Marshaler& m) {
    const u64 hwnd = m.arg(0) & (m.cpu_is_64bit() ? ~u64{0} : 0xFFFFFFFFu);
    const u32 msg = m.arg32(1);
    const u64 wp = m.arg(2);
    const u64 lp = m.arg(3);
    if (msg == WM_INITDIALOG) {
        std::shared_ptr<FindDialog> d;
        {
            std::lock_guard lock(g_mutex);
            auto it = g_pending.find(lp);
            if (it != g_pending.end()) {
                d = it->second;
                g_pending.erase(it);
                d->hwnd = hwnd;
                g_dialogs[hwnd] = d;
            }
        }
        if (!d) { m.set_return(0u); return; }
        init_dialog(m, *d);
        bool visible = true;
        if (d->hook != 0) visible = (call_ptr(m, d->hook, {hwnd, WM_INITDIALOG, wp, d->fr}) & 0xFFFFFFFFu) != 0;
        if (visible) (void)call(m, "user32.dll", "ShowWindow", {hwnd, SW_SHOWNORMAL});
        m.set_return(visible ? 1u : 0u);
        return;
    }
    const std::shared_ptr<FindDialog> d = find_dialog(hwnd);
    if (!d) { m.set_return(0u); return; }
    if (d->hook != 0) {
        const u64 r = call_ptr(m, d->hook, {hwnd, msg, wp, lp});
        if ((m.cpu_is_64bit() ? r : (r & 0xFFFFFFFFu)) != 0) {
            if (msg == WM_NCDESTROY) {
                std::lock_guard lock(g_mutex);
                g_dialogs.erase(hwnd);
            }
            m.set_return(r);
            return;
        }
    }
    if (msg == WM_COMMAND) {
        const u32 id = static_cast<u32>(wp & 0xFFFF);
        const u32 code = static_cast<u32>((wp >> 16) & 0xFFFF);
        if (id == IDOK) { report(m, *d, FR_FINDNEXT); m.set_return(1u); return; }
        if (d->replace && id == psh1) { report(m, *d, FR_REPLACE); m.set_return(1u); return; }
        if (d->replace && id == psh2) { report(m, *d, FR_REPLACEALL); m.set_return(1u); return; }
        if (id == IDCANCEL || id == IDABORT) { terminate(m, *d); m.set_return(1u); return; }
        if (id == pshHelp) {
            const u64 owner = m.read_ptr(d->fr + layout(m).owner).value_or(0);
            (void)send(m, owner, d->help_msg, hwnd, d->fr);
            m.set_return(1u);
            return;
        }
        if (id == edt1 && code == EN_CHANGE) { update_buttons(m, *d); m.set_return(1u); return; }
        m.set_return(0u);
        return;
    }
    if (msg == WM_CLOSE) { terminate(m, *d); m.set_return(1u); return; }
    if (msg == WM_NCDESTROY) {
        std::lock_guard lock(g_mutex);
        g_dialogs.erase(hwnd);
    }
    m.set_return(0u);
}

bool owner_is_window(Marshaler& m, u64 owner) {
    if (owner == 0) return false;
    if (available()) return (call(m, "user32.dll", "IsWindow", {owner}) & 0xFFFFFFFFu) != 0;
    return ipc::hwnd_registry_lookup(static_cast<u32>(owner)).has_value();
}

// HWND FindText / ReplaceText (LPFINDREPLACE). Measured validation, in
// order: NULL is CDERR_INITIALIZATION; lStructSize other than sizeof
// CDERR_STRUCTSIZE (last error ERROR_INVALID_PARAMETER); a NULL or invalid
// hwndOwner CDERR_DIALOGFAILURE (last error E_FAIL); a NULL lpstrFindWhat or
// a zero wFindWhatLen FRERR_BUFFERLENGTHZERO (ERROR_INSUFFICIENT_BUFFER);
// for ReplaceText a NULL lpstrReplaceWith FRERR_BUFFERLENGTHZERO with last
// error 0 (a zero wReplaceWithLen is accepted); FR_ENABLEHOOK without
// lpfnHook CDERR_NOHOOK (ERROR_INVALID_PARAMETER); FR_ENABLETEMPLATE
// without hInstance CDERR_FINDRESFAILURE (ERROR_RESOURCE_DATA_NOT_FOUND);
// FR_ENABLETEMPLATEHANDLE without hInstance CDERR_NOHINSTANCE.
void find_replace(Marshaler& m, bool replace, bool wide) {
    set_comdlg_extended_error(0);
    const GuestAddr fr = m.arg_ptr(0);
    const FrLayout& L = layout(m);
    const char* api = replace ? (wide ? "ReplaceTextW" : "ReplaceTextA") : (wide ? "FindTextW" : "FindTextA");
    const auto fail = [&](u32 cderr, std::optional<u32> last_error) {
        set_comdlg_extended_error(cderr);
        if (last_error) set_last_error(*last_error);
        m.set_return(0u);
    };
    if (fr == 0) return fail(CDERR_INITIALIZATION, std::nullopt);
    if (m.read_u32(fr).value_or(0) != L.size) return fail(CDERR_STRUCTSIZE, error_codes::ERROR_INVALID_PARAMETER);
    const auto ptr_at = [&](u32 o) { return static_cast<GuestAddr>(m.read_ptr(fr + o).value_or(0)); };
    const u64 owner = m.read_ptr(fr + L.owner).value_or(0);
    const GuestAddr instance = ptr_at(L.instance);
    const u32 flags = m.read_u32(fr + L.flags).value_or(0);
    const GuestAddr find = ptr_at(L.find);
    const GuestAddr with = ptr_at(L.with);
    const u16 find_len = m.read_u16(fr + L.find_len).value_or(0);
    const GuestAddr hook = ptr_at(L.hook);
    const GuestAddr template_name = ptr_at(L.templ);
    if (!owner_is_window(m, owner)) return fail(CDERR_DIALOGFAILURE, 0x80004005u);
    if (find == 0 || find_len == 0) return fail(FRERR_BUFFERLENGTHZERO, error_codes::ERROR_INSUFFICIENT_BUFFER);
    if (replace && with == 0) return fail(FRERR_BUFFERLENGTHZERO, 0u);
    if ((flags & FR_ENABLEHOOK) != 0 && hook == 0) return fail(CDERR_NOHOOK, error_codes::ERROR_INVALID_PARAMETER);
    if ((flags & FR_ENABLETEMPLATE) != 0 && instance == 0) {
        return fail(CDERR_FINDRESFAILURE, ERROR_RESOURCE_DATA_NOT_FOUND);
    }
    if ((flags & FR_ENABLETEMPLATE) == 0 && (flags & FR_ENABLETEMPLATEHANDLE) != 0 && instance == 0) {
        return fail(CDERR_NOHINSTANCE, std::nullopt);
    }
    const GuestAddr proc = internal_proc("VitreoFindReplaceDlgProc");
    if (!available() || proc == 0) {
        unimplemented_once(std::string(api) + ": no guest runtime for the dialog");
        return fail(CDERR_DIALOGFAILURE, std::nullopt);
    }

    // The template: the caller's resource, the caller's memory, or ours.
    GuestAddr templ = 0;
    GuestAddr templ_instance = 0;
    std::unique_ptr<Temp> own;
    if (flags & FR_ENABLETEMPLATE) {
        const u64 res = call(m, "kernel32.dll", wide ? "FindResourceW" : "FindResourceA",
                             {instance, template_name, RT_DIALOG});
        if (res == 0) return fail(CDERR_FINDRESFAILURE, std::nullopt);
        const u64 mem = call(m, "kernel32.dll", "LoadResource", {instance, res});
        if (mem == 0) return fail(CDERR_LOADRESFAILURE, std::nullopt);
        templ = static_cast<GuestAddr>(call(m, "kernel32.dll", "LockResource", {mem}));
        if (templ == 0) return fail(CDERR_LOCKRESFAILURE, std::nullopt);
        templ_instance = instance;
    } else if (flags & FR_ENABLETEMPLATEHANDLE) {
        templ = instance;
    } else {
        const std::vector<u8> t = replace ? replace_template() : find_template();
        own = std::make_unique<Temp>(m, static_cast<u32>(t.size()));
        if (!*own) return fail(CDERR_MEMALLOCFAILURE, std::nullopt);
        (void)m.memory().write_bytes(own->at(), t.data(), t.size());
        templ = own->at();
    }

    auto d = std::make_shared<FindDialog>();
    d->replace = replace;
    d->wide = wide;
    d->fr = fr;
    d->hook = (flags & FR_ENABLEHOOK) != 0 ? hook : 0;
    d->find_msg = register_message(m, u"commdlg_FindReplace");
    d->help_msg = register_message(m, u"commdlg_help");
    u64 cookie;
    {
        std::lock_guard lock(g_mutex);
        cookie = g_next_cookie++;
        g_pending[cookie] = d;
    }
    const u64 hwnd = call(m, "user32.dll", "CreateDialogIndirectParamW", {templ_instance, templ, owner, proc, cookie}) &
                     (m.cpu_is_64bit() ? ~u64{0} : 0xFFFFFFFFu);
    {
        std::lock_guard lock(g_mutex);
        g_pending.erase(cookie);
    }
    if (hwnd == 0) {
        m.set_return(0u);  // measured: no extended error
        return;
    }
    set_last_error(0);
    m.set_return(hwnd);
}

void comdlg32_FindTextW(Marshaler& m) { find_replace(m, false, true); }
void comdlg32_FindTextA(Marshaler& m) { find_replace(m, false, false); }
void comdlg32_ReplaceTextW(Marshaler& m) { find_replace(m, true, true); }
void comdlg32_ReplaceTextA(Marshaler& m) { find_replace(m, true, false); }

constexpr ExportRow<void> kFindReplaceExports[] = {
    row<void, comdlg32_FindTextW>("FindTextW", 0, 4),
    row<void, comdlg32_FindTextA>("FindTextA", 0, 4),
    row<void, comdlg32_ReplaceTextW>("ReplaceTextW", 0, 4),
    row<void, comdlg32_ReplaceTextA>("ReplaceTextA", 0, 4),
    internal_row<void, comdlg32_FindReplaceDlgProc>("VitreoFindReplaceDlgProc", 0, 16),
};

}  // namespace

void add_comdlg32_find_replace(DllExports& exports) { append_rows(exports, kFindReplaceExports); }

}  // namespace vitreo::winapi::comdlg32
