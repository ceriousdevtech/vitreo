// Executes fxc bytecode from the ALU comparison with Windows on Metal and
// compares with the same shaders on Windows (WARP).
//
// The shaders are fxc's (and, for opcodes fxc never emits, fxc output patched
// by tools/oracle_probe/d3d11_a09a_dxbc_patch.py and checked with fxc
// /dumpbin); a09a_alu_oracle.h holds them, the input words and WARP's output
// (tools/oracle_probe/d3d11_a09a_gen_test_header.py). Each runs under the math
// mode production picks for it (d3d11_shader_translate.cpp
// math_mode_for_dxbc), which for fxc's default refactoringAllowed is Metal's
// Relaxed -- the mode that folded fxc's isnan() (`ne x, x`) to false.

#include <gtest/gtest.h>

#include "graphics/contracts/backend_device.hpp"
#include "graphics/metal/metal_device.hpp"
#include "graphics/shaders/dxbc_parser.hpp"
#include "graphics/shaders/dxbc_to_spirv.hpp"
#include "graphics/shaders/spirv_to_msl.hpp"
#include "a09a_alu_oracle.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <limits>
#include <string>
#include <string_view>
#include <vector>
#include <cmath>
#include <numbers>

using namespace vitreo;
using namespace vitreo::graphics;

