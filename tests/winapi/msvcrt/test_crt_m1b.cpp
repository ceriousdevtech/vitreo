/// @file test_crt_m1b.cpp
/// @brief The C99 <math.h> family (rint / nearbyint / lrint / llrint /
///        lround / llround / roundl / truncl / logb / ilogb / remainder /
///        remquo / copysignl / fdim / scalbn / scalbln / fma / erf / erfc /
///        tgamma / the long-double aliases / nanl / _hypotf) against
///        real-Windows msvcrt.dll AND ucrtbase.dll outputs, both ABIs, every
///        rounding mode. Expected values: oracle/crt_m1b_probe.c run on
///        winoracle (crt_m1b_oracle.inc is generated from its output).
///
/// Comparison policy (the reasons are in crt_math_c99.cpp):
///  - c99::Function::exact rows: every field bit-exact -- result (x86: the
///    full 80-bit ST(0)), remquo's quotient, errno, FSW and MXCSR flags and
///    the _matherr call.
///  - Transcendental rows (exact == false), round-to-nearest only: result
///    within 2 ULP of Windows when both are finite, non-zero and of one sign,
///    otherwise bit-exact; errno, _matherr and the IE/ZE/OE flags exact.
///    Directed rounding modes and x86 non-default x87 control words run
///    UCRT code paths whose results Vitreo does not model; those rows, the
///    flags of x86 _hypotf under a non-default x87 control word, and the
///    three x86 rows in kKnownDeviations are skipped, and counted.

#include <gtest/gtest.h>
#include <vitreo/common.hpp>
#include "core/cpu/state/cpu_state.hpp"
#include "core/memory/guest_memory.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/msvcrt/math/crt_math.hpp"
#include "winapi/msvcrt/math/crt_math_c99.hpp"
#include "winapi/msvcrt/memory/crt_memory.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <string>

using namespace vitreo;
using namespace vitreo::winapi;

namespace {
#include "crt_m1b_oracle.inc"

constexpr GuestAddr kBase = 0x10000;
constexpr GuestAddr kStack = 0x18000;
constexpr GuestAddr kQuo = 0x11000;
constexpr GuestAddr kString = 0x11100;
constexpr GuestAddr kMatherr = 0x4321;
constexpr u32 kUntouched = 0x5e5e5e5eu;

struct Harness {
    GuestMemory memory;
    CrtMemoryManager crt{memory, 0x20000000, 0x10000};
    CrtMathManager math;
    DllExports exports;
    cpu::CpuState cpu;
    Marshaler m{memory};
    bool x64;
    int matherr_type = 0;
    std::string matherr_name;

    explicit Harness(bool is64) : x64(is64) {
        EXPECT_TRUE(memory.map_region(kBase, 0x10000, MemoryProtection::ReadWrite).is_ok());
        exports = create_crt_math_thunks(math, crt);
        if (x64) cpu.init_long_mode(); else cpu.init_protected_mode();
        cpu.set_sp(kStack);
        m.attach_cpu(cpu);
        (void)math.exchange_user_matherr(kMatherr);
        crt.set_guest_caller([this](GuestAddr fn, const u64* args, usize count) -> u64 {
            EXPECT_EQ(fn, kMatherr);
            EXPECT_EQ(count, 1u);
            const GuestAddr e = static_cast<GuestAddr>(args[0]);
            matherr_type = static_cast<int>(memory.read_u32(e).value());
            const GuestAddr name = x64 ? static_cast<GuestAddr>(memory.read_u64(e + 8).value())
                                       : memory.read_u32(e + 4).value();
            matherr_name.clear();
            for (u32 i = 0; i < 32; ++i) {
                const u8 c = memory.read_u8(name + i).value();
                if (c == 0) break;
                matherr_name.push_back(static_cast<char>(c));
            }
            return 0;  // as the probe's handler: errno is then set as usual
        });
    }

