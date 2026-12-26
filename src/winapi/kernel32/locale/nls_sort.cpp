// SPDX-License-Identifier: LGPL-2.1-only

/// @file nls_sort.cpp
/// @brief Windows-layout sort keys over CLDR collation (see nls_sort.hpp).
///
/// Weights: the ICU collation elements (CEs) of the sort's CLDR tailoring,
/// read with ucol_openElements/ucol_next. Layout: measured on winoracle
/// (tools/oracle_probe/nls_sort_probe*.expected):
///   - primary: one even-length run per unit (the CE primary bytes, padded
///     with 02 to whole (script, weight) pairs; ICU primaries are prefix-free,
///     so padding keeps their order);
///   - diacritic: one byte per unit, 02 = none, trailing 02s dropped; a unit
///     with a base adds its marks to 02, a lone mark unit has only its marks;
///   - case/width: one byte per unit, 02 + 0x10 upper + 0x01 fullwidth + 4*v
///     for a CLDR tertiary variant v; trailing 02s dropped;
///   - Far-East: only when a kana unit is present: [small] ff 02[kana type] ff
///     [halfwidth] ff, c4 marking small / katakana / halfwidth;
///   - special (word sort): hyphen and apostrophe class characters leave the
///     primary and add <0xFFFF - unit index, big endian> <code> <tail>.
/// SORT_DIGITSASNUMBERS makes each decimal-digit run one unit: its CLDR
/// numeric-collation primaries plus a tie byte 0xFE - leading zeros.

#include "winapi/kernel32/locale/nls_sort.hpp"

#include "winapi/kernel32/locale/nls_locale_db.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace vitreo::winapi::inline kernel32 {

