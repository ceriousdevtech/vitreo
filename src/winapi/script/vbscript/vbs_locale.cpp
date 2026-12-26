// SPDX-License-Identifier: LGPL-2.1-only
/// @file vbs_locale.cpp
/// @brief The GetLocaleInfo values VBScript formats with, from Vitreo's NLS
/// (kernel32 nls_locale_db), and LCMapString case mapping.
///
/// LCTYPE / CALTYPE / LCMAP values: winnls.h (SDK 10.0.26100).

#include "winapi/kernel32/locale/lcmap.hpp"
#include "winapi/kernel32/locale/nls_locale_db.hpp"
#include "winapi/script/vbscript/vbs_convert.hpp"

#include <cstdlib>

namespace vitreo::winapi::vbscript {

namespace {

constexpr u32 LOCALE_SDECIMAL = 0x0E, LOCALE_STHOUSAND = 0x0F, LOCALE_SGROUPING = 0x10, LOCALE_IDIGITS = 0x11,
              LOCALE_ILZERO = 0x12, LOCALE_SCURRENCY = 0x14, LOCALE_SMONDECIMALSEP = 0x16,
              LOCALE_SMONTHOUSANDSEP = 0x17, LOCALE_SMONGROUPING = 0x18, LOCALE_ICURRDIGITS = 0x19,
              LOCALE_ICURRENCY = 0x1B, LOCALE_INEGCURR = 0x1C, LOCALE_SSHORTDATE = 0x1F, LOCALE_SLONGDATE = 0x20,
              LOCALE_IDATE = 0x21, LOCALE_S1159 = 0x28, LOCALE_S2359 = 0x29, LOCALE_SDAYNAME1 = 0x2A,
              LOCALE_SABBREVDAYNAME1 = 0x31, LOCALE_SMONTHNAME1 = 0x38, LOCALE_SABBREVMONTHNAME1 = 0x44,
              LOCALE_SNEGATIVESIGN = 0x51, LOCALE_STIMEFORMAT = 0x1003, LOCALE_IFIRSTDAYOFWEEK = 0x100C,
              LOCALE_IFIRSTWEEKOFYEAR = 0x100D, LOCALE_INEGNUMBER = 0x1010;
constexpr u32 CAL_GREGORIAN = 1, CAL_ITWODIGITYEARMAX = 0x30;
constexpr u32 LCMAP_LOWERCASE = 0x100, LCMAP_UPPERCASE = 0x200;

std::vector<int> grouping_of(const std::u16string& s) {
    // "3;0" / "3;2;0": sizes nearest the decimal point first; a final 0
    // stops grouping, otherwise the last size repeats.
    std::vector<int> g;
    int cur = 0;
    bool any = false;
    for (char16_t c : s) {
        if (c >= u'0' && c <= u'9') {
            cur = cur * 10 + (c - u'0');
            any = true;
        } else if (c == u';') {
            g.push_back(cur);
            cur = 0;
            any = false;
        }
    }
    if (any) g.push_back(cur);
    if (g.size() >= 2 && g.back() == 0) g.pop_back();  // "3;0": 3 repeats
    else if (!g.empty()) g.push_back(0);               // "3": one group of three
    return g;
}

int int_of(const std::u16string& s, int def) {
    if (s.empty()) return def;
    return std::atoi(to_utf8(s).c_str());
}

}  // namespace

LocaleInfo locale_info(u32 lcid) {
    auto loc = kernel32::nls_resolve_lcid(lcid);
    if (!loc) return LocaleInfo::en_us();
    const bool user = kernel32::nls_is_user_default(*loc);
    auto get = [&](u32 lctype, const std::u16string& def) {
        auto v = kernel32::nls_locale_value(*loc, lctype, false, user);
        return v ? *v : def;
    };
    LocaleInfo l = LocaleInfo::en_us();
    l.lcid = lcid;
    l.decimal = get(LOCALE_SDECIMAL, l.decimal);
    l.thousand = get(LOCALE_STHOUSAND, l.thousand);
    l.grouping = grouping_of(get(LOCALE_SGROUPING, u"3;0"));
    l.num_digits = int_of(get(LOCALE_IDIGITS, u"2"), 2);
    l.leading_zero = int_of(get(LOCALE_ILZERO, u"1"), 1) != 0;
    l.negative_number = int_of(get(LOCALE_INEGNUMBER, u"1"), 1);
    l.negative_sign = get(LOCALE_SNEGATIVESIGN, u"-");
    l.currency = get(LOCALE_SCURRENCY, l.currency);
    l.currency_digits = int_of(get(LOCALE_ICURRDIGITS, u"2"), 2);
    l.positive_currency = int_of(get(LOCALE_ICURRENCY, u"0"), 0);
    l.negative_currency = int_of(get(LOCALE_INEGCURR, u"0"), 0);
    l.mon_decimal = get(LOCALE_SMONDECIMALSEP, l.decimal);
    l.mon_thousand = get(LOCALE_SMONTHOUSANDSEP, l.thousand);
    l.mon_grouping = grouping_of(get(LOCALE_SMONGROUPING, u"3;0"));
    l.short_date = get(LOCALE_SSHORTDATE, l.short_date);
    l.long_date = get(LOCALE_SLONGDATE, l.long_date);
    l.long_time = get(LOCALE_STIMEFORMAT, l.long_time);
    l.am = get(LOCALE_S1159, l.am);
    l.pm = get(LOCALE_S2359, l.pm);
    for (u32 i = 0; i < 12; ++i) {
        l.months[i] = get(LOCALE_SMONTHNAME1 + i, l.months[i]);
        l.abbrev_months[i] = get(LOCALE_SABBREVMONTHNAME1 + i, l.abbrev_months[i]);
    }
    // LOCALE_SDAYNAME1 is Monday; the table is Sunday first.
    for (u32 i = 0; i < 7; ++i) {
        const u32 sunday_first = (i + 1) % 7;
        l.days[sunday_first] = get(LOCALE_SDAYNAME1 + i, l.days[sunday_first]);
        l.abbrev_days[sunday_first] = get(LOCALE_SABBREVDAYNAME1 + i, l.abbrev_days[sunday_first]);
    }
    l.first_day_of_week = int_of(get(LOCALE_IFIRSTDAYOFWEEK, u"6"), 6);
    l.first_week_of_year = int_of(get(LOCALE_IFIRSTWEEKOFYEAR, u"0"), 0);
    l.date_order = int_of(get(LOCALE_IDATE, u"0"), 0);
    if (auto y = kernel32::nls_calendar_value(*loc, CAL_GREGORIAN, CAL_ITWODIGITYEARMAX, false, user))
        l.two_digit_year_max = int_of(*y, 2049);
    return l;
}

u32 user_default_lcid() {
    const kernel32::NlsLocale& loc = kernel32::nls_user_default();
    if (auto rec = kernel32::nls_locale_record(loc.name)) return rec->lcid;
    return 0x0409;
}

namespace {

std::u16string map_case(std::u16string_view s, u32 flags) {
    std::vector<u16> out;
    (void)kernel32::lcmap_units(flags, reinterpret_cast<const u16*>(s.data()), s.size(), false, &out, nullptr);
    return std::u16string(out.begin(), out.end());
}

}  // namespace

std::u16string lower(std::u16string_view s) { return map_case(s, LCMAP_LOWERCASE); }
std::u16string upper(std::u16string_view s) { return map_case(s, LCMAP_UPPERCASE); }

}  // namespace vitreo::winapi::vbscript
