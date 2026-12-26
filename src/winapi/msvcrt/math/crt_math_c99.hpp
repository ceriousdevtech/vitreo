/// @file crt_math_c99.hpp
/// @brief The C99 <math.h> family msvcrt.dll / ucrtbase.dll export beyond the
///        classic CRT set: rint / nearbyint / lrint / llrint, lround / llround,
///        roundl / truncl, logb / ilogb, remainder / remquo, copysignl, fdim,
///        scalbn / scalbln, fma, erf / erfc, tgamma, the long-double aliases of
///        acosh / asinh / atanh / cbrt / exp2 / expm1 / log1p / log2, nanl and
///        _hypotf.
///
/// Contract: Learn (each function's page; long double is double on MSVC) with
/// every behaviour the pages leave open measured on Windows 10.0.26200 by
/// tests/winapi/msvcrt/oracle/crt_m1b_probe.c (x86 and x64, msvcrt.dll and
/// ucrtbase.dll; expected rows in crt_m1b_probe{32,64}.expected). The pure
/// computation lives here so the thunks and the oracle test share it.
#pragma once

#include <vitreo/common.hpp>

#include <span>
#include <string_view>

namespace vitreo::winapi::c99 {

/// Argument / return shape, in the order the ABI passes them.
enum class Arg : u8 {
    D,    ///< double f(double)
    F,    ///< float f(float)
    DD,   ///< double f(double, double)
    FF,   ///< float f(float, float)
    DDP,  ///< double f(double, double, int*)
    FFP,  ///< float f(float, float, int*)
    LD,   ///< long f(double)
    LF,   ///< long f(float)
    LLD,  ///< long long f(double)
    LLF,  ///< long long f(float)
    ID,   ///< int f(double)
    IF,   ///< int f(float)
    DI,   ///< double f(double, int / long)
    FI,   ///< float f(float, int / long)
    DDD,  ///< double f(double, double, double)
    FFF,  ///< float f(float, float, float)
    S,    ///< double f(const char*)
};

/// The error the CRT's error path reports. On x86 that path also records the
/// matching x87 exception flags (measured): domain IE, pole ZE, overflow
/// OE|PE, underflow UE|PE.
enum class ErrClass : u8 { None, Domain, Pole, Overflow, Underflow };

/// The caller's floating-point environment.
struct Env {
    u32 sse_rc = 0;      ///< MXCSR.RC (bits 14:13)
    u16 fcw = 0x027F;    ///< x87 control word (x86 only)
    bool x64 = true;
};

struct Outcome {
    u64 bits = 0;              ///< double / float (low 32) / integer result
    bool ext = false;          ///< x86: the result is the 80-bit value below
    u64 ext_mantissa = 0;
    u16 ext_sign_exp = 0;
    u32 sse = 0;               ///< MXCSR exception flags raised (bits 0-5)
    u16 x87 = 0;               ///< x87 FSW exception flags raised (x86)
    u32 err = 0;               ///< errno to store (0 = untouched)
    ErrClass cls = ErrClass::None;
    int matherr = 0;           ///< _matherr type to report (0 = none)
    const char* matherr_name = nullptr;
    bool aux_written = false;  ///< remquo's int* output
    /// x86: the error path records the error class's x87 flags (cleared for
    /// the exports measured not to).
    bool x87_error_flags = true;
    i32 aux = 0;
};

struct Function {
    const char* name;
    Arg arg;
    /// True when every output is bit-exact against Windows on both ABIs.
    /// False marks the transcendentals, whose finite results come from the
    /// host libm (UCRT's algorithms are unpublished and not correctly rounded,
    /// so last-bit differences remain; see crt_math_c99.cpp).
    bool exact;
    /// in: raw argument bits in ABI order (double 64, float 32, int 32,
    /// string arguments are not inspected).
    Outcome (*compute)(const u64* in, const Env& env);
};

[[nodiscard]] std::span<const Function> functions() noexcept;
[[nodiscard]] const Function* find(std::string_view name) noexcept;

/// The export's full outcome for @p env, including the x86 epilogue rules.
[[nodiscard]] Outcome evaluate(const Function& fn, const u64* in, const Env& env);

/// True for the integer-returning shapes (long / long long / int).
[[nodiscard]] bool returns_integer(Arg arg) noexcept;
/// True for the float-returning shapes.
[[nodiscard]] bool returns_float(Arg arg) noexcept;

}  // namespace vitreo::winapi::c99
