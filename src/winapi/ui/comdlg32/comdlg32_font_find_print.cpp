// SPDX-License-Identifier: LGPL-2.1-only

/// @file comdlg32_font_find_print.cpp
/// @brief ChooseFontW/A (validation and the native stock panel) and
///        PrintDlgW; FindText / ReplaceText are comdlg32_find_replace.cpp.
///
/// Contract: Learn CHOOSEFONTW, FindTextW, ReplaceTextW, FINDREPLACEW,
/// PRINTDLGW, CommDlgExtendedError (CDERR_* / CFERR_* / FRERR_* / PDERR_*
/// values from cderr.h); struct layouts from commdlg.h (CHOOSEFONTW 60 / 104
/// bytes, FINDREPLACEW 40 / 80, PRINTDLGW 66 / 120 -- packed on x86). The
/// validation order and results were measured on Windows 11 by
/// tools/oracle_probe/wine_staples_batch2_probe.c ("-- comdlg32"; .expected).
///
/// Presentation: the stock font dialog is the native NSFontPanel; hooked, templated,
/// Help / Apply, validating (CF_FORCEFONTEXIST, CF_NOSCRIPTSEL) and list-filtered
/// requests are the guest-HWND Font dialog (comdlg32_font_dialog.cpp), since the panel
/// can neither host guest controls nor restrict its family list to GDI's filtered
/// enumeration. Printing: the capsule has no printers (winspool.cpp), so PrintDlg
/// answers as Windows does on a machine with no printer installed.

#include "winapi/ui/comdlg32/comdlg32.hpp"
#include "winapi/ui/comdlg32/comdlg32_guest_ui.hpp"

#include "ipc/hwnd_registry.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"
#include "windowing/cocoa/cocoa_bridge.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string>
#include <vector>