// ---------------------------------------------------------------------------
// libicucore (the host ICU). Declarations and enum values follow ICU's public
// headers (unicode/ucol.h, ucoleitr.h, uchar.h, unorm2.h); macOS ships the
// library without the headers.
// ---------------------------------------------------------------------------
namespace {
using UChar = char16_t;
using UChar32 = i32;
using UErrorCode = i32;
struct UCollator;
struct UCollationElements;
struct UNormalizer2;
using UVersionInfo = u8[4];

constexpr i32 UCOL_ALTERNATE_HANDLING = 1;  // UColAttribute
constexpr i32 UCOL_NORMALIZATION_MODE = 4;
constexpr i32 UCOL_NUMERIC_COLLATION = 7;
constexpr i32 UCOL_ON = 17;                 // UColAttributeValue
constexpr i32 UCOL_NON_IGNORABLE = 21;
constexpr i32 UCOL_REORDER_CODE_CURRENCY = 0x1003;
constexpr i32 UCOL_NULLORDER = -1;

constexpr i32 UCHAR_DASH = 4;                       // UProperty
constexpr i32 UCHAR_DECOMPOSITION_TYPE = 0x1003;
constexpr i32 U_DT_NONE = 0;                        // UDecompositionType
constexpr i32 U_DT_CANONICAL = 1;
constexpr i32 U_DT_FINAL = 4;
constexpr i32 U_DT_INITIAL = 7;
constexpr i32 U_DT_ISOLATED = 8;
constexpr i32 U_DT_MEDIAL = 9;
constexpr i32 U_DT_NARROW = 10;
constexpr i32 U_DT_SMALL = 12;
constexpr i32 U_DT_SUB = 14;
constexpr i32 U_DT_SUPER = 15;
constexpr i32 U_DT_WIDE = 17;
constexpr i32 U_UNASSIGNED = 0;                     // UCharCategory
constexpr i32 U_NON_SPACING_MARK = 6;
constexpr i32 U_ENCLOSING_MARK = 7;
constexpr i32 U_COMBINING_SPACING_MARK = 8;
constexpr i32 U_DECIMAL_DIGIT_NUMBER = 9;
constexpr i32 U_PRIVATE_USE_CHAR = 17;
constexpr i32 U_SURROGATE = 18;
constexpr i32 U_UNICODE_CHAR_NAME = 0;              // UCharNameChoice

extern "C" {
UCollator* ucol_open(const char* loc, UErrorCode* status);
void ucol_setAttribute(UCollator* coll, i32 attr, i32 value, UErrorCode* status);
void ucol_setMaxVariable(UCollator* coll, i32 group, UErrorCode* status);
u32 ucol_getVariableTop(const UCollator* coll, UErrorCode* status);
UCollationElements* ucol_openElements(const UCollator* coll, const UChar* text, i32 len, UErrorCode* status);
i32 ucol_next(UCollationElements* elems, UErrorCode* status);
i32 ucol_getOffset(const UCollationElements* elems);
void ucol_closeElements(UCollationElements* elems);
i8 u_charType(UChar32 c);
void u_charAge(UChar32 c, UVersionInfo version);
i32 u_getIntPropertyValue(UChar32 c, i32 which);
i8 u_hasBinaryProperty(UChar32 c, i32 which);
i32 u_charName(UChar32 code, i32 nameChoice, char* buffer, i32 bufferLength, UErrorCode* status);
i32 u_charDigitValue(UChar32 c);
const UNormalizer2* unorm2_getNFKDInstance(UErrorCode* status);
i32 unorm2_getDecomposition(const UNormalizer2* norm2, UChar32 c, UChar* decomposition, i32 capacity,
                            UErrorCode* status);
}

// ---------------------------------------------------------------------------
// Code points
// ---------------------------------------------------------------------------

struct CodePoint {
    u32 cp;
    usize units;
};

CodePoint decode_at(std::u16string_view s, usize i) {
    const u16 c = s[i];
    if (c >= 0xd800 && c <= 0xdbff && i + 1 < s.size() && s[i + 1] >= 0xdc00 && s[i + 1] <= 0xdfff) {
        return {0x10000u + ((static_cast<u32>(c) - 0xd800u) << 10) + (static_cast<u32>(s[i + 1]) - 0xdc00u), 2};
    }
    return {c, 1};
}

/// First code point of the compatibility decomposition (the character itself
/// when it has none).
u32 nfkd_first(u32 cp) {
    UErrorCode st = 0;
    const UNormalizer2* nfkd = unorm2_getNFKDInstance(&st);
    if (!nfkd || st > 0) return cp;
    UChar buf[32];
    st = 0;
    const i32 n = unorm2_getDecomposition(nfkd, static_cast<UChar32>(cp), buf, 32, &st);
    if (n <= 0 || st > 0) return cp;
    return decode_at(std::u16string_view(buf, static_cast<usize>(n)), 0).cp;
}

u32 nfkd_single(u32 cp) {
    UErrorCode st = 0;
    const UNormalizer2* nfkd = unorm2_getNFKDInstance(&st);
    if (!nfkd || st > 0) return cp;
    UChar buf[32];
    st = 0;
    const i32 n = unorm2_getDecomposition(nfkd, static_cast<UChar32>(cp), buf, 32, &st);
    if (n <= 0 || st > 0) return cp;
    const auto d = decode_at(std::u16string_view(buf, static_cast<usize>(n)), 0);
    return d.units == static_cast<usize>(n) ? d.cp : 0xffffffffu;
}

/// Word-sort special characters (Learn CompareString: hyphen and apostrophe
/// sort apart from the other symbols). The class is Unicode's: Dash=Yes, the
/// apostrophe and its compatibility forms, and the C0 control characters
/// that are not whitespace (winoracle CLASS special: 01-08, 0e-1f, 7f, the
/// dashes, U+0027, U+FF07). Differences to Windows' own list are in the
/// contract doc.
bool is_special(u32 cp) {
    if ((cp >= 0x01 && cp <= 0x08) || (cp >= 0x0e && cp <= 0x1f) || cp == 0x7f) return true;
    if (u_hasBinaryProperty(static_cast<UChar32>(cp), UCHAR_DASH)) return true;
    return cp == 0x27 || nfkd_single(cp) == 0x27;
}

bool is_mark_category(u32 cp) {
    const i32 gc = u_charType(static_cast<UChar32>(cp));
    return gc == U_NON_SPACING_MARK || gc == U_ENCLOSING_MARK || gc == U_COMBINING_SPACING_MARK;
}

bool in_kana_block(u32 cp, bool* katakana) {
    if (cp >= 0x3041 && cp <= 0x309f) {
        *katakana = false;
        return true;
    }
    if ((cp >= 0x30a0 && cp <= 0x30ff) || (cp >= 0x31f0 && cp <= 0x31ff) || (cp >= 0xff66 && cp <= 0xff9f)) {
        *katakana = true;
        return true;
    }
    return false;
}

struct KanaInfo {
    bool kana = false, katakana = false, small = false, halfwidth = false;
};

KanaInfo kana_info(u32 cp) {
    KanaInfo k;
    // Only the kana blocks, the enclosed CJK forms and the halfwidth forms
    // can be (or decompose to) kana.
    if (cp < 0x3040 || (cp > 0x33ff && cp < 0xff65) || cp > 0xff9f) return k;
    const u32 base = nfkd_first(cp);
    if (!in_kana_block(base, &k.katakana)) return k;
    k.kana = true;
    k.halfwidth = u_getIntPropertyValue(static_cast<UChar32>(cp), UCHAR_DECOMPOSITION_TYPE) == U_DT_NARROW;
    char name[128] = {};
    UErrorCode st = 0;
    (void)u_charName(static_cast<UChar32>(cp), U_UNICODE_CHAR_NAME, name, sizeof(name), &st);
    k.small = std::strstr(name, " SMALL ") != nullptr;
    return k;
}

// ---------------------------------------------------------------------------
// Collation elements
// ---------------------------------------------------------------------------

struct Ce {
    u32 p = 0;   // primary
    u16 s = 0;   // secondary
    u16 t = 0;   // tertiary; bits 14-15 are ICU's case bits
};

/// Calls @p f(ce, begin, end) for each collation element of @p text, with the
/// source range [begin, end) that produced it. The 32-bit halves ucol_next
/// returns are rejoined (a continuation has 0xc0 in its low byte).
template <class F>
void for_each_ce(const UCollator* coll, std::u16string_view text, F&& f) {
    if (text.empty()) return;
    UErrorCode st = 0;
    UCollationElements* e = ucol_openElements(coll, text.data(), static_cast<i32>(text.size()), &st);
    if (!e || st > 0) return;
    i32 prev_end = 0, range_start = 0;
    bool have_pending = false;
    i32 pending = 0, pending_end = 0;
    for (;;) {
        i32 first;
        i32 end;
        if (have_pending) {
            first = pending;
            end = pending_end;
            have_pending = false;
        } else {
            st = 0;
            first = ucol_next(e, &st);
            if (first == UCOL_NULLORDER || st > 0) break;
            end = ucol_getOffset(e);
        }
        const u32 a = static_cast<u32>(first);
        Ce ce;
        ce.p = a & 0xffff0000u;
        ce.s = static_cast<u16>(a & 0xff00u);
        ce.t = static_cast<u16>((a & 0xffu) << 8);
        st = 0;
        const i32 next = ucol_next(e, &st);
        if (next != UCOL_NULLORDER && st <= 0) {
            const u32 b = static_cast<u32>(next);
            if ((b & 0xc0u) == 0xc0u) {
                ce.p |= b >> 16;
                ce.s = static_cast<u16>(ce.s | ((b >> 8) & 0xffu));
                ce.t = static_cast<u16>(ce.t | (b & 0x3fu));
            } else {
                have_pending = true;
                pending = next;
                pending_end = ucol_getOffset(e);
            }
        }
        if (end != prev_end) {
            range_start = prev_end;
            prev_end = end;
        }
        f(ce, static_cast<usize>(std::max(range_start, 0)), static_cast<usize>(std::max(end, range_start)));
    }
    ucol_closeElements(e);
}

/// Dense rank of the secondary weights a sort's collation gives the BMP: a
/// diacritic byte adds the ranks of its unit's secondaries, so the byte stays
/// within one byte and keeps CLDR's secondary order. Weights below the common
/// weight (CLDR "before 2" tailorings, e.g. the zh pinyin tones) rank first
/// but still above "none", because 02 is the smallest diacritic byte
/// Windows' layout has.
struct SecondaryRanks {
    std::vector<u16> weights;  // sorted, distinct, > 0
    i32 common_rank = 0;       // rank of the common weight 0x0500
    i32 rank(u16 s) const {
        return static_cast<i32>(std::upper_bound(weights.begin(), weights.end(), s) - weights.begin());
    }
    i32 contribution(u16 s) const {
        if (s == 0 || s == 0x0500) return 0;
        const i32 r = rank(s);
        if (s < 0x0500) return std::max(r, 1);
        return std::max(0, common_rank - 1) + std::max(0, r - common_rank);
    }
};

struct RootTables {
    UCollator* root = nullptr;
    u32 variable_top = 0;
    std::map<u32, u8> special_code;  // special cp -> code byte
    std::vector<bool> special_bmp;   // is_special() for U+0000-FFFF
    bool special(u32 cp) const { return cp < 0x10000 ? special_bmp[cp] : special_code.count(cp) != 0; }
};

UCollator* open_collator(const std::string& loc, bool numeric) {
    UErrorCode st = 0;
    UCollator* c = ucol_open(loc.c_str(), &st);
    if (!c || st > 0) {
        st = 0;
        c = ucol_open("", &st);
    }
    if (!c) return nullptr;
    st = 0;
    ucol_setAttribute(c, UCOL_ALTERNATE_HANDLING, UCOL_NON_IGNORABLE, &st);
    st = 0;
    ucol_setAttribute(c, UCOL_NORMALIZATION_MODE, UCOL_ON, &st);
    st = 0;
    ucol_setMaxVariable(c, UCOL_REORDER_CODE_CURRENCY, &st);
    if (numeric) {
        st = 0;
        ucol_setAttribute(c, UCOL_NUMERIC_COLLATION, UCOL_ON, &st);
    }
    return c;
}

const RootTables& root_tables() {
    static const RootTables tables = [] {
        RootTables t;
        t.root = open_collator("", false);
        UErrorCode st = 0;
        t.variable_top = t.root ? ucol_getVariableTop(t.root, &st) : 0;
        std::vector<std::pair<u32, u32>> specials;  // (primary, cp)
        t.special_bmp.assign(0x10000, false);
        for (u32 cp = 0; cp < 0x20000; ++cp) {
            if (cp >= 0xd800 && cp <= 0xdfff) continue;
            const bool special = is_special(cp);
            if (cp >= 0x10000 && !special) continue;
            std::u16string text;
            if (cp >= 0x10000) {
                text.push_back(static_cast<char16_t>(0xd800 + ((cp - 0x10000) >> 10)));
                text.push_back(static_cast<char16_t>(0xdc00 + ((cp - 0x10000) & 0x3ff)));
            } else {
                text.push_back(static_cast<char16_t>(cp));
            }
            u32 first_primary = 0;
            bool have_first = false;
            for_each_ce(t.root, text, [&](const Ce& ce, usize, usize) {
                if (!have_first) {
                    first_primary = ce.p;
                    have_first = true;
                }
            });
            if (special) specials.emplace_back(first_primary, cp);
            if (special && cp < 0x10000) t.special_bmp[cp] = true;
        }
        std::sort(specials.begin(), specials.end());
        u32 code = 0x80;
        for (const auto& [primary, cp] : specials) {
            (void)primary;
            t.special_code[cp] = static_cast<u8>(std::min<u32>(code++, 0xfe));
        }
        return t;
    }();
    return tables;
}

SecondaryRanks secondary_ranks(const UCollator* coll) {
    SecondaryRanks r;
    std::vector<u16> sec{0x0500};
    for (u32 cp = 0; cp < 0x10000; ++cp) {
        if (cp >= 0xd800 && cp <= 0xdfff) continue;
        const char16_t text[1] = {static_cast<char16_t>(cp)};
        for_each_ce(coll, std::u16string_view(text, 1), [&](const Ce& ce, usize, usize) {
            if (ce.s != 0) sec.push_back(ce.s);
        });
    }
    std::sort(sec.begin(), sec.end());
    sec.erase(std::unique(sec.begin(), sec.end()), sec.end());
    r.weights = std::move(sec);
    r.common_rank = r.rank(0x0500);
    return r;
}

}  // namespace

