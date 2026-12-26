// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file nls_user_default.hpp
/// @brief The user default locale and its user overrides, taken from the
///        host (macOS) locale settings.
///
/// Windows answers GetUserDefaultLocaleName with the locale chosen in Region
/// settings, and applies the values a user changed there (decimal and group
/// separators, date and time formats, first day of week, measurement) to that
/// locale only, unless the caller passes LOCALE_NOUSEROVERRIDE. Vitreo reads
/// the same choices from the host: the user locale from CFLocaleCopyCurrent,
/// the overrides from the global preferences a user sets in System Settings ›
/// General › Language & Region (AppleICUNumberSymbols,
/// AppleICUDateFormatStrings, AppleICUTimeFormatStrings, AppleICUForce24HourTime,
/// AppleICUForce12HourTime, AppleFirstWeekday, AppleMeasurementUnits). A value
/// the user did not change is not an override: the locale's own (CLDR) value
/// answers, exactly as on Windows.

#include <vitreo/common.hpp>

#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace vitreo::winapi::inline kernel32 {

/// The user override of @p lctype when @p row is the user default locale's
/// row; nullopt otherwise.
[[nodiscard]] std::optional<std::u16string> nls_user_override_value(int row, u32 lctype);
/// The user override of a CALTYPE of the user default locale's default
/// calendar (CAL_SSHORTDATE / CAL_SLONGDATE / CAL_SYEARMONTH / CAL_SMONTHDAY).
[[nodiscard]] std::optional<std::u16string> nls_user_override_calendar_value(int row, u32 calid, u32 cal_type);

/// Converts a CLDR (ICU) date/time pattern to a Windows picture string, the
/// mapping tools/gen_nls_locales.py applies to the generated data: fields
/// map to d/dd/ddd/dddd, M..MMMM, y/yy/yyyy, gg, h/hh/H/HH, m/mm, s/ss, tt;
/// zone, fraction, quarter and week fields are dropped with the literal text
/// that only separated them; literal runs holding letters are quoted.
/// @p force_year4 maps 'y' and 'yy' to "yyyy" (the short-date rule).
[[nodiscard]] std::u16string nls_cldr_to_windows_picture(std::u16string_view pattern, bool force_year4);

/// Test hook: make @p name the user default locale with exactly
/// @p overrides (LCType -> value), replacing the host's. An empty name
/// restores the host-derived default.
void nls_set_user_default_for_testing(std::u16string_view name,
                                      std::vector<std::pair<u32, std::u16string>> overrides);

}  // namespace vitreo::winapi::kernel32
