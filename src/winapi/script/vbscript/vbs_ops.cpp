// SPDX-License-Identifier: LGPL-2.1-only
/// @file vbs_ops.cpp
/// @brief VBScript operators: result subtypes, promotion on overflow, Null
/// propagation, and the comparison rules for mixed string/number operands.
///
/// Measured with cscript (tools/oracle_probe/vbscript/scripts/arith_types.vbs,
/// compare.vbs, literals.vbs; tests/oracle_data/vbscript):
///   * + - * keep the wider operand subtype (Byte < Integer < Long, Single,
///     Double), Single with Long is Double, any Currency makes Currency,
///     Date with a number is Date and Date - Date is Double; Boolean and
///     Empty act as Integer; an integer result that does not fit is
///     promoted (Byte -> Integer -> Long -> Double);
///   * + of two strings, or of a string and Empty, concatenates; a string
///     with a number converts to Double;
///   * / is Double (Single / Single is Single); \ and Mod work on Byte,
///     Integer or Long (everything else rounds to Long);
///   * Not / And / Or / Xor / Eqv / Imp: Boolean with Boolean is Boolean,
///     Byte with Byte is Byte, Integer-sized operands give Integer,
///     anything else Long; Null follows VarAnd/VarOr/VarImp;
///   * comparing a string with a number: when the number is a literal the
///     string converts to a number (Type mismatch if it cannot), when only
///     the string is a literal the number converts to a string, otherwise
///     the number is less than the string.

#include "winapi/script/vbscript/vbs_interp.hpp"

#include <cmath>
#include <limits>

