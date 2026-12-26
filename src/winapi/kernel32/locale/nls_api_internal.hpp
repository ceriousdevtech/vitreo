// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file nls_api_internal.hpp
/// @brief Guest-facing helpers shared by the NLS export implementations
///        (nls_api.cpp, nls_format.cpp).

#include <vitreo/common.hpp>
#include "winapi/core/export_table.hpp"
#include "winapi/kernel32/locale/locale_string.hpp"
#include "winapi/kernel32/locale/nls_locale_db.hpp"
#include "winapi/kernel32/locale/number_format.hpp"

#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace vitreo::winapi::inline kernel32 {

inline constexpr u32 kNoUserOverride = 0x80000000u;   // LOCALE_NOUSEROVERRIDE
inline constexpr u32 kUseCpAcp = 0x40000000u;         // LOCALE_USE_CP_ACP
inline constexpr u32 kReturnNumber = 0x20000000u;     // LOCALE_RETURN_NUMBER
inline constexpr u32 kReturnGenitive = 0x10000000u;   // LOCALE_RETURN_GENITIVE_NAMES

/// A locale-name argument of an *Ex export, read whole (NULL = user default).
/// Nullopt when Windows rejects it (unreadable, too long, malformed):
/// ERROR_INVALID_PARAMETER.
[[nodiscard]] std::optional<NlsLocale> nls_read_locale_name(Marshaler& m, GuestAddr p);

/// User overrides apply to the user default locale unless @p flags holds
/// LOCALE_NOUSEROVERRIDE.
[[nodiscard]] bool nls_use_overrides(const NlsLocale& loc, u32 flags);

/// The code page an A export converts with: LOCALE_USE_CP_ACP or a locale
/// without an ANSI code page means CP_ACP, otherwise the locale's.
[[nodiscard]] u32 nls_a_code_page(const NlsLocale& loc, u32 flags);

/// UTF-16 -> code page bytes (no terminator added).
[[nodiscard]] std::string nls_to_code_page(u32 cp, std::u16string_view s);
/// Code page bytes -> UTF-16.
[[nodiscard]] std::u16string nls_from_code_page(u32 cp, std::string_view s);

/// Writes @p value plus NUL under the Get*Info / Get*Format buffer rules:
/// cch 0 returns the size, a short buffer fails with
/// ERROR_INSUFFICIENT_BUFFER and writes nothing. Returns the count (0 on
/// failure, LastError set).
[[nodiscard]] i32 nls_write_w(Marshaler& m, GuestAddr buf, i32 cch, std::u16string_view value);
/// The A form: @p bytes plus NUL; a short buffer writes the whole characters
/// that fit (no NUL) before failing (nls_locale_info_probe GLA 411 38 2/3).
[[nodiscard]] i32 nls_write_a(Marshaler& m, GuestAddr buf, i32 cch, u32 cp, std::u16string_view value);

/// Calls a guest enumeration callback with @p text (NUL-terminated, wide or
/// code page @p cp) as the first argument followed by @p extra. Returns the
/// callback's BOOL (EAX).
[[nodiscard]] bool nls_call_enum(Marshaler& m, LocaleStringManager& mgr, GuestAddr proc, bool wide, u32 cp,
                                 std::u16string_view text, std::span<const u64> extra);

/// GetNumberFormat's locale defaults (LOCALE_IDIGITS, ILZERO, SGROUPING,
/// SDECIMAL, STHOUSAND, INEGNUMBER), user overrides applied when @p overrides.
void nls_number_format_defaults(const NlsLocale& loc, bool overrides, NumberFormatSpec& out);

/// The NLS export rows (nls_api.cpp + nls_format.cpp), appended by
/// create_locale_string_thunks.
[[nodiscard]] std::span<const ExportRow<LocaleStringManager>> nls_api_export_rows();
[[nodiscard]] std::span<const ExportRow<LocaleStringManager>> nls_format_export_rows();

}  // namespace vitreo::winapi::kernel32
