// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file nls_locale_db.hpp
/// @brief Windows NLS locale database: every locale name, LCID and alternate
///        sort Windows knows, and the GetLocaleInfoEx / GetCalendarInfoEx
///        values of each.
///
/// Identifiers (names, LCIDs, sorts, neutral/specific flags, parents, maps, code
/// pages) are Windows' own inventory (tools/nls/windows_locale_inventory.txt,
/// measured on winoracle); every localized value is computed from Unicode CLDR by
/// tools/gen_nls_locales.py into nls_locale_table.inc. Contract notes and the
/// documented CLDR-vs-Windows differences.
///
/// STABLE API for the sort path (CompareStringEx / LCMapStringEx sort keys /
/// FindNLSStringEx): nls_locale_record() and nls_locale_record_lcid(). The
/// rest of this header is kernel32-internal.

#include <vitreo/common.hpp>

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace vitreo::winapi::inline kernel32 {

/// The canonical Windows record of one locale, as LocaleNameToLCID,
/// LOCALE_SNAME, LOCALE_SSORTLOCALE and GetNLSVersionEx report it.
struct NlsLocaleRecord {
    /// LOCALE_SNAME: Windows' canonical spelling ("de-DE_phoneb", "zh-CN",
    /// "" for the invariant locale). For a constructed locale (a well-formed
    /// name Windows does not list, e.g. "en-ZZ") the name as given.
    std::u16string name;
    /// LocaleNameToLCID(name, 0): the full LCID including the sort id bits
    /// (0x10407 for de-DE_phoneb); 0x1000 (LOCALE_CUSTOM_UNSPECIFIED) for a
    /// locale without one; 0x7F for the invariant locale.
    u32 lcid = 0;
    /// LOCALE_SSORTLOCALE: the locale whose collation this locale uses
    /// ("de-DE_phoneb", "zh-CN_stroke", "en-US"; the name itself for a
    /// constructed locale).
    std::u16string sort_name;
    /// The sort id of the LCID (bits 16-19: 1 for de-DE_phoneb, 4 for
    /// ja-JP_radstr, 0 for the default sort).
    u32 sort_id = 0;
    /// GetNLSVersionEx: dwEffectiveId and the first DWORD of
    /// guidCustomVersion (the sort table id; 1 is the default table).
    u32 effective_id = 0;
    u32 sort_version_id = 1;
    /// LOCALE_INEUTRAL.
    bool neutral = false;
    /// LOCALE_ICONSTRUCTEDLOCALE: Windows does not list the name; its data
    /// is its nearest listed parent's.
    bool constructed = false;
    /// The name is one EnumSystemLocalesEx lists (IsValidLocaleName TRUE).
    bool listed = false;
};

/// The record for a locale name as the *Ex APIs read it: ASCII case folded,
/// '_' accepted for '-', LOCALE_NAME_INVARIANT ("") and
/// LOCALE_NAME_SYSTEM_DEFAULT ("!x-sys-default-locale", any case) included.
/// Nullopt when Windows rejects the name (malformed: ERROR_INVALID_PARAMETER).
[[nodiscard]] std::optional<NlsLocaleRecord> nls_locale_record(std::u16string_view name);

/// The record for an LCID as GetLocaleInfoW reads it (LOCALE_USER_DEFAULT,
/// LOCALE_SYSTEM_DEFAULT, LOCALE_CUSTOM_DEFAULT, neutral LCIDs and
/// sort-qualified LCIDs included). Nullopt for an LCID Windows rejects.
[[nodiscard]] std::optional<NlsLocaleRecord> nls_locale_record_lcid(u32 lcid);

// ---------------------------------------------------------------------------
// kernel32-internal
// ---------------------------------------------------------------------------

/// A resolved locale: a row of the generated table plus what a constructed
/// locale changes on top of it.
struct NlsLocale {
    int row = -1;                 ///< the listed locale whose values answer
    std::u16string name;          ///< LOCALE_SNAME
    bool constructed = false;
    std::u16string parent;        ///< constructed: LOCALE_SPARENT
    bool region_known = true;     ///< constructed: the region subtag is a listed region
    bool language_known = true;   ///< constructed: the language is listed
};

/// Resolve a name (as nls_locale_record). Nullopt = malformed.
[[nodiscard]] std::optional<NlsLocale> nls_resolve_name(std::u16string_view name);
/// Resolve an LCID (as nls_locale_record_lcid). Nullopt = rejected.
[[nodiscard]] std::optional<NlsLocale> nls_resolve_lcid(u32 lcid);

/// The user default locale (host-derived, see nls_user_default.cpp) and the
/// system default locale. Both always resolve.
[[nodiscard]] const NlsLocale& nls_user_default();
[[nodiscard]] const NlsLocale& nls_system_default();
/// True when @p loc is the user default locale (user overrides apply).
[[nodiscard]] bool nls_is_user_default(const NlsLocale& loc);

/// GetLocaleInfoEx value of @p lctype (no modifier bits) for @p loc.
/// @p genitive selects LOCALE_RETURN_GENITIVE_NAMES. Nullopt when Windows
/// does not accept the LCType (ERROR_INVALID_FLAGS). @p user_override applies
/// the host user overrides of the user default locale.
[[nodiscard]] std::optional<std::u16string> nls_locale_value(const NlsLocale& loc, u32 lctype,
                                                             bool genitive, bool user_override);

/// True when @p lctype accepts LOCALE_RETURN_NUMBER; @p hex is set for the
/// LCTypes whose number is the hexadecimal string (LOCALE_ILANGUAGE,
/// LOCALE_IDEFAULTLANGUAGE).
[[nodiscard]] bool nls_lctype_numeric(u32 lctype, bool* hex);

/// The ANSI code page of @p loc (LOCALE_IDEFAULTANSICODEPAGE; 0 = none, the
/// A forms then fall back to CP_ACP).
[[nodiscard]] u32 nls_locale_ansi_code_page(const NlsLocale& loc);

/// Calendars of @p loc in EnumCalendarInfo order (the default first).
[[nodiscard]] std::span<const u16> nls_locale_calendars(const NlsLocale& loc);

/// GetCalendarInfoEx value (no modifier bits) of @p cal_type in calendar
/// @p calid of @p loc. Nullopt when the locale does not have the calendar
/// (ERROR_INVALID_PARAMETER) -- except CAL_ITWODIGITYEARMAX, which every
/// calendar id answers.
[[nodiscard]] std::optional<std::u16string> nls_calendar_value(const NlsLocale& loc, u32 calid,
                                                               u32 cal_type, bool genitive,
                                                               bool user_override);

/// The strings EnumCalendarInfoExEx reports for one CALTYPE of one calendar:
/// several for CAL_SSHORTDATE / CAL_SLONGDATE / CAL_SYEARMONTH /
/// CAL_SERASTRING / CAL_SABBREVERASTRING / CAL_IYEAROFFSETRANGE, one otherwise.
[[nodiscard]] std::vector<std::u16string> nls_calendar_enum_values(const NlsLocale& loc, u32 calid,
                                                                   u32 cal_type, bool user_override);

enum class NlsDateList { Short, Long, YearMonth, MonthDay };
/// EnumDateFormatsExEx strings of one calendar.
[[nodiscard]] std::vector<std::u16string> nls_date_formats(const NlsLocale& loc, u32 calid,
                                                           NlsDateList which, bool user_override);
/// EnumTimeFormatsEx strings (TIME_NOSECONDS selects the short forms).
[[nodiscard]] std::vector<std::u16string> nls_time_formats(const NlsLocale& loc, bool no_seconds,
                                                           bool user_override);

/// The Japanese eras a Japanese-calendar date is formatted with, oldest
/// first: (start year, month, day, era name, abbreviated era name).
struct NlsEra {
    u16 year, month, day;
    std::u16string name, abbrev;
};
[[nodiscard]] std::vector<NlsEra> nls_calendar_eras(const NlsLocale& loc, u32 calid);

/// The listed locales in EnumSystemLocalesEx order: name and the dwFlags
/// the callback receives. @p select is the dwFlags argument (already
/// validated); the invariant locale is in LOCALE_NEUTRALDATA, not in
/// LOCALE_SPECIFICDATA.
struct NlsEnumEntry {
    std::u16string_view name;
    u32 flags;
};
[[nodiscard]] std::vector<NlsEnumEntry> nls_enum_locales_ex(u32 select);
/// EnumSystemLocalesW: the 8-hex-digit strings for @p flags, or nullopt when
/// Windows fails the flags (ERROR_INVALID_FLAGS).
[[nodiscard]] std::optional<std::vector<std::u16string_view>> nls_enum_locales_w(u32 flags);
/// IsValidLocale(lcid, flags).
[[nodiscard]] bool nls_is_valid_locale(u32 lcid, u32 flags);
/// LCIDToLocaleName name for @p lcid with @p allow_neutral, nullopt on failure.
[[nodiscard]] std::optional<std::u16string> nls_lcid_to_name(u32 lcid, bool allow_neutral);
/// LocaleNameToLCID(name, flags): 0 with *err set on failure.
[[nodiscard]] u32 nls_name_to_lcid(std::u16string_view name, bool allow_neutral, u32* err);
/// ResolveLocaleName: the best listed specific locale for @p name ("" when
/// there is none).
[[nodiscard]] std::optional<std::u16string> nls_resolve_locale_name(std::u16string_view name);

/// Generated-table versions (for diagnostics and the doc).
[[nodiscard]] std::string_view nls_cldr_version();

}  // namespace vitreo::winapi::kernel32