namespace vitreo::winapi::vbscript {

namespace {

enum Rank : int { RNone = 0, RByte = 1, RInt = 2, RLong = 3, RSingle = 4, RDouble = 5, RCur = 6, RDate = 7 };

[[nodiscard]] Rank rank_of(const Value& v) {
    switch (v.type) {
    case vt::Empty: case vt::Bool: case vt::I2: case vt::I1: return RInt;
    case vt::UI1: return RByte;
    case vt::I4: case vt::UI2: case vt::Int: case vt::UInt: return RLong;
    case vt::UI4: case vt::I8: case vt::UI8: case vt::Decimal: return RDouble;
    case vt::R4: return RSingle;
    case vt::R8: return RDouble;
    case vt::CY: return RCur;
    case vt::Date: return RDate;
    case vt::BStr: return RDouble;
    default: return RNone;
    }
}

[[nodiscard]] i64 int_of(const Value& v) {
    if (v.type == vt::Bool) return v.i != 0 ? -1 : 0;
    if (v.type == vt::Empty) return 0;
    return v.i;
}

/// An exact integer result in the narrowest of rank..Long that holds it,
/// else Double.
[[nodiscard]] Value fit_integer(i64 r, Rank rank) {
    if (rank <= RByte && r >= 0 && r <= 255) return Value::ui1(static_cast<u8>(r));
    if (rank <= RInt && r >= -32768 && r <= 32767) return Value::i2(static_cast<i16>(r));
    if (r >= std::numeric_limits<i32>::min() && r <= std::numeric_limits<i32>::max()) return Value::i4(static_cast<i32>(r));
    return Value::r8(static_cast<double>(r));
}

[[nodiscard]] Value checked_double(double d) {
    if (std::isnan(d)) raise(err::InvalidCall);
    if (std::isinf(d)) raise(err::Overflow);
    return Value::r8(d);
}

[[nodiscard]] Value date_result(double d) {
    if (!(d >= kMinDate && d < 2958466.0)) raise(err::Overflow);
    return Value::date(d);
}

/// Integer operand of \ Mod and the logical operators.
struct IntOperand {
    i64 value;
    Rank rank;  ///< RByte / RInt / RLong
    bool boolean;
};

[[nodiscard]] IntOperand int_operand(const Value& v, const LocaleInfo& loc, bool logical) {
    switch (v.type) {
    case vt::UI1: return {v.i, RByte, false};
    case vt::Bool: return {v.i != 0 ? -1 : 0, RInt, true};
    case vt::I2: case vt::I1: return {v.i, RInt, false};
    case vt::Empty: return {0, logical ? RLong : RInt, false};
    default: {
        Value l = to_i4(v, loc);
        return {l.i, RLong, false};
    }
    }
}

[[nodiscard]] Value int_result(i64 r, Rank rank, bool both_bool) {
    if (both_bool) return Value::boolean(r != 0);
    if (rank == RByte) return Value::ui1(static_cast<u8>(r & 0xFF));
    if (rank == RInt) return Value::i2(static_cast<i16>(r));
    return Value::i4(static_cast<i32>(r));
}

[[nodiscard]] std::u16string string_detail(const Value& a, const Value& b) {
    if (a.is_string()) return value_detail(a);
    if (b.is_string()) return value_detail(b);
    return {};
}

}  // namespace

int Engine::Impl::compare_strings(const std::u16string& a, const std::u16string& b, bool text) const {
    if (!text) {
        const int c = a.compare(b);
        return c < 0 ? -1 : c > 0 ? 1 : 0;
    }
    const std::u16string ua = upper(a), ub = upper(b);
    const int c = ua.compare(ub);
    return c < 0 ? -1 : c > 0 ? 1 : 0;
}

Value Engine::Impl::unary(Op op, const Value& a) {
    if (a.is_array() || (a.type == vt::Error)) raise(err::TypeMismatch);
    switch (op) {
    case Op::Plus:
        return a;
    case Op::Neg:
        switch (a.type) {
        case vt::Null: return Value::null();
        case vt::Empty: return Value::i2(0);
        case vt::Bool: return Value::i2(static_cast<i16>(a.i != 0 ? 1 : 0));
        case vt::UI1: return Value::i2(static_cast<i16>(-a.i));
        case vt::I2: case vt::I1: return fit_integer(-a.i, RInt);
        case vt::I4: return fit_integer(-a.i, RLong);
        case vt::R4: return Value::r4(-a.f);
        case vt::R8: return Value::r8(-a.d);
        case vt::CY:
            if (a.i == std::numeric_limits<i64>::min()) raise(err::Overflow);
            return Value::cy(-a.i);
        case vt::Date: return date_result(-a.d);
        case vt::BStr: {
            try {
                return checked_double(-to_r8(a, locale));
            } catch (ScriptError& e) {
                if (e.detail.empty()) e.detail = value_detail(a);
                throw;
            }
        }
        default: return checked_double(-to_r8(a, locale));
        }
    case Op::Not: {
        if (a.is_null()) return Value::null();
        if (a.type == vt::Bool) return Value::boolean(a.i == 0);
        if (a.type == vt::Empty) return Value::i4(-1);
        const IntOperand o = int_operand(a, locale, true);
        return int_result(~o.value, o.rank, false);
    }
    default:
        raise(err::TypeMismatch);
    }
}

Value Engine::Impl::binary(Op op, const Value& a, const Value& b) {
    if (a.is_array() || b.is_array() || a.type == vt::Error || b.type == vt::Error) raise(err::TypeMismatch);
    if (op == Op::Concat) {
        if (a.is_null() && b.is_null()) return Value::null();
        if (a.odd_byte || b.odd_byte) {
            // VarCat joins byte lengths (measured: ChrB(65) & ChrB(0) is "A").
            std::vector<u8> bytes;
            auto add = [&](const Value& v) {
                const std::u16string s = v.is_string() ? v.str : default_string(v, locale);
                const usize n = s.size() * 2 - (v.is_string() && v.odd_byte ? 1 : 0);
                for (usize k = 0; k < n; ++k) bytes.push_back(static_cast<u8>((s[k / 2] >> ((k % 2) * 8)) & 0xFF));
            };
            add(a);
            add(b);
            Value r;
            r.type = vt::BStr;
            for (usize k = 0; k < bytes.size(); k += 2)
                r.str.push_back(static_cast<char16_t>(bytes[k] | (k + 1 < bytes.size() ? bytes[k + 1] << 8 : 0)));
            r.odd_byte = (bytes.size() % 2) != 0;
            return r;
        }
        return Value::string(default_string(a, locale) + default_string(b, locale));
    }
    // Logical operators.
    if (op == Op::And || op == Op::Or || op == Op::Xor || op == Op::Eqv || op == Op::Imp) {
        const bool an = a.is_null(), bn = b.is_null();
        if (an || bn) {
            if (an && bn) return Value::null();
            const Value& other = an ? b : a;
            const IntOperand o = int_operand(other, locale, true);
            switch (op) {
            case Op::And:
                if (o.value == 0) return int_result(0, o.rank, o.boolean);
                return Value::null();
            case Op::Or:
                if (o.value == -1) return int_result(-1, o.rank, o.boolean);
                return Value::null();
            case Op::Imp:
                if (an) {
                    if (o.value == -1) return int_result(-1, o.rank, o.boolean);
                    return Value::null();
                }
                if (o.value == 0) return int_result(-1, o.rank, o.boolean);
                return Value::null();
            default:
                return Value::null();
            }
        }
        const IntOperand x = int_operand(a, locale, true);
        const IntOperand y = int_operand(b, locale, true);
        const bool both_bool = x.boolean && y.boolean;
        Rank rank = std::max(x.rank, y.rank);
        if (x.rank == RByte && y.rank == RByte) rank = RByte;
        else if (rank == RByte) rank = RInt;
        i64 r = 0;
        switch (op) {
        case Op::And: r = x.value & y.value; break;
        case Op::Or: r = x.value | y.value; break;
        case Op::Xor: r = x.value ^ y.value; break;
        case Op::Eqv: r = ~(x.value ^ y.value); break;
        default: r = (~x.value) | y.value; break;
        }
        return int_result(r, rank, both_bool);
    }
    if (a.is_null() || b.is_null()) return Value::null();
    if (op == Op::Add) {
        if (a.is_string() && (b.is_string() || b.is_empty())) return Value::string(a.str + b.str);
        if (b.is_string() && a.is_empty()) return Value::string(b.str);
    }
    try {
        if (op == Op::IntDiv || op == Op::Mod) {
            const IntOperand x = int_operand(a, locale, false);
            const IntOperand y = int_operand(b, locale, false);
            if (y.value == 0) raise(err::DivByZero);
            Rank rank = std::max(x.rank, y.rank);
            if (rank < RByte) rank = RInt;
            if (x.rank != y.rank && rank == RByte) rank = RInt;
            const i64 r = op == Op::IntDiv ? x.value / y.value : x.value % y.value;
            if (rank == RLong) {
                if (r > std::numeric_limits<i32>::max() || r < std::numeric_limits<i32>::min()) raise(err::Overflow);
                return Value::i4(static_cast<i32>(r));
            }
            return fit_integer(r, rank);
        }
        if (op == Op::Pow) {
            const double x = to_r8(a, locale), y = to_r8(b, locale);
            const double r = std::pow(x, y);
            if (std::isnan(r)) raise(err::InvalidCall);
            if (std::isinf(r)) raise(x == 0 ? err::InvalidCall : err::Overflow);
            return Value::r8(r);
        }
        const Rank ra = rank_of(a), rb = rank_of(b);
        if (ra == RNone || rb == RNone) raise(err::TypeMismatch);
        if (op == Op::Div) {
            const double x = to_r8(a, locale), y = to_r8(b, locale);
            if (y == 0) raise(x == 0 ? err::Overflow : err::DivByZero);
            if (a.type == vt::R4 && b.type == vt::R4) {
                const float r = static_cast<float>(x / y);
                if (std::isinf(r)) raise(err::Overflow);
                return Value::r4(r);
            }
            return checked_double(x / y);
        }
        // + - *
        if (ra == RDate || rb == RDate) {
            const double x = to_r8(a, locale), y = to_r8(b, locale);
            if (op == Op::Mul) return checked_double(x * y);
            if (op == Op::Sub && ra == RDate && rb == RDate) return checked_double(x - y);
            return date_result(op == Op::Add ? x + y : x - y);
        }
        if (ra == RCur || rb == RCur) {
            const i64 x = a.type == vt::CY ? a.i : cy_from_double(to_r8(a, locale));
            const i64 y = b.type == vt::CY ? b.i : cy_from_double(to_r8(b, locale));
            __int128 r;
            if (op == Op::Add) r = static_cast<__int128>(x) + y;
            else if (op == Op::Sub) r = static_cast<__int128>(x) - y;
            else return Value::cy(cy_from_double((static_cast<double>(x) / 10000.0) * (static_cast<double>(y) / 10000.0)));
            if (r > std::numeric_limits<i64>::max() || r < std::numeric_limits<i64>::min()) raise(err::Overflow);
            return Value::cy(static_cast<i64>(r));
        }
        const Rank r = std::max(ra, rb);
        if (r <= RLong) {
            const i64 x = int_of(a), y = int_of(b);
            i64 res = op == Op::Add ? x + y : op == Op::Sub ? x - y : x * y;
            Rank rank = r;
            if (a.type == vt::Bool && b.type == vt::Bool) rank = RInt;
            if (ra == RByte && rb == RByte) rank = RByte;
            else if (rank == RByte) rank = RInt;
            return fit_integer(res, rank);
        }
        const double x = to_r8(a, locale), y = to_r8(b, locale);
        const double res = op == Op::Add ? x + y : op == Op::Sub ? x - y : x * y;
        if (r == RSingle && ra != RLong && rb != RLong) {
            const float f = static_cast<float>(res);
            if (std::isinf(f)) raise(err::Overflow);
            return Value::r4(f);
        }
        return checked_double(res);
    } catch (ScriptError& e) {
        if (e.number == err::TypeMismatch && e.detail.empty()) e.detail = string_detail(a, b);
        throw;
    }
}

Value Engine::Impl::compare(Op op, const Value& a, const Value& b) {
    if (a.is_array() || b.is_array() || a.type == vt::Error || b.type == vt::Error) raise(err::TypeMismatch);
    if (a.is_null() || b.is_null()) return Value::null();
    int c = 0;
    const bool as = a.is_string(), bs = b.is_string();
    auto numeric = [&](const Value& x, const Value& y) {
        if (x.type == vt::CY && y.type == vt::CY) return x.i < y.i ? -1 : x.i > y.i ? 1 : 0;
        // A Single against a Double compares at Single precision (measured:
        // CSng(0.1) = 0.1 is True).
        if ((x.type == vt::R4 && (y.type == vt::R8 || y.type == vt::R4)) || (y.type == vt::R4 && x.type == vt::R8)) {
            const float fx = static_cast<float>(to_r8(x, locale)), fy = static_cast<float>(to_r8(y, locale));
            return fx < fy ? -1 : fx > fy ? 1 : 0;
        }
        const double dx = to_r8(x, locale), dy = to_r8(y, locale);
        return dx < dy ? -1 : dx > dy ? 1 : 0;
    };
    if (as && bs) {
        c = compare_strings(a.str, b.str, false);
    } else if (as && b.is_empty()) {
        c = compare_strings(a.str, u"", false);
    } else if (bs && a.is_empty()) {
        c = compare_strings(u"", b.str, false);
    } else if (!as && !bs) {
        c = numeric(a, b);
    } else {
        const Value& s = as ? a : b;
        const Value& n = as ? b : a;
        if (n.literal) {
            // The string converts to the literal's type.
            double sv;
            try {
                if (n.type == vt::Bool) sv = to_bool(s, locale) ? -1.0 : 0.0;
                else sv = to_r8(s, locale);
            } catch (ScriptError& e) {
                if (e.detail.empty()) e.detail = value_detail(s);
                throw;
            }
            const double nv = to_r8(n, locale);
            const int cmp = sv < nv ? -1 : sv > nv ? 1 : 0;
            c = as ? cmp : -cmp;
        } else if (s.literal) {
            const std::u16string ns = default_string(n, locale);
            const int cmp = compare_strings(s.str, ns, false);
            c = as ? cmp : -cmp;
        } else {
            c = as ? 1 : -1;  // a number is less than a string
        }
    }
    bool r = false;
    switch (op) {
    case Op::Eq: r = c == 0; break;
    case Op::Ne: r = c != 0; break;
    case Op::Lt: r = c < 0; break;
    case Op::Gt: r = c > 0; break;
    case Op::Le: r = c <= 0; break;
    case Op::Ge: r = c >= 0; break;
    default: break;
    }
    return Value::boolean(r);
}

}  // namespace vitreo::winapi::vbscript