    const ExportEntry* find(const char* name) const {
        auto it = std::find_if(exports.entries.begin(), exports.entries.end(),
                               [name](const ExportEntry& e) { return e.name == name; });
        return it == exports.entries.end() ? nullptr : &*it;
    }
};

struct Known { u32 bits; const char* fn; u32 mode; u64 a0; };
// x86 rows whose Windows behaviour comes from an x87 code path inside UCRT
// that Vitreo does not model (see crt_math_c99.cpp):
//   exp2l(-1075): ERANGE on x86 (x64: +0, no errno).
//   exp2l(sNaN): IE lands in the FSW, not MXCSR.
//   expm1l(710): the overflow is computed on the x87 (FSW OE|PE, MXCSR PE).
constexpr Known kKnownDeviations[] = {
    {32, "exp2l", 0, 0xc090cc0000000000ull},
    {32, "exp2l", 0, 0x7ff0000000000001ull},
    {32, "expm1l", 0, 0x4086300000000000ull},
};

double value_of(u64 bits, bool flt) {
    return flt ? static_cast<double>(std::bit_cast<float>(static_cast<u32>(bits)))
               : std::bit_cast<double>(bits);
}

double ext_value(u64 mantissa, u16 se) {
    if ((se & 0x7FFF) == 0x7FFF) return std::numeric_limits<double>::quiet_NaN();
    const double v = std::ldexp(static_cast<double>(mantissa), (se & 0x7FFF) - 16383 - 63);
    return (se & 0x8000) ? -v : v;
}

/// |a - b| within @p n units in the last place of @p want's format.
bool within_ulps(double want, double got, bool flt, int n) {
    if (!std::isfinite(want) || !std::isfinite(got) || want == 0.0 || got == 0.0 ||
        std::signbit(want) != std::signbit(got)) {
        return false;
    }
    const int mant = flt ? 23 : 52;
    const int min_exp = flt ? -149 : -1074;
    const double ulp = std::ldexp(1.0, std::max(std::ilogb(want) - mant, min_exp));
    return std::fabs(want - got) <= n * ulp;
}

void run_width(bool x64, const M1bRow* rows, usize count) {
    Harness h(x64);
    for (u32 i = 0; i < std::size(kM1bNanlArgs); ++i) {
        const usize len = std::strlen(kM1bNanlArgs[i]);
        for (usize j = 0; j <= len; ++j) {
            ASSERT_TRUE(h.memory.write_u8(kString + 0x40 * i + static_cast<GuestAddr>(j),
                                          static_cast<u8>(kM1bNanlArgs[i][j])).is_ok());
        }
    }
    usize checked = 0, skipped_mode = 0, skipped_known = 0;
    for (usize r = 0; r < count; ++r) {
        const M1bRow& row = rows[r];
        const char* name = kM1bNames[row.fn];
        const c99::Function* fn = c99::find(name);
        ASSERT_NE(fn, nullptr) << name;
        const u32 x87_rc = row.mode < 4 ? row.mode : row.mode == 4 ? 1 : row.mode == 5 ? 3 : 0;
        const u32 sse_rc = row.mode < 4 ? row.mode : row.mode == 6 ? 1 : row.mode == 7 ? 3 : 0;
        const bool x87_nondefault = !x64 && x87_rc != 0;
        if (!fn->exact && (sse_rc != 0 || x87_nondefault)) { ++skipped_mode; continue; }
        bool known = false;
        for (const Known& k : kKnownDeviations) {
            known |= k.bits == (x64 ? 64u : 32u) && std::strcmp(k.fn, name) == 0 &&
                     k.mode == row.mode && k.a0 == row.a0;
        }
        if (known) { ++skipped_known; continue; }
        const bool hypotf_x87 = std::strcmp(name, "_hypotf") == 0 && x87_nondefault;
        const bool approx = !fn->exact || hypotf_x87;
        SCOPED_TRACE(std::string(x64 ? "x64 " : "x86 ") + name + " dll " + std::to_string(row.dll) +
                     " mode " + std::to_string(row.mode) + " args " + std::to_string(row.a0) +
                     "," + std::to_string(row.a1) + "," + std::to_string(row.a2));
        const ExportEntry* e = h.find(name);
        ASSERT_NE(e, nullptr) << name;

        // Environment: the probe installed FCW = 0x027F | RC << 10 and
        // MXCSR = 0x1F80 | RC << 13 with every flag clear.
        h.cpu.fpu.control_word = static_cast<u16>(0x027F | (x87_rc << 10));
        h.cpu.fpu.status_word = 0;
        h.cpu.fpu.tag_word = 0xFFFF;
        h.cpu.sse.mxcsr = 0x1F80u | (sse_rc << 13);
        h.crt.set_errno(0x1234);
        h.matherr_type = 0;
        h.matherr_name = "-";
        ASSERT_TRUE(h.memory.write_u32(kQuo, kUntouched).is_ok());

        using c99::Arg;
        const Arg a = fn->arg;
        const bool dbl = a == Arg::D || a == Arg::DD || a == Arg::DDP || a == Arg::LD ||
                         a == Arg::LLD || a == Arg::ID || a == Arg::DI || a == Arg::DDD;
        const int nfp = (a == Arg::DD || a == Arg::FF || a == Arg::DDP || a == Arg::FFP) ? 2
                      : (a == Arg::DDD || a == Arg::FFF) ? 3 : a == Arg::S ? 0 : 1;
        const u64 in[3] = {row.a0, row.a1, row.a2};
        const GuestAddr str = kString + 0x40 * static_cast<GuestAddr>(row.a0);
        if (x64) {
            for (int i = 0; i < 3; ++i) h.cpu.sse.xmm[i].u64_[0] = in[i];
            h.cpu.gpr.rcx = a == Arg::S ? str : in[0];
            h.cpu.gpr.rdx = in[1];
            h.cpu.gpr.r8 = (a == Arg::DDP || a == Arg::FFP) ? kQuo : in[2];
        } else {
            u32 slot = 0;
            const auto push = [&](u32 v) {
                ASSERT_TRUE(h.memory.write_u32(kStack + 4 + 4 * slot++, v).is_ok());
            };
            if (a == Arg::S) push(static_cast<u32>(str));
            for (int i = 0; i < nfp; ++i) {
                push(static_cast<u32>(in[i]));
                if (dbl) push(static_cast<u32>(in[i] >> 32));
            }
            if (a == Arg::DI || a == Arg::FI) push(static_cast<u32>(row.a1));
            if (a == Arg::DDP || a == Arg::FFP) push(static_cast<u32>(kQuo));
        }
        h.cpu.gpr.rax = 0xDEADBEEFDEADBEEFull;
        h.cpu.gpr.rdx = x64 ? h.cpu.gpr.rdx : 0xDEADBEEFDEADBEEFull;
        e->handler(h.m);
        ++checked;

        // Result.
        const bool flt = c99::returns_float(a);
        if (c99::returns_integer(a)) {
            const bool wide = a == Arg::LLD || a == Arg::LLF;
            u64 got = h.cpu.gpr.rax & 0xFFFFFFFFull;
            if (wide) got = x64 ? h.cpu.gpr.rax : ((h.cpu.gpr.rdx & 0xFFFFFFFFull) << 32) | got;
            EXPECT_EQ(got, row.res);
        } else if (x64) {
            const u64 got = flt ? h.cpu.sse.xmm[0].u32_[0] : h.cpu.sse.xmm[0].u64_[0];
            if (!(approx && within_ulps(value_of(row.res, flt), value_of(got, flt), flt, 2))) {
                EXPECT_EQ(got, row.res);
            }
        } else {
            const cpu::Float80 st0 = h.cpu.fpu.pop();
            if (!(approx && within_ulps(ext_value(row.res, row.res_se),
                                        ext_value(st0.mantissa, st0.exponent_sign), flt, 2))) {
                EXPECT_EQ(st0.mantissa, row.res);
                EXPECT_EQ(st0.exponent_sign, row.res_se);
            }
        }
        const bool has_quo = a == Arg::DDP || a == Arg::FFP;
        EXPECT_EQ(has_quo ? h.memory.read_u32(kQuo).value() : 0u, row.aux);
        EXPECT_EQ(h.crt.get_errno(), row.err);
        EXPECT_EQ(h.matherr_type, row.mtype);
        EXPECT_EQ(h.matherr_name, kM1bMatherrNames[row.mname]);
        const u32 fsw = h.cpu.fpu.status_word & 0x3Fu, mx = h.cpu.sse.mxcsr & 0x3Fu;
        if (hypotf_x87) continue;
        const u32 mask = approx ? 0x0Du : 0x3Fu;  // IE ZE OE for the transcendentals
        EXPECT_EQ(fsw & mask, row.fsw & mask);
        EXPECT_EQ(mx & mask, row.mx & mask);
    }
    EXPECT_GT(checked, count / 2);
    EXPECT_EQ(skipped_known, x64 ? 0u : std::size(kKnownDeviations));
    ::testing::Test::RecordProperty(x64 ? "x64_checked" : "x86_checked", static_cast<int>(checked));
    ::testing::Test::RecordProperty(x64 ? "x64_skipped_modes" : "x86_skipped_modes", static_cast<int>(skipped_mode));
}

}  // namespace