// ---------------------------------------------------------------------------
// Sorts
// ---------------------------------------------------------------------------

struct NlsSort {
    std::u16string name;
    std::string icu_locale;
    bool turkic = false;
    u64 handle = 0;
    UCollator* coll = nullptr;
    UCollator* numeric = nullptr;
    u32 variable_top = 0;
    SecondaryRanks secondary;
};

namespace {

std::string ascii(std::u16string_view s) {
    std::string out;
    for (char16_t c : s) out.push_back(c < 0x80 ? static_cast<char>(c) : '?');
    return out;
}

/// Windows sort name -> CLDR collation locale. Alternate sorts map to the
/// CLDR collation types.
std::string icu_locale_for(std::u16string_view sort_name, bool* turkic) {
    std::string name = ascii(sort_name);
    std::string suffix;
    if (const auto us = name.find('_'); us != std::string::npos) {
        suffix = name.substr(us + 1);
        name.resize(us);
    }
    for (char& c : name) {
        if (c == '-') c = '_';
    }
    std::string lang = name.substr(0, name.find('_'));
    for (char& c : lang) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    *turkic = lang == "tr" || lang == "az";
    if (name.empty() || lang == "x" || lang == "qps") return "";
    if (suffix.empty()) return name;
    if (suffix == "phoneb") return lang == "de" ? name + "@collation=phonebook" : name + "@collation=pinyin";
    if (suffix == "tradnl") return name + "@collation=traditional";
    if (suffix == "radstr") return name + "@collation=unihan";
    if (suffix == "stroke") return name + "@collation=stroke";
    if (suffix == "pronun") return name + "@collation=zhuyin";
    if (suffix == "technl" || suffix == "mathan") return "";
    return name;  // _modern: the CLDR standard collation
}

struct Registry {
    std::mutex mu;
    std::map<std::u16string, std::unique_ptr<NlsSort>> by_name;
    std::map<u64, const NlsSort*> by_handle;
    u32 issued = 0;
};

Registry& registry() {
    static Registry r;
    return r;
}

}  // namespace

