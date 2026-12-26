/// @file ntdll_crt_format.cpp
/// @brief ntdll.dll's formatted output (sprintf family) and input (sscanf
///        family). Contract: tests/winapi/ntdll/oracle/ntdll_crt_probe.c on
///        Windows 10.0.26200.
///
/// ntdll's output processor is the legacy CRT state machine (the same states
/// and transitions as Vitreo's msvcrt one in crt_printf.cpp) built without
/// floating point and without %n:
///  * a, A, e, E, f, F, g, G, n and P are ordinary characters: after a '%'
///    they are printed and consume no argument (a validating `_s` function
///    fails on them instead);
///  * h, l, L, w, j, F, N always size; hh means h, ll 64 bits, L and w size
///    an integer as int; I sizes only before 32, 64 or an integer type, z and
///    t only before an integer type -- otherwise the letter is printed;
///  * %Z is an ANSI_STRING, %wZ a UNICODE_STRING (Length counts bytes; a
///    precision is ignored; an odd UNICODE Length fails); %lZ and %hZ are
///    ANSI_STRINGs;
///  * wide <-> narrow conversion of characters and strings goes through the
///    ANSI code page; an unmappable character becomes '?'; a NUL byte inside
///    a narrow string written to wide output fails the call;
///  * the result is the character count or -1; the terminator is stored after
///    whatever was output whenever there is room, even after a failure.

#include "winapi/system/ntdll/ntdll_crt.hpp"
#include "winapi/system/ntdll/ntdll_crt_internal.hpp"

#include "winapi/system/ntdll/nls/codepage_convert.hpp"

#include <algorithm>
#include <cstring>
#include <cstdio>
#include <optional>

namespace vitreo::winapi::ntdll_crt::detail {

namespace {

constexpr u64 kTruncate = ~u64{0};

// ---- argument cursor (call slots or a va_list) ----------------------------

class Args {
public:
    static Args slots(usize first) { return Args(false, 0, first); }
    static Args va(GuestAddr p) { return Args(true, p, 0); }
    u64 take(Mem& g) {
        const bool is64 = g.m().cpu_is_64bit();
        if (va_) {
            const u64 v = is64 ? g.r64(p_) : g.r32(p_);
            p_ += is64 ? 8 : 4;
            return v;
        }
        const u64 v = g.m().arg(index_++);
        return is64 ? v : (v & 0xFFFFFFFFull);
    }
    u32 i32(Mem& g) { return static_cast<u32>(take(g)); }
    u64 ptr(Mem& g) { return take(g); }
    u64 i64(Mem& g) {
        if (g.m().cpu_is_64bit()) return take(g);
        const u64 lo = take(g) & 0xFFFFFFFFull;
        const u64 hi = take(g) & 0xFFFFFFFFull;
        return lo | (hi << 32);
    }

private:
    Args(bool va, GuestAddr p, usize first) : va_(va), p_(p), index_(first) {}
    bool va_;
    GuestAddr p_;
    usize index_;
};

// ---- the output sink --------------------------------------------------------

struct Sink {
    Mem& g;
    GuestAddr buf;       // 0: count only
    bool wide;
    u64 cap;             // units that may be stored
    u64 stored = 0;
    i64 count = 0;
    bool failed = false; // -1: a full buffer or a failed conversion

