#pragma once
/// @file vbs_convert.hpp
/// @brief VBScript's type coercions (the C* conversion functions, implicit
/// conversions of the operators), its default string forms of numbers and
/// dates, string-to-number and string-to-date parsing, and date arithmetic.
///
/// Contract: VBScript Language Reference (CBool..CStr, "VBScript Data
/// Types", Date/Time functions) and oleaut32's VarXxxFromStr/VarBstrFromXxx
/// rules VBScript applies; every case those documents leave open is measured
/// with cscript (tools/oracle_probe/vbscript/scripts/literals, conversions,
/// numfmt, dates, formatting.vbs). Locale-dependent forms read a LocaleInfo
/// (the user default locale through Vitreo's NLS, vbs_locale.cpp).

#include "winapi/script/vbscript/vbs_error.hpp"
#include "winapi/script/vbscript/vbs_value.hpp"

#include <array>
#include <optional>
#include <string>
#include <vector>

namespace vitreo::winapi::vbscript {

/// The GetLocaleInfo values VBScript's conversions and Format* functions use.
struct LocaleInfo {
    u32 lcid{0x0409};
    std::u16string decimal{u"."};
    std::u16string thousand{u","};
    std::vector<int> grouping{3};      ///< LOCALE_SGROUPING sizes, nearest first; trailing 0 stops
    int num_digits{2};                 ///< LOCALE_IDIGITS
    bool leading_zero{true};           ///< LOCALE_ILZERO
    int negative_number{1};            ///< LOCALE_INEGNUMBER
    std::u16string negative_sign{u"-"};
    std::u16string currency{u"$"};
    int currency_digits{2};            ///< LOCALE_ICURRDIGITS
    int positive_currency{0};          ///< LOCALE_ICURRENCY
    int negative_currency{0};          ///< LOCALE_INEGCURR
    std::u16string mon_decimal{u"."};
    std::u16string mon_thousand{u","};
    std::vector<int> mon_grouping{3};
    std::u16string short_date{u"M/d/yyyy"};
    std::u16string long_date{u"dddd, MMMM d, yyyy"};
    std::u16string long_time{u"h:mm:ss tt"};
    std::u16string am{u"AM"};
    std::u16string pm{u"PM"};
    std::array<std::u16string, 12> months;
    std::array<std::u16string, 12> abbrev_months;
    std::array<std::u16string, 7> days;        ///< Sunday first
    std::array<std::u16string, 7> abbrev_days;
    int first_day_of_week{6};          ///< LOCALE_IFIRSTDAYOFWEEK (0 = Monday)
    int first_week_of_year{0};         ///< LOCALE_IFIRSTWEEKOFYEAR
    int two_digit_year_max{2049};      ///< CAL_ITWODIGITYEARMAX
    int date_order{0};                 ///< LOCALE_IDATE: 0 MDY, 1 DMY, 2 YMD

