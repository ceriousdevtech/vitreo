/// @file crt_math.cpp
/// @brief msvcrt math functions (WIN32-083)

#include "winapi/msvcrt/math/crt_math.hpp"
#include "winapi/msvcrt/math/crt_math_exact.hpp"
#include "winapi/msvcrt/math/crt_math_c99.hpp"
#include "winapi/msvcrt/memory/crt_memory.hpp"
#include "core/math/x87_transcendental.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"

#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <memory>
#include <string>

namespace vitreo::winapi::inline msvcrt {

namespace {

/// x87's "indefinite" QNaN, which has the sign bit SET.
///
/// Every invalid operation on Windows yields this exact bit pattern --
/// measured for acos(2), asin(2), log(-1), log10(-1), sqrt(-1), pow(-1,0.5)
/// and fmod(1,0) alike, and for raw 0/0 and inf-inf. Vitreo's arithmetic
/// already produced it; the CRT math thunks handed back the host's POSITIVE
/// default NaN (7ff8...) instead, so a guest comparing the raw bits, hashing
/// a result, or serialising one saw a different value than on Windows.
[[nodiscard]] inline double x87_indefinite() noexcept {
    const u64 bits = 0xFFF8000000000000ull;
    double d;
    std::memcpy(&d, &bits, sizeof(d));
    return d;
}

[[nodiscard]] inline float x87_indefinite_f() noexcept {
    const u32 bits = 0xFFC00000u;
    float f;
    std::memcpy(&f, &bits, sizeof(f));
    return f;
}

/// Give a freshly-produced NaN the x87 sign. A NaN that came IN is propagated
/// untouched -- only newly generated invalid results take the indefinite.
[[nodiscard]] inline double win_nan(double result, double a,
                                    double b = 0.0) noexcept {
    if (!std::isnan(result)) return result;
    if (std::isnan(a) || std::isnan(b)) return result;
    return x87_indefinite();
}

[[nodiscard]] inline float win_nanf(float result, float a,
                                    float b = 0.0f) noexcept {
    if (!std::isnan(result)) return result;
    if (std::isnan(a) || std::isnan(b)) return result;
    return x87_indefinite_f();
}

// corecrt_math.h / Learn "Math Error Constants"
constexpr int kMathDomain = 1;     // _DOMAIN
constexpr int kMathSing = 2;       // _SING
constexpr int kMathOverflow = 3;   // _OVERFLOW
constexpr int kMathUnderflow = 4;  // _UNDERFLOW
constexpr u32 kEdome = 33;         // EDOM
constexpr u32 kErange = 34;        // ERANGE

} // namespace

GuestAddr CrtMathManager::matherr_scratch(CrtMemoryManager& mem) {
    if (m_matherr_scratch == 0) {
        // x64 struct _exception is 40 bytes; x86 is 32. Over-allocate once.
        m_matherr_scratch = mem.crt_malloc(40);
    }
    return m_matherr_scratch;
}


// =============================================================================
// Trigonometric
// =============================================================================

f64 CrtMathManager::crt_sin(f64 x) { return std::sin(x); }
f64 CrtMathManager::crt_cos(f64 x) { return std::cos(x); }
f64 CrtMathManager::crt_tan(f64 x) { return exact::tan(x); }
f64 CrtMathManager::crt_asin(f64 x) { return exact::asin(x); }
f64 CrtMathManager::crt_acos(f64 x) { return exact::acos(x); }
f64 CrtMathManager::crt_atan(f64 x) { return exact::atan(x); }
f64 CrtMathManager::crt_atan2(f64 y, f64 x) { return std::atan2(y, x); }

// =============================================================================
// Power / Exponential
// =============================================================================

f64 CrtMathManager::crt_sqrt(f64 x) { return std::sqrt(x); }
f64 CrtMathManager::crt_pow(f64 x, f64 y) { return std::pow(x, y); }
f64 CrtMathManager::crt_exp(f64 x) { return std::exp(x); }
f64 CrtMathManager::crt_log(f64 x) { return std::log(x); }
f64 CrtMathManager::crt_log10(f64 x) { return std::log10(x); }
f64 CrtMathManager::crt_ldexp(f64 x, i32 exp) { return std::ldexp(x, exp); }

f64 CrtMathManager::crt_frexp(f64 x, i32& exp) {
    return std::frexp(x, &exp);
}

// =============================================================================
// Rounding
// =============================================================================

f64 CrtMathManager::crt_floor(f64 x) { return std::floor(x); }
f64 CrtMathManager::crt_ceil(f64 x) { return std::ceil(x); }
f64 CrtMathManager::crt_fmod(f64 x, f64 y) { return std::fmod(x, y); }

f64 CrtMathManager::crt_modf(f64 x, f64& iptr) {
    return std::modf(x, &iptr);
}

// =============================================================================
// Utility
// =============================================================================

f64 CrtMathManager::crt_fabs(f64 x) { return std::fabs(x); }
f64 CrtMathManager::crt_hypot(f64 x, f64 y) { return std::hypot(x, y); }
f64 CrtMathManager::crt_copysign(f64 x, f64 y) { return std::copysign(x, y); }
i32 CrtMathManager::crt_isnan(f64 x) { return std::isnan(x) ? 1 : 0; }
i32 CrtMathManager::crt_finite(f64 x) { return std::isfinite(x) ? 1 : 0; }

// =============================================================================
// Float variants
// =============================================================================

f32 CrtMathManager::crt_sinf(f32 x) { return std::sin(x); }
f32 CrtMathManager::crt_cosf(f32 x) { return std::cos(x); }
f32 CrtMathManager::crt_sqrtf(f32 x) { return std::sqrt(x); }
f32 CrtMathManager::crt_powf(f32 x, f32 y) { return std::pow(x, y); }
f32 CrtMathManager::crt_fabsf(f32 x) { return std::fabs(x); }
f32 CrtMathManager::crt_floorf(f32 x) { return std::floor(x); }
f32 CrtMathManager::crt_ceilf(f32 x) { return std::ceil(x); }

// =============================================================================
// Thunk exports
// =============================================================================

namespace {

// --- Floating-point argument and return marshalling ----------------------
//
// The two calling conventions disagree completely about where a floating
// -point value lives, so every helper below has to branch on guest
// bitness:
//
//   x86 cdecl : arguments are pushed on the stack, so a double occupies
//               TWO 32-bit slots (lo then hi) and a float occupies one.
//               The result comes back on the x87 stack in ST(0).
//   x64       : the first four floating-point arguments arrive in XMM0-3
//               and the result is returned in XMM0. The x87 stack is not
//               involved at all.
//
// Indices below are always expressed in x86 stack slots, which is what the
// call sites use: a two-double function reads slots 0 and 2. That makes the
// x64 register index simply slot/2 -- and because the x64 integer and
// floating-point argument positions are shared, the same slot/2 mapping
// also converts the trailing int/pointer slot of ldexp, frexp and modf.
usize arg_slot(const Marshaler& m, usize i) {
    return m.cpu_is_64bit() ? i / 2 : i;
}

double read_dbl(Marshaler& m, usize i) {
    u64 bits = 0;
    if (m.cpu_is_64bit()) {
        if (!m.has_cpu()) return 0.0;
        bits = m.cpu()->sse.xmm[i / 2].u64_[0];
    } else {
        const u32 lo = static_cast<u32>(m.arg(i));
        const u32 hi = static_cast<u32>(m.arg(i + 1));
        bits = (static_cast<u64>(hi) << 32) | lo;
    }
    double val;
    std::memcpy(&val, &bits, 8);
    return val;
}

void push_dbl(Marshaler& m, double result) {
    if (!m.has_cpu()) return;
    if (m.cpu_is_64bit()) {
        u64 bits = 0;
        std::memcpy(&bits, &result, sizeof(bits));
        m.cpu()->sse.xmm[0].u64_[0] = bits;
        m.cpu()->sse.xmm[0].u64_[1] = 0;
        return;
    }
    m.cpu()->fpu.push(cpu::Float80(result));
}

float read_flt(Marshaler& m, usize i) {
    u32 bits = 0;
    if (m.cpu_is_64bit()) {
        if (!m.has_cpu()) return 0.0f;
        bits = m.cpu()->sse.xmm[i].u32_[0];
    } else {
        bits = static_cast<u32>(m.arg(i));
    }
    float val;
    std::memcpy(&val, &bits, 4);
    return val;
}

// A float result is returned in the LOW 32 bits of XMM0, not as a double:
// widening it first would hand the caller a bit pattern it never reads
// correctly. On x86 the x87 stack carries the value, as for a double.
void push_flt(Marshaler& m, float result) {
    if (!m.has_cpu()) return;
    if (m.cpu_is_64bit()) {
        u32 bits = 0;
        std::memcpy(&bits, &result, sizeof(bits));
        m.cpu()->sse.xmm[0].u64_[0] = bits;
        m.cpu()->sse.xmm[0].u64_[1] = 0;
        return;
    }
    m.cpu()->fpu.push(cpu::Float80(result));
}

// --- _matherr / errno (UCRT, measured by crt_matherr_probe) ---------------
//
// When no user handler is installed via __setusermatherr, domain/range
// errors only set errno (EDOM or ERANGE). With a handler: call it with a
// guest struct _exception; return 0 → set errno; nonzero → leave errno
// alone and, for _DOMAIN only (oracle), adopt e->retval. _UNDERFLOW calls
// the handler but never sets errno. Some exports (pow, exp2) set errno
// without ever calling _matherr.
void write_exception(Marshaler& m, GuestAddr base, bool is64, int type,
                     GuestAddr name, double a1, double a2,
                     double retval) {
    (void)m.write_u32(base, static_cast<u32>(type));
    if (is64) {
        (void)m.write_u64(base + 8, name);
        u64 b1 = 0, b2 = 0, br = 0;
        std::memcpy(&b1, &a1, 8);
        std::memcpy(&b2, &a2, 8);
        std::memcpy(&br, &retval, 8);
        (void)m.write_u64(base + 16, b1);
        (void)m.write_u64(base + 24, b2);
        (void)m.write_u64(base + 32, br);
    } else {
        (void)m.write_u32(base + 4, static_cast<u32>(name));
        u64 b1 = 0, b2 = 0, br = 0;
        std::memcpy(&b1, &a1, 8);
        std::memcpy(&b2, &a2, 8);
        std::memcpy(&br, &retval, 8);
        (void)m.write_u32(base + 8, static_cast<u32>(b1));
        (void)m.write_u32(base + 12, static_cast<u32>(b1 >> 32));
        (void)m.write_u32(base + 16, static_cast<u32>(b2));
        (void)m.write_u32(base + 20, static_cast<u32>(b2 >> 32));
        (void)m.write_u32(base + 24, static_cast<u32>(br));
        (void)m.write_u32(base + 28, static_cast<u32>(br >> 32));
    }
}

double read_exception_retval(Marshaler& m, GuestAddr base, bool is64) {
    u64 br = 0;
    if (is64) {
        br = m.memory().read_u64(base + 32).value_or(0);
    } else {
        const u32 lo = m.memory().read_u32(base + 24).value_or(0);
        const u32 hi = m.memory().read_u32(base + 28).value_or(0);
        br = (static_cast<u64>(hi) << 32) | lo;
    }
    double v = 0.0;
    std::memcpy(&v, &br, 8);
    return v;
}

/// What the math exports reach: the math manager (the user `_matherr`, its
/// scratch block and name strings) and the CRT memory manager (errno, guest
/// allocations, guest calls). Both are RuntimeContext managers that outlive
/// the registry; the struct itself is owned by the entries' handlers
/// (append_rows' shared_ptr overload) or held by value (the C99 lambdas).
struct CrtMathCtx {
    CrtMathManager& mgr;
    CrtMemoryManager& mem;