const NlsSort& nls_sort_named(std::u16string_view sort_name) {
    Registry& r = registry();
    std::lock_guard lock(r.mu);
    std::u16string key(sort_name);
    for (char16_t& c : key) {
        if (c >= u'A' && c <= u'Z') c = static_cast<char16_t>(c + 32);
    }
    if (auto it = r.by_name.find(key); it != r.by_name.end()) return *it->second;
    auto sort = std::make_unique<NlsSort>();
    sort->name = std::u16string(sort_name);
    sort->icu_locale = icu_locale_for(sort_name, &sort->turkic);
    sort->coll = open_collator(sort->icu_locale, false);
    sort->numeric = open_collator(sort->icu_locale, true);
    UErrorCode st = 0;
    sort->variable_top = sort->coll ? ucol_getVariableTop(sort->coll, &st) : 0;
    if (sort->coll) {
        sort->secondary = secondary_ranks(sort->coll);
    }
    if (key.empty()) {
        sort->handle = 0x4001;
    } else {
        const u32 n = r.issued++;
        sort->handle = (static_cast<u64>(1 + n / 0x7f) << 16) | (1 + n % 0x7f);
    }
    const NlsSort* p = sort.get();
    r.by_handle[p->handle] = p;
    r.by_name.emplace(std::move(key), std::move(sort));
    return *p;
}

