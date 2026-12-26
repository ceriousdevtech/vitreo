// SPDX-License-Identifier: LGPL-2.1-only
/// @file vbs_convert.cpp
/// @brief VBScript coercions, number/date strings and date arithmetic
/// (vbs_convert.hpp).

#include "winapi/script/vbscript/vbs_convert.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <limits>
#include <sys/time.h>

namespace vitreo::winapi::vbscript {

// ---- small helpers ----------------------------------------------------------------

std::u16string fold(std::u16string_view name) {
    std::u16string out(name);
    for (char16_t& c : out) {
        if (c >= u'A' && c <= u'Z') c = static_cast<char16_t>(c + 32);
        else if (c >= 0xC0 && c <= 0xDE && c != 0xD7) c = static_cast<char16_t>(c + 32);
    }
    return out;
}

bool iequals(std::u16string_view a, std::u16string_view b) {
    if (a.size() != b.size()) return false;
    for (usize i = 0; i < a.size(); ++i) {
        char16_t x = a[i], y = b[i];
        if (x >= u'A' && x <= u'Z') x = static_cast<char16_t>(x + 32);
        if (y >= u'A' && y <= u'Z') y = static_cast<char16_t>(y + 32);
        if (x != y) return false;
    }
    return true;
}

std::u16string to_u16(std::string_view utf8) {
    std::u16string out;
    for (usize i = 0; i < utf8.size();) {
        u32 c = static_cast<u8>(utf8[i]);
        usize n = 1;
        if (c >= 0xF0 && i + 3 < utf8.size() + 0) {
            c = ((c & 7) << 18) | ((utf8[i + 1] & 0x3F) << 12) | ((utf8[i + 2] & 0x3F) << 6) | (utf8[i + 3] & 0x3F);
            n = 4;
        } else if (c >= 0xE0 && i + 2 < utf8.size()) {
            c = ((c & 0xF) << 12) | ((utf8[i + 1] & 0x3F) << 6) | (utf8[i + 2] & 0x3F);
            n = 3;
        } else if (c >= 0xC0 && i + 1 < utf8.size()) {
            c = ((c & 0x1F) << 6) | (utf8[i + 1] & 0x3F);
            n = 2;
        }
        i += n;
        if (c >= 0x10000) {
            c -= 0x10000;
            out.push_back(static_cast<char16_t>(0xD800 | (c >> 10)));
            out.push_back(static_cast<char16_t>(0xDC00 | (c & 0x3FF)));
        } else {
            out.push_back(static_cast<char16_t>(c));
        }
    }
    return out;
}

std::string to_utf8(std::u16string_view text) {
    std::string out;
    for (usize i = 0; i < text.size(); ++i) {
        u32 c = text[i];
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < text.size() && text[i + 1] >= 0xDC00 && text[i + 1] < 0xE000) {
            c = 0x10000 + ((c - 0xD800) << 10) + (text[i + 1] - 0xDC00);
            ++i;
        }
        if (c < 0x80) out.push_back(static_cast<char>(c));
        else if (c < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (c >> 6)));
            out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
        } else if (c < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (c >> 12)));
            out.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (c >> 18)));
            out.push_back(static_cast<char>(0x80 | ((c >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
        }
    }
    return out;
}

bool Value::is_numeric_type() const {
    switch (type) {
    case vt::I1: case vt::I2: case vt::I4: case vt::I8: case vt::UI1: case vt::UI2: case vt::UI4:
    case vt::UI8: case vt::Int: case vt::UInt: case vt::R4: case vt::R8: case vt::CY: case vt::Decimal:
        return true;
    default:
        return false;
    }
}

double Decimal::to_double() const {
    long double m = static_cast<long double>(hi) * 18446744073709551616.0L + static_cast<long double>(lo);
    for (u8 k = 0; k < scale; ++k) m /= 10.0L;
    return static_cast<double>(negative ? -m : m);
}

std::optional<Decimal> Decimal::from_double(double value) {
    if (!std::isfinite(value) || std::fabs(value) >= 7.9228162514264337593543950335e28) return std::nullopt;
    Decimal d;
    d.negative = value < 0;
    long double m = std::fabs(static_cast<long double>(value));
    // 15 significant digits, as VarDecFromR8 keeps.
    int scale = 0;
    while (scale < 28 && m != std::floor(m) && m < 1e14L) {
        m *= 10.0L;
        ++scale;
    }
    m = std::nearbyint(m);
    d.scale = static_cast<u8>(scale);
    d.hi = static_cast<u32>(std::floor(m / 18446744073709551616.0L));
    d.lo = static_cast<u64>(m - static_cast<long double>(d.hi) * 18446744073709551616.0L);
    return d;
}

ArrayRef SafeArray::make(const std::vector<Bound>& dims) {
    auto a = std::make_shared<SafeArray>();
    a->dims = dims;
    usize total = dims.empty() ? 0 : 1;
    for (const Bound& b : dims) total *= b.count;
    a->data.resize(total);
    return a;
}

ArrayRef SafeArray::vector(std::vector<Value> items) {
    auto a = std::make_shared<SafeArray>();
    a->dims.push_back({0, static_cast<u32>(items.size())});
    for (Value& v : items) v.literal = false;
    a->data = std::move(items);
    return a;
}

std::optional<usize> SafeArray::offset(const std::vector<i32>& subscripts) const {
    if (subscripts.size() != dims.size()) return std::nullopt;
    usize index = 0, stride = 1;
    for (usize k = 0; k < dims.size(); ++k) {
        const i64 rel = static_cast<i64>(subscripts[k]) - dims[k].lbound;
        if (rel < 0 || rel >= static_cast<i64>(dims[k].count)) return std::nullopt;
        index += static_cast<usize>(rel) * stride;
        stride *= dims[k].count;
    }
    return index;
}

ArrayRef SafeArray::clone() const {
    auto a = std::make_shared<SafeArray>();
    a->dims = dims;
    a->element_type = element_type;
    a->data.reserve(data.size());
    for (const Value& v : data) {
        Value c = v;
        if (c.arr) c.arr = c.arr->clone();
        a->data.push_back(std::move(c));
    }
    return a;
}

// ---- locale ------------------------------------------------------------------------

const LocaleInfo& LocaleInfo::en_us() {
    static const LocaleInfo info = [] {
        LocaleInfo l;
        const char16_t* months[] = {u"January", u"February", u"March", u"April", u"May", u"June",
                                    u"July", u"August", u"September", u"October", u"November", u"December"};
        const char16_t* am[] = {u"Jan", u"Feb", u"Mar", u"Apr", u"May", u"Jun",
                                u"Jul", u"Aug", u"Sep", u"Oct", u"Nov", u"Dec"};
        const char16_t* days[] = {u"Sunday", u"Monday", u"Tuesday", u"Wednesday", u"Thursday", u"Friday", u"Saturday"};
        const char16_t* ad[] = {u"Sun", u"Mon", u"Tue", u"Wed", u"Thu", u"Fri", u"Sat"};
        for (int i = 0; i < 12; ++i) {
            l.months[i] = months[i];
            l.abbrev_months[i] = am[i];
        }
        for (int i = 0; i < 7; ++i) {
            l.days[i] = days[i];
            l.abbrev_days[i] = ad[i];
        }
        return l;
    }();
    return info;
}

// ---- numbers -------------------------------------------------------------------------

double round_even(double x) {
    if (!std::isfinite(x)) return x;
    const double f = std::floor(x);
    const double diff = x - f;
    if (diff > 0.5) return f + 1;
    if (diff < 0.5) return f;
    return std::fmod(f, 2.0) == 0 ? f : f + 1;
}

namespace {

[[nodiscard]] bool is_space(char16_t c) { return c == u' ' || c == u'\t' || c == u'\r' || c == u'\n' || c == 0xA0 || c == 0x0B || c == 0x0C; }
[[nodiscard]] bool is_digit(char16_t c) { return c >= u'0' && c <= u'9'; }

[[nodiscard]] bool starts_with_ci(std::u16string_view s, usize pos, std::u16string_view what) {
    if (what.empty() || pos + what.size() > s.size()) return false;
    return iequals(s.substr(pos, what.size()), what);
}

/// &H / &O / & radix literal in a string ("&H10" is 16).
[[nodiscard]] std::optional<double> parse_radix(std::u16string_view s) {
    usize i = 1;
    int base = 8;
    if (i < s.size() && (s[i] == u'h' || s[i] == u'H')) { base = 16; ++i; }
    else if (i < s.size() && (s[i] == u'o' || s[i] == u'O')) { base = 8; ++i; }
    if (i >= s.size()) return std::nullopt;
    u64 v = 0;
    usize digits = 0;
    for (; i < s.size(); ++i) {
        const char16_t c = s[i];
        int d = -1;
        if (c >= u'0' && c <= u'9') d = c - u'0';
        else if (base == 16 && c >= u'a' && c <= u'f') d = c - u'a' + 10;
        else if (base == 16 && c >= u'A' && c <= u'F') d = c - u'A' + 10;
        if (d < 0 || d >= base) return std::nullopt;
        v = v * static_cast<u64>(base) + static_cast<u64>(d);
        if (v > 0xFFFFFFFFull) return std::nullopt;
        ++digits;
    }
    if (digits == 0) return std::nullopt;
    // A radix string is a 32-bit two's complement value, 16-bit when it
    // has at most four hex digits (VarR8FromStr).
    if (base == 16 && digits <= 4) return static_cast<double>(static_cast<i16>(static_cast<u16>(v)));
    return static_cast<double>(static_cast<i32>(static_cast<u32>(v)));
}

}  // namespace

std::optional<double> parse_number(std::u16string_view s, const LocaleInfo& loc) {
    usize b = 0, e = s.size();
    while (b < e && is_space(s[b])) ++b;
    while (e > b && is_space(s[e - 1])) --e;
    std::u16string_view t = s.substr(b, e - b);
    if (t.empty()) return std::nullopt;
    if (t[0] == u'&') {
        auto r = parse_radix(t);
        return r;
    }
    bool negative = false, sign_seen = false, paren = false, currency_seen = false;
    usize i = 0;
    auto skip_currency = [&] {
        if (!currency_seen && starts_with_ci(t, i, loc.currency)) {
            i += loc.currency.size();
            currency_seen = true;
            while (i < t.size() && is_space(t[i])) ++i;
            return true;
        }
        return false;
    };
    for (bool more = true; more && i < t.size();) {
        more = false;
        if (skip_currency()) more = true;
        if (i < t.size() && !sign_seen && !paren && (t[i] == u'-' || t[i] == u'+')) {
            negative = t[i] == u'-';
            sign_seen = true;
            ++i;
            while (i < t.size() && is_space(t[i])) ++i;
            more = true;
        } else if (i < t.size() && !sign_seen && !paren && t[i] == u'(') {
            paren = true;
            ++i;
            while (i < t.size() && is_space(t[i])) ++i;
            more = true;
        }
    }
    std::string digits;
    bool any = false, dot = false;
    while (i < t.size()) {
        const char16_t c = t[i];
        if (is_digit(c)) {
            digits.push_back(static_cast<char>(c));
            any = true;
            ++i;
        } else if (!dot && starts_with_ci(t, i, loc.decimal)) {
            digits.push_back('.');
            dot = true;
            i += loc.decimal.size();
        } else if (!dot && !loc.thousand.empty() && starts_with_ci(t, i, loc.thousand) && (any || digits.empty())) {
            if (!any) return std::nullopt;
            i += loc.thousand.size();
        } else {
            break;
        }
    }
    if (!any) return std::nullopt;
    if (i < t.size() && (t[i] == u'e' || t[i] == u'E' || t[i] == u'd' || t[i] == u'D')) {
        usize j = i + 1;
        std::string exp = "e";
        if (j < t.size() && (t[j] == u'+' || t[j] == u'-')) exp.push_back(static_cast<char>(t[j++]));
        usize ed = 0;
        while (j < t.size() && is_digit(t[j])) { exp.push_back(static_cast<char>(t[j++])); ++ed; }
        if (ed == 0) return std::nullopt;
        digits += exp;
        i = j;
    }
    while (i < t.size() && is_space(t[i])) ++i;
    skip_currency();
    if (i < t.size() && !sign_seen && !paren && (t[i] == u'-' || t[i] == u'+')) {
        negative = t[i] == u'-';
        sign_seen = true;
        ++i;
        while (i < t.size() && is_space(t[i])) ++i;
    }
    skip_currency();
    if (paren) {
        if (i >= t.size() || t[i] != u')') return std::nullopt;
        ++i;
        negative = true;
        while (i < t.size() && is_space(t[i])) ++i;
    }
    if (i != t.size()) return std::nullopt;
    errno = 0;
    double v = std::strtod(digits.c_str(), nullptr);
    if (!std::isfinite(v)) return std::nullopt;
    return negative ? -v : v;
}

namespace {

/// Significant digits and decimal exponent of @p d rounded to @p sig
/// digits, trailing zeros dropped ("15" and 1 for 1.5).
void decompose(double d, int sig, std::string& digits, int& exponent) {
    char buf[64];
    std::snprintf(buf, sizeof buf, "%.*e", sig - 1, std::fabs(d));
    // buf: d.ddddde[+-]xx
    const char* p = buf;
    digits.clear();
    for (; *p != 'e'; ++p)
        if (*p >= '0' && *p <= '9') digits.push_back(*p);
    exponent = std::atoi(p + 1);
    while (digits.size() > 1 && digits.back() == '0') digits.pop_back();
}

std::u16string render(bool negative, const std::string& digits, int exponent, int sig, const LocaleInfo& loc) {
    const int nd = static_cast<int>(digits.size());
    std::string out;
    if (negative) out.push_back('-');
    const bool sci = exponent >= sig || (nd - 1 - exponent) > sig;
    if (sci) {
        out.push_back(digits[0]);
        if (nd > 1) {
            out.push_back('.');
            out.append(digits, 1, std::string::npos);
        }
        char e[16];
        std::snprintf(e, sizeof e, "E%c%02d", exponent < 0 ? '-' : '+', std::abs(exponent));
        out += e;
    } else if (exponent < 0) {
        out += "0.";
        out.append(static_cast<usize>(-exponent - 1), '0');
        out += digits;
    } else {
        if (nd <= exponent + 1) {
            out += digits;
            out.append(static_cast<usize>(exponent + 1 - nd), '0');
        } else {
            out.append(digits, 0, static_cast<usize>(exponent + 1));
            out.push_back('.');
            out.append(digits, static_cast<usize>(exponent + 1), std::string::npos);
        }
    }
    std::u16string r;
    for (char c : out) {
        if (c == '.') r += loc.decimal;
        else if (c == '-') r += loc.negative_sign;
        else r.push_back(static_cast<char16_t>(c));
    }
    return r;
}

}  // namespace

std::u16string format_r8(double d, const LocaleInfo& loc) {
    if (std::isnan(d)) return u"NaN";
    if (std::isinf(d)) return d < 0 ? u"-1.#INF" : u"1.#INF";
    if (d == 0) return u"0";
    std::string digits;
    int exp = 0;
    decompose(d, 15, digits, exp);
    return render(d < 0, digits, exp, 15, loc);
}

std::u16string format_r4(float f, const LocaleInfo& loc) {
    if (std::isnan(f)) return u"NaN";
    if (std::isinf(f)) return f < 0 ? u"-1.#INF" : u"1.#INF";
    if (f == 0) return u"0";
    std::string digits;
    int exp = 0;
    decompose(static_cast<double>(f), 7, digits, exp);
    return render(f < 0, digits, exp, 7, loc);
}

std::u16string format_cy(i64 scaled, const LocaleInfo& loc) {
    const bool negative = scaled < 0;
    const u64 mag = negative ? static_cast<u64>(-(scaled + 1)) + 1 : static_cast<u64>(scaled);
    std::string whole = std::to_string(mag / 10000);
    std::string frac = std::to_string(mag % 10000);
    frac.insert(0, 4 - frac.size(), '0');
    while (!frac.empty() && frac.back() == '0') frac.pop_back();
    std::u16string out;
    if (negative) out += loc.negative_sign;
    for (char c : whole) out.push_back(static_cast<char16_t>(c));
    if (!frac.empty()) {
        out += loc.decimal;
        for (char c : frac) out.push_back(static_cast<char16_t>(c));
    }
    return out;
}

double to_r8(const Value& v, const LocaleInfo& loc) {
    switch (v.type) {
    case vt::Empty: return 0;
    case vt::Null: raise(err::InvalidNull);
    case vt::Bool: return v.i != 0 ? -1.0 : 0.0;
    case vt::I1: case vt::I2: case vt::I4: case vt::I8: case vt::Int: case vt::UI1: case vt::UI2:
    case vt::UI4: case vt::UInt:
        return static_cast<double>(v.i);
    case vt::UI8: return static_cast<double>(static_cast<u64>(v.i));
    case vt::R4: return v.f;
    case vt::R8: case vt::Date: return v.d;
    case vt::CY: return static_cast<double>(v.i) / 10000.0;
    case vt::Decimal: return v.dec.to_double();
    case vt::BStr: {
        auto r = parse_number(v.str, loc);
        if (!r) raise(err::TypeMismatch);
        return *r;
    }
    default: raise(err::TypeMismatch);
    }
}

namespace {

[[nodiscard]] double checked_round(const Value& v, const LocaleInfo& loc, double lo, double hi) {
    const double d = to_r8(v, loc);
    if (!std::isfinite(d)) raise(err::Overflow);
    const double r = round_even(d);
    if (r < lo || r > hi) raise(err::Overflow);
    return r;
}

}  // namespace

Value to_i2(const Value& v, const LocaleInfo& loc) {
    if (v.type == vt::I2) return v.stored();
    if (v.type == vt::Bool || v.type == vt::UI1) return Value::i2(static_cast<i16>(v.i));
    return Value::i2(static_cast<i16>(checked_round(v, loc, -32768.0, 32767.0)));
}

Value to_i4(const Value& v, const LocaleInfo& loc) {
    if (v.type == vt::I4) return v.stored();
    return Value::i4(static_cast<i32>(checked_round(v, loc, -2147483648.0, 2147483647.0)));
}

Value to_ui1(const Value& v, const LocaleInfo& loc) {
    if (v.type == vt::UI1) return v.stored();
    return Value::ui1(static_cast<u8>(checked_round(v, loc, 0.0, 255.0)));
}

Value to_r4v(const Value& v, const LocaleInfo& loc) {
    if (v.type == vt::R4) return v.stored();
    const double d = to_r8(v, loc);
    if (std::fabs(d) > 3.402823466e38) raise(err::Overflow);
    return Value::r4(static_cast<float>(d));
}

Value to_r8v(const Value& v, const LocaleInfo& loc) {
    if (v.type == vt::R8) return v.stored();
    return Value::r8(to_r8(v, loc));
}

i64 cy_from_double(double d) {
    if (!std::isfinite(d) || !(std::fabs(d) < 922337203685477.5808)) raise(err::Overflow);
    const double whole = std::trunc(d);
    const double frac = d - whole;  // exact
    const double x = frac * 10000.0;
    const double residual = std::fma(frac, 10000.0, -x);  // frac*10000 - x, exact
    double r = std::floor(x);
    const double diff = x - r;
    if (diff > 0.5) {
        r += 1;
    } else if (diff == 0.5) {
        if (residual > 0) r += 1;
        else if (residual == 0 && std::fmod(r, 2.0) != 0) r += 1;
    }
    const __int128 total = static_cast<__int128>(static_cast<i64>(whole)) * 10000 + static_cast<i64>(r);
    if (total > std::numeric_limits<i64>::max() || total < std::numeric_limits<i64>::min()) raise(err::Overflow);
    return static_cast<i64>(total);
}

Value to_cy(const Value& v, const LocaleInfo& loc) {
    if (v.type == vt::CY) return v.stored();
    if (v.type == vt::I1 || v.type == vt::I2 || v.type == vt::I4 || v.type == vt::UI1 || v.type == vt::Bool)
        return Value::cy((v.type == vt::Bool ? (v.i != 0 ? -1 : 0) : v.i) * 10000);
    return Value::cy(cy_from_double(to_r8(v, loc)));
}

Value to_datev(const Value& v, const LocaleInfo& loc) {
    if (v.type == vt::Date) return v.stored();
    if (v.type == vt::BStr) {
        auto d = parse_date(v.str, loc);
        if (!d) {
            // A numeric string is a day number.
            auto n = parse_number(v.str, loc);
            if (!n) raise(err::TypeMismatch);
            if (*n < kMinDate || *n >= 2958466.0) raise(err::Overflow);
            return Value::date(*n);
        }
        return Value::date(*d);
    }
    const double d = to_r8(v, loc);
    if (!(d >= kMinDate && d < 2958466.0)) raise(err::Overflow);
    return Value::date(d);
}

bool to_bool(const Value& v, const LocaleInfo& loc) {
    switch (v.type) {
    case vt::Bool: return v.i != 0;
    case vt::Null: raise(err::InvalidNull);
    case vt::BStr: {
        if (iequals(v.str, u"True") || iequals(v.str, u"#TRUE#")) return true;
        if (iequals(v.str, u"False") || iequals(v.str, u"#FALSE#")) return false;
        auto n = parse_number(v.str, loc);
        if (!n) raise(err::TypeMismatch);
        return *n != 0;
    }
    default: return to_r8(v, loc) != 0;
    }
}

std::u16string default_string(const Value& v, const LocaleInfo& loc) {
    switch (v.type) {
    case vt::Empty: case vt::Null: return {};
    case vt::BStr: return v.str;
    case vt::Bool: return v.i != 0 ? u"True" : u"False";
    case vt::I1: case vt::I2: case vt::I4: case vt::I8: case vt::Int: case vt::UI1: case vt::UI2:
    case vt::UI4: case vt::UInt: {
        std::u16string out;
        const std::string s = std::to_string(v.i);
        for (char c : s) {
            if (c == '-') out += loc.negative_sign;
            else out.push_back(static_cast<char16_t>(c));
        }
        return out;
    }
    case vt::UI8: return to_u16(std::to_string(static_cast<u64>(v.i)));
    case vt::R4: return format_r4(v.f, loc);
    case vt::R8: return format_r8(v.d, loc);
    case vt::CY: return format_cy(v.i, loc);
    case vt::Decimal: return format_r8(v.dec.to_double(), loc);
    case vt::Date: return format_date(v.d, loc);
    case vt::Error: return u"Error " + to_u16(std::to_string(static_cast<i32>(v.i)));
    default: raise(err::TypeMismatch);
    }
}

std::u16string to_bstr(const Value& v, const LocaleInfo& loc) {
    if (v.type == vt::Null) raise(err::InvalidNull);
    return default_string(v, loc);
}

i32 to_long(const Value& v, const LocaleInfo& loc) {
    if (v.type == vt::I2 || v.type == vt::I4 || v.type == vt::UI1) return static_cast<i32>(v.i);
    return static_cast<i32>(checked_round(v, loc, -2147483648.0, 2147483647.0));
}

bool is_numeric(const Value& v, const LocaleInfo& loc) {
    switch (v.type) {
    case vt::Empty: case vt::Bool: return true;
    case vt::BStr: return parse_number(v.str, loc).has_value();
    case vt::Date: case vt::Null: case vt::Error: return false;
    default: return v.is_numeric_type();
    }
}

// ---- dates ---------------------------------------------------------------------------

namespace {

/// Days from 0001-01-01 (proleptic Gregorian) for y/m/d, with m in 1..12.
[[nodiscard]] i64 days_from_civil(i64 y, i64 m, i64 d) {
    y -= m <= 2;
    const i64 era = (y >= 0 ? y : y - 399) / 400;
    const i64 yoe = y - era * 400;
    const i64 doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const i64 doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;  // days since 1970-01-01
}

void civil_from_days(i64 z, i64& y, i64& m, i64& d) {
    z += 719468;
    const i64 era = (z >= 0 ? z : z - 146096) / 146097;
    const i64 doe = z - era * 146097;
    const i64 yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    y = yoe + era * 400;
    const i64 doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const i64 mp = (5 * doy + 2) / 153;
    d = doy - (153 * mp + 2) / 5 + 1;
    m = mp + (mp < 10 ? 3 : -9);
    y += m <= 2;
}

constexpr i64 kEpochOffset = 25569;  ///< 1970-01-01 as a DATE day number

[[nodiscard]] bool leap(i64 y) { return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0; }
[[nodiscard]] int month_days(i64 y, i64 m) {
    static const int d[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    return m == 2 && leap(y) ? 29 : d[m - 1];
}

}  // namespace

double date_days(double date) { return std::trunc(date); }
double date_time(double date) { return std::fabs(date - std::trunc(date)); }

double make_date(double days, double time) {
    // A DATE's fraction is the time of day, whatever the sign of the day.
    if (days < 0) return days - time;
    return days + time;
}

bool date_split(double date, DateParts& out) {
    if (!(date >= kMinDate - 1 && date < 2958466.0)) return false;
    double days = date_days(date);
    double secs = std::nearbyint(date_time(date) * 86400.0);
    if (secs >= 86400) {
        secs -= 86400;
        days += date < 0 ? -1 : 1;
    }
    i64 y, m, d;
    civil_from_days(static_cast<i64>(days) - kEpochOffset, y, m, d);
    out.year = static_cast<int>(y);
    out.month = static_cast<int>(m);
    out.day = static_cast<int>(d);
    const i64 s = static_cast<i64>(secs);
    out.hour = static_cast<int>(s / 3600);
    out.minute = static_cast<int>((s / 60) % 60);
    out.second = static_cast<int>(s % 60);
    const i64 dn = static_cast<i64>(days);
    out.weekday = static_cast<int>(((dn % 7) + 7 + 6) % 7);  // 12/30/1899 was a Saturday
    return true;
}

double serial_date(i64 year, i64 month, i64 day) {
    year += (month - 1) >= 0 ? (month - 1) / 12 : -((12 - month) / 12);
    month = ((month - 1) % 12 + 12) % 12 + 1;
    return static_cast<double>(days_from_civil(year, month, 1) + kEpochOffset + (day - 1));
}

double serial_time(i64 hour, i64 minute, i64 second) {
    return static_cast<double>(hour * 3600 + minute * 60 + second) / 86400.0;
}

int expand_year(int year, const LocaleInfo& loc) {
    if (year >= 100) return year;
    const int max = loc.two_digit_year_max;
    int full = (max / 100) * 100 + year;
    if (full > max) full -= 100;
    return full;
}

namespace {

struct DateToken {
    enum Kind { Number, Month, AmPm, Sep, Colon, Day } kind;
    i64 value{0};
    int digits{0};
    char16_t sep{0};
};

}  // namespace

std::optional<double> parse_date(std::u16string_view s, const LocaleInfo& loc) {
    std::vector<DateToken> toks;
    usize i = 0;
    while (i < s.size()) {
        const char16_t c = s[i];
        if (is_space(c) || c == u',') {
            if (c == u',') toks.push_back({DateToken::Sep, 0, 0, u','});
            ++i;
            continue;
        }
        if (is_digit(c)) {
            i64 v = 0;
            int n = 0;
            while (i < s.size() && is_digit(s[i])) {
                v = v * 10 + (s[i] - u'0');
                if (++n > 9) return std::nullopt;
                ++i;
            }
            toks.push_back({DateToken::Number, v, n, 0});
            continue;
        }
        if (c == u':') { toks.push_back({DateToken::Colon, 0, 0, u':'}); ++i; continue; }
        if (c == u'/' || c == u'-') { toks.push_back({DateToken::Sep, 0, 0, c}); ++i; continue; }
        if (c == u'.') {
            // A '.' only separates time fields after a colon ("1:02.03" is
            // not accepted either); dates never use it in en-US.
            return std::nullopt;
        }
        // A word: month name, AM/PM designator or day name.
        usize j = i;
        while (j < s.size() && !is_space(s[j]) && !is_digit(s[j]) && s[j] != u',' && s[j] != u'/' &&
               s[j] != u'-' && s[j] != u':' && s[j] != u'.')
            ++j;
        const std::u16string_view word = s.substr(i, j - i);
        if (j < s.size() && s[j] == u'.') ++j;  // "Mar." abbreviation dot
        bool matched = false;
        for (int m = 0; m < 12 && !matched; ++m) {
            if (iequals(word, loc.months[m]) || iequals(word, loc.abbrev_months[m]) ||
                (word.size() >= 3 && word.size() <= loc.months[m].size() &&
                 iequals(word, std::u16string_view(loc.months[m]).substr(0, word.size())))) {
                toks.push_back({DateToken::Month, m + 1, 0, 0});
                matched = true;
            }
        }
        if (!matched && (iequals(word, loc.am) || iequals(word, u"AM") || iequals(word, u"A"))) {
            toks.push_back({DateToken::AmPm, 0, 0, 0});
            matched = true;
        }
        if (!matched && (iequals(word, loc.pm) || iequals(word, u"PM") || iequals(word, u"P"))) {
            toks.push_back({DateToken::AmPm, 1, 0, 0});
            matched = true;
        }
        for (int d = 0; d < 7 && !matched; ++d) {
            if (iequals(word, loc.days[d]) || iequals(word, loc.abbrev_days[d])) {
                matched = true;  // day names are ignored
            }
        }
        if (!matched) return std::nullopt;
        i = j;
    }
    // Split time (numbers joined by ':' and an AM/PM) from the date part.
    std::vector<i64> time;
    int ampm = -1;
    std::vector<DateToken> date;
    for (usize k = 0; k < toks.size(); ++k) {
        const DateToken& t = toks[k];
        if (t.kind == DateToken::Number && k + 1 < toks.size() && toks[k + 1].kind == DateToken::Colon) {
            if (!time.empty()) return std::nullopt;
            time.push_back(t.value);
            while (k + 1 < toks.size() && toks[k + 1].kind == DateToken::Colon) {
                if (k + 2 >= toks.size() || toks[k + 2].kind != DateToken::Number) return std::nullopt;
                time.push_back(toks[k + 2].value);
                k += 2;
            }
            if (time.size() > 3) return std::nullopt;
            continue;
        }
        if (t.kind == DateToken::AmPm) {
            if (ampm >= 0) return std::nullopt;
            ampm = static_cast<int>(t.value);
            // "1 PM": a bare hour before the designator.
            if (time.empty() && !date.empty() && date.back().kind == DateToken::Number) {
                time.push_back(date.back().value);
                date.pop_back();
            }
            continue;
        }
        date.push_back(t);
    }
    // The date part: numbers and at most one month name, separators between.
    std::vector<DateToken> nums;
    int month_name = 0;
    char16_t sep = 0;
    for (const DateToken& t : date) {
        if (t.kind == DateToken::Number) nums.push_back(t);
        else if (t.kind == DateToken::Month) {
            if (month_name != 0) return std::nullopt;
            month_name = static_cast<int>(t.value);
        } else if (t.kind == DateToken::Sep && t.sep != u',') {
            if (sep != 0 && sep != t.sep) return std::nullopt;
            sep = t.sep;
        }
    }
    if (time.empty() && ampm >= 0) return std::nullopt;
    if (nums.empty() && month_name == 0 && time.empty()) return std::nullopt;
    double days = 0;
    bool have_date = false;
    if (!nums.empty() || month_name != 0) {
        i64 y = -1, m = -1, d = -1;
        auto valid = [](i64 yy, i64 mm, i64 dd) {
            return mm >= 1 && mm <= 12 && dd >= 1 && yy >= 0 && yy <= 9999 && dd <= month_days(yy, mm);
        };
        auto year_of = [&](const DateToken& t) -> i64 {
            return t.digits <= 2 ? expand_year(static_cast<int>(t.value), loc) : t.value;
        };
        // The current year for a date without one.
        DateParts now;
        (void)date_split(now_date(), now);
        if (month_name != 0) {
            m = month_name;
            if (nums.size() == 2) {
                // "Jan 2 2003", "2 January 2003", "15-Mar-2004".
                if (nums[0].digits <= 2 && nums[0].value <= 31) {
                    d = nums[0].value;
                    y = year_of(nums[1]);
                } else {
                    y = year_of(nums[0]);
                    d = nums[1].value;
                }
            } else if (nums.size() == 1) {
                if (nums[0].value <= 31 && nums[0].digits <= 2) {
                    d = nums[0].value;
                    y = now.year;
                } else {
                    d = 1;
                    y = year_of(nums[0]);
                }
            } else if (nums.empty()) {
                return std::nullopt;
            } else {
                return std::nullopt;
            }
            if (!valid(y, m, d)) return std::nullopt;
        } else if (nums.size() == 3) {
            const DateToken &a = nums[0], &b = nums[1], &c = nums[2];
            if (a.digits >= 3 || a.value > 31) {
                y = year_of(a); m = b.value; d = c.value;           // Y M D
                if (!valid(y, m, d)) return std::nullopt;
            } else {
                // Locale order first, then the other day/month order.
                i64 first = a.value, second = b.value;
                i64 yy = year_of(c);
                if (loc.date_order == 1) std::swap(first, second);
                if (valid(yy, first, second)) { y = yy; m = first; d = second; }
                else if (valid(yy, second, first)) { y = yy; m = second; d = first; }
                else return std::nullopt;
            }
        } else if (nums.size() == 2) {
            const DateToken &a = nums[0], &b = nums[1];
            if (a.digits >= 3 || a.value > 31) {          // Y/M
                y = year_of(a); m = b.value; d = 1;
            } else if (b.digits >= 3 || b.value > 31) {   // M/Y
                y = year_of(b); m = a.value; d = 1;
            } else {                                      // M/D this year
                y = now.year;
                i64 first = a.value, second = b.value;
                if (loc.date_order == 1) std::swap(first, second);
                if (valid(y, first, second)) { m = first; d = second; }
                else if (valid(y, second, first)) { m = second; d = first; }
                else return std::nullopt;
            }
            if (!valid(y, m, d)) return std::nullopt;
        } else {
            return std::nullopt;
        }
        if (y < 100) return std::nullopt;
        days = serial_date(y, m, d);
        have_date = true;
    }
    double t = 0;
    if (!time.empty()) {
        i64 h = time[0], mi = time.size() > 1 ? time[1] : 0, se = time.size() > 2 ? time[2] : 0;
        if (ampm >= 0) {
            if (h < 1 || h > 12) {
                if (!(h == 0 && ampm == 0)) return std::nullopt;
            }
            if (h == 12) h = 0;
            if (ampm == 1) h += 12;
        }
        if (h > 23 || mi > 59 || se > 59) return std::nullopt;
        t = serial_time(h, mi, se);
    }
    (void)have_date;
    return make_date(days, t);
}

std::u16string format_picture(double date, std::u16string_view pic, const LocaleInfo& loc) {
    DateParts p;
    if (!date_split(date, p)) return {};
    std::u16string out;
    auto num = [&](int v, int width) {
        std::string s = std::to_string(v);
        if (static_cast<int>(s.size()) < width) s.insert(0, static_cast<usize>(width) - s.size(), '0');
        for (char c : s) out.push_back(static_cast<char16_t>(c));
    };
    for (usize i = 0; i < pic.size();) {
        const char16_t c = pic[i];
        if (c == u'\'') {
            usize j = i + 1;
            while (j < pic.size() && pic[j] != u'\'') out.push_back(pic[j++]);
            i = j + 1;
            continue;
        }
        usize n = 1;
        while (i + n < pic.size() && pic[i + n] == c) ++n;
        switch (c) {
        case u'd':
            if (n == 1) num(p.day, 1);
            else if (n == 2) num(p.day, 2);
            else if (n == 3) out += loc.abbrev_days[p.weekday];
            else out += loc.days[p.weekday];
            break;
        case u'M':
            if (n == 1) num(p.month, 1);
            else if (n == 2) num(p.month, 2);
            else if (n == 3) out += loc.abbrev_months[p.month - 1];
            else out += loc.months[p.month - 1];
            break;
        case u'y':
            if (n <= 2) num(p.year % 100, n == 1 ? 1 : 2);
            else num(p.year, 1);
            break;
        case u'h': num(p.hour % 12 == 0 ? 12 : p.hour % 12, n >= 2 ? 2 : 1); break;
        case u'H': num(p.hour, n >= 2 ? 2 : 1); break;
        case u'm': num(p.minute, n >= 2 ? 2 : 1); break;
        case u's': num(p.second, n >= 2 ? 2 : 1); break;
        case u't': {
            const std::u16string& d = p.hour < 12 ? loc.am : loc.pm;
            out += n == 1 ? d.substr(0, 1) : d;
            break;
        }
        case u'g': break;  // era: none in the Gregorian calendar
        default: out.append(n, c); break;
        }
        i += n;
    }
    return out;
}

std::u16string format_date(double date, const LocaleInfo& loc) {
    const double days = date_days(date);
    const double t = date_time(date);
    const bool has_time = std::nearbyint(t * 86400.0) != 0 && std::nearbyint(t * 86400.0) != 86400;
    if (days == 0 && date > -1 && date < 1) return format_picture(date, loc.long_time, loc);
    if (!has_time) return format_picture(date, loc.short_date, loc);
    return format_picture(date, loc.short_date, loc) + u" " + format_picture(date, loc.long_time, loc);
}

double now_date() {
    struct timeval tv;
    ::gettimeofday(&tv, nullptr);
    std::time_t secs = tv.tv_sec;
    std::tm lt{};
    ::localtime_r(&secs, &lt);
    const double days = serial_date(lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday);
    return days + serial_time(lt.tm_hour, lt.tm_min, lt.tm_sec);
}

float timer_seconds() {
    struct timeval tv;
    ::gettimeofday(&tv, nullptr);
    std::time_t secs = tv.tv_sec;
    std::tm lt{};
    ::localtime_r(&secs, &lt);
    // Timer has 1/64-second resolution on Windows (GetTickCount granularity
    // is not documented; Learn: "seconds elapsed since midnight").
    const double s = lt.tm_hour * 3600.0 + lt.tm_min * 60.0 + lt.tm_sec + tv.tv_usec / 1e6;
    return static_cast<float>(std::floor(s * 64.0) / 64.0);
}

}  // namespace vitreo::winapi::vbscript