namespace {

bool is_nan32(std::uint32_t u) {
    return (u & 0x7F800000u) == 0x7F800000u && (u & 0x007FFFFFu) != 0u;
}

bool is_half_nan(std::uint32_t u) {
    return (u >> 16) == 0u && (u & 0x7C00u) == 0x7C00u && (u & 0x3FFu) != 0u;
}

float as_float(std::uint32_t u) {
    float f = 0.0f;
    std::memcpy(&f, &u, sizeof(f));
    return f;
}

// Distance in units in the last place between two finite floats of the same
// sign (the correctly rounded WARP result is the reference).
std::uint32_t ulp_distance(std::uint32_t a, std::uint32_t b) {
    return a > b ? a - b : b - a;
}

const A09aOracleShader& shader(const char* name) {
    for (const auto& entry : a09a_oracle_shaders) {
        if (std::string(entry.name) == name) return entry;
    }
    ADD_FAILURE() << "no oracle shader " << name;
    return a09a_oracle_shaders[0];
}

// Clear refactoringAllowed (bit 11 of dcl_globalFlags, 106): the program as
// fxc /Gis would let a driver compile it.
void forbid_refactoring(DxbcContainer& container) {
    for (std::size_t at = 8; at + 4 <= container.bytecode.size();) {
        std::uint32_t token = 0;
        std::memcpy(&token, container.bytecode.data() + at, 4);
        const std::uint32_t opcode = token & 0x7FFu;
        std::uint32_t length = (token >> 24) & 0x7Fu;
        if (opcode == 53u && at + 8 <= container.bytecode.size()) {
            std::memcpy(&length, container.bytecode.data() + at + 4, 4);
        }
        if (opcode == 106u) {
            token &= ~(1u << 11);
            std::memcpy(container.bytecode.data() + at, &token, 4);
        }
        if (length == 0u) break;
        at += std::size_t{length} * 4u;
    }
    EXPECT_TRUE(dxbc_math_contract(container).requires_safe_math());
}

// Translate, compile under the production math mode, dispatch with the input
// words at t0 and a 0xCD-filled u0, and return the u0 words. `safe`: as a
// program without refactoringAllowed.
std::vector<std::uint32_t> run(const A09aOracleShader& entry, bool safe = false,
                              bool bounded_sine = false) {
    auto& device = MetalDevice::instance();
    auto container = parse_dxbc(entry.dxbc, entry.dxbc_size);
    EXPECT_TRUE(container.valid()) << entry.name;
    if (safe) forbid_refactoring(container);
    const auto spirv = translate_dxbc_to_spirv(container);
    EXPECT_TRUE(spirv.valid()) << entry.name << ": " << spirv.failure;
    if (!spirv.valid()) return {};
    MslCompileOptions flat{};
    flat.argument_buffers = false;
    flat.bounded_dxbc_sine = bounded_sine;
    const auto msl = compile_spirv_to_msl(
        spirv.spirv.data(), spirv.spirv.size(), ShaderStage::Compute, flat);
    EXPECT_TRUE(msl.valid()) << entry.name;
    if (!msl.valid()) return {};
    if (bounded_sine) {
        const std::string_view source(msl.msl_text());
        EXPECT_NE(source.find("vitreoBoundedDxbcSin(", source.find("main0(")),
                  std::string_view::npos)
            << "the bounded implementation must reach the actual shader code";
    }
    const auto contract = dxbc_math_contract(container);
    BackendComputePipelineDesc pd{};
    pd.compute_entry_point = "main0";
    pd.compute_shader_msl = msl.msl_text();
    pd.math_mode = contract.requires_safe_math()
                       ? BackendMathMode::Safe
                       : BackendMathMode::Relaxed;
    const std::string key = std::string(safe ? "a09a:safe:" : "a09a:") +
                            (bounded_sine ? "bounded:" : "") + entry.name;
    pd.cache_key = std::hash<std::string>{}(key);
    auto pipeline = device.create_compute_pipeline(pd);
    EXPECT_TRUE(pipeline && pipeline->valid()) << msl.msl_text();
    if (!pipeline || !pipeline->valid()) return {};

    BackendBufferDesc in_desc{};
    in_desc.byte_width = sizeof(a09a_input);
    in_desc.shader_resource = true;
    auto input = device.create_buffer(in_desc, a09a_input);
    BackendBufferDesc out_desc{};
    out_desc.byte_width = entry.words * 4u;
    out_desc.unordered_access = true;
    out_desc.shader_resource = true;
    const std::vector<std::uint8_t> fill(out_desc.byte_width, 0xCDu);
    auto output = device.create_buffer(out_desc, fill.data());
    EXPECT_TRUE(input && output);
    if (!input || !output) return {};

    BackendDispatchCall call{};
    call.pipeline = pipeline.get();
    call.group_count_x = entry.thread_groups;
    call.group_count_y = call.group_count_z = 1;
    call.threads_per_group_x = 64;
    call.threads_per_group_y = call.threads_per_group_z = 1;
    call.buffers[BACKEND_SRV_BUFFER_BASE] = input.get();
    call.buffers[BACKEND_UAV_BUFFER_BASE] = output.get();
    EXPECT_TRUE(device.dispatch(call));
    device.wait_idle();
    std::vector<std::uint32_t> words(entry.words);
    EXPECT_TRUE(output->read(0, words.data(), out_desc.byte_width));
    return words;
}

enum class Rule {
    Exact,      // bit for bit
    Float,      // bit for bit, or both float NaN (3.1.3.2: NaN bits are free)
    MinMax,     // 3.1.3: NaN payload, denormal output, and tied-zero latitude
    Half,       // bit for bit, or both a half NaN in the low 16 bits
    Ulp1,       // within 1 ulp of WARP (sqrt: "Precision is 1 ulp")
    NaNWhenNaN, // only: a NaN on WARP is a NaN here (sin/cos of INF/NaN)
};

void expect_columns(const char* name, unsigned columns,
                    const std::vector<std::pair<unsigned, Rule>>& checks, bool safe = false) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    const auto& entry = shader(name);
    const auto got = run(entry, safe);
    ASSERT_EQ(got.size(), entry.words) << name;
    const unsigned threads = entry.words / columns;
    for (unsigned t = 0; t < threads; ++t) {
        for (const auto& [column, rule] : checks) {
            const std::uint32_t want = entry.expected[t * columns + column];
            const std::uint32_t have = got[t * columns + column];
            bool ok = want == have;
            if (!ok && rule == Rule::Float) {
                ok = is_nan32(want) && is_nan32(have);
            } else if (!ok && rule == Rule::MinMax) {
                const auto flush = [](std::uint32_t bits) {
                    return (bits & 0x7F800000u) == 0 ? bits & 0x80000000u : bits;
                };
                const auto a = flush(want), b = flush(have);
                ok = (is_nan32(want) && is_nan32(have)) || a == b ||
                     ((a & 0x7FFFFFFFu) == 0 && (b & 0x7FFFFFFFu) == 0);
            } else if (!ok && rule == Rule::Half) {
                ok = is_half_nan(want) && is_half_nan(have);
            } else if (!ok && rule == Rule::Ulp1) {
                ok = (is_nan32(want) && is_nan32(have)) ||
                     ((want >> 31) == (have >> 31) &&
                      ulp_distance(want, have) <= 1u);
            } else if (rule == Rule::NaNWhenNaN) {
                ok = !is_nan32(want) || is_nan32(have);
            }
            EXPECT_TRUE(ok) << name << " thread " << t << " column " << column
                            << ": WARP 0x" << std::hex << want << " ("
                            << as_float(want) << "), Metal 0x" << have << " ("
                            << as_float(have) << ")";
        }
    }
}

} // namespace