namespace vitreo::winapi::inline comdlg32 {

namespace {

constexpr u32 CDERR_STRUCTSIZE = 0x0001, CDERR_INITIALIZATION = 0x0002, CDERR_NOTEMPLATE = 0x0003,
              CDERR_FINDRESFAILURE = 0x0006, CDERR_LOCKRESFAILURE = 0x0008, CDERR_NOHOOK = 0x000B,
              CDERR_DIALOGFAILURE = 0xFFFF;
constexpr u32 CFERR_MAXLESSTHANMIN = 0x2002;
constexpr u32 PDERR_RETDEFFAILURE = 0x1003, PDERR_NODEFAULTPRN = 0x1008;

std::atomic<FontDialogPresenter*> g_font_presenter{nullptr};
std::atomic<windowing::CocoaBridge*> g_bridge{nullptr};


// ----------------------------------------------------------------- ChooseFont

// BOOL ChooseFontW/A(LPCHOOSEFONT). Measured validation, in order: a NULL
// structure is CDERR_INITIALIZATION; lStructSize other than sizeof
// CDERR_STRUCTSIZE; CF_ENABLEHOOK without lpfnHook CDERR_NOHOOK;
// CF_ENABLETEMPLATE without hInstance CDERR_FINDRESFAILURE;
// CF_ENABLETEMPLATEHANDLE without hInstance CDERR_LOCKRESFAILURE;
// CF_LIMITSIZE with nSizeMax < nSizeMin CFERR_MAXLESSTHANMIN. Cancel is
// FALSE with error 0 and the structure unchanged.
// OK fills lpLogFont (face, height for 96 DPI, weight, italic and, with
// CF_EFFECTS, underline, strikeout), iPointSize (tenths of a point),
// nFontType (SCREEN_FONTTYPE with BOLD / REGULAR and ITALIC), rgbColors
// (CF_EFFECTS) and lpszStyle (CF_USESTYLE); ChooseFontA writes LOGFONTA and
// an ANSI style. Requests the panel cannot honour go to the guest dialog.
void choose_font(Marshaler& m, bool wide) {
    windowing::CocoaBridge* const bridge = g_bridge.load();
    constexpr u32 CF_SHOWHELP = 0x4, CF_ENABLEHOOK = 0x8, CF_ENABLETEMPLATE = 0x10,
                  CF_ENABLETEMPLATEHANDLE = 0x20, CF_INITTOLOGFONTSTRUCT = 0x40, CF_USESTYLE = 0x80,
                  CF_EFFECTS = 0x100, CF_APPLY = 0x200, CF_SCRIPTSONLY = 0x400, CF_LIMITSIZE = 0x2000,
                  CF_FIXEDPITCHONLY = 0x4000, CF_SELECTSCRIPT = 0x400000;
    constexpr u16 BOLD_FONTTYPE = 0x0100, ITALIC_FONTTYPE = 0x0200, REGULAR_FONTTYPE = 0x0400,
                  SCREEN_FONTTYPE = 0x2000;
    set_comdlg_extended_error(0);
    const GuestAddr cf = m.arg_ptr(0);
    const bool x64 = m.cpu_is_64bit();
    if (cf == 0) { set_comdlg_extended_error(CDERR_INITIALIZATION); m.set_return(0u); return; }
    if (m.read_u32(cf).value_or(0) != (x64 ? 104u : 60u)) {
        set_comdlg_extended_error(CDERR_STRUCTSIZE);
        m.set_return(0u);
        return;
    }
    const auto ptr_at = [&](u32 o32, u32 o64) { return m.read_ptr(cf + (x64 ? o64 : o32)).value_or(0); };
    const GuestAddr logfont = ptr_at(12, 24);
    const u32 flags = m.read_u32(cf + (x64 ? 36 : 20)).value_or(0);
    const GuestAddr colors_at = cf + (x64 ? 40 : 24);
    const GuestAddr hook = ptr_at(32, 56);
    const GuestAddr instance = ptr_at(40, 72);
    const GuestAddr style = ptr_at(44, 80);
    const i32 size_min = static_cast<i32>(m.read_u32(cf + (x64 ? 92 : 52)).value_or(0));
    const i32 size_max = static_cast<i32>(m.read_u32(cf + (x64 ? 96 : 56)).value_or(0));
    if ((flags & CF_ENABLEHOOK) != 0 && hook == 0) { set_comdlg_extended_error(CDERR_NOHOOK); m.set_return(0u); return; }
    if ((flags & CF_ENABLETEMPLATE) != 0 && (flags & CF_ENABLETEMPLATEHANDLE) == 0 && instance == 0) {
        set_comdlg_extended_error(CDERR_FINDRESFAILURE);
        m.set_return(0u);
        return;
    }
    if ((flags & CF_ENABLETEMPLATEHANDLE) != 0 && instance == 0) {
        set_comdlg_extended_error(CDERR_LOCKRESFAILURE);
        m.set_return(0u);
        return;
    }
    if ((flags & CF_LIMITSIZE) != 0 && size_max < size_min) {
        set_comdlg_extended_error(CFERR_MAXLESSTHANMIN);
        m.set_return(0u);
        return;
    }
    // Hooked, templated, Help / Apply and list-filtered requests are the
    // guest-HWND Font dialog (presentation rule 4): NSFontPanel cannot host
    // guest controls and cannot restrict its family list.
    constexpr u32 CF_NOVECTORFONTS = 0x800, CF_NOSIMULATIONS = 0x1000, CF_FORCEFONTEXIST = 0x10000,
                  CF_SCALABLEONLY = 0x20000, CF_TTONLY = 0x40000, CF_NOSCRIPTSEL = 0x800000,
                  CF_NOVERTFONTS = 0x1000000;
    if ((flags & (CF_ENABLEHOOK | CF_ENABLETEMPLATE | CF_ENABLETEMPLATEHANDLE | CF_SHOWHELP | CF_APPLY |
                  CF_FIXEDPITCHONLY | CF_SCRIPTSONLY | CF_SELECTSCRIPT | CF_TTONLY | CF_NOVECTORFONTS |
                  CF_SCALABLEONLY | CF_NOVERTFONTS | CF_NOSIMULATIONS | CF_FORCEFONTEXIST | CF_NOSCRIPTSEL)) != 0) {
        m.set_return(run_guest_font_dialog(m, cf, wide));
        return;
    }
    const bool effects = (flags & CF_EFFECTS) != 0;
    FontDialogChoice initial;
    if (logfont != 0 && (flags & CF_INITTOLOGFONTSTRUCT) != 0) {
        const i32 height = static_cast<i32>(m.read_u32(logfont).value_or(0));
        initial.points = height == 0 ? 12.0 : std::abs(height) * 72.0 / 96.0;
        initial.weight = m.read_u32(logfont + 16).value_or(400);
        initial.italic = m.read_u8(logfont + 20).value_or(0) != 0;
        initial.underline = m.read_u8(logfont + 21).value_or(0) != 0;
        initial.strikeout = m.read_u8(logfont + 22).value_or(0) != 0;
        if (wide) {
            std::vector<u16> face;
            for (u32 i = 0; i < 32; ++i) {
                const u16 c = m.read_u16(logfont + 28 + i * 2).value_or(0);
                if (c == 0) break;
                face.push_back(c);
            }
            initial.family = utf16_to_utf8(face.data(), static_cast<int>(face.size()));
        } else {
            std::string a;
            for (u32 i = 0; i < 32; ++i) {
                const u8 c = m.read_u8(logfont + 28 + i).value_or(0);
                if (c == 0) break;
                a.push_back(static_cast<char>(c));
            }
            const std::u16string w = guest_ui::from_ansi(a);
            initial.family = utf16_to_utf8(reinterpret_cast<const u16*>(w.data()), static_cast<int>(w.size()));
        }
    }
    if (effects) initial.colorref = m.read_u32(colors_at).value_or(0) & 0x00FFFFFFu;
    std::optional<FontDialogChoice> chosen;
    if (FontDialogPresenter* presenter = g_font_presenter.load()) {
        chosen = (*presenter)(initial, effects);
    } else if (bridge != nullptr) {
        windowing::CocoaBridge::FontDialogChoice in{initial.family, initial.style, initial.points,
                                                    initial.weight, initial.italic, initial.underline,
                                                    initial.strikeout, initial.colorref};
        const auto r = bridge->show_font_dialog(in, effects);
        if (r.ok) {
            chosen = FontDialogChoice{r.choice.family, r.choice.style, r.choice.points, r.choice.weight,
                                      r.choice.italic, r.choice.underline, r.choice.strikeout,
                                      r.choice.colorref};
        }
    } else {
        set_comdlg_extended_error(CDERR_DIALOGFAILURE);
        m.set_return(0u);
        return;
    }
    if (!chosen) { m.set_return(0u); return; }
    double points = chosen->points;
    if ((flags & CF_LIMITSIZE) != 0) {
        points = std::clamp(points, static_cast<double>(size_min), static_cast<double>(size_max));
    }
    if (logfont != 0) {
        std::array<u8, 92> lf{};  // LOGFONTW; LOGFONTA is its first 60 bytes with an ANSI face
        const i32 height = -static_cast<i32>(std::lround(points * 96.0 / 72.0));
        std::memcpy(lf.data(), &height, 4);
        const u32 weight = chosen->weight;
        std::memcpy(lf.data() + 16, &weight, 4);
        lf[20] = chosen->italic ? 1 : 0;
        lf[21] = effects && chosen->underline ? 1 : 0;
        lf[22] = effects && chosen->strikeout ? 1 : 0;
        const std::vector<u16> face = utf8_to_utf16(chosen->family);
        if (wide) {
            for (usize i = 0; i < face.size() && i < 31; ++i) std::memcpy(lf.data() + 28 + i * 2, &face[i], 2);
            (void)m.memory().write_bytes(logfont, lf.data(), lf.size());
        } else {
            std::string a = guest_ui::to_ansi(std::u16string(face.begin(), face.end()));
            if (a.size() > 31) a.resize(31);
            std::memcpy(lf.data() + 28, a.data(), a.size());
            (void)m.memory().write_bytes(logfont, lf.data(), 60);
        }
    }
    (void)m.write_u32(cf + (x64 ? 32 : 16), static_cast<u32>(std::lround(points * 10.0)));
    u16 type = SCREEN_FONTTYPE | (chosen->weight >= 700 ? BOLD_FONTTYPE : REGULAR_FONTTYPE);
    if (chosen->italic) type |= ITALIC_FONTTYPE;
    (void)m.write_u16(cf + (x64 ? 88 : 48), type);
    if (effects) (void)m.write_u32(colors_at, chosen->colorref & 0x00FFFFFFu);
    if ((flags & CF_USESTYLE) != 0 && style != 0) {
        const std::vector<u16> name = utf8_to_utf16(chosen->style);
        if (wide) {
            for (usize i = 0; i <= name.size() && i < 32; ++i) {
                (void)m.write_u16(style + i * 2, i < name.size() && i < 31 ? name[i] : 0);
            }
        } else {
            std::string a = guest_ui::to_ansi(std::u16string(name.begin(), name.end()));
            if (a.size() > 31) a.resize(31);
            for (usize i = 0; i < a.size(); ++i) (void)m.write_u8(style + i, static_cast<u8>(a[i]));
            (void)m.write_u8(style + a.size(), 0);
        }
    }
    m.set_return(1u);
}

void comdlg32_ChooseFontW(Marshaler& m) { choose_font(m, true); }
void comdlg32_ChooseFontA(Marshaler& m) { choose_font(m, false); }

// ----------------------------------------------------------------- PrintDlg

// BOOL PrintDlgW(LPPRINTDLGW). Measured validation, in order: NULL is
// CDERR_INITIALIZATION; lStructSize other than sizeof CDERR_STRUCTSIZE;
// PD_RETURNDEFAULT with hDevMode or hDevNames set PDERR_RETDEFFAILURE;
// PD_ENABLEPRINTHOOK / PD_ENABLESETUPHOOK without the hook CDERR_NOHOOK;
// PD_ENABLEPRINTTEMPLATE / PD_ENABLESETUPTEMPLATE without hInstance
// CDERR_NOTEMPLATE. Then the default printer: the capsule has none
// (winspool), so PrintDlg -- with or without PD_RETURNDEFAULT, hooks or
// templates, since Windows shows no dialog without a printer -- is FALSE
// with PDERR_NODEFAULTPRN and the structure unchanged (Learn
// CommDlgExtendedError: "There was no default printer").
void comdlg32_PrintDlgW(Marshaler& m) {
    constexpr u32 PD_RETURNDEFAULT = 0x400, PD_ENABLEPRINTHOOK = 0x1000, PD_ENABLESETUPHOOK = 0x2000,
                  PD_ENABLEPRINTTEMPLATE = 0x4000, PD_ENABLESETUPTEMPLATE = 0x8000,
                  PD_ENABLEPRINTTEMPLATEHANDLE = 0x10000, PD_ENABLESETUPTEMPLATEHANDLE = 0x20000;
    set_comdlg_extended_error(0);
    const GuestAddr pd = m.arg_ptr(0);
    const bool x64 = m.cpu_is_64bit();
    const auto fail = [&](u32 cderr) {
        set_comdlg_extended_error(cderr);
        m.set_return(0u);
    };
    if (pd == 0) return fail(CDERR_INITIALIZATION);
    if (m.read_u32(pd).value_or(0) != (x64 ? 120u : 66u)) return fail(CDERR_STRUCTSIZE);
    const auto ptr_at = [&](u32 o32, u32 o64) { return m.read_ptr(pd + (x64 ? o64 : o32)).value_or(0); };
    const GuestAddr dev_mode = ptr_at(8, 16), dev_names = ptr_at(12, 24);
    const u32 flags = m.read_u32(pd + (x64 ? 40 : 20)).value_or(0);
    const GuestAddr instance = ptr_at(34, 56);
    const GuestAddr print_hook = ptr_at(42, 72), setup_hook = ptr_at(46, 80);
    if ((flags & PD_RETURNDEFAULT) != 0 && (dev_mode != 0 || dev_names != 0)) return fail(PDERR_RETDEFFAILURE);
    if ((flags & PD_ENABLEPRINTHOOK) != 0 && print_hook == 0) return fail(CDERR_NOHOOK);
    if ((flags & PD_ENABLESETUPHOOK) != 0 && setup_hook == 0) return fail(CDERR_NOHOOK);
    if ((flags & (PD_ENABLEPRINTTEMPLATE | PD_ENABLESETUPTEMPLATE)) != 0 &&
        (flags & (PD_ENABLEPRINTTEMPLATEHANDLE | PD_ENABLESETUPTEMPLATEHANDLE)) == 0 && instance == 0) {
        return fail(CDERR_NOTEMPLATE);
    }
    fail(PDERR_NODEFAULTPRN);
}

// BOOL PageSetupDlgW(LPPAGESETUPDLGW): commdlg.h PAGESETUPDLGW (x86 84
// bytes, x64 128; Flags at 16 / 32, hInstance 60 / 80, the hooks 68,72 /
// 96,104). The same validation order as PrintDlgW, then the dialog needs a
// printer: Vitreo has none, so PDERR_NODEFAULTPRN (Learn PageSetupDlgW:
// "If there is no default printer ... the function fails").
void comdlg32_PageSetupDlgW(Marshaler& m) {
    constexpr u32 PSD_RETURNDEFAULT = 0x400, PSD_ENABLEPAGESETUPHOOK = 0x2000,
                  PSD_ENABLEPAGESETUPTEMPLATE = 0x8000, PSD_ENABLEPAGESETUPTEMPLATEHANDLE = 0x20000,
                  PSD_ENABLEPAGEPAINTHOOK = 0x40000;
    set_comdlg_extended_error(0);
    const GuestAddr psd = m.arg_ptr(0);
    const bool x64 = m.cpu_is_64bit();
    const auto fail = [&](u32 cderr) {
        set_comdlg_extended_error(cderr);
        m.set_return(0u);
    };
    if (psd == 0) return fail(CDERR_INITIALIZATION);
    if (m.read_u32(psd).value_or(0) != (x64 ? 128u : 84u)) return fail(CDERR_STRUCTSIZE);
    const auto ptr_at = [&](u32 o32, u32 o64) { return m.read_ptr(psd + (x64 ? o64 : o32)).value_or(0); };
    const GuestAddr dev_mode = ptr_at(8, 16), dev_names = ptr_at(12, 24);
    const u32 flags = m.read_u32(psd + (x64 ? 32 : 16)).value_or(0);
    const GuestAddr instance = ptr_at(60, 80);
    const GuestAddr setup_hook = ptr_at(68, 96), paint_hook = ptr_at(72, 104);
    if ((flags & PSD_RETURNDEFAULT) != 0 && (dev_mode != 0 || dev_names != 0)) return fail(PDERR_RETDEFFAILURE);
    if ((flags & PSD_ENABLEPAGESETUPHOOK) != 0 && setup_hook == 0) return fail(CDERR_NOHOOK);
    if ((flags & PSD_ENABLEPAGEPAINTHOOK) != 0 && paint_hook == 0) return fail(CDERR_NOHOOK);
    if ((flags & PSD_ENABLEPAGESETUPTEMPLATE) != 0 && (flags & PSD_ENABLEPAGESETUPTEMPLATEHANDLE) == 0 &&
        instance == 0) {
        return fail(CDERR_NOTEMPLATE);
    }
    fail(PDERR_NODEFAULTPRN);
}

constexpr ExportRow<void> kFontFindPrintExports[] = {
    row<void, comdlg32_PageSetupDlgW>("PageSetupDlgW", 0, 4),
    row<void, comdlg32_ChooseFontW>("ChooseFontW", 0, 4),
    row<void, comdlg32_ChooseFontA>("ChooseFontA", 0, 4),
    row<void, comdlg32_PrintDlgW>("PrintDlgW", 0, 4),
};

}  // namespace

void set_font_dialog_presenter(FontDialogPresenter* presenter) { g_font_presenter.store(presenter); }

void add_comdlg32_font_find_print(DllExports& exports, windowing::CocoaBridge* bridge) {
    if (bridge != nullptr) g_bridge.store(bridge);
    append_rows(exports, kFontFindPrintExports);
    add_comdlg32_find_replace(exports);
    add_comdlg32_font_dialog(exports);
}

}  // namespace vitreo::winapi::comdlg32
