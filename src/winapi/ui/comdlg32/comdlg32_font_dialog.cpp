// SPDX-License-Identifier: LGPL-2.1-only

/// @file comdlg32_font_dialog.cpp
/// @brief ChooseFont's guest-HWND Font dialog: hooked, templated, Help /
///        Apply and font-list-filter requests (the stock request is the
///        native NSFontPanel, comdlg32_font_find_print.cpp).
///
/// Contract: Learn CHOOSEFONTW, "Font Dialog Box", LPCFHOOKPROC,
/// WM_CHOOSEFONT_GETLOGFONT / SETLOGFONT / SETFLAGS, HELPMSGSTRING; ids from
/// dlgs.h, flags from commdlg.h (SDK 10.0.26100). Measured on Windows 11 by
/// tools/oracle_probe/comdlg_dialogs_probe.c ("-- font";
/// tests/oracle_data/comdlg_dialogs_probe{32,64}.expected, x86 = x64):
///   - Templates: with a hook (or the caller's template) Windows uses the
///     pre-Windows 7 template ("MS Shell Dlg" 8, client 287x196); without a
///     hook the Windows 7 one ("Segoe UI" 9, 243x234, adding "Show more
///     fonts", id 0x638). Both are rebuilt here from the measured ids,
///     classes, styles and DLU rectangles. CF_ENABLETEMPLATE loads
///     hInstance's RT_DIALOG lpTemplateName (missing: CDERR_FINDRESFAILURE);
///     CF_ENABLETEMPLATEHANDLE uses hInstance as the template.
///   - The effects group (grp1, chx1, chx2, stc4, cmb4) is hidden and
///     disabled without CF_EFFECTS, Apply (psh3) without CF_APPLY, Help
///     without CF_SHOWHELP. CF_NOSCRIPTSEL leaves one "(none)" script,
///     disabled, unselected, and returns DEFAULT_CHARSET.
///   - The lists come from the guest's own gdi32!EnumFontFamiliesExW. Faces
///     (sorted by the combo) are filtered: CF_FIXEDPITCHONLY keeps
///     FIXED_PITCH faces, CF_TTONLY TrueType, CF_SCALABLEONLY drops raster,
///     CF_NOVECTORFONTS (= CF_NOOEMFONTS) drops vector and OEM-only faces,
///     CF_SCRIPTSONLY drops faces whose only charsets are OEM or SYMBOL,
///     CF_NOVERTFONTS drops "@" faces, CF_SELECTSCRIPT enumerates only
///     lfCharSet (faces and the one script). Styles are the face's real
///     styles sorted by weight then italic, then -- unless CF_NOSIMULATIONS
///     -- a simulated "<style> Oblique" ("Oblique" for "Regular") for every
///     upright style without an italic, and "Bold" / "Bold Oblique" when no
///     upright style is at least FW_BOLD. Sizes are 8..72 (CF_LIMITSIZE keeps
///     nSizeMin..nSizeMax). Colours are the 16 named ones plus "Custom" when
///     rgbColors is none of them. Scripts are the face's charsets with their
///     elfScript names; the sample (stc5) text follows the script.
///   - Initial selection (CF_INITTOLOGFONTSTRUCT): the face, the style with
///     the same italic and the nearest weight (lfWeight 0 = 400; CF_USESTYLE:
///     lpszStyle by name), the size MulDiv(|lfHeight|, 72, LOGPIXELSY)
///     (lfHeight 0: none), the script lfCharSet. Without it: no face, the
///     first style, 10 points. CF_NOFACESEL / NOSTYLESEL / NOSIZESEL leave
///     that control unselected.
///   - OK validates: a size that is not a whole number "Size must be a
///     number."; outside CF_LIMITSIZE "Size must be between %d and %d
///     points."; with CF_FORCEFONTEXIST an unlisted face "There is no font
///     with that name.\nChoose a font from the list of fonts." and an
///     unlisted style "This font is not available in that style.\nChoose a
///     style from the list of styles." (each an
///     MB_OK | MB_ICONINFORMATION box titled "Font", owned by the dialog,
///     after which the control has the focus and the dialog stays). Then
///     LOGFONT = the chosen style's enumerated LOGFONT (precision, quality,
///     pitch, face) with lfHeight -MulDiv(points, LOGPIXELSY, 72), lfWidth /
///     escapement / orientation 0, the style's weight and italic (255), the
///     effects (with CF_EFFECTS) and the script's charset; iPointSize points
///     * 10; nFontType SCREEN | PRINTER | the enumerated type (0 for a
///     SYMBOL_CHARSET face) | BOLD (weight >= 700) or REGULAR | ITALIC |
///     SIMULATED; rgbColors, lpszStyle (CF_USESTYLE); Flags gains or loses
///     CF_NOFACESEL / NOSTYLESEL / NOSIZESEL for controls without a listed
///     value. An unlisted face without CF_FORCEFONTEXIST keeps the list
///     selection's font and sets CF_NOFACESEL; an unlisted style (no
///     CF_FORCEFONTEXIST) gives the face's first font with FW_NORMAL, lfItalic
///     255 and nFontType SCREEN | PRINTER | ITALIC | type; a template without
///     the style combo gives FW_NORMAL, no italic, zero precision fields and
///     nFontType 0. A size of "0" sets CF_NOSIZESEL, iPointSize 0 and the
///     10-point lfHeight.
///   - IDCANCEL returns FALSE with no extended error, IDABORT (posted by a
///     hook) FALSE with CDERR_DIALOGFAILURE. Help sends HELPMSGSTRING
///     (wParam the dialog, lParam the CHOOSEFONT) to hwndOwner; Apply does
///     nothing but reach the hook.
///   - WM_CHOOSEFONT_GETLOGFONT fills the caller's LOGFONT (LOGFONTA for
///     ChooseFontA; the face up to its terminator) as OK would, without the
///     validation boxes, and updates the CF_NO*SEL bits of the caller's
///     Flags. WM_CHOOSEFONT_SETLOGFONT selects the style matching lfWeight /
///     lfItalic in the current face (Windows 11 changes nothing else).
///     WM_CHOOSEFONT_SETFLAGS stores lParam as the caller's Flags and
///     answers the previous value.

#include "winapi/ui/comdlg32/comdlg32.hpp"
#include "winapi/ui/comdlg32/comdlg32_guest_ui.hpp"

#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "vitreo/case_fold.hpp"

#include <algorithm>
#include <cstdio>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace vitreo::winapi::inline comdlg32 {