    void put(u32 c) {
        if (failed) return;
        if (Mem::faulted()) { failed = true; return; }
        if (buf != 0) {
            if (stored >= cap) { failed = true; return; }
            g.wc(buf + stored * (wide ? 2 : 1), wide, c);
            ++stored;
        }
        ++count;
    }
    void repeat(u32 c, i32 n) {
        if (n <= 0) return;
        if (buf == 0) {
            if (!failed) count += n;
            return;
        }
        for (i32 i = 0; i < n && !failed; ++i) put(c);
    }
    int result() const { return failed ? -1 : static_cast<int>(count); }
};

u16 acp_to_wide(u8 b, bool& ok) {
    u16 w = 0;
    const auto r = codepage::multi_byte_to_wide(codepage::kCpAcp, 0, &b, 1, &w, 1);
    ok = r.ok() && r.count == 1;
    return w;
}

std::vector<u8> wide_to_acp(u16 w) {
    u8 out[8] = {};
    const auto r = codepage::wide_to_multi_byte(codepage::kCpAcp, 0, &w, 1, out, sizeof out,
                                                nullptr, false);
    if (!r.ok() || r.count == 0) return {'?'};
    return std::vector<u8>(out, out + r.count);
}

// ---- the processor ----------------------------------------------------------

enum class State : u8 { Normal, Percent, Flag, Width, Dot, Precision, Size, Type, Invalid };
enum class Cls : u8 { Other, Percent, Dot, Star, Zero, Digit, FlagChar, SizeChar, TypeChar };
enum class Len : u8 { None, h, l, ll, I, I32, I64, L, w, j, z, t };

enum : unsigned {
    FL_SIGN = 0x01, FL_SIGNSP = 0x02, FL_LEFT = 0x04, FL_LEADZERO = 0x08,
    FL_SIGNED = 0x10, FL_ALTERNATE = 0x20, FL_NEGATIVE = 0x40, FL_FORCEOCTAL = 0x80,
};

bool is_int_type(u32 c) {
    return c == 'd' || c == 'i' || c == 'o' || c == 'u' || c == 'x' || c == 'X';
}

State next_state(State prev, Cls cls, bool validating) {
    using S = State;
    const bool mid = prev == S::Percent || prev == S::Flag || prev == S::Width ||
                     prev == S::Dot || prev == S::Precision || prev == S::Size;
    switch (cls) {
    case Cls::Other:
        if (validating && mid) return S::Invalid;
        return S::Normal;
    case Cls::Percent:
        if (prev == S::Normal || prev == S::Type) return S::Percent;
        if (validating && prev != S::Percent) return S::Invalid;
        return S::Normal;
    case Cls::Dot:
        if (prev == S::Percent || prev == S::Flag || prev == S::Width) return S::Dot;
        if (validating && (prev == S::Dot || prev == S::Precision || prev == S::Size)) return S::Invalid;
        return S::Normal;
    case Cls::Star:
        if (prev == S::Percent || prev == S::Flag) return S::Width;
        if (prev == S::Dot) return S::Precision;
        if (validating && (prev == S::Width || prev == S::Precision || prev == S::Size)) return S::Invalid;
        return S::Normal;
    case Cls::Zero:
        if (prev == S::Percent || prev == S::Flag) return S::Flag;
        if (prev == S::Width) return S::Width;
        if (prev == S::Dot || prev == S::Precision) return S::Precision;
        if (validating && prev == S::Size) return S::Invalid;
        return S::Normal;
    case Cls::Digit:
        if (prev == S::Percent || prev == S::Flag || prev == S::Width) return S::Width;
        if (prev == S::Dot || prev == S::Precision) return S::Precision;
        if (validating && prev == S::Size) return S::Invalid;
        return S::Normal;
    case Cls::FlagChar:
        if (prev == S::Percent || prev == S::Flag) return S::Flag;
        if (validating && mid) return S::Invalid;
        return S::Normal;
    case Cls::SizeChar:
        if (mid) return S::Size;
        return S::Normal;
    case Cls::TypeChar:
        if (mid) return S::Type;
        return S::Normal;
    }
    return S::Normal;
}

class Processor {
public:
    Processor(Mem& g, Sink& out, GuestAddr fmt, bool wide_fmt, Args args, bool validating)
        : g_(g), out_(out), fmt_(fmt), wide_(wide_fmt), args_(args), validating_(validating) {}

    /// Runs the format. False when a validating format is invalid.
    bool run() {
        State state = State::Normal;
        for (;;) {
            const u32 c = g_.rc(fmt_ + pos_ * unit(), wide_);
            ++pos_;
            if (c == 0) break;
            if (out_.failed) break;
            c_ = c;
            const Cls cls = classify(c);
            // I / z / t that size nothing are printed as ordinary characters.
            if (cls == Cls::Other && is_letter_size(c) && mid(state)) {
                state = State::Normal;
                out_.put(c);
                continue;
            }
            state = next_state(state, cls, validating_);
            if (state == State::Invalid) return false;
            switch (state) {
            case State::Normal: out_.put(c); break;
            case State::Percent:
                width_ = 0; flags_ = 0; precision_ = -1; len_ = Len::None;
                break;
            case State::Flag:
                switch (c) {
                case '-': flags_ |= FL_LEFT; break;
                case '+': flags_ |= FL_SIGN; break;
                case ' ': flags_ |= FL_SIGNSP; break;
                case '#': flags_ |= FL_ALTERNATE; break;
                case '0': flags_ |= FL_LEADZERO; break;
                default: break;
                }
                break;
            case State::Width:
                if (c == '*') {
                    width_ = static_cast<i32>(args_.i32(g_));
                    if (width_ < 0) { flags_ |= FL_LEFT; width_ = static_cast<i32>(0u - static_cast<u32>(width_)); }
                } else {
                    width_ = static_cast<i32>(static_cast<u32>(width_) * 10u + (c - '0'));
                }
                break;
            case State::Dot: precision_ = 0; break;
            case State::Precision:
                if (c == '*') {
                    precision_ = static_cast<i32>(args_.i32(g_));
                    if (precision_ < 0) precision_ = -1;
                } else {
                    precision_ = static_cast<i32>(static_cast<u32>(precision_) * 10u + (c - '0'));
                }
                break;
            case State::Size: size(c); break;
            case State::Type: type(c); break;
            case State::Invalid: break;
            }
        }
        if (validating_ && !(state == State::Normal || state == State::Type)) return false;
        return true;
    }

private:
    u64 unit() const { return wide_ ? 2 : 1; }
    u32 peek(u64 off = 0) const { return g_.rc(fmt_ + (pos_ + off) * unit(), wide_); }
    static bool mid(State s) {
        return s == State::Percent || s == State::Flag || s == State::Width ||
               s == State::Dot || s == State::Precision || s == State::Size;
    }
    static bool is_letter_size(u32 c) { return c == 'I' || c == 'z' || c == 't'; }

