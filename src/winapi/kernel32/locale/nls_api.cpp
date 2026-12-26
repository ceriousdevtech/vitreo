// SPDX-License-Identifier: LGPL-2.1-only

/// @file nls_api.cpp
/// @brief kernel32 NLS locale exports over the locale database:
///        GetLocaleInfo(Ex/W/A), GetCalendarInfo(Ex/W/A), EnumCalendarInfo*,
///        EnumDateFormats*, EnumTimeFormats*, EnumSystemLocales*, the name /
///        LCID maps, ResolveLocaleName, the default-locale queries and
///        GetNLSVersion(Ex).
///
/// Every error, size and flag rule below is measured on winoracle (x86 and
/// x64 identical): tools/oracle_probe/nls_locale_info_probe.expected (GLX /
/// GLW / GLA / N2L / L2N / VALIDNAME), nls_calendar_probe.expected (GCI /
/// ECAL / EDF / ETF / NLSV / RESOLVE / DEFAULT, ERR lines) and
/// tools/nls/windows_locale_inventory.txt (ENUMEX / ENUMW / VALID / L2N).

#include "winapi/kernel32/locale/nls_api_internal.hpp"
#include "winapi/kernel32/locale/nls_user_default.hpp"

#include "core/memory/guest_memory.hpp"
#include "winapi/core/guest_text.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/nls/codepage_convert.hpp"
#include "vitreo/case_fold.hpp"

#include <cstring>
#include <string>
#include <vector>