namespace {

using namespace guest_ui;

constexpr u32 CF_SHOWHELP = 0x4, CF_ENABLEHOOK = 0x8, CF_ENABLETEMPLATE = 0x10, CF_ENABLETEMPLATEHANDLE = 0x20,
              CF_INITTOLOGFONTSTRUCT = 0x40, CF_USESTYLE = 0x80, CF_EFFECTS = 0x100, CF_APPLY = 0x200,
              CF_SCRIPTSONLY = 0x400, CF_NOVECTORFONTS = 0x800, CF_NOSIMULATIONS = 0x1000, CF_LIMITSIZE = 0x2000,
              CF_FIXEDPITCHONLY = 0x4000, CF_FORCEFONTEXIST = 0x10000, CF_SCALABLEONLY = 0x20000,
              CF_TTONLY = 0x40000, CF_NOFACESEL = 0x80000, CF_NOSTYLESEL = 0x100000, CF_NOSIZESEL = 0x200000,
              CF_SELECTSCRIPT = 0x400000, CF_NOSCRIPTSEL = 0x800000, CF_NOVERTFONTS = 0x1000000;
constexpr u16 BOLD_FONTTYPE = 0x0100, ITALIC_FONTTYPE = 0x0200, REGULAR_FONTTYPE = 0x0400,
              SCREEN_FONTTYPE = 0x2000, PRINTER_FONTTYPE = 0x4000, SIMULATED_FONTTYPE = 0x8000;
constexpr u32 RASTER_FONTTYPE = 1, TRUETYPE_FONTTYPE = 4;
constexpr u8 DEFAULT_CHARSET = 1, SYMBOL_CHARSET = 2, OEM_CHARSET = 255;
constexpr u32 WM_CHOOSEFONT_GETLOGFONT = WM_USER + 1, WM_CHOOSEFONT_SETLOGFONT = WM_USER + 101,
              WM_CHOOSEFONT_SETFLAGS = WM_USER + 102;
constexpr u32 CB_GETCOUNT = 0x146, CB_GETCURSEL = 0x147, CB_GETLBTEXT = 0x148, CB_GETLBTEXTLEN = 0x149,
              CB_ADDSTRING = 0x143, CB_INSERTSTRING = 0x14A, CB_RESETCONTENT = 0x14B, CB_SETCURSEL = 0x14E, CB_GETITEMDATA = 0x150,
              CB_SETITEMDATA = 0x151, CB_FINDSTRINGEXACT = 0x158;
constexpr u32 CBN_SELCHANGE = 1, CBN_EDITCHANGE = 5;
constexpr u32 kIdManageLink = 0x638;
constexpr u32 MB_OK = 0, MB_ICONINFORMATION = 0x40;

/// CHOOSEFONT offsets (commdlg.h; CHOOSEFONTA has the same layout).
struct CfLayout {
    u32 size, owner, logfont, point_size, flags, colors, cust, hook, templ, instance, style, font_type, size_min,
        size_max;
};
constexpr CfLayout kCf32{60, 4, 12, 16, 20, 24, 28, 32, 36, 40, 44, 48, 52, 56};
constexpr CfLayout kCf64{104, 8, 24, 32, 36, 40, 48, 56, 64, 72, 80, 88, 92, 96};

struct Logfont {
    i32 height{0}, width{0}, escapement{0}, orientation{0}, weight{0};
    u8 italic{0}, underline{0}, strikeout{0}, charset{0}, out_precision{0}, clip_precision{0}, quality{0},
        pitch_and_family{0};
    std::u16string face;
};

Logfont read_logfont(Marshaler& m, GuestAddr at, bool wide) {
    Logfont lf;
    if (at == 0) return lf;
    lf.height = static_cast<i32>(m.read_u32(at).value_or(0));
    lf.width = static_cast<i32>(m.read_u32(at + 4).value_or(0));
    lf.escapement = static_cast<i32>(m.read_u32(at + 8).value_or(0));
    lf.orientation = static_cast<i32>(m.read_u32(at + 12).value_or(0));
    lf.weight = static_cast<i32>(m.read_u32(at + 16).value_or(0));
    u8* bytes[8] = {&lf.italic, &lf.underline, &lf.strikeout, &lf.charset, &lf.out_precision, &lf.clip_precision,
                    &lf.quality, &lf.pitch_and_family};
    for (u32 i = 0; i < 8; ++i) *bytes[i] = m.read_u8(at + 20 + i).value_or(0);
    if (wide) {
        lf.face = read_wide(m, at + 28, 32);
    } else {
        std::string a;
        for (u32 i = 0; i < 32; ++i) {
            const u8 c = m.read_u8(at + 28 + i).value_or(0);
            if (c == 0) break;
            a.push_back(static_cast<char>(c));
        }
        lf.face = from_ansi(a);
    }
    return lf;
}

/// Writes the LOGFONT fields and the face up to its terminator (measured:
/// the rest of lfFaceName is left as it was).
void write_logfont(Marshaler& m, GuestAddr at, bool wide, const Logfont& lf) {
    if (at == 0) return;
    (void)m.write_u32(at, static_cast<u32>(lf.height));
    (void)m.write_u32(at + 4, static_cast<u32>(lf.width));
    (void)m.write_u32(at + 8, static_cast<u32>(lf.escapement));
    (void)m.write_u32(at + 12, static_cast<u32>(lf.orientation));
    (void)m.write_u32(at + 16, static_cast<u32>(lf.weight));
    const u8 bytes[8] = {lf.italic, lf.underline, lf.strikeout, lf.charset, lf.out_precision, lf.clip_precision,
                         lf.quality, lf.pitch_and_family};
    for (u32 i = 0; i < 8; ++i) (void)m.write_u8(at + 20 + i, bytes[i]);
    if (wide) {
        const usize n = std::min<usize>(lf.face.size(), 31);
        for (usize i = 0; i < n; ++i) (void)m.write_u16(at + 28 + i * 2, lf.face[i]);
        (void)m.write_u16(at + 28 + n * 2, 0);
    } else {
        std::string a = to_ansi(lf.face);
        if (a.size() > 31) a.resize(31);
        for (usize i = 0; i < a.size(); ++i) (void)m.write_u8(at + 28 + i, static_cast<u8>(a[i]));
        (void)m.write_u8(at + 28 + a.size(), 0);
    }
}

// ---------------------------------------------------------------- enumeration

struct EnumEntry {
    Logfont lf;
    std::u16string style, script;
    u32 type{0};
};

std::mutex g_enum_mutex;
std::map<u64, std::vector<EnumEntry>> g_enum;
u64 g_next_enum = 0x43464531;

/// int CALLBACK (const LOGFONTW*, const TEXTMETRICW*, DWORD, LPARAM): the
/// enumeration callback (internal export VitreoChooseFontEnumProc).
void comdlg32_ChooseFontEnumProc(Marshaler& m) {
    const GuestAddr elf = m.arg_ptr(0);
    const u32 type = m.arg32(2);
    const u64 cookie = m.arg(3);
    EnumEntry e;
    e.lf = read_logfont(m, elf, true);
    // ENUMLOGFONTEXW: LOGFONTW (92), elfFullName[64], elfStyle[32], elfScript[32].
    e.style = read_wide(m, elf + 92 + 128, 32);
    e.script = read_wide(m, elf + 92 + 128 + 64, 32);
    e.type = type;
    {
        std::lock_guard lock(g_enum_mutex);
        auto it = g_enum.find(cookie);
        if (it != g_enum.end()) it->second.push_back(std::move(e));
    }
    m.set_return(1u);
}

std::vector<EnumEntry> enumerate(Marshaler& m, const std::u16string& face, u8 charset) {
    std::vector<EnumEntry> out;
    const GuestAddr proc = internal_proc("VitreoChooseFontEnumProc");
    Temp lf(m, 92);
    if (proc == 0 || !lf) return out;
    (void)m.write_u8(lf.at() + 23, charset);
    write_wide(m, lf.at() + 28, face.substr(0, 31));
    u64 cookie;
    {
        std::lock_guard lock(g_enum_mutex);
        cookie = g_next_enum++;
        g_enum[cookie];
    }
    const u64 dc = call(m, "user32.dll", "GetDC", {0});
    (void)call(m, "gdi32.dll", "EnumFontFamiliesExW", {dc, lf.at(), proc, cookie, 0});
    (void)call(m, "user32.dll", "ReleaseDC", {0, dc});
    std::lock_guard lock(g_enum_mutex);
    out = std::move(g_enum[cookie]);
    g_enum.erase(cookie);
    return out;
}

// ---------------------------------------------------------------- the dialog

struct Face {
    std::u16string name;
    u32 type{0};
    u8 pitch{0};
    std::vector<u8> charsets;
};
struct Style {
    std::u16string name;
    i32 weight{400};
    bool italic{false};
    bool simulated{false};
    bool generic{false};  ///< the no-face list: no enumerated font behind it
    EnumEntry base;
};
struct Script {
    u8 charset;
    std::u16string name;
};

struct FontDialog {
    bool wide{true};
    GuestAddr cf{0};
    GuestAddr hook{0};
    GuestAddr logfont{0};
    u64 hwnd{0};
    u32 help_msg{0};
    i32 dpi{96};
    u32 init_flags{0};
    std::vector<Face> faces;
    std::vector<Style> styles;
    std::vector<Script> scripts;
    std::u16string listed_face;  ///< the face the style / script lists describe
    bool has_listed_face{false};
    u32 result{0};
    bool abort{false};
};

std::mutex g_mutex;
std::map<u64, std::shared_ptr<FontDialog>> g_pending;
std::map<u64, std::shared_ptr<FontDialog>> g_dialogs;
u64 g_next_cookie = 0x43464431;

const CfLayout& layout(Marshaler& m) { return m.cpu_is_64bit() ? kCf64 : kCf32; }
u32 cf_flags(Marshaler& m, const FontDialog& d) { return m.read_u32(d.cf + layout(m).flags).value_or(0); }

std::u16string lower(std::u16string s) {
    for (auto& c : s) {
        if (c >= u'A' && c <= u'Z') c = static_cast<char16_t>(c + 32);
    }
    return s;
}

// Combo helpers.
i64 cb(Marshaler& m, const FontDialog& d, u32 id, u32 msg, u64 wp, u64 lp) {
    const u64 r = send_item(m, d.hwnd, id, msg, wp, lp);
    return m.cpu_is_64bit() ? static_cast<i64>(r) : static_cast<i32>(r);
}
/// CB_ADDSTRING (the combo's own order), or CB_INSERTSTRING at the end for
/// @p in_order lists (the sizes: numeric order although the size combo has
/// CBS_SORT, as measured).
void cb_add(Marshaler& m, const FontDialog& d, u32 id, std::u16string_view text, u64 data, bool in_order = false) {
    Temp buf(m, static_cast<u32>(text.size() * 2 + 2));
    if (!buf) return;
    write_wide(m, buf.at(), text);
    const i64 at = in_order ? cb(m, d, id, CB_INSERTSTRING, m.cpu_is_64bit() ? ~u64{0} : 0xFFFFFFFFu, buf.at())
                            : cb(m, d, id, CB_ADDSTRING, 0, buf.at());
    if (at >= 0) (void)cb(m, d, id, CB_SETITEMDATA, static_cast<u64>(at), data);
}
i64 cb_find(Marshaler& m, const FontDialog& d, u32 id, std::u16string_view text) {
    Temp buf(m, static_cast<u32>(text.size() * 2 + 2));
    if (!buf) return -1;
    write_wide(m, buf.at(), text);
    return cb(m, d, id, CB_FINDSTRINGEXACT, m.cpu_is_64bit() ? ~u64{0} : 0xFFFFFFFFu, buf.at());
}
std::u16string cb_text(Marshaler& m, const FontDialog& d, u32 id, i64 index) {
    const i64 len = cb(m, d, id, CB_GETLBTEXTLEN, static_cast<u64>(index), 0);
    if (len < 0) return {};
    Temp buf(m, static_cast<u32>(len * 2 + 4));
    if (!buf) return {};
    (void)cb(m, d, id, CB_GETLBTEXT, static_cast<u64>(index), buf.at());
    return read_wide(m, buf.at(), static_cast<usize>(len) + 1);
}
u64 cb_data(Marshaler& m, const FontDialog& d, u32 id, i64 index) {
    return static_cast<u64>(cb(m, d, id, CB_GETITEMDATA, static_cast<u64>(index), 0));
}

/// The sample text of a script (measured per script on Windows 11).
std::u16string sample_for(u8 charset) {
    switch (charset) {
    case 177: return u"AaBbנסשת";
    case 178: return u"AaBbابجدهوز";
    case 161: return u"AaBbΑαΒβ";
    case 162: return u"AaBbĞğŞş";
    case 238: return u"AaBbÁáÔô";
    case 204: return u"AaBbБбФф";
    case 222: return u"AaBbอักษรไทย";
    case 163: return u"AaBbƠơƯư";
    case SYMBOL_CHARSET: return u"Symbol";
    default: return u"AaBbYyZz";  // Western, Baltic; see the contract doc for unmeasured scripts
    }
}

constexpr struct {
    const char16_t* name;
    u32 rgb;
} kColors[] = {
    {u"Black", 0x000000}, {u"Maroon", 0x000080}, {u"Green", 0x008000}, {u"Olive", 0x008080},
    {u"Navy", 0x800000},  {u"Purple", 0x800080}, {u"Teal", 0x808000},  {u"Gray", 0x808080},
    {u"Silver", 0xC0C0C0}, {u"Red", 0x0000FF},   {u"Lime", 0x00FF00},  {u"Yellow", 0x00FFFF},
    {u"Blue", 0xFF0000},  {u"Fuchsia", 0xFF00FF}, {u"Aqua", 0xFFFF00}, {u"White", 0xFFFFFF},
};
constexpr i32 kSizes[] = {8, 9, 10, 11, 12, 14, 16, 18, 20, 22, 24, 26, 28, 36, 48, 72};

std::vector<Face> list_faces(Marshaler& m, u32 flags, u8 select_charset) {
    const auto raw = enumerate(m, u"", (flags & CF_SELECTSCRIPT) ? select_charset : DEFAULT_CHARSET);
    std::vector<Face> faces;
    for (const EnumEntry& e : raw) {
        auto it = std::find_if(faces.begin(), faces.end(), [&](const Face& f) { return lower(f.name) == lower(e.lf.face); });
        if (it == faces.end()) {
            faces.push_back(Face{e.lf.face, e.type, static_cast<u8>(e.lf.pitch_and_family & 3), {}});
            it = faces.end() - 1;
        }
        if (std::find(it->charsets.begin(), it->charsets.end(), e.lf.charset) == it->charsets.end()) {
            it->charsets.push_back(e.lf.charset);
        }
    }
    std::vector<Face> out;
    for (const Face& f : faces) {
        const bool raster = (f.type & RASTER_FONTTYPE) != 0;
        const bool truetype = (f.type & TRUETYPE_FONTTYPE) != 0;
        const bool vector = !raster && !truetype;
        const bool oem_only = std::all_of(f.charsets.begin(), f.charsets.end(), [](u8 c) { return c == OEM_CHARSET; });
        const bool oem_symbol_only = std::all_of(f.charsets.begin(), f.charsets.end(),
                                                 [](u8 c) { return c == OEM_CHARSET || c == SYMBOL_CHARSET; });
        if ((flags & CF_FIXEDPITCHONLY) && f.pitch != 1) continue;
        if ((flags & CF_TTONLY) && !truetype) continue;
        if ((flags & CF_SCALABLEONLY) && raster) continue;
        if ((flags & CF_NOVECTORFONTS) && (vector || oem_only)) continue;
        if ((flags & CF_SCRIPTSONLY) && oem_symbol_only) continue;
        if ((flags & CF_NOVERTFONTS) && !f.name.empty() && f.name[0] == u'@') continue;
        out.push_back(f);
    }
    return out;
}

std::vector<Style> generic_styles() {
    std::vector<Style> s(4);
    s[0].name = u"Regular";
    s[1].name = u"Italic";
    s[1].italic = true;
    s[2].name = u"Bold";
    s[2].weight = 700;
    s[3].name = u"Bold Italic";
    s[3].weight = 700;
    s[3].italic = true;
    for (auto& x : s) x.generic = true;
    return s;
}

/// The styles and scripts of @p face (see the file header for the rules).
void list_face(Marshaler& m, u32 flags, u8 select_charset, const std::u16string& face, std::vector<Style>& styles,
               std::vector<Script>& scripts) {
    styles.clear();
    scripts.clear();
    const auto raw = enumerate(m, face, (flags & CF_SELECTSCRIPT) ? select_charset : DEFAULT_CHARSET);
    std::vector<Style> real;
    for (const EnumEntry& e : raw) {
        if (std::none_of(scripts.begin(), scripts.end(), [&](const Script& s) { return s.charset == e.lf.charset; })) {
            scripts.push_back(Script{e.lf.charset, e.script});
        }
        const i32 weight = e.lf.weight == 0 ? 400 : e.lf.weight;
        const bool italic = e.lf.italic != 0;
        if (std::any_of(real.begin(), real.end(), [&](const Style& s) { return s.weight == weight && s.italic == italic; })) {
            continue;
        }
        Style s;
        s.name = e.style;
        s.weight = weight;
        s.italic = italic;
        s.base = e;
        real.push_back(std::move(s));
    }
    std::stable_sort(real.begin(), real.end(), [](const Style& a, const Style& b) {
        return a.weight != b.weight ? a.weight < b.weight : (!a.italic && b.italic);
    });
    styles = real;
    if ((flags & CF_NOSIMULATIONS) || real.empty()) return;
    for (const Style& u : real) {
        if (u.italic) continue;
        const bool has_italic = std::any_of(real.begin(), real.end(),
                                            [&](const Style& s) { return s.italic && s.weight == u.weight; });
        if (has_italic) continue;
        Style sim = u;
        sim.name = u.name == u"Regular" ? std::u16string(u"Oblique") : u.name + u" Oblique";
        sim.italic = true;
        sim.simulated = true;
        styles.push_back(std::move(sim));
    }
    const bool has_bold = std::any_of(real.begin(), real.end(), [](const Style& s) { return !s.italic && s.weight >= 700; });
    if (has_bold) return;
    const Style* regular = nullptr;
    for (const Style& s : real) {
        if (!s.italic && (regular == nullptr || std::abs(s.weight - 400) < std::abs(regular->weight - 400))) regular = &s;
    }
    if (regular == nullptr) regular = &real.front();
    Style bold = *regular;
    bold.name = u"Bold";
    bold.weight = 700;
    bold.italic = false;
    bold.simulated = true;
    styles.push_back(bold);
    const bool has_bold_italic =
        std::any_of(real.begin(), real.end(), [](const Style& s) { return s.italic && s.weight >= 700; });
    if (!has_bold_italic) {
        bold.name = u"Bold Oblique";
        bold.italic = true;
        styles.push_back(bold);
    }
}

/// The style with the same italic and the nearest weight (lfWeight 0 = 400).
i64 match_style(const std::vector<Style>& styles, i32 weight, bool italic) {
    if (weight == 0) weight = 400;
    i64 best = -1;
    i32 best_cost = 0;
    for (usize i = 0; i < styles.size(); ++i) {
        const i32 cost = (styles[i].italic == italic ? 0 : 100000) + std::abs(styles[i].weight - weight);
        if (best < 0 || cost < best_cost) {
            best = static_cast<i64>(i);
            best_cost = cost;
        }
    }
    return best;
}

/// The list index of the style at d.styles[@p style_index].
i64 style_item(Marshaler& m, const FontDialog& d, i64 style_index) {
    const i64 n = cb(m, d, cmb2, CB_GETCOUNT, 0, 0);
    for (i64 i = 0; i < n; ++i) {
        if (static_cast<i64>(cb_data(m, d, cmb2, i)) == style_index) return i;
    }
    return -1;
}

u32 current_flags(Marshaler& m, const FontDialog& d) { return cf_flags(m, d); }

void fill_sizes(Marshaler& m, FontDialog& d) {
    const CfLayout& L = layout(m);
    const u32 flags = current_flags(m, d);
    const i32 lo = static_cast<i32>(m.read_u32(d.cf + L.size_min).value_or(0));
    const i32 hi = static_cast<i32>(m.read_u32(d.cf + L.size_max).value_or(0));
    const std::u16string text = window_text(m, item(m, d.hwnd, cmb3));
    (void)cb(m, d, cmb3, CB_RESETCONTENT, 0, 0);
    for (i32 s : kSizes) {
        if ((flags & CF_LIMITSIZE) && (s < lo || s > hi)) continue;
        const std::string n = std::to_string(s);
        cb_add(m, d, cmb3, std::u16string(n.begin(), n.end()), static_cast<u64>(s), true);
    }
    if (!text.empty()) {
        const i64 at = cb_find(m, d, cmb3, text);
        if (at >= 0) (void)cb(m, d, cmb3, CB_SETCURSEL, static_cast<u64>(at), 0);
        else set_window_text(m, item(m, d.hwnd, cmb3), text);
    }
}

void update_sample(Marshaler& m, FontDialog& d) {
    const i64 at = cb(m, d, cmb5, CB_GETCURSEL, 0, 0);
    const u8 charset = at >= 0 ? static_cast<u8>(cb_data(m, d, cmb5, at)) : 0;
    if (const u64 s = item(m, d.hwnd, stc5)) set_window_text(m, s, sample_for(charset));
    (void)call(m, "user32.dll", "InvalidateRect", {d.hwnd, 0, 1});
}

/// Refill the style and script lists for @p face, keeping the style
/// (weight / italic) and the script when the new face has them.
void select_face(Marshaler& m, FontDialog& d, const std::optional<std::u16string>& face) {
    const u32 flags = current_flags(m, d);
    i32 keep_weight = 400;
    bool keep_italic = false;
    bool keep_style = false;
    const i64 old_style = cb(m, d, cmb2, CB_GETCURSEL, 0, 0);
    if (old_style >= 0) {
        const u64 idx = cb_data(m, d, cmb2, old_style);
        if (idx < d.styles.size()) {
            keep_weight = d.styles[idx].weight;
            keep_italic = d.styles[idx].italic;
            keep_style = true;
        }
    }
    std::optional<u8> keep_charset;
    const i64 old_script = cb(m, d, cmb5, CB_GETCURSEL, 0, 0);
    if (old_script >= 0) keep_charset = static_cast<u8>(cb_data(m, d, cmb5, old_script));
    const Logfont lf = read_logfont(m, d.logfont, d.wide);
    if (face) {
        list_face(m, flags, lf.charset, *face, d.styles, d.scripts);
        d.listed_face = *face;
        d.has_listed_face = true;
    } else {
        d.styles = generic_styles();
        d.scripts.clear();
        d.has_listed_face = false;
    }
    (void)cb(m, d, cmb2, CB_RESETCONTENT, 0, 0);
    for (usize i = 0; i < d.styles.size(); ++i) cb_add(m, d, cmb2, d.styles[i].name, i);
    if (keep_style) {
        const i64 s = match_style(d.styles, keep_weight, keep_italic);
        if (s >= 0) (void)cb(m, d, cmb2, CB_SETCURSEL, static_cast<u64>(style_item(m, d, s)), 0);
    }
    if (item(m, d.hwnd, cmb5) != 0 && !(d.init_flags & CF_NOSCRIPTSEL)) {
        (void)cb(m, d, cmb5, CB_RESETCONTENT, 0, 0);
        for (const Script& s : d.scripts) cb_add(m, d, cmb5, s.name, s.charset);
        i64 sel = d.scripts.empty() ? -1 : 0;
        for (usize i = 0; keep_charset && i < d.scripts.size(); ++i) {
            if (d.scripts[i].charset == *keep_charset) sel = static_cast<i64>(i);
        }
        if (sel >= 0) (void)cb(m, d, cmb5, CB_SETCURSEL, static_cast<u64>(sel), 0);
    }
    update_sample(m, d);
}

void show_and_enable(Marshaler& m, const FontDialog& d, u32 id, bool on) {
    show(m, d.hwnd, id, on);
    enable(m, d.hwnd, id, on);
}

void init_dialog(Marshaler& m, FontDialog& d) {
    const CfLayout& L = layout(m);
    const u32 flags = current_flags(m, d);
    d.init_flags = flags;
    {
        const u64 dc = call(m, "user32.dll", "GetDC", {0});
        const i32 dpi = static_cast<i32>(call(m, "gdi32.dll", "GetDeviceCaps", {dc, 90 /* LOGPIXELSY */}));
        (void)call(m, "user32.dll", "ReleaseDC", {0, dc});
        if (dpi > 0) d.dpi = dpi;
    }
    const bool init = (flags & CF_INITTOLOGFONTSTRUCT) != 0 && d.logfont != 0;
    const Logfont lf = init ? read_logfont(m, d.logfont, d.wide) : Logfont{};
    const u8 select_charset = d.logfont != 0 ? read_logfont(m, d.logfont, d.wide).charset : 0;
    if (!(flags & CF_EFFECTS)) {
        for (u32 id : {grp1, chx1, chx2, stc4, cmb4}) show_and_enable(m, d, id, false);
    }
    if (!(flags & CF_APPLY)) show_and_enable(m, d, psh3, false);
    if (!(flags & CF_SHOWHELP)) show_and_enable(m, d, pshHelp, false);

    d.faces = list_faces(m, flags, select_charset);
    for (usize i = 0; i < d.faces.size(); ++i) cb_add(m, d, cmb1, d.faces[i].name, i);

    std::optional<std::u16string> face;
    if (init && !lf.face.empty() && !(flags & CF_NOFACESEL)) {
        const i64 at = cb_find(m, d, cmb1, lf.face);
        if (at >= 0) {
            (void)cb(m, d, cmb1, CB_SETCURSEL, static_cast<u64>(at), 0);
            face = cb_text(m, d, cmb1, at);
        }
    }
    select_face(m, d, face);
    // Style.
    if (!(flags & CF_NOSTYLESEL)) {
        i64 s = -1;
        if ((flags & CF_USESTYLE) != 0) {
            const GuestAddr style = static_cast<GuestAddr>(m.read_ptr(d.cf + L.style).value_or(0));
            std::u16string name;
            if (style != 0) {
                if (d.wide) {
                    name = read_wide(m, style, 64);
                } else {
                    std::string a;
                    for (u32 i = 0; i < 64; ++i) {
                        const u8 c = m.read_u8(style + i).value_or(0);
                        if (c == 0) break;
                        a.push_back(static_cast<char>(c));
                    }
                    name = from_ansi(a);
                }
            }
            for (usize i = 0; i < d.styles.size(); ++i) {
                if (lower(d.styles[i].name) == lower(name)) s = static_cast<i64>(i);
            }
        }
        if (s < 0 && init) s = match_style(d.styles, lf.weight, lf.italic != 0);
        if (s < 0 && !d.styles.empty()) s = 0;
        if (s >= 0) (void)cb(m, d, cmb2, CB_SETCURSEL, static_cast<u64>(style_item(m, d, s)), 0);
    }
    // Size.
    if (!(flags & CF_NOSIZESEL)) {
        i32 points = 10;
        bool has = true;
        if (init) {
            if (lf.height == 0) has = false;
            else points = static_cast<i32>(call(m, "kernel32.dll", "MulDiv",
                                                {static_cast<u32>(std::abs(lf.height)), 72u, static_cast<u32>(d.dpi)}));
        }
        if (has) {
            const std::string n = std::to_string(points);
            set_window_text(m, item(m, d.hwnd, cmb3), std::u16string(n.begin(), n.end()));
        }
    }
    fill_sizes(m, d);
    // Script.
    if (flags & CF_NOSCRIPTSEL) {
        (void)cb(m, d, cmb5, CB_RESETCONTENT, 0, 0);
        cb_add(m, d, cmb5, u"(none)", DEFAULT_CHARSET);
        enable(m, d.hwnd, cmb5, false);
    } else if (init) {
        for (usize i = 0; i < d.scripts.size(); ++i) {
            if (d.scripts[i].charset == lf.charset) (void)cb(m, d, cmb5, CB_SETCURSEL, i, 0);
        }
    }
    // Effects and colour.
    if (init) {
        set_check(m, d.hwnd, chx1, lf.strikeout != 0);
        set_check(m, d.hwnd, chx2, lf.underline != 0);
    }
    const u32 rgb = m.read_u32(d.cf + L.colors).value_or(0) & 0x00FFFFFFu;
    i64 color = -1;
    for (usize i = 0; i < std::size(kColors); ++i) {
        cb_add(m, d, cmb4, kColors[i].name, kColors[i].rgb);
        if (kColors[i].rgb == rgb) color = static_cast<i64>(i);
    }
    if (color < 0) {
        cb_add(m, d, cmb4, u"Custom", rgb);
        color = static_cast<i64>(std::size(kColors));
    }
    (void)cb(m, d, cmb4, CB_SETCURSEL, static_cast<u64>(color), 0);
    update_sample(m, d);
}

struct Choice {
    Logfont lf;
    i32 points{10};
    i32 reported_points{10};  ///< iPointSize / 10 (0 for a typed "0")
    u16 font_type{0};
    u32 rgb{0};
    std::u16string style_name;
    u32 no_sel{0};  ///< CF_NOFACESEL | CF_NOSTYLESEL | CF_NOSIZESEL
    u32 error_id{0};  ///< the control a validation box points at
    std::u16string error;
};

/// The dialog's current choice. @p validate applies OK's checks.
Choice current_choice(Marshaler& m, FontDialog& d, bool validate) {
    Choice c;
    const CfLayout& L = layout(m);
    const u32 flags = current_flags(m, d);
    // Face.
    std::optional<std::u16string> face;
    if (item(m, d.hwnd, cmb1) != 0) {
        const std::u16string text = window_text(m, item(m, d.hwnd, cmb1));
        const i64 at = text.empty() ? -1 : cb_find(m, d, cmb1, text);
        if (at >= 0) {
            face = cb_text(m, d, cmb1, at);
        } else {
            c.no_sel |= CF_NOFACESEL;
            if (!text.empty() && (flags & CF_FORCEFONTEXIST) && validate) {
                c.error = u"There is no font with that name.\nChoose a font from the list of fonts.";
                c.error_id = cmb1;
                return c;
            }
            const i64 sel = cb(m, d, cmb1, CB_GETCURSEL, 0, 0);
            if (sel >= 0) face = cb_text(m, d, cmb1, sel);
        }
    } else {
        c.no_sel |= CF_NOFACESEL;
    }
    // Style.
    const Style* style = nullptr;
    const bool style_control = item(m, d.hwnd, cmb2) != 0;
    if (style_control) {
        const std::u16string text = window_text(m, item(m, d.hwnd, cmb2));
        const i64 at = text.empty() ? -1 : cb_find(m, d, cmb2, text);
        if (at >= 0) {
            const u64 idx = cb_data(m, d, cmb2, at);
            if (idx < d.styles.size()) style = &d.styles[idx];
        }
        if (style == nullptr) {
            c.no_sel |= CF_NOSTYLESEL;
            if (!text.empty() && (flags & CF_FORCEFONTEXIST) && validate) {
                c.error = u"This font is not available in that style.\nChoose a style from the list of styles.";
                c.error_id = cmb2;
                return c;
            }
        }
        c.style_name = text;
    } else {
        c.no_sel |= CF_NOSTYLESEL;
    }
    // Size.
    if (item(m, d.hwnd, cmb3) != 0) {
        const std::u16string text = window_text(m, item(m, d.hwnd, cmb3));
        bool number = !text.empty();
        i64 value = 0;
        for (char16_t ch : text) {
            if (ch < u'0' || ch > u'9' || value > 100000) { number = false; break; }
            value = value * 10 + (ch - u'0');
        }
        if (text.empty()) {
            c.no_sel |= CF_NOSIZESEL;
        } else if (!number) {
            c.no_sel |= CF_NOSIZESEL;
            if (validate) {
                c.error = u"Size must be a number.";
                c.error_id = cmb3;
                return c;
            }
        } else {
            const i32 lo = static_cast<i32>(m.read_u32(d.cf + L.size_min).value_or(0));
            const i32 hi = static_cast<i32>(m.read_u32(d.cf + L.size_max).value_or(0));
            if ((flags & CF_LIMITSIZE) && validate && (value < lo || value > hi)) {
                const std::string t = "Size must be between " + std::to_string(lo) + " and " + std::to_string(hi) +
                                      " points.";
                c.error = std::u16string(t.begin(), t.end());
                c.error_id = cmb3;
                return c;
            }
            if (value == 0) {
                c.no_sel |= CF_NOSIZESEL;  // measured: "0" is no size; iPointSize 0, lfHeight for 10
                c.reported_points = 0;
            } else {
                c.points = static_cast<i32>(value);
                c.reported_points = c.points;
            }
        }
    } else {
        c.no_sel |= CF_NOSIZESEL;
    }
    // Script.
    std::optional<u8> charset;
    if (item(m, d.hwnd, cmb5) != 0) {
        const i64 at = cb(m, d, cmb5, CB_GETCURSEL, 0, 0);
        if (at >= 0) charset = static_cast<u8>(cb_data(m, d, cmb5, at));
        else if (d.init_flags & CF_NOSCRIPTSEL) charset = DEFAULT_CHARSET;  // the "(none)" script
    }
    // LOGFONT.
    Logfont& lf = c.lf;
    lf.height = -static_cast<i32>(call(m, "kernel32.dll", "MulDiv",
                                       {static_cast<u32>(c.points), static_cast<u32>(d.dpi), 72u}));
    // Without a selected style (the control present): the face's first
    // enumerated font with FW_NORMAL and lfItalic 255 (measured).
    const Style* face_font = nullptr;
    if (style == nullptr && style_control && face && d.has_listed_face && lower(d.listed_face) == lower(*face)) {
        for (const Style& st : d.styles) {
            if (!st.generic && !st.simulated) { face_font = &st; break; }
        }
    }
    if (face_font != nullptr) {
        lf.out_precision = face_font->base.lf.out_precision;
        lf.clip_precision = face_font->base.lf.clip_precision;
        lf.quality = face_font->base.lf.quality;
        lf.pitch_and_family = face_font->base.lf.pitch_and_family;
        lf.face = face_font->base.lf.face;
        lf.charset = charset.value_or(face_font->base.lf.charset);
    } else if (style != nullptr && !style->generic) {
        lf.out_precision = style->base.lf.out_precision;
        lf.clip_precision = style->base.lf.clip_precision;
        lf.quality = style->base.lf.quality;
        lf.pitch_and_family = style->base.lf.pitch_and_family;
        lf.face = style->base.lf.face;
        lf.charset = charset.value_or(style->base.lf.charset);
    } else {
        lf.face = face.value_or(u"");
        lf.charset = charset.value_or(0);
    }
    if (face && style == nullptr && face_font == nullptr) lf.face = *face;
    lf.weight = style != nullptr ? style->weight : 400;
    lf.italic = style != nullptr ? (style->italic ? 255 : 0) : (style_control ? 255 : 0);
    if (flags & CF_EFFECTS) {
        lf.strikeout = checked(m, d.hwnd, chx1) ? 1 : 0;
        lf.underline = checked(m, d.hwnd, chx2) ? 1 : 0;
    }
    if (style != nullptr) {
        u16 type = (lf.weight >= 700 ? BOLD_FONTTYPE : REGULAR_FONTTYPE) | (style->italic ? ITALIC_FONTTYPE : 0);
        if (!style->generic) {
            type |= SCREEN_FONTTYPE | PRINTER_FONTTYPE;
            if (style->simulated) type |= SIMULATED_FONTTYPE;
            if (style->base.lf.charset != SYMBOL_CHARSET) type |= static_cast<u16>(style->base.type & 7);
        }
        c.font_type = type;
    } else if (face_font != nullptr) {
        u16 type = SCREEN_FONTTYPE | PRINTER_FONTTYPE | ITALIC_FONTTYPE;
        if (face_font->base.lf.charset != SYMBOL_CHARSET) type |= static_cast<u16>(face_font->base.type & 7);
        c.font_type = type;
    }
    const i64 color = cb(m, d, cmb4, CB_GETCURSEL, 0, 0);
    c.rgb = color >= 0 ? static_cast<u32>(cb_data(m, d, cmb4, color)) & 0x00FFFFFFu
                       : m.read_u32(d.cf + L.colors).value_or(0);
    return c;
}

void store_no_sel(Marshaler& m, FontDialog& d, u32 no_sel) {
    const CfLayout& L = layout(m);
    const u32 flags = (current_flags(m, d) & ~(CF_NOFACESEL | CF_NOSTYLESEL | CF_NOSIZESEL)) | no_sel;
    (void)m.write_u32(d.cf + L.flags, flags);
}

bool finish_ok(Marshaler& m, FontDialog& d) {
    const CfLayout& L = layout(m);
    const Choice c = current_choice(m, d, true);
    if (!c.error.empty()) {
        Temp text(m, static_cast<u32>(c.error.size() * 2 + 2));
        Temp caption(m, 16);
        if (text && caption) {
            write_wide(m, text.at(), c.error);
            write_wide(m, caption.at(), u"Font");
            (void)call(m, "user32.dll", "MessageBoxW", {d.hwnd, text.at(), caption.at(), MB_OK | MB_ICONINFORMATION});
        }
        if (const u64 h = item(m, d.hwnd, c.error_id)) (void)call(m, "user32.dll", "SetFocus", {h});
        return false;
    }
    const u32 flags = current_flags(m, d);
    write_logfont(m, d.logfont, d.wide, c.lf);
    (void)m.write_u32(d.cf + L.point_size, static_cast<u32>(c.reported_points * 10));
    (void)m.write_u16(d.cf + L.font_type, c.font_type);
    if (flags & CF_EFFECTS) (void)m.write_u32(d.cf + L.colors, c.rgb);
    if (flags & CF_USESTYLE) {
        const GuestAddr style = static_cast<GuestAddr>(m.read_ptr(d.cf + L.style).value_or(0));
        if (style != 0) {
            const std::u16string name = c.style_name.substr(0, 31);
            if (d.wide) {
                write_wide(m, style, name);
            } else {
                const std::string a = to_ansi(name);
                for (usize i = 0; i < a.size(); ++i) (void)m.write_u8(style + i, static_cast<u8>(a[i]));
                (void)m.write_u8(style + a.size(), 0);
            }
        }
    }
    store_no_sel(m, d, c.no_sel);
    return true;
}

// ---------------------------------------------------------------- painting

constexpr u32 DT_VCENTER = 0x4, DT_CENTER = 0x1, DT_SINGLELINE = 0x20, DT_NOPREFIX = 0x800;
constexpr u32 COLOR_WINDOW = 5, COLOR_WINDOWTEXT = 8, COLOR_HIGHLIGHT = 13, COLOR_HIGHLIGHTTEXT = 14;

/// The sample: stc5's rectangle, the current font and colour (stc5 itself
/// stays hidden, as on Windows).
void paint(Marshaler& m, FontDialog& d) {
    Temp ps(m, 80);
    Temp rect(m, 16);
    Temp lfb(m, 92);
    if (!ps || !rect || !lfb) return;
    const u64 dc = call(m, "user32.dll", "BeginPaint", {d.hwnd, ps.at()});
    const u64 sample = item(m, d.hwnd, stc5);
    if (dc != 0 && sample != 0) {
        (void)call(m, "user32.dll", "GetWindowRect", {sample, rect.at()});
        (void)call(m, "user32.dll", "MapWindowPoints", {0, d.hwnd, rect.at(), 2});
        Choice c = current_choice(m, d, false);
        write_logfont(m, lfb.at(), true, c.lf);
        const u64 font = call(m, "gdi32.dll", "CreateFontIndirectW", {lfb.at()});
        const u64 old = font != 0 ? call(m, "gdi32.dll", "SelectObject", {dc, font}) : 0;
        (void)call(m, "gdi32.dll", "SetBkMode", {dc, 1 /* TRANSPARENT */});
        const u32 color = (current_flags(m, d) & CF_EFFECTS)
                              ? c.rgb
                              : static_cast<u32>(call(m, "user32.dll", "GetSysColor", {COLOR_WINDOWTEXT}));
        (void)call(m, "gdi32.dll", "SetTextColor", {dc, color});
        const std::u16string text = window_text(m, sample);
        Temp buf(m, static_cast<u32>(text.size() * 2 + 2));
        if (buf) {
            write_wide(m, buf.at(), text);
            (void)call(m, "user32.dll", "DrawTextW",
                       {dc, buf.at(), 0xFFFFFFFFu, rect.at(), DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX});
        }
        if (old != 0) (void)call(m, "gdi32.dll", "SelectObject", {dc, old});
        if (font != 0) (void)call(m, "gdi32.dll", "DeleteObject", {font});
    }
    (void)call(m, "user32.dll", "EndPaint", {d.hwnd, ps.at()});
}

/// WM_DRAWITEM for the owner-drawn combo boxes: the item text, and the
/// colour swatch in cmb4.
void draw_item(Marshaler& m, FontDialog& d, GuestAddr dis) {
    const bool x64 = m.cpu_is_64bit();
    const u32 id = m.read_u32(dis + 4).value_or(0);
    const u32 index = m.read_u32(dis + 8).value_or(0xFFFFFFFFu);
    const u32 state = m.read_u32(dis + 16).value_or(0);
    const u64 dc = m.read_ptr(dis + (x64 ? 32 : 24)).value_or(0);
    const GuestAddr rc = dis + (x64 ? 40 : 28);
    const u64 data = m.read_ptr(dis + (x64 ? 56 : 44)).value_or(0);
    if (index == 0xFFFFFFFFu || dc == 0) return;
    const bool selected = (state & 1) != 0;  // ODS_SELECTED
    const u64 brush = call(m, "user32.dll", "GetSysColorBrush", {selected ? COLOR_HIGHLIGHT : COLOR_WINDOW});
    (void)call(m, "user32.dll", "FillRect", {dc, rc, brush});
    (void)call(m, "gdi32.dll", "SetBkMode", {dc, 1});
    (void)call(m, "gdi32.dll", "SetTextColor",
               {dc, call(m, "user32.dll", "GetSysColor", {selected ? COLOR_HIGHLIGHTTEXT : COLOR_WINDOWTEXT})});
    Temp r(m, 16);
    if (!r) return;
    for (u32 i = 0; i < 4; ++i) (void)m.write_u32(r.at() + i * 4, m.read_u32(rc + i * 4).value_or(0));
    if (id == cmb4) {
        const i32 left = static_cast<i32>(m.read_u32(rc).value_or(0)), top = static_cast<i32>(m.read_u32(rc + 4).value_or(0));
        const i32 bottom = static_cast<i32>(m.read_u32(rc + 12).value_or(0));
        Temp sw(m, 16);
        if (sw) {
            (void)m.write_u32(sw.at(), static_cast<u32>(left + 2));
            (void)m.write_u32(sw.at() + 4, static_cast<u32>(top + 2));
            (void)m.write_u32(sw.at() + 8, static_cast<u32>(left + 24));
            (void)m.write_u32(sw.at() + 12, static_cast<u32>(bottom - 2));
            const u64 fill = call(m, "gdi32.dll", "CreateSolidBrush", {data & 0x00FFFFFFu});
            (void)call(m, "user32.dll", "FillRect", {dc, sw.at(), fill});
            (void)call(m, "user32.dll", "FrameRect", {dc, sw.at(), call(m, "gdi32.dll", "GetStockObject", {4 /* BLACK_BRUSH */})});
            (void)call(m, "gdi32.dll", "DeleteObject", {fill});
        }
        (void)m.write_u32(r.at(), static_cast<u32>(left + 28));
    } else {
        (void)m.write_u32(r.at(), m.read_u32(rc).value_or(0) + 2);
    }
    const std::u16string text = cb_text(m, d, id, index);
    Temp buf(m, static_cast<u32>(text.size() * 2 + 2));
    if (!buf) return;
    write_wide(m, buf.at(), text);
    (void)call(m, "user32.dll", "DrawTextW", {dc, buf.at(), 0xFFFFFFFFu, r.at(), DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX});
}

// ---------------------------------------------------------------- procedure

std::shared_ptr<FontDialog> find_dialog(u64 hwnd) {
    std::lock_guard lock(g_mutex);
    auto it = g_dialogs.find(hwnd);
    return it == g_dialogs.end() ? nullptr : it->second;
}

void set_msg_result(Marshaler& m, u64 hwnd, u64 value) {
    if (m.cpu_is_64bit()) (void)call(m, "user32.dll", "SetWindowLongPtrW", {hwnd, 0 /* DWLP_MSGRESULT */, value});
    else (void)call(m, "user32.dll", "SetWindowLongW", {hwnd, 0, value & 0xFFFFFFFFu});
}

void end_dialog(Marshaler& m, FontDialog& d, u32 result) {
    d.result = result;
    (void)call(m, "user32.dll", "EndDialog", {d.hwnd, result});
}

/// INT_PTR CALLBACK (HWND, UINT, WPARAM, LPARAM): the Font dialog's
/// procedure (internal export VitreoChooseFontDlgProc).
void comdlg32_ChooseFontDlgProc(Marshaler& m) {
    const u64 hwnd = m.arg(0) & (m.cpu_is_64bit() ? ~u64{0} : 0xFFFFFFFFu);
    const u32 msg = m.arg32(1);
    const u64 wp = m.arg(2);
    const u64 lp = m.arg(3);
    if (msg == WM_INITDIALOG) {
        std::shared_ptr<FontDialog> d;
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
        u64 r = 1;
        if (d->hook != 0) r = call_ptr(m, d->hook, {hwnd, WM_INITDIALOG, wp, d->cf});
        m.set_return(r);
        return;
    }
    const std::shared_ptr<FontDialog> d = find_dialog(hwnd);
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
    switch (msg) {
    case WM_COMMAND: {
        const u32 id = static_cast<u32>(wp & 0xFFFF);
        const u32 code = static_cast<u32>((wp >> 16) & 0xFFFF);
        if (id == IDOK) {
            if (finish_ok(m, *d)) end_dialog(m, *d, 1);
        } else if (id == IDCANCEL) {
            end_dialog(m, *d, 0);
        } else if (id == IDABORT) {
            d->abort = true;
            end_dialog(m, *d, 0);
        } else if (id == pshHelp) {
            const u64 owner = m.read_ptr(d->cf + layout(m).owner).value_or(0);
            (void)send(m, owner, d->help_msg, hwnd, d->cf);
        } else if (id == kIdManageLink) {
            unimplemented_once("ChooseFontW: \"Show more fonts\" (the Fonts control panel)");
        } else if (id == cmb1 && code == CBN_SELCHANGE) {
            const i64 at = cb(m, *d, cmb1, CB_GETCURSEL, 0, 0);
            if (at >= 0) select_face(m, *d, cb_text(m, *d, cmb1, at));
        } else if (id == cmb5 && code == CBN_SELCHANGE) {
            update_sample(m, *d);
        } else if ((id == cmb2 || id == cmb3 || id == cmb4) && (code == CBN_SELCHANGE || code == CBN_EDITCHANGE)) {
            (void)call(m, "user32.dll", "InvalidateRect", {hwnd, 0, 1});
        } else if (id == chx1 || id == chx2) {
            (void)call(m, "user32.dll", "InvalidateRect", {hwnd, 0, 1});
        } else {
            m.set_return(0u);
            return;
        }
        m.set_return(1u);
        return;
    }
    case WM_CHOOSEFONT_GETLOGFONT: {
        const Choice c = current_choice(m, *d, false);
        write_logfont(m, static_cast<GuestAddr>(lp), d->wide, c.lf);
        store_no_sel(m, *d, c.no_sel);
        set_msg_result(m, hwnd, 0);
        m.set_return(1u);
        return;
    }
    case WM_CHOOSEFONT_SETLOGFONT: {
        const Logfont lf = read_logfont(m, static_cast<GuestAddr>(lp), d->wide);
        const i64 s = match_style(d->styles, lf.weight, lf.italic != 0);
        if (s >= 0) (void)cb(m, *d, cmb2, CB_SETCURSEL, static_cast<u64>(style_item(m, *d, s)), 0);
        (void)call(m, "user32.dll", "InvalidateRect", {hwnd, 0, 1});
        set_msg_result(m, hwnd, 0);
        m.set_return(1u);
        return;
    }
    case WM_CHOOSEFONT_SETFLAGS: {
        const GuestAddr at = d->cf + layout(m).flags;
        const u32 previous = m.read_u32(at).value_or(0);
        (void)m.write_u32(at, static_cast<u32>(lp));
        set_msg_result(m, hwnd, previous);
        m.set_return(1u);
        return;
    }
    case WM_PAINT:
        paint(m, *d);
        m.set_return(1u);
        return;
    case WM_DRAWITEM:
        draw_item(m, *d, static_cast<GuestAddr>(lp));
        m.set_return(1u);
        return;
    case WM_NCDESTROY: {
        std::lock_guard lock(g_mutex);
        g_dialogs.erase(hwnd);
        break;
    }
    default:
        break;
    }
    m.set_return(0u);
}

// ---------------------------------------------------------------- templates

constexpr u32 kChild = 0x40000000, kVisible = 0x10000000, kGroup = 0x00020000, kTabStop = 0x00010000;
constexpr u32 kFaceCombo = 0x0B51, kStyleCombo = 0x0A51, kListCombo = 0x0253;  // measured CBS_* bits
constexpr u32 kDialogStyle = 0x84C800C4;  // POPUP|CLIPSIBLINGS|CAPTION|SYSMENU|MODALFRAME|SETFONT|3DLOOK

/// The pre-Windows 7 template (comdlg_dialogs_probe "dlg font_hook").
std::vector<u8> hooked_template() {
    const u32 v = kChild | kVisible;
    const std::vector<TemplateItem> items = {
        {kStatic, v | kGroup, 0, 7, 7, 40, 9, stc1, u"&Font:"},
        {kComboBox, v | kTabStop | kFaceCombo, 0, 7, 16, 98, 73, cmb1, nullptr},
        {kStatic, v | kGroup, 0, 110, 7, 44, 9, stc2, u"Font st&yle:"},
        {kComboBox, v | kTabStop | kStyleCombo, 0, 110, 16, 74, 76, cmb2, nullptr},
        {kStatic, v | kGroup, 0, 189, 7, 30, 9, stc3, u"&Size:"},
        {kComboBox, v | kTabStop | kFaceCombo, 0, 190, 16, 36, 71, cmb3, nullptr},
        {kButton, v | kGroup | 7, 0, 7, 97, 98, 72, grp1, u"Effects"},
        {kButton, v | kTabStop | 3, 0, 13, 110, 49, 10, chx1, u"Stri&keout"},
        {kButton, v | kTabStop | 3, 0, 13, 123, 51, 10, chx2, u"&Underline"},
        {kStatic, v | kGroup, 0, 13, 136, 30, 9, stc4, u"&Color:"},
        {kComboBox, v | kTabStop | kListCombo, 0, 13, 146, 82, 100, cmb4, nullptr},
        {kButton, v | kGroup | 7, 0, 110, 97, 116, 43, grp2, u"Sample"},
        {kStatic, kChild | kGroup | 0x81, 0, 118, 111, 100, 23, stc5, u"AaBbYyZz"},
        {kStatic, v | 0x80, 0, 7, 172, 219, 20, stc6, u""},
        {kStatic, v | kGroup, 0, 110, 147, 30, 9, stc7, u"Sc&ript:"},
        {kComboBox, v | kTabStop | kListCombo, 0, 110, 157, 116, 30, cmb5, nullptr},
        {kButton, v | kGroup | kTabStop | 1, 0, 231, 16, 45, 14, IDOK, u"OK"},
        {kButton, v | kGroup | kTabStop, 0, 231, 32, 45, 14, IDCANCEL, u"Cancel"},
        {kButton, v | kGroup | kTabStop, 0, 231, 48, 45, 14, psh3, u"&Apply"},
        {kButton, v | kGroup | kTabStop, 0, 231, 64, 45, 14, pshHelp, u"&Help"},
    };
    return build_template(kDialogStyle, 0x10000, 13, 54, 287, 196, u"Font", items);
}

/// The Windows 7 template (comdlg_dialogs_probe "dlg font_stock").
std::vector<u8> stock_template() {
    const u32 v = kChild | kVisible;
    const std::vector<TemplateItem> items = {
        {kStatic, v | kGroup, 0, 7, 7, 98, 9, stc1, u"&Font:"},
        {kComboBox, v | kTabStop | kFaceCombo, 0, 7, 16, 98, 74, cmb1, nullptr},
        {kStatic, v | kGroup, 0, 114, 7, 74, 9, stc2, u"Font st&yle:"},
        {kComboBox, v | kTabStop | kStyleCombo, 0, 114, 16, 74, 76, cmb2, nullptr},
        {kStatic, v | kGroup, 0, 198, 7, 36, 9, stc3, u"&Size:"},
        {kComboBox, v | kTabStop | kFaceCombo, 0, 198, 16, 36, 70, cmb3, nullptr},
        {kButton, v | kGroup | 7, 0, 7, 97, 98, 76, grp1, u"Effects"},
        {kButton, v | kTabStop | 3, 0, 13, 111, 90, 10, chx1, u"Stri&keout"},
        {kButton, v | kTabStop | 3, 0, 13, 127, 90, 10, chx2, u"&Underline"},
        {kStatic, v | kGroup, 0, 13, 144, 89, 9, stc4, u"&Color:"},
        {kComboBox, v | kTabStop | kListCombo, 0, 13, 155, 85, 100, cmb4, nullptr},
        {kButton, v | kGroup | 7, 0, 114, 97, 120, 43, grp2, u"Sample"},
        {kStatic, kChild | kGroup | 0x81, 0, 116, 106, 117, 33, stc5, u"AaBbYyZz"},
        {kStatic, v | 0x80, 0, 7, 178, 227, 20, stc6, u""},
        {kStatic, v | kGroup, 0, 114, 145, 118, 9, stc7, u"Sc&ript:"},
        {kComboBox, v | kTabStop | kListCombo, 0, 114, 155, 120, 30, cmb5, nullptr},
        {kButton, v | kTabStop, 0, 7, 199, 74, 14, static_cast<u16>(kIdManageLink), u"S&how more fonts"},
        {kButton, v | kGroup | kTabStop | 1, 0, 141, 215, 45, 14, IDOK, u"OK"},
        {kButton, v | kGroup | kTabStop, 0, 190, 215, 45, 14, IDCANCEL, u"Cancel"},
        {kButton, v | kGroup | kTabStop, 0, 92, 215, 45, 14, psh3, u"&Apply"},
        {kButton, v | kGroup | kTabStop, 0, 43, 215, 45, 14, pshHelp, u"&Help"},
    };
    return build_template(kDialogStyle, 0x10000, 13, 54, 243, 234, u"Font", items, 9, u"Segoe UI");
}

constexpr ExportRow<void> kFontDialogExports[] = {
    internal_row<void, comdlg32_ChooseFontDlgProc>("VitreoChooseFontDlgProc", 0, 16),
    internal_row<void, comdlg32_ChooseFontEnumProc>("VitreoChooseFontEnumProc", 0, 16),
};

}  // namespace