    Cls classify(u32 c) const {
        switch (c) {
        case ' ': case '#': case '+': case '-': return Cls::FlagChar;
        case '%': return Cls::Percent;
        case '*': return Cls::Star;
        case '.': return Cls::Dot;
        case '0': return Cls::Zero;
        case 'F': case 'L': case 'N': case 'h': case 'j': case 'l': case 'w':
            return Cls::SizeChar;
        case 'I': {
            const bool ok = (peek() == '3' && peek(1) == '2') ||
                            (peek() == '6' && peek(1) == '4') || is_int_type(peek());
            return ok ? Cls::SizeChar : Cls::Other;
        }
        case 'z': case 't':
            return is_int_type(peek()) ? Cls::SizeChar : Cls::Other;
        case 'C': case 'S': case 'X': case 'Z': case 'c': case 'd': case 'i':
        case 'o': case 'p': case 's': case 'u': case 'x':
            return Cls::TypeChar;
        default:
            if (c >= '1' && c <= '9') return Cls::Digit;
            return Cls::Other;
        }
    }

    void size(u32 c) {
        switch (c) {
        case 'h':
            if (peek() == 'h') ++pos_;
            len_ = Len::h;
            break;
        case 'l':
            if (peek() == 'l') { ++pos_; len_ = Len::ll; } else len_ = Len::l;
            break;
        case 'I':
            if (peek() == '3' && peek(1) == '2') { pos_ += 2; len_ = Len::I32; }
            else if (peek() == '6' && peek(1) == '4') { pos_ += 2; len_ = Len::I64; }
            else len_ = Len::I;
            break;
        case 'L': len_ = Len::L; break;
        case 'w': len_ = Len::w; break;
        case 'j': len_ = Len::j; break;
        case 'z': len_ = Len::z; break;
        case 't': len_ = Len::t; break;
        default: break;  // F, N: ignored
        }
    }

    unsigned int_bytes() const {
        const bool is64 = g_.m().cpu_is_64bit();
        switch (len_) {
        case Len::h: return 2;
        case Len::ll: case Len::I64: case Len::j: return 8;
        case Len::I: case Len::z: case Len::t: return is64 ? 8 : 4;
        default: return 4;
        }
    }
    bool wide_spec(u32 type) const {
        if (len_ == Len::l || len_ == Len::w) return true;
        if (len_ == Len::h) return false;
        const bool natural = type == 'c' || type == 's';
        return out_.wide == natural;
    }

    // Text produced by one conversion before padding: units in the output's
    // own width, or the failure of a conversion.
    struct Text {
        std::vector<u16> units;
        bool fail = false;
    };

    void put_text(const Text& t, const u16* prefix, int prefix_len) {
        const i32 len = static_cast<i32>(t.units.size());
        const i32 padding = static_cast<i32>(static_cast<u32>(width_) - static_cast<u32>(len) -
                                             static_cast<u32>(prefix_len));
        if (!(flags_ & (FL_LEFT | FL_LEADZERO))) out_.repeat(' ', padding);
        for (int i = 0; i < prefix_len; ++i) out_.put(prefix[i]);
        if ((flags_ & FL_LEADZERO) && !(flags_ & FL_LEFT)) out_.repeat('0', padding);
        for (const u16 u : t.units) out_.put(u);
        if (t.fail) { out_.failed = true; return; }
        if (flags_ & FL_LEFT) out_.repeat(' ', padding);
    }

    /// A narrow string's bytes for the output: as-is (narrow output) or one
    /// ACP character at a time (wide output; a NUL byte fails).
    void narrow_into(Text& t, const std::vector<u8>& bytes) {
        for (const u8 b : bytes) {
            if (!out_.wide) { t.units.push_back(b); continue; }
            if (b == 0) { t.fail = true; return; }
            bool ok = false;
            const u16 w = acp_to_wide(b, ok);
            if (!ok) { t.fail = true; return; }
            t.units.push_back(w);
        }
    }
    void wide_into(Text& t, const std::vector<u16>& units) {
        for (const u16 w : units) {
            if (out_.wide) { t.units.push_back(w); continue; }
            for (const u8 b : wide_to_acp(w)) t.units.push_back(b);
        }
    }