const NlsSort& nls_sort_of(const NlsLocaleRecord& record) { return nls_sort_named(record.sort_name); }

const std::u16string& nls_sort_name(const NlsSort& sort) { return sort.name; }
const std::string& nls_sort_icu_locale(const NlsSort& sort) { return sort.icu_locale; }
bool nls_sort_turkic(const NlsSort& sort) { return sort.turkic; }
u64 nls_sort_handle(const NlsSort& sort) { return sort.handle; }

const NlsSort* nls_sort_from_handle(u64 handle) {
    Registry& r = registry();
    std::lock_guard lock(r.mu);
    const auto it = r.by_handle.find(handle);
    return it == r.by_handle.end() ? nullptr : it->second;
}

// ---------------------------------------------------------------------------
// Sort keys
// ---------------------------------------------------------------------------

namespace {

constexpr u8 kKanaMark = 0xc4;

struct Unit {
    std::string primary;  // bytes (std::string for its small-buffer storage)
    bool has_base = false;
    i32 marks = 0;     // sum of secondary ranks of the unit's elements
    u8 case_byte = 2;
    KanaInfo kana;
};

struct Special {
    u16 position;
    u8 code;
    u8 tail;
};

void append_primary(std::string& out, u32 p) {
    usize n = 0;
    u8 b[4] = {static_cast<u8>(p >> 24), static_cast<u8>(p >> 16), static_cast<u8>(p >> 8), static_cast<u8>(p)};
    while (n < 4 && b[n] != 0) ++n;
    for (usize i = 0; i < n; ++i) out.push_back(static_cast<char>(b[i]));
    if (n & 1) out.push_back(0x02);
}

class KeyBuilder {
public:
    KeyBuilder(const NlsSort& sort, u32 flags) : sort_(sort), flags_(flags), root_(root_tables()) {}

    void add(std::u16string_view text) {
        const bool word_sort = (flags_ & kNlsStringSort) == 0;
        usize seg = 0;
        for (usize i = 0; i < text.size();) {
            const auto c = decode_at(text, i);
            if (word_sort && root_.special(c.cp)) {
                segment(text.substr(seg, i - seg));
                if ((flags_ & kNlsIgnoreSymbols) == 0) special(c.cp);
                seg = i + c.units;
            }
            i += c.units;
        }
        segment(text.substr(seg));
    }

    std::vector<u8> finish() const {
        std::vector<u8> key;
        key.reserve(units_.size() * 4 + 8 + specials_.size() * 4);
        for (const Unit& u : units_) {
            for (char b : u.primary) key.push_back(static_cast<u8>(b));
        }
        key.push_back(0x01);
        if ((flags_ & (kNlsIgnoreNonSpace | kNlsLingIgnoreDiacritic)) == 0) {
            std::vector<u8> d;
            for (const Unit& u : units_) {
                const i32 v = (u.has_base ? 2 : 0) + u.marks;
                d.push_back(static_cast<u8>(std::clamp(v, 2, 0xff)));
            }
            trim(d);
            key.insert(key.end(), d.begin(), d.end());
        }
        key.push_back(0x01);
        if ((flags_ & kNlsLingIgnoreCase) == 0) {
            std::vector<u8> c;
            for (const Unit& u : units_) {
                u8 b = u.case_byte;
                if (flags_ & kNlsIgnoreCase) b = static_cast<u8>(b & ~0x10u);
                if (flags_ & kNlsIgnoreWidth) b = static_cast<u8>(b & ~0x01u);
                c.push_back(std::max<u8>(b, 2));
            }
            trim(c);
            key.insert(key.end(), c.begin(), c.end());
        }
        key.push_back(0x01);
        far_east(key);
        key.push_back(0x01);
        for (const Special& s : specials_) {
            key.push_back(static_cast<u8>(s.position >> 8));
            key.push_back(static_cast<u8>(s.position));
            key.push_back(s.code);
            key.push_back(s.tail);
        }
        key.push_back(0x00);
        return key;
    }

private:
    static void trim(std::vector<u8>& v) {
        while (!v.empty() && v.back() == 0x02) v.pop_back();
    }