u32 run_guest_font_dialog(Marshaler& m, GuestAddr cf, bool wide) {
    const CfLayout& L = layout(m);
    const char* api = wide ? "ChooseFontW" : "ChooseFontA";
    const u32 flags = m.read_u32(cf + L.flags).value_or(0);
    const u64 owner = m.read_ptr(cf + L.owner).value_or(0);
    const GuestAddr hook = static_cast<GuestAddr>(m.read_ptr(cf + L.hook).value_or(0));
    const GuestAddr instance = static_cast<GuestAddr>(m.read_ptr(cf + L.instance).value_or(0));
    const GuestAddr template_name = static_cast<GuestAddr>(m.read_ptr(cf + L.templ).value_or(0));
    const GuestAddr proc = internal_proc("VitreoChooseFontDlgProc");
    if (!available() || proc == 0) {
        unimplemented_once(std::string(api) + ": no guest runtime for the Font dialog");
        set_comdlg_extended_error(CDERR_DIALOGFAILURE);
        return 0;
    }
    GuestAddr templ = 0;
    GuestAddr templ_instance = 0;
    std::unique_ptr<Temp> own;
    if (flags & CF_ENABLETEMPLATE) {
        const u64 res = call(m, "kernel32.dll", wide ? "FindResourceW" : "FindResourceA",
                             {instance, template_name, RT_DIALOG});
        if (res == 0) { set_comdlg_extended_error(CDERR_FINDRESFAILURE); return 0; }
        const u64 mem = call(m, "kernel32.dll", "LoadResource", {instance, res});
        if (mem == 0) { set_comdlg_extended_error(CDERR_LOADRESFAILURE); return 0; }
        templ = static_cast<GuestAddr>(call(m, "kernel32.dll", "LockResource", {mem}));
        if (templ == 0) { set_comdlg_extended_error(CDERR_LOCKRESFAILURE); return 0; }
        templ_instance = instance;
    } else if (flags & CF_ENABLETEMPLATEHANDLE) {
        templ = instance;
    } else {
        const std::vector<u8> t = (flags & CF_ENABLEHOOK) ? hooked_template() : stock_template();
        own = std::make_unique<Temp>(m, static_cast<u32>(t.size()));
        if (!*own) { set_comdlg_extended_error(CDERR_MEMALLOCFAILURE); return 0; }
        (void)m.memory().write_bytes(own->at(), t.data(), t.size());
        templ = own->at();
    }
    auto d = std::make_shared<FontDialog>();
    d->wide = wide;
    d->cf = cf;
    d->hook = (flags & CF_ENABLEHOOK) ? hook : 0;
    d->logfont = static_cast<GuestAddr>(m.read_ptr(cf + L.logfont).value_or(0));
    d->help_msg = register_message(m, u"commdlg_help");
    u64 cookie;
    {
        std::lock_guard lock(g_mutex);
        cookie = g_next_cookie++;
        g_pending[cookie] = d;
    }
    const u64 r = call(m, "user32.dll", "DialogBoxIndirectParamW", {templ_instance, templ, owner, proc, cookie});
    {
        std::lock_guard lock(g_mutex);
        g_pending.erase(cookie);
        if (d->hwnd != 0) g_dialogs.erase(d->hwnd);
    }
    const i64 result = m.cpu_is_64bit() ? static_cast<i64>(r) : static_cast<i32>(r);
    if (result == -1 || d->hwnd == 0) {
        set_comdlg_extended_error(CDERR_DIALOGFAILURE);
        return 0;
    }
    if (d->abort) {
        set_comdlg_extended_error(CDERR_DIALOGFAILURE);
        return 0;
    }
    return result == 1 && d->result == 1 ? 1u : 0u;
}

void add_comdlg32_font_dialog(DllExports& exports) { append_rows(exports, kFontDialogExports); }

}  // namespace vitreo::winapi::comdlg32
