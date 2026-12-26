// SPDX-License-Identifier: LGPL-2.1-only
/// @file dwrite_gdi_metrics.cpp
/// @brief GDI-compatible measurement on IDWriteFontFace / IDWriteFontFace1,
///        the DWRITE_FONT_METRICS1 design fields, and
///        IDWriteFont / IDWriteFontFace3 GetInformationalStrings.
///
/// Contract: Learn IDWriteFontFace1::GetGdiCompatibleGlyphAdvances,
/// IDWriteFontFace::GetGdiCompatibleMetrics, IDWriteFontFace1::
/// GetGdiCompatibleMetrics, IDWriteFontFace1::GetMetrics, DWRITE_FONT_METRICS1,
/// IDWriteFont::GetInformationalStrings, DWRITE_INFORMATIONAL_STRING_ID; the
/// OpenType hdmx, VDMX, LTSH, head, OS/2 and name tables. What the pages leave
/// open is measured by tools/oracle_probe/dwrite_gdi_compatible_probe.cpp
/// (tests/oracle_data/dwrite_gdi_compatible.{x86,x64}.expected):
///  - Advances: the pixel size is round(emSize * pixelsPerDip * |m11|). The
///    GDI-classic width of a glyph at that size is its hdmx device width when
///    the font has an hdmx record for it, otherwise its linear width rounded
///    to whole pixels; the result is that width in design units,
///    round(px * unitsPerEm / ppem). A transform that rotates (m12 != 0)
///    returns the design advance unrounded. isSideways measures the advance
///    height the same way. A glyph past the font's count measures glyph 0;
///    a size that rounds to 0 pixels yields 0; a negative size or a
///    pixelsPerDip <= 0 is E_INVALIDARG.
///  - Font metrics: each field is round(design * size / unitsPerEm) pixels at
///    the unrounded size emSize * pixelsPerDip * |m22|, back in design units by
///    the same size; ascent and descent come from the VDMX 1:1 record for the
///    rounded size when there is one (yMax, -yMin). A size <= 0 is
///    E_INVALIDARG.
///  - Informational strings: the name-table records of the ID's name IDs, one
///    entry per language, Windows-platform records first.
///
/// Not reproducible without a TrueType instruction interpreter:
/// GDI-natural widths and classic widths of a size
/// below the glyph's LTSH threshold that has no hdmx record are hinted on
/// Windows; Vitreo uses the linear width rounded to whole pixels for them and
/// says so once on stderr.

#include "winapi/graphics/dwrite/dwrite_internal.hpp"

#include "winapi/graphics/dwrite/font_backend.hpp"
#include "winapi/core/marshaler.hpp"

