#pragma once

/// @file case_fold.hpp
/// @brief The tree's two non-linguistic case folds: ASCII-only, and Windows'
///        measured NLS upcase table (RtlUpcaseUnicodeChar). Header-only, and
///        below core, capsule and winapi so every layer can reach it.
///
/// ASCII folding maps exactly A-Z and a-z and leaves every other unit alone,
/// whatever its width. Protocol and grammar tokens (HTTP, URL schemes, SDDL,
/// SQL keywords, MSI properties, manifest attributes) are ASCII-insensitive
/// by their own specifications. The ascii_* functions are not
/// CompareStringOrdinal (that folds through rtl_upcase), lstrcmpi
/// (linguistic), or CharUpper (USER's table); a caller that implements one of
/// those contracts must not use them.

#include <concepts>
#include <cstddef>
#include <iterator>
#include <string>
#include <string_view>
#include <type_traits>

namespace vitreo {

template <std::integral C>
[[nodiscard]] constexpr C ascii_lower(C c) noexcept {
    return (c >= C{'A'} && c <= C{'Z'}) ? static_cast<C>(c + ('a' - 'A')) : c;
}

template <std::integral C>
[[nodiscard]] constexpr C ascii_upper(C c) noexcept {
    return (c >= C{'a'} && c <= C{'z'}) ? static_cast<C>(c - ('a' - 'A')) : c;
}

namespace case_fold_detail {

template <typename C>
[[nodiscard]] std::basic_string<C> lowered(std::basic_string_view<C> text) {
    std::basic_string<C> out(text);
    for (C& c : out) c = ascii_lower(c);
    return out;
}

template <typename C>
[[nodiscard]] std::basic_string<C> uppered(std::basic_string_view<C> text) {
    std::basic_string<C> out(text);
    for (C& c : out) c = ascii_upper(c);
    return out;
}

template <typename A, typename B>
[[nodiscard]] constexpr bool iequals(std::basic_string_view<A> a, std::basic_string_view<B> b) noexcept {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        const auto x = static_cast<std::make_unsigned_t<A>>(a[i]);
        const auto y = static_cast<std::make_unsigned_t<B>>(b[i]);
        if (static_cast<char32_t>(ascii_lower(x)) != static_cast<char32_t>(ascii_lower(y))) return false;
    }
    return true;
}

}  // namespace case_fold_detail

[[nodiscard]] inline std::string ascii_to_lower(std::string_view text) {
    return case_fold_detail::lowered(text);
}
[[nodiscard]] inline std::u16string ascii_to_lower(std::u16string_view text) {
    return case_fold_detail::lowered(text);
}
[[nodiscard]] inline std::wstring ascii_to_lower(std::wstring_view text) {
    return case_fold_detail::lowered(text);
}

[[nodiscard]] inline std::string ascii_to_upper(std::string_view text) {
    return case_fold_detail::uppered(text);
}
[[nodiscard]] inline std::u16string ascii_to_upper(std::u16string_view text) {
    return case_fold_detail::uppered(text);
}
[[nodiscard]] inline std::wstring ascii_to_upper(std::wstring_view text) {
    return case_fold_detail::uppered(text);
}

/// Equal length and equal unit by unit after ASCII folding. Units are compared
/// as unsigned values, so in the mixed overload byte 0xE9 equals U+00E9.
[[nodiscard]] constexpr bool ascii_iequals(std::string_view a, std::string_view b) noexcept {
    return case_fold_detail::iequals(a, b);
}
[[nodiscard]] constexpr bool ascii_iequals(std::u16string_view a, std::u16string_view b) noexcept {
    return case_fold_detail::iequals(a, b);
}
[[nodiscard]] constexpr bool ascii_iequals(std::wstring_view a, std::wstring_view b) noexcept {
    return case_fold_detail::iequals(a, b);
}
[[nodiscard]] constexpr bool ascii_iequals(std::u16string_view a, std::string_view b) noexcept {
    return case_fold_detail::iequals(a, b);
}

namespace case_fold_detail {

struct UpcaseRun {
    char16_t first, last;
    int delta;
};
#include "vitreo/rtl_upcase_runs.inc"

}  // namespace case_fold_detail

/// RtlUpcaseUnicodeChar: the NLS upcase table Windows uses for
/// CompareStringOrdinal(bIgnoreCase=TRUE), file-name comparison and the loader
/// hash, measured over every UTF-16 unit (rtl_strings_probe). It is a simple
/// per-unit mapping: U+00B5, U+0131, U+017F and U+03C2 map to themselves and no
/// surrogate unit changes.
[[nodiscard]] constexpr char16_t rtl_upcase(char16_t c) noexcept {
    using case_fold_detail::kUpcaseRuns;
    if (c < 0x80) return ascii_upper(c);
    std::size_t lo = 0, hi = std::size(kUpcaseRuns);
    while (lo < hi) {
        const std::size_t mid = lo + (hi - lo) / 2;
        if (kUpcaseRuns[mid].last < c) lo = mid + 1;
        else hi = mid;
    }
    if (lo < std::size(kUpcaseRuns) && kUpcaseRuns[lo].first <= c) {
        return static_cast<char16_t>(c + kUpcaseRuns[lo].delta);
    }
    return c;
}