namespace vitreo::winapi::inline kernel32 {

using error_codes::ERROR_INSUFFICIENT_BUFFER;
using error_codes::ERROR_INVALID_FLAGS;
using error_codes::ERROR_INVALID_PARAMETER;

constexpr u32 ERROR_CALL_NOT_IMPLEMENTED_ = 120;

// ---------------------------------------------------------------------------
// Shared helpers
// ---------------------------------------------------------------------------

std::optional<NlsLocale> nls_read_locale_name(Marshaler& m, GuestAddr p) {
    if (p == 0) return nls_user_default();
    auto name = guest_text::read_u16z(m.memory(), p, 512, guest_text::OnFault::Fail, guest_text::OnCap::Fail);
    if (!name) return std::nullopt;
    return nls_resolve_name(*name);
}

bool nls_use_overrides(const NlsLocale& loc, u32 flags) {
    return (flags & kNoUserOverride) == 0 && nls_is_user_default(loc);
}

u32 nls_a_code_page(const NlsLocale& loc, u32 flags) {
    if (flags & kUseCpAcp) return codepage::kCpAcp;
    const u32 cp = nls_locale_ansi_code_page(loc);
    return cp == 0 ? codepage::kCpAcp : cp;
}

std::string nls_to_code_page(u32 cp, std::u16string_view s) {
    if (s.empty()) return {};
    std::vector<u16> units(s.begin(), s.end());
    auto q = codepage::wide_to_multi_byte(cp, 0, units.data(), units.size(), nullptr, 0, nullptr, false);
    if (!q.ok()) {
        q = codepage::wide_to_multi_byte(codepage::kCpAcp, 0, units.data(), units.size(), nullptr, 0, nullptr, false);
        cp = codepage::kCpAcp;
    }
    std::string out(q.count, '\0');
    auto r = codepage::wide_to_multi_byte(cp, 0, units.data(), units.size(), reinterpret_cast<u8*>(out.data()),
                                          out.size(), nullptr, false);
    out.resize(r.ok() ? r.count : 0);
    return out;
}

std::u16string nls_from_code_page(u32 cp, std::string_view s) {
    if (s.empty()) return {};
    std::vector<u16> units(s.size() * 2 + 2);
    auto r = codepage::multi_byte_to_wide(cp, 0, reinterpret_cast<const u8*>(s.data()), s.size(), units.data(),
                                          units.size());
    if (!r.ok()) return {};
    return std::u16string(units.begin(), units.begin() + static_cast<std::ptrdiff_t>(r.count));
}

i32 nls_write_w(Marshaler& m, GuestAddr buf, i32 cch, std::u16string_view value) {
    const i32 need = static_cast<i32>(value.size()) + 1;
    if (cch == 0) return need;
    if (cch < need) {
        set_last_error(ERROR_INSUFFICIENT_BUFFER);
        return 0;
    }
    for (usize i = 0; i <= value.size(); ++i) {
        const u16 u = i < value.size() ? static_cast<u16>(value[i]) : 0;
        if (m.memory().write_u16(buf + i * 2, u).is_err()) {
            set_last_error(error_codes::ERROR_NOACCESS);
            return 0;
        }
    }
    return need;
}

i32 nls_write_a(Marshaler& m, GuestAddr buf, i32 cch, u32 cp, std::u16string_view value) {
    const std::string bytes = nls_to_code_page(cp, value);
    const i32 need = static_cast<i32>(bytes.size()) + 1;
    if (cch == 0) return need;
    if (cch < need) {
        // The whole characters that fit are written, without a NUL.
        usize fit = 0;
        for (usize k = 0; k < value.size(); ++k) {
            const usize n = nls_to_code_page(cp, value.substr(0, k + 1)).size();
            if (n > static_cast<usize>(cch)) break;
            fit = n;
        }
        (void)m.memory().write_bytes(buf, reinterpret_cast<const Byte*>(bytes.data()), fit);
        set_last_error(ERROR_INSUFFICIENT_BUFFER);
        return 0;
    }
    (void)m.memory().write_bytes(buf, reinterpret_cast<const Byte*>(bytes.data()), bytes.size());
    (void)m.memory().write_u8(buf + bytes.size(), 0);
    return need;
}

bool nls_call_enum(Marshaler& m, LocaleStringManager& mgr, GuestAddr proc, bool wide, u32 cp, std::u16string_view text,
                   std::span<const u64> extra) {
    const GuestAddr scratch = mgr.enum_scratch(m);
    if (scratch == 0) return false;
    if (wide) {
        const usize n = std::min<usize>(text.size(), 0x7fe);
        for (usize i = 0; i < n; ++i) (void)m.memory().write_u16(scratch + i * 2, static_cast<u16>(text[i]));
        (void)m.memory().write_u16(scratch + n * 2, 0);
    } else {
        std::string b = nls_to_code_page(cp, text);
        if (b.size() > 0xffe) b.resize(0xffe);
        (void)m.memory().write_bytes(scratch, reinterpret_cast<const Byte*>(b.data()), b.size());
        (void)m.memory().write_u8(scratch + b.size(), 0);
    }
    u64 args[8] = {static_cast<u64>(scratch)};
    usize n = 1;
    for (u64 e : extra) {
        if (n < 8) args[n++] = e;
    }
    const bool is64 = m.cpu_is_64bit();
    if (!is64) {
        for (usize i = 1; i < n; ++i) args[i] &= 0xffffffffull;
    }
    return static_cast<u32>(mgr.call_guest(proc, args, n, is64)) != 0;
}

namespace {

void fail(Marshaler& m, u32 err) {
    set_last_error(err);
    m.set_return(0);
}

u32 parse_number(std::u16string_view s, bool hex) {
    u32 v = 0;
    bool neg = false;
    usize i = 0;
    if (!hex && !s.empty() && s[0] == u'-') { neg = true; i = 1; }
    for (; i < s.size(); ++i) {
        const char16_t c = s[i];
        u32 d;
        if (c >= u'0' && c <= u'9') d = static_cast<u32>(c - u'0');
        else if (hex && c >= u'a' && c <= u'f') d = 10 + static_cast<u32>(c - u'a');
        else if (hex && c >= u'A' && c <= u'F') d = 10 + static_cast<u32>(c - u'A');
        else break;
        v = hex ? (v << 4) | d : v * 10 + d;
    }
    return neg ? static_cast<u32>(-static_cast<i32>(v)) : v;
}

// ---------------------------------------------------------------------------
// GetLocaleInfo
// ---------------------------------------------------------------------------

constexpr u32 kLocaleModifiers = kNoUserOverride | kUseCpAcp | kReturnNumber | kReturnGenitive;
// LCType bit 16 is accepted and ignored (GLX ru-RU 1000e: LOCALE_SDECIMAL);
// 0x01000000 and LOCALE_ALLOW_NEUTRAL_NAMES are not (ERROR_INVALID_FLAGS).
constexpr u32 kLocaleIgnoredBits = 0x00010000u;
constexpr u32 LOCALE_FONTSIGNATURE = 0x58;

enum class Width { W, A, Ex };

/// The GetLocaleInfo body after the locale resolved: LCType, modifiers and
/// buffer rules (GLX/GLW/GLA lines).
i32 locale_info(Marshaler& m, const NlsLocale& loc, u32 lctype, GuestAddr buf, i32 cch, Width width) {
    if (cch < 0 || (buf == 0 && cch > 0)) {
        set_last_error(ERROR_INVALID_PARAMETER);
        return 0;
    }
    const u32 type = lctype & ~(kLocaleModifiers | kLocaleIgnoredBits);
    const bool number = (lctype & kReturnNumber) != 0;
    const bool genitive = (lctype & kReturnGenitive) != 0;
    const bool overrides = nls_use_overrides(loc, lctype);
    auto value = nls_locale_value(loc, type, genitive, overrides);
    if (!value) {
        set_last_error(ERROR_INVALID_FLAGS);
        return 0;
    }
    if (number) {
        bool hex = false;
        if (!nls_lctype_numeric(type, &hex)) {
            set_last_error(ERROR_INVALID_FLAGS);
            return 0;
        }
        // The DWORD counts as two WCHARs (W) or four bytes (A).
        const i32 need = width == Width::A ? 4 : 2;
        if (cch == 0) return need;
        if (cch < need) {
            set_last_error(ERROR_INSUFFICIENT_BUFFER);
            return 0;
        }
        (void)m.memory().write_u32(buf, parse_number(*value, hex));
        return need;
    }
    if (type == LOCALE_FONTSIGNATURE) {
        // A LOCALESIGNATURE: 16 WCHARs (32 bytes) without a terminator, the
        // same bytes in the A form (GLX/GLA 58).
        const i32 need = width == Width::A ? 32 : 16;
        if (cch == 0) return need;
        if (cch < need) {
            set_last_error(ERROR_INSUFFICIENT_BUFFER);
            return 0;
        }
        for (usize i = 0; i < 16; ++i) {
            const u16 u = i < value->size() ? static_cast<u16>((*value)[i]) : 0;
            (void)m.memory().write_u16(buf + i * 2, u);
        }
        return need;
    }
    if (width == Width::A) return nls_write_a(m, buf, cch, nls_a_code_page(loc, lctype), *value);
    return nls_write_w(m, buf, cch, *value);
}

void kernel32_GetLocaleInfoEx(Marshaler& m) {
    const auto loc = nls_read_locale_name(m, m.arg_ptr(0));
    if (!loc) return fail(m, ERROR_INVALID_PARAMETER);
    m.set_return(static_cast<u32>(locale_info(m, *loc, m.arg32(1), m.arg_ptr(2), static_cast<i32>(m.arg32(3)), Width::Ex)));
}

void locale_info_lcid(Marshaler& m, Width w) {
    const auto loc = nls_resolve_lcid(m.arg32(0));
    if (!loc) return fail(m, ERROR_INVALID_PARAMETER);
    m.set_return(static_cast<u32>(locale_info(m, *loc, m.arg32(1), m.arg_ptr(2), static_cast<i32>(m.arg32(3)), w)));
}
void kernel32_GetLocaleInfoW(Marshaler& m) { locale_info_lcid(m, Width::W); }
void kernel32_GetLocaleInfoA(Marshaler& m) { locale_info_lcid(m, Width::A); }

// ---------------------------------------------------------------------------
// GetCalendarInfo
// ---------------------------------------------------------------------------

constexpr u32 CAL_ICALINTVALUE = 0x01;
constexpr u32 CAL_IYEAROFFSETRANGE = 0x03;
constexpr u32 CAL_ITWODIGITYEARMAX = 0x30;
constexpr u32 CAL_SENGLISHERANAME = 0x3b;
constexpr u32 CAL_SENGLISHABBREVERANAME = 0x3c;
constexpr u32 CAL_SJAPANESEERAFIRSTYEAR = 0x3d;
constexpr u32 kCalModifiers = kNoUserOverride | kUseCpAcp | kReturnNumber | kReturnGenitive;

bool cal_numeric(u32 t) { return t == CAL_ICALINTVALUE || t == CAL_IYEAROFFSETRANGE || t == CAL_ITWODIGITYEARMAX; }

/// nls_calendar_probe ERR GCI: parameter checks first, then the CALTYPE
/// range, then the calendar (every calendar id 1-23 answers
/// CAL_ITWODIGITYEARMAX), then the English era names (ERROR_INVALID_FLAGS)
/// and the types the calendar lacks.
i32 calendar_info(Marshaler& m, const NlsLocale& loc, u32 calid, u32 cal_type, GuestAddr data, i32 cch, GuestAddr value,
                  bool wide) {
    const bool number = (cal_type & kReturnNumber) != 0;
    if (number) {
        if (data != 0 || cch != 0 || value == 0) {
            set_last_error(ERROR_INVALID_PARAMETER);
            return 0;
        }
    } else if (value != 0 || cch < 0 || (data == 0 && cch > 0)) {
        set_last_error(ERROR_INVALID_PARAMETER);
        return 0;
    }
    const u32 base = cal_type & ~kCalModifiers;
    if (base == 0 || base > CAL_SJAPANESEERAFIRSTYEAR) {
        set_last_error(ERROR_INVALID_FLAGS);
        return 0;
    }
    const bool overrides = nls_use_overrides(loc, cal_type);
    const bool genitive = (cal_type & kReturnGenitive) != 0;
    if (base != CAL_ITWODIGITYEARMAX) {
        const auto cals = nls_locale_calendars(loc);
        if (std::find(cals.begin(), cals.end(), calid) == cals.end()) {
            set_last_error(ERROR_INVALID_PARAMETER);
            return 0;
        }
    }
    if (base == CAL_SENGLISHERANAME || base == CAL_SENGLISHABBREVERANAME) {
        set_last_error(ERROR_INVALID_FLAGS);
        return 0;
    }
    auto v = nls_calendar_value(loc, calid, base, genitive, overrides);
    if (!v) {
        set_last_error(ERROR_INVALID_PARAMETER);
        return 0;
    }
    if (number) {
        if (!cal_numeric(base)) {
            set_last_error(ERROR_INVALID_FLAGS);
            return 0;
        }
        if (m.memory().write_u32(value, parse_number(*v, false)).is_err()) {
            set_last_error(error_codes::ERROR_NOACCESS);
            return 0;
        }
        return wide ? 2 : 4;
    }
    if (!wide) return nls_write_a(m, data, cch, nls_a_code_page(loc, cal_type), *v);
    return nls_write_w(m, data, cch, *v);
}

// int GetCalendarInfoEx(LPCWSTR, CALID, LPCWSTR lpReserved, CALTYPE, LPWSTR, int, LPDWORD)
// lpReserved is not looked at (ERR GCI reserved_nonnull: success).
void kernel32_GetCalendarInfoEx(Marshaler& m) {
    const auto loc = nls_read_locale_name(m, m.arg_ptr(0));
    if (!loc) return fail(m, ERROR_INVALID_PARAMETER);
    m.set_return(static_cast<u32>(calendar_info(m, *loc, m.arg32(1), m.arg32(3), m.arg_ptr(4),
                                                static_cast<i32>(m.arg32(5)), m.arg_ptr(6), true)));
}

/// The calendar APIs read LOCALE_CUSTOM_UNSPECIFIED (0x1000) as the user
/// default (wine_staples_misc_probe GetCalendarInfoW lcid=1000), unlike
/// GetLocaleInfoW.
std::optional<NlsLocale> calendar_lcid(u32 lcid) {
    if (lcid == 0x1000) return nls_user_default();
    return nls_resolve_lcid(lcid);
}

void calendar_info_lcid(Marshaler& m, bool wide) {
    const auto loc = calendar_lcid(m.arg32(0));
    if (!loc) return fail(m, ERROR_INVALID_PARAMETER);
    m.set_return(static_cast<u32>(calendar_info(m, *loc, m.arg32(1), m.arg32(2), m.arg_ptr(3),
                                                static_cast<i32>(m.arg32(4)), m.arg_ptr(5), wide)));
}
void kernel32_GetCalendarInfoW(Marshaler& m) { calendar_info_lcid(m, true); }
void kernel32_GetCalendarInfoA(Marshaler& m) { calendar_info_lcid(m, false); }

// ---------------------------------------------------------------------------
// EnumCalendarInfo
// ---------------------------------------------------------------------------

constexpr u32 ENUM_ALL_CALENDARS = 0xffffffffu;

enum class CalEnumForm { Plain, Ex, ExEx };

/// ECAL lines: NULL proc and a non-NULL lpReserved fail with
/// ERROR_INVALID_PARAMETER; CALTYPE 0, past 0x3a (the English era names and
/// CAL_SJAPANESEERAFIRSTYEAR included) ERROR_INVALID_FLAGS; a calendar the
/// locale lacks ERROR_INVALID_PARAMETER. CAL_RETURN_NUMBER is accepted and the
/// value is still passed as a string. Calendars go in the locale's order.
void enum_calendar(Marshaler& m, LocaleStringManager& mgr, const std::optional<NlsLocale>& loc, GuestAddr proc,
                   u32 calid, GuestAddr reserved, u32 cal_type, u64 lparam, bool wide, CalEnumForm form) {
    if (proc == 0 || reserved != 0) return fail(m, ERROR_INVALID_PARAMETER);
    if (!loc) return fail(m, ERROR_INVALID_PARAMETER);
    const u32 base = cal_type & ~kCalModifiers;
    if (base == 0 || base >= CAL_SENGLISHERANAME) return fail(m, ERROR_INVALID_FLAGS);
    const auto cal_span = nls_locale_calendars(*loc);
    const std::vector<u16> cals(cal_span.begin(), cal_span.end());
    std::vector<u16> which;
    if (calid == ENUM_ALL_CALENDARS) {
        which = cals;
    } else {
        if (std::find(cals.begin(), cals.end(), calid) == cals.end()) return fail(m, ERROR_INVALID_PARAMETER);
        which.push_back(static_cast<u16>(calid));
    }
    if (!mgr.can_call_guest()) return fail(m, ERROR_CALL_NOT_IMPLEMENTED_);
    const bool overrides = nls_use_overrides(*loc, cal_type);
    const bool genitive = (cal_type & kReturnGenitive) != 0;
    const u32 cp = nls_a_code_page(*loc, cal_type);
    for (u16 c : which) {
        std::vector<std::u16string> values;
        if (genitive) {
            if (auto v = nls_calendar_value(*loc, c, base, true, overrides)) values.push_back(*v);
        } else {
            values = nls_calendar_enum_values(*loc, c, base, overrides);
        }
        for (const auto& v : values) {
            bool go;
            if (form == CalEnumForm::Plain) {
                go = nls_call_enum(m, mgr, proc, wide, cp, v, {});
            } else if (form == CalEnumForm::Ex) {
                const u64 extra[] = {c};
                go = nls_call_enum(m, mgr, proc, wide, cp, v, extra);
            } else {
                const u64 extra[] = {c, 0, lparam};
                go = nls_call_enum(m, mgr, proc, wide, cp, v, extra);
            }
            if (!go) {
                m.set_return(1);
                return;
            }
        }
    }
    m.set_return(1);
}

// BOOL EnumCalendarInfo{A,W}(CALINFO_ENUMPROC, LCID, CALID, CALTYPE)
void enum_calendar_lcid(Marshaler& m, LocaleStringManager& mgr, bool wide, CalEnumForm form) {
    enum_calendar(m, mgr, calendar_lcid(m.arg32(1)), m.arg_ptr(0), m.arg32(2), 0, m.arg32(3), 0, wide, form);
}
void kernel32_EnumCalendarInfoW(Marshaler& m, LocaleStringManager& mgr) { enum_calendar_lcid(m, mgr, true, CalEnumForm::Plain); }
void kernel32_EnumCalendarInfoA(Marshaler& m, LocaleStringManager& mgr) { enum_calendar_lcid(m, mgr, false, CalEnumForm::Plain); }
void kernel32_EnumCalendarInfoExW(Marshaler& m, LocaleStringManager& mgr) { enum_calendar_lcid(m, mgr, true, CalEnumForm::Ex); }
void kernel32_EnumCalendarInfoExA(Marshaler& m, LocaleStringManager& mgr) { enum_calendar_lcid(m, mgr, false, CalEnumForm::Ex); }

// BOOL EnumCalendarInfoExEx(CALINFO_ENUMPROCEXEX, LPCWSTR, CALID, LPCWSTR lpReserved, CALTYPE, LPARAM)
void kernel32_EnumCalendarInfoExEx(Marshaler& m, LocaleStringManager& mgr) {
    const GuestAddr proc = m.arg_ptr(0);
    if (proc == 0) return fail(m, ERROR_INVALID_PARAMETER);
    enum_calendar(m, mgr, nls_read_locale_name(m, m.arg_ptr(1)), proc, m.arg32(2), m.arg_ptr(3), m.arg32(4), m.arg(5),
                  true, CalEnumForm::ExEx);
}

// ---------------------------------------------------------------------------
// EnumDateFormats / EnumTimeFormats
// ---------------------------------------------------------------------------

constexpr u32 DATE_SHORTDATE = 0x1;
constexpr u32 DATE_LONGDATE = 0x2;
constexpr u32 DATE_YEARMONTH = 0x8;
constexpr u32 DATE_MONTHDAY = 0x80;
constexpr u32 TIME_NOSECONDS = 0x2;

enum class DateEnumForm { Plain, Ex, ExEx };

/// EDF lines: dwFlags is one of 0 (DATE_SHORTDATE), DATE_SHORTDATE,
/// DATE_LONGDATE, DATE_YEARMONTH, DATE_MONTHDAY, optionally with
/// LOCALE_USE_CP_ACP; anything else (DATE_USE_ALT_CALENDAR, the reading
/// flags, LOCALE_NOUSEROVERRIDE, two formats) is ERROR_INVALID_FLAGS. The
/// Ex forms list every calendar of the locale, the plain form the default
/// calendar's.
void enum_dates(Marshaler& m, LocaleStringManager& mgr, const std::optional<NlsLocale>& loc, GuestAddr proc, u32 flags,
                u64 lparam, bool wide, DateEnumForm form) {
    if (proc == 0) return fail(m, ERROR_INVALID_PARAMETER);
    if (!loc) return fail(m, ERROR_INVALID_PARAMETER);
    const u32 kind = flags & ~kUseCpAcp;
    NlsDateList which;
    switch (kind) {
        case 0: case DATE_SHORTDATE: which = NlsDateList::Short; break;
        case DATE_LONGDATE: which = NlsDateList::Long; break;
        case DATE_YEARMONTH: which = NlsDateList::YearMonth; break;
        case DATE_MONTHDAY: which = NlsDateList::MonthDay; break;
        default: return fail(m, ERROR_INVALID_FLAGS);
    }
    if (!mgr.can_call_guest()) return fail(m, ERROR_CALL_NOT_IMPLEMENTED_);
    const bool overrides = nls_use_overrides(*loc, flags);
    const u32 cp = nls_a_code_page(*loc, flags);
    const auto cal_span = nls_locale_calendars(*loc);
    std::vector<u16> cals(cal_span.begin(), cal_span.end());
    if (form == DateEnumForm::Plain && !cals.empty()) cals.resize(1);
    for (u16 c : cals) {
        for (const auto& f : nls_date_formats(*loc, c, which, overrides)) {
            bool go;
            if (form == DateEnumForm::Plain) {
                go = nls_call_enum(m, mgr, proc, wide, cp, f, {});
            } else if (form == DateEnumForm::Ex) {
                const u64 extra[] = {c};
                go = nls_call_enum(m, mgr, proc, wide, cp, f, extra);
            } else {
                const u64 extra[] = {c, lparam};
                go = nls_call_enum(m, mgr, proc, wide, cp, f, extra);
            }
            if (!go) {
                m.set_return(1);
                return;
            }
        }
    }
    m.set_return(1);
}

void enum_dates_lcid(Marshaler& m, LocaleStringManager& mgr, bool wide, DateEnumForm form) {
    enum_dates(m, mgr, nls_resolve_lcid(m.arg32(1)), m.arg_ptr(0), m.arg32(2), 0, wide, form);
}
void kernel32_EnumDateFormatsW(Marshaler& m, LocaleStringManager& mgr) { enum_dates_lcid(m, mgr, true, DateEnumForm::Plain); }
void kernel32_EnumDateFormatsA(Marshaler& m, LocaleStringManager& mgr) { enum_dates_lcid(m, mgr, false, DateEnumForm::Plain); }
void kernel32_EnumDateFormatsExW(Marshaler& m, LocaleStringManager& mgr) { enum_dates_lcid(m, mgr, true, DateEnumForm::Ex); }
void kernel32_EnumDateFormatsExA(Marshaler& m, LocaleStringManager& mgr) { enum_dates_lcid(m, mgr, false, DateEnumForm::Ex); }
// BOOL EnumDateFormatsExEx(DATEFMT_ENUMPROCEXEX, LPCWSTR, DWORD, LPARAM)
void kernel32_EnumDateFormatsExEx(Marshaler& m, LocaleStringManager& mgr) {
    if (m.arg_ptr(0) == 0) return fail(m, ERROR_INVALID_PARAMETER);
    enum_dates(m, mgr, nls_read_locale_name(m, m.arg_ptr(1)), m.arg_ptr(0), m.arg32(2), m.arg(3), true, DateEnumForm::ExEx);
}

/// ETF lines: dwFlags 0 or TIME_NOSECONDS, optionally LOCALE_USE_CP_ACP;
/// anything else ERROR_INVALID_FLAGS.
void enum_times(Marshaler& m, LocaleStringManager& mgr, const std::optional<NlsLocale>& loc, GuestAddr proc, u32 flags,
                u64 lparam, bool wide, bool ex) {
    if (proc == 0) return fail(m, ERROR_INVALID_PARAMETER);
    if (!loc) return fail(m, ERROR_INVALID_PARAMETER);
    const u32 kind = flags & ~kUseCpAcp;
    if (kind != 0 && kind != TIME_NOSECONDS) return fail(m, ERROR_INVALID_FLAGS);
    if (!mgr.can_call_guest()) return fail(m, ERROR_CALL_NOT_IMPLEMENTED_);
    const u32 cp = nls_a_code_page(*loc, flags);
    for (const auto& f : nls_time_formats(*loc, kind == TIME_NOSECONDS, nls_use_overrides(*loc, flags))) {
        bool go;
        if (ex) {
            const u64 extra[] = {lparam};
            go = nls_call_enum(m, mgr, proc, wide, cp, f, extra);
        } else {
            go = nls_call_enum(m, mgr, proc, wide, cp, f, {});
        }
        if (!go) break;
    }
    m.set_return(1);
}
void kernel32_EnumTimeFormatsW(Marshaler& m, LocaleStringManager& mgr) {
    enum_times(m, mgr, nls_resolve_lcid(m.arg32(1)), m.arg_ptr(0), m.arg32(2), 0, true, false);
}
void kernel32_EnumTimeFormatsA(Marshaler& m, LocaleStringManager& mgr) {
    enum_times(m, mgr, nls_resolve_lcid(m.arg32(1)), m.arg_ptr(0), m.arg32(2), 0, false, false);
}
// BOOL EnumTimeFormatsEx(TIMEFMT_ENUMPROCEX, LPCWSTR, DWORD, LPARAM)
void kernel32_EnumTimeFormatsEx(Marshaler& m, LocaleStringManager& mgr) {
    if (m.arg_ptr(0) == 0) return fail(m, ERROR_INVALID_PARAMETER);
    enum_times(m, mgr, nls_read_locale_name(m, m.arg_ptr(1)), m.arg_ptr(0), m.arg32(2), m.arg(3), true, true);
}

// ---------------------------------------------------------------------------
// EnumSystemLocales
// ---------------------------------------------------------------------------

// BOOL EnumSystemLocalesEx(LOCALE_ENUMPROCEX, DWORD, LPARAM, LPVOID)
void kernel32_EnumSystemLocalesEx(Marshaler& m, LocaleStringManager& mgr) {
    const GuestAddr proc = m.arg_ptr(0);
    const u32 flags = m.arg32(1);
    if (proc == 0) return fail(m, ERROR_INVALID_PARAMETER);
    // ENUMEX 8 (LOCALE_REPLACEMENT), 0x40, 0x80, 0x100: ERROR_INVALID_FLAGS.
    if (flags & ~0x37u) return fail(m, ERROR_INVALID_FLAGS);
    if (flags & 0x8u) return fail(m, ERROR_INVALID_FLAGS);
    if (!mgr.can_call_guest()) return fail(m, ERROR_CALL_NOT_IMPLEMENTED_);
    for (const auto& e : nls_enum_locales_ex(flags)) {
        const u64 extra[] = {e.flags, m.arg(2)};
        if (!nls_call_enum(m, mgr, proc, true, 0, e.name, extra)) break;
    }
    m.set_return(1);
}

void enum_locales_w(Marshaler& m, LocaleStringManager& mgr, bool wide) {
    const GuestAddr proc = m.arg_ptr(0);
    if (proc == 0) return fail(m, ERROR_INVALID_PARAMETER);
    const auto list = nls_enum_locales_w(m.arg32(1));
    if (!list) return fail(m, ERROR_INVALID_FLAGS);
    if (!mgr.can_call_guest()) return fail(m, ERROR_CALL_NOT_IMPLEMENTED_);
    for (auto s : *list) {
        if (!nls_call_enum(m, mgr, proc, wide, codepage::kCpAcp, s, {})) break;
    }
    m.set_return(1);
}
void kernel32_EnumSystemLocalesW(Marshaler& m, LocaleStringManager& mgr) { enum_locales_w(m, mgr, true); }
void kernel32_EnumSystemLocalesA(Marshaler& m, LocaleStringManager& mgr) { enum_locales_w(m, mgr, false); }

// ---------------------------------------------------------------------------
// Maps, validity, resolution
// ---------------------------------------------------------------------------

constexpr u32 LOCALE_ALLOW_NEUTRAL_NAMES = 0x08000000u;

// BOOL IsValidLocale(LCID, DWORD): the IsValidLocale bitmap measured over the
// whole 20-bit LCID space (windows_locale_inventory VALID).
void kernel32_IsValidLocale(Marshaler& m) { m.set_return(nls_is_valid_locale(m.arg32(0), m.arg32(1)) ? 1u : 0u); }

// BOOL IsValidLocaleName(LPCWSTR): listed and constructed (well-formed)
// names TRUE; malformed, NULL and LOCALE_NAME_SYSTEM_DEFAULT FALSE
// (nls_locale_info_probe VALIDNAME). The last error is not set.
void kernel32_IsValidLocaleName(Marshaler& m) {
    const GuestAddr p = m.arg_ptr(0);
    if (p == 0) return m.set_return(0);
    auto name = guest_text::read_u16z(m.memory(), p, 512, guest_text::OnFault::Fail, guest_text::OnCap::Fail);
    if (!name) return m.set_return(0);
    if (ascii_to_lower(*name) == u"!x-sys-default-locale") return m.set_return(0);
    m.set_return(nls_resolve_name(*name) ? 1u : 0u);
}

// LCID LocaleNameToLCID(LPCWSTR, DWORD): dwFlags 0 or
// LOCALE_ALLOW_NEUTRAL_NAMES (others ERROR_INVALID_PARAMETER); NULL is the
// user default; a constructed name 0x1000 (LOCALE_CUSTOM_UNSPECIFIED).
void kernel32_LocaleNameToLCID(Marshaler& m) {
    const u32 flags = m.arg32(1);
    if (flags != 0 && flags != LOCALE_ALLOW_NEUTRAL_NAMES) return fail(m, ERROR_INVALID_PARAMETER);
    const GuestAddr p = m.arg_ptr(0);
    std::u16string name;
    if (p == 0) {
        name = nls_user_default().name;
    } else {
        auto n = guest_text::read_u16z(m.memory(), p, 512, guest_text::OnFault::Fail, guest_text::OnCap::Fail);
        if (!n) return fail(m, ERROR_INVALID_PARAMETER);
        name = *n;
    }
    u32 err = 0;
    const u32 lcid = nls_name_to_lcid(name, flags != 0, &err);
    if (lcid == 0) return fail(m, err ? err : ERROR_INVALID_PARAMETER);
    m.set_return(lcid);
}

// int LCIDToLocaleName(LCID, LPWSTR, int, DWORD): the measured map
// (windows_locale_inventory L2N / L2NODD); dwFlags 0 or
// LOCALE_ALLOW_NEUTRAL_NAMES; a short buffer writes the truncated name with
// a NUL and fails ERROR_INSUFFICIENT_BUFFER (L2N 409 cch3).
void kernel32_LCIDToLocaleName(Marshaler& m) {
    const u32 lcid = m.arg32(0);
    const GuestAddr buf = m.arg_ptr(1);
    const i32 cch = static_cast<i32>(m.arg32(2));
    const u32 flags = m.arg32(3);
    if (flags != 0 && flags != LOCALE_ALLOW_NEUTRAL_NAMES) return fail(m, ERROR_INVALID_PARAMETER);
    if (cch < 0 || (buf == 0 && cch != 0)) return fail(m, ERROR_INVALID_PARAMETER);
    auto name = nls_lcid_to_name(lcid, flags != 0);
    if (!name) return fail(m, ERROR_INVALID_PARAMETER);
    const i32 need = static_cast<i32>(name->size()) + 1;
    if (cch == 0) return m.set_return(static_cast<u32>(need));
    if (cch < need) {
        for (i32 i = 0; i < cch; ++i) {
            (void)m.memory().write_u16(buf + static_cast<u64>(i) * 2, i + 1 < cch ? static_cast<u16>((*name)[static_cast<usize>(i)]) : 0);
        }
        return fail(m, ERROR_INSUFFICIENT_BUFFER);
    }
    m.set_return(static_cast<u32>(nls_write_w(m, buf, cch, *name)));
}

// int ResolveLocaleName(LPCWSTR, LPWSTR, int) (RESOLVE lines).
void kernel32_ResolveLocaleName(Marshaler& m) {
    const GuestAddr in = m.arg_ptr(0);
    const GuestAddr out = m.arg_ptr(1);
    const i32 cch = static_cast<i32>(m.arg32(2));
    std::u16string name;
    if (in == 0) {
        name = nls_user_default().name;
    } else {
        auto n = guest_text::read_u16z(m.memory(), in, 512, guest_text::OnFault::Fail, guest_text::OnCap::Fail);
        if (!n) return fail(m, ERROR_INVALID_PARAMETER);
        auto r = nls_resolve_locale_name(*n);
        if (!r) return fail(m, ERROR_INVALID_PARAMETER);
        name = *r;
    }
    const i32 need = static_cast<i32>(name.size()) + 1;
    if (out == 0 || cch == 0) return m.set_return(static_cast<u32>(need));
    if (cch < 0) return fail(m, ERROR_INSUFFICIENT_BUFFER);
    if (cch < need) {
        // The truncated name and a NUL are written before the failure.
        for (i32 i = 0; i < cch; ++i) {
            (void)m.memory().write_u16(out + static_cast<u64>(i) * 2, i + 1 < cch ? static_cast<u16>(name[static_cast<usize>(i)]) : 0);
        }
        return fail(m, ERROR_INSUFFICIENT_BUFFER);
    }
    m.set_return(static_cast<u32>(nls_write_w(m, out, cch, name)));
}

// ---------------------------------------------------------------------------
// Default locale queries
// ---------------------------------------------------------------------------

constexpr u32 ERROR_MORE_DATA_266 = 0x10a;   // GetUserDefaultLocaleName's short-buffer error

// int GetUserDefaultLocaleName(LPWSTR, int): a buffer shorter than the name
// (cch 0 included) gets the truncated name and a NUL and fails with 0x10a
// (DEFAULT user cch=0/2/5).
void kernel32_GetUserDefaultLocaleName(Marshaler& m) {
    const GuestAddr buf = m.arg_ptr(0);
    const i32 cch = static_cast<i32>(m.arg32(1));
    const std::u16string& name = nls_user_default().name;
    const i32 need = static_cast<i32>(name.size()) + 1;
    if (cch < need) {
        if (buf != 0) {
            for (i32 i = 0; i < cch; ++i) {
                (void)m.memory().write_u16(buf + static_cast<u64>(i) * 2, i + 1 < cch ? static_cast<u16>(name[static_cast<usize>(i)]) : 0);
            }
        }
        return fail(m, ERROR_MORE_DATA_266);
    }
    m.set_return(static_cast<u32>(nls_write_w(m, buf, cch, name)));
}

// int GetSystemDefaultLocaleName(LPWSTR, int): a short buffer fails with
// ERROR_INSUFFICIENT_BUFFER; from 5 characters on the truncated name and a
// NUL are written first (DEFAULT system cch=0/2/5).
void kernel32_GetSystemDefaultLocaleName(Marshaler& m) {
    const GuestAddr buf = m.arg_ptr(0);
    const i32 cch = static_cast<i32>(m.arg32(1));
    const std::u16string& name = nls_system_default().name;
    const i32 need = static_cast<i32>(name.size()) + 1;
    if (cch < need) {
        if (buf != 0 && cch >= 5) {
            for (i32 i = 0; i < cch; ++i) {
                (void)m.memory().write_u16(buf + static_cast<u64>(i) * 2, i + 1 < cch ? static_cast<u16>(name[static_cast<usize>(i)]) : 0);
            }
        }
        return fail(m, ERROR_INSUFFICIENT_BUFFER);
    }
    m.set_return(static_cast<u32>(nls_write_w(m, buf, cch, name)));
}

u32 default_lcid(const NlsLocale& l) { return nls_locale_record(l.name).value_or(NlsLocaleRecord{}).lcid; }

void kernel32_GetUserDefaultLCID(Marshaler& m) { m.set_return(default_lcid(nls_user_default())); }
void kernel32_GetUserDefaultLangID(Marshaler& m) { m.set_return(default_lcid(nls_user_default()) & 0xffffu); }
void kernel32_GetSystemDefaultLCID(Marshaler& m) { m.set_return(default_lcid(nls_system_default())); }
void kernel32_GetSystemDefaultLangID(Marshaler& m) { m.set_return(default_lcid(nls_system_default()) & 0xffffu); }

// ---------------------------------------------------------------------------
// GetNLSVersion / GetNLSVersionEx
// ---------------------------------------------------------------------------

constexpr u32 COMPARE_STRING = 1;
constexpr u32 kNlsVersion = 0x00060502u;   // NLSV ver= / def= on Windows 11
// guidCustomVersion bytes 4-15 (nls_calendar_probe NLSV guid=); bytes 0-3
// are the locale's sort table id.
constexpr u8 kGuidTail[12] = {0xee, 0x57, 0x5c, 0x1e, 0x00, 0xb4, 0xd0, 0x00, 0x0b, 0xb1, 0xe1, 0x1e};

/// Fills an NLSVERSIONINFO(EX) of dwNLSVersionInfoSize 12 (version fields
/// only) or 32; any other size fails ERROR_INSUFFICIENT_BUFFER.
bool fill_version(Marshaler& m, GuestAddr info, const NlsLocaleRecord& r) {
    const auto size = m.memory().read_u32(info);
    if (size.is_err()) {
        set_last_error(ERROR_INVALID_PARAMETER);
        return false;
    }
    if (size.value() != 12 && size.value() != 32) {
        set_last_error(ERROR_INSUFFICIENT_BUFFER);
        return false;
    }
    (void)m.memory().write_u32(info + 4, kNlsVersion);
    (void)m.memory().write_u32(info + 8, kNlsVersion);
    if (size.value() == 32) {
        (void)m.memory().write_u32(info + 12, r.effective_id);
        (void)m.memory().write_u32(info + 16, r.sort_version_id);
        (void)m.memory().write_bytes(info + 20, reinterpret_cast<const Byte*>(kGuidTail), sizeof(kGuidTail));
    }
    return true;
}

// BOOL GetNLSVersionEx(NLS_FUNCTION, LPCWSTR, LPNLSVERSIONINFOEX)
void kernel32_GetNLSVersionEx(Marshaler& m) {
    if (m.arg32(0) != COMPARE_STRING) return fail(m, ERROR_INVALID_FLAGS);
    const GuestAddr info = m.arg_ptr(2);
    if (info == 0) return fail(m, ERROR_INVALID_PARAMETER);
    const auto loc = nls_read_locale_name(m, m.arg_ptr(1));
    if (!loc) return fail(m, ERROR_INVALID_PARAMETER);
    const auto rec = nls_locale_record(loc->name);
    if (!rec) return fail(m, ERROR_INVALID_PARAMETER);
    if (!fill_version(m, info, *rec)) return m.set_return(0);
    m.set_return(1);
}

// BOOL GetNLSVersion(NLS_FUNCTION, LCID, LPNLSVERSIONINFO)
void kernel32_GetNLSVersion(Marshaler& m) {
    if (m.arg32(0) != COMPARE_STRING) return fail(m, ERROR_INVALID_FLAGS);
    const GuestAddr info = m.arg_ptr(2);
    if (info == 0) return fail(m, ERROR_INVALID_PARAMETER);
    const auto size = m.memory().read_u32(info);
    if (size.is_ok() && size.value() != 12 && size.value() != 32) return fail(m, ERROR_INSUFFICIENT_BUFFER);
    const auto rec = nls_locale_record_lcid(m.arg32(1));
    if (!rec) return fail(m, ERROR_INVALID_PARAMETER);
    if (!fill_version(m, info, *rec)) return m.set_return(0);
    m.set_return(1);
}

using M = LocaleStringManager;

constexpr ExportRow<LocaleStringManager> kNlsApiExports[] = {
    row<M, kernel32_GetLocaleInfoEx>("GetLocaleInfoEx", 0, 16),
    row<M, kernel32_GetLocaleInfoW>("GetLocaleInfoW", 0, 16),
    row<M, kernel32_GetLocaleInfoA>("GetLocaleInfoA", 0, 16),
    row<M, kernel32_GetCalendarInfoEx>("GetCalendarInfoEx", 0, 28),
    row<M, kernel32_GetCalendarInfoW>("GetCalendarInfoW", 0, 24),
    row<M, kernel32_GetCalendarInfoA>("GetCalendarInfoA", 0, 24),
    row<M, kernel32_EnumCalendarInfoW>("EnumCalendarInfoW", 0, 16),
    row<M, kernel32_EnumCalendarInfoA>("EnumCalendarInfoA", 0, 16),
    row<M, kernel32_EnumCalendarInfoExW>("EnumCalendarInfoExW", 0, 16),
    row<M, kernel32_EnumCalendarInfoExA>("EnumCalendarInfoExA", 0, 16),
    row<M, kernel32_EnumCalendarInfoExEx>("EnumCalendarInfoExEx", 0, 24),
    row<M, kernel32_EnumDateFormatsW>("EnumDateFormatsW", 0, 12),
    row<M, kernel32_EnumDateFormatsA>("EnumDateFormatsA", 0, 12),
    row<M, kernel32_EnumDateFormatsExW>("EnumDateFormatsExW", 0, 12),
    row<M, kernel32_EnumDateFormatsExA>("EnumDateFormatsExA", 0, 12),
    row<M, kernel32_EnumDateFormatsExEx>("EnumDateFormatsExEx", 0, 16),
    row<M, kernel32_EnumTimeFormatsW>("EnumTimeFormatsW", 0, 12),
    row<M, kernel32_EnumTimeFormatsA>("EnumTimeFormatsA", 0, 12),
    row<M, kernel32_EnumTimeFormatsEx>("EnumTimeFormatsEx", 0, 16),
    row<M, kernel32_EnumSystemLocalesEx>("EnumSystemLocalesEx", 0, 16),
    row<M, kernel32_EnumSystemLocalesW>("EnumSystemLocalesW", 0, 8),
    row<M, kernel32_EnumSystemLocalesA>("EnumSystemLocalesA", 0, 8),
    row<M, kernel32_IsValidLocale>("IsValidLocale", 0, 8),
    row<M, kernel32_IsValidLocaleName>("IsValidLocaleName", 0, 4),
    row<M, kernel32_LocaleNameToLCID>("LocaleNameToLCID", 0, 8),
    row<M, kernel32_LCIDToLocaleName>("LCIDToLocaleName", 0, 16),
    row<M, kernel32_ResolveLocaleName>("ResolveLocaleName", 0, 12),
    row<M, kernel32_GetUserDefaultLocaleName>("GetUserDefaultLocaleName", 0, 8),
    row<M, kernel32_GetSystemDefaultLocaleName>("GetSystemDefaultLocaleName", 0, 8),
    row<M, kernel32_GetUserDefaultLCID>("GetUserDefaultLCID", 0, 0),
    row<M, kernel32_GetUserDefaultLangID>("GetUserDefaultLangID", 0, 0),
    row<M, kernel32_GetSystemDefaultLCID>("GetSystemDefaultLCID", 0, 0),
    row<M, kernel32_GetSystemDefaultLangID>("GetSystemDefaultLangID", 0, 0),
    row<M, kernel32_GetNLSVersionEx>("GetNLSVersionEx", 0, 12),
    row<M, kernel32_GetNLSVersion>("GetNLSVersion", 0, 12),
};

}  // namespace

std::span<const ExportRow<LocaleStringManager>> nls_api_export_rows() { return kNlsApiExports; }

}  // namespace vitreo::winapi::kernel32