#include <CoreFoundation/CoreFoundation.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace vitreo::winapi::inline dwrite {
namespace {

constexpr u32 tag(char a, char b, char c, char d) {
    return static_cast<u32>(static_cast<u8>(a)) | (static_cast<u32>(static_cast<u8>(b)) << 8) |
           (static_cast<u32>(static_cast<u8>(c)) << 16) | (static_cast<u32>(static_cast<u8>(d)) << 24);
}

u16 be16(const std::vector<u8>& t, usize at) {
    return at + 2 <= t.size() ? static_cast<u16>((t[at] << 8) | t[at + 1]) : 0;
}
i16 be16s(const std::vector<u8>& t, usize at) { return static_cast<i16>(be16(t, at)); }
u32 be32(const std::vector<u8>& t, usize at) {
    return at + 4 <= t.size() ? (static_cast<u32>(be16(t, at)) << 16) | be16(t, at + 2) : 0;
}

std::vector<u8> table(const MatchedFont& font, u32 open_type_tag) {
    auto data = dwrite::font_table(font, open_type_tag);
    return data ? std::move(*data) : std::vector<u8>{};
}

/// hdmx device width of @p glyph at @p ppem, if the font records that size.
std::optional<u32> hdmx_width(const std::vector<u8>& hdmx, u32 ppem, u16 glyph) {
    if (hdmx.size() < 8) return std::nullopt;
    const u16 records = be16(hdmx, 2);
    const u32 record_size = be32(hdmx, 4);
    for (u32 r = 0; r < records; ++r) {
        const usize at = 8 + static_cast<usize>(r) * record_size;
        if (at + 2 > hdmx.size()) break;
        if (hdmx[at] != ppem) continue;
        const usize width = at + 2 + glyph;
        if (glyph + 2u >= record_size || width >= hdmx.size()) return std::nullopt;
        return hdmx[width];
    }
    return std::nullopt;
}

/// Whether @p glyph scales linearly at @p ppem (LTSH yPels; no table means
/// no glyph is known to).
bool linear_at(const std::vector<u8>& ltsh, u32 ppem, u16 glyph) {
    if (ltsh.size() < 4 || 4u + glyph >= ltsh.size()) return false;
    const u8 threshold = ltsh[4 + glyph];
    return threshold != 0 && ppem >= threshold;
}

/// VDMX yMax / yMin for @p ppem from the first ratio that covers 1:1.
std::optional<std::pair<i32, i32>> vdmx_extent(const std::vector<u8>& vdmx, u32 ppem) {
    if (vdmx.size() < 6) return std::nullopt;
    const u16 ratios = be16(vdmx, 4);
    for (u16 r = 0; r < ratios; ++r) {
        const usize ratio = 6 + r * 4u;
        if (ratio + 4 > vdmx.size()) return std::nullopt;
        const u8 charset = vdmx[ratio], x = vdmx[ratio + 1], start = vdmx[ratio + 2], end = vdmx[ratio + 3];
        // The default ratio (all 0) or one whose [yStart/x, yEnd/x] range
        // contains 1:1.
        (void)charset;
        const bool covers = (x == 0 && start == 0 && end == 0) || (x != 0 && start <= x && x <= end);
        if (!covers) continue;
        const usize group = be16(vdmx, 6 + ratios * 4u + r * 2u);
        if (group + 4 > vdmx.size()) return std::nullopt;
        const u16 records = be16(vdmx, group);
        for (u16 i = 0; i < records; ++i) {
            const usize at = group + 4 + i * 6u;
            if (at + 6 > vdmx.size()) break;
            if (be16(vdmx, at) == ppem) return std::make_pair(static_cast<i32>(be16s(vdmx, at + 2)),
                                                             static_cast<i32>(be16s(vdmx, at + 4)));
        }
        return std::nullopt;
    }
    return std::nullopt;
}

void note_hinted_once(const char* what) {
    static std::atomic_flag warned = ATOMIC_FLAG_INIT;
    if (!warned.test_and_set()) {
        std::fprintf(stderr,
                     "[vitreo] UNIMPLEMENTED dwrite!%s: TrueType-hinted width (no hdmx record, below LTSH, or "
                     "GDI natural); the linear width rounded to whole pixels is reported\n",
                     what);
    }
}

i32 round_half_away(double v) { return static_cast<i32>(std::lround(v)); }

/// Read a DWRITE_MATRIX; nullopt when unreadable or not finite.
std::optional<std::array<float, 6>> read_matrix(Marshaler& m, GuestAddr address) {
    std::array<float, 6> matrix{1, 0, 0, 1, 0, 0};
    if (address == 0) return matrix;
    for (usize i = 0; i < 6; ++i) {
        const auto bits = m.read_u32(address + i * sizeof(u32));
        if (bits.is_err()) return std::nullopt;
        matrix[i] = float_from_bits(bits.value());
        if (!std::isfinite(matrix[i])) return std::nullopt;
    }
    return matrix;
}

struct DesignMetrics1 {
    FontMetrics base;
    std::array<i16, 4> glyph_box{};  // left, top, right, bottom
    std::array<i16, 8> script{};     // sub pos x,y size x,y; super pos x,y size x,y
    bool typographic{false};
};

DesignMetrics1 design_metrics1(const MatchedFont& font) {
    DesignMetrics1 d;
    d.base = font.metrics;
    const auto head = table(font, tag('h', 'e', 'a', 'd'));
    if (head.size() >= 44) {
        d.glyph_box = {be16s(head, 36), be16s(head, 42), be16s(head, 40), be16s(head, 38)};
    }
    const auto os2 = table(font, tag('O', 'S', '/', '2'));
    if (os2.size() >= 64) {
        // OS/2: ySubscriptXSize 10, YSize 12, XOffset 14, YOffset 16,
        // ySuperscriptXSize 18, YSize 20, XOffset 22, YOffset 24; fsSelection 62.
        // DWRITE_FONT_METRICS1 puts the subscript below the baseline: Y negated.
        d.script = {be16s(os2, 14), static_cast<i16>(-be16s(os2, 16)), be16s(os2, 10), be16s(os2, 12),
                    be16s(os2, 22), be16s(os2, 24), be16s(os2, 18), be16s(os2, 20)};
        d.typographic = (be16(os2, 62) & 0x80u) != 0;
    }
    return d;
}

}  // namespace