    void far_east(std::vector<u8>& key) const {
        bool any = false;
        for (const Unit& u : units_) any = any || u.kana.kana;
        if (!any) return;
        const bool nonspace = (flags_ & kNlsIgnoreNonSpace) != 0;
        std::vector<u8> small, type{0x02}, width;
        for (const Unit& u : units_) {
            if (!u.kana.kana) continue;
            small.push_back(u.kana.small && !nonspace ? kKanaMark : 0x02);
            type.push_back(u.kana.katakana || (flags_ & kNlsIgnoreKanaType) ? kKanaMark : 0x02);
            width.push_back(u.kana.halfwidth || (flags_ & kNlsIgnoreWidth) ? kKanaMark : 0x02);
        }
        trim(small);
        if (type.size() > 1) {
            while (type.size() > 1 && type.back() == 0x02) type.pop_back();
        }
        trim(width);
        key.insert(key.end(), small.begin(), small.end());
        key.push_back(0xff);
        key.insert(key.end(), type.begin(), type.end());
        key.push_back(0xff);
        key.insert(key.end(), width.begin(), width.end());
        key.push_back(0xff);
    }

    /// Windows' case/width byte: 02, +0x10 upper (ICU's case bits of the
    /// element), +0x01 fullwidth, +4*v for a compatibility variant, v from the
    /// source character's Unicode decomposition type.
    static u8 case_byte(const Ce& ce, u32 cp) {
        const bool upper = ((ce.t >> 8) & 0xc0) == 0x80;
        const i32 dt = u_getIntPropertyValue(static_cast<UChar32>(cp), UCHAR_DECOMPOSITION_TYPE);
        i32 variant = 0;
        switch (dt) {
        case U_DT_NONE: case U_DT_CANONICAL: case U_DT_WIDE: variant = 0; break;
        case U_DT_SMALL: case U_DT_SUB: case U_DT_NARROW: variant = 2; break;
        case U_DT_SUPER: case U_DT_INITIAL: case U_DT_MEDIAL: case U_DT_FINAL: case U_DT_ISOLATED: variant = 3; break;
        default: variant = 1; break;  // circle, font, compat, square, fraction, vertical, nobreak
        }
        return static_cast<u8>(0x02 + (upper ? 0x10 : 0) + (dt == U_DT_WIDE ? 0x01 : 0) + 4 * variant);
    }

    void special(u32 cp) {
        const usize n = units_.size();
        const u16 position = static_cast<u16>(n >= 0xfdfd ? 0x0202 : 0xffff - n);
        const auto it = root_.special_code.find(cp);
        const u8 code = it == root_.special_code.end() ? 0x80 : it->second;
        Ce ce;
        for_each_ce(root_.root, std::u16string(1, static_cast<char16_t>(cp)), [&](const Ce& e, usize, usize) {
            if (ce.t == 0) ce = e;
        });
        u8 tail = static_cast<u8>(0x10 + case_byte(ce, cp));
        if (cp < 0x20 || cp == 0x7f) tail = 0x12;
        specials_.push_back({position, code, tail});
    }

    void segment(std::u16string_view text) {
        if (text.empty()) return;
        if ((flags_ & kNlsDigitsAsNumbers) == 0) {
            elements(sort_.coll, text);
            return;
        }
        usize run = 0;
        for (usize i = 0; i < text.size();) {
            const auto c = decode_at(text, i);
            if (u_charType(static_cast<UChar32>(c.cp)) == U_DECIMAL_DIGIT_NUMBER) {
                usize j = i;
                i32 zeros = 0;
                bool leading = true;
                while (j < text.size()) {
                    const auto d = decode_at(text, j);
                    if (u_charType(static_cast<UChar32>(d.cp)) != U_DECIMAL_DIGIT_NUMBER) break;
                    if (leading && u_charDigitValue(static_cast<UChar32>(d.cp)) == 0) ++zeros;
                    else leading = false;
                    j += d.units;
                }
                elements(sort_.coll, text.substr(run, i - run));
                number(text.substr(i, j - i), zeros);
                run = i = j;
                continue;
            }
            i += c.units;
        }
        elements(sort_.coll, text.substr(run));
    }