// D3D11.3 3.1.3.1: `eq`/`ge` with a NaN operand are false and `ne` is true.
// fxc writes isnan(x) as `ne r, x, x` and !isnan(x) as `eq r, x, x`; Metal's
// Relaxed mode folded both, and the (x, x) compares, to constants. Columns 9
// and 10 are x*1.0 and x*-1.0, which flush a denormal (3.1.3.2).
// A Safe library's compares do it themselves, so its translation has no NaN
// tests around them.
TEST(ShaderAluGpu, SelfComparesSeeNaNInEveryMathMode) {
    for (const bool safe : {false, true}) {
        SCOPED_TRACE(safe ? "Safe" : "Relaxed");
        expect_columns("fself", 16,
                       {{0, Rule::Exact}, {1, Rule::Exact}, {3, Rule::Exact},
                        {11, Rule::Exact}, {9, Rule::Float}, {10, Rule::Float}}, safe);
    }
}

// WARP corpus includes both NaNs (max(x,x)), one NaN against a numeric
// operand, infinities, normal/subnormal values and signed zero. D3D11.3
// 3.1.3 permits either tied-zero sign and flushed or unflushed denormal output.
TEST(ShaderAluGpu, NativeMinMaxMatchWinoracleInSafeAndRelaxedMath) {
    for (bool safe : {false, true}) {
        SCOPED_TRACE(safe ? "Safe" : "production Relaxed");
        expect_columns("fself", 16,
            {{8, Rule::MinMax}, {12, Rule::MinMax},
             {13, Rule::MinMax}, {15, Rule::MinMax}}, safe);
    }
}

// frc (22.10.7): [0, 1), +-INF -> NaN; sqrt (22.10.21) within 1 ulp; sin and
// cos of INF/NaN are NaN (22.10.20); f32tof16 rounds toward zero and clamps to
// the largest half (3.2.2); isnan(x) honoured; mov -x and |x|*1.0 flush a
// denormal (3.1.3.2).
TEST(ShaderAluGpu, UnaryFloatSpecialValuesMatchWinoracle) {
    expect_columns("funary", 32,
                   {{0, Rule::Float},
                    {24, Rule::Float},
                    {7, Rule::Ulp1},
                    {31, Rule::Ulp1},
                    {10, Rule::NaNWhenNaN},
                    {11, Rule::NaNWhenNaN},
                    {26, Rule::NaNWhenNaN},
                    {27, Rule::NaNWhenNaN},
                    {12, Rule::Float},
                    {13, Rule::Float},
                    {15, Rule::Float},
                    {18, Rule::Half},
                    {28, Rule::Half},
                    {21, Rule::Exact}});
}

TEST(ShaderAluGpu, BoundedDxbcSineMatchesWindowsRangeAndSpecialValues) {
    if (!MetalDevice::instance().available()) GTEST_SKIP() << "no Metal device";
    const auto& entry = shader("funary");
    const auto got = run(entry, true, true);
    ASSERT_EQ(got.size(), entry.words);
    for (unsigned t = 0; t < entry.words / 32; ++t) {
        // UE(t) in d3d11_a09a_alu_shaders.hlsl.
        const auto input = a09a_input[64 + t];
        const double angle = as_float(input);
        for (const unsigned column : {10u, 26u}) {
            const auto want = entry.expected[t * 32 + column];
            const auto have = got[t * 32 + column];
            if (is_nan32(want)) {
                EXPECT_TRUE(is_nan32(have));
            } else if ((input & 0x7F800000u) == 0) {
                EXPECT_EQ(have, input & 0x80000000u);
            } else if (std::abs(angle) <= 100.0 * std::numbers::pi) {
                EXPECT_NEAR(as_float(have), std::sin(angle), 0.0008);
            } else {
                // Windows specifies only [-1, 1] for finite values here.
                EXPECT_GE(as_float(have), -1.0f);
                EXPECT_LE(as_float(have), 1.0f);
            }
        }
        for (const unsigned column : {11u, 27u}) {
            const auto want = entry.expected[t * 32 + column];
            if (is_nan32(want)) EXPECT_TRUE(is_nan32(got[t * 32 + column]));
        }
    }
}

