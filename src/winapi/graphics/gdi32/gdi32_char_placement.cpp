// SPDX-License-Identifier: LGPL-2.1-only

/// @file gdi32_char_placement.cpp
/// @brief GetFontLanguageInfo and GetCharacterPlacementA/W.
///
/// Contract sources:
///   https://learn.microsoft.com/en-us/windows/win32/api/wingdi/nf-wingdi-getfontlanguageinfo
///   https://learn.microsoft.com/en-us/windows/win32/api/wingdi/nf-wingdi-getcharacterplacementw
///   https://learn.microsoft.com/en-us/windows/win32/api/wingdi/ns-wingdi-gcp_resultsw
/// Constants from the 10.0.26100.0 wingdi.h (GCP_*, FLI_*, GCPCLASS_*).
/// What Learn leaves open was measured on Windows 11 by
/// tools/oracle_probe/wine_staples_batch2_probe.c ("-- GetFontLanguageInfo",
/// "-- GetCharacterPlacementW/A"; tests/oracle_data/
/// wine_staples_batch2_probe{32,64}.expected). The rules are on the
/// functions below.

#include "winapi/graphics/gdi32/gdi32_registration_internal.hpp"
#include "winapi/graphics/gdi32/gdi32_internal.hpp"
#include "winapi/graphics/gdi32/gdi32_char_placement.hpp"
#include "winapi/graphics/dwrite/font_backend.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/nls/codepage_convert.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