    /// en-US as Windows 11 reports it (the conformance tests' locale).
    [[nodiscard]] static const LocaleInfo& en_us();
};

/// The user default locale's values from Vitreo's NLS (vbs_locale.cpp);
/// en_us() when the NLS has no record for @p lcid.
[[nodiscard]] LocaleInfo locale_info(u32 lcid);
/// GetUserDefaultLCID from Vitreo's NLS.
[[nodiscard]] u32 user_default_lcid();
/// LCMapString LCMAP_LOWERCASE / LCMAP_UPPERCASE.
[[nodiscard]] std::u16string lower(std::u16string_view s);
[[nodiscard]] std::u16string upper(std::u16string_view s);

// ---- numbers ----------------------------------------------------------------

/// Banker's rounding to an integer (VBScript's CInt/CLng/CByte rounding).
[[nodiscard]] double round_even(double x);
/// A Double as Currency (int64 scaled by 10,000), rounded half even on the
/// exact binary value (measured: CCur(-0.00005) is -0.0001, the Double
/// being just below -0.00005); error 6 outside the Currency range.
[[nodiscard]] i64 cy_from_double(double d);

/// Parse a numeric string the way VBScript converts String to Double
/// (whitespace, a leading or trailing sign, parentheses, the currency
/// symbol, thousand separators, &H/&O radix prefixes, exponents with E or D).
[[nodiscard]] std::optional<double> parse_number(std::u16string_view s, const LocaleInfo& loc);

/// Default string form of a Double (15 significant digits) and Single (7).
[[nodiscard]] std::u16string format_r8(double d, const LocaleInfo& loc);
[[nodiscard]] std::u16string format_r4(float f, const LocaleInfo& loc);
/// Default string form of a Currency (int64 scaled by 10,000).
[[nodiscard]] std::u16string format_cy(i64 scaled, const LocaleInfo& loc);

/// The value as a Double; Null is error 94, an unparsable string 13.
[[nodiscard]] double to_r8(const Value& v, const LocaleInfo& loc);
/// Coercions of the C* functions, with their overflow (6) and type (13)
/// failures.
[[nodiscard]] Value to_i2(const Value& v, const LocaleInfo& loc);
[[nodiscard]] Value to_i4(const Value& v, const LocaleInfo& loc);
[[nodiscard]] Value to_ui1(const Value& v, const LocaleInfo& loc);
[[nodiscard]] Value to_r4v(const Value& v, const LocaleInfo& loc);
[[nodiscard]] Value to_r8v(const Value& v, const LocaleInfo& loc);
[[nodiscard]] Value to_cy(const Value& v, const LocaleInfo& loc);
[[nodiscard]] Value to_datev(const Value& v, const LocaleInfo& loc);
[[nodiscard]] bool to_bool(const Value& v, const LocaleInfo& loc);
/// CStr: Null is error 94.
[[nodiscard]] std::u16string to_bstr(const Value& v, const LocaleInfo& loc);
/// The string the & operator and messages use (Null and Empty are "").
[[nodiscard]] std::u16string default_string(const Value& v, const LocaleInfo& loc);
/// Integer value of a subscript / count argument (rounded half even,
/// overflow outside Long).
[[nodiscard]] i32 to_long(const Value& v, const LocaleInfo& loc);

/// True when a numeric string or numeric value (IsNumeric).
[[nodiscard]] bool is_numeric(const Value& v, const LocaleInfo& loc);

// ---- dates ------------------------------------------------------------------

struct DateParts {
    int year{1899}, month{12}, day{30};
    int hour{0}, minute{0}, second{0};
    int weekday{0};  ///< 0 = Sunday
};

inline constexpr double kMinDate = -657434.0;            ///< 1/1/100
inline constexpr double kMaxDate = 2958465.99999999;     ///< 12/31/9999 23:59:59

/// Split a DATE (rounded to the second); false outside the DATE range.
[[nodiscard]] bool date_split(double date, DateParts& out);
/// Day number of a proleptic Gregorian date (months and days may overflow
/// and are normalised as DateSerial does).
[[nodiscard]] double serial_date(i64 year, i64 month, i64 day);
[[nodiscard]] double serial_time(i64 hour, i64 minute, i64 second);
/// Combine a day number and a time fraction into a DATE (negative days keep
/// a positive time part).
[[nodiscard]] double make_date(double days, double time);
/// Days part / time fraction of a DATE.
[[nodiscard]] double date_days(double date);
[[nodiscard]] double date_time(double date);
/// Expand a two-digit year per the locale's CAL_ITWODIGITYEARMAX.
[[nodiscard]] int expand_year(int year, const LocaleInfo& loc);
/// Parse a date/time string (CDate, IsDate, DateValue, TimeValue); nullopt
/// when it is not one.
[[nodiscard]] std::optional<double> parse_date(std::u16string_view s, const LocaleInfo& loc);
/// Default string of a DATE (short date and/or long time).
[[nodiscard]] std::u16string format_date(double date, const LocaleInfo& loc);
/// A GetDateFormat/GetTimeFormat picture (d dd ddd dddd M MM MMM MMMM y yy
/// yyyy h hh H HH m mm s ss t tt, quoted literals).
[[nodiscard]] std::u16string format_picture(double date, std::u16string_view picture, const LocaleInfo& loc);
/// The local time now as a DATE, and seconds since midnight (Timer).
[[nodiscard]] double now_date();
[[nodiscard]] float timer_seconds();

}  // namespace vitreo::winapi::vbscript