// sqrt over the whole exponent range (the accuracy set, column 2).
TEST(ShaderAluGpu, SqrtIsWithinOneUlp) {
    expect_columns("acc", 8, {{2, Rule::Ulp1}});
}

// f32tof16 with fxc's `-x` / `-|x|` source modifiers (22.13.2 `[-]src`),
// and f16tof32 with a `-` modifier, which WARP applies to the float result
// (p_f16neg, patched; halfneg is fxc's own ineg form).
TEST(ShaderAluGpu, HalfConversionsTakeSourceModifiers) {
    expect_columns("halfneg", 4,
                   {{0, Rule::Half}, {1, Rule::Half}, {2, Rule::Float},
                    {3, Rule::Float}});
    expect_columns("p_f16neg", 4,
                   {{0, Rule::Half}, {1, Rule::Half}, {2, Rule::Float},
                    {3, Rule::Float}});
}

// uaddc / usubb (22.12.8 / 22.12.14): sum or difference plus the carry or
// borrow as 0/1, with dest0 aliasing src0.
TEST(ShaderAluGpu, AddWithCarryAndSubtractWithBorrow) {
    expect_columns("p_uaddc", 2, {{0, Rule::Exact}, {1, Rule::Exact}});
    expect_columns("p_usubb", 2, {{0, Rule::Exact}, {1, Rule::Exact}});
}

// Subroutines (22.7.10-17): `call` inside a switch (fxc's [call] form), at
// the top level, `callc_nz`, and `retc` / `if_nz ret endif` inside the body.
TEST(ShaderAluGpu, SubroutinesCallAnywhereAndReturnFromTheBody) {
    for (const char* name :
         {"call", "p_topcall", "p_callc", "p_subretc", "p_subifret"}) {
        expect_columns(name, 1, {{0, Rule::Exact}});
    }
}

