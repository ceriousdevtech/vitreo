// SPDX-License-Identifier: LGPL-2.1-only

/// @file lcmap.cpp
/// @brief LCMapString(A/W/Ex): case, kana, width and Chinese mappings, sort
///        keys, LCMAP_HASH and LCMAP_SORTHANDLE, plus the locale / handle /
///        version helpers the NLS sort exports share.
///
/// Contract: Microsoft Learn LCMapStringEx, measured on winoracle in
/// tools/oracle_probe/nls_sort_probe{,2,3}.expected (MAP / MAPERR / MAPBIT /
/// KEYERR / HASH / HANDLE rows). Case mappings are Unicode's
/// simple mappings (host ICU); sort keys come from nls_sort.cpp.

#include "winapi/kernel32/locale/lcmap.hpp"

#include "winapi/kernel32/locale/nls_api_internal.hpp"
#include "winapi/kernel32/locale/nls_locale_db.hpp"
#include "winapi/kernel32/locale/nls_sort.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/nls/codepage_convert.hpp"
#include "core/memory/guest_memory.hpp"

#include <CoreFoundation/CoreFoundation.h>

#include <algorithm>
#include <cstring>
#include <map>
#include <utility>
#include <vector>

namespace vitreo::winapi::inline kernel32 {
namespace {

constexpr u32 LCMAP_LOWERCASE = 0x00000100;
constexpr u32 LCMAP_UPPERCASE = 0x00000200;
constexpr u32 LCMAP_TITLECASE = 0x00000300;
constexpr u32 LCMAP_SORTKEY = 0x00000400;
constexpr u32 LCMAP_BYTEREV = 0x00000800;
constexpr u32 LCMAP_HASH = 0x00040000;
constexpr u32 LCMAP_HIRAGANA = 0x00100000;
constexpr u32 LCMAP_KATAKANA = 0x00200000;
constexpr u32 LCMAP_HALFWIDTH = 0x00400000;
constexpr u32 LCMAP_FULLWIDTH = 0x00800000;
constexpr u32 LCMAP_LINGUISTIC_CASING = 0x01000000;
constexpr u32 LCMAP_SIMPLIFIED_CHINESE = 0x02000000;
constexpr u32 LCMAP_TRADITIONAL_CHINESE = 0x04000000;
constexpr u32 LCMAP_SORTHANDLE = 0x20000000;
constexpr u32 LOCALE_USE_CP_ACP = 0x40000000;
constexpr u32 NORM_IGNORENONSPACE = 0x00000002;
constexpr u32 NORM_IGNORESYMBOLS = 0x00000004;

constexpr u32 kCaseBits = LCMAP_LOWERCASE | LCMAP_UPPERCASE;
constexpr u32 kKanaBits = LCMAP_HIRAGANA | LCMAP_KATAKANA;
constexpr u32 kWidthBits = LCMAP_HALFWIDTH | LCMAP_FULLWIDTH;
constexpr u32 kChineseBits = LCMAP_SIMPLIFIED_CHINESE | LCMAP_TRADITIONAL_CHINESE;
constexpr u32 kStripBits = NORM_IGNORENONSPACE | NORM_IGNORESYMBOLS;

/// The comparison flags LCMAP_SORTKEY and LCMAP_HASH accept beside
/// themselves (nls_sort_probe2 MAPBIT 400, nls_sort_probe3 HASHBIT):
/// NORM_IGNORECASE / NONSPACE / SYMBOLS, SORT_DIGITSASNUMBERS,
/// LINGUISTIC_IGNORECASE / IGNOREDIACRITIC, SORT_STRINGSORT,
/// NORM_IGNOREKANATYPE / WIDTH, NORM_LINGUISTIC_CASING, 0x10000000 and
/// LOCALE_USE_CP_ACP (both accepted without effect).
constexpr u32 kKeyModifiers = 0x1 | 0x2 | 0x4 | 0x8 | 0x10 | 0x20 | 0x1000 | 0x10000 | 0x20000 | 0x08000000 |
                              0x10000000 | LOCALE_USE_CP_ACP;
/// The bits that change a sort key (the rest are accepted no-ops).
constexpr u32 kKeyEffective = 0x1 | 0x2 | 0x4 | 0x8 | 0x10 | 0x20 | 0x1000 | 0x10000 | 0x20000 | 0x08000000;

// ICU (libicucore). Values from unicode/uchar.h and unicode/unorm2.h.
using UChar32 = i32;
using UErrorCode = i32;
struct UNormalizer2;
constexpr i32 U_LOWERCASE_LETTER = 2;
constexpr i32 U_NON_SPACING_MARK = 6;
constexpr i32 U_ENCLOSING_MARK = 7;
constexpr i32 kDecompositionType = 0x1003;  // UCHAR_DECOMPOSITION_TYPE
constexpr i32 kDtNarrow = 10;               // U_DT_NARROW
constexpr i32 kDtWide = 17;                 // U_DT_WIDE
extern "C" {
UChar32 u_tolower(UChar32 c);
UChar32 u_toupper(UChar32 c);
UChar32 u_totitle(UChar32 c);
i8 u_charType(UChar32 c);
const UNormalizer2* unorm2_getNFDInstance(UErrorCode* status);
const UNormalizer2* unorm2_getNFKDInstance(UErrorCode* status);
i32 unorm2_getDecomposition(const UNormalizer2* norm2, UChar32 c, char16_t* decomposition, i32 capacity,
                            UErrorCode* status);
i32 u_getIntPropertyValue(UChar32 c, i32 which);
const UNormalizer2* unorm2_getNFCInstance(UErrorCode* status);
i32 unorm2_normalize(const UNormalizer2* norm2, const char16_t* src, i32 length, char16_t* dest, i32 capacity,
                     UErrorCode* status);
}

// ---------------------------------------------------------------------------
// UTF-16 helpers
// ---------------------------------------------------------------------------

std::vector<u32> to_code_points(std::u16string_view s) {
    std::vector<u32> out;
    for (usize i = 0; i < s.size(); ++i) {
        const u16 c = s[i];
        if (c >= 0xd800 && c <= 0xdbff && i + 1 < s.size() && s[i + 1] >= 0xdc00 && s[i + 1] <= 0xdfff) {
            out.push_back(0x10000u + ((static_cast<u32>(c) - 0xd800u) << 10) + (static_cast<u32>(s[i + 1]) - 0xdc00u));
            ++i;
        } else {
            out.push_back(c);
        }
    }
    return out;
}

void append_cp(std::u16string& out, u32 cp) {
    if (cp >= 0x10000) {
        out.push_back(static_cast<char16_t>(0xd800 + ((cp - 0x10000) >> 10)));
        out.push_back(static_cast<char16_t>(0xdc00 + ((cp - 0x10000) & 0x3ff)));
    } else {
        out.push_back(static_cast<char16_t>(cp));
    }
}

std::u16string normalize(const UNormalizer2* n, std::u16string_view s) {
    if (!n || s.empty()) return std::u16string(s);
    std::u16string out(s.size() * 4 + 8, u'\0');
    UErrorCode st = 0;
    const i32 len = unorm2_normalize(n, s.data(), static_cast<i32>(s.size()), out.data(),
                                     static_cast<i32>(out.size()), &st);
    if (st > 0 || len < 0) return std::u16string(s);
    out.resize(static_cast<usize>(len));
    return out;
}

// ---------------------------------------------------------------------------
// Case mapping (nls_sort_probe MAP rows 100/200/300 and | LCMAP_LINGUISTIC_CASING)
// ---------------------------------------------------------------------------
// Without LCMAP_LINGUISTIC_CASING Windows applies a simple case mapping only
// when it round-trips (i <-> I, but U+0130 stays under lowercase, U+0131 and
// final sigma stay under uppercase, the titlecase digraph U+01C5 stays under
// both). With it, the simple mappings apply as they are, plus the Turkic
// dotted/dotless i rules for tr and az.

u32 lower_cp(u32 cp, bool linguistic, bool turkic) {
    if (linguistic) {
        if (turkic && cp == 0x49) return 0x131;
        if (turkic && cp == 0x130) return 0x69;
        return static_cast<u32>(u_tolower(static_cast<UChar32>(cp)));
    }
    const u32 m = static_cast<u32>(u_tolower(static_cast<UChar32>(cp)));
    return m != cp && static_cast<u32>(u_toupper(static_cast<UChar32>(m))) == cp ? m : cp;
}

u32 upper_cp(u32 cp, bool linguistic, bool turkic) {
    if (linguistic) {
        if (turkic && cp == 0x69) return 0x130;
        return static_cast<u32>(u_toupper(static_cast<UChar32>(cp)));
    }
    const u32 m = static_cast<u32>(u_toupper(static_cast<UChar32>(cp)));
    return m != cp && static_cast<u32>(u_tolower(static_cast<UChar32>(m))) == cp ? m : cp;
}

u32 title_cp(u32 cp, bool linguistic, bool turkic) {
    if (linguistic) {
        if (turkic && cp == 0x69) return 0x130;
        return static_cast<u32>(u_totitle(static_cast<UChar32>(cp)));
    }
    const u32 m = static_cast<u32>(u_totitle(static_cast<UChar32>(cp)));
    return m != cp && static_cast<u32>(u_tolower(static_cast<UChar32>(m))) == cp ? m : cp;
}

/// A character that continues a word for LCMAP_TITLECASE: letters, marks,
/// numbers and the apostrophe (o'neil stays one word; x-ray is two:
/// nls_sort_probe MAP 0 300 2).
bool word_char(u32 cp) {
    if (cp == 0x27 || cp == 0x2019) return true;
    const i32 gc = u_charType(static_cast<UChar32>(cp));
    return gc >= 1 && gc <= 11;  // Lu Ll Lt Lm Lo Mn Me Mc Nd Nl No
}

/// LCMAP_TITLECASE: each word that has a lowercase letter gets its first
/// character titlecased and the rest lowercased; a word without lowercase
/// letters (MCDONALD, ΣΑΣ) is left as it is.
std::u16string title_case(std::u16string_view s, bool linguistic, bool turkic) {
    const auto cps = to_code_points(s);
    std::u16string out;
    usize i = 0;
    while (i < cps.size()) {
        if (!word_char(cps[i])) {
            append_cp(out, cps[i++]);
            continue;
        }
        usize j = i;
        bool has_lower = false;
        while (j < cps.size() && word_char(cps[j])) {
            has_lower = has_lower || u_charType(static_cast<UChar32>(cps[j])) == U_LOWERCASE_LETTER;
            ++j;
        }
        for (usize k = i; k < j; ++k) {
            if (!has_lower) append_cp(out, cps[k]);
            else if (k == i) append_cp(out, title_cp(cps[k], linguistic, turkic));
            else append_cp(out, lower_cp(cps[k], linguistic, turkic));
        }
        i = j;
    }
    return out;
}

std::u16string map_case(std::u16string_view s, u32 flags, bool turkic) {
    const bool ling = (flags & LCMAP_LINGUISTIC_CASING) != 0;
    const u32 c = flags & kCaseBits;
    if (c == LCMAP_TITLECASE) return title_case(s, ling, turkic);
    std::u16string out;
    for (u32 cp : to_code_points(s)) {
        append_cp(out, c == LCMAP_UPPERCASE ? upper_cp(cp, ling, turkic) : lower_cp(cp, ling, turkic));
    }
    return out;
}

/// NORM_IGNORENONSPACE: the string without its nonspacing marks (canonical
/// decomposition, marks dropped, recomposed). NORM_IGNORESYMBOLS: without
/// the characters NORM_IGNORESYMBOLS ignores in a comparison.
std::u16string strip(std::u16string_view s, u32 flags) {
    std::u16string cur(s);
    if (flags & NORM_IGNORENONSPACE) {
        UErrorCode st = 0;
        const std::u16string d = normalize(unorm2_getNFDInstance(&st), cur);
        std::u16string kept;
        for (u32 cp : to_code_points(d)) {
            const i32 gc = u_charType(static_cast<UChar32>(cp));
            if (gc == U_NON_SPACING_MARK || gc == U_ENCLOSING_MARK) continue;
            append_cp(kept, cp);
        }
        st = 0;
        cur = normalize(unorm2_getNFCInstance(&st), kept);
    }
    if (flags & NORM_IGNORESYMBOLS) {
        std::u16string kept;
        for (u32 cp : to_code_points(cur)) {
            if (!nls_is_symbol(cp)) append_cp(kept, cp);
        }
        cur = std::move(kept);
    }
    return cur;
}

/// LCMAP_HIRAGANA / LCMAP_KATAKANA: the fullwidth kana blocks map onto each
/// other (U+3041-3096 <-> U+30A1-30F6, iteration marks U+309D/E <-> U+30FD/E);
/// halfwidth katakana and the katakana without a hiragana form are kept
/// (nls_sort_probe MAP 100000 / 200000 / 500000).
std::u16string map_kana(std::u16string_view s, bool to_hiragana) {
    std::u16string out(s);
    for (char16_t& c : out) {
        if (to_hiragana && ((c >= 0x30a1 && c <= 0x30f6) || c == 0x30fd || c == 0x30fe)) c = static_cast<char16_t>(c - 0x60);
        else if (!to_hiragana && ((c >= 0x3041 && c <= 0x3096) || c == 0x309d || c == 0x309e)) c = static_cast<char16_t>(c + 0x60);
    }
    return out;
}

/// The <wide> and <narrow> compatibility forms by their base character,
/// from the Unicode decompositions of U+3000 and the Halfwidth and Fullwidth
/// Forms block.
struct WidthForms {
    std::map<u32, u32> wide, narrow;   // base -> form
    std::map<u32, u32> base;           // form -> base
};

const WidthForms& width_forms() {
    static const WidthForms forms = [] {
        WidthForms f;
        UErrorCode st = 0;
        const UNormalizer2* nfkd = unorm2_getNFKDInstance(&st);
        for (u32 cp = 0x3000; cp <= 0xffee; cp = cp == 0x3000 ? 0xff01 : cp + 1) {
            const i32 dt = u_getIntPropertyValue(static_cast<UChar32>(cp), kDecompositionType);
            if (dt != kDtWide && dt != kDtNarrow) continue;
            char16_t buf[8];
            st = 0;
            const i32 n = unorm2_getDecomposition(nfkd, static_cast<UChar32>(cp), buf, 8, &st);
            if (n != 1 || st > 0) continue;
            (dt == kDtWide ? f.wide : f.narrow)[buf[0]] = cp;
            f.base[cp] = buf[0];
        }
        return f;
    }();
    return forms;
}

/// LCMAP_FULLWIDTH: canonical composition, halfwidth forms to their base,
/// bases to their fullwidth form, then composition again (ﾊﾟ -> パ,
/// e + U+0301 -> é: MAPERR fullwidth_compose, MAP 800000 b). LCMAP_HALFWIDTH: fullwidth forms to
/// their base and bases to their halfwidth form, voiced kana split first
/// (パ -> ﾊﾟ: MAPERR halfwidth_expand_*); other text is not normalized.
std::u16string map_width(std::u16string_view s, bool to_full) {
    const WidthForms& f = width_forms();
    std::u16string out;
    UErrorCode st = 0;
    if (to_full) {
        const std::u16string composed = normalize(unorm2_getNFCInstance(&st), s);
        for (u32 cp : to_code_points(composed)) {
            u32 b = cp;
            if (auto it = f.base.find(cp); it != f.base.end() && f.narrow.count(it->second) && f.narrow.at(it->second) == cp) {
                b = it->second;
            }
            if (auto it = f.wide.find(b); it != f.wide.end()) b = it->second;
            append_cp(out, b);
        }
        return normalize(unorm2_getNFCInstance(&st), out);
    }
    const UNormalizer2* nfd = unorm2_getNFDInstance(&st);
    for (u32 cp : to_code_points(s)) {
        std::vector<u32> parts{cp};
        if (cp >= 0x30a0 && cp <= 0x30ff) {  // voiced katakana only (ゔ stays: MAP 0 400000 4)
            const std::u16string one(1, static_cast<char16_t>(cp));
            const std::u16string d = normalize(nfd, one);
            if (d.size() == 2 && (d[1] == 0x3099 || d[1] == 0x309a)) parts = {d[0], d[1]};
        }
        for (u32 p : parts) {
            u32 b = p;
            if (auto it = f.base.find(p); it != f.base.end() && f.wide.count(it->second) && f.wide.at(it->second) == p) {
                b = it->second;
            }
            if (auto it = f.narrow.find(b); it != f.narrow.end()) b = it->second;
            append_cp(out, b);
        }
    }
    return out;
}

/// LCMAP_SIMPLIFIED_CHINESE / LCMAP_TRADITIONAL_CHINESE: the CLDR
/// Hant-Hans transliteration (ICU, through CFString).
std::u16string map_chinese(std::u16string_view s, bool to_simplified) {
    CFMutableStringRef ms = CFStringCreateMutable(kCFAllocatorDefault, 0);
    if (!ms) return std::u16string(s);
    if (!s.empty()) {
        CFStringAppendCharacters(ms, reinterpret_cast<const UniChar*>(s.data()), static_cast<CFIndex>(s.size()));
    }
    (void)CFStringTransform(ms, nullptr, to_simplified ? CFSTR("Traditional-Simplified") : CFSTR("Simplified-Traditional"),
                            false);
    const CFIndex n = CFStringGetLength(ms);
    std::u16string out(static_cast<usize>(n), u'\0');
    if (n > 0) CFStringGetCharacters(ms, CFRangeMake(0, n), reinterpret_cast<UniChar*>(out.data()));
    CFRelease(ms);
    return out;
}

std::u16string map_string(const NlsSort& sort, std::u16string_view s, u32 flags) {
    std::u16string cur(s);
    if (flags & kStripBits) cur = strip(cur, flags);
    if (flags & kCaseBits) cur = map_case(cur, flags, nls_sort_turkic(sort));
    // A fullwidth conversion runs before the kana one (ｱ -> ア -> あ), a
    // halfwidth one after it (ア -> あ stays あ): MAP 900000 / 500000.
    if (flags & LCMAP_FULLWIDTH) cur = map_width(cur, true);
    if (flags & kKanaBits) cur = map_kana(cur, (flags & LCMAP_HIRAGANA) != 0);
    if (flags & LCMAP_HALFWIDTH) cur = map_width(cur, false);
    if (flags & kChineseBits) cur = map_chinese(cur, (flags & LCMAP_SIMPLIFIED_CHINESE) != 0);
    if (flags & LCMAP_BYTEREV) {
        for (char16_t& c : cur) c = static_cast<char16_t>((c << 8) | (c >> 8));
    }
    return cur;
}

void fail(u32 error) { set_last_error(error); }

}  // namespace

// ---------------------------------------------------------------------------
// Flag rules (nls_sort_probe2 MAPBIT / LCMWBIT / LCMABIT, nls_sort_probe3 HASHBIT)
// ---------------------------------------------------------------------------

u32 lcmap_flags_error(u32 flags, bool ansi) {
    using namespace error_codes;
    // NORM_IGNORECASE together with LINGUISTIC_IGNORECASE is refused
    // (nls_sort_probe KEY / CMPERR flag set 0x11).
    constexpr u32 kBothIgnoreCase = 0x11;
    if (flags & LCMAP_SORTKEY) {
        if ((flags & kBothIgnoreCase) == kBothIgnoreCase) return ERROR_INVALID_FLAGS;
        return (flags & ~(kKeyModifiers | LCMAP_SORTKEY | LCMAP_BYTEREV)) ? ERROR_INVALID_FLAGS : 0;
    }
    if (flags & (LCMAP_HASH | LCMAP_SORTHANDLE)) return 0;  // lcmap_wide checks these with their buffers
    constexpr u32 allowed = kStripBits | kCaseBits | LCMAP_BYTEREV | kKanaBits | kWidthBits | kChineseBits |
                            LCMAP_LINGUISTIC_CASING | LOCALE_USE_CP_ACP;
    if (flags & ~allowed) return ERROR_INVALID_FLAGS;
    if ((flags & (kStripBits | kCaseBits | LCMAP_BYTEREV | kKanaBits | kWidthBits | kChineseBits)) == 0) {
        return ERROR_INVALID_FLAGS;
    }
    if ((flags & kStripBits) && (flags & (kCaseBits | kKanaBits | kWidthBits | kChineseBits | LCMAP_LINGUISTIC_CASING))) {
        return ERROR_INVALID_FLAGS;
    }
    if ((flags & kKanaBits) == kKanaBits || (flags & kWidthBits) == kWidthBits ||
        (flags & kChineseBits) == kChineseBits) {
        return ERROR_INVALID_FLAGS;
    }
    if ((flags & kChineseBits) && (flags & (kKanaBits | kWidthBits))) {
        return ERROR_INVALID_FLAGS;
    }
    if ((flags & LCMAP_LINGUISTIC_CASING) && !(flags & kCaseBits)) return ERROR_INVALID_FLAGS;
    // The A export has no LCMAP_TITLECASE (LCMABIT 200 with LCMAP_LOWERCASE).
    if (ansi && (flags & kCaseBits) == LCMAP_TITLECASE) return ERROR_INVALID_FLAGS;
    return 0;
}

// ---------------------------------------------------------------------------
// Shared helpers
// ---------------------------------------------------------------------------

const NlsSort& nls_user_sort() {
    const auto rec = nls_locale_record(nls_user_default().name);
    return rec ? nls_sort_of(*rec) : nls_sort_named(u"en-US");
}

const NlsSort* nls_lcid_sort(u32 lcid) {
    const auto rec = nls_locale_record_lcid(lcid);
    return rec ? &nls_sort_of(*rec) : nullptr;
}

const NlsSort* nls_ex_sort(Marshaler& m, GuestAddr locale_name, u64 sort_handle, u32* error) {
    *error = 0;
    if (sort_handle != 0) {
        const NlsSort* s = locale_name == 0 ? nls_sort_from_handle(sort_handle) : nullptr;
        if (!s) *error = error_codes::ERROR_INVALID_PARAMETER;
        return s;
    }
    if (locale_name == 0) return &nls_user_sort();
    const auto name = nls_read_w(m, locale_name, -1);
    if (!name || name->size() >= 85) {
        *error = error_codes::ERROR_INVALID_PARAMETER;
        return nullptr;
    }
    const auto rec = nls_locale_record(*name);
    if (!rec) {
        *error = error_codes::ERROR_INVALID_PARAMETER;
        return nullptr;
    }
    return &nls_sort_of(*rec);
}

bool nls_version_ok(Marshaler& m, GuestAddr info, u32* error) {
    *error = 0;
    if (info == 0) return true;
    const auto size = m.memory().read_u32(info);
    const auto version = m.memory().read_u32(info + 4);
    if (size.is_err() || version.is_err()) {
        *error = error_codes::ERROR_INVALID_PARAMETER;
        return false;
    }
    if (size.value() != 12 && size.value() != 32) {
        *error = error_codes::ERROR_INSUFFICIENT_BUFFER;
        return false;
    }
    constexpr u32 kNlsVersion = 0x00060502u;  // GetNLSVersionEx dwNLSVersion on Windows 11
    if (version.value() != 0 && version.value() != kNlsVersion) {
        *error = error_codes::ERROR_INVALID_PARAMETER;
        return false;
    }
    return true;
}

std::optional<std::u16string> nls_read_w(Marshaler& m, GuestAddr p, i32 cch) {
    if (p == 0) return std::nullopt;
    std::u16string out;
    for (usize i = 0; cch < 0 || i < static_cast<usize>(cch); ++i) {
        const auto u = m.memory().read_u16(p + i * 2);
        if (u.is_err()) return std::nullopt;
        if (cch < 0 && u.value() == 0) break;
        out.push_back(static_cast<char16_t>(u.value()));
        if (cch < 0 && out.size() > (1u << 26)) return std::nullopt;
    }
    return out;
}

std::optional<std::u16string> nls_read_a(Marshaler& m, GuestAddr p, i32 cch, u32 cp) {
    if (p == 0) return std::nullopt;
    std::string bytes;
    for (usize i = 0; cch < 0 || i < static_cast<usize>(cch); ++i) {
        const auto b = m.memory().read_u8(p + i);
        if (b.is_err()) return std::nullopt;
        if (cch < 0 && b.value() == 0) break;
        bytes.push_back(static_cast<char>(b.value()));
        if (cch < 0 && bytes.size() > (1u << 27)) return std::nullopt;
    }
    if (bytes.empty()) return std::u16string();
    // A code page the conversion layer does not implement yet (the DBCS ones)
    // falls back to CP_ACP, as nls_to_code_page does.
    std::vector<u16> units(bytes.size() * 2 + 2);
    auto r = codepage::multi_byte_to_wide(cp, 0, reinterpret_cast<const u8*>(bytes.data()), bytes.size(), units.data(),
                                          units.size());
    if (!r.ok()) {
        r = codepage::multi_byte_to_wide(codepage::kCpAcp, 0, reinterpret_cast<const u8*>(bytes.data()), bytes.size(),
                                         units.data(), units.size());
    }
    if (!r.ok()) return std::nullopt;
    return std::u16string(units.begin(), units.begin() + static_cast<std::ptrdiff_t>(r.count));
}

// ---------------------------------------------------------------------------
// LCMapString
// ---------------------------------------------------------------------------

namespace {

/// The source of a map call: Learn requires a non-NULL source and a count
/// other than 0; any negative count reads to the NUL. In-place mapping
/// (source == destination) is only allowed for the case and byte-reverse
/// mappings (nls_sort_probe MAPERR *_inplace).
bool source_ok(GuestAddr src, i32 cch_src, GuestAddr dst, i32 cch_dest, u32 flags) {
    if (src == 0 || cch_src == 0 || cch_dest < 0 || (dst == 0 && cch_dest != 0)) return false;
    if (src == dst && (flags & ~(kCaseBits | LCMAP_BYTEREV | LCMAP_LINGUISTIC_CASING | LOCALE_USE_CP_ACP))) return false;
    return true;
}

i64 write_key(Marshaler& m, u32 flags, const std::vector<u8>& key, GuestAddr dst, i32 cch_dest) {
    const i32 n = static_cast<i32>(key.size());
    if (cch_dest == 0) return n;
    if (cch_dest < n) {
        fail(error_codes::ERROR_INSUFFICIENT_BUFFER);
        return 0;
    }
    if (flags & LCMAP_BYTEREV) {
        // Each byte pair is swapped; an odd final byte (the terminator) is
        // not written (KEYERR sortkey|byterev).
        for (i32 i = 0; i + 1 < n; i += 2) {
            (void)m.memory().write_u8(dst + static_cast<u64>(i), key[static_cast<usize>(i + 1)]);
            (void)m.memory().write_u8(dst + static_cast<u64>(i) + 1, key[static_cast<usize>(i)]);
        }
        return n;
    }
    for (i32 i = 0; i < n; ++i) (void)m.memory().write_u8(dst + static_cast<u64>(i), key[static_cast<usize>(i)]);
    return n;
}

/// The LCMAP_HASH, LCMAP_SORTHANDLE and LCMAP_SORTKEY paths, shared by the
/// W and A exports. Returns nullopt when @p flags is a string mapping.
std::optional<i64> lcmap_special(Marshaler& m, const NlsSort& sort, u32 flags, const std::u16string* text,
                                 GuestAddr src, i32 cch_src, GuestAddr dst, i32 cch_dest) {
    using namespace error_codes;
    if (flags & LCMAP_SORTKEY) {
        // The arguments are checked before the flags (an empty source with
        // a refused flag set fails ERROR_INVALID_PARAMETER: KEY rows, s 0).
        if (!source_ok(src, cch_src, dst, cch_dest, flags) || !text) return fail(ERROR_INVALID_PARAMETER), 0;
        if (const u32 e = lcmap_flags_error(flags, false)) return fail(e), 0;
        return write_key(m, flags, nls_sort_key(sort, flags & kKeyEffective, *text), dst, cch_dest);
    }
    if (flags & LCMAP_HASH) {
        // LCMAP_HASH writes a 4-byte value and returns it; any other buffer
        // size fails before the remaining flags are looked at (HASHBUF,
        // MAPBIT 40000 | x with cchDest 2048 → 57, HASHBIT → 3ec).
        if (dst == 0 || cch_dest != 4) return fail(ERROR_INVALID_PARAMETER), 0;
        if (flags & LCMAP_SORTHANDLE) return fail(ERROR_INVALID_PARAMETER), 0;
        if ((flags & ~(kKeyModifiers | LCMAP_HASH)) || (flags & 0x11) == 0x11) return fail(ERROR_INVALID_FLAGS), 0;
        if (src == 0 || cch_src == 0 || !text || text->empty()) return fail(ERROR_INVALID_PARAMETER), 0;
        const u32 h = nls_sort_hash(sort, flags & kKeyEffective, *text);
        (void)m.memory().write_u32(dst, h);
        return static_cast<i64>(static_cast<i32>(h));
    }
    if (flags & LCMAP_SORTHANDLE) {
        // LCMapStringEx(name, LCMAP_SORTHANDLE, NULL, 0, &handle, sizeof(handle)):
        // the count is in bytes and must be the pointer size (HANDLE rows).
        const u32 ptr = m.cpu_is_64bit() ? 8u : 4u;
        if (flags != LCMAP_SORTHANDLE || src != 0 || cch_src != 0 || dst == 0 ||
            static_cast<u32>(cch_dest) != ptr) {
            return fail(ERROR_INVALID_PARAMETER), 0;
        }
        const u64 h = nls_sort_handle(sort);
        if (ptr == 8) (void)m.memory().write_u64(dst, h);
        else (void)m.memory().write_u32(dst, static_cast<u32>(h));
        return static_cast<i64>(h);
    }
    return std::nullopt;
}

/// Writes a mapped string under the LCMapString buffer rules: cchDest 0
/// returns the size; a short buffer fails with ERROR_INSUFFICIENT_BUFFER,
/// and only a width mapping has written what fit before failing
/// (MAPERR halfwidth_expand_cch2 vs upper_cch2_short).
i64 write_mapped(Marshaler& m, u32 flags, const std::u16string& out, GuestAddr dst, i32 cch_dest) {
    const i32 n = static_cast<i32>(out.size());
    if (cch_dest == 0) return n;
    if (cch_dest < n) {
        if (flags & kWidthBits) {
            for (i32 i = 0; i < cch_dest; ++i) {
                (void)m.memory().write_u16(dst + static_cast<u64>(i) * 2, out[static_cast<usize>(i)]);
            }
        }
        fail(error_codes::ERROR_INSUFFICIENT_BUFFER);
        return 0;
    }
    for (i32 i = 0; i < n; ++i) (void)m.memory().write_u16(dst + static_cast<u64>(i) * 2, out[static_cast<usize>(i)]);
    return n;
}

}  // namespace

i64 lcmap_wide(Marshaler& m, const NlsSort& sort, u32 flags, GuestAddr src, i32 cch_src, GuestAddr dst,
               i32 cch_dest) {
    using namespace error_codes;
    if (!(flags & (LCMAP_SORTKEY | LCMAP_HASH | LCMAP_SORTHANDLE))) {
        if (const u32 e = lcmap_flags_error(flags, false)) return fail(e), 0;
    }
    std::optional<std::u16string> text;
    if (src != 0 && cch_src != 0) text = nls_read_w(m, src, cch_src);
    if (auto r = lcmap_special(m, sort, flags, text ? &*text : nullptr, src, cch_src, dst, cch_dest)) return *r;
    if (!source_ok(src, cch_src, dst, cch_dest, flags) || !text) return fail(ERROR_INVALID_PARAMETER), 0;
    std::u16string out = map_string(sort, *text, flags);
    if (cch_src < 0) out.push_back(u'\0');
    return write_mapped(m, flags, out, dst, cch_dest);
}

i64 lcmap_ansi(Marshaler& m, const NlsSort& sort, u32 cp, u32 flags, GuestAddr src, i32 cch_src, GuestAddr dst,
               i32 cch_dest) {
    using namespace error_codes;
    if (!(flags & (LCMAP_SORTKEY | LCMAP_HASH | LCMAP_SORTHANDLE))) {
        if (const u32 e = lcmap_flags_error(flags, true)) return fail(e), 0;
    }
    std::optional<std::u16string> text;
    if (src != 0 && cch_src != 0) text = nls_read_a(m, src, cch_src, cp);
    if (auto r = lcmap_special(m, sort, flags, text ? &*text : nullptr, src, cch_src, dst, cch_dest)) return *r;
    if (!source_ok(src, cch_src, dst, cch_dest, flags) || !text) return fail(ERROR_INVALID_PARAMETER), 0;
    const std::u16string mapped = map_string(sort, *text, flags);
    std::string out = nls_to_code_page(cp, mapped);
    if (cch_src < 0) out.push_back('\0');
    const i32 n = static_cast<i32>(out.size());
    if (cch_dest == 0) return n;
    if (cch_dest < n) return fail(ERROR_INSUFFICIENT_BUFFER), 0;
    for (i32 i = 0; i < n; ++i) {
        (void)m.memory().write_u8(dst + static_cast<u64>(i), static_cast<u8>(out[static_cast<usize>(i)]));
    }
    return n;
}

i32 lcmap_units(u32 flags, const u16* src, usize src_len, bool cch_src_was_minus_one, std::vector<u16>* mapped,
                std::vector<u8>* sort_key) {
    if (sort_key || (flags & (LCMAP_SORTKEY | LCMAP_HASH | LCMAP_SORTHANDLE))) {
        set_last_error(error_codes::ERROR_INVALID_FLAGS);
        return 0;
    }
    if (const u32 e = lcmap_flags_error(flags, false)) {
        set_last_error(e);
        return 0;
    }
    std::u16string out = map_string(nls_user_sort(), std::u16string(reinterpret_cast<const char16_t*>(src), src_len),
                                     flags);
    if (cch_src_was_minus_one) out.push_back(u'\0');
    if (mapped) mapped->assign(out.begin(), out.end());
    return static_cast<i32>(out.size());
}

}  // namespace vitreo::winapi::kernel32