    void number(std::u16string_view digits, i32 zeros) {
        Unit u;
        u.has_base = true;
        // The run's width is its first digit's (U+FF11 sorts after 1).
        const u32 first = decode_at(digits, 0).cp;
        if (u_getIntPropertyValue(static_cast<UChar32>(first), UCHAR_DECOMPOSITION_TYPE) == U_DT_WIDE) {
            u.case_byte = 0x03;
        }
        for_each_ce(sort_.numeric, digits, [&](const Ce& ce, usize, usize) {
            if (ce.p != 0) append_primary(u.primary, ce.p);
        });
        u.primary.push_back(static_cast<char>(std::max(0xfe - zeros, 0x02)));
        u.primary.push_back(0x02);
        units_.push_back(std::move(u));
        skipping_ = false;
    }

    void elements(const UCollator* coll, std::u16string_view text) {
        if (text.empty() || !coll) return;
        const bool symbols = (flags_ & kNlsIgnoreSymbols) != 0;
        const bool nonspace = (flags_ & (kNlsIgnoreNonSpace | kNlsLingIgnoreDiacritic)) != 0;
        bool have_unit = false;
        for_each_ce(coll, text, [&](const Ce& ce, usize begin, usize) {
            if (ce.p == 0 && ce.s == 0 && ce.t == 0) return;
            const u32 cp = begin < text.size() ? decode_at(text, begin).cp : 0;
            if (ce.p != 0) {
                if (symbols && ce.p <= sort_.variable_top) {
                    skipping_ = true;
                    return;
                }
                skipping_ = false;
                Unit u;
                append_primary(u.primary, ce.p);
                u.has_base = true;
                u.marks = sort_.secondary.contribution(ce.s);
                u.kana = kana_info(cp);
                u.case_byte = u.kana.kana ? 0x02 : case_byte(ce, cp);
                units_.push_back(std::move(u));
                have_unit = true;
                return;
            }
            if (skipping_ || ce.s == 0) return;
            if (nonspace) return;
            const i32 add = sort_.secondary.contribution(ce.s);
            if (have_unit) {
                units_.back().marks += add;
                return;
            }
            Unit u;
            u.marks = add;
            units_.push_back(std::move(u));
            have_unit = true;
        });
    }

    const NlsSort& sort_;
    u32 flags_;
    const RootTables& root_;
    std::vector<Unit> units_;
    std::vector<Special> specials_;
    bool skipping_ = false;
};

}  // namespace

std::vector<u8> nls_sort_key(const NlsSort& sort, u32 flags, std::u16string_view text) {
    KeyBuilder b(sort, flags);
    b.add(text);
    return b.finish();
}

i32 nls_compare(const NlsSort& sort, u32 flags, std::u16string_view a, std::u16string_view b) {
    const auto ka = nls_sort_key(sort, flags, a);
    const auto kb = nls_sort_key(sort, flags, b);
    const int c = std::memcmp(ka.data(), kb.data(), std::min(ka.size(), kb.size()));
    if (c < 0 || (c == 0 && ka.size() < kb.size())) return 1;
    if (c > 0 || (c == 0 && ka.size() > kb.size())) return 3;
    return 2;
}

u32 nls_sort_hash(const NlsSort& sort, u32 flags, std::u16string_view text) {
    const auto key = nls_sort_key(sort, flags, text);
    u32 h = 2166136261u;
    for (u8 b : key) {
        h ^= b;
        h *= 16777619u;
    }
    return h == 0 ? 1 : h;
}

// ---------------------------------------------------------------------------
// FindNLSStringEx
// ---------------------------------------------------------------------------

namespace {

constexpr u32 FIND_STARTSWITH = 0x00100000;
constexpr u32 FIND_ENDSWITH = 0x00200000;
constexpr u32 FIND_FROMEND = 0x00800000;

const std::vector<u8>& empty_key() {
    static const std::vector<u8> k{0x01, 0x01, 0x01, 0x01, 0x00};
    return k;
}

/// A position a match may end at: not inside a surrogate pair and not
/// before a mark that belongs to the preceding character, unless the flags
/// ignore that mark (NORM_IGNORENONSPACE finds "a" in "a\u0301": FIND 0
/// 400002 4 d).
bool valid_end(const NlsSort& sort, u32 flags, std::u16string_view s, usize j) {
    if (j >= s.size()) return true;
    const u16 c = s[j];
    if (c >= 0xdc00 && c <= 0xdfff && j > 0 && s[j - 1] >= 0xd800 && s[j - 1] <= 0xdbff) return false;
    const auto d = decode_at(s, j);
    if (!is_mark_category(d.cp)) return true;
    return nls_sort_key(sort, flags, s.substr(j, d.units)) == empty_key();
}

bool valid_start(std::u16string_view s, usize i) {
    const u16 c = s[i];
    return !(c >= 0xdc00 && c <= 0xdfff && i > 0 && s[i - 1] >= 0xd800 && s[i - 1] <= 0xdbff);
}

}  // namespace