namespace vitreo::winapi::inline gdi32 {

namespace {

constexpr u32 GCP_REORDER = 0x0002;
constexpr u32 GCP_USEKERNING = 0x0008;
constexpr u32 GCP_GLYPHSHAPE = 0x0010;
constexpr u32 GCP_LIGATE = 0x0020;
constexpr u32 GCP_DIACRITIC = 0x0100;
constexpr u32 GCP_KASHIDA = 0x0400;
constexpr u32 GCP_ERROR = 0x8000;
constexpr u32 GCP_JUSTIFY = 0x00010000;
constexpr u32 FLI_GLYPHS = 0x00040000;
constexpr u32 GCP_MAXEXTENT = 0x00100000;
constexpr u32 GCP_JUSTIFYIN = 0x00200000;
constexpr u8 GCPCLASS_LATIN = 1;
constexpr u8 TMPF_TRUETYPE = 0x04;
constexpr u8 HEBREW_CHARSET = 177, ARABIC_CHARSET = 178;

constexpr u32 tag(char a, char b, char c, char d) {
    return static_cast<u32>(static_cast<u8>(a)) | (static_cast<u32>(static_cast<u8>(b)) << 8) |
           (static_cast<u32>(static_cast<u8>(c)) << 16) | (static_cast<u32>(static_cast<u8>(d)) << 24);
}
u16 be16(const std::vector<u8>& t, usize at) {
    return at + 2 <= t.size() ? static_cast<u16>((t[at] << 8) | t[at + 1]) : 0;
}
u32 be32(const std::vector<u8>& t, usize at) {
    return (static_cast<u32>(be16(t, at)) << 16) | be16(t, at + 2);
}

/// Appends the horizontal, non-minimum, non-cross-stream format-0 pairs of a
/// 'kern' table (the OpenType version-0 header and the Apple version-1
/// header both): left glyph << 16 | right glyph -> FUnits.
void kern_pairs(const std::vector<u8>& t, std::vector<std::pair<u32, i16>>& out) {
    if (t.size() < 4) return;
    const bool apple = be16(t, 0) == 1 && be16(t, 2) == 0;
    usize at = apple ? 8 : 4;
    const u32 tables = apple ? be32(t, 4) : be16(t, 2);
    for (u32 n = 0; n < tables && at + (apple ? 8u : 6u) <= t.size(); ++n) {
        u32 length;
        u8 format;
        bool horizontal, cross, minimum;
        usize body;
        if (apple) {
            length = be32(t, at);
            const u16 coverage = be16(t, at + 4);
            format = static_cast<u8>(coverage & 0xFF);
            horizontal = (coverage & 0x8000) == 0;
            cross = (coverage & 0x4000) != 0;
            minimum = false;
            body = at + 8;
        } else {
            length = be16(t, at + 2);
            const u16 coverage = be16(t, at + 4);
            format = static_cast<u8>(coverage >> 8);
            horizontal = (coverage & 1) != 0;
            minimum = (coverage & 2) != 0;
            cross = (coverage & 4) != 0;
            body = at + 6;
        }
        if (length < 6) break;
        if (format == 0 && horizontal && !cross && !minimum) {
            const u16 pairs = be16(t, body);
            for (u32 i = 0; i < pairs; ++i) {
                const usize p = body + 8 + static_cast<usize>(i) * 6;
                if (p + 6 > t.size()) break;
                out.emplace_back((static_cast<u32>(be16(t, p)) << 16) | be16(t, p + 2),
                                 static_cast<i16>(be16(t, p + 4)));
            }
        }
        at += length;
    }
}

/// The scripts GetCharacterPlacement shapes or reorders through Uniscribe
/// (combining marks, right-to-left and complex scripts, bidi controls).
bool needs_shaping(u32 cp) {
    return (cp >= 0x0300 && cp <= 0x036F) || (cp >= 0x0483 && cp <= 0x0489) ||
           (cp >= 0x0590 && cp <= 0x08FF) || (cp >= 0x0900 && cp <= 0x0DFF) ||
           (cp >= 0x0E00 && cp <= 0x0FFF) || (cp >= 0x1000 && cp <= 0x109F) ||
           (cp >= 0x1780 && cp <= 0x18AF) || (cp >= 0x1AB0 && cp <= 0x1AFF) ||
           (cp >= 0x1DC0 && cp <= 0x1DFF) || (cp >= 0x200C && cp <= 0x200F) ||
           (cp >= 0x202A && cp <= 0x202E) || (cp >= 0x2066 && cp <= 0x2069) ||
           (cp >= 0x20D0 && cp <= 0x20FF) || (cp >= 0xFB1D && cp <= 0xFDFF) ||
           (cp >= 0xFE00 && cp <= 0xFE0F) || (cp >= 0xFE20 && cp <= 0xFE2F) ||
           (cp >= 0xFE70 && cp <= 0xFEFF);
}

void report_once(std::atomic_flag& flag, const char* what) {
    if (!flag.test_and_set()) {
        std::fprintf(stderr, "[vitreo] UNIMPLEMENTED gdi32!GetCharacterPlacement: %s\n", what);
    }
}

}  // namespace

u32 font_language_info(const GdiManager::TextFace& face) {
    // Measured: TrueType faces report FLI_GLYPHS (Courier New, MS Gothic,
    // Symbol, Marlett: 0x40000), raster faces 0 (MS Sans Serif, Terminal,
    // the stock System font); GCP_USEKERNING when the face has kerning pairs
    // (Arial, Tahoma, Segoe UI, Times New Roman: 0x40008); a Hebrew or Arabic
    // character set adds REORDER | GLYPHSHAPE | LIGATE | DIACRITIC | KASHIDA
    // (0x4053a). A DBCS character set does not add GCP_DBCS (MS Gothic
    // SHIFTJIS, SimSun GB2312: 0x40000).
    u32 info = 0;
    if ((face.pitch_and_family & TMPF_TRUETYPE) != 0) info |= FLI_GLYPHS;
    std::vector<std::pair<u32, i16>> pairs;
    kern_pairs(font_table_bytes(face.font, tag('k', 'e', 'r', 'n')), pairs);
    if (!pairs.empty()) info |= GCP_USEKERNING;
    if (face.char_set == HEBREW_CHARSET || face.char_set == ARABIC_CHARSET) {
        info |= GCP_REORDER | GCP_GLYPHSHAPE | GCP_LIGATE | GCP_DIACRITIC | GCP_KASHIDA;
    }
    return info;
}

std::optional<CharacterPlacement> place_characters(GdiManager& mgr, Handle hdc,
                                                   const std::u16string& text, i32 max_extent,
                                                   u32 flags, usize limit, u32& error) {
    error = 0;
    const auto face = mgr.text_face(hdc);
    if (!face) { error = error_codes::ERROR_INVALID_PARAMETER; return std::nullopt; }
    const usize count = std::min(text.size(), limit);
    CharacterPlacement out;
    out.height = face->height;
    if (count == 0) return out;
    // Code points and their first unit.
    std::vector<u32> cps;
    std::vector<usize> first;
    for (usize i = 0; i < count;) {
        u32 cp = text[i];
        usize width = 1;
        if (cp >= 0xD800 && cp < 0xDC00 && i + 1 < count && text[i + 1] >= 0xDC00 && text[i + 1] < 0xE000) {
            cp = 0x10000 + ((cp - 0xD800) << 10) + (text[i + 1] - 0xDC00);
            width = 2;
        }
        if (needs_shaping(cp) && !(cp >= 0x0590 && cp <= 0x05FF && (flags & GCP_REORDER) == 0)) {
            static std::atomic_flag reported = ATOMIC_FLAG_INIT;
            report_once(reported, "combining marks, bidi reordering and complex-script shaping");
            error = error_codes::ERROR_NOT_SUPPORTED;
            return std::nullopt;
        }
        cps.push_back(cp);
        first.push_back(i);
        i += width;
    }
    if ((flags & (GCP_JUSTIFY | GCP_JUSTIFYIN)) != 0) {
        static std::atomic_flag reported = ATOMIC_FLAG_INIT;
        report_once(reported, "GCP_JUSTIFY / GCP_JUSTIFYIN (Uniscribe justification)");
        error = error_codes::ERROR_NOT_SUPPORTED;
        return std::nullopt;
    }
    auto glyphs = dwrite::glyph_indices(face->font, cps);
    if (!glyphs || glyphs->size() != cps.size()) { error = error_codes::ERROR_INVALID_PARAMETER; return std::nullopt; }
    GdiManager::TextLayout layout;
    if (!mgr.layout_text(*face, std::u16string_view(text.data(), count), 0, layout)) {
        error = error_codes::ERROR_INVALID_PARAMETER;
        return std::nullopt;
    }
    const auto space = dwrite::glyph_indices(face->font, {0x20u});
    const u16 space_glyph = space && !space->empty() ? (*space)[0] : 0;
    std::vector<i32> advance(cps.size());
    for (usize c = 0; c < cps.size(); ++c) {
        // Measured (tab_cr, missing_glyph, surrogate): a control character
        // or a character the selected face lacks becomes the face's space
        // glyph with no advance; GetCharacterPlacement does no font linking.
        if (cps[c] < 0x20 || (*glyphs)[c] == 0) {
            (*glyphs)[c] = space_glyph;
            advance[c] = 0;
        } else {
            advance[c] = layout.unit_advances[first[c]];
        }
    }
    // Measured: the face's kerning is applied whatever GCP_USEKERNING says
    // ("AVAToday": 10,10,10,9 where GetTextExtentPoint32 has 11,11,11,10), and
    // GetTextCharacterExtra is not (char_extra_2).
    std::vector<std::pair<u32, i16>> pairs;
    kern_pairs(font_table_bytes(face->font, tag('k', 'e', 'r', 'n')), pairs);
    std::sort(pairs.begin(), pairs.end());
    const auto kern = [&](u16 l, u16 r) -> i32 {
        const u32 key = (static_cast<u32>(l) << 16) | r;
        auto it = std::lower_bound(pairs.begin(), pairs.end(), std::make_pair(key, static_cast<i16>(-32768)));
        if (it == pairs.end() || it->first != key) return 0;
        return static_cast<i32>(std::lround(it->second * face->scale));
    };
    // GCP_MAXEXTENT (measured maxextent_40): a character fits when the width
    // so far, with kerning against it, plus its own unkerned advance stays
    // within nMaxExtent.
    usize fit = cps.size();
    i32 total = 0;
    for (usize c = 0; c < cps.size(); ++c) {
        const i32 pair = c > 0 && advance[c - 1] != 0 && advance[c] != 0
                             ? kern((*glyphs)[c - 1], (*glyphs)[c]) : 0;
        if ((flags & GCP_MAXEXTENT) != 0 && total + pair + advance[c] > max_extent) {
            fit = c;
            break;
        }
        if (c > 0) {
            advance[c - 1] += pair;
            total += pair;
        }
        total += advance[c];
    }
    out.fit_units = fit == cps.size() ? count : first[fit];
    out.width = total;
    out.glyphs.assign(glyphs->begin(), glyphs->begin() + static_cast<std::ptrdiff_t>(fit));
    out.dx.assign(advance.begin(), advance.begin() + static_cast<std::ptrdiff_t>(fit));
    i32 pen = 0;
    for (usize c = 0; c < fit; ++c) {
        const usize units = (c + 1 < cps.size() ? first[c + 1] : count) - first[c];
        for (usize u = 0; u < units; ++u) {
            out.order.push_back(static_cast<u32>(c));
            out.caret.push_back(pen);
        }
        pen += advance[c];
    }
    out.units = out.order.size();
    return out;
}

namespace {

// DWORD GetCharacterPlacement(HDC, LPCTSTR lpString, int nCount,
//     int nMaxExtent, LPGCP_RESULTS lpResults, DWORD dwFlags)
// Measured (both bitnesses unless noted):
//  * a bad DC, nCount <= 0 or a NULL string: 0 / ERROR_INVALID_PARAMETER;
//  * NULL lpResults: GetTextExtentPoint32's size of the run (no kerning);
//    x64 leaves the last error, x86 sets it to 0;
//  * lStructSize is not checked; the characters processed are the first
//    min(nCount, nGlyphs); nGlyphs 0 returns 0 with nothing written;
//  * lpOutString gets the processed characters without a terminator,
//    lpOrder each unit's glyph, lpDx each glyph's advance, lpCaretPos the
//    position before each unit, lpClass GCPCLASS_LATIN, lpGlyphs the glyph
//    indices; nGlyphs and nMaxFit become the number of units processed;
//    the last error is set to 0;
//  * GCP_MAXEXTENT stops before the first character that does not fit; when
//    none fits the return is 1 with nGlyphs and nMaxFit 0 and the arrays
//    untouched (maxextent_0);
//  * GCP_REORDER, GCP_LIGATE, GCP_CLASSIN, GCP_DIACRITIC, GCP_DISPLAYZWG and
//    the numeric flags change nothing for Latin text; Hebrew without
//    GCP_REORDER is laid out in logical order.
// Combining marks, bidi reordering, complex scripts and GCP_JUSTIFY need
// Uniscribe's shaping and justification, which Vitreo's GDI text engine does
// not have: those calls fail loudly (0, ERROR_NOT_SUPPORTED).
void get_character_placement(Marshaler& m, GdiManager& mgr, bool wide) {
    const auto hdc = static_cast<Handle>(m.arg(0));
    const GuestAddr str = m.arg_ptr(1);
    const i32 n = static_cast<i32>(m.arg32(2));
    const i32 max_extent = static_cast<i32>(m.arg32(3));
    const GuestAddr results = m.arg_ptr(4);
    const u32 flags = m.arg32(5);
    if (!mgr.has_dc(hdc) || n <= 0 || str == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0u);
        return;
    }
    std::u16string text;
    std::vector<u8> bytes;
    if (wide) {
        for (i32 i = 0; i < n; ++i) text.push_back(static_cast<char16_t>(m.read_u16(str + i * 2).value_or(0)));
    } else {
        bytes.resize(static_cast<usize>(n));
        if (m.memory().read_bytes(str, bytes.data(), bytes.size()).is_err()) {
            set_last_error(error_codes::ERROR_INVALID_PARAMETER);
            m.set_return(0u);
            return;
        }
        std::vector<u16> units(bytes.size());
        const auto r = codepage::multi_byte_to_wide(codepage::ansi_code_page(), 0, bytes.data(),
                                                    bytes.size(), units.data(), units.size());
        if (!r.ok() || r.count != bytes.size()) {
            // A DBCS lead byte would make the units differ from the bytes;
            // Vitreo's ANSI code pages have none.
            set_last_error(error_codes::ERROR_INVALID_PARAMETER);
            m.set_return(0u);
            return;
        }
        text.assign(units.begin(), units.end());
    }
    if (results == 0) {
        i32 w = 0, h = 0;
        if (!mgr.text_extent(hdc, text, w, h)) {
            set_last_error(error_codes::ERROR_INVALID_PARAMETER);
            m.set_return(0u);
            return;
        }
        if (!m.cpu_is_64bit()) set_last_error(0);
        m.set_return((static_cast<u32>(h & 0xFFFF) << 16) | static_cast<u32>(w & 0xFFFF));
        return;
    }
    const bool x64 = m.cpu_is_64bit();
    const u32 ptr = x64 ? 8 : 4;
    // GCP_RESULTS: DWORD lStructSize; then 6 pointers; UINT nGlyphs; int nMaxFit.
    const GuestAddr base = results + (x64 ? 8 : 4);
    const GuestAddr out_string = m.read_ptr(base).value_or(0);
    const GuestAddr order = m.read_ptr(base + ptr).value_or(0);
    const GuestAddr dx = m.read_ptr(base + ptr * 2).value_or(0);
    const GuestAddr caret = m.read_ptr(base + ptr * 3).value_or(0);
    const GuestAddr klass = m.read_ptr(base + ptr * 4).value_or(0);
    const GuestAddr glyph_out = m.read_ptr(base + ptr * 5).value_or(0);
    const GuestAddr n_glyphs_at = base + ptr * 6;
    const GuestAddr max_fit_at = n_glyphs_at + 4;
    const u32 n_glyphs = m.read_u32(n_glyphs_at).value_or(0);
    if (n_glyphs == 0) {
        set_last_error(0);
        m.set_return(0u);
        return;
    }
    u32 error = 0;
    const auto placed = place_characters(mgr, hdc, text, max_extent, flags, n_glyphs, error);
    if (!placed) {
        set_last_error(error);
        m.set_return(0u);
        return;
    }
    const CharacterPlacement& p = *placed;
    set_last_error(0);
    if (p.units == 0) {
        (void)m.write_u32(n_glyphs_at, 0);
        (void)m.write_u32(max_fit_at, 0);
        m.set_return(1u);
        return;
    }
    for (usize u = 0; u < p.units; ++u) {
        if (out_string != 0) {
            if (wide) (void)m.write_u16(out_string + u * 2, text[u]);
            else (void)m.write_u8(out_string + u, bytes[u]);
        }
        if (order != 0) (void)m.write_u32(order + u * 4, p.order[u]);
        if (caret != 0) (void)m.write_u32(caret + u * 4, static_cast<u32>(p.caret[u]));
        if (klass != 0) (void)m.write_u8(klass + u, GCPCLASS_LATIN);
    }
    for (usize g = 0; g < p.glyphs.size(); ++g) {
        if (dx != 0) (void)m.write_u32(dx + g * 4, static_cast<u32>(p.dx[g]));
        if (glyph_out != 0) (void)m.write_u16(glyph_out + g * 2, p.glyphs[g]);
    }
    (void)m.write_u32(n_glyphs_at, static_cast<u32>(p.units));
    (void)m.write_u32(max_fit_at, static_cast<u32>(p.fit_units));
    m.set_return((static_cast<u32>(p.height & 0xFFFF) << 16) | static_cast<u32>(p.width & 0xFFFF));
}

void gdi32_GetCharacterPlacementW(Marshaler& m, GdiManager& mgr) { get_character_placement(m, mgr, true); }
void gdi32_GetCharacterPlacementA(Marshaler& m, GdiManager& mgr) { get_character_placement(m, mgr, false); }

// DWORD GetFontLanguageInfo(HDC): GCP_ERROR for a bad DC, with
// ERROR_INVALID_HANDLE on x64 (x86 leaves the last error); success leaves it.
void gdi32_GetFontLanguageInfo(Marshaler& m, GdiManager& mgr) {
    const auto hdc = static_cast<Handle>(m.arg(0));
    if (!mgr.has_dc(hdc)) {
        if (m.cpu_is_64bit()) set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(GCP_ERROR);
        return;
    }
    const auto face = mgr.text_face(hdc);
    m.set_return(face ? font_language_info(*face) : 0u);
}

constexpr ExportRow<GdiManager> kCharPlacementExports[] = {
    row<GdiManager, gdi32_GetCharacterPlacementW>("GetCharacterPlacementW", 0, 24),
    row<GdiManager, gdi32_GetCharacterPlacementA>("GetCharacterPlacementA", 0, 24),
    row<GdiManager, gdi32_GetFontLanguageInfo>("GetFontLanguageInfo", 0, 4),
};

}  // namespace

void add_gdi32_char_placement_exports(DllExports& exports, GdiManager& mgr) {
    append_rows(exports, kCharPlacementExports, mgr);
}

}  // namespace vitreo::winapi::gdi32