// HRESULT GetGdiCompatibleGlyphAdvances(FLOAT emSize, FLOAT pixelsPerDip,
//     const DWRITE_MATRIX* transform, BOOL useGdiNatural, BOOL isSideways,
//     UINT32 glyphCount, const UINT16* glyphIndices, INT32* glyphAdvances)
void DWriteManager::impl_FaceGetGdiCompatibleGlyphAdvances(Marshaler& m) {
    const auto face = m_objects.find(m.arg_ptr(0));
    const float em = read_float_argument(m, 1);
    const float ppd = read_float_argument(m, 2);
    const GuestAddr transform_address = m.arg_ptr(3);
    const bool natural = static_cast<u32>(m.arg(4)) != 0;
    const bool sideways = static_cast<u32>(m.arg(5)) != 0;
    const usize count = static_cast<usize>(static_cast<u32>(m.arg(6)));
    const GuestAddr glyphs_address = m.arg_ptr(7);
    const GuestAddr advances_address = m.arg_ptr(8);
    if (face == m_objects.end() || face->second.type != ObjectType::FontFace || !std::isfinite(em) || em < 0 ||
        !std::isfinite(ppd) || ppd <= 0 || count > 0x100000 ||
        (count != 0 && (glyphs_address == 0 || advances_address == 0))) {
        m.set_return(E_INVALIDARG);
        return;
    }
    const auto matrix = read_matrix(m, transform_address);
    if (!matrix) {
        m.set_return(E_INVALIDARG);
        return;
    }
    const MatchedFont& font = face->second.font;
    std::vector<u16> glyphs(count);
    for (usize i = 0; i < count; ++i) {
        const auto g = m.read_u16(glyphs_address + i * sizeof(u16));
        if (g.is_err()) {
            m.set_return(E_INVALIDARG);
            return;
        }
        glyphs[i] = g.value() < font.glyph_count ? g.value() : 0;
    }
    auto metrics = dwrite::glyph_metrics(font, glyphs);
    if (!metrics) {
        m.set_return(DWRITE_E_FILEFORMAT);
        return;
    }
    const u32 upem = font.metrics.design_units_per_em;
    const bool rotated = (*matrix)[1] != 0.0f;
    const double scale = static_cast<double>(em) * ppd *
                         std::fabs(sideways ? (*matrix)[3] : (*matrix)[0]);
    const u32 ppem = static_cast<u32>(std::max<long>(0, std::lround(scale)));
    const auto hdmx = (!natural && !sideways) ? table(font, tag('h', 'd', 'm', 'x')) : std::vector<u8>{};
    const auto ltsh = sideways ? std::vector<u8>{} : table(font, tag('L', 'T', 'S', 'H'));
    for (usize i = 0; i < count; ++i) {
        const u32 design = sideways ? (*metrics)[i].advance_height : (*metrics)[i].advance_width;
        i32 advance = 0;
        if (rotated) {
            advance = static_cast<i32>(design);
        } else if (ppem != 0 && upem != 0) {
            std::optional<u32> px = hdmx_width(hdmx, ppem, glyphs[i]);
            if (!px) {
                if (natural || !linear_at(ltsh, ppem, glyphs[i])) note_hinted_once("GetGdiCompatibleGlyphAdvances");
                px = static_cast<u32>(round_half_away(static_cast<double>(design) * ppem / upem));
            }
            advance = round_half_away(static_cast<double>(*px) * upem / ppem);
        }
        if (m.write_u32(advances_address + i * sizeof(u32), static_cast<u32>(advance)).is_err()) {
            m.set_return(E_POINTER);
            return;
        }
    }
    m.set_return(S_OK);
}