    void type(u32 c) {
        Text t;
        u16 prefix[2] = {};
        int prefix_len = 0;
        switch (c) {
        case 'c': case 'C': {
            const u32 v = args_.i32(g_);
            if (wide_spec(c)) {
                const u16 w = static_cast<u16>(v);
                if (out_.wide) t.units.push_back(w);
                else for (const u8 b : wide_to_acp(w)) t.units.push_back(b);
            } else {
                const u8 b = static_cast<u8>(v);
                if (!out_.wide) t.units.push_back(b);
                else {
                    bool ok = false;
                    const u16 w = acp_to_wide(b, ok);
                    t.units.push_back(ok ? w : 0);
                }
            }
            break;
        }
        case 's': case 'S': {
            const GuestAddr p = args_.ptr(g_);
            const bool wide_str = wide_spec(c);
            const u64 max = precision_ < 0 ? ~u64{0} : static_cast<u64>(precision_);
            if (p == 0) {
                static const char kNull[] = "(null)";
                std::vector<u8> bytes;
                for (u64 i = 0; i < 6 && i < max; ++i) bytes.push_back(static_cast<u8>(kNull[i]));
                narrow_into(t, bytes);
                break;
            }
            if (wide_str) {
                std::vector<u16> units;
                for (u64 i = 0; i < max; ++i) {
                    const u16 w = g_.r16(p + 2 * i);
                    if (w == 0) break;
                    units.push_back(w);
                }
                wide_into(t, units);
            } else {
                std::vector<u8> bytes;
                for (u64 i = 0; i < max; ++i) {
                    const u8 b = g_.r8(p + i);
                    if (b == 0) break;
                    bytes.push_back(b);
                }
                narrow_into(t, bytes);
            }
            break;
        }
        case 'Z': {
            const GuestAddr p = args_.ptr(g_);
            const bool unicode = len_ == Len::w;
            GuestAddr buffer = 0;
            u16 length = 0;
            if (p != 0) {
                length = g_.r16(p);
                buffer = g_.rptr(p + (g_.m().cpu_is_64bit() ? 8 : 4));
            }
            if (p == 0 || buffer == 0) {
                narrow_into(t, {'(', 'n', 'u', 'l', 'l', ')'});
                break;
            }
            if (unicode) {
                if (length & 1) { t.fail = true; break; }
                std::vector<u16> units;
                for (u32 i = 0; i < length / 2u; ++i) units.push_back(g_.r16(buffer + 2 * i));
                wide_into(t, units);
            } else {
                std::vector<u8> bytes;
                for (u32 i = 0; i < length; ++i) bytes.push_back(g_.r8(buffer + i));
                narrow_into(t, bytes);
            }
            break;
        }
        case 'p':
        case 'd': case 'i': case 'u': case 'o': case 'x': case 'X': {
            unsigned radix = 10;
            bool upper = false;
            unsigned bytes = int_bytes();
            if (c == 'd' || c == 'i') flags_ |= FL_SIGNED;
            if (c == 'o') { radix = 8; if (flags_ & FL_ALTERNATE) flags_ |= FL_FORCEOCTAL; }
            if (c == 'x' || c == 'X' || c == 'p') radix = 16;
            if (c == 'X' || c == 'p') upper = true;
            if (c == 'p') {
                bytes = g_.m().cpu_is_64bit() ? 8 : 4;
                precision_ = static_cast<i32>(2 * bytes);
            }
            u64 v = bytes == 8 ? args_.i64(g_) : args_.i32(g_);
            if (bytes == 2) v &= 0xFFFF;
            bool neg = false;
            if (flags_ & FL_SIGNED) {
                const i64 sv = bytes == 8 ? static_cast<i64>(v)
                             : bytes == 2 ? static_cast<i16>(v) : static_cast<i32>(static_cast<u32>(v));
                if (sv < 0) { neg = true; v = static_cast<u64>(0) - static_cast<u64>(sv); }
                if (bytes != 8) v &= 0xFFFFFFFFull;
            }
            if (neg) flags_ |= FL_NEGATIVE;
            i32 prec = precision_;
            if (prec < 0) prec = 1;
            else flags_ &= ~static_cast<unsigned>(FL_LEADZERO);
            if (prec > 512) prec = 512;
            std::string digits;
            u64 n = v;
            while (prec-- > 0 || n != 0) {
                u32 d = static_cast<u32>(n % radix);
                n /= radix;
                digits.push_back(static_cast<char>(d < 10 ? '0' + d : (upper ? 'A' : 'a') + d - 10));
            }
            std::reverse(digits.begin(), digits.end());
            if ((flags_ & FL_FORCEOCTAL) && (digits.empty() || digits[0] != '0')) digits.insert(digits.begin(), '0');
            for (const char ch : digits) t.units.push_back(static_cast<u8>(ch));
            if (flags_ & FL_SIGNED) {
                if (neg) prefix[prefix_len++] = '-';
                else if (flags_ & FL_SIGN) prefix[prefix_len++] = '+';
                else if (flags_ & FL_SIGNSP) prefix[prefix_len++] = ' ';
            }
            if ((c == 'x' || c == 'X') && (flags_ & FL_ALTERNATE) && v != 0) {
                prefix[prefix_len++] = '0';
                prefix[prefix_len++] = c == 'x' ? 'x' : 'X';
            }
            if (c == 'p' && (flags_ & FL_ALTERNATE)) {
                prefix[prefix_len++] = '0';
                prefix[prefix_len++] = 'X';
            }
            break;
        }
        default: break;
        }
        put_text(t, prefix, prefix_len);
    }