namespace {

// The precise lowering in a Metal library of either math mode. D3D11.3 22.19.2: a precise result is not refactored;
// 3.1.3.1: IEEE-754 per operation, INF/NaN honoured. The helpers are the
// translator's own text (msl_precise_helper_source). Measured on M-series,
// macOS 26.7: in a Relaxed library the helpers keep nsz/arcp/afn (Metal
// ignores `float_control`, rejects `reciprocal`), so column 2 is -0 and
// column 6 folds to a on every thread, and a plain a/b is inexact on ~27%
// of inputs. Columns:
//   0 precise a*b-c        two roundings, never one FMA
//   1 precise (big+a)-big   not reassociated to a
//   2 precise (-0) + 0      +0 (IEEE round-to-nearest sum of opposite zeros)
//   3 a/b                   D3D's 2.5 ulp divide (exact is recorded)
//   4 precise 0/0           NaN
//   5 precise inf + -inf    NaN
//   6 non-precise (precise(big+a)) - big   recorded: may a consumer fold
//                                          through a precise result?
//   7 non-precise 1/precise(-1*0)          recorded: -inf
struct PreciseColumns {
    unsigned threads = 0;
    unsigned fused = 0, reassociated = 0, zero_sign = 0, div_over_tolerance = 0,
             div_inexact = 0, nan_lost = 0, consumer_folded = 0,
             consumer_signed_inf_lost = 0, fma_distinguishes = 0;
};

PreciseColumns run_precise_columns(BackendMathMode mode) {
    PreciseColumns r{};
    auto& device = MetalDevice::instance();
    const std::string msl =
        "#include <metal_stdlib>\n"
        "using namespace metal;\n" +
        msl_precise_helper_source() +
        "kernel void main0(device const float* in [[buffer(" +
        std::to_string(BACKEND_SRV_BUFFER_BASE) +
        ")]], device float* out [[buffer(" +
        std::to_string(BACKEND_UAV_BUFFER_BASE) +
        ")]], uint id [[thread_position_in_grid]]) {\n"
        "    const float a = in[4 * id], b = in[4 * id + 1], c = in[4 * id + 2];\n"
        "    const float z = in[4 * id + 3];\n"
        "    const float nz = vitreoPreciseMul(-1.0f, z);\n"
        "    const float big = c * 16777216.0f;\n"
        "    out[8 * id] = vitreoPreciseSub(vitreoPreciseMul(a, b), c);\n"
        "    out[8 * id + 1] = vitreoPreciseSub(vitreoPreciseAdd(big, a), big);\n"
        "    out[8 * id + 2] = vitreoPreciseAdd(nz, 0.0f);\n"
        "    out[8 * id + 3] = a / b;\n"
        "    out[8 * id + 4] = vitreoPreciseMul(z, 1.0f) / z;\n"
        "    out[8 * id + 5] = vitreoPreciseAdd(1.0f / z, -1.0f / z);\n"
        "    out[8 * id + 6] = vitreoPreciseAdd(big, a) - big;\n"
        "    out[8 * id + 7] = 1.0f / nz;\n"
        "}\n";
    BackendComputePipelineDesc pd{};
    pd.compute_entry_point = "main0";
    pd.compute_shader_msl = msl;
    pd.math_mode = mode;
    pd.cache_key = std::hash<std::string>{}(
        msl + (mode == BackendMathMode::Safe ? ":safe" : ":relaxed"));
    auto pipeline = device.create_compute_pipeline(pd);
    EXPECT_TRUE(pipeline && pipeline->valid()) << msl;
    if (!pipeline || !pipeline->valid()) return r;

    constexpr unsigned kThreads = 64u * 256u;
    std::vector<float> input(4u * kThreads);
    std::uint32_t state = 0x2545F491u;
    for (unsigned i = 0; i < kThreads; ++i) {
        for (unsigned k = 0; k < 3; ++k) {
            state = state * 1664525u + 1013904223u;
            input[4 * i + k] =
                0.5f + static_cast<float>(state >> 8) * (1.0f / 16777216.0f);
        }
        input[4 * i + 3] = 0.0f;
    }
    BackendBufferDesc in_desc{};
    in_desc.byte_width = static_cast<unsigned>(input.size() * sizeof(float));
    in_desc.shader_resource = true;
    auto in = device.create_buffer(in_desc, input.data());
    BackendBufferDesc out_desc{};
    out_desc.byte_width = 8u * kThreads * sizeof(float);
    out_desc.unordered_access = true;
    out_desc.shader_resource = true;
    auto out = device.create_buffer(out_desc, nullptr);
    EXPECT_TRUE(in && out);
    if (!in || !out) return r;
    BackendDispatchCall call{};
    call.pipeline = pipeline.get();
    call.group_count_x = kThreads / 64u;
    call.group_count_y = call.group_count_z = 1;
    call.threads_per_group_x = 64;
    call.threads_per_group_y = call.threads_per_group_z = 1;
    call.buffers[BACKEND_SRV_BUFFER_BASE] = in.get();
    call.buffers[BACKEND_UAV_BUFFER_BASE] = out.get();
    EXPECT_TRUE(device.dispatch(call));
    device.wait_idle();
    std::vector<float> got(8u * kThreads);
    EXPECT_TRUE(out->read(0, got.data(), out_desc.byte_width));
    r.threads = kThreads;
    for (unsigned i = 0; i < kThreads; ++i) {
        const float a = input[4 * i], b = input[4 * i + 1], c = input[4 * i + 2];
        const float* g = &got[8 * i];
        volatile float product = a * b;
        const float unfused = product - c;
        if (unfused != std::fma(a, b, -c)) ++r.fma_distinguishes;
        if (g[0] != unfused) ++r.fused;
        volatile float big = c * 16777216.0f;
        volatile float sum = big + a;
        const float rounded = sum - big;
        if (g[1] != rounded) ++r.reassociated;
        if (!(g[2] == 0.0f && !std::signbit(g[2]))) ++r.zero_sign;
        volatile float quotient = a / b;
        std::uint32_t qa = 0, qg = 0;
        const float qv = quotient;
        std::memcpy(&qa, &qv, 4);
        std::memcpy(&qg, &g[3], 4);
        if (qa != qg) ++r.div_inexact;
        if (ulp_distance(qa, qg) > 2u) ++r.div_over_tolerance;  // 2.5 ulp
        if (!std::isnan(g[4]) || !std::isnan(g[5])) ++r.nan_lost;
        if (g[6] != rounded) ++r.consumer_folded;
        if (!(std::isinf(g[7]) && std::signbit(g[7]))) ++r.consumer_signed_inf_lost;
    }
    return r;
}

PreciseColumns measure_precise_columns(BackendMathMode mode) {
    const auto r = run_precise_columns(mode);
    EXPECT_EQ(r.threads, 64u * 256u);
    std::printf("[precise %s] fused=%u reassociated=%u zero_sign=%u div_inexact=%u "
                "div_over_2.5ulp=%u nan_lost=%u consumer_folded=%u "
                "consumer_signed_inf_lost=%u (fma distinguishes %u)\n",
                mode == BackendMathMode::Safe ? "Safe" : "Relaxed", r.fused,
                r.reassociated, r.zero_sign, r.div_inexact, r.div_over_tolerance,
                r.nan_lost, r.consumer_folded, r.consumer_signed_inf_lost,
                r.fma_distinguishes);
    EXPECT_GT(r.fma_distinguishes, r.threads / 4u)
        << "the inputs no longer tell a fused result from an unfused one";
    return r;
}

} // namespace