// HRESULT GetGdiCompatibleMetrics(FLOAT emSize, FLOAT pixelsPerDip,
//     const DWRITE_MATRIX* transform, DWRITE_FONT_METRICS[1]* fontFaceMetrics)
void DWriteManager::gdi_compatible_metrics(Marshaler& m, bool metrics1) {
    const auto face = m_objects.find(m.arg_ptr(0));
    const float em = read_float_argument(m, 1);
    const float ppd = read_float_argument(m, 2);
    const GuestAddr transform_address = m.arg_ptr(3);
    const GuestAddr out = m.arg_ptr(4);
    if (out == 0) {
        m.set_return(E_POINTER);
        return;
    }
    const auto matrix = read_matrix(m, transform_address);
    if (face == m_objects.end() || face->second.type != ObjectType::FontFace || !std::isfinite(em) ||
        em <= 0 || !std::isfinite(ppd) || ppd <= 0 || !matrix) {
        m.set_return(E_INVALIDARG);
        return;
    }
    const MatchedFont& font = face->second.font;
    const DesignMetrics1 d = design_metrics1(font);
    const double upem = d.base.design_units_per_em;
    const double y_scale = std::hypot((*matrix)[2], (*matrix)[3]);
    const double size = static_cast<double>(em) * ppd * y_scale;
    const auto snap = [&](double design) -> i16 {
        if (size <= 0 || upem <= 0) return 0;
        const double px = static_cast<double>(round_half_away(design * size / upem));
        return static_cast<i16>(round_half_away(px * upem / size));
    };
    u16 ascent = static_cast<u16>(snap(d.base.ascent));
    u16 descent = static_cast<u16>(snap(d.base.descent));
    const u32 ppem = static_cast<u32>(std::max<long>(0, std::lround(size)));
    if (const auto extent = vdmx_extent(table(font, tag('V', 'D', 'M', 'X')), ppem); extent && size > 0) {
        ascent = static_cast<u16>(round_half_away(extent->first * upem / size));
        descent = static_cast<u16>(round_half_away(-extent->second * upem / size));
    }
    const std::array<u16, 10> fields{
        d.base.design_units_per_em,
        ascent,
        descent,
        static_cast<u16>(snap(d.base.line_gap)),
        static_cast<u16>(snap(d.base.cap_height)),
        static_cast<u16>(snap(d.base.x_height)),
        static_cast<u16>(snap(d.base.underline_position)),
        static_cast<u16>(snap(d.base.underline_thickness)),
        static_cast<u16>(snap(d.base.strikethrough_position)),
        static_cast<u16>(snap(d.base.strikethrough_thickness)),
    };
    for (usize i = 0; i < fields.size(); ++i) {
        if (m.write_u16(out + i * sizeof(u16), fields[i]).is_err()) {
            m.set_return(E_POINTER);
            return;
        }
    }
    if (metrics1) {
        GuestAddr at = out + fields.size() * sizeof(u16);
        for (const i16 v : d.glyph_box) {
            (void)m.write_u16(at, static_cast<u16>(snap(v)));
            at += sizeof(u16);
        }
        for (const i16 v : d.script) {
            (void)m.write_u16(at, static_cast<u16>(snap(v)));
            at += sizeof(u16);
        }
        (void)m.write_u32(at, d.typographic ? 1u : 0u);
    }
    m.set_return(S_OK);
}