    Mem& g_;
    Sink& out_;
    GuestAddr fmt_;
    bool wide_;
    Args args_;
    bool validating_;
    u64 pos_ = 0;
    u32 c_ = 0;
    i32 width_ = 0;
    i32 precision_ = -1;
    unsigned flags_ = 0;
    Len len_ = Len::None;
};

/// Formats into @p buf (0 = count only) with room for @p cap units.
struct Formatted {
    int result;
    u64 stored;
    bool invalid;
};
Formatted format(Mem& g, bool wide, GuestAddr buf, u64 cap, GuestAddr fmt, Args args, bool validating) {
    Sink sink{g, buf, wide, cap};
    Processor p(g, sink, fmt, wide, args, validating);
    const bool ok = p.run();
    if (!ok) return {-1, sink.stored, true};
    return {sink.result(), sink.stored, false};
}

void nul(Mem& g, bool wide, GuestAddr buf, u64 index) { g.wc(buf + index * (wide ? 2 : 1), wide, 0); }

// The families. `first` is the index of the first variadic argument when
// `va` is false; with `va`, the va_list is the argument at `first`.
Args args_at(Marshaler& m, bool va, usize first) {
    if (!va) return Args::slots(first);
    return Args::va(arg_z(m, first));
}

/// sprintf / swprintf / _swprintf / vsprintf / _vswprintf: unbounded.
void unbounded(Marshaler& m, bool wide, bool va) {
    Mem g(m);
    const GuestAddr buf = arg_z(m, 0), fmt = arg_z(m, 1);
    if (buf == 0 || fmt == 0) return ret_int(m, 0xFFFFFFFFu);
    const Formatted f = format(g, wide, buf, ~u64{0}, fmt, args_at(m, va, 2), false);
    nul(g, wide, buf, f.stored);
    ret_int(m, static_cast<u32>(f.result));
}

/// _snprintf / _snwprintf / _vsnprintf / _vsnwprintf (buf, count, fmt).
void counted(Marshaler& m, bool wide, bool va) {
    Mem g(m);
    const GuestAddr buf = arg_z(m, 0), fmt = arg_z(m, 2);
    const u64 count = arg_z(m, 1);
    if (fmt == 0) return ret_int(m, 0xFFFFFFFFu);
    if (buf == 0) {
        if (count != 0) return ret_int(m, 0xFFFFFFFFu);
        const Formatted f = format(g, wide, 0, 0, fmt, args_at(m, va, 3), false);
        return ret_int(m, static_cast<u32>(f.result));
    }
    const Formatted f = format(g, wide, buf, count, fmt, args_at(m, va, 3), false);
    if (f.stored < count) nul(g, wide, buf, f.stored);
    ret_int(m, static_cast<u32>(f.result));
}

/// The secure forms run the bounded formatter into `cap` units (the
/// terminator stored after the output when there is room), then always store
/// a terminator at buf[cap]; a format the validating processor rejects, or
/// output that did not fit (except under _TRUNCATE), also empties the buffer
/// (buf[0] = 0). Measured: sprintf_s(buf, 79, ...) writes buf[78] = 0 even
/// for a short result; _snprintf_s(buf, 8, 7, "hello") writes buf[5] and
/// buf[7].
int secure_format(Mem& g, bool wide, GuestAddr buf, u64 cap, GuestAddr fmt, Args args, bool truncate) {
    const Formatted f = format(g, wide, buf, cap, fmt, args, true);
    if (!f.invalid && f.stored < cap) nul(g, wide, buf, f.stored);
    nul(g, wide, buf, cap);
    if (f.invalid || (f.result < 0 && !truncate)) {
        nul(g, wide, buf, 0);
        return -1;
    }
    return f.result;
}

/// sprintf_s / swprintf_s / vsprintf_s / vswprintf_s (buf, size, fmt).
void sized_s(Marshaler& m, bool wide, bool va) {
    Mem g(m);
    const GuestAddr buf = arg_z(m, 0), fmt = arg_z(m, 2);
    const u64 size = arg_z(m, 1);
    if (buf == 0 || size == 0 || fmt == 0) return ret_int(m, 0xFFFFFFFFu);
    ret_int(m, static_cast<u32>(secure_format(g, wide, buf, size - 1, fmt, args_at(m, va, 3), false)));
}

/// _snprintf_s / _snwprintf_s / _vsnprintf_s / _vsnwprintf_s
/// (buf, size, count, fmt).
void counted_s(Marshaler& m, bool wide, bool va) {
    Mem g(m);
    const GuestAddr buf = arg_z(m, 0), fmt = arg_z(m, 3);
    const u64 size = arg_z(m, 1), count = arg_z(m, 2);
    if (buf == 0 || size == 0 || fmt == 0) return ret_int(m, 0xFFFFFFFFu);
    const bool truncate = count == (m.cpu_is_64bit() ? kTruncate : 0xFFFFFFFFull);
    const Args args = args_at(m, va, 4);
    int r;
    if (truncate) r = secure_format(g, wide, buf, size - 1, fmt, args, true);
    else if (count < size) r = secure_format(g, wide, buf, count, fmt, args, true);
    else r = secure_format(g, wide, buf, size - 1, fmt, args, false);
    ret_int(m, static_cast<u32>(r));
}

/// _vscprintf / _vscwprintf (fmt, va_list).
void count_only(Marshaler& m, bool wide) {
    Mem g(m);
    const GuestAddr fmt = arg_z(m, 0);
    if (fmt == 0) return ret_int(m, 0xFFFFFFFFu);
    const Formatted f = format(g, wide, 0, 0, fmt, Args::va(arg_z(m, 1)), false);
    ret_int(m, static_cast<u32>(f.result));
}

void add(DllExports& e, const char* name, std::function<void(Marshaler&)> h) {
    e.entries.push_back(ExportEntry{name, 0,
        [h = std::move(h)](Marshaler& m) { guarded(m, [&] { h(m); }); }, 0});
}

}  // namespace

// ---- formatted input ------------------------------------------------------
//
// The legacy CRT input processor without floating point (%e/%f/%g/%a are
// unknown conversions: the scan stops there). Measured rules:
//  * numbers wrap (no overflow check); hh stores like h; %i reads 0 / 0x
//    prefixes; "0x" with no digit after it fails;
//  * %[ accepts a leading ']' and '-', reversed ranges, and runs to the end
//    of the format when there is no closing ']';
//  * an explicit width of 0 fails the conversion; %*n is allowed;
//  * the result is EOF when the input ran out before any conversion
//    (assigned or suppressed) succeeded, else the number assigned;
//  * the _s forms take a size (unsigned int) after each c, s, [ buffer; a
//    string that does not fit leaves buffer[0] = 0 (written even for a size
//    of 0) and ends the scan.
namespace {

constexpr i32 kEof = -1;

class Input {
public:
    Input(Mem& g, GuestAddr s, bool wide, u64 limit) : g_(g), s_(s), wide_(wide), limit_(limit) {}
    /// The next unit, or EOF (which consumes nothing).
    i32 get() {
        last_eof_ = true;
        if (pos_ >= limit_) return kEof;
        const u32 c = g_.rc(s_ + pos_ * (wide_ ? 2 : 1), wide_);
        if (c == 0) { limit_ = pos_; return kEof; }
        ++pos_;
        last_eof_ = false;
        return static_cast<i32>(c);
    }
    /// Gives back the unit the last get() returned (nothing after EOF).
    void unget() {
        if (!last_eof_) --pos_;
        last_eof_ = true;
    }
    u64 consumed() const { return pos_; }

private:
    Mem& g_;
    GuestAddr s_;
    bool wide_;
    u64 limit_;
    u64 pos_ = 0;
    bool last_eof_ = true;
};

bool scan_space(i32 c) { return c == ' ' || (c >= 9 && c <= 13); }

bool unimplemented_cross_width_once() {
    static bool logged = false;
    if (!logged) {
        logged = true;
        std::fprintf(stderr, "[vitreo] UNIMPLEMENTED ntdll!sscanf_s/swscanf_s: cross-width %%S/%%C "
                             "stores (Windows stores uninitialized units; Vitreo stores the "
                             "converted text)\n");
    }
    return true;
}

int scan(Mem& g, GuestAddr input, bool wide, u64 limit, GuestAddr fmt, Args args, bool secure) {
    Input in(g, input, wide, limit);
    const u64 fu = wide ? 2 : 1;
    u64 fp = 0;
    auto fpeek = [&](u64 off = 0) { return g.rc(fmt + (fp + off) * fu, wide); };
    int count = 0;
    bool matched = false;
    i32 ch = 0;
    auto finish = [&](bool at_eof) { return (at_eof && count == 0 && !matched) ? kEof : count; };
    for (;;) {
        const u32 f = fpeek();
        if (f == 0) return count;
        if (scan_space(static_cast<i32>(f))) {
            while (scan_space(static_cast<i32>(fpeek()))) ++fp;
            do { ch = in.get(); } while (scan_space(ch));
            in.unget();
            continue;
        }
        if (f != '%' || fpeek(1) == '%') {
            if (f == '%') ++fp;
            ++fp;
            ch = in.get();
            if (ch == kEof) return finish(true);
            if (static_cast<u32>(ch) != f) { in.unget(); return count; }
            continue;
        }
        // A conversion.
        ++fp;
        bool suppress = false;
        if (fpeek() == '*') { suppress = true; ++fp; }
        bool width_set = false;
        u64 width = 0;
        while (fpeek() >= '0' && fpeek() <= '9') {
            width = width * 10 + (fpeek() - '0');
            width_set = true;
            ++fp;
        }
        enum class Sz { None, h, l, ll, I32, I64, I, w } sz = Sz::None;
        for (bool more = true; more;) {
            switch (fpeek()) {
            // Measured: hh stores an int (the second h undoes the first).
            case 'h': ++fp; if (fpeek() == 'h') { ++fp; sz = Sz::None; } else sz = Sz::h; break;
            case 'l': ++fp; if (fpeek() == 'l') { ++fp; sz = Sz::ll; } else sz = Sz::l; break;
            case 'w': ++fp; sz = Sz::w; break;
            case 'L': ++fp; break;
            case 'I':
                if (fpeek(1) == '3' && fpeek(2) == '2') { fp += 3; sz = Sz::I32; }
                else if (fpeek(1) == '6' && fpeek(2) == '4') { fp += 3; sz = Sz::I64; }
                else { ++fp; sz = Sz::I; }
                break;
            default: more = false; break;
            }
        }
        const u32 conv = fpeek();
        if (conv == 0) return count;
        ++fp;
        if (width_set && width == 0) return count;
        if (!width_set) width = ~u64{0};
        const bool is64 = g.m().cpu_is_64bit();

        if (conv == 'n') {
            if (!suppress) {
                const GuestAddr p = args.ptr(g);
                const u32 n = static_cast<u32>(in.consumed());
                if (sz == Sz::h) g.w16(p, static_cast<u16>(n)); else g.w32(p, n);
            }
            continue;
        }
        if (conv == 'c' || conv == 'C' || conv == 's' || conv == 'S' || conv == '[') {
            // Width of the stored characters.
            bool wide_store;
            if (sz == Sz::l || sz == Sz::w) wide_store = true;
            else if (sz == Sz::h) wide_store = false;
            else wide_store = (conv == 'C' || conv == 'S') ? !wide : wide;
            if (wide_store != wide && secure) (void)unimplemented_cross_width_once();
            // The scanset.
            std::vector<std::pair<u32, u32>> ranges;
            bool negate = false;
            if (conv == '[') {
                if (fpeek() == '^') { negate = true; ++fp; }
                bool first = true;
                for (;;) {
                    const u32 c = fpeek();
                    if (c == 0) break;
                    if (c == ']' && !first) { ++fp; break; }
                    first = false;
                    ++fp;
                    if (fpeek() == '-' && fpeek(1) != ']' && fpeek(1) != 0) {
                        const u32 hi = fpeek(1);
                        fp += 2;
                        ranges.push_back({std::min(c, hi), std::max(c, hi)});
                    } else {
                        ranges.push_back({c, c});
                    }
                }
            }
            auto in_set = [&](i32 c) {
                bool hit = false;
                for (const auto& r : ranges) if (static_cast<u32>(c) >= r.first && static_cast<u32>(c) <= r.second) hit = true;
                return negate ? !hit : hit;
            };
            if (conv == 'c' || conv == 'C') {
                if (!width_set) width = 1;
            } else if (conv == 's' || conv == 'S') {
                do { ch = in.get(); } while (scan_space(ch));
                in.unget();
            }
            GuestAddr dst = 0;
            u64 avail = ~u64{0};
            if (!suppress) {
                dst = args.ptr(g);
                if (secure) avail = args.i32(g);
            }
            const bool is_char = conv == 'c' || conv == 'C';
            u64 stored = 0;
            u64 taken = 0;
            bool any = false;
            for (;;) {
                if (taken >= width) break;
                ch = in.get();
                if (ch == kEof) break;
                if (!is_char) {
                    if (conv == '[' ? !in_set(ch) : scan_space(ch)) { in.unget(); break; }
                }
                ++taken;
                any = true;
                if (suppress) continue;
                // Characters to store for this input unit.
                std::vector<u16> units;
                if (wide_store == wide) units.push_back(static_cast<u16>(ch));
                else if (wide_store) {
                    bool ok = false;
                    units.push_back(acp_to_wide(static_cast<u8>(ch), ok));
                } else {
                    for (const u8 b : wide_to_acp(static_cast<u16>(ch))) units.push_back(b);
                }
                for (const u16 u : units) {
                    const u64 need = is_char ? 0 : 1;  // room left for the terminator
                    if (secure && avail <= need) {
                        g.wc(dst, wide_store, 0);
                        return count;
                    }
                    g.wc(dst + stored * (wide_store ? 2 : 1), wide_store, u);
                    ++stored;
                    if (secure) --avail;
                }
            }
            if (!any) return finish(ch == kEof);
            if (!suppress) {
                if (!is_char) g.wc(dst + stored * (wide_store ? 2 : 1), wide_store, 0);
                ++count;
            }
            matched = true;
            continue;
        }
        if (conv == 'd' || conv == 'i' || conv == 'u' || conv == 'o' || conv == 'x' ||
            conv == 'X' || conv == 'p') {
            u32 base = conv == 'o' ? 8 : (conv == 'x' || conv == 'X' || conv == 'p') ? 16 : 10;
            bool detect = conv == 'i';
            do { ch = in.get(); } while (scan_space(ch));
            bool neg = false;
            u64 left = width;
            auto next = [&]() { ch = in.get(); };
            if (ch == '-' || ch == '+') {
                neg = ch == '-';
                if (--left == 0) { return finish(false); }
                next();
            }
            bool started = false;
            if (ch == '0' && (base == 16 || detect)) {
                next();
                if (ch == 'x' || ch == 'X') {
                    base = 16;
                    if (left != ~u64{0}) { if (left <= 2) left = 0; else left -= 2; }
                    next();
                } else {
                    started = true;
                    if (detect) base = 8;
                    if (left != ~u64{0}) --left;
                }
                detect = false;
            } else if (detect) {
                base = 10;
            }
            u64 v = 0;
            while (left != 0 && ch != kEof) {
                u32 d;
                if (ch >= '0' && ch <= '9') d = static_cast<u32>(ch - '0');
                else if (ch >= 'a' && ch <= 'f') d = static_cast<u32>(ch - 'a' + 10);
                else if (ch >= 'A' && ch <= 'F') d = static_cast<u32>(ch - 'A' + 10);
                else break;
                if (d >= base) break;
                v = v * base + d;
                started = true;
                if (left != ~u64{0}) --left;
                next();
            }
            in.unget();  // the character that ended the number was read, not consumed
            if (!started) return finish(ch == kEof);
            if (neg) v = ~v + 1;
            if (!suppress) {
                const GuestAddr p = args.ptr(g);
                unsigned bytes = 4;
                if (conv == 'p') bytes = is64 ? 8 : 4;
                else if (sz == Sz::h) bytes = 2;
                else if (sz == Sz::ll || sz == Sz::I64) bytes = 8;
                else if (sz == Sz::I) bytes = is64 ? 8 : 4;
                if (bytes == 8) g.w64(p, v);
                else if (bytes == 2) g.w16(p, static_cast<u16>(v));
                else g.w32(p, static_cast<u32>(v));
                ++count;
            }
            matched = true;
            continue;
        }
        // Anything else (the floating-point conversions included) ends the scan.
        return count;
    }
}

/// sscanf(input, fmt, ...) etc.: input NULL faults (it is read); fmt NULL
/// returns EOF.
void scan_export(Marshaler& m, bool wide, bool secure, bool counted) {
    Mem g(m);
    const GuestAddr input = arg_z(m, 0);
    const u64 limit = counted ? arg_z(m, 1) : ~u64{0};
    const GuestAddr fmt = arg_z(m, counted ? 2 : 1);
    (void)g.rc(input, wide);
    if (fmt == 0) return ret_int(m, 0xFFFFFFFFu);
    ret_int(m, static_cast<u32>(scan(g, input, wide, limit, fmt, Args::slots(counted ? 3 : 2), secure)));
}

}  // namespace

void add_format_exports(DllExports& exports, bool is64) {
    add(exports, "sprintf", [](Marshaler& m) { unbounded(m, false, false); });
    add(exports, "swprintf", [](Marshaler& m) { unbounded(m, true, false); });
    add(exports, "_swprintf", [](Marshaler& m) { unbounded(m, true, false); });
    add(exports, "vsprintf", [](Marshaler& m) { unbounded(m, false, true); });
    add(exports, "_vswprintf", [](Marshaler& m) { unbounded(m, true, true); });
    add(exports, "_snprintf", [](Marshaler& m) { counted(m, false, false); });
    add(exports, "_snwprintf", [](Marshaler& m) { counted(m, true, false); });
    add(exports, "_vsnprintf", [](Marshaler& m) { counted(m, false, true); });
    add(exports, "_vsnwprintf", [](Marshaler& m) { counted(m, true, true); });
    add(exports, "sprintf_s", [](Marshaler& m) { sized_s(m, false, false); });
    add(exports, "swprintf_s", [](Marshaler& m) { sized_s(m, true, false); });
    add(exports, "vsprintf_s", [](Marshaler& m) { sized_s(m, false, true); });
    add(exports, "vswprintf_s", [](Marshaler& m) { sized_s(m, true, true); });
    add(exports, "_snprintf_s", [](Marshaler& m) { counted_s(m, false, false); });
    add(exports, "_snwprintf_s", [](Marshaler& m) { counted_s(m, true, false); });
    add(exports, "_vsnprintf_s", [](Marshaler& m) { counted_s(m, false, true); });
    add(exports, "_vsnwprintf_s", [](Marshaler& m) { counted_s(m, true, true); });
    add(exports, "_vscprintf", [](Marshaler& m) { count_only(m, false); });
    add(exports, "_vscwprintf", [](Marshaler& m) { count_only(m, true); });
    add(exports, "sscanf", [](Marshaler& m) { scan_export(m, false, false, false); });
    add(exports, "sscanf_s", [](Marshaler& m) { scan_export(m, false, true, false); });
    add(exports, "_snscanf_s", [](Marshaler& m) { scan_export(m, false, true, true); });
    add(exports, "swscanf_s", [](Marshaler& m) { scan_export(m, true, true, false); });
    add(exports, "_snwscanf_s", [](Marshaler& m) { scan_export(m, true, true, true); });
    (void)is64;
}

}  // namespace vitreo::winapi::ntdll_crt::detail
