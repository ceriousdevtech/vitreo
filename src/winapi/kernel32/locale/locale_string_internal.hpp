#pragma once
/// @file locale_string_internal.hpp
/// @brief Shared surface between locale_string.cpp and its export table.
///
/// Private to kernel32's locale implementation. Four constants, because four
/// constants are what both halves need.

#include <vitreo/common.hpp>
#include "winapi/fwd.hpp"

namespace vitreo::winapi::inline kernel32 {

// CompareString does not return the -1/0/+1 a C programmer expects. Its three
// results are 1, 2 and 3, and 0 means the call failed -- so a caller that treats
// the return as a sign reads "less than" for every successful comparison.
inline constexpr i32 CSTR_LESS_THAN    = 1;
inline constexpr i32 CSTR_EQUAL        = 2;
inline constexpr i32 CSTR_GREATER_THAN = 3;

// CompareString(Ex) dwCmpFlags -- Learn stringapiset / winnls.
inline constexpr u32 NORM_IGNORECASE            = 0x00000001;
inline constexpr u32 NORM_IGNORENONSPACE         = 0x00000002;
inline constexpr u32 NORM_IGNORESYMBOLS          = 0x00000004;
inline constexpr u32 SORT_DIGITSASNUMBERS        = 0x00000008;
inline constexpr u32 LINGUISTIC_IGNORECASE       = 0x00000010;
inline constexpr u32 LINGUISTIC_IGNOREDIACRITIC  = 0x00000020;
inline constexpr u32 SORT_STRINGSORT             = 0x00001000;
inline constexpr u32 NORM_IGNOREKANATYPE         = 0x00010000;
inline constexpr u32 NORM_IGNOREWIDTH            = 0x00020000;
inline constexpr u32 NORM_LINGUISTIC_CASING      = 0x08000000;

inline constexpr u32 kCompareStringValidFlags =
    NORM_IGNORECASE | NORM_IGNORENONSPACE | NORM_IGNORESYMBOLS |
    SORT_DIGITSASNUMBERS | LINGUISTIC_IGNORECASE | LINGUISTIC_IGNOREDIACRITIC |
    SORT_STRINGSORT | NORM_IGNOREKANATYPE | NORM_IGNOREWIDTH |
    NORM_LINGUISTIC_CASING;

class LocaleStringManager;

// The sort-path exports that read their own arguments (locale_string.cpp).
// Each returns the API result with the last error set on failure.
[[nodiscard]] i32 nls_compare_string_ex(Marshaler& m);        // CompareStringEx
[[nodiscard]] i32 nls_find_nls_string(Marshaler& m, bool ex); // FindNLSString / FindNLSStringEx
[[nodiscard]] i32 nls_is_nls_defined_string(Marshaler& m);    // IsNLSDefinedString
/// lstrcmpA/W (@p ignore_case false) and lstrcmpiA/W.
[[nodiscard]] i32 nls_lstrcmp(Marshaler& m, bool ansi, bool ignore_case);

// GetThreadUILanguage. The first LANGID from the thread preferred UI list,
// or the user-default UI language when the thread has not set one.
[[nodiscard]] u32 thread_ui_language(const LocaleStringManager& mgr);

// SetThreadUILanguage. The LANGID result; LastError is set on success
// (ERROR_SUCCESS) and on failure.
[[nodiscard]] u32 set_thread_ui_language(const LocaleStringManager& mgr, u32 langid);

// SetThreadPreferredUILanguages. FALSE means the call failed; LastError is
// already set (ERROR_INVALID_PARAMETER or ERROR_NOACCESS).
[[nodiscard]] bool set_thread_preferred_ui_languages(
    const LocaleStringManager& mgr, Marshaler& m, u32 flags,
    GuestAddr languages, GuestAddr count_ptr);

// GetThreadPreferredUILanguages. FALSE means the call failed; LastError is
// already set.
[[nodiscard]] bool get_thread_preferred_ui_languages(
    const LocaleStringManager& mgr, Marshaler& m, u32 flags,
    GuestAddr count_ptr, GuestAddr buffer, GuestAddr cch_ptr);

} // namespace vitreo::winapi::kernel32