void DWriteManager::impl_FaceGetGdiCompatibleMetrics(Marshaler& m) { gdi_compatible_metrics(m, false); }
void DWriteManager::impl_FaceGetGdiCompatibleMetrics1(Marshaler& m) { gdi_compatible_metrics(m, true); }

// void IDWriteFontFace1::GetMetrics(DWRITE_FONT_METRICS1*): the design values.
void DWriteManager::impl_FaceGetMetrics1(Marshaler& m) {
    impl_FaceGetMetrics(m);
    const auto face = m_objects.find(m.arg_ptr(0));
    const GuestAddr out = m.arg_ptr(1);
    if (out == 0 || face == m_objects.end() || face->second.type != ObjectType::FontFace) return;
    const DesignMetrics1 d = design_metrics1(face->second.font);
    GuestAddr at = out + 10 * sizeof(u16);
    for (const i16 v : d.glyph_box) {
        (void)m.write_u16(at, static_cast<u16>(v));
        at += sizeof(u16);
    }
    for (const i16 v : d.script) {
        (void)m.write_u16(at, static_cast<u16>(v));
        at += sizeof(u16);
    }
    (void)m.write_u32(at, d.typographic ? 1u : 0u);
}

// ---- informational strings ---------------------------------------------------

namespace {

/// The name IDs DWRITE_INFORMATIONAL_STRING_ID @p id reads (dwrite.h order).
std::vector<u16> name_ids_for(u32 id) {
    switch (id) {
    case 1: return {0};    // COPYRIGHT_NOTICE
    case 2: return {5};    // VERSION_STRINGS
    case 3: return {7};    // TRADEMARK
    case 4: return {8};    // MANUFACTURER
    case 5: return {9};    // DESIGNER
    case 6: return {12};   // DESIGNER_URL
    case 7: return {10};   // DESCRIPTION
    case 8: return {11};   // FONT_VENDOR_URL
    case 9: return {13};   // LICENSE_DESCRIPTION
    case 10: return {14};  // LICENSE_INFO_URL
    case 11: return {1};   // WIN32_FAMILY_NAMES
    case 12: return {2};   // WIN32_SUBFAMILY_NAMES
    case 13: return {16};  // TYPOGRAPHIC_FAMILY_NAMES
    case 14: return {17};  // TYPOGRAPHIC_SUBFAMILY_NAMES
    case 15: return {19};  // SAMPLE_TEXT
    case 16: return {4};   // FULL_NAME
    case 17: return {6};   // POSTSCRIPT_NAME
    case 18: return {20};  // POSTSCRIPT_CID_NAME
    case 19: return {21};  // WEIGHT_STRETCH_STYLE_FAMILY_NAME
    default: return {};
    }
}

/// A Windows LCID as the lower-case BCP 47 name DirectWrite reports.
std::u16string locale_for_lcid(u16 lcid) {
    if (lcid == 0x0409) return u"en-us";
    std::u16string out;
    CFStringRef identifier = CFLocaleCreateLocaleIdentifierFromWindowsLocaleCode(kCFAllocatorDefault, lcid);
    if (identifier != nullptr) {
        const CFIndex length = CFStringGetLength(identifier);
        for (CFIndex i = 0; i < length; ++i) {
            char16_t c = CFStringGetCharacterAtIndex(identifier, i);
            if (c == u'_') c = u'-';
            if (c >= u'A' && c <= u'Z') c = static_cast<char16_t>(c + 32);
            out.push_back(c);
        }
        CFRelease(identifier);
    }
    return out;
}

/// The name-table strings for @p name_id: Windows Unicode records by
/// language, or a Macintosh Roman English record when the font has none.
std::vector<std::pair<std::u16string, std::u16string>> name_strings(const std::vector<u8>& name, u16 name_id) {
    std::vector<std::pair<std::u16string, std::u16string>> out;
    if (name.size() < 6) return out;
    const u16 count = be16(name, 2);
    const usize storage = be16(name, 4);
    for (u16 i = 0; i < count; ++i) {
        const usize at = 6 + i * 12u;
        if (at + 12 > name.size()) break;
        const u16 platform = be16(name, at), encoding = be16(name, at + 2), language = be16(name, at + 4);
        if (be16(name, at + 6) != name_id || platform != 3 || (encoding != 1 && encoding != 10)) continue;
        const usize length = be16(name, at + 8), offset = storage + be16(name, at + 10);
        if (offset + length > name.size()) continue;
        std::u16string value;
        for (usize b = 0; b + 1 < length; b += 2) value.push_back(static_cast<char16_t>(be16(name, offset + b)));
        const std::u16string locale = locale_for_lcid(language);
        if (locale.empty()) continue;
        if (std::none_of(out.begin(), out.end(), [&](const auto& e) { return e.first == locale; }))
            out.emplace_back(locale, std::move(value));
    }
    if (out.empty()) {
        for (u16 i = 0; i < count; ++i) {
            const usize at = 6 + i * 12u;
            if (at + 12 > name.size()) break;
            if (be16(name, at + 6) != name_id || be16(name, at) != 1 || be16(name, at + 2) != 0 ||
                be16(name, at + 4) != 0)
                continue;
            const usize length = be16(name, at + 8), offset = storage + be16(name, at + 10);
            if (offset + length > name.size()) continue;
            std::u16string value;
            for (usize b = 0; b < length; ++b) value.push_back(static_cast<char16_t>(name[offset + b]));
            out.emplace_back(u"en-us", std::move(value));
            break;
        }
    }
    return out;
}

}  // namespace