// Why a shader with a precise op compiles Safe (math_mode_for_dxbc,
// d3d12_pipeline.cpp): there the helpers are exact.
TEST(ShaderAluGpu, PreciseOpsHoldInSafeLibrary) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    const auto r = measure_precise_columns(BackendMathMode::Safe);
    ASSERT_EQ(r.threads, 64u * 256u);
    EXPECT_EQ(r.fused, 0u) << "precise a*b-c was fused";
    EXPECT_EQ(r.reassociated, 0u) << "precise (big+a)-big was reassociated";
    EXPECT_EQ(r.zero_sign, 0u) << "precise -0 + 0 is not +0";
    EXPECT_EQ(r.div_over_tolerance, 0u) << "precise a/b past D3D's 2.5 ulp";
    EXPECT_EQ(r.nan_lost, 0u) << "precise 0/0 or inf-inf is not NaN";
    EXPECT_EQ(r.consumer_folded, 0u) << "a consumer folded through a precise result";
    EXPECT_EQ(r.div_inexact, 0u) << "Safe a/b is no longer correctly rounded";
}

// The plan (a Relaxed library for shaders with precise ops) is
// blocked by the Metal compiler, not by Vitreo: a Relaxed library still
// keeps INF/NaN (3.1.3.1) and the helpers' no-FMA/no-reassociation, but a
// precise -0 + 0 is -0 and a non-precise consumer refactors through a
// precise result (22.19.2). When this test fails, a newer compiler keeps
// precise exact in Relaxed: switch the precise case to Relaxed then.
TEST(ShaderAluGpu, RelaxedLibraryStillBreaksPrecise) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    const auto r = measure_precise_columns(BackendMathMode::Relaxed);
    ASSERT_EQ(r.threads, 64u * 256u);
    EXPECT_EQ(r.fused, 0u) << "precise a*b-c was fused";
    EXPECT_EQ(r.reassociated, 0u) << "precise (big+a)-big was reassociated";
    EXPECT_EQ(r.nan_lost, 0u) << "Relaxed lost INF/NaN";
    EXPECT_EQ(r.div_over_tolerance, 0u) << "a/b past D3D's 2.5 ulp";
    EXPECT_GT(r.zero_sign + r.consumer_folded, 0u)
        << "Relaxed now keeps precise exact: such a library is possible";
}

