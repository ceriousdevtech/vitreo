// SPDX-License-Identifier: LGPL-2.1-only
/// @file vbs_builtins.cpp
/// @brief VBScript's built-in functions and constants (VBScript Language
/// Reference "Functions" and "Constants").
///
/// Argument rules the reference leaves open (Null handling, result
/// subtypes, which arguments fail with error 5, rounding of length and
/// count arguments) are measured with cscript:
/// tools/oracle_probe/vbscript/scripts/{conversions,strings,dates,
/// formatting,dynamic,misc,rnd}.vbs.

#include "winapi/script/vbscript/vbs_interp.hpp"
#include "winapi/system/ntdll/nls/codepage_convert.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <unordered_map>

namespace vitreo::winapi::vbscript {

namespace {

using Impl = Engine::Impl;

/// Argument @p i with an object replaced by its default value; nullopt when
/// omitted.
std::optional<Value> opt(Impl& eng, Args& a, usize i) {
    if (i >= a.size()) return std::nullopt;
    const Value& v = a[i];
    if (v.is_missing()) return std::nullopt;
    if (v.is_object()) return eng.default_value(v, u"");
    return v;
}

Value arg(Impl& eng, Args& a, usize i) {
    auto v = opt(eng, a, i);
    if (!v) raise(err::ArgNotOptional);
    return *v;
}

i32 int_arg(Impl& eng, Args& a, usize i, i32 def) {
    auto v = opt(eng, a, i);
    if (!v) return def;
    if (v->is_null()) raise(err::InvalidNull);
    return to_long(*v, eng.locale);
}

std::u16string str_of(Impl& eng, const Value& v) { return default_string(v, eng.locale); }

/// The string a string function works on (Null handled by the caller).
std::u16string text_arg(Impl& eng, Args& a, usize i) {
    Value v = arg(eng, a, i);
    if (v.is_null()) raise(err::InvalidNull);
    return str_of(eng, v);
}

double num_arg(Impl& eng, Args& a, usize i) {
    Value v = arg(eng, a, i);
    if (v.is_null()) raise(err::InvalidNull);
    return to_r8(v, eng.locale);
}

double date_arg(Impl& eng, const Value& v) {
    if (v.type == vt::Date) return v.d;
    return to_datev(v, eng.locale).d;
}

Value str_value(std::u16string s) { return Value::string(std::move(s)); }

// ---- conversions ------------------------------------------------------------------

Value f_cbool(Impl& e, Frame&, Args& a) { Value v = arg(e, a, 0); return Value::boolean(to_bool(v, e.locale)); }
Value f_cbyte(Impl& e, Frame&, Args& a) { Value v = arg(e, a, 0); if (v.is_null()) raise(err::InvalidNull); return to_ui1(v, e.locale); }
Value f_ccur(Impl& e, Frame&, Args& a) { Value v = arg(e, a, 0); if (v.is_null()) raise(err::InvalidNull); return to_cy(v, e.locale); }
Value f_cdate(Impl& e, Frame&, Args& a) { Value v = arg(e, a, 0); if (v.is_null()) raise(err::InvalidNull); return to_datev(v, e.locale); }
Value f_cdbl(Impl& e, Frame&, Args& a) { Value v = arg(e, a, 0); if (v.is_null()) raise(err::InvalidNull); return to_r8v(v, e.locale); }
Value f_cint(Impl& e, Frame&, Args& a) { Value v = arg(e, a, 0); if (v.is_null()) raise(err::InvalidNull); return to_i2(v, e.locale); }
Value f_clng(Impl& e, Frame&, Args& a) { Value v = arg(e, a, 0); if (v.is_null()) raise(err::InvalidNull); return to_i4(v, e.locale); }
Value f_csng(Impl& e, Frame&, Args& a) { Value v = arg(e, a, 0); if (v.is_null()) raise(err::InvalidNull); return to_r4v(v, e.locale); }
Value f_cstr(Impl& e, Frame&, Args& a) { Value v = arg(e, a, 0); return str_value(to_bstr(v, e.locale)); }

/// Int / Fix keep the operand's subtype (Double for strings).
Value int_fix(Impl& e, Args& a, bool floor_it) {
    Value v = arg(e, a, 0);
    auto f = [&](double d) { return floor_it ? std::floor(d) : std::trunc(d); };
    switch (v.type) {
    case vt::Null: return Value::null();
    case vt::Empty: return Value::i2(0);
    case vt::Bool: return Value::i2(static_cast<i16>(v.i != 0 ? -1 : 0));
    case vt::UI1: case vt::I2: case vt::I4: case vt::I1: case vt::UI2: case vt::UI4: case vt::I8: return v;
    case vt::R4: return Value::r4(static_cast<float>(f(v.f)));
    case vt::R8: return Value::r8(f(v.d));
    case vt::Date: return Value::date(f(v.d));
    case vt::CY: {
        const double d = f(static_cast<double>(v.i) / 10000.0);
        return Value::cy(static_cast<i64>(d) * 10000);
    }
    default: return Value::r8(f(to_r8(v, e.locale)));
    }
}
Value f_int(Impl& e, Frame&, Args& a) { return int_fix(e, a, true); }
Value f_fix(Impl& e, Frame&, Args& a) { return int_fix(e, a, false); }

Value f_round(Impl& e, Frame&, Args& a) {
    Value v = arg(e, a, 0);
    if (v.is_null()) raise(err::InvalidNull);
    const i32 n = int_arg(e, a, 1, 0);
    if (n < 0) raise(err::InvalidCall);
    // x * 10^n in double, banker's rounding, / 10^n (measured: 2.345 -> 2.35,
    // 1.005 -> 1, 2.5 -> 2).
    auto r = [&](double d) {
        const double p = std::pow(10.0, n);
        return round_even(d * p) / p;
    };
    switch (v.type) {
    case vt::Empty: return Value::i2(0);
    case vt::Bool: return Value::i2(static_cast<i16>(v.i != 0 ? -1 : 0));
    case vt::UI1: case vt::I2: case vt::I4: return v;
    case vt::R4: return Value::r4(static_cast<float>(r(v.f)));
    case vt::CY: return to_cy(Value::r8(r(static_cast<double>(v.i) / 10000.0)), e.locale);
    case vt::Date: return Value::date(r(v.d));
    default: return Value::r8(r(to_r8(v, e.locale)));
    }
}

Value f_abs(Impl& e, Frame&, Args& a) {
    Value v = arg(e, a, 0);
    switch (v.type) {
    case vt::Null: return Value::null();
    case vt::Empty: return Value::i2(0);
    case vt::Bool: return Value::i2(static_cast<i16>(v.i != 0 ? 1 : 0));
    case vt::UI1: return v;
    case vt::I2: return v.i == -32768 ? Value::i4(32768) : Value::i2(static_cast<i16>(std::abs(v.i)));
    case vt::I4: return v.i == -2147483648LL ? Value::r8(2147483648.0) : Value::i4(static_cast<i32>(std::abs(v.i)));
    case vt::R4: return Value::r4(std::fabs(v.f));
    case vt::CY: return Value::cy(v.i < 0 ? -v.i : v.i);
    case vt::Date: return Value::date(std::fabs(v.d));
    default: return Value::r8(std::fabs(to_r8(v, e.locale)));
    }
}

Value f_sgn(Impl& e, Frame&, Args& a) {
    const double d = num_arg(e, a, 0);
    return Value::i2(static_cast<i16>(d > 0 ? 1 : d < 0 ? -1 : 0));
}

Value math1(Impl& e, Args& a, double (*fn)(double), bool check_domain) {
    Value v = arg(e, a, 0);
    if (v.is_null()) raise(err::InvalidNull);
    const double d = to_r8(v, e.locale);
    const double r = fn(d);
    if (check_domain && std::isnan(r)) raise(err::InvalidCall);
    if (std::isinf(r)) raise(err::Overflow);
    return Value::r8(r);
}
Value f_atn(Impl& e, Frame&, Args& a) { return math1(e, a, [](double x) { return std::atan(x); }, false); }
Value f_cos(Impl& e, Frame&, Args& a) { return math1(e, a, [](double x) { return std::cos(x); }, false); }
Value f_sin(Impl& e, Frame&, Args& a) { return math1(e, a, [](double x) { return std::sin(x); }, false); }
Value f_tan(Impl& e, Frame&, Args& a) { return math1(e, a, [](double x) { return std::tan(x); }, false); }
Value f_exp(Impl& e, Frame&, Args& a) { return math1(e, a, [](double x) { return std::exp(x); }, false); }
Value f_sqr(Impl& e, Frame&, Args& a) {
    const double d = num_arg(e, a, 0);
    if (d < 0) raise(err::InvalidCall);
    return Value::r8(std::sqrt(d));
}
Value f_log(Impl& e, Frame&, Args& a) {
    const double d = num_arg(e, a, 0);
    if (d <= 0) raise(err::InvalidCall);
    return Value::r8(std::log(d));
}

std::u16string radix(u64 v, int base) {
    if (v == 0) return u"0";
    std::u16string s;
    while (v != 0) {
        const int d = static_cast<int>(v % static_cast<u64>(base));
        s.insert(s.begin(), static_cast<char16_t>(d < 10 ? u'0' + d : u'A' + d - 10));
        v /= static_cast<u64>(base);
    }
    return s;
}

Value hex_oct(Impl& e, Args& a, int base) {
    Value v = arg(e, a, 0);
    if (v.is_null()) return Value::null();
    if (v.is_empty()) return str_value(u"0");
    if (v.type == vt::I2 || v.type == vt::UI1 || v.type == vt::Bool) {
        const u16 bits = static_cast<u16>(v.type == vt::Bool ? (v.i != 0 ? 0xFFFF : 0) : v.i);
        return str_value(radix(bits, base));
    }
    const i32 l = static_cast<i32>(to_i4(v, e.locale).i);
    return str_value(radix(static_cast<u32>(l), base));
}
Value f_hex(Impl& e, Frame&, Args& a) { return hex_oct(e, a, 16); }
Value f_oct(Impl& e, Frame&, Args& a) { return hex_oct(e, a, 8); }

// ---- characters ---------------------------------------------------------------------

std::u16string ansi_to_wide(const std::vector<u8>& bytes) {
    std::u16string out(bytes.size() * 2 + 1, u'\0');
    auto r = codepage::multi_byte_to_wide(codepage::ansi_code_page(), 0, bytes.data(), bytes.size(),
                                          reinterpret_cast<u16*>(out.data()), out.size());
    out.resize(r.count);
    return out;
}

std::vector<u8> wide_to_ansi(std::u16string_view s) {
    std::vector<u8> out(s.size() * 4 + 4);
    auto r = codepage::wide_to_multi_byte(codepage::ansi_code_page(), 0, reinterpret_cast<const u16*>(s.data()),
                                          s.size(), out.data(), out.size(), nullptr, false);
    out.resize(r.count);
    return out;
}

Value f_asc(Impl& e, Frame&, Args& a) {
    const std::u16string s = text_arg(e, a, 0);
    if (s.empty()) raise(err::InvalidCall);
    const std::vector<u8> b = wide_to_ansi(s.substr(0, 1));
    if (b.empty()) return Value::i2(63);
    if (b.size() >= 2) return Value::i2(static_cast<i16>((b[0] << 8) | b[1]));
    return Value::i2(b[0]);
}
Value f_ascw(Impl& e, Frame&, Args& a) {
    const std::u16string s = text_arg(e, a, 0);
    if (s.empty()) raise(err::InvalidCall);
    return Value::i2(static_cast<i16>(s[0]));
}
Value f_ascb(Impl& e, Frame&, Args& a) {
    const std::u16string s = text_arg(e, a, 0);
    if (s.empty()) raise(err::InvalidCall);
    return Value::ui1(static_cast<u8>(s[0] & 0xFF));
}
Value f_chr(Impl& e, Frame&, Args& a) {
    const i32 n = int_arg(e, a, 0, 0);
    if (n < -32768 || n > 65535) raise(err::InvalidCall);
    const u32 u = static_cast<u32>(n) & 0xFFFF;
    codepage::CpInfo info;
    const bool dbcs = codepage::code_page_info(codepage::ansi_code_page(), info) && info.max_char_size > 1;
    if (u > 255 && !dbcs) raise(err::InvalidCall);
    std::vector<u8> bytes;
    if (u > 255) {
        bytes.push_back(static_cast<u8>(u >> 8));
        bytes.push_back(static_cast<u8>(u & 0xFF));
    } else {
        bytes.push_back(static_cast<u8>(u));
    }
    std::u16string w = ansi_to_wide(bytes);
    if (w.empty()) w = std::u16string(1, static_cast<char16_t>(u));
    return str_value(w);
}
Value f_chrw(Impl& e, Frame&, Args& a) {
    const i32 n = int_arg(e, a, 0, 0);
    if (n < -32768 || n > 65535) raise(err::InvalidCall);
    return str_value(std::u16string(1, static_cast<char16_t>(n & 0xFFFF)));
}
Value f_chrb(Impl& e, Frame&, Args& a) {
    const i32 n = int_arg(e, a, 0, 0);
    if (n < 0 || n > 255) raise(err::InvalidCall);
    Value r = str_value(std::u16string(1, static_cast<char16_t>(n)));
    r.odd_byte = true;
    return r;
}

// ---- strings ------------------------------------------------------------------------

Value f_len(Impl& e, Frame&, Args& a) {
    Value v = arg(e, a, 0);
    if (v.is_null()) return Value::null();
    return Value::i4(static_cast<i32>(str_of(e, v).size()));
}
Value f_lenb(Impl& e, Frame&, Args& a) {
    Value v = arg(e, a, 0);
    if (v.is_null()) return Value::null();
    const usize n = str_of(e, v).size() * 2 - (v.is_string() && v.odd_byte ? 1 : 0);
    return Value::i4(static_cast<i32>(n));
}

/// The bytes of a (possibly odd-length) BSTR.
std::vector<u8> bytes_of(const Value& v, const std::u16string& s) {
    std::vector<u8> b;
    const usize n = s.size() * 2 - (v.is_string() && v.odd_byte ? 1 : 0);
    for (usize k = 0; k < n; ++k) b.push_back(static_cast<u8>((s[k / 2] >> ((k % 2) * 8)) & 0xFF));
    return b;
}
Value from_bytes(const std::vector<u8>& b, usize from, usize count) {
    Value r;
    r.type = vt::BStr;
    for (usize k = 0; k < count; k += 2) {
        const u8 lo = b[from + k];
        const u8 hi = k + 1 < count ? b[from + k + 1] : 0;
        r.str.push_back(static_cast<char16_t>(lo | (hi << 8)));
    }
    r.odd_byte = (count % 2) != 0;
    return r;
}

Value f_left(Impl& e, Frame&, Args& a) {
    Value v = arg(e, a, 0);
    const i32 n = int_arg(e, a, 1, 0);
    if (n < 0) raise(err::InvalidCall);
    if (v.is_null()) return Value::null();
    const std::u16string s = str_of(e, v);
    return str_value(s.substr(0, std::min<usize>(s.size(), static_cast<usize>(n))));
}
Value f_right(Impl& e, Frame&, Args& a) {
    Value v = arg(e, a, 0);
    const i32 n = int_arg(e, a, 1, 0);
    if (n < 0) raise(err::InvalidCall);
    if (v.is_null()) return Value::null();
    const std::u16string s = str_of(e, v);
    const usize k = std::min<usize>(s.size(), static_cast<usize>(n));
    return str_value(s.substr(s.size() - k));
}
Value f_mid(Impl& e, Frame&, Args& a) {
    Value v = arg(e, a, 0);
    const i32 start = int_arg(e, a, 1, 1);
    const bool has_len = opt(e, a, 2).has_value();
    const i32 len = int_arg(e, a, 2, 0);
    if (start < 1 || (has_len && len < 0)) raise(err::InvalidCall);
    if (v.is_null()) return Value::null();
    const std::u16string s = str_of(e, v);
    if (static_cast<usize>(start) > s.size()) return str_value(u"");
    return str_value(s.substr(static_cast<usize>(start - 1), has_len ? static_cast<usize>(len) : std::u16string::npos));
}
Value f_leftb(Impl& e, Frame&, Args& a) {
    Value v = arg(e, a, 0);
    const i32 n = int_arg(e, a, 1, 0);
    if (n < 0) raise(err::InvalidCall);
    if (v.is_null()) return Value::null();
    const std::vector<u8> b = bytes_of(v, str_of(e, v));
    return from_bytes(b, 0, std::min<usize>(b.size(), static_cast<usize>(n)));
}
Value f_rightb(Impl& e, Frame&, Args& a) {
    Value v = arg(e, a, 0);
    const i32 n = int_arg(e, a, 1, 0);
    if (n < 0) raise(err::InvalidCall);
    if (v.is_null()) return Value::null();
    const std::vector<u8> b = bytes_of(v, str_of(e, v));
    const usize k = std::min<usize>(b.size(), static_cast<usize>(n));
    return from_bytes(b, b.size() - k, k);
}
Value f_midb(Impl& e, Frame&, Args& a) {
    Value v = arg(e, a, 0);
    const i32 start = int_arg(e, a, 1, 1);
    const bool has_len = opt(e, a, 2).has_value();
    const i32 len = int_arg(e, a, 2, 0);
    if (start < 1 || (has_len && len < 0)) raise(err::InvalidCall);
    if (v.is_null()) return Value::null();
    const std::vector<u8> b = bytes_of(v, str_of(e, v));
    if (static_cast<usize>(start) > b.size()) return str_value(u"");
    const usize from = static_cast<usize>(start - 1);
    const usize count = has_len ? std::min<usize>(static_cast<usize>(len), b.size() - from) : b.size() - from;
    return from_bytes(b, from, count);
}

int compare_mode(Impl& e, Args& a, usize i) {
    auto v = opt(e, a, i);
    if (!v) return 0;
    if (v->is_null()) raise(err::InvalidNull);
    const i32 m = to_long(*v, e.locale);
    if (m < 0 || m > 1) raise(err::InvalidCall);
    return m;
}

usize find_text(Impl& e, const std::u16string& hay, const std::u16string& needle, usize from, bool text) {
    if (!text) return hay.find(needle, from);
    const std::u16string uh = upper(hay), un = upper(needle);
    return uh.find(un, from);
    (void)e;
}

Value f_instr(Impl& e, Frame&, Args& a) {
    // InStr([start, ]string1, string2[, compare])
    usize base = 0;
    i32 start = 1;
    if (a.size() >= 3) {
        Value s = arg(e, a, 0);
        if (s.is_null()) raise(err::InvalidNull);
        start = to_long(s, e.locale);
        base = 1;
    }
    if (start < 1) raise(err::InvalidCall);
    const int mode = a.size() >= 4 ? compare_mode(e, a, 3) : 0;
    Value v1 = arg(e, a, base), v2 = arg(e, a, base + 1);
    if (v1.is_null() || v2.is_null()) return Value::null();
    const std::u16string s1 = str_of(e, v1), s2 = str_of(e, v2);
    if (static_cast<usize>(start) > s1.size()) return Value::i4(s2.empty() && static_cast<usize>(start) == s1.size() + 1 && false ? start : 0);
    if (s2.empty()) return Value::i4(start);
    const usize p = find_text(e, s1, s2, static_cast<usize>(start - 1), mode == 1);
    return Value::i4(p == std::u16string::npos ? 0 : static_cast<i32>(p + 1));
}

Value f_instrb(Impl& e, Frame&, Args& a) {
    usize base = 0;
    i32 start = 1;
    if (a.size() >= 3) {
        Value s = arg(e, a, 0);
        if (s.is_null()) raise(err::InvalidNull);
        start = to_long(s, e.locale);
        base = 1;
    }
    if (start < 1) raise(err::InvalidCall);
    Value v1 = arg(e, a, base), v2 = arg(e, a, base + 1);
    if (v1.is_null() || v2.is_null()) return Value::null();
    const std::vector<u8> b1 = bytes_of(v1, str_of(e, v1)), b2 = bytes_of(v2, str_of(e, v2));
    if (static_cast<usize>(start) > b1.size()) return Value::i4(0);
    if (b2.empty()) return Value::i4(start);
    auto it = std::search(b1.begin() + (start - 1), b1.end(), b2.begin(), b2.end());
    return Value::i4(it == b1.end() ? 0 : static_cast<i32>(it - b1.begin() + 1));
}

Value f_instrrev(Impl& e, Frame&, Args& a) {
    Value v1 = arg(e, a, 0), v2 = arg(e, a, 1);
    const i32 start = int_arg(e, a, 2, -1);
    const int mode = compare_mode(e, a, 3);
    if (start == 0 || start < -1) raise(err::InvalidCall);
    if (v1.is_null() || v2.is_null()) return Value::null();
    std::u16string s1 = str_of(e, v1), s2 = str_of(e, v2);
    const usize len = s1.size();
    const usize st = start == -1 ? len : static_cast<usize>(start);
    if (st > len) return Value::i4(0);
    if (s2.empty()) return Value::i4(static_cast<i32>(st));
    if (mode == 1) {
        s1 = upper(s1);
        s2 = upper(s2);
    }
    if (s2.size() > st) return Value::i4(0);
    const usize p = s1.rfind(s2, st - s2.size());
    return Value::i4(p == std::u16string::npos ? 0 : static_cast<i32>(p + 1));
}

Value f_lcase(Impl& e, Frame&, Args& a) {
    Value v = arg(e, a, 0);
    if (v.is_null()) return Value::null();
    return str_value(lower(str_of(e, v)));
}
Value f_ucase(Impl& e, Frame&, Args& a) {
    Value v = arg(e, a, 0);
    if (v.is_null()) return Value::null();
    return str_value(upper(str_of(e, v)));
}

Value trim_impl(Impl& e, Args& a, bool left, bool right) {
    Value v = arg(e, a, 0);
    if (v.is_null()) return Value::null();
    std::u16string s = str_of(e, v);
    usize b = 0, n = s.size();
    if (left) while (b < n && s[b] == u' ') ++b;
    if (right) while (n > b && s[n - 1] == u' ') --n;
    return str_value(s.substr(b, n - b));
}
Value f_trim(Impl& e, Frame&, Args& a) { return trim_impl(e, a, true, true); }
Value f_ltrim(Impl& e, Frame&, Args& a) { return trim_impl(e, a, true, false); }
Value f_rtrim(Impl& e, Frame&, Args& a) { return trim_impl(e, a, false, true); }

Value f_space(Impl& e, Frame&, Args& a) {
    const i32 n = int_arg(e, a, 0, 0);
    if (n < 0) raise(err::InvalidCall);
    return str_value(std::u16string(static_cast<usize>(n), u' '));
}

Value f_string(Impl& e, Frame&, Args& a) {
    const i32 n = int_arg(e, a, 0, 0);
    Value c = arg(e, a, 1);
    if (n < 0) raise(err::InvalidCall);
    if (c.is_null()) return Value::null();
    char16_t ch;
    if (c.is_string()) {
        if (c.str.empty()) raise(err::InvalidCall);
        ch = c.str[0];
    } else {
        const i32 code = to_long(c, e.locale);
        Value tmp = Value::i4(code & 0xFF);
        Args one;
        one.values.push_back(&tmp);
        one.byref.push_back(false);
        Frame dummy;
        ch = f_chr(e, dummy, one).str[0];
    }
    return str_value(std::u16string(static_cast<usize>(n), ch));
}

Value f_strreverse(Impl& e, Frame&, Args& a) {
    std::u16string s = text_arg(e, a, 0);
    std::reverse(s.begin(), s.end());
    return str_value(s);
}

Value f_strcomp(Impl& e, Frame&, Args& a) {
    Value v1 = arg(e, a, 0), v2 = arg(e, a, 1);
    const int mode = compare_mode(e, a, 2);
    if (v1.is_null() || v2.is_null()) return Value::null();
    return Value::i2(static_cast<i16>(e.compare_strings(str_of(e, v1), str_of(e, v2), mode == 1)));
}

Value f_replace(Impl& e, Frame&, Args& a) {
    Value ve = arg(e, a, 0), vf = arg(e, a, 1), vr = arg(e, a, 2);
    const i32 start = int_arg(e, a, 3, 1);
    const i32 count = int_arg(e, a, 4, -1);
    const int mode = compare_mode(e, a, 5);
    if (ve.is_null() || vf.is_null() || vr.is_null()) raise(err::InvalidNull);
    if (start < 1 || count < -1) raise(err::InvalidCall);
    const std::u16string s = str_of(e, ve), find = str_of(e, vf), rep = str_of(e, vr);
    if (static_cast<usize>(start) > s.size()) return str_value(u"");
    std::u16string src = s.substr(static_cast<usize>(start - 1));
    if (find.empty() || count == 0) return str_value(src);
    std::u16string out;
    usize pos = 0;
    i32 done = 0;
    for (;;) {
        if (count != -1 && done >= count) break;
        const usize p = find_text(e, src, find, pos, mode == 1);
        if (p == std::u16string::npos) break;
        out.append(src, pos, p - pos);
        out += rep;
        pos = p + find.size();
        ++done;
    }
    out.append(src, pos, std::u16string::npos);
    return str_value(out);
}

Value f_split(Impl& e, Frame&, Args& a) {
    Value v = arg(e, a, 0);
    if (v.is_null()) raise(err::InvalidNull);
    auto dv = opt(e, a, 1);
    if (dv && dv->is_null()) raise(err::InvalidNull);
    const std::u16string delim = dv ? str_of(e, *dv) : u" ";
    const i32 count = int_arg(e, a, 2, -1);
    const int mode = compare_mode(e, a, 3);
    if (count < -1) raise(err::InvalidCall);
    const std::u16string s = str_of(e, v);
    std::vector<Value> parts;
    if (s.empty()) return Value::array(SafeArray::vector({}));
    if (delim.empty() || count == 1) return Value::array(SafeArray::vector({str_value(s)}));
    usize pos = 0;
    for (;;) {
        if (count != -1 && static_cast<i32>(parts.size()) == count - 1) {
            parts.push_back(str_value(s.substr(pos)));
            break;
        }
        const usize p = find_text(e, s, delim, pos, mode == 1);
        if (p == std::u16string::npos) {
            parts.push_back(str_value(s.substr(pos)));
            break;
        }
        parts.push_back(str_value(s.substr(pos, p - pos)));
        pos = p + delim.size();
    }
    if (count == 0) parts.clear();
    return Value::array(SafeArray::vector(std::move(parts)));
}

const SafeArray& one_dim(const Value& v) {
    if (!v.is_array() || !v.arr) raise(err::TypeMismatch);
    if (v.arr->dims.size() != 1) raise(err::Subscript);
    return *v.arr;
}

Value f_join(Impl& e, Frame&, Args& a) {
    Value v = arg(e, a, 0);
    auto dv = opt(e, a, 1);
    if (dv && dv->is_null()) raise(err::InvalidNull);
    const std::u16string delim = dv ? str_of(e, *dv) : u" ";
    if (!v.is_array() || !v.arr) raise(err::TypeMismatch);
    if (v.arr->dims.empty()) return str_value(u"");
    if (v.arr->dims.size() != 1) raise(err::Subscript);
    std::u16string out;
    bool first = true;
    for (const Value& el : v.arr->data) {
        Value x = el.is_object() ? e.default_value(el, u"") : el;
        if (x.is_null() || x.is_array()) raise(err::TypeMismatch);
        if (!first) out += delim;
        out += str_of(e, x);
        first = false;
    }
    return str_value(out);
}

Value f_filter(Impl& e, Frame&, Args& a) {
    Value v = arg(e, a, 0);
    Value match = arg(e, a, 1);
    auto inc = opt(e, a, 2);
    const bool include = inc ? to_bool(*inc, e.locale) : true;
    const int mode = compare_mode(e, a, 3);
    if (match.is_null()) raise(err::InvalidNull);
    const SafeArray& arr = one_dim(v);
    const std::u16string m = str_of(e, match);
    std::vector<Value> out;
    for (const Value& el : arr.data) {
        Value x = el.is_object() ? e.default_value(el, u"") : el;
        if (x.is_null()) raise(err::TypeMismatch);
        const std::u16string s = str_of(e, x);
        const bool found = find_text(e, s, m, 0, mode == 1) != std::u16string::npos;
        if (found == include) out.push_back(str_value(s));
    }
    return Value::array(SafeArray::vector(std::move(out)));
}

Value f_escape(Impl& e, Frame&, Args& a) {
    Value v = arg(e, a, 0);
    if (v.is_null()) return Value::null();
    const std::u16string s = str_of(e, v);
    std::u16string out;
    static const char16_t* hex = u"0123456789ABCDEF";
    for (char16_t c : s) {
        if ((c >= u'A' && c <= u'Z') || (c >= u'a' && c <= u'z') || (c >= u'0' && c <= u'9') || c == u'@' ||
            c == u'*' || c == u'_' || c == u'+' || c == u'-' || c == u'.' || c == u'/') {
            out.push_back(c);
        } else if (c < 256) {
            out.push_back(u'%');
            out.push_back(hex[c >> 4]);
            out.push_back(hex[c & 15]);
        } else {
            out += u"%u";
            for (int sh = 12; sh >= 0; sh -= 4) out.push_back(hex[(c >> sh) & 15]);
        }
    }
    return str_value(out);
}

Value f_unescape(Impl& e, Frame&, Args& a) {
    Value v = arg(e, a, 0);
    if (v.is_null()) return Value::null();
    const std::u16string s = str_of(e, v);
    auto hexv = [](char16_t c) -> int {
        if (c >= u'0' && c <= u'9') return c - u'0';
        if (c >= u'a' && c <= u'f') return c - u'a' + 10;
        if (c >= u'A' && c <= u'F') return c - u'A' + 10;
        return -1;
    };
    std::u16string out;
    for (usize i = 0; i < s.size(); ++i) {
        if (s[i] == u'%') {
            if (i + 6 <= s.size() && (s[i + 1] == u'u' || s[i + 1] == u'U')) {
                const int d0 = hexv(s[i + 2]), d1 = hexv(s[i + 3]), d2 = hexv(s[i + 4]), d3 = hexv(s[i + 5]);
                if (d0 >= 0 && d1 >= 0 && d2 >= 0 && d3 >= 0) {
                    out.push_back(static_cast<char16_t>((d0 << 12) | (d1 << 8) | (d2 << 4) | d3));
                    i += 5;
                    continue;
                }
            }
            if (i + 3 <= s.size()) {
                const int h = hexv(s[i + 1]), l = hexv(s[i + 2]);
                if (h >= 0 && l >= 0) {
                    out.push_back(static_cast<char16_t>((h << 4) | l));
                    i += 2;
                    continue;
                }
            }
        }
        out.push_back(s[i]);
    }
    return str_value(out);
}

// ---- type information -----------------------------------------------------------------

std::u16string type_name_of(Impl& e, const Value& v) {
    if (v.is_array()) return u"Variant()";
    switch (v.type) {
    case vt::Empty: return u"Empty";
    case vt::Null: return u"Null";
    case vt::I2: return u"Integer";
    case vt::I4: return u"Long";
    case vt::R4: return u"Single";
    case vt::R8: return u"Double";
    case vt::CY: return u"Currency";
    case vt::Date: return u"Date";
    case vt::BStr: return u"String";
    case vt::Bool: return u"Boolean";
    case vt::Error: return u"Error";
    case vt::Decimal: return u"Decimal";
    case vt::UI1: return u"Byte";
    case vt::Dispatch: return v.obj ? v.obj->type_name() : u"Nothing";
    case vt::Unknown: return v.obj ? u"Unknown" : u"Nothing";
    default: return u"Unknown";
    }
    (void)e;
}

Value f_typename(Impl& e, Frame&, Args& a) {
    if (a.size() < 1) raise(err::ArgNotOptional);
    return str_value(type_name_of(e, a[0]));
}

Value f_vartype(Impl& e, Frame&, Args& a) {
    if (a.size() < 1) raise(err::ArgNotOptional);
    const Value& v = a[0];
    if (v.is_array()) return Value::i2(static_cast<i16>(vt::Array | vt::Variant));
    if (v.is_object() && v.obj) {
        // An object with a default property reports that property's type.
        Args none;
        Value r;
        ExcepInfo ex;
        if (!hr::failed(v.obj->invoke(DISPID_VALUE, DISPATCH_PROPERTYGET | DISPATCH_METHOD, none, &r, ex)) &&
            !r.is_object())
            return Value::i2(static_cast<i16>(r.is_array() ? (vt::Array | vt::Variant) : r.type));
        return Value::i2(static_cast<i16>(v.type));
    }
    (void)e;
    return Value::i2(static_cast<i16>(v.type));
}

Value f_isarray(Impl&, Frame&, Args& a) { return Value::boolean(a.size() > 0 && a[0].is_array()); }
Value f_isempty(Impl&, Frame&, Args& a) { return Value::boolean(a.size() > 0 && a[0].is_empty()); }
Value f_isnull(Impl&, Frame&, Args& a) { return Value::boolean(a.size() > 0 && a[0].is_null()); }
Value f_isobject(Impl&, Frame&, Args& a) { return Value::boolean(a.size() > 0 && a[0].is_object()); }
Value f_isnumeric(Impl& e, Frame&, Args& a) {
    if (a.size() < 1) raise(err::ArgNotOptional);
    Value v = a[0];
    if (v.is_array()) return Value::boolean(false);
    if (v.is_object()) {
        try {
            v = e.default_value(v, u"");
        } catch (ScriptError&) {
            return Value::boolean(false);
        }
    }
    return Value::boolean(is_numeric(v, e.locale));
}
Value f_isdate(Impl& e, Frame&, Args& a) {
    if (a.size() < 1) raise(err::ArgNotOptional);
    Value v = a[0];
    if (v.is_object()) {
        try {
            v = e.default_value(v, u"");
        } catch (ScriptError&) {
            return Value::boolean(false);
        }
    }
    if (v.type == vt::Date) return Value::boolean(true);
    if (v.is_string()) return Value::boolean(parse_date(v.str, e.locale).has_value());
    return Value::boolean(false);
}

// ---- arrays -------------------------------------------------------------------------------

Value f_array(Impl&, Frame&, Args& a) {
    std::vector<Value> items;
    for (usize i = 0; i < a.size(); ++i) {
        Value v = a[i];
        v.literal = false;
        if (v.arr) v.arr = v.arr->clone();
        items.push_back(std::move(v));
    }
    return Value::array(SafeArray::vector(std::move(items)));
}

Value bound(Impl& e, Args& a, bool upper_bound) {
    if (a.size() < 1) raise(err::ArgNotOptional);
    const Value& v = a[0];
    if (!v.is_array() || !v.arr) raise(err::TypeMismatch);
    const i32 dim = int_arg(e, a, 1, 1);
    if (dim < 1 || static_cast<usize>(dim) > v.arr->dims.size()) raise(err::Subscript);
    const SafeArray::Bound& b = v.arr->dims[static_cast<usize>(dim - 1)];
    return Value::i4(upper_bound ? b.lbound + static_cast<i32>(b.count) - 1 : b.lbound);
}
Value f_lbound(Impl& e, Frame&, Args& a) { return bound(e, a, false); }
Value f_ubound(Impl& e, Frame&, Args& a) { return bound(e, a, true); }

// ---- dates -------------------------------------------------------------------------------

DateParts parts_of(Impl& e, const Value& v) {
    DateParts p;
    if (!date_split(date_arg(e, v), p)) raise(err::Overflow);
    return p;
}

template <int DateParts::*Field>
Value date_field(Impl& e, Args& a) {
    Value v = arg(e, a, 0);
    if (v.is_null()) return Value::null();
    const DateParts p = parts_of(e, v);
    return Value::i2(static_cast<i16>(p.*Field));
}
Value f_year(Impl& e, Frame&, Args& a) { return date_field<&DateParts::year>(e, a); }
Value f_month(Impl& e, Frame&, Args& a) { return date_field<&DateParts::month>(e, a); }
Value f_day(Impl& e, Frame&, Args& a) { return date_field<&DateParts::day>(e, a); }
Value f_hour(Impl& e, Frame&, Args& a) { return date_field<&DateParts::hour>(e, a); }
Value f_minute(Impl& e, Frame&, Args& a) { return date_field<&DateParts::minute>(e, a); }
Value f_second(Impl& e, Frame&, Args& a) { return date_field<&DateParts::second>(e, a); }

/// vbSunday..vbSaturday (1..7), vbUseSystemDayOfWeek (0) from the locale.
int first_day(Impl& e, Args& a, usize i, int def) {
    auto v = opt(e, a, i);
    int fd = v ? to_long(*v, e.locale) : def;
    if (fd < 0 || fd > 7) raise(err::InvalidCall);
    if (fd == 0) fd = (e.locale.first_day_of_week + 1) % 7 + 1;  // 0 = Monday in the locale
    return fd;
}

Value f_weekday(Impl& e, Frame&, Args& a) {
    Value v = arg(e, a, 0);
    const int fd = first_day(e, a, 1, 1);
    if (v.is_null()) return Value::null();
    const DateParts p = parts_of(e, v);
    return Value::i2(static_cast<i16>((p.weekday - (fd - 1) + 7) % 7 + 1));
}

Value f_weekdayname(Impl& e, Frame&, Args& a) {
    const i32 n = int_arg(e, a, 0, 1);
    auto ab = opt(e, a, 1);
    const bool abbrev = ab ? to_bool(*ab, e.locale) : false;
    const int fd = first_day(e, a, 2, 0);
    if (n < 1 || n > 7) raise(err::InvalidCall);
    const int day = (n - 1 + fd - 1) % 7;
    return str_value(abbrev ? e.locale.abbrev_days[day] : e.locale.days[day]);
}

Value f_monthname(Impl& e, Frame&, Args& a) {
    const i32 n = int_arg(e, a, 0, 1);
    auto ab = opt(e, a, 1);
    const bool abbrev = ab ? to_bool(*ab, e.locale) : false;
    if (n < 1 || n > 12) raise(err::InvalidCall);
    return str_value(abbrev ? e.locale.abbrev_months[n - 1] : e.locale.months[n - 1]);
}

Value checked_date(double d) {
    if (!(d >= kMinDate && d < 2958466.0)) raise(err::InvalidCall);
    return Value::date(d);
}

Value f_dateserial(Impl& e, Frame&, Args& a) {
    i32 y = int_arg(e, a, 0, 0);
    const i32 m = int_arg(e, a, 1, 0);
    const i32 d = int_arg(e, a, 2, 0);
    if (y >= 0 && y < 100) y = expand_year(y, e.locale);
    return checked_date(serial_date(y, m, d));
}

Value f_timeserial(Impl& e, Frame&, Args& a) {
    const i32 h = int_arg(e, a, 0, 0), m = int_arg(e, a, 1, 0), s = int_arg(e, a, 2, 0);
    // The DATE is the signed day fraction itself (measured: TimeSerial(-1,
    // 0, 0) shows as 1:00:00 AM, TimeSerial(25, 61, 61) as 12/31/1899
    // 2:02:01 AM).
    return checked_date(serial_time(h, m, s));
}

Value f_datevalue(Impl& e, Frame&, Args& a) {
    Value v = arg(e, a, 0);
    if (v.is_null()) return Value::null();
    const double d = date_arg(e, v);
    return Value::date(date_days(d));
}

Value f_timevalue(Impl& e, Frame&, Args& a) {
    Value v = arg(e, a, 0);
    if (v.is_null()) return Value::null();
    const double d = date_arg(e, v);
    return Value::date(date_time(d));
}

/// A DATE as a linear day count (negative dates keep a positive time).
double linear(double d) { return d >= 0 ? d : 2 * std::trunc(d) - d; }
double from_linear(double x) {
    // floor(x) is the day; x - floor(x) the time of that day.
    const double day = std::floor(x);
    const double t = x - day;
    if (day >= 0) return day + t;
    return make_date(day, t);
}

int interval_of(const std::u16string& s) {
    const std::u16string k = fold(s);
    if (k == u"yyyy") return 0;
    if (k == u"q") return 1;
    if (k == u"m") return 2;
    if (k == u"y") return 3;
    if (k == u"d") return 4;
    if (k == u"w") return 5;
    if (k == u"ww") return 6;
    if (k == u"h") return 7;
    if (k == u"n") return 8;
    if (k == u"s") return 9;
    raise(err::InvalidCall);
}

Value f_dateadd(Impl& e, Frame&, Args& a) {
    const int iv = interval_of(text_arg(e, a, 0));
    const double n = std::trunc(num_arg(e, a, 1));
    Value dv = arg(e, a, 2);
    if (dv.is_null()) return Value::null();
    const double d = date_arg(e, dv);
    DateParts p = parts_of(e, Value::date(d));
    const double t = date_time(d);
    switch (iv) {
    case 0: case 1: case 2: {
        const i64 months = static_cast<i64>(n) * (iv == 0 ? 12 : iv == 1 ? 3 : 1);
        i64 total = static_cast<i64>(p.year) * 12 + (p.month - 1) + months;
        const i64 y = total >= 0 ? total / 12 : (total - 11) / 12;
        const i64 m = total - y * 12 + 1;
        static const int md[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
        int maxd = md[m - 1];
        if (m == 2 && ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0)) maxd = 29;
        const i64 day = std::min<i64>(p.day, maxd);
        if (y < 100 || y > 9999) raise(err::InvalidCall);
        return checked_date(make_date(serial_date(y, m, day), t));
    }
    case 3: case 4: case 5: case 6: {
        const double days = n * (iv == 6 ? 7 : 1);
        return checked_date(from_linear(linear(d) + days));
    }
    default: {
        const double secs = n * (iv == 7 ? 3600 : iv == 8 ? 60 : 1);
        const double x = linear(d) + secs / 86400.0;
        // Round to the second.
        const double r = std::floor(x) + std::nearbyint((x - std::floor(x)) * 86400.0) / 86400.0;
        return checked_date(from_linear(r));
    }
    }
}

/// Week number of a day relative to the week-start day (Sunday = 1).
i64 week_index(double day_number, int fd) {
    // day_number % 7: 12/30/1899 (day 0) was a Saturday (weekday 6).
    const i64 dn = static_cast<i64>(std::floor(day_number));
    const i64 wd = ((dn % 7) + 7 + 6) % 7;            // 0 = Sunday
    const i64 offset = (wd - (fd - 1) + 7) % 7;       // days since week start
    const i64 start = dn - offset;
    return start >= 0 ? start / 7 : (start - 6) / 7;
}

Value f_datediff(Impl& e, Frame&, Args& a) {
    const int iv = interval_of(text_arg(e, a, 0));
    Value v1 = arg(e, a, 1), v2 = arg(e, a, 2);
    const int fd = first_day(e, a, 3, 1);
    if (v1.is_null() || v2.is_null()) return Value::null();
    const double d1 = date_arg(e, v1), d2 = date_arg(e, v2);
    const DateParts p1 = parts_of(e, Value::date(d1)), p2 = parts_of(e, Value::date(d2));
    const double l1 = linear(d1), l2 = linear(d2);
    i64 r = 0;
    switch (iv) {
    case 0: r = p2.year - p1.year; break;
    case 1: r = (p2.year * 4 + (p2.month - 1) / 3) - (p1.year * 4 + (p1.month - 1) / 3); break;
    case 2: r = (static_cast<i64>(p2.year) * 12 + p2.month) - (static_cast<i64>(p1.year) * 12 + p1.month); break;
    case 3: case 4: r = static_cast<i64>(std::floor(l2) - std::floor(l1)); break;
    case 5: r = static_cast<i64>(std::trunc((std::floor(l2) - std::floor(l1)) / 7)); break;
    case 6: r = week_index(std::floor(l2), fd) - week_index(std::floor(l1), fd); break;
    case 7: case 8: case 9: {
        const double unit = iv == 7 ? 24.0 : iv == 8 ? 1440.0 : 86400.0;
        auto ticks = [&](double l) { return std::floor(std::nearbyint(l * 86400.0) / (86400.0 / unit)); };
        r = static_cast<i64>(ticks(l2) - ticks(l1));
        break;
    }
    default: break;
    }
    if (r > 2147483647LL || r < -2147483648LL) raise(err::Overflow);
    return Value::i4(static_cast<i32>(r));
}

Value f_datepart(Impl& e, Frame&, Args& a) {
    const int iv = interval_of(text_arg(e, a, 0));
    Value dv = arg(e, a, 1);
    const int fd = first_day(e, a, 2, 1);
    auto fwv = opt(e, a, 3);
    int fw = fwv ? to_long(*fwv, e.locale) : 1;
    if (fw < 0 || fw > 3) raise(err::InvalidCall);
    if (fw == 0) fw = e.locale.first_week_of_year + 1;
    if (dv.is_null()) return Value::null();
    const double d = date_arg(e, dv);
    const DateParts p = parts_of(e, Value::date(d));
    switch (iv) {
    case 0: return Value::i2(static_cast<i16>(p.year));
    case 1: return Value::i2(static_cast<i16>((p.month - 1) / 3 + 1));
    case 2: return Value::i2(static_cast<i16>(p.month));
    case 3: {
        const double jan1 = serial_date(p.year, 1, 1);
        return Value::i2(static_cast<i16>(std::floor(linear(d)) - jan1 + 1));
    }
    case 4: return Value::i2(static_cast<i16>(p.day));
    case 5: return Value::i2(static_cast<i16>((p.weekday - (fd - 1) + 7) % 7 + 1));
    case 6: {
        // Week 1 per vbFirstJan1 / vbFirstFourDays / vbFirstFullWeek.
        auto week1_start = [&](int year) {
            const double jan1 = serial_date(year, 1, 1);
            const i64 dn = static_cast<i64>(jan1);
            const i64 wd = ((dn % 7) + 7 + 6) % 7;
            const i64 off = (wd - (fd - 1) + 7) % 7;   // days of the previous year in Jan 1's week
            double start = jan1 - static_cast<double>(off);
            if (fw == 2 && off > 3) start += 7;        // fewer than four days in the new year
            if (fw == 3 && off > 0) start += 7;        // not a full week
            return start;
        };
        const double day = std::floor(linear(d));
        double start = week1_start(p.year);
        if (day < start) start = week1_start(p.year - 1);
        else if (fw != 1 && day >= week1_start(p.year + 1)) start = week1_start(p.year + 1);
        return Value::i2(static_cast<i16>(std::floor((day - start) / 7) + 1));
    }
    case 7: return Value::i2(static_cast<i16>(p.hour));
    case 8: return Value::i2(static_cast<i16>(p.minute));
    default: return Value::i2(static_cast<i16>(p.second));
    }
}

Value f_now(Impl&, Frame&, Args&) { return Value::date(now_date()); }
Value f_date(Impl&, Frame&, Args&) { return Value::date(std::floor(now_date())); }
Value f_time(Impl&, Frame&, Args&) {
    const double n = now_date();
    return Value::date(n - std::floor(n));
}
Value f_timer(Impl&, Frame&, Args&) { return Value::r4(timer_seconds()); }

// ---- formatting ----------------------------------------------------------------------------

/// Tri-state argument: -2 (vbUseDefault) = locale, True (-1), False (0).
int tristate(Impl& e, Args& a, usize i) {
    auto v = opt(e, a, i);
    if (!v) return -2;
    const i32 t = to_long(*v, e.locale);
    if (t < -2 || t > 0) raise(err::InvalidCall);
    return t;
}

/// Digits of |value| rounded half away from zero at @p digits decimals,
/// starting from its 15-significant-digit decimal form.
void rounded_digits(double value, int digits, std::string& whole, std::string& frac) {
    char buf[64];
    std::snprintf(buf, sizeof buf, "%.14e", std::fabs(value));
    std::string mant;
    const char* p = buf;
    for (; *p != 'e'; ++p)
        if (*p >= '0' && *p <= '9') mant.push_back(*p);
    const int exp = std::atoi(p + 1);
    // mant = d0 d1 ... d14 ; value = 0.d0d1... * 10^(exp+1)
    std::string all;  // decimal digits with the point after position `point`
    int point = exp + 1;
    if (point <= 0) {
        all = std::string(static_cast<usize>(-point), '0') + mant;
        point = 0;
    } else {
        all = mant;
        if (static_cast<int>(all.size()) < point) all.append(static_cast<usize>(point) - all.size(), '0');
    }
    const usize keep = static_cast<usize>(point + digits);
    if (all.size() < keep + 1) all.append(keep + 1 - all.size(), '0');
    const bool up = all[keep] >= '5';
    std::string kept = all.substr(0, keep);
    if (up) {
        int i = static_cast<int>(kept.size()) - 1;
        for (; i >= 0; --i) {
            if (kept[static_cast<usize>(i)] == '9') {
                kept[static_cast<usize>(i)] = '0';
            } else {
                ++kept[static_cast<usize>(i)];
                break;
            }
        }
        if (i < 0) {
            kept.insert(kept.begin(), '1');
            ++point;
        }
    }
    whole = kept.substr(0, static_cast<usize>(point));
    frac = kept.substr(static_cast<usize>(point));
    while (whole.size() > 1 && whole[0] == '0') whole.erase(0, 1);
    if (whole.empty()) whole = "0";
}

std::u16string group(const std::string& whole, const std::vector<int>& grouping, const std::u16string& sep) {
    if (grouping.empty() || grouping[0] == 0) return to_u16(whole);
    std::u16string out;
    std::vector<std::string> parts;
    std::string rest = whole;
    usize gi = 0;
    while (!rest.empty()) {
        const int g = grouping[std::min(gi, grouping.size() - 1)];
        if (g == 0) {
            parts.push_back(rest);
            break;
        }
        if (static_cast<int>(rest.size()) <= g) {
            parts.push_back(rest);
            break;
        }
        parts.push_back(rest.substr(rest.size() - static_cast<usize>(g)));
        rest.erase(rest.size() - static_cast<usize>(g));
        if (gi + 1 < grouping.size()) ++gi;
    }
    for (auto it = parts.rbegin(); it != parts.rend(); ++it) {
        if (!out.empty()) out += sep;
        out += to_u16(*it);
    }
    return out;
}

/// The number part of FormatNumber/Currency/Percent; @p negative reports
/// whether a sign or parentheses apply.
std::u16string format_digits(double value, int digits, int leading, int group_digits, const LocaleInfo& loc,
                             const std::u16string& dec, const std::u16string& thou, const std::vector<int>& grouping,
                             bool& negative) {
    std::string whole, frac;
    rounded_digits(value, digits, whole, frac);
    const bool zero = whole == "0" && frac.find_first_not_of('0') == std::string::npos;
    negative = value < 0 && !zero;
    std::u16string out;
    const bool lead = leading == -2 ? loc.leading_zero : leading != 0;
    const bool grp = group_digits == -2 ? true : group_digits != 0;
    if (!(whole == "0" && !lead && digits > 0)) out = grp ? group(whole, grouping, thou) : to_u16(whole);
    if (digits > 0) {
        out += dec;
        out += to_u16(frac);
    }
    return out;
}

Value format_number_impl(Impl& e, Args& a, int kind) {
    Value v = arg(e, a, 0);
    if (v.is_null() || (v.is_string() && !parse_number(v.str, e.locale))) raise(err::TypeMismatch);
    const double d = to_r8(v, e.locale);
    const LocaleInfo& loc = e.locale;
    i32 digits = int_arg(e, a, 1, -1);
    if (digits < -1) raise(err::InvalidCall);
    if (digits == -1) digits = kind == 1 ? loc.currency_digits : loc.num_digits;
    if (digits > 99) raise(err::InvalidCall);
    const int leading = tristate(e, a, 2);
    const int parens = tristate(e, a, 3);
    const int grp = tristate(e, a, 4);
    const double val = kind == 2 ? d * 100 : d;
    bool negative = false;
    const std::u16string body = format_digits(val, digits, leading, grp, loc, kind == 1 ? loc.mon_decimal : loc.decimal,
                                              kind == 1 ? loc.mon_thousand : loc.thousand,
                                              kind == 1 ? loc.mon_grouping : loc.grouping, negative);
    if (kind == 1) {
        // LOCALE_ICURRENCY / LOCALE_INEGCURR patterns.
        const std::u16string& c = loc.currency;
        std::u16string pos;
        switch (loc.positive_currency) {
        case 0: pos = c + body; break;
        case 1: pos = body + c; break;
        case 2: pos = c + u" " + body; break;
        default: pos = body + u" " + c; break;
        }
        if (!negative) return str_value(pos);
        const bool use_parens = parens == -2 ? (loc.negative_currency == 0 || loc.negative_currency == 4 ||
                                                loc.negative_currency == 14 || loc.negative_currency == 15)
                                             : parens != 0;
        if (use_parens) return str_value(u"(" + pos + u")");
        return str_value(loc.negative_sign + pos);
    }
    std::u16string s = body;
    if (kind == 2) s += u"%";
    if (!negative) return str_value(s);
    const bool use_parens = parens == -2 ? loc.negative_number == 0 : parens != 0;
    if (use_parens) return str_value(u"(" + s + u")");
    switch (loc.negative_number) {
    case 2: return str_value(loc.negative_sign + u" " + s);
    case 3: return str_value(s + loc.negative_sign);
    case 4: return str_value(s + u" " + loc.negative_sign);
    default: return str_value(loc.negative_sign + s);
    }
}
Value f_formatnumber(Impl& e, Frame&, Args& a) { return format_number_impl(e, a, 0); }
Value f_formatcurrency(Impl& e, Frame&, Args& a) { return format_number_impl(e, a, 1); }
Value f_formatpercent(Impl& e, Frame&, Args& a) { return format_number_impl(e, a, 2); }

Value f_formatdatetime(Impl& e, Frame&, Args& a) {
    Value v = arg(e, a, 0);
    const i32 kind = int_arg(e, a, 1, 0);
    if (v.is_null()) raise(err::TypeMismatch);
    const double d = date_arg(e, v);
    switch (kind) {
    case 0: return str_value(format_date(d, e.locale));
    case 1: return str_value(format_picture(d, e.locale.long_date, e.locale));
    case 2: return str_value(format_picture(d, e.locale.short_date, e.locale));
    case 3: return str_value(format_picture(d, e.locale.long_time, e.locale));
    case 4: return str_value(format_picture(d, u"HH:mm", e.locale));
    default: raise(err::InvalidCall);
    }
}

// ---- objects, scripts, environment ------------------------------------------------------------

Value f_createobject(Impl& e, Frame&, Args& a) {
    const std::u16string progid = text_arg(e, a, 0);
    auto sv = opt(e, a, 1);
    const std::u16string server = sv ? str_of(e, *sv) : u"";
    Value out;
    const HRESULT h = e.host.create_object(progid, server, out);
    if (hr::failed(h)) {
        ScriptError err = com_error(h, nullptr, progid);
        if (err.number < 0 || err.number == err::NoAutomation) err = runtime_error(err::CantCreateObject, progid);
        throw err;
    }
    return out;
}

Value f_getobject(Impl& e, Frame&, Args& a) {
    auto pv = opt(e, a, 0);
    auto cv = opt(e, a, 1);
    std::u16string path, cls;
    if (pv) path = str_of(e, *pv);
    if (cv) cls = str_of(e, *cv);
    Value out;
    const HRESULT h = e.host.get_object(pv ? &path : nullptr, cv ? &cls : nullptr, out);
    if (hr::failed(h)) {
        ScriptError err = com_error(h, nullptr, path.empty() ? cls : path);
        if (err.number < 0) err = runtime_error(err::CantCreateObject, path.empty() ? cls : path);
        throw err;
    }
    return out;
}

Value f_getref(Impl& e, Frame&, Args& a) { return Value::object(e.get_ref(text_arg(e, a, 0))); }

Value f_eval(Impl& e, Frame& f, Args& a) { return e.eval_in(text_arg(e, a, 0), f); }
Value f_execute(Impl& e, Frame& f, Args& a) {
    e.execute_in(text_arg(e, a, 0), f);
    return {};
}
Value f_executeglobal(Impl& e, Frame&, Args& a) {
    e.execute_in(text_arg(e, a, 0), e.globals);
    return {};
}

Value f_rnd(Impl& e, Frame&, Args& a) {
    auto v = opt(e, a, 0);
    if (v && v->is_null()) raise(err::InvalidNull);
    std::optional<float> x;
    if (v) x = static_cast<float>(to_r8(*v, e.locale));
    return Value::r4(e.rnd(x));
}
Value f_randomize(Impl& e, Frame&, Args& a) {
    auto v = opt(e, a, 0);
    std::optional<double> s;
    if (v) {
        if (v->is_null()) raise(err::InvalidNull);
        s = to_r8(*v, e.locale);
    }
    e.randomize(s);
    return {};
}

Value f_rgb(Impl& e, Frame&, Args& a) {
    auto c = [&](usize i) {
        const i32 v = int_arg(e, a, i, 0);
        if (v < 0) raise(err::InvalidCall);
        return std::min(v, 255);
    };
    const i32 r = c(0), g = c(1), b = c(2);
    return Value::i4(r | (g << 8) | (b << 16));
}

Value f_scriptengine(Impl&, Frame&, Args&) { return str_value(u"VBScript"); }
// Measured on Windows 11 (dynamic.vbs): 10 and 8.
Value f_sev_major(Impl&, Frame&, Args&) { return Value::i4(10); }
Value f_sev_minor(Impl&, Frame&, Args&) { return Value::i4(8); }
Value f_sev_build(Impl&, Frame&, Args&) { return Value::i4(16384); }

Value f_getlocale(Impl& e, Frame&, Args&) { return Value::i4(static_cast<i32>(e.lcid)); }
Value f_setlocale(Impl& e, Frame&, Args& a) {
    const i32 previous = static_cast<i32>(e.lcid);
    auto v = opt(e, a, 0);
    u32 lcid = e.host.user_lcid();
    if (v) {
        if (v->is_string()) {
            // A locale name or a numeric string.
            auto n = parse_number(v->str, e.locale);
            if (!n) raise(err::InvalidCall);
            lcid = static_cast<u32>(*n);
        } else {
            lcid = static_cast<u32>(to_long(*v, e.locale));
        }
        if (lcid == 0) lcid = e.host.user_lcid();
    }
    e.lcid = lcid;
    e.locale = e.host.locale(lcid);
    return Value::i4(previous);
}

Value f_msgbox(Impl& e, Frame&, Args& a) {
    const std::u16string prompt = text_arg(e, a, 0);
    const i32 buttons = int_arg(e, a, 1, 0);
    auto tv = opt(e, a, 2);
    const std::u16string title = tv ? str_of(e, *tv) : u"";
    i32 result = 0;
    const HRESULT h = e.host.message_box(prompt, buttons, title, result);
    if (hr::failed(h)) raise(com_error(h, nullptr, u"MsgBox"));
    return Value::i4(result);
}

Value f_inputbox(Impl& e, Frame&, Args& a) {
    const std::u16string prompt = text_arg(e, a, 0);
    auto tv = opt(e, a, 1);
    auto dv = opt(e, a, 2);
    std::optional<std::u16string> result;
    const HRESULT h = e.host.input_box(prompt, tv ? str_of(e, *tv) : u"", dv ? str_of(e, *dv) : u"", result);
    if (hr::failed(h)) raise(com_error(h, nullptr, u"InputBox"));
    return str_value(result.value_or(u""));
}

Value f_loadpicture(Impl&, Frame&, Args&) {
    // OleLoadPicture through the host is not wired: the documented failure.
    std::fprintf(stderr, "[vitreo] UNIMPLEMENTED vbscript!LoadPicture: picture loading\n");
    raise(481);
}

const Builtin kBuiltins[] = {
    {u"Abs", 1, 1, f_abs}, {u"Array", 0, 1 << 20, f_array}, {u"Asc", 1, 1, f_asc}, {u"AscB", 1, 1, f_ascb},
    {u"AscW", 1, 1, f_ascw}, {u"Atn", 1, 1, f_atn}, {u"CBool", 1, 1, f_cbool}, {u"CByte", 1, 1, f_cbyte},
    {u"CCur", 1, 1, f_ccur}, {u"CDate", 1, 1, f_cdate}, {u"CDbl", 1, 1, f_cdbl}, {u"Chr", 1, 1, f_chr},
    {u"ChrB", 1, 1, f_chrb}, {u"ChrW", 1, 1, f_chrw}, {u"CInt", 1, 1, f_cint}, {u"CLng", 1, 1, f_clng},
    {u"Cos", 1, 1, f_cos}, {u"CreateObject", 1, 2, f_createobject}, {u"CSng", 1, 1, f_csng},
    {u"CStr", 1, 1, f_cstr}, {u"Date", 0, 0, f_date}, {u"DateAdd", 3, 3, f_dateadd},
    {u"DateDiff", 3, 5, f_datediff}, {u"DatePart", 2, 4, f_datepart}, {u"DateSerial", 3, 3, f_dateserial},
    {u"DateValue", 1, 1, f_datevalue}, {u"Day", 1, 1, f_day}, {u"Escape", 1, 1, f_escape},
    {u"Eval", 1, 1, f_eval}, {u"Execute", 1, 1, f_execute}, {u"ExecuteGlobal", 1, 1, f_executeglobal},
    {u"Exp", 1, 1, f_exp}, {u"Filter", 2, 4, f_filter}, {u"Fix", 1, 1, f_fix},
    {u"FormatCurrency", 1, 5, f_formatcurrency}, {u"FormatDateTime", 1, 2, f_formatdatetime},
    {u"FormatNumber", 1, 5, f_formatnumber}, {u"FormatPercent", 1, 5, f_formatpercent},
    {u"GetLocale", 0, 0, f_getlocale}, {u"GetObject", 0, 2, f_getobject}, {u"GetRef", 1, 1, f_getref},
    {u"Hex", 1, 1, f_hex}, {u"Hour", 1, 1, f_hour}, {u"InputBox", 1, 7, f_inputbox}, {u"InStr", 2, 4, f_instr},
    {u"InStrB", 2, 4, f_instrb}, {u"InStrRev", 2, 4, f_instrrev}, {u"Int", 1, 1, f_int},
    {u"IsArray", 1, 1, f_isarray}, {u"IsDate", 1, 1, f_isdate}, {u"IsEmpty", 1, 1, f_isempty},
    {u"IsNull", 1, 1, f_isnull}, {u"IsNumeric", 1, 1, f_isnumeric}, {u"IsObject", 1, 1, f_isobject},
    {u"Join", 1, 2, f_join}, {u"LBound", 1, 2, f_lbound}, {u"LCase", 1, 1, f_lcase}, {u"Left", 2, 2, f_left},
    {u"LeftB", 2, 2, f_leftb}, {u"Len", 1, 1, f_len}, {u"LenB", 1, 1, f_lenb},
    {u"LoadPicture", 1, 1, f_loadpicture}, {u"Log", 1, 1, f_log}, {u"LTrim", 1, 1, f_ltrim},
    {u"Mid", 2, 3, f_mid}, {u"MidB", 2, 3, f_midb}, {u"Minute", 1, 1, f_minute}, {u"Month", 1, 1, f_month},
    {u"MonthName", 1, 2, f_monthname}, {u"MsgBox", 1, 5, f_msgbox}, {u"Now", 0, 0, f_now},
    {u"Oct", 1, 1, f_oct}, {u"Randomize", 0, 1, f_randomize}, {u"Replace", 3, 6, f_replace},
    {u"RGB", 3, 3, f_rgb}, {u"Right", 2, 2, f_right}, {u"RightB", 2, 2, f_rightb}, {u"Rnd", 0, 1, f_rnd},
    {u"Round", 1, 2, f_round}, {u"RTrim", 1, 1, f_rtrim}, {u"ScriptEngine", 0, 0, f_scriptengine},
    {u"ScriptEngineBuildVersion", 0, 0, f_sev_build}, {u"ScriptEngineMajorVersion", 0, 0, f_sev_major},
    {u"ScriptEngineMinorVersion", 0, 0, f_sev_minor}, {u"Second", 1, 1, f_second},
    {u"SetLocale", 0, 1, f_setlocale}, {u"Sgn", 1, 1, f_sgn}, {u"Sin", 1, 1, f_sin}, {u"Space", 1, 1, f_space},
    {u"Split", 1, 4, f_split}, {u"Sqr", 1, 1, f_sqr}, {u"StrComp", 2, 3, f_strcomp}, {u"String", 2, 2, f_string},
    {u"StrReverse", 1, 1, f_strreverse}, {u"Tan", 1, 1, f_tan}, {u"Time", 0, 0, f_time},
    {u"Timer", 0, 0, f_timer}, {u"TimeSerial", 3, 3, f_timeserial}, {u"TimeValue", 1, 1, f_timevalue},
    {u"Trim", 1, 1, f_trim}, {u"TypeName", 1, 1, f_typename}, {u"UBound", 1, 2, f_ubound},
    {u"UCase", 1, 1, f_ucase}, {u"Unescape", 1, 1, f_unescape}, {u"VarType", 1, 1, f_vartype},
    {u"Weekday", 1, 2, f_weekday}, {u"WeekdayName", 1, 3, f_weekdayname}, {u"Year", 1, 1, f_year},
};

struct ConstEntry {
    const char16_t* name;
    i32 value;
};
const ConstEntry kIntConstants[] = {
    // VBScript Language Reference "Constants" (values measured: dynamic.vbs).
    {u"vbBinaryCompare", 0}, {u"vbTextCompare", 1}, {u"vbDatabaseCompare", 2},
    {u"vbSunday", 1}, {u"vbMonday", 2}, {u"vbTuesday", 3}, {u"vbWednesday", 4}, {u"vbThursday", 5},
    {u"vbFriday", 6}, {u"vbSaturday", 7}, {u"vbUseSystemDayOfWeek", 0}, {u"vbUseSystem", 0},
    {u"vbFirstJan1", 1}, {u"vbFirstFourDays", 2}, {u"vbFirstFullWeek", 3},
    {u"vbGeneralDate", 0}, {u"vbLongDate", 1}, {u"vbShortDate", 2}, {u"vbLongTime", 3}, {u"vbShortTime", 4},
    {u"vbOKOnly", 0}, {u"vbOKCancel", 1}, {u"vbAbortRetryIgnore", 2}, {u"vbYesNoCancel", 3}, {u"vbYesNo", 4},
    {u"vbRetryCancel", 5}, {u"vbCritical", 16}, {u"vbQuestion", 32}, {u"vbExclamation", 48},
    {u"vbInformation", 64}, {u"vbDefaultButton1", 0}, {u"vbDefaultButton2", 256}, {u"vbDefaultButton3", 512},
    {u"vbDefaultButton4", 768}, {u"vbApplicationModal", 0}, {u"vbSystemModal", 4096},
    {u"vbMsgBoxHelpButton", 16384}, {u"vbMsgBoxSetForeground", 65536}, {u"vbMsgBoxRight", 524288},
    {u"vbMsgBoxRtlReading", 1048576},
    {u"vbOK", 1}, {u"vbCancel", 2}, {u"vbAbort", 3}, {u"vbRetry", 4}, {u"vbIgnore", 5}, {u"vbYes", 6}, {u"vbNo", 7},
    {u"vbEmpty", 0}, {u"vbNull", 1}, {u"vbInteger", 2}, {u"vbLong", 3}, {u"vbSingle", 4}, {u"vbDouble", 5},
    {u"vbCurrency", 6}, {u"vbDate", 7}, {u"vbString", 8}, {u"vbObject", 9}, {u"vbError", 10},
    {u"vbBoolean", 11}, {u"vbVariant", 12}, {u"vbDataObject", 13}, {u"vbDecimal", 14}, {u"vbByte", 17},
    {u"vbArray", 8192},
    {u"vbBlack", 0}, {u"vbRed", 255}, {u"vbGreen", 65280}, {u"vbYellow", 65535}, {u"vbBlue", 16711680},
    {u"vbMagenta", 16711935}, {u"vbCyan", 16776960}, {u"vbWhite", 16777215},
    {u"vbUseDefault", -2}, {u"vbTrue", -1}, {u"vbFalse", 0},
};

}  // namespace

const Builtin* find_builtin(std::u16string_view folded) {
    static const std::unordered_map<std::u16string, const Builtin*> map = [] {
        std::unordered_map<std::u16string, const Builtin*> m;
        for (const Builtin& b : kBuiltins) m[fold(b.name)] = &b;
        return m;
    }();
    auto it = map.find(std::u16string(folded));
    return it == map.end() ? nullptr : it->second;
}

std::optional<Value> find_constant(std::u16string_view folded) {
    static const std::unordered_map<std::u16string, Value> map = [] {
        std::unordered_map<std::u16string, Value> m;
        for (const ConstEntry& c : kIntConstants) {
            // Subtypes measured (constants.vbs): the colors and vbMsgBox* are Long,
            // every other numeric constant Integer.
            const std::u16string k = fold(c.name);
            const bool is_long = k == u"vbred" || k == u"vbgreen" || k == u"vbyellow" || k == u"vbblue" ||
                                 k == u"vbmagenta" || k == u"vbcyan" || k == u"vbwhite" || k == u"vbblack" ||
                                 k.rfind(u"vbmsgbox", 0) == 0 || c.value > 32767 || c.value < -32768;
            m[k] = is_long ? Value::i4(c.value) : Value::i2(static_cast<i16>(c.value));
        }
        m[u"vbobjecterror"] = Value::i4(static_cast<i32>(0x80040000u));
        m[u"vbcr"] = Value::string(u"\r");
        m[u"vblf"] = Value::string(u"\n");
        m[u"vbcrlf"] = Value::string(u"\r\n");
        m[u"vbnewline"] = Value::string(u"\r\n");
        m[u"vbnullchar"] = Value::string(std::u16string(1, u'\0'));
        m[u"vbnullstring"] = Value::string(u"");
        m[u"vbtab"] = Value::string(u"\t");
        m[u"vbverticaltab"] = Value::string(u"\v");
        m[u"vbformfeed"] = Value::string(u"\f");
        return m;
    }();
    auto it = map.find(std::u16string(folded));
    if (it == map.end()) return std::nullopt;
    return it->second;
}

}  // namespace vitreo::winapi::vbscript