// HRESULT GetInformationalStrings(DWRITE_INFORMATIONAL_STRING_ID id,
//     IDWriteLocalizedStrings** strings, BOOL* exists) -- IDWriteFont slot 9
// and IDWriteFontFace3; both report the same font's name table.
void DWriteManager::informational_strings(Marshaler& m, ObjectType owner) {
    const auto object = m_objects.find(m.arg_ptr(0));
    const u32 id = static_cast<u32>(m.arg(1));
    const GuestAddr strings_out = m.arg_ptr(2);
    const GuestAddr exists_out = m.arg_ptr(3);
    if (strings_out == 0 || exists_out == 0) {
        m.set_return(E_POINTER);
        return;
    }
    if (m.write_ptr(strings_out, 0).is_err() || m.write_u32(exists_out, 0).is_err()) {
        m.set_return(E_POINTER);
        return;
    }
    if (object == m_objects.end() || object->second.type != owner) {
        m.set_return(E_INVALIDARG);
        return;
    }
    std::vector<std::pair<std::u16string, std::u16string>> entries;
    const auto name = table(object->second.font, tag('n', 'a', 'm', 'e'));
    for (const u16 name_id : name_ids_for(id)) {
        auto found = name_strings(name, name_id);
        entries.insert(entries.end(), found.begin(), found.end());
    }
    if (entries.empty()) {
        m.set_return(S_OK);
        return;
    }
    const GuestAddr strings = create_object(ObjectType::LocalizedStrings, object->second.family_index);
    if (strings == 0) {
        m.set_return(E_OUTOFMEMORY);
        return;
    }
    auto& created = m_objects.at(strings);
    created.localized_value = entries.front().second;
    created.localized_entries = std::move(entries);
    if (m.write_ptr(strings_out, strings).is_err() || m.write_u32(exists_out, 1).is_err()) {
        m_objects.erase(strings);
        m.set_return(E_POINTER);
        return;
    }
    m.set_return(S_OK);
}

std::vector<std::pair<std::u16string, std::u16string>> DWriteManager::name_entries(const dwrite::MatchedFont& font,
                                                                                    u16 name_id) {
    return name_strings(table(font, tag('n', 'a', 'm', 'e')), name_id);
}

void DWriteManager::impl_FontGetInformationalStrings(Marshaler& m) { informational_strings(m, ObjectType::Font); }
void DWriteManager::impl_FaceGetInformationalStrings(Marshaler& m) {
    informational_strings(m, ObjectType::FontFace);
}

}  // namespace vitreo::winapi::dwrite
