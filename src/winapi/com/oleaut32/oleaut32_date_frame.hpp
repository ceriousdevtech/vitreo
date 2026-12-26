// SPDX-License-Identifier: LGPL-2.1-only
#pragma once
/// @file oleaut32_date_frame.hpp
/// @brief oleaut32 ordinals #184 SystemTimeToVariantTime, #114
///        VarBstrFromDate and #417 OleCreatePropertyFrame
///        (oleaut32_date_frame.cpp). Ordinals and x86 decorations from the
///        SDK 10.0.26100.0 oleaut32.lib (x86 _SystemTimeToVariantTime@8,
///        _VarBstrFromDate@20, _OleCreatePropertyFrame@44; x64 the same
///        ordinals) and the System32 / SysWOW64 oleaut32.dll export tables.

#include <vitreo/common.hpp>
#include "winapi/core/thunk_registry.hpp"

#include <functional>
#include <optional>
#include <string>

namespace vitreo::winapi::inline oleaut32 {

class OleAut32Manager;

namespace oleaut_date {

/// A SYSTEMTIME's fields (wDayOfWeek is filled from the date).
struct Civil {
    u16 year = 0, month = 0, day_of_week = 0, day = 0, hour = 0, minute = 0, second = 0;
};

/// SystemTimeToVariantTime: nullopt for a field out of range (FALSE).
[[nodiscard]] std::optional<double> system_time_to_variant(const Civil& st);

/// A DATE split into its day and time of day, rounded to the second, or
/// nullopt outside VarBstrFromDate's range (-657435, 2958466).
struct Split {
    Civil civil;
    i64 day_number = 0;   ///< days since 1899-12-30
    u32 seconds = 0;      ///< time of day
};
[[nodiscard]] std::optional<Split> split_date(double date);

/// The tabular Islamic (Hijri) date of @p day_number (astronomical epoch,
/// no adjustment), clamped to 1/1/1 before the epoch.
[[nodiscard]] Civil hijri_from_day(i64 day_number);

/// The NLS answers VarBstrFromDate is built from: GetLocaleInfoW(lcid,
/// lctype | (dwFlags & LOCALE_NOUSEROVERRIDE)), GetDateFormatW(lcid, flags,
/// st, picture or NULL with DATE_SHORTDATE) and GetTimeFormatW(lcid, flags,
/// st, NULL). nullopt is the call's failure.
struct Nls {
    std::function<std::optional<std::u16string>(u32 lctype)> locale_info;
    std::function<std::optional<std::u16string>(const Civil&, const std::u16string* picture)> date;
    std::function<std::optional<std::u16string>(const Civil&)> time;
};

struct Result {
    u32 hr = 0;
    std::u16string text;
};

/// VarBstrFromDate's text for @p date under @p flags (VAR_*, LOCALE_*).
[[nodiscard]] Result bstr_from_date(double date, u32 flags, const Nls& nls);

} // namespace oleaut_date

/// The #114 / #184 / #417 export rows and the property frame's internal
/// dialog procedure, sheet callback and IPropertyPageSite methods.
void append_date_frame_exports(DllExports& exports, OleAut32Manager& mgr);

} // namespace vitreo::winapi::oleaut32
