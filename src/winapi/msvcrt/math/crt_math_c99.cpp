/// @file crt_math_c99.cpp
/// @brief The C99 <math.h> family of msvcrt.dll / ucrtbase.dll (see the
///        header for the list and the contract sources).
///
/// Measured behaviour this file reproduces (crt_m1b_probe{32,64}.expected):
///
///  - Rounding: every rounding-mode-dependent export (rint*, nearbyint*,
///    lrint*, llrint*, fma*, fdim on x64) uses MXCSR.RC on BOTH ABIs. On x86
///    the probe set the two units' RC independently: only MXCSR moved the
///    result. Host std::rint would use the host FPCR, which a handler runs at
///    the host default, so the guest mode is applied here explicitly.
///  - Flags land in MXCSR on both ABIs. x86 adds x87 flags in two places only:
///    the error path records the error's exception (domain IE, pole ZE,
///    overflow OE|PE, underflow UE|PE), and returning a value through FLD
///    raises DE for a binary32/64 denormal and IE for a signaling NaN, which
///    it also quiets.
///  - x86 fdim subtracts on the x87 (53-bit precision control, x87 RC,
///    extended exponent range: fdim(DBL_MAX, -DBL_MAX) returns 2*DBL_MAX in
///    ST(0) without overflowing). x86 _hypotf converts to float on the x87 in
///    round-to-nearest and reports overflow only as x87 OE|PE (no errno, no
///    _matherr); x64 reports ERANGE and _matherr(_OVERFLOW, "_hypotf").
///  - The integer conversions return 0 with IE and errno EDOM when the
///    rounded value does not fit. The float forms and the long long forms
///    accept 2^31 / 2^63 themselves and return the integer indefinite with IE
///    but no errno (the range test is inclusive there, measured).
///  - scalbn/scalbln ignore the rounding mode (always nearest-even), raise no
///    flag for exact or inexact non-zero results, and report only overflow to
///    infinity and underflow to zero (OE|PE / UE|PE, ERANGE).
///  - remquo's quotient is sign(x/y) * (|round(x/y)| mod 2^31); a domain
///    error stores 0 and returns the POSITIVE quiet NaN; a NaN operand is
///    returned unchanged (x first, a signaling NaN is not quieted).
///  - fma propagates NaNs in the order y, x, z (quieting; IE for any
///    signaling NaN), and an invalid product returns the x86 indefinite.
///
/// The transcendentals (erf, erfc, tgamma, acosh, asinh, atanh, cbrt, exp2,
/// expm1, log1p, log2) take their special cases, error reporting and
/// thresholds from the probe, and their finite values from the host libm.
/// UCRT's algorithms are unpublished and not correctly rounded: the probe
/// shows them 1-2 ULP from the correctly rounded value on several inputs, so
/// those last bits are an open fidelity gap (Function::exact is false). The
/// x86 CRT also switches these functions to x87 code when the x87 control
/// word is not the default, whose extended intermediate results are not
/// modelled.
#include "winapi/msvcrt/math/crt_math_c99.hpp"

#include <bit>
#include <cfenv>
#include <cmath>
#include <limits>

