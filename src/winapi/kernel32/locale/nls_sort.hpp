// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file nls_sort.hpp
/// @brief Windows NLS linguistic sorting: sort keys in Windows' byte layout
///        whose weights come from Unicode CLDR collation (host ICU), and the
///        comparison, search, hash and sort-handle contracts built on them.
///
/// Oracles: tools/oracle_probe/nls_sort_probe{,2,3}.c (.expected files).
///
/// A sort key has Windows' five sections,
///   [primary] 01 [diacritic] 01 [case/width] 01 [Far-East] 01 [special] 00
/// built per "unit" (one collation element with a primary weight, or a lone
/// nonspacing mark). The ORDER of the weights comes from the CLDR collation of
/// the locale's sort (ICU collation elements of the sort's tailoring); the
/// LAYOUT (sections, separators, which flags strip or fold which section,
/// default-weight dropping, case/width bits, kana weights, hyphen/apostrophe
/// special weights, the numeric tie byte) is Windows'. CompareStringEx is the
/// memcmp order of two keys, so keys and comparisons always agree.

#include <vitreo/common.hpp>

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace vitreo::winapi::inline kernel32 {

struct NlsLocaleRecord;

/// One Windows sort (LOCALE_SSORTLOCALE value): its CLDR collation and its
/// sort handle. Immutable once created; safe to use from any thread.
struct NlsSort;

/// The sort named @p sort_name (NlsLocaleRecord::sort_name: "en-US",
/// "de-DE_phoneb", "" for the invariant locale, a constructed name as given).
[[nodiscard]] const NlsSort& nls_sort_named(std::u16string_view sort_name);
/// The sort of a locale record.
[[nodiscard]] const NlsSort& nls_sort_of(const NlsLocaleRecord& record);

/// The sort's Windows name (as given to nls_sort_named).
[[nodiscard]] const std::u16string& nls_sort_name(const NlsSort& sort);
/// The ICU collation locale the sort uses ("de_DE@collation=phonebook").
[[nodiscard]] const std::string& nls_sort_icu_locale(const NlsSort& sort);
/// True when LCMAP_LINGUISTIC_CASING applies Turkic dotted/dotless i rules
/// (the sort's language is tr or az).
[[nodiscard]] bool nls_sort_turkic(const NlsSort& sort);

/// LCMAP_SORTHANDLE value of @p sort: 0x4001 for the invariant sort, and for
/// every other sort a per-process token (gen << 16) | slot, slot 1..0x7f, the
/// shape Windows' name-cache handles have. Same sort, same token.
[[nodiscard]] u64 nls_sort_handle(const NlsSort& sort);
/// The sort a handle selects; nullptr for a value this process never issued
/// (Windows: ERROR_INVALID_PARAMETER).
[[nodiscard]] const NlsSort* nls_sort_from_handle(u64 handle);

// Comparison flags the key builder understands (dwCmpFlags / LCMAP_SORTKEY
// modifiers). Callers validate flags before calling.
inline constexpr u32 kNlsIgnoreCase = 0x00000001;           // NORM_IGNORECASE
inline constexpr u32 kNlsIgnoreNonSpace = 0x00000002;       // NORM_IGNORENONSPACE
inline constexpr u32 kNlsIgnoreSymbols = 0x00000004;        // NORM_IGNORESYMBOLS
inline constexpr u32 kNlsDigitsAsNumbers = 0x00000008;      // SORT_DIGITSASNUMBERS
inline constexpr u32 kNlsLingIgnoreCase = 0x00000010;       // LINGUISTIC_IGNORECASE
inline constexpr u32 kNlsLingIgnoreDiacritic = 0x00000020;  // LINGUISTIC_IGNOREDIACRITIC
inline constexpr u32 kNlsStringSort = 0x00001000;           // SORT_STRINGSORT
inline constexpr u32 kNlsIgnoreKanaType = 0x00010000;       // NORM_IGNOREKANATYPE
inline constexpr u32 kNlsIgnoreWidth = 0x00020000;          // NORM_IGNOREWIDTH
inline constexpr u32 kNlsLingCasing = 0x08000000;           // NORM_LINGUISTIC_CASING

/// The Windows-layout sort key of @p text (terminator included). An empty
/// text gives the five empty sections "01 01 01 01 00".
[[nodiscard]] std::vector<u8> nls_sort_key(const NlsSort& sort, u32 flags, std::u16string_view text);

/// CompareStringEx result (CSTR_LESS_THAN 1 / CSTR_EQUAL 2 / CSTR_GREATER_THAN 3).
[[nodiscard]] i32 nls_compare(const NlsSort& sort, u32 flags, std::u16string_view a, std::u16string_view b);

/// LCMAP_HASH value: a hash of the sort key, so strings that compare equal
/// under @p flags hash equal. Never 0.
[[nodiscard]] u32 nls_sort_hash(const NlsSort& sort, u32 flags, std::u16string_view text);

/// FindNLSStringEx search. @p find is one of FIND_FROMSTART / FIND_FROMEND /
/// FIND_STARTSWITH / FIND_ENDSWITH (0 = FIND_FROMSTART). Returns the index
/// and the matched length in @p source, nullopt when there is no match.
struct NlsFound {
    i32 index = -1;
    i32 length = 0;
};
[[nodiscard]] std::optional<NlsFound> nls_find(const NlsSort& sort, u32 find, u32 flags, std::u16string_view source,
                                               std::u16string_view value);

/// IsNLSDefinedString(COMPARE_STRING) of a string (already length-resolved):
/// every code point is one Windows NLS 0x60502 defines.
[[nodiscard]] bool nls_defined_string(std::u16string_view text);

/// True when @p cp would be dropped by NORM_IGNORESYMBOLS (a CLDR variable
/// collation element: space, punctuation, symbol or currency sign, or a
/// word-sort special character).
[[nodiscard]] bool nls_is_symbol(u32 cp);

}  // namespace vitreo::winapi::kernel32
