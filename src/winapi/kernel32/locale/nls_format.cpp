// SPDX-License-Identifier: LGPL-2.1-only

/// @file nls_format.cpp
/// @brief GetCurrencyFormat(Ex/W/A), GetDateFormat(Ex/W/A),
///        GetTimeFormat(Ex/W/A) and GetDurationFormat(Ex) over the locale
///        database, plus the locale number defaults GetNumberFormat uses.
///
/// Every rule is measured on winoracle: tools/oracle_probe/nls_format_probe.c
/// (.expected: NUM / CUR / DATE / TIME / DUR lines) and
/// getnumberformat_probe{32,64}.expected.

#include "winapi/kernel32/locale/nls_api_internal.hpp"
#include "winapi/kernel32/locale/number_format.hpp"

#include "core/memory/guest_memory.hpp"
#include "winapi/core/guest_text.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/nls/codepage_convert.hpp"

#include <CoreFoundation/CoreFoundation.h>

#include <ctime>
#include <string>
#include <vector>

namespace vitreo::winapi::inline kernel32 {

using error_codes::ERROR_INSUFFICIENT_BUFFER;
using error_codes::ERROR_INVALID_FLAGS;
using error_codes::ERROR_INVALID_PARAMETER;

namespace {

void fail(Marshaler& m, u32 err) {
    set_last_error(err);
    m.set_return(0);
}

std::u16string lv(const NlsLocale& loc, u32 type, bool ov) { return nls_locale_value(loc, type, false, ov).value_or(u""); }

u32 lnum(const NlsLocale& loc, u32 type, bool ov) {
    const auto s = lv(loc, type, ov);
    u32 v = 0;
    for (char16_t c : s) {
        if (c < u'0' || c > u'9') break;
        v = v * 10 + static_cast<u32>(c - u'0');
    }
    return v;
}

/// LOCALE_SGROUPING ("3;0", "3;2;0", "3") as NUMBERFMT.Grouping (3, 32, 30).
u32 grouping_number(std::u16string_view g) {
    std::vector<u32> parts;
    u32 cur = 0;
    bool any = false;
    for (char16_t c : g) {
        if (c == u';') { parts.push_back(cur); cur = 0; any = false; continue; }
        if (c >= u'0' && c <= u'9') { cur = cur * 10 + static_cast<u32>(c - u'0'); any = true; }
    }
    if (any) parts.push_back(cur);
    if (parts.empty()) return 0;
    // "3;0" repeats the 3 (Grouping 3); "3" groups once and stops (30).
    if (parts.back() == 0) parts.pop_back();
    else parts.push_back(0);
    u32 v = 0;
    for (u32 p : parts) v = v * 10 + p;
    return v;
}

}  // namespace

/// The locale defaults of GetNumberFormat (lpFormat NULL): LOCALE_IDIGITS,
/// ILZERO, SGROUPING, SDECIMAL, STHOUSAND, INEGNUMBER, with the user's
/// overrides on the user default locale.
void nls_number_format_defaults(const NlsLocale& loc, bool overrides, NumberFormatSpec& out) {
    out = NumberFormatSpec{};
    out.num_digits = lnum(loc, 0x11, overrides);
    out.leading_zero = lnum(loc, 0x12, overrides);
    out.grouping = grouping_number(lv(loc, 0x10, overrides));
    out.decimal = lv(loc, 0x0e, overrides);
    out.thousand = lv(loc, 0x0f, overrides);
    out.negative_order = lnum(loc, 0x1010, overrides);
}

namespace {

// ---------------------------------------------------------------------------
// Currency
// ---------------------------------------------------------------------------

struct CurrencySpec {
    NumberFormatSpec num;
    u32 negative_order = 0;
    u32 positive_order = 0;
    std::u16string symbol;
};

/// CURRENCYFMT{W,A}: NumDigits, LeadingZero, Grouping, lpDecimalSep,
/// lpThousandSep, NegativeOrder, PositiveOrder, lpCurrencySymbol. x86
/// offsets 0/4/8/12/16/20/24/28, x64 0/4/8/16/24/32/36/40.
bool read_currency_format(Marshaler& m, GuestAddr p, bool wide, u32 cp, CurrencySpec& out) {
    const bool x64 = m.cpu_is_64bit();
    auto u = [&](u64 off) { return m.memory().read_u32(p + off); };
    auto nd = u(0), lz = u(4), gr = u(8);
    auto dec = m.read_ptr(p + (x64 ? 16 : 12));
    auto th = m.read_ptr(p + (x64 ? 24 : 16));
    auto no = u(x64 ? 32 : 20);
    auto po = u(x64 ? 36 : 24);
    auto sym = m.read_ptr(p + (x64 ? 40 : 28));
    if (nd.is_err() || lz.is_err() || gr.is_err() || dec.is_err() || th.is_err() || no.is_err() || po.is_err() ||
        sym.is_err()) {
        return false;
    }
    if (dec.value() == 0 || th.value() == 0 || sym.value() == 0) return false;   // CUR fmt/nullsym
    auto read = [&](u64 ptr) -> std::optional<std::u16string> {
        if (wide) return guest_text::read_u16z(m.memory(), static_cast<GuestAddr>(ptr), 256, guest_text::OnFault::Fail,
                                               guest_text::OnCap::Fail);
        std::string b;
        for (usize i = 0; i < 512; ++i) {
            auto c = m.memory().read_u8(static_cast<GuestAddr>(ptr) + i);
            if (c.is_err()) return std::nullopt;
            if (c.value() == 0) return nls_from_code_page(cp, b);
            b.push_back(static_cast<char>(c.value()));
        }
        return std::nullopt;
    };
    auto d = read(dec.value()), t = read(th.value()), s = read(sym.value());
    if (!d || !t || !s) return false;
    out.num.num_digits = nd.value();
    out.num.leading_zero = lz.value();
    out.num.grouping = gr.value();
    out.num.decimal = *d;
    out.num.thousand = *t;
    out.num.negative_order = 1;
    out.negative_order = no.value();
    out.positive_order = po.value();
    out.symbol = *s;
    return true;
}

/// The amount laid out by LOCALE_ICURRENCY / LOCALE_INEGCURR (Learn; the
/// CUR fmt/negorder= and fmt/posorder= lines).
std::u16string layout_currency(const std::u16string& n, const std::u16string& sym, bool negative, u32 neg, u32 pos) {
    if (!negative) {
        switch (pos) {
            case 0: return sym + n;
            case 1: return n + sym;
            case 2: return sym + u" " + n;
            default: return n + u" " + sym;
        }
    }
    switch (neg) {
        case 0: return u"(" + sym + n + u")";
        case 1: return u"-" + sym + n;
        case 2: return sym + u"-" + n;
        case 3: return sym + n + u"-";
        case 4: return u"(" + n + sym + u")";
        case 5: return u"-" + n + sym;
        case 6: return n + u"-" + sym;
        case 7: return n + sym + u"-";
        case 8: return u"-" + n + u" " + sym;
        case 9: return u"-" + sym + u" " + n;
        case 10: return n + u" " + sym + u"-";
        case 11: return sym + u" " + n + u"-";
        case 12: return sym + u" -" + n;
        case 13: return n + u"- " + sym;
        case 14: return u"(" + sym + u" " + n + u")";
        default: return u"(" + n + u" " + sym + u")";
    }
}

bool format_currency(std::u16string_view value, const CurrencySpec& spec, std::u16string& out) {
    bool negative = !value.empty() && value[0] == u'-';
    std::u16string_view abs = negative ? value.substr(1) : value;
    if (!abs.empty() && abs[0] == u'-') return false;
    NumberFormatSpec ns = spec.num;
    ns.negative_order = 1;
    std::u16string n;
    if (!format_number_string(abs, ns, n)) return false;
    // A value that rounds to zero has no sign.
    if (negative) {
        bool nonzero = false;
        for (char16_t c : n) nonzero = nonzero || (c >= u'1' && c <= u'9');
        negative = nonzero;
    }
    out = layout_currency(n, spec.symbol, negative, spec.negative_order, spec.positive_order);
    return true;
}

/// GetCurrencyFormat after the locale resolved. dwFlags: with lpFormat only
/// LOCALE_USE_CP_ACP, without it also LOCALE_NOUSEROVERRIDE (CUR flags= /
/// fmt+nouo lines); NumDigits 0-9, NegativeOrder 0-15, PositiveOrder 0-3.
void currency_to_guest(Marshaler& m, const NlsLocale& loc, u32 flags, bool wide) {
    const GuestAddr value_p = m.arg_ptr(2);
    const GuestAddr fmt_p = m.arg_ptr(3);
    const GuestAddr buf = m.arg_ptr(4);
    const i32 cch = static_cast<i32>(m.arg32(5));
    const u32 allowed = fmt_p ? kUseCpAcp : (kUseCpAcp | kNoUserOverride);
    if (flags & ~allowed) return fail(m, ERROR_INVALID_FLAGS);
    if (value_p == 0 || cch < 0 || (buf == 0 && cch > 0)) return fail(m, ERROR_INVALID_PARAMETER);
    const u32 cp = wide ? 0 : nls_a_code_page(loc, flags);
    CurrencySpec spec;
    if (fmt_p) {
        if (!read_currency_format(m, fmt_p, wide, cp, spec)) return fail(m, ERROR_INVALID_PARAMETER);
        if (!number_format_spec_valid(spec.num) || spec.negative_order > 15 || spec.positive_order > 3) {
            return fail(m, ERROR_INVALID_PARAMETER);
        }
    } else {
        const bool ov = nls_use_overrides(loc, flags);
        spec.num.num_digits = lnum(loc, 0x19, ov);
        spec.num.leading_zero = lnum(loc, 0x12, ov);
        spec.num.grouping = grouping_number(lv(loc, 0x18, ov));
        spec.num.decimal = lv(loc, 0x16, ov);
        spec.num.thousand = lv(loc, 0x17, ov);
        spec.negative_order = lnum(loc, 0x1c, ov);
        spec.positive_order = lnum(loc, 0x1b, ov);
        spec.symbol = lv(loc, 0x14, ov);
    }
    std::optional<std::u16string> value;
    if (wide) {
        value = guest_text::read_u16z(m.memory(), value_p, ~usize{0} >> 2, guest_text::OnFault::Fail, guest_text::OnCap::Fail);
    } else {
        std::string b;
        for (usize i = 0;; ++i) {
            auto c = m.memory().read_u8(value_p + i);
            if (c.is_err()) break;
            if (c.value() == 0) { value = nls_from_code_page(cp, b); break; }
            b.push_back(static_cast<char>(c.value()));
        }
    }
    std::u16string out;
    if (!value || !format_currency(*value, spec, out)) return fail(m, ERROR_INVALID_PARAMETER);
    m.set_return(static_cast<u32>(wide ? nls_write_w(m, buf, cch, out) : nls_write_a(m, buf, cch, cp, out)));
}

void kernel32_GetCurrencyFormatEx(Marshaler& m) {
    const auto loc = nls_read_locale_name(m, m.arg_ptr(0));
    if (!loc) return fail(m, ERROR_INVALID_PARAMETER);
    currency_to_guest(m, *loc, m.arg32(1), true);
}
void currency_lcid(Marshaler& m, bool wide) {
    const u32 flags = m.arg32(1);
    const u32 allowed = m.arg_ptr(3) ? kUseCpAcp : (kUseCpAcp | kNoUserOverride);
    if (flags & ~allowed) return fail(m, ERROR_INVALID_FLAGS);
    const auto loc = nls_resolve_lcid(m.arg32(0));
    if (!loc) return fail(m, ERROR_INVALID_PARAMETER);
    currency_to_guest(m, *loc, flags, wide);
}
void kernel32_GetCurrencyFormatW(Marshaler& m) { currency_lcid(m, true); }
void kernel32_GetCurrencyFormatA(Marshaler& m) { currency_lcid(m, false); }

// ---------------------------------------------------------------------------
// Calendar arithmetic
// ---------------------------------------------------------------------------

struct CivilDate {
    i32 year;
    u32 month, day, dow;   // dow: 0 = Sunday
};

u32 day_of_week(i32 y, u32 m, u32 d) {
    static const u32 t[] = {0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4};
    if (m < 3) --y;
    return static_cast<u32>((y + y / 4 - y / 100 + y / 400 + static_cast<i32>(t[m - 1]) + static_cast<i32>(d)) % 7);
}

bool leap(i32 y) { return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0; }

bool valid_gregorian(i32 y, u32 m, u32 d) {
    static const u32 days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (m < 1 || m > 12 || d < 1) return false;
    return d <= days[m - 1] + ((m == 2 && leap(y)) ? 1u : 0u);
}

/// The date in calendar @p calid: (year, month, day) with year in that
/// calendar's counting (the era year for Japanese / Taiwan; eras are
/// resolved by the caller). Lunar and solar-hijri calendars come from the
/// host's calendar arithmetic (CFCalendar), the offset calendars directly.
CivilDate to_calendar(const CivilDate& g, u32 calid) {
    CivilDate c = g;
    CFStringRef ident = nullptr;
    switch (calid) {
        case 4: c.year = g.year - 1911; return c;    // CAL_TAIWAN: Republic of China year
        case 5: c.year = g.year + 2333; return c;    // CAL_KOREA: Tangun era
        case 7: c.year = g.year + 543; return c;     // CAL_THAI: Buddhist era
        case 6: ident = kCFIslamicTabularCalendar; break;   // Windows Hijri: tabular (DATE e flags=6: 19/09/1447)
        case 23: ident = kCFIslamicUmmAlQuraCalendar; break;
        case 8: ident = kCFHebrewCalendar; break;
        case 22: ident = kCFPersianCalendar; break;
        default: return c;
    }
    CFCalendarRef greg = CFCalendarCreateWithIdentifier(kCFAllocatorDefault, kCFGregorianCalendar);
    CFCalendarRef other = CFCalendarCreateWithIdentifier(kCFAllocatorDefault, ident);
    CFTimeZoneRef utc = CFTimeZoneCreateWithTimeIntervalFromGMT(kCFAllocatorDefault, 0);
    if (greg && other && utc) {
        CFCalendarSetTimeZone(greg, utc);
        CFCalendarSetTimeZone(other, utc);
        CFAbsoluteTime at = 0;
        if (CFCalendarComposeAbsoluteTime(greg, &at, "yMdH", static_cast<int>(g.year), static_cast<int>(g.month),
                                          static_cast<int>(g.day), 12)) {
            int y = 0, mo = 0, d = 0;
            if (CFCalendarDecomposeAbsoluteTime(other, at, "yMd", &y, &mo, &d)) {
                c.year = y;
                c.month = static_cast<u32>(mo);
                c.day = static_cast<u32>(d);
                if (calid == 8) {
                    // CFCalendar numbers Hebrew months 1-13 with Adar I as 6
                    // in a leap year only; Windows' 13-month table is the same.
                }
            }
        }
    }
    if (greg) CFRelease(greg);
    if (other) CFRelease(other);
    if (utc) CFRelease(utc);
    return c;
}

// ---------------------------------------------------------------------------
// Pictures
// ---------------------------------------------------------------------------

void append_num(std::u16string& out, i64 v, int digits) {
    std::string s = std::to_string(v < 0 ? -v : v);
    while (static_cast<int>(s.size()) < digits) s.insert(0, "0");
    if (v < 0) s.insert(0, "-");
    out.append(s.begin(), s.end());
}

/// A number in Hebrew letters (the Hebrew calendar's day and year, which
/// Windows writes as letters: DATE f flags=5 'י"ח אדר תשפ"ו'): thousands
/// dropped, 15/16 as ט"ו/ט"ז, '"' before the last of several letters, '\''
/// after a single one.
std::u16string hebrew_numeral(i64 n) {
    n %= 1000;
    if (n <= 0) return u"0";
    static const char16_t ones[] = u"\0\u05d0\u05d1\u05d2\u05d3\u05d4\u05d5\u05d6\u05d7\u05d8";
    static const char16_t tens[] = u"\0\u05d9\u05db\u05dc\u05de\u05e0\u05e1\u05e2\u05e4\u05e6";
    std::u16string out;
    i64 h = n / 100;
    while (h >= 4) { out += u'\u05ea'; h -= 4; }
    if (h == 3) out += u'\u05e9';
    else if (h == 2) out += u'\u05e8';
    else if (h == 1) out += u'\u05e7';
    i64 rest = n % 100;
    if (rest == 15) out += u"\u05d8\u05d5";
    else if (rest == 16) out += u"\u05d8\u05d6";
    else {
        if (rest / 10) out += tens[rest / 10];
        if (rest % 10) out += ones[rest % 10];
    }
    if (out.size() == 1) out += u'\'';
    else out.insert(out.size() - 1, 1, u'"');
    return out;
}

struct DateContext {
    const NlsLocale* loc;
    u32 calid;
    bool overrides;
    CivilDate g;        // Gregorian
    CivilDate c;        // in the calendar
    std::u16string era;
    bool era_first_year = false;
    std::u16string first_year;   // CAL_SJAPANESEERAFIRSTYEAR without its trailing 年
    u16 mark = 0;                // U+200E / U+200F before each field, 0 = none
};

std::u16string cal_str(const DateContext& ctx, u32 cal_type, bool genitive = false) {
    return nls_calendar_value(*ctx.loc, ctx.calid, cal_type, genitive, ctx.overrides).value_or(u"");
}

/// GetDateFormat's picture expansion (DATE picN lines): d dd ddd dddd(+),
/// M MM MMM MMMM(+), y yy yyy+, g gg ggg+, '...' literals ('' is a quote,
/// an unterminated quote runs to the end); everything else is literal. A
/// month name is the genitive form when the picture has a numeric day.
std::u16string expand_date(std::u16string_view pic, const DateContext& ctx) {
    bool numeric_day = false;
    for (usize i = 0; i < pic.size();) {
        if (pic[i] == u'\'') {
            usize j = pic.find(u'\'', i + 1);
            i = j == std::u16string_view::npos ? pic.size() : j + 1;
            continue;
        }
        if (pic[i] == u'd') {
            usize j = i;
            while (j < pic.size() && pic[j] == u'd') ++j;
            if (j - i <= 2) numeric_day = true;
            i = j;
            continue;
        }
        ++i;
    }
    const bool era_cal = ctx.calid == 3 || ctx.calid == 4;
    std::u16string out;
    for (usize i = 0; i < pic.size();) {
        const char16_t c = pic[i];
        if (c == u'\'') {
            // A reading mark goes before quoted text too (DATE 9 flags=12).
            if (ctx.mark && i + 1 < pic.size() && pic[i + 1] != u'\'') out += static_cast<char16_t>(ctx.mark);
            ++i;
            while (i < pic.size()) {
                if (pic[i] == u'\'') {
                    if (i + 1 < pic.size() && pic[i + 1] == u'\'') { out += u'\''; i += 2; continue; }
                    ++i;
                    break;
                }
                out += pic[i++];
            }
            continue;
        }
        if (c != u'd' && c != u'M' && c != u'y' && c != u'g') {
            out += c;
            ++i;
            continue;
        }
        usize k = 0;
        while (i + k < pic.size() && pic[i + k] == c) ++k;
        if (ctx.mark) out += static_cast<char16_t>(ctx.mark);
        switch (c) {
            case u'd':
                if (k <= 2 && ctx.calid == 8) out += hebrew_numeral(ctx.c.day);
                else if (k <= 2) append_num(out, ctx.c.day, static_cast<int>(k));
                else {
                    // CAL_SDAYNAME1/CAL_SABBREVDAYNAME1 are Monday.
                    const u32 idx = (ctx.g.dow + 6) % 7;
                    out += cal_str(ctx, (k == 3 ? 0x0e : 0x07) + idx);
                }
                break;
            case u'M':
                if (k <= 2) append_num(out, ctx.c.month, static_cast<int>(k));
                else out += cal_str(ctx, (k == 3 ? 0x22 : 0x15) + ctx.c.month - 1, numeric_day);
                break;
            case u'y': {
                const i64 y = ctx.c.year;
                // The first year of a Japanese era before 年 (showa_last /
                // heisei_first / reiwa_first): CAL_SJAPANESEERAFIRSTYEAR.
                const bool kanji_year = i + k < pic.size() && (pic[i + k] == 0x5e74 ||
                    (pic[i + k] == u'\'' && i + k + 1 < pic.size() && pic[i + k + 1] == 0x5e74));
                if (ctx.calid == 8) {
                    out += hebrew_numeral(y);
                } else if (ctx.calid == 3 && y == 1 && k == 1 && kanji_year && !ctx.first_year.empty()) {
                    out += ctx.first_year;
                } else if (era_cal) {
                    if (k == 1) append_num(out, y, 1);
                    else append_num(out, y % 100, 2);
                } else if (k == 1) {
                    append_num(out, y % 100, 1);
                } else if (k == 2) {
                    append_num(out, y % 100, 2);
                } else {
                    append_num(out, y, 1);
                }
                break;
            }
            case u'g':
                out += ctx.era;
                break;
        }
        i += k;
    }
    return out;
}

struct TimeParts {
    u32 hour, minute, second;
};

/// GetTimeFormat's picture expansion (TIME picN lines and the flags= rows).
/// A field the flags suppress (seconds for TIME_NOSECONDS, minutes and
/// seconds for TIME_NOMINUTESORSECONDS, the marker for TIME_NOTIMEMARKER)
/// takes the literal before it along; the literal after the last field is
/// kept only if that field is; a literal ahead of the first written field is
/// dropped once a field before it was suppressed.
std::u16string expand_time(std::u16string_view pic, const TimeParts& t, u32 flags, const std::u16string& am,
                           const std::u16string& pm, const std::u16string& sam, const std::u16string& spm) {
    constexpr u32 TIME_NOMINUTESORSECONDS = 1, TIME_NOSECONDS = 2, TIME_NOTIMEMARKER = 4, TIME_FORCE24HOURFORMAT = 8;
    struct Tok { bool field; char16_t c; usize n; std::u16string lit; };
    std::vector<Tok> toks;
    for (usize i = 0; i < pic.size();) {
        const char16_t c = pic[i];
        if (c == u'\'') {
            std::u16string lit;
            ++i;
            while (i < pic.size()) {
                if (pic[i] == u'\'') {
                    if (i + 1 < pic.size() && pic[i + 1] == u'\'') { lit += u'\''; i += 2; continue; }
                    ++i;
                    break;
                }
                lit += pic[i++];
            }
            if (!toks.empty() && !toks.back().field) toks.back().lit += lit;
            else toks.push_back({false, 0, 0, lit});
            continue;
        }
        if (c == u'h' || c == u'H' || c == u'm' || c == u's' || c == u't') {
            usize k = 0;
            while (i + k < pic.size() && pic[i + k] == c) ++k;
            toks.push_back({true, c, k, {}});
            i += k;
            continue;
        }
        if (!toks.empty() && !toks.back().field) toks.back().lit += c;
        else toks.push_back({false, 0, 0, std::u16string(1, c)});
        ++i;
    }
    const bool pm_now = t.hour >= 12;
    const std::u16string& marker = pm_now ? pm : am;
    auto suppressed = [&](const Tok& f) {
        if (f.c == u't') return (flags & TIME_NOTIMEMARKER) != 0;
        if (f.c == u's') return (flags & (TIME_NOSECONDS | TIME_NOMINUTESORSECONDS)) != 0;
        if (f.c == u'm') return (flags & TIME_NOMINUTESORSECONDS) != 0;
        return false;
    };
    // A marker the locale leaves empty (de-DE, ru-RU) takes the literal
    // before it along, like a suppressed one, but nothing after it
    // (TIME 4 pic18 "tt h" -> " 1", pic22 -> "01:05:09 x").
    auto empty_marker = [&](const Tok& f) { return f.c == u't' && f.n <= 2 && marker.empty() && !suppressed(f); };
    u32 h12 = t.hour % 12;
    if (h12 == 0) h12 = 12;
    std::u16string out;
    bool any_suppressed_before = false;
    for (usize i = 0; i < toks.size(); ++i) {
        const Tok& tk = toks[i];
        if (tk.field) {
            if (suppressed(tk)) {
                any_suppressed_before = true;
                continue;
            }
            switch (tk.c) {
                case u'h':
                    append_num(out, (flags & TIME_FORCE24HOURFORMAT) ? t.hour : h12, tk.n >= 2 ? 2 : 1);
                    break;
                case u'H': append_num(out, t.hour, tk.n >= 2 ? 2 : 1); break;
                case u'm': append_num(out, t.minute, tk.n >= 2 ? 2 : 1); break;
                case u's': append_num(out, t.second, tk.n >= 2 ? 2 : 1); break;
                case u't':
                    if (tk.n == 1) out += marker.substr(0, 1);
                    else if (tk.n == 2) out += marker;
                    else out += pm_now ? spm : sam;
                    break;
            }
            continue;
        }
        // A literal between fields: dropped with a suppressed (or empty
        // marker) field after it; dropped when it would lead the output
        // after a suppressed field; after the last field only kept if that
        // field is written.
        const Tok* prev = i > 0 ? &toks[i - 1] : nullptr;
        const Tok* next = i + 1 < toks.size() ? &toks[i + 1] : nullptr;
        if (next) {
            if (suppressed(*next) || empty_marker(*next)) continue;
            if (prev && any_suppressed_before && out.empty()) continue;
            out += tk.lit;
        } else if (!prev || !suppressed(*prev)) {
            out += tk.lit;
        }
    }
    return out;
}

// ---------------------------------------------------------------------------
// GetDateFormat
// ---------------------------------------------------------------------------

constexpr u32 DATE_SHORTDATE = 0x1, DATE_LONGDATE = 0x2, DATE_USE_ALT_CALENDAR = 0x4, DATE_YEARMONTH = 0x8,
              DATE_LTRREADING = 0x10, DATE_RTLREADING = 0x20, DATE_AUTOLAYOUT = 0x40;
// DATE_MONTHDAY (0x80) is never accepted by GetDateFormat (DATE <L> flags=80:
// ERROR_INVALID_FLAGS for every locale) though the date enumeration lists
// month-day formats.

bool read_systemtime(Marshaler& m, GuestAddr p, u16 (&f)[8]) {
    for (int i = 0; i < 8; ++i) {
        auto v = m.memory().read_u16(p + static_cast<u64>(i) * 2);
        if (v.is_err()) return false;
        f[i] = static_cast<u16>(v.value());
    }
    return true;
}

void now_local(u16 (&f)[8]) {
    const std::time_t now = std::time(nullptr);
    std::tm t{};
    localtime_r(&now, &t);
    f[0] = static_cast<u16>(t.tm_year + 1900);
    f[1] = static_cast<u16>(t.tm_mon + 1);
    f[2] = static_cast<u16>(t.tm_wday);
    f[3] = static_cast<u16>(t.tm_mday);
    f[4] = static_cast<u16>(t.tm_hour);
    f[5] = static_cast<u16>(t.tm_min);
    f[6] = static_cast<u16>(t.tm_sec);
    f[7] = 0;
}

std::optional<std::u16string> read_picture(Marshaler& m, GuestAddr p, bool wide, u32 cp) {
    if (wide) return guest_text::read_u16z(m.memory(), p, 4096, guest_text::OnFault::Fail, guest_text::OnCap::Fail);
    std::string b;
    for (usize i = 0; i < 8192; ++i) {
        auto c = m.memory().read_u8(p + i);
        if (c.is_err()) return std::nullopt;
        if (c.value() == 0) return nls_from_code_page(cp, b);
        b.push_back(static_cast<char>(c.value()));
    }
    return std::nullopt;
}

/// The date body after the locale resolved: arguments 1-5 are dwFlags,
/// lpDate, lpFormat, lpDateStr, cchDate in every form.
void date_to_guest(Marshaler& m, const NlsLocale& loc, bool wide) {
    const u32 flags = m.arg32(1);
    const GuestAddr date_p = m.arg_ptr(2);
    const GuestAddr fmt_p = m.arg_ptr(3);
    const GuestAddr buf = m.arg_ptr(4);
    const i32 cch = static_cast<i32>(m.arg32(5));
    constexpr u32 kValid = DATE_SHORTDATE | DATE_LONGDATE | DATE_USE_ALT_CALENDAR | DATE_YEARMONTH | DATE_LTRREADING |
                           DATE_RTLREADING | DATE_AUTOLAYOUT | kNoUserOverride | kUseCpAcp;
    const u32 style = flags & (DATE_SHORTDATE | DATE_LONGDATE | DATE_YEARMONTH);
    if ((flags & ~kValid) || (style & (style - 1)) ||
        (flags & (DATE_LTRREADING | DATE_RTLREADING)) == (DATE_LTRREADING | DATE_RTLREADING) ||
        (fmt_p && (style || (flags & kNoUserOverride)))) {
        return fail(m, ERROR_INVALID_FLAGS);
    }
    if (cch < 0 || (buf == 0 && cch > 0)) return fail(m, ERROR_INVALID_PARAMETER);
    u16 st[8];
    if (date_p) {
        if (!read_systemtime(m, date_p, st)) return fail(m, ERROR_INVALID_PARAMETER);
    } else {
        now_local(st);
    }
    const i32 year = st[0];
    if (year < 1601 || year > 30827 || !valid_gregorian(year, st[1], st[3])) return fail(m, ERROR_INVALID_PARAMETER);
    const u32 cp = wide ? 0 : nls_a_code_page(loc, flags);
    const bool ov = nls_use_overrides(loc, flags);
    const auto cals = nls_locale_calendars(loc);
    u32 calid = cals.empty() ? 1 : cals[0];
    if (flags & DATE_USE_ALT_CALENDAR) {
        const u32 opt = lnum(loc, 0x100b, ov);
        if (opt != 0 && std::find(cals.begin(), cals.end(), opt) != cals.end()) calid = opt;
    }
    std::u16string pic;
    if (fmt_p) {
        auto p = read_picture(m, fmt_p, wide, cp);
        if (!p) return fail(m, ERROR_INVALID_PARAMETER);
        pic = *p;
    } else {
        const u32 ct = (flags & DATE_LONGDATE) ? 0x06 : (flags & DATE_YEARMONTH) ? 0x2f : 0x05;
        pic = nls_calendar_value(loc, calid, ct, false, ov).value_or(u"");
    }
    DateContext ctx{};
    ctx.loc = &loc;
    ctx.calid = calid;
    ctx.overrides = ov;
    ctx.g = {year, st[1], st[3], day_of_week(year, st[1], st[3])};
    ctx.c = to_calendar(ctx.g, calid);
    ctx.era = nls_calendar_value(loc, calid, 0x04, false, ov).value_or(u"");
    if (calid == 3) {
        const auto eras = nls_calendar_eras(loc, calid);
        const NlsEra* cur = eras.empty() ? nullptr : &eras.front();
        for (const auto& e : eras) {
            const bool started = year > e.year || (year == e.year && (st[1] > e.month || (st[1] == e.month && st[3] >= e.day)));
            if (started) cur = &e;
        }
        if (cur) {
            ctx.era = cur->name;
            ctx.c.year = year - cur->year + 1;
        }
        auto fy = nls_calendar_value(loc, 3, 0x3d, false, false).value_or(u"");
        if (!fy.empty() && fy.back() == 0x5e74) fy.pop_back();
        ctx.first_year = fy;
    }
    if (flags & DATE_LTRREADING) ctx.mark = 0x200e;
    else if (flags & DATE_RTLREADING) ctx.mark = 0x200f;
    // DATE_AUTOLAYOUT: right-to-left for a right-to-left locale on a calendar
    // other than Gregorian (DATE e/11 flags=40: RLM; f he-IL on Gregorian: LRM).
    else if (flags & DATE_AUTOLAYOUT) ctx.mark = (lnum(loc, 0x70, false) == 1 && calid != 1 && calid != 2) ? 0x200f : 0x200e;
    const std::u16string out = expand_date(pic, ctx);
    m.set_return(static_cast<u32>(wide ? nls_write_w(m, buf, cch, out) : nls_write_a(m, buf, cch, cp, out)));
}

// int GetDateFormatEx(LPCWSTR, DWORD, const SYSTEMTIME*, LPCWSTR, LPWSTR, int, LPCWSTR lpCalendar)
// lpCalendar must be NULL (DATE calendar_nonnull: ERROR_INVALID_PARAMETER).
void kernel32_GetDateFormatEx(Marshaler& m) {
    const auto loc = nls_read_locale_name(m, m.arg_ptr(0));
    if (!loc) return fail(m, ERROR_INVALID_PARAMETER);
    if (m.arg_ptr(6) != 0) return fail(m, ERROR_INVALID_PARAMETER);
    date_to_guest(m, *loc, true);
}
void date_lcid(Marshaler& m, bool wide) {
    const auto loc = nls_resolve_lcid(m.arg32(0));
    if (!loc) return fail(m, ERROR_INVALID_PARAMETER);
    date_to_guest(m, *loc, wide);
}
void kernel32_GetDateFormatW(Marshaler& m) { date_lcid(m, true); }
void kernel32_GetDateFormatA(Marshaler& m) { date_lcid(m, false); }

// ---------------------------------------------------------------------------
// GetTimeFormat
// ---------------------------------------------------------------------------

void time_to_guest(Marshaler& m, const NlsLocale& loc, bool wide) {
    const u32 flags = m.arg32(1);
    const GuestAddr time_p = m.arg_ptr(2);
    const GuestAddr fmt_p = m.arg_ptr(3);
    const GuestAddr buf = m.arg_ptr(4);
    const i32 cch = static_cast<i32>(m.arg32(5));
    constexpr u32 kValid = 0xF | kNoUserOverride | kUseCpAcp;
    if ((flags & ~kValid) || (fmt_p && (flags & kNoUserOverride))) return fail(m, ERROR_INVALID_FLAGS);
    if (cch < 0 || (buf == 0 && cch > 0)) return fail(m, ERROR_INVALID_PARAMETER);
    u16 st[8];
    if (time_p) {
        if (!read_systemtime(m, time_p, st)) return fail(m, ERROR_INVALID_PARAMETER);
        // TIME hour24 / min60 / ms1000 fail; a leap second (sec60) is accepted.
        if (st[4] > 23 || st[5] > 59 || st[6] > 60 || st[7] > 999) return fail(m, ERROR_INVALID_PARAMETER);
    } else {
        now_local(st);
    }
    const u32 cp = wide ? 0 : nls_a_code_page(loc, flags);
    const bool ov = nls_use_overrides(loc, flags);
    std::u16string pic;
    if (fmt_p) {
        auto p = read_picture(m, fmt_p, wide, cp);
        if (!p) return fail(m, ERROR_INVALID_PARAMETER);
        pic = *p;
    } else {
        pic = lv(loc, 0x1003, ov);
    }
    const std::u16string out = expand_time(pic, {st[4], st[5], st[6]}, flags & 0xF, lv(loc, 0x28, ov), lv(loc, 0x29, ov),
                                           lv(loc, 0x7e, ov), lv(loc, 0x7f, ov));
    m.set_return(static_cast<u32>(wide ? nls_write_w(m, buf, cch, out) : nls_write_a(m, buf, cch, cp, out)));
}

void kernel32_GetTimeFormatEx(Marshaler& m) {
    const auto loc = nls_read_locale_name(m, m.arg_ptr(0));
    if (!loc) return fail(m, ERROR_INVALID_PARAMETER);
    time_to_guest(m, *loc, true);
}
void time_lcid(Marshaler& m, bool wide) {
    const auto loc = nls_resolve_lcid(m.arg32(0));
    if (!loc) return fail(m, ERROR_INVALID_PARAMETER);
    time_to_guest(m, *loc, wide);
}
void kernel32_GetTimeFormatW(Marshaler& m) { time_lcid(m, true); }
void kernel32_GetTimeFormatA(Marshaler& m) { time_lcid(m, false); }

// ---------------------------------------------------------------------------
// GetDurationFormat
// ---------------------------------------------------------------------------

/// The duration picture (DUR dN/picN lines): d, h/H, m, s are days, hours,
/// minutes, seconds; f..f (1-9) the fraction in 10^-n seconds. The largest
/// unit in the picture takes the whole duration, the others the remainder
/// in their unit; values are truncated. Quotes as in date pictures; any
/// other character is literal.
std::u16string expand_duration(std::u16string_view pic, u64 ticks) {
    enum Unit { D = 0, Hh, Mi, Se, Fr };
    int largest = 5;
    for (usize i = 0; i < pic.size(); ++i) {
        const char16_t c = pic[i];
        if (c == u'\'') {
            usize j = pic.find(u'\'', i + 1);
            if (j == std::u16string_view::npos) break;
            i = j;
            continue;
        }
        int u = c == u'd' ? D : (c == u'h' || c == u'H') ? Hh : c == u'm' ? Mi : c == u's' ? Se : c == u'f' ? Fr : 5;
        if (u < largest) largest = u;
    }
    constexpr u64 kTicksPerSecond = 10000000ull;
    const u64 unit_ticks[4] = {86400ull * kTicksPerSecond, 3600ull * kTicksPerSecond, 60ull * kTicksPerSecond,
                               kTicksPerSecond};
    std::u16string out;
    for (usize i = 0; i < pic.size();) {
        const char16_t c = pic[i];
        if (c == u'\'') {
            ++i;
            while (i < pic.size()) {
                if (pic[i] == u'\'') {
                    if (i + 1 < pic.size() && pic[i + 1] == u'\'') { out += u'\''; i += 2; continue; }
                    ++i;
                    break;
                }
                out += pic[i++];
            }
            continue;
        }
        int u = c == u'd' ? D : (c == u'h' || c == u'H') ? Hh : c == u'm' ? Mi : c == u's' ? Se : c == u'f' ? Fr : 5;
        if (u == 5) {
            out += c;
            ++i;
            continue;
        }
        usize k = 0;
        while (i + k < pic.size() && pic[i + k] == c) ++k;
        i += k;
        if (u == Fr) {
            const usize digits = std::min<usize>(k, 9);
            // ticks are 10^-7 s; n digits of fraction
            if (largest == Fr) {
                unsigned __int128 v = ticks;
                if (digits >= 7) { for (usize z = 7; z < digits; ++z) v *= 10; }
                else { for (usize z = digits; z < 7; ++z) v /= 10; }
                std::string s;
                if (v == 0) s = "0";
                while (v) { s.insert(s.begin(), static_cast<char>('0' + static_cast<int>(v % 10))); v /= 10; }
                while (s.size() < digits) s.insert(0, "0");
                out.append(s.begin(), s.end());
            } else {
                u64 frac = ticks % kTicksPerSecond;   // 7 digits
                std::string s = std::to_string(frac);
                while (s.size() < 7) s.insert(0, "0");
                while (s.size() < digits) s += "0";
                s.resize(digits);
                out.append(s.begin(), s.end());
            }
            continue;
        }
        u64 v;
        if (u == largest) v = ticks / unit_ticks[u];
        else v = (ticks % unit_ticks[u - 1]) / unit_ticks[u];
        append_num(out, static_cast<i64>(v), k >= 2 ? 2 : 1);
    }
    return out;
}

/// GetDurationFormat(Ex): dwFlags must be 0 (LOCALE_NOUSEROVERRIDE too is
/// ERROR_INVALID_FLAGS); lpDuration and a non-zero ullDuration together are
/// ERROR_INVALID_PARAMETER; from a SYSTEMTIME the duration is wDay days plus
/// the time of day; a short buffer gets the characters that fit (DUR cch3).
void duration_to_guest(Marshaler& m, const NlsLocale& loc, u32 flags, GuestAddr st_p, u64 dur, GuestAddr fmt_p,
                       GuestAddr buf, i32 cch) {
    if (flags != 0) return fail(m, ERROR_INVALID_FLAGS);
    if (cch < 0 || (buf == 0 && cch > 0)) return fail(m, ERROR_INVALID_PARAMETER);
    u64 ticks = dur;
    if (st_p) {
        if (dur != 0) return fail(m, ERROR_INVALID_PARAMETER);
        u16 st[8];
        if (!read_systemtime(m, st_p, st)) return fail(m, ERROR_INVALID_PARAMETER);
        ticks = ((((static_cast<u64>(st[3]) * 24 + st[4]) * 60 + st[5]) * 60 + st[6]) * 1000 + st[7]) * 10000ull;
    }
    std::u16string pic;
    if (fmt_p) {
        auto p = guest_text::read_u16z(m.memory(), fmt_p, 4096, guest_text::OnFault::Fail, guest_text::OnCap::Fail);
        if (!p) return fail(m, ERROR_INVALID_PARAMETER);
        pic = *p;
    } else {
        pic = lv(loc, 0x5d, nls_use_overrides(loc, 0));
    }
    const std::u16string out = expand_duration(pic, ticks);
    const i32 need = static_cast<i32>(out.size()) + 1;
    if (cch == 0) return m.set_return(static_cast<u32>(need));
    if (cch < need) {
        for (i32 i = 0; i < cch; ++i) (void)m.memory().write_u16(buf + static_cast<u64>(i) * 2, static_cast<u16>(out[static_cast<usize>(i)]));
        return fail(m, ERROR_INSUFFICIENT_BUFFER);
    }
    m.set_return(static_cast<u32>(nls_write_w(m, buf, cch, out)));
}

/// ULONGLONG ullDuration is one register on x64 (argument 3) and two stack
/// slots on x86 (arguments 3 and 4), which shifts the arguments after it.
void duration_args(Marshaler& m, u64& dur, GuestAddr& fmt, GuestAddr& buf, i32& cch) {
    if (m.cpu_is_64bit()) {
        dur = m.arg(3);
        fmt = m.arg_ptr(4);
        buf = m.arg_ptr(5);
        cch = static_cast<i32>(m.arg32(6));
    } else {
        dur = (m.arg(3) & 0xffffffffull) | ((m.arg(4) & 0xffffffffull) << 32);
        fmt = m.arg_ptr(5);
        buf = m.arg_ptr(6);
        cch = static_cast<i32>(m.arg32(7));
    }
}

// int GetDurationFormatEx(LPCWSTR, DWORD, const SYSTEMTIME*, ULONGLONG, LPCWSTR, LPWSTR, int)
void kernel32_GetDurationFormatEx(Marshaler& m) {
    const auto loc = nls_read_locale_name(m, m.arg_ptr(0));
    if (!loc) return fail(m, ERROR_INVALID_PARAMETER);
    u64 dur; GuestAddr fmt, buf; i32 cch;
    duration_args(m, dur, fmt, buf, cch);
    duration_to_guest(m, *loc, m.arg32(1), m.arg_ptr(2), dur, fmt, buf, cch);
}
// int GetDurationFormat(LCID, DWORD, const SYSTEMTIME*, ULONGLONG, LPCWSTR, LPWSTR, int)
void kernel32_GetDurationFormat(Marshaler& m) {
    const auto loc = nls_resolve_lcid(m.arg32(0));
    if (!loc) return fail(m, ERROR_INVALID_PARAMETER);
    u64 dur; GuestAddr fmt, buf; i32 cch;
    duration_args(m, dur, fmt, buf, cch);
    duration_to_guest(m, *loc, m.arg32(1), m.arg_ptr(2), dur, fmt, buf, cch);
}

using M = LocaleStringManager;

constexpr ExportRow<LocaleStringManager> kNlsFormatExports[] = {
    row<M, kernel32_GetCurrencyFormatEx>("GetCurrencyFormatEx", 0, 24),
    row<M, kernel32_GetCurrencyFormatW>("GetCurrencyFormatW", 0, 24),
    row<M, kernel32_GetCurrencyFormatA>("GetCurrencyFormatA", 0, 24),
    row<M, kernel32_GetDateFormatEx>("GetDateFormatEx", 0, 28),
    row<M, kernel32_GetDateFormatW>("GetDateFormatW", 0, 24),
    row<M, kernel32_GetDateFormatA>("GetDateFormatA", 0, 24),
    row<M, kernel32_GetTimeFormatEx>("GetTimeFormatEx", 0, 24),
    row<M, kernel32_GetTimeFormatW>("GetTimeFormatW", 0, 24),
    row<M, kernel32_GetTimeFormatA>("GetTimeFormatA", 0, 24),
    row<M, kernel32_GetDurationFormatEx>("GetDurationFormatEx", 0, 32),
    row<M, kernel32_GetDurationFormat>("GetDurationFormat", 0, 32),
};

}  // namespace

std::span<const ExportRow<LocaleStringManager>> nls_format_export_rows() { return kNlsFormatExports; }

}  // namespace vitreo::winapi::kernel32