namespace case_fold_detail {

/// rtl_upcase on one unit of any width; a wide (UTF-32) value above U+FFFF
/// is not a UTF-16 unit and stays unchanged.
template <std::integral C>
[[nodiscard]] constexpr char32_t upcased(C c) noexcept {
    const auto u = static_cast<char32_t>(static_cast<std::make_unsigned_t<C>>(c));
    return u > 0xFFFF ? u : static_cast<char32_t>(rtl_upcase(static_cast<char16_t>(u)));
}

template <typename C>
[[nodiscard]] constexpr int ordinal_icompare(std::basic_string_view<C> a, std::basic_string_view<C> b) noexcept {
    const std::size_t n = a.size() < b.size() ? a.size() : b.size();
    for (std::size_t i = 0; i < n; ++i) {
        const char32_t x = upcased(a[i]);
        const char32_t y = upcased(b[i]);
        if (x != y) return x < y ? -1 : 1;
    }
    return a.size() < b.size() ? -1 : (a.size() > b.size() ? 1 : 0);
}

template <typename C>
[[nodiscard]] constexpr bool ordinal_iequals(std::basic_string_view<C> a, std::basic_string_view<C> b) noexcept {
    return a.size() == b.size() && ordinal_icompare(a, b) == 0;
}

}  // namespace case_fold_detail

[[nodiscard]] inline std::u16string rtl_upcase(std::u16string_view text) {
    std::u16string out(text);
    for (char16_t& c : out) c = rtl_upcase(c);
    return out;
}
[[nodiscard]] inline std::wstring rtl_upcase(std::wstring_view text) {
    std::wstring out(text);
    for (wchar_t& c : out) c = static_cast<wchar_t>(case_fold_detail::upcased(c));
    return out;
}

/// CompareStringOrdinal(bIgnoreCase=TRUE) without the CSTR_ offset: both
/// sides through rtl_upcase, then unit values, then length (case_domains_probe
/// "ordinal1"). Registry key and value names and environment variable names
/// match under the same fold (case_domains_probe reg_key, reg_value, env);
/// window classes, window titles and atoms do not (ascii_iequals there).
[[nodiscard]] constexpr int ordinal_icompare(std::u16string_view a, std::u16string_view b) noexcept {
    return case_fold_detail::ordinal_icompare(a, b);
}
[[nodiscard]] constexpr int ordinal_icompare(std::wstring_view a, std::wstring_view b) noexcept {
    return case_fold_detail::ordinal_icompare(a, b);
}
[[nodiscard]] constexpr bool ordinal_iequals(std::u16string_view a, std::u16string_view b) noexcept {
    return case_fold_detail::ordinal_iequals(a, b);
}
[[nodiscard]] constexpr bool ordinal_iequals(std::wstring_view a, std::wstring_view b) noexcept {
    return case_fold_detail::ordinal_iequals(a, b);
}

/// A key for maps of ordinal-ignore-case names: equal exactly when
/// ordinal_iequals is, spelled with lower-case ASCII so ASCII keys read as
/// before. Relies on no unit at or above U+0080 upcasing into ASCII.
[[nodiscard]] inline std::wstring ordinal_lower_key(std::wstring_view text) {
    std::wstring out(text);
    for (wchar_t& c : out) c = static_cast<wchar_t>(ascii_lower(case_fold_detail::upcased(c)));
    return out;
}

// rtl_strings_probe.expected "up" rows.
static_assert(rtl_upcase(u'a') == u'A' && rtl_upcase(u'\u00E9') == u'\u00C9');
static_assert(rtl_upcase(u'\u00B5') == u'\u00B5' && rtl_upcase(u'\u0131') == u'\u0131' &&
              rtl_upcase(u'\u017F') == u'\u017F' && rtl_upcase(u'\u01C5') == u'\u01C5' &&
              rtl_upcase(u'\u03C2') == u'\u03C2' && rtl_upcase(u'\u00DF') == u'\u00DF');
static_assert(rtl_upcase(u'\u01C6') == u'\u01C4' && rtl_upcase(u'\u00FF') == u'\u0178' &&
              rtl_upcase(u'\u2C65') == u'\u023A' && rtl_upcase(u'\uFF41') == u'\uFF21' &&
              rtl_upcase(u'\u24D0') == u'\u24B6' && rtl_upcase(u'\u1D79') == u'\uA77D');

static_assert(ascii_lower('A') == 'a' && ascii_lower('Z') == 'z' && ascii_lower('@') == '@' &&
              ascii_lower('[') == '[' && ascii_lower('a') == 'a');
static_assert(ascii_upper('a') == 'A' && ascii_upper('z') == 'Z' && ascii_upper('`') == '`' &&
              ascii_upper('{') == '{' && ascii_upper('A') == 'A');
static_assert(ascii_lower(u'\u00C9') == u'\u00C9' && ascii_upper(u'\u00E9') == u'\u00E9');
static_assert(ascii_lower(static_cast<char>(0xC9)) == static_cast<char>(0xC9));
static_assert(ascii_iequals("Content-Type", "content-type") && !ascii_iequals("ab", "abc"));
static_assert(ascii_iequals(u"\u00E9X", "\xE9x") && !ascii_iequals(u"\u00C9", u"\u00E9"));
static_assert(ordinal_iequals(u"\u00E4x", u"\u00C4X") && !ordinal_iequals(u"\u00B5x", u"\u039CX"));
static_assert(ordinal_icompare(u"\u00B5x", u"\u039CX") < 0 && ordinal_icompare(u"\u0131x", u"IX") > 0);

}  // namespace vitreo