// MslCompileOptions::gpu_division in the Safe library it is for. D3D11.3
// 3.1.3: a finite quotient within 2.5 ulp; the div instruction's table for
// zero, INF and NaN. A NaN from it must still be one to a compare outside
// the helper. The reciprocal of a divisor above 2^126 is a denormal and is
// flushed, as in every Relaxed library (Vulkan's bound stops there too).
TEST(ShaderAluGpu, GpuDivisionIsWithinToleranceInSafeLibrary) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    const std::string helper = msl_gpu_division_helper_source();
    if (helper.empty()) GTEST_SKIP() << "no per-scope math mode";
    const std::string msl =
        "#include <metal_stdlib>\nusing namespace metal;\n" + helper +
        "kernel void main0(device const float2* in [[buffer(" +
        std::to_string(BACKEND_SRV_BUFFER_BASE) +
        ")]], device float2* out [[buffer(" +
        std::to_string(BACKEND_UAV_BUFFER_BASE) +
        ")]], uint id [[thread_position_in_grid]]) {\n"
        "    const float q = vitreoDivide(in[id].x, in[id].y);\n"
        "    out[id] = float2(q, q != q ? 1.0f : 0.0f);\n"
        "}\n";
    BackendComputePipelineDesc pd{};
    pd.compute_entry_point = "main0";
    pd.compute_shader_msl = msl;
    pd.math_mode = BackendMathMode::Safe;
    pd.cache_key = std::hash<std::string>{}(msl);
    auto pipeline = device.create_compute_pipeline(pd);
    ASSERT_TRUE(pipeline && pipeline->valid()) << msl;

    constexpr unsigned kThreads = 1024u * 64u;
    constexpr float inf = std::numeric_limits<float>::infinity();
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const float special[] = {0.0f, -0.0f, 1.0f, -3.3f, inf, -inf, nan, 1e30f, 1e-30f};
    std::vector<float> input;
    for (const float a : special) {
        for (const float b : special) input.insert(input.end(), {a, b});
    }
    std::uint32_t state = 0x2545F491u;
    while (input.size() < 2u * kThreads) {
        state = state * 1664525u + 1013904223u;
        // A normal number between 2^-60 and 2^60, so every quotient is one.
        const std::uint32_t bits = (state & 0x807FFFFFu) | ((67u + (state >> 23) % 121u) << 23);
        float value = 0;
        std::memcpy(&value, &bits, 4);
        input.push_back(value);
    }
    BackendBufferDesc in_desc{};
    in_desc.byte_width = static_cast<unsigned>(input.size() * sizeof(float));
    in_desc.shader_resource = true;
    auto in = device.create_buffer(in_desc, input.data());
    BackendBufferDesc out_desc{};
    out_desc.byte_width = 2u * kThreads * sizeof(float);
    out_desc.unordered_access = true;
    out_desc.shader_resource = true;
    auto out = device.create_buffer(out_desc, nullptr);
    ASSERT_TRUE(in && out);
    BackendDispatchCall call{};
    call.pipeline = pipeline.get();
    call.group_count_x = kThreads / 64u;
    call.group_count_y = call.group_count_z = 1;
    call.threads_per_group_x = 64;
    call.threads_per_group_y = call.threads_per_group_z = 1;
    call.buffers[BACKEND_SRV_BUFFER_BASE] = in.get();
    call.buffers[BACKEND_UAV_BUFFER_BASE] = out.get();
    ASSERT_TRUE(device.dispatch(call));
    device.wait_idle();
    std::vector<float> got(2u * kThreads);
    ASSERT_TRUE(out->read(0, got.data(), out_desc.byte_width));
    for (unsigned i = 0; i < kThreads; ++i) {
        const float a = input[2 * i], b = input[2 * i + 1], q = got[2 * i];
        volatile float exact = a / b;
        const float want = exact;
        ASSERT_EQ(got[2 * i + 1] != 0.0f, std::isnan(want)) << a << " / " << b;
        if (std::isnan(want)) {
            ASSERT_TRUE(std::isnan(q)) << a << " / " << b;
        } else if (std::isinf(want) || want == 0.0f) {
            ASSERT_EQ(q, want) << a << " / " << b;
            ASSERT_EQ(std::signbit(q), std::signbit(want)) << a << " / " << b;
        } else {
            std::uint32_t w = 0, g = 0;
            std::memcpy(&w, &want, 4);
            std::memcpy(&g, &q, 4);
            ASSERT_LE(ulp_distance(w, g), 2u) << a << " / " << b;
        }
    }
}