    GuestAddr ensure_matherr_name(Marshaler& m, const char* name) const;
    double raise_math(Marshaler& m, int type, const char* name, double a1,
                      double a2, double retval) const;
    /// errno-only path for exports that never call _matherr (pow, exp2).
    void set_math_errno(int type) const;
    float raise_flt(Marshaler& m, int type, const char* name, float x,
                    float y, float retval_f) const;
    double step_dbl(double x, double y) const;
    float step_flt(float x, double y) const;
};

GuestAddr CrtMathCtx::ensure_matherr_name(Marshaler& m,
                                          const char* name) const {
    auto& names = mgr.matherr_names();
    if (auto it = names.find(name); it != names.end()) return it->second;
    const usize len = std::strlen(name) + 1;
    const GuestAddr addr = mem.crt_malloc(len);
    if (addr == 0) return 0;
    (void)m.memory().write_bytes(addr, reinterpret_cast<const u8*>(name),
                                 len);
    names.emplace(name, addr);
    return addr;
}

double CrtMathCtx::raise_math(Marshaler& m, int type, const char* name,
                              double a1, double a2, double retval) const {
    double out = retval;
    int handled = 0;
    const GuestAddr handler = mgr.user_matherr();
    if (handler != 0 && mem.has_guest_caller()) {
        const GuestAddr scratch = mgr.matherr_scratch(mem);
        const GuestAddr name_addr = ensure_matherr_name(m, name);
        if (scratch != 0 && name_addr != 0) {
            const bool is64 = m.cpu_is_64bit();
            write_exception(m, scratch, is64, type, name_addr, a1, a2,
                            retval);
            const u64 args[1] = {scratch};
            handled = static_cast<int>(mem.call_guest(handler, args, 1));
            if (handled != 0) {
                // Oracle: only _DOMAIN adopts a modified e->retval
                // (sqrt(-1)→42); _SING/_OVERFLOW keep the computed value.
                if (type == kMathDomain) {
                    out = read_exception_retval(m, scratch, is64);
                }
            }
        }
    }
    if (handled == 0) {
        if (type == kMathDomain) {
            mem.set_errno(kEdome);
        } else if (type == kMathSing || type == kMathOverflow) {
            mem.set_errno(kErange);
        }
        // _UNDERFLOW: handler may run, but errno stays unset (oracle).
    }
    return out;
}

void CrtMathCtx::set_math_errno(int type) const {
    if (type == kMathDomain) mem.set_errno(kEdome);
    else if (type == kMathSing || type == kMathOverflow) mem.set_errno(kErange);
}

float CrtMathCtx::raise_flt(Marshaler& m, int type, const char* name, float x,
                            float y, float retval_f) const {
    const double out = raise_math(m, type, name, static_cast<double>(x),
                                  static_cast<double>(y),
                                  static_cast<double>(retval_f));
    if (std::isnan(out) && std::isnan(static_cast<double>(retval_f))) {
        return x87_indefinite_f();
    }
    return static_cast<float>(out);
}

// nextafter family (Learn nextafter...). Measured x86 == x64 in
// tests/oracle_data/nextafter_probe{32,64}.expected: a NaN argument comes
// back unchanged (x first), equal arguments return y, and errno = ERANGE
// whenever the result is subnormal, zero or infinite. long double is
// double on MSVC, so the *l and nexttoward forms are the double ones.
double CrtMathCtx::step_dbl(double x, double y) const {
    if (std::isnan(x)) return x;
    if (std::isnan(y)) return y;
    if (x == y) return y;
    const double r = std::nextafter(x, y);
    if (std::isinf(r) || r == 0.0 || std::fpclassify(r) == FP_SUBNORMAL) mem.set_errno(kErange);
    return r;
}

float CrtMathCtx::step_flt(float x, double y) const {
    if (std::isnan(x)) return x;
    if (std::isnan(y)) return static_cast<float>(y);
    if (static_cast<double>(x) == y) return static_cast<float>(y);
    const float r = std::nexttoward(x, static_cast<long double>(y));
    if (std::isinf(r) || r == 0.0f || std::fpclassify(r) == FP_SUBNORMAL) mem.set_errno(kErange);
    return r;
}

// NOTE on sin/cos/tan at large arguments, measured not assumed:
// Windows' 32-bit CRT computes these accurately below |x| ~= 90112 and
// switches to raw x87 (with its 66-bit truncated pi) above it. Verified on
// real x86 silicon: past that bound CRT sin returns FSIN's exact bits,
// truncated low bits and all. Against 260-bit references Windows is the
// WRONG side there and libm is right, and the switch-over point is an
// empirically probed number rather than a documented one -- so matching it
// would trade real accuracy for fidelity to an undocumented magic bound.
// Left accurate deliberately; see the x87 note below for where the
// hardware semantics ARE reproduced.
//
// The _CI* entries are different: those ARE the x87 stack intrinsics, so
// they take the hardware's semantics unconditionally.

// --- Single-arg double functions (arg at arg(0)/arg(1), return in ST(0)) ---
void msvcrt_sin(Marshaler& m) {
    push_dbl(m, std::sin(read_dbl(m, 0)));
}
void msvcrt_cos(Marshaler& m) {
    push_dbl(m, std::cos(read_dbl(m, 0)));
}
void msvcrt_tan(Marshaler& m) {
    push_dbl(m, exact::tan(read_dbl(m, 0)));
}
void msvcrt_asin(Marshaler& m, CrtMathCtx& c) {
    const double x = read_dbl(m, 0);
    double r = win_nan(exact::asin(x), x);
    if (!std::isnan(x) && std::fabs(x) > 1.0) {
        r = c.raise_math(m, kMathDomain, "asin", x, 0.0, x87_indefinite());
    }
    push_dbl(m, r);
}
void msvcrt_acos(Marshaler& m, CrtMathCtx& c) {
    const double x = read_dbl(m, 0);
    double r = win_nan(exact::acos(x), x);
    if (!std::isnan(x) && std::fabs(x) > 1.0) {
        r = c.raise_math(m, kMathDomain, "acos", x, 0.0, x87_indefinite());
    }
    push_dbl(m, r);
}
void msvcrt_atan(Marshaler& m) {
    push_dbl(m, exact::atan(read_dbl(m, 0)));
}
// The hyperbolics existed only as the _CI* x87-stack intrinsics, so a
// guest importing the ordinary cdecl entry (api-ms-win-crt-math-l1-1-0)
// hit the missing-export stub and got 0xFFFFFFFF reinterpreted as a
// double. Measured against Windows by tests/crt_oracle/crt_surface_runner:
// cosh/sinh/tanh accounted for 55 of 105 value divergences.
void msvcrt_cosh(Marshaler& m) {
    push_dbl(m, std::cosh(read_dbl(m, 0)));
}
void msvcrt_sinh(Marshaler& m) {
    push_dbl(m, std::sinh(read_dbl(m, 0)));
}
void msvcrt_tanh(Marshaler& m) {
    push_dbl(m, std::tanh(read_dbl(m, 0)));
}

// div/ldiv return an 8-byte struct { int quot; int rem; }, which the
// 32-bit MSVC ABI returns in EDX:EAX -- quot at offset 0 (EAX), rem at
// offset 4 (EDX). Both were missing entirely, so a guest calling them got
// the 0xFFFFFFFF stub in EAX and stale EDX. C99 truncates toward zero,
// which is what the host operators already do.
void emit_div(Marshaler& m, long long numer, long long denom) {
    if (denom == 0) {          // Windows raises; do not fabricate a value
        m.set_return_i64(0);   // and do not divide by zero here
        return;
    }
    const long long q = numer / denom;
    const long long r = numer % denom;
    m.set_return_i64((static_cast<u64>(static_cast<u32>(r)) << 32) |
                     static_cast<u64>(static_cast<u32>(q)));
}
void msvcrt_div(Marshaler& m) {
    emit_div(m, static_cast<i32>(m.arg(0)), static_cast<i32>(m.arg(1)));
}
void msvcrt_ldiv(Marshaler& m) {
    emit_div(m, static_cast<i32>(m.arg(0)), static_cast<i32>(m.arg(1)));
}

// --- Two-arg double functions (first: arg(0)/arg(1), second: arg(2)/arg(3)) ---
void msvcrt_atan2(Marshaler& m) {
    push_dbl(m, win_nan(std::atan2(read_dbl(m, 0), read_dbl(m, 2)),
                        read_dbl(m, 0), read_dbl(m, 2)));
}
void msvcrt_sqrt(Marshaler& m, CrtMathCtx& c) {
    const double x = read_dbl(m, 0);
    double r = win_nan(std::sqrt(x), x);
    // Negative (not -0) → _DOMAIN. Oracle: sqrt(-0) is quiet.
    if (!std::isnan(x) && x < 0.0) {
        r = c.raise_math(m, kMathDomain, "sqrt", x, 0.0, x87_indefinite());
    }
    push_dbl(m, r);
}
void msvcrt_pow(Marshaler& m, CrtMathCtx& c) {
    const double x = read_dbl(m, 0);
    const double y = read_dbl(m, 2);
    double r = win_nan(std::pow(x, y), x, y);
    // Oracle: pow never calls _matherr; it only sets errno.
    if (!std::isnan(x) && !std::isnan(y)) {
        if (x < 0.0 && y != std::floor(y)) {
            r = x87_indefinite();
            c.set_math_errno(kMathDomain);
        } else if (x == 0.0 && y < 0.0) {
            r = (std::signbit(x) ? -1.0 : 1.0) *
                std::numeric_limits<double>::infinity();
            c.set_math_errno(kMathSing);
        }
    }
    push_dbl(m, r);
}
void msvcrt_exp(Marshaler& m, CrtMathCtx& c) {
    const double x = read_dbl(m, 0);
    double r = std::exp(x);
    if (std::isfinite(x) && std::isinf(r)) {
        r = c.raise_math(m, kMathOverflow, "exp", x, 0.0, r);
    } else if (std::isfinite(x) && r == 0.0 && x < 0.0) {
        r = c.raise_math(m, kMathUnderflow, "exp", x, 0.0, r);
    }
    push_dbl(m, r);
}
void msvcrt_log(Marshaler& m, CrtMathCtx& c) {
    const double x = read_dbl(m, 0);
    double r = win_nan(std::log(x), x);
    if (!std::isnan(x)) {
        if (x < 0.0) {
            r = c.raise_math(m, kMathDomain, "log", x, 0.0, x87_indefinite());
        } else if (x == 0.0) {
            r = c.raise_math(m, kMathSing, "log", x, 0.0,
                             -std::numeric_limits<double>::infinity());
        }
    }
    push_dbl(m, r);
}
void msvcrt_log10(Marshaler& m, CrtMathCtx& c) {
    const double x = read_dbl(m, 0);
    double r = win_nan(std::log10(x), x);
    if (!std::isnan(x)) {
        if (x < 0.0) {
            r = c.raise_math(m, kMathDomain, "log10", x, 0.0, x87_indefinite());
        } else if (x == 0.0) {
            r = c.raise_math(m, kMathSing, "log10", x, 0.0,
                             -std::numeric_limits<double>::infinity());
        }
    }
    push_dbl(m, r);
}

// ldexp(double x, int exp) -- x at arg(0)/arg(1), exp at arg(2)
void msvcrt_ldexp(Marshaler& m) {
    double x = read_dbl(m, 0);
    i32 exp = static_cast<i32>(m.arg(arg_slot(m, 2)));
    push_dbl(m, std::ldexp(x, exp));
}

// frexp(double x, int* exp) -- x at arg(0)/arg(1), exp_ptr at arg(2)
void msvcrt_frexp(Marshaler& m) {
    double x = read_dbl(m, 0);
    GuestAddr exp_ptr = m.arg_ptr(arg_slot(m, 2));
    int exp_val = 0;
    double result = std::frexp(x, &exp_val);
    push_dbl(m, result);
    if (exp_ptr) {
        (void)m.write_u32(exp_ptr, static_cast<u32>(static_cast<i32>(exp_val)));
    }
}

void msvcrt_floor(Marshaler& m) {
    push_dbl(m, std::floor(read_dbl(m, 0)));
}
void msvcrt_ceil(Marshaler& m) {
    push_dbl(m, std::ceil(read_dbl(m, 0)));
}
void msvcrt_fmod(Marshaler& m) {
    push_dbl(m, win_nan(std::fmod(read_dbl(m, 0), read_dbl(m, 2)),
                        read_dbl(m, 0), read_dbl(m, 2)));
}

// modf(double x, double* iptr) -- x at arg(0)/arg(1), iptr at arg(2)
void msvcrt_modf(Marshaler& m) {
    double x = read_dbl(m, 0);
    GuestAddr iptr = m.arg_ptr(arg_slot(m, 2));
    double int_part = 0.0;
    double result = std::modf(x, &int_part);
    push_dbl(m, result);
    if (iptr) {
        u64 bits;
        std::memcpy(&bits, &int_part, 8);
        (void)m.write_u32(iptr, static_cast<u32>(bits));
        (void)m.write_u32(iptr + 4, static_cast<u32>(bits >> 32));
    }
}

void msvcrt_fabs(Marshaler& m) {
    push_dbl(m, std::fabs(read_dbl(m, 0)));
}
void msvcrt__hypot(Marshaler& m) {
    push_dbl(m, std::hypot(read_dbl(m, 0), read_dbl(m, 2)));
}
void msvcrt__copysign(Marshaler& m) {
    push_dbl(m, std::copysign(read_dbl(m, 0), read_dbl(m, 2)));
}

// _isnan and _finite return int in EAX (not FPU)
void msvcrt__isnan(Marshaler& m) {
    m.set_return(std::isnan(read_dbl(m, 0)) ? 1u : 0u);
}
void msvcrt__finite(Marshaler& m) {
    m.set_return(std::isfinite(read_dbl(m, 0)) ? 1u : 0u);
}

// int _fpclass(double x) -- MSVC float.h classification bits.
void msvcrt__fpclass(Marshaler& m) {
    constexpr int kSNan = 0x0001;
    constexpr int kQNan = 0x0002;
    constexpr int kNInf = 0x0004;
    constexpr int kNN = 0x0008;
    constexpr int kND = 0x0010;
    constexpr int kNZ = 0x0020;
    constexpr int kPZ = 0x0040;
    constexpr int kPD = 0x0080;
    constexpr int kPN = 0x0100;
    constexpr int kPInf = 0x0200;
    const double x = read_dbl(m, 0);
    int cls = kPN;
    switch (std::fpclassify(x)) {
        case FP_NAN: {
            // MSVC: signaling NaN vs quiet -- bit 51 clear ⇒ signaling on
            // IEEE754 binary64 (heuristic matching CRT).
            u64 bits = 0;
            std::memcpy(&bits, &x, sizeof(bits));
            cls = ((bits & (1ull << 51)) == 0) ? kSNan : kQNan;
            break;
        }
        case FP_INFINITE:
            cls = std::signbit(x) ? kNInf : kPInf;
            break;
        case FP_ZERO:
            cls = std::signbit(x) ? kNZ : kPZ;
            break;
        case FP_SUBNORMAL:
            cls = std::signbit(x) ? kND : kPD;
            break;
        case FP_NORMAL:
        default:
            cls = std::signbit(x) ? kNN : kPN;
            break;
    }
    m.set_return(static_cast<u32>(cls));
}

// --- Float (f32) variants -- arg is single float, return in ST(0) ---
void msvcrt_sinf(Marshaler& m) {
    const float x = read_flt(m, 0);
    push_flt(m, win_nanf(std::sin(x), x));
}
void msvcrt_cosf(Marshaler& m) {
    const float x = read_flt(m, 0);
    push_flt(m, win_nanf(std::cos(x), x));
}
void msvcrt_sqrtf(Marshaler& m, CrtMathCtx& c) {
    const float x = read_flt(m, 0);
    float r = win_nanf(std::sqrt(x), x);
    if (!std::isnan(x) && x < 0.0f) {
        // Exception args are promoted to double (oracle).
        const double out = c.raise_math(m, kMathDomain, "sqrtf",
                                        static_cast<double>(x), 0.0,
                                        x87_indefinite());
        r = static_cast<float>(out);
        if (std::isnan(out)) r = x87_indefinite_f();
    }
    push_flt(m, r);
}
void msvcrt_powf(Marshaler& m, CrtMathCtx& c) {
    const float x = read_flt(m, 0);
    const float y = read_flt(m, 1);
    float r = win_nanf(std::pow(x, y), x, y);
    if (!std::isnan(x) && !std::isnan(y)) {
        if (x < 0.0f && y != std::floor(y)) {
            r = x87_indefinite_f();
            c.set_math_errno(kMathDomain);
        } else if (x == 0.0f && y < 0.0f) {
            r = std::numeric_limits<float>::infinity();
            c.set_math_errno(kMathSing);
        }
    }
    push_flt(m, r);
}
void msvcrt_fabsf(Marshaler& m) {
    push_flt(m, std::fabs(read_flt(m, 0)));
}
void msvcrt_floorf(Marshaler& m) {
    push_flt(m, std::floor(read_flt(m, 0)));
}
void msvcrt_ceilf(Marshaler& m) {
    push_flt(m, std::ceil(read_flt(m, 0)));
}

// __setusermatherr -- install user `_matherr` (Learn / corecrt_math.h).
// Returning the previous handler is not part of the documented contract
// (void return); we only store the new one.
void msvcrt___setusermatherr(Marshaler& m, CrtMathCtx& c) {
    (void)c.mgr.exchange_user_matherr(m.arg_ptr(0));
}

// _CIacos -- intrinsic acos, reads ST(0), overwrites with result
void msvcrt__CIacos(Marshaler& m) {
    if (m.has_cpu()) {
        double val = m.cpu()->fpu.get_st(0).to_double();
        double result = win_nan(exact::acos(val), val);
        m.cpu()->fpu.set_st(0, cpu::Float80(result));
    }
}

// _CIpow -- intrinsic pow with exponent in ST(0) and base in ST(1).
void msvcrt__CIpow(Marshaler& m) {
    if (m.has_cpu()) {
        const double exponent = m.cpu()->fpu.get_st(0).to_double();
        const double base = m.cpu()->fpu.get_st(1).to_double();
        (void)m.cpu()->fpu.pop();
        m.cpu()->fpu.set_st(0, cpu::Float80(
            win_nan(std::pow(base, exponent), base, exponent)));
    }
}

// --- The remaining _CI* FPU intrinsics -----------------------------------
//
// MSVC's /Oi math intrinsics take their arguments on the x87 stack and
// leave the result in ST(0): one-argument forms replace ST(0), two-argument
// forms take the *second* argument in ST(0) and the first in ST(1), then
// pop. There is no stack argument and no EAX result.
double ci_cosh(double x) { return std::cosh(x);  }
double ci_sinh(double x) { return std::sinh(x);  }
double ci_tanh(double x) { return std::tanh(x);  }
double ci_log(double x) { return std::log(x);   }
double ci_sin(double x) { return win_nan(math::x87_trig_out_of_range(x)
                                   ? std::sin(x) : math::x87_sin(x), x); }
double ci_cos(double x) { return win_nan(math::x87_trig_out_of_range(x)
                                   ? std::cos(x) : math::x87_cos(x), x); }
double ci_sqrt(double x) { return std::sqrt(x);  }
double ci_log10(double x) { return win_nan(std::log10(x), x); }
double ci_atan(double x) { return exact::atan(x);  }
double ci_exp(double x) { return std::exp(x);   }
double ci_tan(double x) { return win_nan(math::x87_trig_out_of_range(x)
                                   ? exact::tan(x) : math::x87_tan(x), x); }
double ci_asin(double x) { return exact::asin(x);  }

template <double (*Fn)(double)>
void msvcrt_CI_unary(Marshaler& m) {
    if (!m.has_cpu()) return;
    const double x = m.cpu()->fpu.get_st(0).to_double();
    // The indefinite-NaN sign is applied once here, at the single
    // dispatch point, rather than in each table entry -- an entry
    // added later cannot then forget it.
    m.cpu()->fpu.set_st(0, cpu::Float80(win_nan(Fn(x), x)));
}

double ci_atan2(double y, double x) { return win_nan(std::atan2(y, x), y, x); }
double ci_fmod(double x, double y) { return win_nan(std::fmod(x, y), x, y);  }

template <double (*Fn)(double, double)>
void msvcrt_CI_binary(Marshaler& m) {
    if (!m.has_cpu()) return;
    const double second = m.cpu()->fpu.get_st(0).to_double();
    const double first  = m.cpu()->fpu.get_st(1).to_double();
    (void)m.cpu()->fpu.pop();
    m.cpu()->fpu.set_st(0, cpu::Float80(Fn(first, second)));
}

// --- _libm_sse2_*_precise ------------------------------------------------
//
// The SSE2 math helpers the x86 CRT calls for /fp:precise code. Unlike the
// _CI* intrinsics they use XMM registers: the argument arrives in XMM0
// (a second argument, where there is one, in XMM1) and the result is
// returned in XMM0 -- the x87 stack is not involved.
double read_xmm_double(Marshaler& m, usize index) {
    if (!m.has_cpu()) return 0.0;
    const u64 bits = m.cpu()->sse.xmm[index].u64_[0];
    double value = 0.0;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}
void write_xmm0_double(Marshaler& m, double value) {
    if (!m.has_cpu()) return;
    u64 bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    m.cpu()->sse.xmm[0].u64_[0] = bits;
    m.cpu()->sse.xmm[0].u64_[1] = 0;
}

// --- float-suffixed math (UCRT) ------------------------------------------
//
// The `f` variants take and return a *float*, which the MS x64 ABI passes
// in the low 32 bits of XMM0 and returns the same way. Without them the
// missing-export stub answers 0xFFFFFFFF in EAX and leaves XMM0 untouched,
// so the caller reads whatever the register happened to hold -- a silent
// wrong number rather than a failure. UE5 calls logf/truncf constantly.
//
// On x86 the same functions are cdecl: the argument arrives on the stack
// and the result comes back on the x87 stack, so both paths are needed.
float flt_logbf(float x) { return std::logb(x);  }
float flt_truncf(float x) { return std::trunc(x); }
float flt_sinhf(float x) { return std::sinh(x);  }
float flt_coshf(float x) { return std::cosh(x);  }
float flt_tanhf(float x) { return std::tanh(x);  }
float flt_tanf(float x) { return std::tan(x);   }
float flt_atanf(float x) { return std::atan(x);  }
float flt_cbrtf(float x) { return std::cbrt(x);  }
float flt_roundf(float x) { return std::round(x); }
float flt_log1pf(float x) { return std::log1p(x); }
// Inverse hyperbolics. Domain-checked variants registered below.
float flt_asinhf(float x) { return std::asinh(x); }

template <float (*Fn)(float)>
void msvcrt_float_unary(Marshaler& m) {
    push_flt(m, Fn(read_flt(m, 0)));
}

void msvcrt_logf(Marshaler& m, CrtMathCtx& c) {
    const float x = read_flt(m, 0);
    float r = win_nanf(std::log(x), x);
    if (!std::isnan(x)) {
        if (x < 0.0f) {
            r = c.raise_flt(m, kMathDomain, "logf", x, 0.0f, x87_indefinite_f());
        } else if (x == 0.0f) {
            r = c.raise_flt(m, kMathSing, "logf", x, 0.0f,
                            -std::numeric_limits<float>::infinity());
        }
    }
    push_flt(m, r);
}
void msvcrt_log10f(Marshaler& m, CrtMathCtx& c) {
    const float x = read_flt(m, 0);
    float r = win_nanf(std::log10(x), x);
    if (!std::isnan(x)) {
        if (x < 0.0f) {
            r = c.raise_flt(m, kMathDomain, "log10f", x, 0.0f, x87_indefinite_f());
        } else if (x == 0.0f) {
            r = c.raise_flt(m, kMathSing, "log10f", x, 0.0f,
                            -std::numeric_limits<float>::infinity());
        }
    }
    push_flt(m, r);
}
void msvcrt_asinf(Marshaler& m, CrtMathCtx& c) {
    const float x = read_flt(m, 0);
    float r = win_nanf(std::asin(x), x);
    if (!std::isnan(x) && std::fabs(x) > 1.0f) {
        r = c.raise_flt(m, kMathDomain, "asinf", x, 0.0f, x87_indefinite_f());
    }
    push_flt(m, r);
}
void msvcrt_acosf(Marshaler& m, CrtMathCtx& c) {
    const float x = read_flt(m, 0);
    float r = win_nanf(std::acos(x), x);
    if (!std::isnan(x) && std::fabs(x) > 1.0f) {
        r = c.raise_flt(m, kMathDomain, "acosf", x, 0.0f, x87_indefinite_f());
    }
    push_flt(m, r);
}
void msvcrt_expf(Marshaler& m, CrtMathCtx& c) {
    const float x = read_flt(m, 0);
    float r = std::exp(x);
    if (std::isfinite(x) && std::isinf(r)) {
        r = c.raise_flt(m, kMathOverflow, "expf", x, 0.0f, r);
    } else if (std::isfinite(x) && r == 0.0f && x < 0.0f) {
        r = c.raise_flt(m, kMathUnderflow, "expf", x, 0.0f, r);
    }
    push_flt(m, r);
}
// Oracle: expm1f reports as "expf" in _matherr.
void msvcrt_expm1f(Marshaler& m, CrtMathCtx& c) {
    const float x = read_flt(m, 0);
    float r = std::expm1(x);
    if (std::isfinite(x) && std::isinf(r)) {
        r = c.raise_flt(m, kMathOverflow, "expf", x, 0.0f,
                        std::numeric_limits<float>::infinity());
    }
    push_flt(m, r);
}
void msvcrt_exp2f(Marshaler& m, CrtMathCtx& c) {
    const float x = read_flt(m, 0);
    float r = std::exp2(x);
    if (std::isfinite(x) && std::isinf(r)) {
        c.set_math_errno(kMathOverflow);
    } else if (std::isfinite(x) && r == 0.0f && x < 0.0f) {
        c.set_math_errno(kMathUnderflow);
    }
    push_flt(m, r);
}
void msvcrt_acoshf(Marshaler& m, CrtMathCtx& c) {
    const float x = read_flt(m, 0);
    float r = win_nanf(std::acosh(x), x);
    if (!std::isnan(x) && x < 1.0f) {
        r = c.raise_flt(m, kMathDomain, "acoshf", x, 0.0f, x87_indefinite_f());
    }
    push_flt(m, r);
}
void msvcrt_atanhf(Marshaler& m, CrtMathCtx& c) {
    const float x = read_flt(m, 0);
    float r = win_nanf(std::atanh(x), x);
    if (!std::isnan(x)) {
        if (std::fabs(x) > 1.0f) {
            r = c.raise_flt(m, kMathDomain, "atanhf", x, 0.0f, x87_indefinite_f());
        } else if (std::fabs(x) == 1.0f) {
            r = c.raise_flt(m, kMathSing, "atanhf", x, 0.0f,
                            std::copysign(std::numeric_limits<float>::infinity(), x));
        }
    }
    push_flt(m, r);
}

// ilogb / ilogbf, rintf / nearbyintf, lrint / lrintf and lround /
// llround live in crt_math_c99.cpp with the rest of their family: the old
// bodies here used the host rounding mode (rintf, nearbyintf, lrint,
// lrintf), read ilogb's argument from the integer registers, and returned
// host-defined values out of range.

float flt2_fmodf(float a, float b) { return std::fmod(a, b);  }
float flt2_atan2f(float a, float b) { return std::atan2(a, b); }
float flt2_hypotf(float a, float b) { return std::hypot(a, b); }
float flt2_fdimf(float a, float b) { return std::fdim(a, b);  }

// nextafterf / _nextafterf (x64-only export): the nextafter contract on
// floats (nextafter_probe{32,64}.expected).
void msvcrt_nextafterf(Marshaler& m, CrtMathCtx& c) {
    push_flt(m, c.step_flt(read_flt(m, 0), static_cast<double>(read_flt(m, 1))));
}

template <float (*Fn)(float, float)>
void msvcrt_float_binary(Marshaler& m) {
    push_flt(m, Fn(read_flt(m, 0), read_flt(m, 1)));
}

/// float modff(float, float*) - returns the fractional part and stores the
/// integral part through the pointer. The pointer follows a single float,
/// so it is stack slot 1 on x86 and integer slot 1 (RDX) on x64: the same
/// index either way.
void msvcrt_modff(Marshaler& m) {
    float integral = 0.0f;
    const float fractional = std::modf(read_flt(m, 0), &integral);
    const GuestAddr out = m.arg_ptr(1);
    if (out != 0) {
        u32 bits = 0;
        std::memcpy(&bits, &integral, sizeof(bits));
        (void)m.write_u32(out, bits);
    }
    push_flt(m, fractional);
}

double sse_acos(double x) { return exact::acos(x);  }
double sse_asin(double x) { return exact::asin(x);  }
double sse_atan(double x) { return exact::atan(x);  }
double sse_cos(double x) { return std::cos(x);   }
double sse_sin(double x) { return std::sin(x);   }
double sse_tan(double x) { return exact::tan(x);   }
double sse_exp(double x) { return std::exp(x);   }
double sse_log(double x) { return std::log(x);   }
double sse_log10(double x) { return std::log10(x); }
double sse_sqrt(double x) { return std::sqrt(x);  }

template <double (*Fn)(double)>
void msvcrt_sse_unary(Marshaler& m) {
    write_xmm0_double(m, Fn(read_xmm_double(m, 0)));
}
void msvcrt__libm_sse2_pow_precise(Marshaler& m) {
    write_xmm0_double(m, std::pow(read_xmm_double(m, 0),
                                  read_xmm_double(m, 1)));
}

// --- C99 additions the UCRT exports --------------------------------------
void msvcrt_acosh(Marshaler& m, CrtMathCtx& c) {
    const double x = read_dbl(m, 0);
    double r = win_nan(std::acosh(x), x);
    if (!std::isnan(x) && x < 1.0) {
        r = c.raise_math(m, kMathDomain, "acosh", x, 0.0, x87_indefinite());
    }
    push_dbl(m, r);
}
void msvcrt_asinh(Marshaler& m) {
    push_dbl(m, std::asinh(read_dbl(m, 0)));
}
void msvcrt_atanh(Marshaler& m, CrtMathCtx& c) {
    const double x = read_dbl(m, 0);
    double r = win_nan(std::atanh(x), x);
    if (!std::isnan(x)) {
        if (std::fabs(x) > 1.0) {
            r = c.raise_math(m, kMathDomain, "atanh", x, 0.0, x87_indefinite());
        } else if (std::fabs(x) == 1.0) {
            r = c.raise_math(m, kMathSing, "atanh", x, 0.0,
                             std::copysign(std::numeric_limits<double>::infinity(), x));
        }
    }
    push_dbl(m, r);
}
void msvcrt_cbrt(Marshaler& m) {
    push_dbl(m, std::cbrt(read_dbl(m, 0)));
}
// Oracle: expm1 overflow reports as name "exp".
void msvcrt_expm1(Marshaler& m, CrtMathCtx& c) {
    const double x = read_dbl(m, 0);
    double r = std::expm1(x);
    if (std::isfinite(x) && std::isinf(r)) {
        r = c.raise_math(m, kMathOverflow, "exp", x, 0.0,
                         std::numeric_limits<double>::infinity());
    }
    push_dbl(m, r);
}
void msvcrt_log1p(Marshaler& m, CrtMathCtx& c) {
    const double x = read_dbl(m, 0);
    double r = win_nan(std::log1p(x), x);
    if (!std::isnan(x)) {
        if (x < -1.0) {
            r = c.raise_math(m, kMathDomain, "log1p", x, 0.0, x87_indefinite());
        } else if (x == -1.0) {
            r = c.raise_math(m, kMathSing, "log1p", x, 0.0,
                             -std::numeric_limits<double>::infinity());
        }
    }
    push_dbl(m, r);
}
void msvcrt_log2(Marshaler& m, CrtMathCtx& c) {
    const double x = read_dbl(m, 0);
    double r = win_nan(std::log2(x), x);
    if (!std::isnan(x)) {
        if (x < 0.0) {
            r = c.raise_math(m, kMathDomain, "log2", x, 0.0, x87_indefinite());
        } else if (x == 0.0) {
            r = c.raise_math(m, kMathSing, "log2", x, 0.0,
                             -std::numeric_limits<double>::infinity());
        }
    }
    push_dbl(m, r);
}
// Learn (exp2): errno only -- oracle shows no _matherr for exp2(1024).
void msvcrt_exp2(Marshaler& m, CrtMathCtx& c) {
    const double x = read_dbl(m, 0);
    double r = std::exp2(x);
    if (std::isfinite(x) && std::isinf(r)) {
        c.set_math_errno(kMathOverflow);
    } else if (std::isfinite(x) && r == 0.0 && x < 0.0) {
        c.set_math_errno(kMathUnderflow);
    }
    push_dbl(m, r);
}
void msvcrt_round(Marshaler& m) {
    push_dbl(m, std::round(read_dbl(m, 0)));
}
// double nan(const char* tagp) -- quiet NaN; UCRT ignores tagp
// (oracle: bits 0x7ff8000000000000).
void msvcrt_nan(Marshaler& m) {
    (void)m.arg(0);
    const u64 bits = 0x7FF8000000000000ull;
    double d;
    std::memcpy(&d, &bits, sizeof(d));
    push_dbl(m, d);
}
void msvcrt_nanf(Marshaler& m) {
    (void)m.arg(0);
    const u32 bits = 0x7FC00000u;
    float f;
    std::memcpy(&f, &bits, sizeof(f));
    push_flt(m, f);
}
void msvcrt_trunc(Marshaler& m) {
    push_dbl(m, std::trunc(read_dbl(m, 0)));
}
void msvcrt_copysign(Marshaler& m) {
    push_dbl(m, std::copysign(read_dbl(m, 0), read_dbl(m, 2)));
}
void msvcrt_nextafter(Marshaler& m, CrtMathCtx& c) {
    push_dbl(m, c.step_dbl(read_dbl(m, 0), read_dbl(m, 2)));
}
// float nexttowardf(float, long double): x86 stack slots 0 and 1-2; x64
// XMM0 and XMM1.
void msvcrt_nexttowardf(Marshaler& m, CrtMathCtx& c) {
    double y = 0.0;
    if (m.cpu_is_64bit()) {
        if (!m.has_cpu()) return;
        const u64 bits = m.cpu()->sse.xmm[1].u64_[0];
        std::memcpy(&y, &bits, sizeof(y));
    } else {
        const u64 bits = (static_cast<u64>(static_cast<u32>(m.arg(2))) << 32) |
                         static_cast<u32>(m.arg(1));
        std::memcpy(&y, &bits, sizeof(y));
    }
    push_flt(m, c.step_flt(read_flt(m, 0), y));
}
void msvcrt_hypot(Marshaler& m) {
    push_dbl(m, std::hypot(read_dbl(m, 0), read_dbl(m, 2)));
}
void msvcrt_remainder(Marshaler& m) {
    push_dbl(m, std::remainder(read_dbl(m, 0), read_dbl(m, 2)));
}
// float forms: XMM0 in / low-32 XMM0 out on x64 (Learn log2f/copysignf).
// Returning a double via push_dbl left the low 32 bits as garbage for
// callers that read float.
void msvcrt_log2f(Marshaler& m, CrtMathCtx& c) {
    const float x = read_flt(m, 0);
    float r = win_nanf(std::log2(x), x);
    if (!std::isnan(x)) {
        if (x < 0.0f) {
            r = c.raise_flt(m, kMathDomain, "log2f", x, 0.0f, x87_indefinite_f());
        } else if (x == 0.0f) {
            r = c.raise_flt(m, kMathSing, "log2f", x, 0.0f,
                            -std::numeric_limits<float>::infinity());
        }
    }
    push_flt(m, r);
}
void msvcrt_copysignf(Marshaler& m) {
    push_flt(m, std::copysign(read_flt(m, 0), read_flt(m, 1)));
}

// --- Classification ------------------------------------------------------
//
// _dclass/_fdclass/_ldclass return the C99 FP_* category. The UCRT's values
// differ from the host's <cmath> macros, so they are named explicitly.
constexpr i32 CRT_FP_NAN       = 2;   // _FP_NAN
constexpr i32 CRT_FP_INFINITE  = 1;   // _FP_INFINITE
constexpr i32 CRT_FP_ZERO      = 0;   // _FP_ZERO
constexpr i32 CRT_FP_SUBNORMAL = -2;  // _FP_SUBNORMAL
constexpr i32 CRT_FP_NORMAL    = -1;  // _FP_NORMAL
i32 classify(double value) {
    switch (std::fpclassify(value)) {
        case FP_NAN:       return CRT_FP_NAN;
        case FP_INFINITE:  return CRT_FP_INFINITE;
        case FP_ZERO:      return CRT_FP_ZERO;
        case FP_SUBNORMAL: return CRT_FP_SUBNORMAL;
        default:           return CRT_FP_NORMAL;
    }
}
void msvcrt__dclass(Marshaler& m) {
    m.set_return(static_cast<u32>(classify(read_dbl(m, 0))));
}
void msvcrt__ldclass(Marshaler& m) {
    // long double is the same 64-bit double in MSVC.
    m.set_return(static_cast<u32>(classify(read_dbl(m, 0))));
}
void msvcrt__fdclass(Marshaler& m) {
    m.set_return(static_cast<u32>(
        classify(static_cast<double>(read_flt(m, 0)))));
}

// Microsoft floating-point primitives: _dtest receives a POINTER,
// unlike _dclass. Both return the SDK FP_* classification values.
// Oracle: tools/oracle_probe/crt_compare_probe{32,64}.expected.
void msvcrt__dtest(Marshaler& m) {
    const auto bits = m.read_u64(m.arg_ptr(0));
    if (bits.is_err()) return; // guest memory access is diagnosed by Marshaler
    double value;
    const u64 raw = bits.value();
    std::memcpy(&value, &raw, sizeof(value));
    m.set_return(static_cast<u32>(classify(value)));
}
void msvcrt__fdtest(Marshaler& m) {
    const auto bits = m.read_u32(m.arg_ptr(0));
    if (bits.is_err()) return;
    float value;
    const u32 raw = bits.value();
    std::memcpy(&value, &raw, sizeof(value));
    m.set_return(static_cast<u32>(classify(value)));
}
// Classification uses the source bits so even signaling NaNs are not
// accidentally quieted by the host's floating-point comparisons.
u64 fp_bits(double value) { u64 bits; std::memcpy(&bits, &value, 8); return bits; }
bool is_nan_bits(u64 bits) { return (bits & 0x7fffffffffffffffull) > 0x7ff0000000000000ull; }
u16 input_exceptions(u64 bits) {
    if ((bits & 0x7ff0000000000000ull) == 0 && (bits & 0xfffffffffffffull) != 0)
        return cpu::FPU_SW_DE;
    if (is_nan_bits(bits) && !(bits & 0x8000000000000ull)) return cpu::FPU_SW_IE;
    return 0;
}
// _FP_LT/_FP_EQ/_FP_GT values are recorded by crt_compare_probe.
void msvcrt__dpcomp(Marshaler& m) {
    const double a = read_dbl(m, 0), b = read_dbl(m, 2);
    const u64 ab = fp_bits(a), bb = fp_bits(b);
    const bool unordered = is_nan_bits(ab) || is_nan_bits(bb);
    if (m.has_cpu()) {
        if (!m.cpu_is_64bit()) m.cpu()->fpu.record_exceptions(input_exceptions(ab) | input_exceptions(bb));
        else if (!unordered && ((input_exceptions(ab) | input_exceptions(bb)) & cpu::FPU_SW_DE))
            m.cpu()->sse.mxcsr |= cpu::MXCSR_DE;
    }
    m.set_return(unordered ? 0u : a < b ? 1u : a == b ? 2u : 4u);
}
// Actual UCRT chooses its second operand on equality/unordered. x86
// loads the first operand through x87, while x64 uses integer bit tests.
void msvcrt_fmax(Marshaler& m) {
    const double a = read_dbl(m, 0), b = read_dbl(m, 2);
    const u64 ab = fp_bits(a), bb = fp_bits(b);
    u64 result = !is_nan_bits(ab) && !is_nan_bits(bb) && a > b ? ab : bb;
    if (!m.cpu_is_64bit()) {
        if (m.has_cpu()) m.cpu()->fpu.record_exceptions(input_exceptions(ab));
        if (is_nan_bits(result)) result |= 0x8000000000000ull;
    }
    double value; std::memcpy(&value, &result, 8);
    push_dbl(m, value);
}

// fmin / fminl / fmaxl (double; long double is double) and fminf / fmaxf.
// Learn: a NaN operand yields the other operand; two NaNs yield a NaN.
// Measured by tests/winapi/msvcrt/oracle/crt_ucrt_s5_probe: both NaN
// returns the SECOND operand; zeros are ordered (-0 < +0), unlike fmax.
// x64 raises only DE, and only when neither operand is a NaN. x86 loads
// both operands through x87: DE for any denormal, IE for any SNaN, and a
// returned SNaN comes back quieted.
struct MinMaxFormat { u64 sign, exponent, quiet; };
template <class Less>
u64 minmax_pick(u64 ab, u64 bb, const MinMaxFormat& f, bool want_max,
                const Less& less) {
    const auto is_nan = [&f](u64 v) { return (v & ~f.sign) > f.exponent; };
    if (is_nan(ab)) return bb;
    if (is_nan(bb)) return ab;
    const bool a_neg = (ab & f.sign) != 0;
    if ((ab & ~f.sign) == 0 && (bb & ~f.sign) == 0) {  // +-0 pair
        return want_max ? (a_neg ? bb : ab) : (a_neg ? ab : bb);
    }
    const bool a_less = less(ab, bb);
    return want_max ? (a_less ? bb : ab) : (a_less ? ab : bb);
}
u64 minmax_finish(Marshaler& m, u64 ab, u64 bb, u64 result,
                  const MinMaxFormat& f) {
    const auto is_nan = [&f](u64 v) { return (v & ~f.sign) > f.exponent; };
    const auto is_denormal = [&f](u64 v) {
        return (v & f.exponent) == 0 && (v & ~f.sign) != 0;
    };
    const auto is_snan = [&](u64 v) { return is_nan(v) && (v & f.quiet) == 0; };
    if (m.cpu_is_64bit()) {
        if (m.has_cpu() && !is_nan(ab) && !is_nan(bb) &&
            (is_denormal(ab) || is_denormal(bb))) {
            m.cpu()->sse.mxcsr |= cpu::MXCSR_DE;
        }
        return result;
    }
    if (m.has_cpu()) {
        u16 flags = 0;
        if (is_denormal(ab) || is_denormal(bb)) flags |= cpu::FPU_SW_DE;
        if (is_snan(ab) || is_snan(bb)) flags |= cpu::FPU_SW_IE;
        m.cpu()->fpu.record_exceptions(flags);
    }
    return is_snan(result) ? (result | f.quiet) : result;
}
constexpr MinMaxFormat kDoubleFormat{0x8000000000000000ull, 0x7ff0000000000000ull,
                                     0x0008000000000000ull};
constexpr MinMaxFormat kFloatFormat{0x80000000u, 0x7f800000u, 0x00400000u};
template <bool WantMax>
void msvcrt_fminmax(Marshaler& m) {
    const double a = read_dbl(m, 0), b = read_dbl(m, 2);
    const u64 ab = fp_bits(a), bb = fp_bits(b);
    const auto less = [a, b](u64, u64) { return a < b; };
    const u64 result = minmax_finish(
        m, ab, bb, minmax_pick(ab, bb, kDoubleFormat, WantMax, less), kDoubleFormat);
    double value; std::memcpy(&value, &result, 8);
    push_dbl(m, value);
}
template <bool WantMax>
void msvcrt_fminmaxf(Marshaler& m) {
    const float a = read_flt(m, 0), b = read_flt(m, 1);
    u32 a32, b32; std::memcpy(&a32, &a, 4); std::memcpy(&b32, &b, 4);
    const auto less = [a, b](u64, u64) { return a < b; };
    const u32 result = static_cast<u32>(minmax_finish(
        m, a32, b32, minmax_pick(a32, b32, kFloatFormat, WantMax, less), kFloatFormat));
    float value; std::memcpy(&value, &result, 4);
    push_flt(m, value);
}

// int _dsign(double) / _fdsign(float) -- non-zero when the sign bit is set
void msvcrt__dsign(Marshaler& m) {
    m.set_return(std::signbit(read_dbl(m, 0)) ? 0x8000u : 0u);
}
void msvcrt__fdsign(Marshaler& m) {
    m.set_return(std::signbit(read_flt(m, 0)) ? 0x8000u : 0u);
}

// double lgamma(double) / float lgammaf(float) / long double lgammal
// (UCRT math; long double is double). Special cases measured by
// tools/oracle_probe/crt_s6_missing_probe: poles (+-0 and the negative
// integers) return +inf with errno ERANGE; +-inf return +inf with errno
// untouched; a NaN comes back unchanged (payload kept). A finite result
// that overflows is +inf with ERANGE. Finite values come from the host
// libm: the UCRT's lgamma is not correctly rounded and its algorithm is
// not published, so results can differ from Windows in the last bits
// (measured: 5 of 23 double samples by 1 ULP, lgamma(-2.5) by 10 ULP; 3 of
// 23 float samples by 1 ULP). Recorded as an open fidelity gap.
int lgamma_special(double x, double& result) {
    if (std::isnan(x)) { result = x; return 0; }
    if (std::isinf(x)) { result = std::numeric_limits<double>::infinity(); return 0; }
    if (x == 0.0 || (x < 0.0 && std::trunc(x) == x)) {
        result = std::numeric_limits<double>::infinity();
        return kMathSing;
    }
    return -1;
}
void msvcrt_lgamma(Marshaler& m, CrtMathCtx& c) {
    const double x = read_dbl(m, 0);
    double r = 0.0;
    const int special = lgamma_special(x, r);
    if (special < 0) {
        r = std::lgamma(x);
        if (std::isinf(r)) c.set_math_errno(kMathOverflow);
    } else if (special != 0) {
        c.set_math_errno(special);
    }
    push_dbl(m, r);
}
void msvcrt_lgammaf(Marshaler& m, CrtMathCtx& c) {
    const float x = read_flt(m, 0);
    double special_result = 0.0;
    const int special = lgamma_special(static_cast<double>(x), special_result);
    float r = 0.0f;
    if (special < 0) {
        r = std::lgammaf(x);
        if (std::isinf(r)) c.set_math_errno(kMathOverflow);
    } else {
        r = std::isnan(x) ? x : static_cast<float>(special_result);
        if (special != 0) c.set_math_errno(special);
    }
    push_flt(m, r);
}

// x86 compiler helpers (msvcrt.dll exports them for x86 only), measured by
// tools/oracle_probe/crt_s6_missing_probe (x86 rows):
// _ftol / _ftol2: pop ST(0), truncate toward zero to __int64 in EDX:EAX;
// NaN, infinity and out-of-range give the integer indefinite
// 0x8000000000000000. The conversion is from the 80-bit value itself.
u64 ftol64(const cpu::Float80& v) {
    constexpr u64 kIndefinite = 0x8000000000000000ULL;
    const u32 exponent = v.exponent_sign & 0x7FFFu;
    const bool negative = (v.exponent_sign & 0x8000u) != 0;
    if (exponent == 0x7FFFu) return kIndefinite;
    if (v.mantissa == 0 || exponent < 16383u) return 0;
    const u32 e = exponent - 16383u;
    if (e > 63) return kIndefinite;
    const u64 magnitude = v.mantissa >> (63u - e);
    // 2^63 and above do not fit; -2^63 is the indefinite's own bit pattern.
    if (magnitude > 0x7FFFFFFFFFFFFFFFULL) return kIndefinite;
    return negative ? (~magnitude + 1) : magnitude;
}
void msvcrt__ftol(Marshaler& m) {
    if (!m.has_cpu()) return;
    const cpu::Float80 value = m.cpu()->fpu.get_st(0);
    (void)m.cpu()->fpu.pop();
    m.set_return_i64(ftol64(value));
}
// _ftol2_sse: pop ST(0) as a double, then CVTTSD2SI to a 32-bit int in
// EAX (0x80000000 when it does not fit or is NaN); EDX is left as it was.
void msvcrt__ftol2_sse(Marshaler& m) {
    if (!m.has_cpu()) return;
    const double value = m.cpu()->fpu.get_st(0).to_double();
    (void)m.cpu()->fpu.pop();
    u32 result = 0x80000000u;
    if (!std::isnan(value)) {
        const double t = std::trunc(value);
        if (t >= -2147483648.0 && t <= 2147483647.0) {
            result = static_cast<u32>(static_cast<i32>(t));
        }
    }
    m.cpu()->gpr.rax = (m.cpu()->gpr.rax & ~0xFFFFFFFFULL) | result;
}

// --- C99 family (crt_math_c99.cpp) -----------------------------------
// Arguments are read in ABI order: x64 takes the n-th argument from XMMn
// (floating point) or the n-th integer register; x86 cdecl pushes doubles
// as two slots. Results: integers in EAX / EDX:EAX / RAX, floating point
// in XMM0 (x64) or ST(0) (x86). The guest rounding mode and the flags the
// CRT would raise go through the guest MXCSR / FSW, never the host's.
void msvcrt_c99(Marshaler& m, const CrtMathCtx& c, const c99::Function* f) {
    if (!m.has_cpu()) return;
    auto& cpu = *m.cpu();
    const bool x64 = m.cpu_is_64bit();
    using c99::Arg;
    const Arg a = f->arg;
    const bool dbl = a == Arg::D || a == Arg::DD || a == Arg::DDP || a == Arg::LD ||
                     a == Arg::LLD || a == Arg::ID || a == Arg::DI || a == Arg::DDD;
    const int fp_count = (a == Arg::DD || a == Arg::FF || a == Arg::DDP || a == Arg::FFP) ? 2
                       : (a == Arg::DDD || a == Arg::FFF) ? 3
                       : a == Arg::S ? 0 : 1;
    u64 in[3] = {0, 0, 0};
    usize slot = 0;  // x86 stack slot after the floating-point arguments
    for (int i = 0; i < fp_count; ++i) {
        if (x64) {
            in[i] = dbl ? cpu.sse.xmm[i].u64_[0] : cpu.sse.xmm[i].u32_[0];
        } else if (dbl) {
            in[i] = (static_cast<u64>(static_cast<u32>(m.arg(slot + 1))) << 32) |
                    static_cast<u32>(m.arg(slot));
            slot += 2;
        } else {
            in[i] = static_cast<u32>(m.arg(slot++));
        }
    }
    const usize next = x64 ? static_cast<usize>(fp_count) : slot;
    GuestAddr quo = 0;
    if (a == Arg::DI || a == Arg::FI) in[1] = static_cast<u32>(m.arg(next));
    if (a == Arg::DDP || a == Arg::FFP) quo = m.arg_ptr(next);
    const c99::Env env{(cpu.sse.mxcsr >> 13) & 3u, cpu.fpu.control_word, x64};
    c99::Outcome o = c99::evaluate(*f, in, env);
    cpu.sse.mxcsr |= o.sse & 0x3Fu;
    if (!x64 && o.x87 != 0) cpu.fpu.record_exceptions(o.x87);
    if (o.aux_written && quo != 0) (void)m.write_u32(quo, static_cast<u32>(o.aux));
    const bool flt = c99::returns_float(a);
    const auto as_double = [&](u64 bits) {
        return flt ? static_cast<double>(std::bit_cast<float>(static_cast<u32>(bits)))
                   : std::bit_cast<double>(bits);
    };
    if (o.matherr != 0) {
        const double a1 = as_double(in[0]);
        const double a2 = fp_count > 1 ? as_double(in[1]) : 0.0;
        const double r = c.raise_math(m, o.matherr, o.matherr_name, a1, a2,
                                      as_double(o.bits));
        if (o.matherr == kMathDomain && !c99::returns_integer(a)) {
            o.bits = flt ? std::bit_cast<u32>(static_cast<float>(r)) : std::bit_cast<u64>(r);
        }
    } else if (o.err != 0) {
        c.mem.set_errno(o.err);
    }
    if (c99::returns_integer(a)) {
        if (a == Arg::LLD || a == Arg::LLF) m.set_return_i64(o.bits);
        else m.set_return(static_cast<u32>(o.bits));
        return;
    }
    if (x64) {
        cpu.sse.xmm[0].u64_[0] = flt ? static_cast<u32>(o.bits) : o.bits;
        cpu.sse.xmm[0].u64_[1] = 0;
        return;
    }
    cpu.fpu.push(o.ext ? cpu::Float80::from_extended(o.ext_mantissa, o.ext_sign_exp)
                       : cpu::Float80(as_double(o.bits)));
}

/// Every msvcrt math export except the C99 family, in registration order
/// (the thunk addresses follow it). No row has stdcall bytes: all are cdecl.
constexpr ExportRow<CrtMathCtx> kCrtMathExports[] = {
    row<CrtMathCtx, msvcrt_sin>("sin", 1, 0),
    row<CrtMathCtx, msvcrt_cos>("cos", 2, 0),
    row<CrtMathCtx, msvcrt_tan>("tan", 3, 0),
    row<CrtMathCtx, msvcrt_asin>("asin", 4, 0),
    row<CrtMathCtx, msvcrt_acos>("acos", 5, 0),
    row<CrtMathCtx, msvcrt_atan>("atan", 6, 0),
    row<CrtMathCtx, msvcrt_cosh>("cosh", 0, 0),
    row<CrtMathCtx, msvcrt_sinh>("sinh", 0, 0),
    row<CrtMathCtx, msvcrt_tanh>("tanh", 0, 0),
    row<CrtMathCtx, msvcrt_div>("div", 0, 0),
    row<CrtMathCtx, msvcrt_ldiv>("ldiv", 0, 0),
    row<CrtMathCtx, msvcrt_atan2>("atan2", 7, 0),
    row<CrtMathCtx, msvcrt_sqrt>("sqrt", 8, 0),
    row<CrtMathCtx, msvcrt_pow>("pow", 9, 0),
    row<CrtMathCtx, msvcrt_exp>("exp", 10, 0),
    row<CrtMathCtx, msvcrt_log>("log", 11, 0),
    row<CrtMathCtx, msvcrt_log10>("log10", 12, 0),
    row<CrtMathCtx, msvcrt_ldexp>("ldexp", 13, 0),
    row<CrtMathCtx, msvcrt_frexp>("frexp", 14, 0),
    row<CrtMathCtx, msvcrt_floor>("floor", 15, 0),
    row<CrtMathCtx, msvcrt_ceil>("ceil", 16, 0),
    row<CrtMathCtx, msvcrt_fmod>("fmod", 17, 0),
    row<CrtMathCtx, msvcrt_modf>("modf", 18, 0),
    row<CrtMathCtx, msvcrt_fabs>("fabs", 19, 0),
    row<CrtMathCtx, msvcrt__hypot>("_hypot", 20, 0),
    row<CrtMathCtx, msvcrt__copysign>("_copysign", 21, 0),
    row<CrtMathCtx, msvcrt__isnan>("_isnan", 22, 0),
    row<CrtMathCtx, msvcrt__finite>("_finite", 23, 0),
    row<CrtMathCtx, msvcrt__fpclass>("_fpclass", 0, 0),
    row<CrtMathCtx, msvcrt_sinf>("sinf", 24, 0),
    row<CrtMathCtx, msvcrt_cosf>("cosf", 25, 0),
    row<CrtMathCtx, msvcrt_sqrtf>("sqrtf", 26, 0),
    row<CrtMathCtx, msvcrt_powf>("powf", 27, 0),
    row<CrtMathCtx, msvcrt_fabsf>("fabsf", 28, 0),
    row<CrtMathCtx, msvcrt_floorf>("floorf", 29, 0),
    row<CrtMathCtx, msvcrt_ceilf>("ceilf", 30, 0),
    row<CrtMathCtx, msvcrt___setusermatherr>("__setusermatherr", 0, 0),
    row<CrtMathCtx, msvcrt__CIacos>("_CIacos", 0, 0),
    row<CrtMathCtx, msvcrt__CIpow>("_CIpow", 0, 0),
    row<CrtMathCtx, msvcrt_CI_unary<ci_cosh>>("_CIcosh", 0, 0),
    row<CrtMathCtx, msvcrt_CI_unary<ci_sinh>>("_CIsinh", 0, 0),
    row<CrtMathCtx, msvcrt_CI_unary<ci_tanh>>("_CItanh", 0, 0),
    row<CrtMathCtx, msvcrt_CI_unary<ci_log>>("_CIlog", 0, 0),
    row<CrtMathCtx, msvcrt_CI_unary<ci_sin>>("_CIsin", 0, 0),
    row<CrtMathCtx, msvcrt_CI_unary<ci_cos>>("_CIcos", 0, 0),
    row<CrtMathCtx, msvcrt_CI_unary<ci_sqrt>>("_CIsqrt", 0, 0),
    row<CrtMathCtx, msvcrt_CI_unary<ci_log10>>("_CIlog10", 0, 0),
    row<CrtMathCtx, msvcrt_CI_unary<ci_atan>>("_CIatan", 0, 0),
    row<CrtMathCtx, msvcrt_CI_unary<ci_exp>>("_CIexp", 0, 0),
    row<CrtMathCtx, msvcrt_CI_unary<ci_tan>>("_CItan", 0, 0),
    row<CrtMathCtx, msvcrt_CI_unary<ci_asin>>("_CIasin", 0, 0),
    row<CrtMathCtx, msvcrt_CI_binary<ci_atan2>>("_CIatan2", 0, 0),
    row<CrtMathCtx, msvcrt_CI_binary<ci_fmod>>("_CIfmod", 0, 0),
    row<CrtMathCtx, msvcrt_float_unary<flt_logbf>>("logbf", 0, 0),
    row<CrtMathCtx, msvcrt_float_unary<flt_truncf>>("truncf", 0, 0),
    row<CrtMathCtx, msvcrt_float_unary<flt_sinhf>>("sinhf", 0, 0),
    row<CrtMathCtx, msvcrt_float_unary<flt_coshf>>("coshf", 0, 0),
    row<CrtMathCtx, msvcrt_float_unary<flt_tanhf>>("tanhf", 0, 0),
    row<CrtMathCtx, msvcrt_float_unary<flt_tanf>>("tanf", 0, 0),
    row<CrtMathCtx, msvcrt_float_unary<flt_atanf>>("atanf", 0, 0),
    row<CrtMathCtx, msvcrt_float_unary<flt_cbrtf>>("cbrtf", 0, 0),
    row<CrtMathCtx, msvcrt_float_unary<flt_roundf>>("roundf", 0, 0),
    row<CrtMathCtx, msvcrt_float_unary<flt_log1pf>>("log1pf", 0, 0),
    row<CrtMathCtx, msvcrt_float_unary<flt_asinhf>>("asinhf", 0, 0),
    row<CrtMathCtx, msvcrt_logf>("logf", 0, 0),
    row<CrtMathCtx, msvcrt_log10f>("log10f", 0, 0),
    row<CrtMathCtx, msvcrt_asinf>("asinf", 0, 0),
    row<CrtMathCtx, msvcrt_acosf>("acosf", 0, 0),
    row<CrtMathCtx, msvcrt_expf>("expf", 0, 0),
    row<CrtMathCtx, msvcrt_expm1f>("expm1f", 0, 0),
    row<CrtMathCtx, msvcrt_exp2f>("exp2f", 0, 0),
    row<CrtMathCtx, msvcrt_acoshf>("acoshf", 0, 0),
    row<CrtMathCtx, msvcrt_atanhf>("atanhf", 0, 0),
    row<CrtMathCtx, msvcrt_nextafterf>("nextafterf", 0, 0),
    row<CrtMathCtx, msvcrt_nextafterf>("_nextafterf", 0, 0),
    row<CrtMathCtx, msvcrt_float_binary<flt2_fmodf>>("fmodf", 0, 0),
    row<CrtMathCtx, msvcrt_float_binary<flt2_atan2f>>("atan2f", 0, 0),
    row<CrtMathCtx, msvcrt_float_binary<flt2_hypotf>>("hypotf", 0, 0),
    row<CrtMathCtx, msvcrt_float_binary<flt2_fdimf>>("fdimf", 0, 0),
    row<CrtMathCtx, msvcrt_modff>("modff", 0, 0),
    row<CrtMathCtx, msvcrt_sse_unary<sse_acos>>("_libm_sse2_acos_precise", 0, 0),
    row<CrtMathCtx, msvcrt_sse_unary<sse_asin>>("_libm_sse2_asin_precise", 0, 0),
    row<CrtMathCtx, msvcrt_sse_unary<sse_atan>>("_libm_sse2_atan_precise", 0, 0),
    row<CrtMathCtx, msvcrt_sse_unary<sse_cos>>("_libm_sse2_cos_precise", 0, 0),
    row<CrtMathCtx, msvcrt_sse_unary<sse_sin>>("_libm_sse2_sin_precise", 0, 0),
    row<CrtMathCtx, msvcrt_sse_unary<sse_tan>>("_libm_sse2_tan_precise", 0, 0),
    row<CrtMathCtx, msvcrt_sse_unary<sse_exp>>("_libm_sse2_exp_precise", 0, 0),
    row<CrtMathCtx, msvcrt_sse_unary<sse_log>>("_libm_sse2_log_precise", 0, 0),
    row<CrtMathCtx, msvcrt_sse_unary<sse_log10>>("_libm_sse2_log10_precise", 0, 0),
    row<CrtMathCtx, msvcrt_sse_unary<sse_sqrt>>("_libm_sse2_sqrt_precise", 0, 0),
    row<CrtMathCtx, msvcrt__libm_sse2_pow_precise>("_libm_sse2_pow_precise", 0, 0),
    row<CrtMathCtx, msvcrt_acosh>("acosh", 0, 0),
    row<CrtMathCtx, msvcrt_asinh>("asinh", 0, 0),
    row<CrtMathCtx, msvcrt_atanh>("atanh", 0, 0),
    row<CrtMathCtx, msvcrt_cbrt>("cbrt", 0, 0),
    row<CrtMathCtx, msvcrt_expm1>("expm1", 0, 0),
    row<CrtMathCtx, msvcrt_log1p>("log1p", 0, 0),
    row<CrtMathCtx, msvcrt_log2>("log2", 0, 0),
    row<CrtMathCtx, msvcrt_exp2>("exp2", 0, 0),
    row<CrtMathCtx, msvcrt_round>("round", 0, 0),
    row<CrtMathCtx, msvcrt_nan>("nan", 0, 0),
    row<CrtMathCtx, msvcrt_nanf>("nanf", 0, 0),
    row<CrtMathCtx, msvcrt_trunc>("trunc", 0, 0),
    row<CrtMathCtx, msvcrt_copysign>("copysign", 0, 0),
    row<CrtMathCtx, msvcrt_nextafter>("nextafter", 0, 0),
    row<CrtMathCtx, msvcrt_nextafter>("_nextafter", 0, 0),
    row<CrtMathCtx, msvcrt_nextafter>("nextafterl", 0, 0),
    row<CrtMathCtx, msvcrt_nextafter>("nexttoward", 0, 0),
    row<CrtMathCtx, msvcrt_nextafter>("nexttowardl", 0, 0),
    row<CrtMathCtx, msvcrt_nexttowardf>("nexttowardf", 0, 0),
    row<CrtMathCtx, msvcrt_hypot>("hypot", 0, 0),
    row<CrtMathCtx, msvcrt_remainder>("remainder", 0, 0),
    row<CrtMathCtx, msvcrt_log2f>("log2f", 0, 0),
    row<CrtMathCtx, msvcrt_copysignf>("copysignf", 0, 0),
    row<CrtMathCtx, msvcrt__dclass>("_dclass", 0, 0),
    row<CrtMathCtx, msvcrt__ldclass>("_ldclass", 0, 0),
    row<CrtMathCtx, msvcrt__fdclass>("_fdclass", 0, 0),
    row<CrtMathCtx, msvcrt__dtest>("_dtest", 0, 0),
    row<CrtMathCtx, msvcrt__dtest>("_ldtest", 0, 0),
    row<CrtMathCtx, msvcrt__fdtest>("_fdtest", 0, 0),
    row<CrtMathCtx, msvcrt__dpcomp>("_dpcomp", 0, 0),
    row<CrtMathCtx, msvcrt__dpcomp>("_ldpcomp", 0, 0),
    row<CrtMathCtx, msvcrt_fmax>("fmax", 0, 0),
    row<CrtMathCtx, msvcrt_fminmax<false>>("fmin", 0, 0),
    row<CrtMathCtx, msvcrt_fminmax<false>>("fminl", 0, 0),
    row<CrtMathCtx, msvcrt_fminmax<true>>("fmaxl", 0, 0),
    row<CrtMathCtx, msvcrt_fminmaxf<false>>("fminf", 0, 0),
    row<CrtMathCtx, msvcrt_fminmaxf<true>>("fmaxf", 0, 0),
    row<CrtMathCtx, msvcrt__dsign>("_dsign", 0, 0),
    row<CrtMathCtx, msvcrt__dsign>("_ldsign", 0, 0),
    row<CrtMathCtx, msvcrt__fdsign>("_fdsign", 0, 0),
    row<CrtMathCtx, msvcrt_lgamma>("lgamma", 0, 0),
    row<CrtMathCtx, msvcrt_lgamma>("lgammal", 0, 0),
    row<CrtMathCtx, msvcrt_lgammaf>("lgammaf", 0, 0),
    row<CrtMathCtx, msvcrt__ftol>("_ftol", 0, 0),
    row<CrtMathCtx, msvcrt__ftol>("_ftol2", 0, 0),
    row<CrtMathCtx, msvcrt__ftol2_sse>("_ftol2_sse", 0, 0),
};

} // namespace

DllExports create_crt_math_thunks(CrtMathManager& mgr, CrtMemoryManager& mem) {
    DllExports exports;

    append_rows(exports, kCrtMathExports,
                std::make_shared<CrtMathCtx>(CrtMathCtx{mgr, mem}));

    // The C99 family is a runtime list (c99::functions()), so it stays a
    // loop: one entry per function, each bound to its table record.
    for (const c99::Function& fn : c99::functions()) {
        exports.entries.push_back({fn.name, 0, [c = CrtMathCtx{mgr, mem}, f = &fn](Marshaler& m) {
            msvcrt_c99(m, c, f);
        }});
    }

    // L3-K in-chain class (winapi/core/host_in_chain.hpp). Every export above
    // computes and returns -- no wait, no raise, no control transfer -- and
    // the only guest code any of them can run is the user `_matherr`
    // installed with __setusermatherr, called through run_guest_callback
    // (raise_math, CrtMemoryManager::call_guest; Learn, _matherr: the math
    // routines call it when they detect an error). That is AGuestCallback.
    for (ExportEntry& entry : exports.entries) {
        if (entry.direct.fn == nullptr) {
            entry.in_chain = InChainClass::AGuestCallback;
        }
    }

    return exports;
}

// lldiv_t lldiv(long long numer, long long denom) (Learn div family):
// truncating quotient and remainder (crt_misc_gimp_probe: -7/2 = -3 r -1,
// 7/-2 = -3 r 1). lldiv_t is 16 bytes, so both ABIs return it through a
// hidden pointer passed first (x64 RCX; x86 the first stack slot, the
// 64-bit operands in two slots each) and return that pointer.
void add_crt_lldiv_export(DllExports& exports) {
    exports.entries.push_back({"lldiv", 0, [](Marshaler& m) {
        const bool x64 = m.cpu_is_64bit();
        const GuestAddr out = x64 ? m.arg_ptr(0) : m.arg32(0);
        const auto slot64 = [&](usize i) {
            return static_cast<i64>(static_cast<u64>(m.arg32(i)) | (static_cast<u64>(m.arg32(i + 1)) << 32));
        };
        const i64 numer = x64 ? static_cast<i64>(m.arg(1)) : slot64(1);
        const i64 denom = x64 ? static_cast<i64>(m.arg(2)) : slot64(3);
        if (denom == 0 || (denom == -1 && numer == INT64_MIN)) {
            // The divide instruction faults on Windows (#DE):
            // STATUS_INTEGER_DIVIDE_BY_ZERO / STATUS_INTEGER_OVERFLOW.
            if (auto* cpu = m.cpu()) {
                cpu->pending_raise.active = true;
                cpu->pending_raise.from_helper = false;
                cpu->pending_raise.code = denom == 0 ? 0xC0000094u : 0xC0000095u;
                cpu->pending_raise.flags = 0;
                cpu->pending_raise.num_args = 0;
            }
            return;
        }
        (void)m.write_u64(out, static_cast<u64>(numer / denom));
        (void)m.write_u64(out + 8, static_cast<u64>(numer % denom));
        m.set_return(out);
    }, 0});
}

} // namespace vitreo::winapi::msvcrt