namespace vitreo::winapi::c99 {
namespace {

constexpr u32 IE = 0x01, DE = 0x02, ZE = 0x04, OE = 0x08, UE = 0x10, PE = 0x20;
constexpr u32 kEdom = 33, kErange = 34;

constexpr u64 kSignD = 0x8000000000000000ull, kExpD = 0x7FF0000000000000ull,
              kQuietD = 0x0008000000000000ull, kFracD = 0x000FFFFFFFFFFFFFull;
constexpr u32 kSignF = 0x80000000u, kExpF = 0x7F800000u, kQuietF = 0x00400000u,
              kFracF = 0x007FFFFFu;
constexpr u64 kDefaultNanD = 0x7FF8000000000000ull;   // UCRT domain result
constexpr u32 kDefaultNanF = 0x7FC00000u;
constexpr u64 kIndefiniteD = 0xFFF8000000000000ull;   // x86 invalid result
constexpr u32 kIndefiniteF = 0xFFC00000u;

double D(u64 b) { return std::bit_cast<double>(b); }
u64 B(double d) { return std::bit_cast<u64>(d); }
float F(u64 b) { return std::bit_cast<float>(static_cast<u32>(b)); }
u64 BF(float f) { return std::bit_cast<u32>(f); }

bool nan_d(u64 b) { return (b & ~kSignD) > kExpD; }
bool snan_d(u64 b) { return nan_d(b) && !(b & kQuietD); }
bool sub_d(u64 b) { return (b & kExpD) == 0 && (b & kFracD) != 0; }
bool nan_f(u64 b) { return (static_cast<u32>(b) & ~kSignF) > kExpF; }
bool snan_f(u64 b) { return nan_f(b) && !(b & kQuietF); }
bool sub_f(u64 b) { return (b & kExpF) == 0 && (b & kFracF) != 0; }

/// Runs host arithmetic under a guest rounding mode and collects the IEEE
/// flags it raised; the caller's host environment is restored afterwards.
class HostRounding {
public:
    explicit HostRounding(u32 rc) {
        static constexpr int kModes[4] = {FE_TONEAREST, FE_DOWNWARD, FE_UPWARD,
                                          FE_TOWARDZERO};
        std::fegetenv(&m_saved);
        std::fesetround(kModes[rc & 3u]);
        std::feclearexcept(FE_ALL_EXCEPT);
    }
    ~HostRounding() { std::fesetenv(&m_saved); }
    HostRounding(const HostRounding&) = delete;
    HostRounding& operator=(const HostRounding&) = delete;
    /// PE / OE / IE as the host saw them. Underflow is not taken from the
    /// host: arm64 detects tininess before rounding, x86 after.
    [[nodiscard]] u32 flags() const {
        const int f = std::fetestexcept(FE_ALL_EXCEPT);
        return ((f & FE_INEXACT) ? PE : 0u) | ((f & FE_OVERFLOW) ? OE : 0u) |
               ((f & FE_INVALID) ? IE : 0u);
    }
    [[nodiscard]] bool host_underflow() const {
        return std::fetestexcept(FE_UNDERFLOW) != 0;
    }

private:
    std::fenv_t m_saved;
};

// Host arithmetic under the installed rounding mode: noinline helpers on
// volatile copies keep the compiler from folding or hoisting it across the
// fesetround call.
#define VITREO_HOST_FP [[gnu::noinline]]
VITREO_HOST_FP double hsub(double a, double b) { volatile double x = a, y = b; volatile double r = x - y; return r; }
VITREO_HOST_FP double hmul(double a, double b) { volatile double x = a, y = b; volatile double r = x * y; return r; }
VITREO_HOST_FP double hadd(double a, double b) { volatile double x = a, y = b; volatile double r = x + y; return r; }
VITREO_HOST_FP double hsqrt(double a) { volatile double x = a; volatile double r = std::sqrt(x); return r; }
VITREO_HOST_FP float hcvt(double a) { volatile double x = a; volatile float r = static_cast<float>(x); return r; }
VITREO_HOST_FP double hfma(double a, double b, double c) { volatile double x = a, y = b, z = c; volatile double r = std::fma(x, y, z); return r; }
VITREO_HOST_FP float hfmaf(float a, float b, float c) { volatile float x = a, y = b, z = c; volatile float r = std::fma(x, y, z); return r; }
#undef VITREO_HOST_FP

void domain(Outcome& o) { o.sse |= IE; o.err = kEdom; o.cls = ErrClass::Domain; }
void pole(Outcome& o) { o.sse |= ZE; o.err = kErange; o.cls = ErrClass::Pole; }
void overflow(Outcome& o) { o.sse |= OE | PE; o.err = kErange; o.cls = ErrClass::Overflow; }
void underflow(Outcome& o) { o.sse |= UE | PE; o.err = kErange; o.cls = ErrClass::Underflow; }

/// IEEE roundToIntegral in rounding mode @p rc (0 near-even, 1 down, 2 up,
/// 3 toward zero). @p x is finite; a zero result keeps x's sign.
double round_int(double x, u32 rc) {
    if (!(std::fabs(x) < 4503599627370496.0)) return x;  // already integral
    double r;
    switch (rc & 3u) {
    case 1: r = std::floor(x); break;
    case 2: r = std::ceil(x); break;
    case 3: r = std::trunc(x); break;
    default: {
        r = std::floor(x);
        const double frac = x - r;  // exact below 2^52
        if (frac > 0.5 || (frac == 0.5 && std::fmod(r, 2.0) != 0.0)) r += 1.0;
        break;
    }
    }
    return std::copysign(r, x);
}

// ---- rint / nearbyint ------------------------------------------------------
// A quiet NaN passes; a signaling NaN is quieted with IE (ROUNDSD). rint
// raises PE when the value changes, nearbyint never does.
Outcome rint_d(u64 b, const Env& env, bool inexact) {
    Outcome o;
    if (nan_d(b)) {
        if (snan_d(b)) { o.sse |= IE; b |= kQuietD; }
        o.bits = b;
        return o;
    }
    const double x = D(b), r = round_int(x, env.sse_rc);
    if (inexact && r != x) o.sse |= PE;
    o.bits = B(r);
    return o;
}
Outcome rint_f(u64 b, const Env& env, bool inexact) {
    Outcome o;
    if (nan_f(b)) {
        if (snan_f(b)) { o.sse |= IE; b |= kQuietF; }
        o.bits = static_cast<u32>(b);
        return o;
    }
    const double x = F(b), r = round_int(x, env.sse_rc);
    if (inexact && r != x) o.sse |= PE;
    o.bits = BF(static_cast<float>(r));
    return o;
}

// ---- lrint / llrint / lround / llround -------------------------------------
struct IntRange {
    double lo;             ///< smallest accepted value
    double hi;             ///< largest accepted value
    bool hi_indefinite;    ///< hi itself converts to the integer indefinite
    bool wide;             ///< long long result
};
constexpr IntRange kLong{-2147483648.0, 2147483647.0, false, false};
constexpr IntRange kLongFloat{-2147483648.0, 2147483648.0, true, false};
constexpr IntRange kLongLong{-9223372036854775808.0, 9223372036854775808.0, true, true};

Outcome to_int(bool is_nan, double x, bool use_rint, const Env& env, const IntRange& range) {
    Outcome o;
    if (is_nan) {
        domain(o);
        return o;
    }
    const double r = use_rint ? round_int(x, env.sse_rc) : std::round(x);
    const u32 pe = (use_rint && r != x) ? PE : 0u;
    if (r < range.lo || r > range.hi) {
        domain(o);
        o.sse |= pe;
        return o;
    }
    if (range.hi_indefinite && r == range.hi) {
        o.bits = range.wide ? 0x8000000000000000ull : 0x80000000ull;
        o.sse |= IE | pe;
        return o;
    }
    const i64 v = static_cast<i64>(r);
    o.bits = range.wide ? static_cast<u64>(v) : static_cast<u32>(static_cast<i32>(v));
    o.sse |= pe;
    return o;
}

// ---- remainder / remquo ----------------------------------------------------
struct Decomposed { u64 m; int e; };  // value = m * 2^e
Decomposed decompose(double v) {
    const u64 b = B(v) & ~kSignD;
    const int exp = static_cast<int>(b >> 52);
    if (exp == 0) return {b & kFracD, -1074};
    return {(b & kFracD) | (1ull << 52), exp - 1075};
}

/// IEEE remainder of finite x by finite non-zero y, with the quotient's low
/// 31 bits (the C quotient is round-half-even of x/y).
void exact_remquo(double x, double y, double& rem, i32& quo) {
    const Decomposed dx = decompose(x), dy = decompose(y);
    u64 q = 0;
    i64 r = 0;
    int scale = 0;
    if (dx.e >= dy.e) {
        q = dx.m / dy.m;
        u64 rr = dx.m % dy.m;
        for (int i = 0; i < dx.e - dy.e; ++i) {
            rr <<= 1;
            q <<= 1;
            if (rr >= dy.m) { rr -= dy.m; q |= 1; }
        }
        if (2 * rr > dy.m || (2 * rr == dy.m && (q & 1))) {
            r = static_cast<i64>(rr) - static_cast<i64>(dy.m);
            ++q;
        } else {
            r = static_cast<i64>(rr);
        }
        scale = dy.e;
    } else {
        const int shift = dy.e - dx.e;
        scale = dx.e;
        r = static_cast<i64>(dx.m);
        if (shift <= 60) {
            const unsigned __int128 div = static_cast<unsigned __int128>(dy.m) << shift;
            const unsigned __int128 xm = dx.m;  // < div: q = 0
            if (2 * xm > div) {  // round up to q = 1 (2*xm == div needs even q: stays 0)
                r = static_cast<i64>(xm) - static_cast<i64>(div);
                q = 1;
            }
        }
    }
    const bool xneg = std::signbit(x), qneg = std::signbit(x) != std::signbit(y);
    double mag = std::ldexp(static_cast<double>(r < 0 ? -r : r), scale);
    rem = (r < 0) != xneg ? -mag : mag;
    if (r == 0) rem = xneg ? -0.0 : 0.0;
    const i32 low = static_cast<i32>(q & 0x7FFFFFFFu);
    quo = qneg ? -low : low;
}

enum class RemKind { RemainderF, RemainderL, Remquo, RemquoF };

Outcome remquo_impl(const u64* in, const Env& env, RemKind kind) {
    const bool is_f = kind == RemKind::RemainderF || kind == RemKind::RemquoF;
    const bool quo = kind == RemKind::Remquo || kind == RemKind::RemquoF;
    Outcome o;
    if (quo) { o.aux_written = true; o.aux = 0; }
    const u64 xb = in[0], yb = in[1];
    const bool xn = is_f ? nan_f(xb) : nan_d(xb), yn = is_f ? nan_f(yb) : nan_d(yb);
    if (kind == RemKind::RemainderF && env.x64 && (xn || yn)) {
        // x64 remainderf (measured): a NaN x is quieted (IE for a signaling
        // operand); an infinite x is a domain error even when y is a NaN.
        if (!xn && std::isinf(F(xb))) {
            domain(o);
            o.bits = kIndefiniteF;
            o.matherr = 1;
            o.matherr_name = "remainderf";
            return o;
        }
        if (snan_f(xb) || snan_f(yb)) o.sse |= IE;
        o.bits = static_cast<u32>((xn ? xb : yb) | kQuietF);
        return o;
    }
    if (xn || yn) {
        o.bits = xn ? xb : yb;
        return o;
    }
    const double x = is_f ? static_cast<double>(F(xb)) : D(xb);
    const double y = is_f ? static_cast<double>(F(yb)) : D(yb);
    if (y == 0.0 || std::isinf(x)) {
        domain(o);
        o.bits = is_f ? kDefaultNanF : kDefaultNanD;
        if (kind == RemKind::RemainderF && env.x64) {
            // x64 remainderf: the x87 indefinite and _matherr(_DOMAIN).
            o.bits = kIndefiniteF;
            o.matherr = 1;
            o.matherr_name = "remainderf";
        }
        return o;
    }
    if (is_f ? (sub_f(xb) || sub_f(yb)) : (sub_d(xb) || sub_d(yb))) o.sse |= DE;
    double r = x;
    i32 q = 0;
    if (!std::isinf(y)) exact_remquo(x, y, r, q);
    o.bits = is_f ? BF(static_cast<float>(r)) : B(r);
    if (quo) o.aux = q;
    return o;
}

// ---- fdim ------------------------------------------------------------------
Outcome fdim_impl(const u64* in, const Env& env) {
    Outcome o;
    const u64 xb = in[0], yb = in[1];
    if (nan_d(xb) || nan_d(yb)) {
        o.bits = nan_d(xb) ? xb : yb;
        return o;
    }
    if (sub_d(xb) || sub_d(yb)) o.sse |= DE;
    const double x = D(xb), y = D(yb);
    if (!(x > y)) {
        o.bits = 0;
        return o;
    }
    if (env.x64) {
        HostRounding hr(env.sse_rc);
        const double r = hsub(x, y);
        o.sse |= hr.flags() & (PE | OE);
        o.bits = B(r);
        return o;
    }
    // x86: FSUB at 53-bit precision with the x87 RC and the extended range.
    const u32 x87_rc = (env.fcw >> 10) & 3u;
    double s;
    int bump = 0;
    {
        HostRounding hr(x87_rc);
        s = hsub(x, y);
        if (!(hr.flags() & OE)) o.x87 |= static_cast<u16>(hr.flags() & PE);
        else bump = 1;
    }
    if (bump) {  // beyond binary64 but not extended: halve the exact operands
        HostRounding hr(x87_rc);
        s = hsub(x * 0.5, y * 0.5);
        o.x87 |= static_cast<u16>(hr.flags() & PE);
    }
    const u64 sb = B(s);
    const int exp = static_cast<int>((sb >> 52) & 0x7FF);
    o.ext = true;
    if (std::isinf(s)) {
        o.ext_mantissa = 0x8000000000000000ull;
        o.ext_sign_exp = static_cast<u16>(0x7FFFu | (std::signbit(s) ? 0x8000u : 0u));
    } else if (s == 0.0) {
        o.ext_mantissa = 0;
        o.ext_sign_exp = 0;
    } else if (exp == 0) {  // binary64 denormal: normalise into extended
        const u64 frac = sb & kFracD;
        const int lead = 63 - std::countl_zero(frac);
        o.ext_mantissa = frac << (63 - lead);
        o.ext_sign_exp = static_cast<u16>(16383 - 1074 + lead + bump);
    } else {
        o.ext_mantissa = ((sb & kFracD) | (1ull << 52)) << 11;
        o.ext_sign_exp = static_cast<u16>(exp - 1023 + 16383 + bump);
    }
    return o;
}

// ---- scalbn / scalbln ------------------------------------------------------
Outcome scalbn_impl(const u64* in, bool is_f) {
    Outcome o;
    const u64 xb = in[0];
    const int n = static_cast<i32>(static_cast<u32>(in[1]));
    if (is_f ? nan_f(xb) : nan_d(xb)) { o.bits = xb; return o; }
    HostRounding hr(0);  // measured: independent of MXCSR.RC
    if (is_f) {
        const float x = F(xb);
        if (x == 0.0f || std::isinf(x)) { o.bits = xb; return o; }
        const float r = std::scalbn(x, n);
        if (std::isinf(r)) overflow(o);
        else if (r == 0.0f) underflow(o);
        o.bits = BF(r);
        return o;
    }
    const double x = D(xb);
    if (x == 0.0 || std::isinf(x)) { o.bits = xb; return o; }
    const double r = std::scalbn(x, n);
    if (std::isinf(r)) overflow(o);
    else if (r == 0.0) underflow(o);
    o.bits = B(r);
    return o;
}

// ---- fma -------------------------------------------------------------------
Outcome fma_d(const u64* in, const Env& env) {
    Outcome o;
    const u64 a = in[0], b = in[1], c = in[2];
    if (nan_d(a) || nan_d(b) || nan_d(c)) {
        if (snan_d(a) || snan_d(b) || snan_d(c)) o.sse |= IE;
        // NaN priority (measured): x64 y, x, z; x86 x, y, z.
        const u64 first = env.x64 ? (nan_d(b) ? b : nan_d(a) ? a : c)
                                  : (nan_d(a) ? a : nan_d(b) ? b : c);
        o.bits = first | kQuietD;
        return o;
    }
    if (sub_d(a) || sub_d(b) || sub_d(c)) o.sse |= DE;
    HostRounding hr(env.sse_rc);
    const double r = hfma(D(a), D(b), D(c));
    const u32 f = hr.flags();
    if (std::isnan(r)) {
        o.sse |= IE;
        o.bits = kIndefiniteD;
        return o;
    }
    o.sse |= f & (PE | OE);
    if (f & OE) o.sse |= PE;
    if ((f & PE) && std::fabs(r) <= std::numeric_limits<double>::min()) {
        bool tiny = std::fabs(r) < std::numeric_limits<double>::min();
        if (!tiny) {  // exactly DBL_MIN: tininess is judged after rounding
            const double k = 0x1p128;
            double x = D(a), y = D(b);
            if (std::fabs(x) <= std::fabs(y)) x *= k; else y *= k;
            tiny = std::fabs(hfma(x, y, D(c) * k)) < std::numeric_limits<double>::min() * k;
        }
        if (tiny) o.sse |= UE;
    }
    o.bits = B(r);
    return o;
}
Outcome fma_f(const u64* in, const Env& env) {
    Outcome o;
    const u64 a = in[0], b = in[1], c = in[2];
    if (nan_f(a) || nan_f(b) || nan_f(c)) {
        if (snan_f(a) || snan_f(b) || snan_f(c)) o.sse |= IE;
        const u64 first = env.x64 ? (nan_f(b) ? b : nan_f(a) ? a : c)
                                  : (nan_f(a) ? a : nan_f(b) ? b : c);
        o.bits = static_cast<u32>(first | kQuietF);
        return o;
    }
    if (sub_f(a) || sub_f(b) || sub_f(c)) o.sse |= DE;
    HostRounding hr(env.sse_rc);
    const float r = hfmaf(F(a), F(b), F(c));
    const u32 f = hr.flags();
    if (std::isnan(r)) {
        o.sse |= IE;
        o.bits = kIndefiniteF;
        return o;
    }
    o.sse |= f & (PE | OE);
    if (f & OE) o.sse |= PE;
    if ((f & PE) && std::fabs(r) <= std::numeric_limits<float>::min()) {
        bool tiny = std::fabs(r) < std::numeric_limits<float>::min();
        if (!tiny) {
            const float k = 0x1p64f;
            float x = F(a), y = F(b);
            if (std::fabs(x) <= std::fabs(y)) x *= k; else y *= k;
            tiny = std::fabs(hfmaf(x, y, F(c) * k)) < std::numeric_limits<float>::min() * k;
        }
        if (tiny) o.sse |= UE;
    }
    o.bits = BF(r);
    return o;
}

// ---- _hypotf ---------------------------------------------------------------
// Computed as sqrt(x*x + y*y) in binary64 with MXCSR.RC, then converted.
Outcome hypotf_impl(const u64* in, const Env& env) {
    Outcome o;
    const u64 xb = in[0], yb = in[1];
    const float x = F(xb), y = F(yb);
    const bool any_snan = snan_f(xb) || snan_f(yb);
    if (std::isinf(x) || std::isinf(y)) {
        if (any_snan) o.sse |= IE;
        o.bits = kExpF;
        return o;
    }
    if (nan_f(xb) || nan_f(yb)) {
        if (any_snan) o.sse |= IE;
        o.bits = static_cast<u32>((nan_f(xb) ? xb : yb) | kQuietF);
        return o;
    }
    if (sub_f(xb) || sub_f(yb)) o.sse |= DE;
    double d;
    {
        HostRounding hr(env.sse_rc);
        const double dx = x, dy = y;
        d = hsqrt(hadd(hmul(dx, dx), hmul(dy, dy)));
        o.sse |= hr.flags() & PE;
    }
    // binary64 -> binary32: x64 CVTSD2SS with MXCSR.RC; x86 FST m32 with
    // the x87 RC.
    const u32 rc = env.x64 ? env.sse_rc : ((env.fcw >> 10) & 3u);
    HostRounding hr(rc);
    const float f = hcvt(d);
    u32 cf = hr.flags() & (PE | OE);
    if (cf & OE) cf |= PE;
    if ((cf & PE) && std::fabs(f) <= std::numeric_limits<float>::min()) {
        bool tiny = std::fabs(f) < std::numeric_limits<float>::min();
        if (!tiny) tiny = std::fabs(hcvt(d * 0x1p100)) < std::numeric_limits<float>::min() * 0x1p100f;
        if (tiny) cf |= UE;
    }
    o.bits = BF(f);
    if (env.x64) {
        o.sse |= cf;
        if (cf & OE) {
            overflow(o);
            o.matherr = 3;
            o.matherr_name = "_hypotf";
        }
    } else {
        o.x87 |= static_cast<u16>(cf);
    }
    return o;
}

// ---- transcendentals -------------------------------------------------------
/// Host libm value with the flags the host raised (PE / OE; UE when the host
/// reported it), in round-to-nearest. DE for a denormal argument.
template <class Fn>
double libm(Outcome& o, u64 xb, Fn fn, bool exact = false) {
    if (sub_d(xb)) o.sse |= DE;
    HostRounding hr(0);
    volatile double x = D(xb);
    const double r = fn(x);
    o.sse |= hr.flags() & OE;
    // The host libm does not raise inexact reliably; UCRT does for every
    // inexact result. @p exact marks the arguments whose result is exact.
    if (!exact) {
        o.sse |= PE;
        if (r != 0.0 && std::fabs(r) < std::numeric_limits<double>::min()) o.sse |= UE;
    }
    return r;
}

Outcome erf_d(const u64* in, const Env&) {
    Outcome o;
    if (nan_d(in[0])) { o.bits = in[0]; return o; }
    o.bits = B(libm(o, in[0], [](double x) { return std::erf(x); }, D(in[0]) == 0.0 || std::isinf(D(in[0]))));
    if (std::fabs(D(o.bits)) == 1.0) o.sse &= ~PE;  // measured: saturation is exact
    return o;
}
Outcome erf_f(const u64* in, const Env&) {
    Outcome o;
    if (nan_f(in[0])) { o.bits = static_cast<u32>(in[0]); return o; }
    if (sub_f(in[0])) o.sse |= DE;
    HostRounding hr(0);
    volatile float x = F(in[0]);
    const float r = std::erf(x);
    o.sse |= hr.flags() & PE;
    if (hr.host_underflow()) o.sse |= UE | PE;
    o.bits = BF(r);
    return o;
}

/// erfc: Windows decides underflow from exp(-x*x). When that is zero the
/// result is +0 with ERANGE; when it is only denormal the x86 CRT reports
/// _matherr(_UNDERFLOW, "exp") (x64 does not) and errno stays.
Outcome erfc_d(const u64* in, const Env& env) {
    Outcome o;
    if (nan_d(in[0])) { o.bits = in[0]; return o; }
    const double x = D(in[0]);
    if (x > 0.0 && std::isfinite(x)) {
        const double e = std::exp(-(x * x));
        if (e == 0.0) {
            underflow(o);
            o.bits = 0;
            return o;
        }
        if (e < std::numeric_limits<double>::min() && !env.x64) {
            o.cls = ErrClass::Underflow;
            o.matherr = 4;
            o.matherr_name = "exp";
        }
    }
    o.bits = B(libm(o, in[0], [](double v) { return std::erfc(v); }, x == 0.0 || std::isinf(x)));
    if (D(o.bits) == 2.0) o.sse &= ~PE;  // measured: saturation is exact
    return o;
}
Outcome erfc_f(const u64* in, const Env&) {
    Outcome o;
    if (nan_f(in[0])) { o.bits = static_cast<u32>(in[0]); return o; }
    if (sub_f(in[0])) o.sse |= DE;
    float r;
    {
        HostRounding hr(0);
        volatile float x = F(in[0]);
        r = std::erfc(x);
        o.sse |= hr.flags() & PE;
        if (hr.host_underflow()) o.sse |= UE | PE;
    }
    const float x = F(in[0]);
    if (r == 0.0f && std::isfinite(x)) underflow(o);
    o.bits = BF(r);
    return o;
}

/// Gamma for a finite non-zero non-pole x, in binary64. Large negative
/// arguments use the reflection formula: the host's tgamma loses hundreds of
/// ULP there (tgamma(-170.5) measured 290 ULP from Windows).
double gamma_value(double x) {
    if (x > -150.0) return std::tgamma(x);
    const double g = std::tgamma(1.0 - x);
    if (std::isinf(g)) return 0.0;
#if defined(__APPLE__)
    const double s = __sinpi(x);
#else
    const double s = std::sin(3.14159265358979323846 * (x - 2.0 * std::round(x / 2.0)));
#endif
    return 3.14159265358979323846 / (s * g);
}

Outcome tgamma_impl(u64 b, bool is_f) {
    Outcome o;
    if (is_f ? nan_f(b) : nan_d(b)) { o.bits = is_f ? static_cast<u32>(b) : b; return o; }
    const double x = is_f ? static_cast<double>(F(b)) : D(b);
    const auto put = [&](double v) { o.bits = is_f ? BF(static_cast<float>(v)) : B(v); };
    if (std::isinf(x)) {
        if (x > 0) { put(x); return o; }
        domain(o);
        o.bits = is_f ? kDefaultNanF : kDefaultNanD;
        return o;
    }
    if (x == 0.0) {
        pole(o);
        put(std::copysign(std::numeric_limits<double>::infinity(), x));
        return o;
    }
    if (x < 0.0 && std::trunc(x) == x) {
        domain(o);
        o.bits = is_f ? kDefaultNanF : kDefaultNanD;
        return o;
    }
    if (is_f ? sub_f(b) : sub_d(b)) o.sse |= DE;
    double r;
    {
        HostRounding hr(0);
        r = gamma_value(x);
        o.sse |= hr.flags() & PE;
    }
    const double v = is_f ? static_cast<double>(static_cast<float>(r)) : r;
    if (std::isinf(v)) {
        overflow(o);
        put(v);
        return o;
    }
    if (v == 0.0) {  // measured: +0 whatever the sign of the true value
        underflow(o);
        o.bits = 0;
        return o;
    }
    o.sse |= PE;
    if (is_f ? std::fabs(v) < std::numeric_limits<float>::min()
             : std::fabs(v) < std::numeric_limits<double>::min()) {
        o.sse |= UE;
    }
    put(v);
    return o;
}

Outcome acosh_d(const u64* in, const Env&) {
    Outcome o;
    if (nan_d(in[0])) { o.bits = in[0]; return o; }
    const double x = D(in[0]);
    if (x < 1.0) {
        domain(o);
        if (sub_d(in[0])) o.sse |= DE;
        o.bits = kDefaultNanD;
        return o;
    }
    o.bits = B(libm(o, in[0], [](double v) { return std::acosh(v); }, x == 1.0 || std::isinf(x)));
    return o;
}
Outcome asinh_d(const u64* in, const Env&) {
    Outcome o;
    if (nan_d(in[0])) { o.bits = in[0]; return o; }
    o.bits = B(libm(o, in[0], [](double v) { return std::asinh(v); }, D(in[0]) == 0.0 || std::isinf(D(in[0]))));
    return o;
}
Outcome atanh_d(const u64* in, const Env&) {
    Outcome o;
    if (nan_d(in[0])) { o.bits = in[0]; return o; }
    const double x = D(in[0]);
    if (std::fabs(x) > 1.0) { domain(o); o.bits = kDefaultNanD; return o; }
    if (std::fabs(x) == 1.0) {
        pole(o);
        o.bits = B(std::copysign(std::numeric_limits<double>::infinity(), x));
        return o;
    }
    o.bits = B(libm(o, in[0], [](double v) { return std::atanh(v); }, x == 0.0));
    return o;
}
/// cbrt: measured PE on every finite non-zero argument, exact cubes included,
/// and no DE for a denormal one.
Outcome cbrt_d(const u64* in, const Env&) {
    Outcome o;
    const double x = D(in[0]);
    if (nan_d(in[0]) || x == 0.0 || std::isinf(x)) { o.bits = in[0]; return o; }
    o.bits = B(std::cbrt(x));
    o.sse |= PE;
    return o;
}
/// exp2: a signaling NaN is quieted with IE; at or below -1075 the x64 CRT
/// returns +0 with no flag and no errno (measured).
Outcome exp2_d(const u64* in, const Env&) {
    Outcome o;
    if (nan_d(in[0])) {
        if (snan_d(in[0])) o.sse |= IE;
        o.bits = in[0] | kQuietD;
        return o;
    }
    const double x = D(in[0]);
    if (std::isinf(x)) { o.bits = x > 0 ? in[0] : 0; return o; }
    if (x >= 1024.0) { overflow(o); o.bits = kExpD; return o; }
    if (x <= -1075.0) { o.bits = 0; return o; }
    o.bits = B(libm(o, in[0], [](double v) { return std::exp2(v); }, std::trunc(x) == x && x >= -1022.0));
    return o;
}
/// expm1: overflow reports _matherr(_OVERFLOW, "exp") and ERANGE; once
/// exp(x) underflows to zero it returns -1 with _matherr(_UNDERFLOW, "exp").
Outcome expm1_d(const u64* in, const Env& env) {
    Outcome o;
    if (nan_d(in[0])) { o.bits = in[0]; return o; }
    const double x = D(in[0]);
    if (std::isinf(x)) { o.bits = x > 0 ? in[0] : B(-1.0); return o; }
    // x64 reports the underflow once exp(x) is zero, x86 once it is denormal.
    if (x < 0.0 && (env.x64 ? std::exp(x) == 0.0
                            : std::exp(x) < std::numeric_limits<double>::min())) {
        o.sse |= UE | PE;
        o.cls = ErrClass::Underflow;
        o.matherr = 4;
        o.matherr_name = "exp";
        o.bits = B(-1.0);
        return o;
    }
    const double r = libm(o, in[0], [](double v) { return std::expm1(v); }, x == 0.0);
    if (std::isinf(r)) {
        overflow(o);
        o.matherr = 3;
        o.matherr_name = "exp";
        o.x87_error_flags = false;  // measured: x86 leaves the FSW alone here
    }
    o.bits = B(r);
    return o;
}
Outcome log1p_d(const u64* in, const Env&) {
    Outcome o;
    if (nan_d(in[0])) { o.bits = in[0]; return o; }
    const double x = D(in[0]);
    if (x < -1.0) { domain(o); o.bits = kDefaultNanD; return o; }
    if (x == -1.0) { pole(o); o.bits = B(-std::numeric_limits<double>::infinity()); return o; }
    o.bits = B(libm(o, in[0], [](double v) { return std::log1p(v); }, x == 0.0 || std::isinf(x)));
    return o;
}
Outcome log2_d(const u64* in, const Env&) {
    Outcome o;
    if (nan_d(in[0])) { o.bits = in[0]; return o; }
    const double x = D(in[0]);
    if (x == 0.0) { pole(o); o.bits = B(-std::numeric_limits<double>::infinity()); return o; }
    if (x < 0.0) { domain(o); o.bits = kDefaultNanD; return o; }
    int e2 = 0;
    const bool pow2 = std::isinf(x) || std::frexp(x, &e2) == 0.5;
    o.bits = B(libm(o, in[0], [](double v) { return std::log2(v); }, pow2));
    return o;
}

// ---- small exact ones ------------------------------------------------------
Outcome roundl_d(const u64* in, const Env&) {
    Outcome o;
    o.bits = nan_d(in[0]) ? in[0] : B(std::round(D(in[0])));
    return o;
}
Outcome truncl_d(const u64* in, const Env&) {
    Outcome o;
    if (nan_d(in[0])) {
        if (snan_d(in[0])) o.sse |= IE;
        o.bits = in[0] | kQuietD;
        return o;
    }
    o.bits = B(std::trunc(D(in[0])));
    return o;
}
Outcome logb_d(const u64* in, const Env&) {
    Outcome o;
    if (nan_d(in[0])) { o.bits = in[0]; return o; }
    const double x = D(in[0]);
    if (x == 0.0) { pole(o); o.bits = B(-std::numeric_limits<double>::infinity()); return o; }
    if (std::isinf(x)) { o.bits = kExpD; return o; }
    o.bits = B(static_cast<double>(std::ilogb(x)));
    return o;
}
u64 ilogb_bits(double x, bool nan) {
    if (nan || std::isinf(x)) return 0x7FFFFFFFu;
    if (x == 0.0) return 0x80000000u;
    return static_cast<u32>(std::ilogb(x));
}

const Function kFunctions[] = {
    {"rint", Arg::D, true, [](const u64* in, const Env& e) { return rint_d(in[0], e, true); }},
    {"rintl", Arg::D, true, [](const u64* in, const Env& e) { return rint_d(in[0], e, true); }},
    {"rintf", Arg::F, true, [](const u64* in, const Env& e) { return rint_f(in[0], e, true); }},
    {"nearbyint", Arg::D, true, [](const u64* in, const Env& e) { return rint_d(in[0], e, false); }},
    {"nearbyintl", Arg::D, true, [](const u64* in, const Env& e) { return rint_d(in[0], e, false); }},
    {"nearbyintf", Arg::F, true, [](const u64* in, const Env& e) { return rint_f(in[0], e, false); }},
    {"lrint", Arg::LD, true, [](const u64* in, const Env& e) { return to_int(nan_d(in[0]), D(in[0]), true, e, kLong); }},
    {"lrintl", Arg::LD, true, [](const u64* in, const Env& e) { return to_int(nan_d(in[0]), D(in[0]), true, e, kLong); }},
    {"lrintf", Arg::LF, true, [](const u64* in, const Env& e) { return to_int(nan_f(in[0]), F(in[0]), true, e, kLongFloat); }},
    {"llrint", Arg::LLD, true, [](const u64* in, const Env& e) { return to_int(nan_d(in[0]), D(in[0]), true, e, kLongLong); }},
    {"llrintl", Arg::LLD, true, [](const u64* in, const Env& e) { return to_int(nan_d(in[0]), D(in[0]), true, e, kLongLong); }},
    {"llrintf", Arg::LLF, true, [](const u64* in, const Env& e) { return to_int(nan_f(in[0]), F(in[0]), true, e, kLongLong); }},
    {"lround", Arg::LD, true, [](const u64* in, const Env& e) { return to_int(nan_d(in[0]), D(in[0]), false, e, kLong); }},
    {"lroundl", Arg::LD, true, [](const u64* in, const Env& e) { return to_int(nan_d(in[0]), D(in[0]), false, e, kLong); }},
    {"lroundf", Arg::LF, true, [](const u64* in, const Env& e) { return to_int(nan_f(in[0]), F(in[0]), false, e, kLongFloat); }},
    {"llround", Arg::LLD, true, [](const u64* in, const Env& e) { return to_int(nan_d(in[0]), D(in[0]), false, e, kLongLong); }},
    {"llroundl", Arg::LLD, true, [](const u64* in, const Env& e) { return to_int(nan_d(in[0]), D(in[0]), false, e, kLongLong); }},
    {"llroundf", Arg::LLF, true, [](const u64* in, const Env& e) { return to_int(nan_f(in[0]), F(in[0]), false, e, kLongLong); }},
    {"roundl", Arg::D, true, roundl_d},
    {"truncl", Arg::D, true, truncl_d},
    {"logb", Arg::D, true, logb_d},
    {"logbl", Arg::D, true, logb_d},
    {"ilogb", Arg::ID, true, [](const u64* in, const Env&) { Outcome o; o.bits = ilogb_bits(D(in[0]), nan_d(in[0])); return o; }},
    {"ilogbl", Arg::ID, true, [](const u64* in, const Env&) { Outcome o; o.bits = ilogb_bits(D(in[0]), nan_d(in[0])); return o; }},
    {"ilogbf", Arg::IF, true, [](const u64* in, const Env&) { Outcome o; o.bits = ilogb_bits(F(in[0]), nan_f(in[0])); return o; }},
    {"remainderf", Arg::FF, true, [](const u64* in, const Env& e) { return remquo_impl(in, e, RemKind::RemainderF); }},
    {"remainderl", Arg::DD, true, [](const u64* in, const Env& e) { return remquo_impl(in, e, RemKind::RemainderL); }},
    {"remquo", Arg::DDP, true, [](const u64* in, const Env& e) { return remquo_impl(in, e, RemKind::Remquo); }},
    {"remquol", Arg::DDP, true, [](const u64* in, const Env& e) { return remquo_impl(in, e, RemKind::Remquo); }},
    {"remquof", Arg::FFP, true, [](const u64* in, const Env& e) { return remquo_impl(in, e, RemKind::RemquoF); }},
    {"copysignl", Arg::DD, true, [](const u64* in, const Env&) { Outcome o; o.bits = (in[0] & ~kSignD) | (in[1] & kSignD); return o; }},
    {"fdim", Arg::DD, true, fdim_impl},
    {"fdiml", Arg::DD, true, fdim_impl},
    {"_hypotf", Arg::FF, true, hypotf_impl},
    {"scalbn", Arg::DI, true, [](const u64* in, const Env&) { return scalbn_impl(in, false); }},
    {"scalbnl", Arg::DI, true, [](const u64* in, const Env&) { return scalbn_impl(in, false); }},
    {"scalbln", Arg::DI, true, [](const u64* in, const Env&) { return scalbn_impl(in, false); }},
    {"scalblnl", Arg::DI, true, [](const u64* in, const Env&) { return scalbn_impl(in, false); }},
    {"scalbnf", Arg::FI, true, [](const u64* in, const Env&) { return scalbn_impl(in, true); }},
    {"scalblnf", Arg::FI, true, [](const u64* in, const Env&) { return scalbn_impl(in, true); }},
    {"fma", Arg::DDD, true, fma_d},
    {"fmal", Arg::DDD, true, fma_d},
    {"fmaf", Arg::FFF, true, fma_f},
    {"nanl", Arg::S, true, [](const u64*, const Env&) { Outcome o; o.bits = kDefaultNanD; return o; }},
    {"erf", Arg::D, false, erf_d},
    {"erfl", Arg::D, false, erf_d},
    {"erff", Arg::F, false, erf_f},
    {"erfc", Arg::D, false, erfc_d},
    {"erfcl", Arg::D, false, erfc_d},
    {"erfcf", Arg::F, false, erfc_f},
    {"tgamma", Arg::D, false, [](const u64* in, const Env&) { return tgamma_impl(in[0], false); }},
    {"tgammal", Arg::D, false, [](const u64* in, const Env&) { return tgamma_impl(in[0], false); }},
    {"tgammaf", Arg::F, false, [](const u64* in, const Env&) { return tgamma_impl(in[0], true); }},
    {"acoshl", Arg::D, false, acosh_d},
    {"asinhl", Arg::D, false, asinh_d},
    {"atanhl", Arg::D, false, atanh_d},
    {"cbrtl", Arg::D, false, cbrt_d},
    {"exp2l", Arg::D, false, exp2_d},
    {"expm1l", Arg::D, false, expm1_d},
    {"log1pl", Arg::D, false, log1p_d},
    {"log2l", Arg::D, false, log2_d},
};

bool float_result(Arg a) {
    return a == Arg::F || a == Arg::FF || a == Arg::FFP || a == Arg::FI || a == Arg::FFF;
}
bool int_result(Arg a) {
    return a == Arg::LD || a == Arg::LF || a == Arg::LLD || a == Arg::LLF ||
           a == Arg::ID || a == Arg::IF;
}

}  // namespace

std::span<const Function> functions() noexcept { return kFunctions; }

const Function* find(std::string_view name) noexcept {
    for (const Function& f : kFunctions) {
        if (name == f.name) return &f;
    }
    return nullptr;
}

bool returns_integer(Arg arg) noexcept { return int_result(arg); }
bool returns_float(Arg arg) noexcept { return float_result(arg); }

/// x86 epilogue rules shared by every export (see the file comment).
Outcome evaluate(const Function& fn, const u64* in, const Env& env) {
    Outcome o = fn.compute(in, env);
    if (env.x64) return o;
    switch (o.x87_error_flags ? o.cls : ErrClass::None) {
    case ErrClass::Domain: o.x87 |= IE; break;
    case ErrClass::Pole: o.x87 |= ZE; break;
    case ErrClass::Overflow: o.x87 |= OE | PE; break;
    case ErrClass::Underflow: o.x87 |= UE | PE; break;
    case ErrClass::None: break;
    }
    if (int_result(fn.arg) || o.ext) return o;
    if (float_result(fn.arg)) {
        if (snan_f(o.bits)) { o.x87 |= IE; o.bits |= kQuietF; }
        else if (sub_f(o.bits)) o.x87 |= DE;
    } else {
        if (snan_d(o.bits)) { o.x87 |= IE; o.bits |= kQuietD; }
        else if (sub_d(o.bits)) o.x87 |= DE;
    }
    return o;
}

}  // namespace vitreo::winapi::c99