std::optional<NlsFound> nls_find(const NlsSort& sort, u32 find, u32 flags, std::u16string_view source,
                                 std::u16string_view value) {
    const auto vkey = nls_sort_key(sort, flags, value);
    const bool from_end = (find & (FIND_FROMEND | FIND_ENDSWITH)) != 0;
    if (vkey == empty_key()) {
        return NlsFound{from_end ? static_cast<i32>(source.size()) : 0, 0};
    }
    auto ignorable = [&](std::u16string_view t) { return nls_sort_key(sort, flags, t) == empty_key(); };
    const usize n = source.size();
    const usize span = value.size() * 4 + 16;
    auto match_at = [&](usize i) -> std::optional<usize> {
        if (!valid_start(source, i)) return std::nullopt;
        if (ignorable(source.substr(i, decode_at(source, i).units))) return std::nullopt;
        for (usize j = i + 1; j <= n && j - i <= span; ++j) {
            if (!valid_end(sort, flags, source, j)) continue;
            if ((find & FIND_ENDSWITH) && !ignorable(source.substr(j))) continue;
            if (nls_sort_key(sort, flags, source.substr(i, j - i)) == vkey) return j;
        }
        return std::nullopt;
    };
    if (find & FIND_STARTSWITH) {
        for (usize i = 0; i < n; ++i) {
            if (i > 0 && !ignorable(source.substr(i - 1, 1))) break;
            if (auto j = match_at(i)) return NlsFound{static_cast<i32>(i), static_cast<i32>(*j - i)};
        }
        return std::nullopt;
    }
    if (from_end) {
        for (usize k = n; k-- > 0;) {
            if (auto j = match_at(k)) return NlsFound{static_cast<i32>(k), static_cast<i32>(*j - k)};
        }
        return std::nullopt;
    }
    for (usize i = 0; i < n; ++i) {
        if (auto j = match_at(i)) return NlsFound{static_cast<i32>(i), static_cast<i32>(*j - i)};
    }
    return std::nullopt;
}

// ---------------------------------------------------------------------------
// IsNLSDefinedString
// ---------------------------------------------------------------------------

namespace {

/// Windows NLS 0x60502 (nls_sort_probe DEF, nls_sort_probe3 DEFCP): a BMP
/// code point is defined when Unicode 6.2 assigned it (not a surrogate,
/// private use or noncharacter), the CJK Unified Ideograph blocks are
/// defined whole, U+FEFF is not; a supplementary code point is defined in
/// planes 1-3 and in the variation selector supplement U+E0100-E01EF.
bool defined_cp(u32 cp) {
    if (cp >= 0x10000) return cp <= 0x3ffff || (cp >= 0xe0100 && cp <= 0xe01ef);
    if ((cp >= 0x3400 && cp <= 0x4dbf) || (cp >= 0x4e00 && cp <= 0x9fff)) return true;
    if (cp == 0xfeff || (cp >= 0xe000 && cp <= 0xf8ff)) return false;  // BOM, private use area
    const i32 gc = u_charType(static_cast<UChar32>(cp));
    if (gc == U_UNASSIGNED || gc == U_PRIVATE_USE_CHAR || gc == U_SURROGATE) return false;
    UVersionInfo age{};
    u_charAge(static_cast<UChar32>(cp), age);
    return age[0] < 6 || (age[0] == 6 && age[1] <= 2);
}

}  // namespace

bool nls_defined_string(std::u16string_view text) {
    for (usize i = 0; i < text.size();) {
        const u16 c = text[i];
        if (c >= 0xd800 && c <= 0xdfff) {
            const auto d = decode_at(text, i);
            if (d.units != 2) return false;
            if (!defined_cp(d.cp)) return false;
            i += 2;
            continue;
        }
        if (!defined_cp(c)) return false;
        ++i;
    }
    return true;
}

bool nls_is_symbol(u32 cp) {
    if (is_special(cp)) return true;
    const RootTables& r = root_tables();
    std::u16string text;
    if (cp >= 0x10000) {
        text.push_back(static_cast<char16_t>(0xd800 + ((cp - 0x10000) >> 10)));
        text.push_back(static_cast<char16_t>(0xdc00 + ((cp - 0x10000) & 0x3ff)));
    } else {
        text.push_back(static_cast<char16_t>(cp));
    }
    bool variable = false;
    bool first = true;
    for_each_ce(r.root, text, [&](const Ce& ce, usize, usize) {
        if (first && ce.p != 0) variable = ce.p <= r.variable_top;
        if (ce.p != 0) first = false;
    });
    return variable;
}

}  // namespace vitreo::winapi::kernel32
