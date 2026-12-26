// SPDX-License-Identifier: LGPL-2.1-only
//
// SET /A (Learn "set": operators, precedence, 32-bit integers, octal and
// hexadecimal constants, undefined variables are zero). Error texts and
// their ERRORLEVEL values measured by tools/oracle_probe/cmd set_a /
// cmdcmdline rows (x86 = x64).

#include "winapi/system/sysprog/cmd/cmd_interp.hpp"

namespace vitreo::winapi::sysprog::cmd {

namespace {

constexpr u32 kUnbalanced = 1073750988;      // 0x400023CC
constexpr u32 kMissingOperand = 1073750989;  // 0x400023CD
constexpr u32 kMissingOperator = 1073750990; // 0x400023CE
constexpr u32 kInvalidNumber = 1073750991;   // 0x400023CF
constexpr u32 kNumberTooBig = 1073750992;    // 0x400023D0
constexpr u32 kDivideByZero = 1073750993;    // 0x400023D1

[[nodiscard]] bool is_operator_char(char16_t c) {
    switch (c) {
        case u'(': case u')': case u'!': case u'~': case u'-': case u'*': case u'/': case u'%': case u'+':
        case u'<': case u'>': case u'&': case u'^': case u'|': case u'=': case u',':
            return true;
        default:
            return false;
    }
}

class Arith {
public:
    Arith(Interpreter& in, Str text) : in_(in), s_(std::move(text)) {}

    bool run(i32& value) {
        value = comma();
        if (error_ != 0) return false;
        skip();
        if (p_ < s_.size()) {
            error_ = kMissingOperator;
            return false;
        }
        return true;
    }
    [[nodiscard]] u32 error() const { return error_; }

private:
    void skip() {
        while (p_ < s_.size() && (is_blank(s_[p_]) || s_[p_] == u'"')) ++p_;
    }
    [[nodiscard]] char16_t at(usize k = 0) const { return p_ + k < s_.size() ? s_[p_ + k] : 0; }
    void fail(u32 e) {
        if (error_ == 0) error_ = e;
    }
    [[nodiscard]] bool failed() const { return error_ != 0; }

    i32 comma() {
        i32 v = assign();
        for (;;) {
            if (failed()) return 0;
            skip();
            if (at() != u',') return v;
            ++p_;
            v = assign();
        }
    }

    /// An identifier at the current position (no skipping), or empty.
    Str identifier() {
        const usize start = p_;
        if (p_ >= s_.size()) return {};
        const char16_t c = s_[p_];
        if ((c >= u'0' && c <= u'9') || is_operator_char(c) || is_blank(c) || c == u'"') return {};
        while (p_ < s_.size() && !is_operator_char(s_[p_]) && !is_blank(s_[p_]) && s_[p_] != u'"') ++p_;
        return s_.substr(start, p_ - start);
    }

    i32 variable_value(const Str& name) {
        const auto v = in_.h.get_env(name);
        if (!v || v->empty()) return 0;
        return leading_int(*v);
    }

    i32 assign() {
        skip();
        const usize save = p_;
        const Str name = identifier();
        if (!name.empty()) {
            skip();
            Str op;
            static const char* kOps[] = {"<<=", ">>=", "*=", "/=", "%=", "+=", "-=", "&=", "^=", "|=", "="};
            for (const char* o : kOps) {
                const Str so = S(o);
                if (s_.compare(p_, so.size(), so) == 0) {
                    if (so == u"=" && at(1) == u'=') break;
                    op = so;
                    break;
                }
            }
            if (!op.empty()) {
                p_ += op.size();
                const i32 rhs = assign();
                if (failed()) return 0;
                // The whole assignment parses before it is stored ("j=3>2"
                // leaves j alone).
                skip();
                if (at() != 0 && at() != u',' && at() != u')') {
                    fail(kMissingOperator);
                    return 0;
                }
                i32 v = rhs;
                if (op != u"=") {
                    const i32 cur = variable_value(name);
                    v = binary(op.substr(0, op.size() - 1), cur, rhs);
                    if (failed()) return 0;
                }
                (void)in_.h.set_env(name, to_str(v));
                return v;
            }
        }
        p_ = save;
        return bit_or();
    }

    i32 binary(const Str& op, i32 a, i32 b) {
        const u32 ua = static_cast<u32>(a), ub = static_cast<u32>(b);
        if (op == u"*") return static_cast<i32>(ua * ub);
        if (op == u"+") return static_cast<i32>(ua + ub);
        if (op == u"-") return static_cast<i32>(ua - ub);
        if (op == u"/" || op == u"%") {
            if (b == 0) {
                fail(kDivideByZero);
                return 0;
            }
            if (a == static_cast<i32>(0x80000000u) && b == -1) return op == u"/" ? a : 0;
            return op == u"/" ? a / b : a % b;
        }
        if (op == u"&") return static_cast<i32>(ua & ub);
        if (op == u"|") return static_cast<i32>(ua | ub);
        if (op == u"^") return static_cast<i32>(ua ^ ub);
        if (op == u"<<") return static_cast<i32>(ua << (ub & 31));
        if (op == u">>") return a >> (ub & 31);
        return 0;
    }

    /// Whether the binary operator @p op is next (and not an assignment).
    bool next_is(const char* op) {
        skip();
        const Str so = S(op);
        if (s_.compare(p_, so.size(), so) != 0) return false;
        const char16_t after = at(so.size());
        if (after == u'=') return false;
        if ((so == u"<" || so == u">") ) return false;
        if (so == u"|" && after == u'|') return false;
        if (so == u"&" && after == u'&') return false;
        return true;
    }