TEST(CrtM1bTest, C99MathMatchesWindowsX86) {
    run_width(false, kM1bRows32, std::size(kM1bRows32));
}

TEST(CrtM1bTest, C99MathMatchesWindowsX64) {
    run_width(true, kM1bRows64, std::size(kM1bRows64));
}

// Every name the probe found exported by either DLL at either width is
// implemented, and the probe's export rows agree with the census of the real
// export tables (asserted by gen_crt_m1b_oracle.py). frexpf is exported by
// neither DLL at either width, so Vitreo does not register it.
TEST(CrtM1bTest, ImplementedForEveryWindowsExport) {
    Harness h(true);
    for (const M1bExport& e : kM1bExports) {
        SCOPED_TRACE(std::string(e.name) + " " + std::to_string(e.bits) + " dll " + std::to_string(e.dll));
        if (e.exported) {
            EXPECT_NE(h.find(e.name), nullptr);
            EXPECT_NE(c99::find(e.name), nullptr);
        } else {
            // msvcrt.dll lacks the family (it has only x64 _hypotf); ucrtbase
            // lacks only frexpf.
            EXPECT_TRUE(e.dll == 0 || std::strcmp(e.name, "frexpf") == 0);
        }
    }
    EXPECT_EQ(h.find("frexpf"), nullptr);
}