// A depth prepass and the pass that tests EQUAL against it run different
// vertex shaders with the same position code. Whatever else a shader computes
// from the same values, its divides must give the same bits: the helper may
// not be fused with a neighbour, share a rewritten reciprocal or turn into
// another function (a / exp2(c) into a * exp2(-c), which a Relaxed divide
// with contraction on does).
TEST(ShaderAluGpu, GpuDivisionDoesNotDependOnItsSurroundings) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    const std::string helper = msl_gpu_division_helper_source();
    if (helper.empty()) GTEST_SKIP() << "no per-scope math mode";
    const std::string position[] = {
        "vitreoDivide(a, b) + c",
        "vitreoDivide(a, b) * c + d",
        "vitreoDivide(a, sqrt(b * b + c * c))",
        "vitreoDivide(a, vitreoDivide(b, c))",
        "vitreoDivide(1.0f, sqrt(b)) * a",
        "vitreoDivide(a, exp2(c))",
        "a - vitreoDivide(a, b) * c",
        "vitreoDivide(a - b, a + b) * c - d"};
    constexpr unsigned kResults = 8, kThreads = 64u * 256u;
    std::string body;
    for (unsigned i = 0; i < kResults; ++i) {
        body += "    p[" + std::to_string(i) + "] = " + position[i] + ";\n";
    }
    std::vector<float> input(4u * kThreads);
    std::uint32_t state = 0x2545F491u;
    for (float& value : input) {
        state = state * 1664525u + 1013904223u;
        value = std::ldexp(1.0f + static_cast<float>(state >> 9) * (1.0f / 8388608.0f),
                           static_cast<int>((state >> 5) % 9u) - 4);
    }
    BackendBufferDesc in_desc{};
    in_desc.byte_width = static_cast<unsigned>(input.size() * sizeof(float));
    in_desc.shader_resource = true;
    auto in = device.create_buffer(in_desc, input.data());
    ASSERT_TRUE(in);
    std::vector<std::uint32_t> got[2];
    for (const bool busy : {false, true}) {
        // The busy shader has every reciprocal, root and exponent around.
        const std::string msl =
            "#include <metal_stdlib>\nusing namespace metal;\n" + helper +
            "kernel void main0(device const float4* in [[buffer(" +
            std::to_string(BACKEND_SRV_BUFFER_BASE) +
            ")]], device float* out [[buffer(" +
            std::to_string(BACKEND_UAV_BUFFER_BASE) +
            ")]], uint id [[thread_position_in_grid]]) {\n"
            "    const float a = in[id].x, b = in[id].y, c = in[id].z, d = in[id].w;\n"
            "    float p[8];\n" + body +
            "    float other = d;\n" +
            (busy ? "    other += vitreoDivide(1.0f, b) * 0.25f + vitreoDivide(c, b) * c"
                    " + vitreoDivide(b, a) + rsqrt(b) + rsqrt(b * b + c * c) + exp2(-c)"
                    " + vitreoDivide(b, c) + vitreoDivide(c, b) + vitreoDivide(a, b) * 7.0f"
                    " + vitreoDivide(1.0f, a + b) + a * c + vitreoDivide(p[0], b);\n"
                  : "") +
            "    for (uint i = 0; i < 8; ++i) out[9 * id + i] = p[i];\n"
            "    out[9 * id + 8] = other;\n"
            "}\n";
        BackendComputePipelineDesc pd{};
        pd.compute_entry_point = "main0";
        pd.compute_shader_msl = msl;
        pd.math_mode = BackendMathMode::Safe;
        pd.cache_key = std::hash<std::string>{}(msl);
        auto pipeline = device.create_compute_pipeline(pd);
        ASSERT_TRUE(pipeline && pipeline->valid()) << msl;
        BackendBufferDesc out_desc{};
        out_desc.byte_width = 9u * kThreads * sizeof(float);
        out_desc.unordered_access = true;
        out_desc.shader_resource = true;
        auto out = device.create_buffer(out_desc, nullptr);
        ASSERT_TRUE(out);
        BackendDispatchCall call{};
        call.pipeline = pipeline.get();
        call.group_count_x = kThreads / 64u;
        call.group_count_y = call.group_count_z = 1;
        call.threads_per_group_x = 64;
        call.threads_per_group_y = call.threads_per_group_z = 1;
        call.buffers[BACKEND_SRV_BUFFER_BASE] = in.get();
        call.buffers[BACKEND_UAV_BUFFER_BASE] = out.get();
        ASSERT_TRUE(device.dispatch(call));
        device.wait_idle();
        got[busy].resize(9u * kThreads);
        ASSERT_TRUE(out->read(0, got[busy].data(), out_desc.byte_width));
    }
    for (unsigned k = 0; k < kResults; ++k) {
        unsigned differ = 0;
        for (unsigned i = 0; i < kThreads; ++i) differ += got[0][9 * i + k] != got[1][9 * i + k];
        EXPECT_EQ(differ, 0u) << position[k];
    }
}