    i32 bit_or() {
        i32 v = bit_xor();
        while (!failed() && next_is("|")) {
            ++p_;
            v = binary(S("|"), v, bit_xor());
        }
        return v;
    }
    i32 bit_xor() {
        i32 v = bit_and();
        while (!failed() && next_is("^")) {
            ++p_;
            v = binary(S("^"), v, bit_and());
        }
        return v;
    }
    i32 bit_and() {
        i32 v = shift();
        while (!failed() && next_is("&")) {
            ++p_;
            v = binary(S("&"), v, shift());
        }
        return v;
    }
    i32 shift() {
        i32 v = add();
        for (;;) {
            if (failed()) return 0;
            if (next_is("<<")) {
                p_ += 2;
                v = binary(S("<<"), v, add());
            } else if (next_is(">>")) {
                p_ += 2;
                v = binary(S(">>"), v, add());
            } else {
                return v;
            }
        }
    }
    i32 add() {
        i32 v = mul();
        for (;;) {
            if (failed()) return 0;
            if (next_is("+")) {
                ++p_;
                v = binary(S("+"), v, mul());
            } else if (next_is("-")) {
                ++p_;
                v = binary(S("-"), v, mul());
            } else {
                return v;
            }
        }
    }
    i32 mul() {
        i32 v = unary();
        for (;;) {
            if (failed()) return 0;
            const char* op = next_is("*") ? "*" : next_is("/") ? "/" : next_is("%") ? "%" : nullptr;
            if (op == nullptr) return v;
            ++p_;
            const i32 r = unary();
            if (failed()) return 0;
            v = binary(S(op), v, r);
        }
    }
    i32 unary() {
        skip();
        const char16_t c = at();
        if (c == u'!') {
            ++p_;
            const i32 v = unary();
            return v == 0 ? 1 : 0;
        }
        if (c == u'~') {
            ++p_;
            return ~unary();
        }
        if (c == u'-') {
            ++p_;
            return static_cast<i32>(0u - static_cast<u32>(unary()));
        }
        if (c == u'+') {
            ++p_;
            return unary();
        }
        return primary();
    }
    i32 primary() {
        skip();
        const char16_t c = at();
        if (c == 0) {
            fail(kMissingOperand);
            return 0;
        }
        if (c == u'(') {
            ++p_;
            const i32 v = comma();
            if (failed()) return 0;
            skip();
            if (at() != u')') {
                fail(kUnbalanced);
                return 0;
            }
            ++p_;
            return v;
        }
        if (c >= u'0' && c <= u'9') return number();
        const Str name = identifier();
        if (name.empty()) {
            fail(kMissingOperand);
            return 0;
        }
        return variable_value(name);
    }
    i32 number() {
        const usize start = p_;
        while (p_ < s_.size()) {
            const char16_t c = s_[p_];
            const bool alnum = (c >= u'0' && c <= u'9') || (c >= u'a' && c <= u'z') || (c >= u'A' && c <= u'Z');
            if (!alnum) break;
            ++p_;
        }
        const Str t = s_.substr(start, p_ - start);
        u32 base = 10;
        usize i = 0;
        if (t.size() >= 2 && t[0] == u'0' && (t[1] == u'x' || t[1] == u'X')) {
            base = 16;
            i = 2;
            if (t.size() == 2) {
                fail(kInvalidNumber);
                return 0;
            }
        } else if (t.size() >= 2 && t[0] == u'0') {
            base = 8;
            i = 1;
        }
        u64 v = 0;
        for (; i < t.size(); ++i) {
            const char16_t c = t[i];
            u32 d = 0;
            if (c >= u'0' && c <= u'9') d = c - u'0';
            else if (c >= u'a' && c <= u'f') d = c - u'a' + 10;
            else if (c >= u'A' && c <= u'F') d = c - u'A' + 10;
            else d = 99;
            if (d >= base) {
                fail(kInvalidNumber);
                return 0;
            }
            v = v * base + d;
            if (v > 0xFFFFFFFFull) v = 0x100000000ull;
        }
        const u64 limit = base == 16 ? 0xFFFFFFFFull : 0x7FFFFFFFull;
        if (v > limit) {
            fail(kNumberTooBig);
            return 0;
        }
        return static_cast<i32>(static_cast<u32>(v));
    }

    Interpreter& in_;
    Str s_;
    usize p_ = 0;
    u32 error_ = 0;
};

}  // namespace

Interpreter::ArithResult Interpreter::arithmetic(const Str& expression) {
    Arith a(*this, expression);
    ArithResult r;
    if (a.run(r.value)) return r;
    r.ok = false;
    r.error = a.error();
    switch (r.error) {
        case kUnbalanced: err(S("Unbalanced parenthesis.\r\n")); break;
        case kMissingOperand: err(S("Missing operand.\r\n")); break;
        case kMissingOperator: err(S("Missing operator.\r\n")); break;
        case kInvalidNumber:
            err(S("Invalid number.  Numeric constants are either decimal (17),\r\nhexadecimal (0x11), or octal (021).\r\n"));
            break;
        case kNumberTooBig: err(S("Invalid number.  Numbers are limited to 32-bits of precision.\r\n")); break;
        case kDivideByZero: err(S("Divide by zero error.\r\n")); break;
        default: break;
    }
    return r;
}

}  // namespace vitreo::winapi::sysprog::cmd
