// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
//
// IR tier-up (jit_compiler_cold_residency.hpp, jit_ir_tier.cpp): a block the
// Tier-1 gate admits is compiled with stencils and a tier counter first, and
// recompiled with the IR once it has been entered the threshold number of
// times. Every expected guest result is the interpreter's for the same bytes
// and inputs (the interpreter is the CPU semantic reference).

#include "jit_linear_fixture.hpp"
#include "core/cpu/jit/ir/ir_frontend_internal.hpp"
#include "core/cpu/jit/jit_shared_body.hpp"
#include "core/memory/stack_window.hpp"
#include "runtime/execution/block_decoder.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>

using namespace vitreo;
using namespace vitreo::cpu;
using namespace vitreo::cpu::jit;
using namespace vitreo::cpu::jit::test;

namespace {

constexpr u32 kBlrX30 = 0xD63F03C0u;

struct TierThreshold {
    explicit TierThreshold(int threshold) {
        JitCompiler::set_ir_tier_threshold_for_test(threshold);
        JitCompiler::reset_ir_tier_for_test();
    }
    ~TierThreshold() {
        JitCompiler::reset_ir_tier_for_test();
        JitCompiler::set_ir_tier_threshold_for_test(-1);
    }
};

struct ResidencyOn {
    explicit ResidencyOn(JitCompiler& jit) : m_jit(jit) {
        JitCompiler::set_cold_residency_for_test(1);
        m_jit.reset_cold_residency_for_test();
    }
    ~ResidencyOn() {
        m_jit.reset_cold_residency_for_test();
        JitCompiler::set_cold_residency_for_test(-1);
    }
    JitCompiler& m_jit;
};

/// The gate's policy for a block of this bitness (jit_ir_gate.cpp): unset
/// VITREO_JIT_IR admits every 64-bit and every linear 32-bit block.
bool gate_open(bool is_64bit) {
    const char* e = std::getenv("VITREO_JIT_IR");
    return e == nullptr || e[0] == '\0' || JitCompiler::ir_enabled_for(is_64bit);
}

std::vector<u32> sites_of(const CompiledBlock& cb, u32 site_word) {
    std::vector<u32> out;
    for (const WordRange& r : block_word_ranges(cb)) {
        for (const u32* w = r.begin; w + 2 < r.end; ++w) {
            if (w[0] == site_word && w[1] == kBlrX30) out.push_back(w[2]);
        }
    }
    return out;
}

std::vector<u32> tier_sites(const CompiledBlock& cb) {
    return sites_of(cb, JitCompiler::tier_counter_site_word());
}

void expect_same_state(CpuState& jit, CpuState& ref, const char* what) {
    for (u8 r = 0; r < 16; ++r) {
        EXPECT_EQ(jit.gpr.get64(r), ref.gpr.get64(r)) << what << ": GPR " << unsigned(r);
    }
    EXPECT_EQ(jit.rip, ref.rip) << what << ": RIP";
    jit.materialize_lazy_flags();
    ref.materialize_lazy_flags();
    EXPECT_EQ(jit.flags.rflags, ref.flags.rflags) << what << ": RFLAGS";
}

}  // namespace

class JitIrTierTest : public JitLinear64Test {
protected:
    /// For switches a compiler reads when it is made. Bodies are shared only
    /// between blocks that call and return through L1.
    void restart_jit() {
        m_jit = std::make_unique<JitCompiler>(*m_memory);
        m_jit->set_block_cache(m_cache.get());
    }

    BasicBlock* publish(const std::vector<u8>& code, CompiledBlock& out) {
        EXPECT_TRUE(m_memory->write_bytes(kCode64, code.data(), code.size()));
        BasicBlock* cached = m_cache->insert(build64(code));
        CompiledBlock* cb = m_jit->compile(*cached);
        EXPECT_NE(cb, nullptr);
        if (cb == nullptr) return nullptr;
        out = *cb;
        m_jit->publish_compiled_block(*cached, *cb);
        return cached;
    }

    CompiledBlock recompile(const std::vector<u8>& code) {
        BasicBlock fresh = build64(code);
        CompiledBlock* cb = m_jit->compile(fresh);
        EXPECT_NE(cb, nullptr);
        return cb ? *cb : CompiledBlock{};
    }

    CpuState seeded(u64 k) {
        CpuState cpu = cpu64(0);
        cpu.gpr.set64(0, 0x0123456789ABCDEFull ^ (k * 0x9E3779B97F4A7C15ull));
        cpu.gpr.set64(1, 0xFEDCBA9876543210ull + k);
        cpu.gpr.set64(2, 0x8000000000000000ull >> (k & 63));
        cpu.gpr.set64(3, k * 0x10001ull);
        return cpu;
    }

    /// Run `cb` from `in` and compare with the interpreter stepping `steps`
    /// instructions (or until RIP reaches `stop`) from the same state.
    void run_and_compare(CompiledBlock& cb, const CpuState& in, GuestAddr stop,
                         const char* what) {
        CpuState ref = in;
        {
            Interpreter interp(ref, *m_memory);
            for (u32 n = 0; ref.rip != stop && n < 100000; ++n) {
                const ExecResult r = interp.step();
                ASSERT_TRUE(r == ExecResult::Continue || r == ExecResult::Branch);
            }
        }
        CpuState jit = in;
        ASSERT_EQ(test::execute_like_dispatcher(*m_jit, cb, jit), JitExecResult::Continue);
        ASSERT_FALSE(jit.pending_raise.active);
        expect_same_state(jit, ref, what);
    }

    ScopedCompileMemoIsolation m_memo;
};

// add rax, rbx ; xor rcx, rax ; shl rax, 3 ; sub rdx, rcx
// SUB is the last flag writer, so every compared RFLAGS bit is defined
// (SHL leaves AF, and OF for a count above 1, undefined: SDM Vol. 2B SAL/SHL).
const std::vector<u8> kAlu = {0x48, 0x01, 0xD8, 0x48, 0x31, 0xC1,
                              0x48, 0xC1, 0xE0, 0x03, 0x48, 0x29, 0xCA};

TEST_F(JitIrTierTest, BlockBelowThresholdStaysStencilThenTiersUpToTheIr) {
    if (!gate_open(true)) GTEST_SKIP() << "VITREO_JIT_IR excludes 64-bit blocks";
    constexpr u32 kThreshold = 8;
    TierThreshold tier(kThreshold);
    const GuestAddr stop = kCode64 + kAlu.size();

    CompiledBlock first{};
    BasicBlock* cached = publish(kAlu, first);
    ASSERT_NE(cached, nullptr);
    EXPECT_TRUE(m_jit->last_compile_was_tier0());
    EXPECT_FALSE(m_jit->ir_emit_active()) << "tier 0 must not pay the IR";
    const std::vector<u32> sites = tier_sites(first);
    ASSERT_EQ(sites.size(), 1u);
    ASSERT_NE(sites[0], 0u) << "the tier site was left unbound";

    const auto s0 = JitCompiler::ir_tier_stats();
    for (u32 k = 1; k < kThreshold; ++k) {
        run_and_compare(first, seeded(k), stop, "tier 0");
        m_jit->service_cold_residency();
    }
    EXPECT_EQ(JitCompiler::tier_counter_value_for_test(sites[0]), kThreshold - 1);
    EXPECT_EQ(JitCompiler::ir_tier_stats().requests, s0.requests);
    EXPECT_NE(cached->compiled_code, nullptr) << "withdrawn below the threshold";

    // The threshold entry requests; the dispatcher withdraws this block.
    const u32 link_gen = JitCompiler::link_generation_for_test();
    run_and_compare(first, seeded(kThreshold), stop, "threshold entry");
    m_jit->service_cold_residency();
    const auto s1 = JitCompiler::ir_tier_stats();
    EXPECT_EQ(s1.requests - s0.requests, 1u);
    EXPECT_EQ(s1.promotions - s0.promotions, 1u);
    EXPECT_EQ(s1.withdrawals - s0.withdrawals, 1u);
    EXPECT_EQ(cached->compiled_code, nullptr);
    EXPECT_EQ(JitCompiler::link_generation_for_test(), link_gen)
        << "a tier-up must not invalidate every direct edge";

    // The next compile is tier 1: the IR, no counter, same results.
    CompiledBlock tier1 = recompile(kAlu);
    ASSERT_NE(tier1.code, nullptr);
    EXPECT_FALSE(m_jit->last_compile_was_tier0());
    EXPECT_TRUE(m_jit->ir_emit_active());
    EXPECT_TRUE(tier_sites(tier1).empty());
    EXPECT_EQ(JitCompiler::ir_tier_stats().tier1_compiles - s1.tier1_compiles, 1u);
    for (u32 k = 0; k < 4; ++k) run_and_compare(tier1, seeded(100 + k), stop, "tier 1");

    // The old translation (still valid for any thread running it) asking
    // again changes nothing on this thread.
    run_and_compare(first, seeded(7), stop, "old tier 0");
    m_jit->service_cold_residency();
    EXPECT_EQ(JitCompiler::ir_tier_stats().withdrawals, s1.withdrawals);

    // New bytes at the same address are a new identity: tier 0 again.
    const std::vector<u8> rewritten = {0x48, 0x01, 0xC8};  // add rax, rcx
    ASSERT_TRUE(m_memory->write_bytes(kCode64, rewritten.data(), rewritten.size()));
    CompiledBlock next = recompile(rewritten);
    EXPECT_TRUE(m_jit->last_compile_was_tier0());
    EXPECT_EQ(tier_sites(next).size(), 1u);
}

// Two threads promote one block each: the code ends up side by side, not next
// to whatever each thread compiled before it.
TEST_F(JitIrTierTest, PromotedBlocksOfEveryThreadLieSideBySide) {
    if (!gate_open(true)) GTEST_SKIP() << "VITREO_JIT_IR excludes 64-bit blocks";
    constexpr u32 kThreshold = 8;
    TierThreshold tier(kThreshold);
    // lea r8, [rax+rbx] ; sub r8, rcx ; add rdx, r8
    const std::vector<u8> second_code = {0x4C, 0x8D, 0x04, 0x18, 0x49, 0x29,
                                         0xC8, 0x4C, 0x01, 0xC2};
    const auto heat = [&](const std::vector<u8>& code) {
        CompiledBlock tier0{};
        ASSERT_NE(publish(code, tier0), nullptr);
        for (u32 k = 1; k <= kThreshold; ++k) {
            run_and_compare(tier0, seeded(k), kCode64 + code.size(), "tier 0");
            m_jit->service_cold_residency();
        }
    };
    JitCompiler other(*m_memory);
    BlockCache other_cache;
    other.set_block_cache(&other_cache);

    heat(kAlu);
    const CompiledBlock mine = recompile(kAlu);
    ASSERT_TRUE(m_jit->ir_emit_active());
    heat(second_code);
    BasicBlock fresh = build64(second_code);
    CompiledBlock* const theirs = other.compile(fresh);
    ASSERT_NE(theirs, nullptr);
    ASSERT_TRUE(other.ir_emit_active());

    const auto at = [](const CompiledBlock& b) { return reinterpret_cast<uintptr_t>(b.code); };
    const uintptr_t lo = std::min(at(mine), at(*theirs)), hi = std::max(at(mine), at(*theirs));
    // One split window apart at most, when the first block ended one.
    EXPECT_LT(hi - lo, 2 * JitCodeArena::kSplitWindow);
    CompiledBlock tier0{};
    ASSERT_NE(publish({0x48, 0x01, 0xC8, 0x48, 0x01, 0xD1}, tier0), nullptr);
    ASSERT_TRUE(m_jit->last_compile_was_tier0());
    EXPECT_GE(at(tier0) > lo ? at(tier0) - lo : lo - at(tier0), 2 * JitCodeArena::kSplitWindow);
    CompiledBlock run = *theirs;
    for (u32 k = 0; k < 4; ++k) {
        CpuState ref = seeded(50 + k), jit = ref;
        ASSERT_TRUE(m_memory->write_bytes(kCode64, second_code.data(), second_code.size()));
        Interpreter interp(ref, *m_memory);
        while (ref.rip != kCode64 + second_code.size()) (void)interp.step();
        ASSERT_EQ(test::execute_like_dispatcher(other, run, jit), JitExecResult::Continue);
        expect_same_state(jit, ref, "hot area");
    }
}

TEST_F(JitIrTierTest, HotInBlockLoopTiersUpWithinOneEntry) {
    if (!gate_open(true)) GTEST_SKIP() << "VITREO_JIT_IR excludes 64-bit blocks";
    constexpr u32 kThreshold = 16;
    TierThreshold tier(kThreshold);
    // top: dec rcx ; jnz top -- one block whose back-edge is in-block.
    const std::vector<u8> loop = {0x48, 0xFF, 0xC9, 0x75, 0xFB};
    const GuestAddr stop = kCode64 + loop.size();
    CompiledBlock first{};
    BasicBlock* cached = publish(loop, first);
    ASSERT_NE(cached, nullptr);
    EXPECT_TRUE(m_jit->last_compile_was_tier0());
    const std::vector<u32> sites = tier_sites(first);
    ASSERT_EQ(sites.size(), 1u);

    CpuState in = cpu64(0);
    in.gpr.set64(1, 200);  // RCX: 200 iterations in one dispatcher entry
    run_and_compare(first, in, stop, "loop at tier 0");
    EXPECT_GE(JitCompiler::tier_counter_value_for_test(sites[0]), kThreshold)
        << "loop iterations must count as entries";
    m_jit->service_cold_residency();
    EXPECT_EQ(cached->compiled_code, nullptr) << "a hot loop must tier up";

    CompiledBlock tier1 = recompile(loop);
    ASSERT_NE(tier1.code, nullptr);
    EXPECT_FALSE(m_jit->last_compile_was_tier0());
    EXPECT_TRUE(tier_sites(tier1).empty());
    in.gpr.set64(1, 1000);
    run_and_compare(tier1, in, stop, "loop at tier 1");
}

TEST_F(JitIrTierTest, ThresholdOneCompilesTheIrOnFirstCompile) {
    if (!gate_open(true)) GTEST_SKIP() << "VITREO_JIT_IR excludes 64-bit blocks";
    for (int threshold : {0, 1}) {
        TierThreshold tier(threshold);
        CompiledBlock first{};
        ASSERT_NE(publish(kAlu, first), nullptr);
        EXPECT_FALSE(m_jit->last_compile_was_tier0()) << threshold;
        EXPECT_TRUE(m_jit->ir_emit_active()) << threshold;
        EXPECT_TRUE(tier_sites(first).empty()) << threshold;
        run_and_compare(first, seeded(3), kCode64 + kAlu.size(), "no tiering");
        m_cache = std::make_unique<BlockCache>();
        m_jit->set_block_cache(m_cache.get());
    }
}

TEST_F(JitIrTierTest, GateClosedNeverCountsOrTiers) {
    if (gate_open(true)) GTEST_SKIP() << "run with VITREO_JIT_IR=0 or 32";
    TierThreshold tier(4);
    CompiledBlock first{};
    BasicBlock* cached = publish(kAlu, first);
    ASSERT_NE(cached, nullptr);
    EXPECT_FALSE(m_jit->last_compile_was_tier0());
    EXPECT_FALSE(m_jit->ir_emit_active());
    EXPECT_TRUE(tier_sites(first).empty());
    for (u32 k = 0; k < 16; ++k) {
        run_and_compare(first, seeded(k), kCode64 + kAlu.size(), "IR off");
        m_jit->service_cold_residency();
    }
    EXPECT_NE(cached->compiled_code, nullptr);
}

// A cold piece: a linear64 load from a host page with one guest page denied,
// so every execution takes the access's slow stub (Intel SDM Vol. 3A 4.6).
TEST_F(JitIrTierTest, ColdResidencyWaitsForHotnessAndSharesTheTierOneCompile) {
    if (!gate_open(true)) GTEST_SKIP() << "VITREO_JIT_IR excludes 64-bit blocks";
    constexpr u64 kRo = 0x1111111111111111ull;
    constexpr u64 kRw = 0x2222222222222222ull;
    ASSERT_TRUE(m_memory->write_u64(kData64 + 0x100, kRo));
    ASSERT_TRUE(m_memory->write_u64(kData64 + 0x2000, kRw));
    ASSERT_TRUE(m_memory->protect_region(kData64 + 0x1000, 0x1000, MemoryProtection::None));
    ResidencyOn on(*m_jit);
    constexpr u32 kThreshold = 64;
    TierThreshold tier(kThreshold);
    const std::vector<u8> code = {0x48, 0x8B, 0x03};  // mov rax, [rbx]
    const GuestAddr stop = kCode64 + code.size();
    CompiledBlock first{};
    BasicBlock* cached = publish(code, first);
    ASSERT_NE(cached, nullptr);
    EXPECT_TRUE(m_jit->last_compile_was_tier0());
    const std::vector<u32> cold =
        sites_of(first, JitCompiler::cold_counter_site_word());
    if (cold.empty()) GTEST_SKIP() << "no counted cold piece (split cold off)";

    // Cold and not hot: no profile, no recompile.
    const auto r0 = JitCompiler::cold_residency_stats();
    const std::vector<u32> tsites = tier_sites(first);
    ASSERT_EQ(tsites.size(), 1u);
    for (u32 k = 1; k < kThreshold; ++k) {
        run_and_compare(first, cpu64(kData64 + 0x2000), stop, "tier 0");
        ASSERT_EQ(JitCompiler::tier_counter_value_for_test(tsites[0]), k);
        ASSERT_EQ(JitCompiler::cold_counter_value_for_test(cold[0]), k);
        m_jit->service_cold_residency();
        ASSERT_EQ(JitCompiler::cold_residency_stats().profiles, r0.profiles) << k;
    }
    EXPECT_EQ(JitCompiler::cold_residency_stats().profiles, r0.profiles);
    EXPECT_EQ(JitCompiler::cold_residency_stats().variant_compiles, r0.variant_compiles);
    EXPECT_NE(cached->compiled_code, nullptr);

    // Hot: one recompile that is both tier 1 and the residency variant.
    run_and_compare(first, cpu64(kData64 + 0x2000), stop, "threshold entry");
    m_jit->service_cold_residency();
    EXPECT_EQ(cached->compiled_code, nullptr);
    EXPECT_EQ(JitCompiler::cold_residency_stats().profiles - r0.profiles, 1u);
    CompiledBlock tier1 = recompile(code);
    ASSERT_NE(tier1.code, nullptr);
    EXPECT_FALSE(m_jit->last_compile_was_tier0());
    const auto r1 = JitCompiler::cold_residency_stats();
    EXPECT_EQ(r1.variant_compiles - r0.variant_compiles, 1u);
    EXPECT_TRUE(sites_of(tier1, JitCompiler::cold_counter_site_word()).empty())
        << "tier 1 must not count toward a second recompile";
    EXPECT_TRUE(tier_sites(tier1).empty());
    run_and_compare(tier1, cpu64(kData64 + 0x2000), stop, "tier 1 rw half");
    run_and_compare(tier1, cpu64(kData64 + 0x100), stop, "tier 1 ro half");
}

/// Whether an A64 instruction writes PSTATE.NZCV, by encoding class (Arm ARM
/// C4.1): ADDS/SUBS (immediate, shifted and extended register), ANDS/BICS
/// (immediate and shifted register), ADCS/SBCS, CCMP/CCMN, FCMP/FCCMP, and
/// MSR NZCV.
bool writes_nzcv(u32 w) {
    const bool s = (w & (1u << 29)) != 0;
    if ((w & 0x1F000000u) == 0x11000000u) return s;              // add/sub imm
    if ((w & 0x1F000000u) == 0x0B000000u) return s;              // add/sub reg
    if ((w & 0x1F800000u) == 0x12000000u) return (w >> 29 & 3) == 3;  // logical imm
    if ((w & 0x1F000000u) == 0x0A000000u) return (w >> 29 & 3) == 3;  // logical reg
    if ((w & 0x1FE00000u) == 0x1A000000u) return s;              // adc/sbc
    if ((w & 0x1FE00000u) == 0x1A400000u) return s;              // ccmp/ccmn
    if ((w & 0x5F203C00u) == 0x1E202000u) return true;           // fcmp
    if ((w & 0x5F200C00u) == 0x1E200400u) return true;           // fccmp
    if ((w & 0xFFFFFFE0u) == 0xD51B4200u) return true;           // msr nzcv
    return false;
}

// A tier site sits right after the body start, where a linked predecessor's
// NZCV may still be live: none of its words may write the flags.
TEST_F(JitIrTierTest, TierSiteNeverWritesTheFlags) {
    if (!gate_open(true)) GTEST_SKIP() << "VITREO_JIT_IR excludes 64-bit blocks";
    TierThreshold tier(8);
    CompiledBlock first{};
    ASSERT_NE(publish(kAlu, first), nullptr);
    ASSERT_TRUE(m_jit->last_compile_was_tier0());
    const u32 tail = JitCompiler::tier_counter_site_word();
    u32 found = 0;
    for (const WordRange& r : block_word_ranges(first)) {
        for (const u32* w = r.begin; w + 3 <= r.end; ++w) {
            if (w[0] != tail || w[1] != kBlrX30) continue;
            const u32* site = w - (JitCompiler::kTierSiteWords - 3);
            ASSERT_GE(site, r.begin);
            for (u32 i = 0; i + 1 < JitCompiler::kTierSiteWords; ++i) {
                EXPECT_FALSE(writes_nzcv(site[i]))
                    << "site word " << i << " = 0x" << std::hex << site[i];
            }
            ++found;
        }
    }
    EXPECT_EQ(found, 1u);
}

// top: adc rax, rbx ; dec rcx ; jnz top -- DEC leaves CF (SDM Vol. 2A DEC),
// so each iteration's ADC reads the previous ADC's carry across the in-block
// loop-back and through the tier site. Threshold 16 under 50 iterations: the
// site's request tail runs on every iteration from the 16th.
TEST_F(JitIrTierTest, CarryCrossesTheTierSiteOnEveryLoopBack) {
    if (!gate_open(true)) GTEST_SKIP() << "VITREO_JIT_IR excludes 64-bit blocks";
    constexpr u32 kThreshold = 16;
    TierThreshold tier(kThreshold);
    const std::vector<u8> loop = {0x48, 0x11, 0xD8, 0x48, 0xFF, 0xC9, 0x75, 0xF8};
    const GuestAddr stop = kCode64 + loop.size();
    CompiledBlock first{};
    ASSERT_NE(publish(loop, first), nullptr);
    ASSERT_TRUE(m_jit->last_compile_was_tier0());
    const std::vector<u32> sites = tier_sites(first);
    ASSERT_EQ(sites.size(), 1u);
    for (u64 k = 0; k < 4; ++k) {
        CpuState in = cpu64(0);
        in.gpr.set64(0, 0xFFFFFFFFFFFFFFF0ull - k);
        in.gpr.set64(3, 0x8000000000000007ull + k * 0x1111);
        in.gpr.set64(1, 50);
        in.flags.set_cf((k & 1) != 0);
        run_and_compare(first, in, stop, "adc loop at tier 0");
        m_jit->service_cold_residency();
    }
}

TEST_F(JitIrTierTest, DISABLED_TierEntryBenchmark) {
    if (!gate_open(true)) GTEST_SKIP() << "VITREO_JIT_IR excludes 64-bit blocks";
    TierThreshold tier(JitCompiler::kMaxIrTierThreshold);
    constexpr u32 iterations = 2048;
    constexpr u32 warmup = 128;
    constexpr u32 executions = 4096;
    constexpr u32 batches = 64;
    constexpr u64 entries = u64{executions} * iterations * batches;
    static_assert(u64{warmup + executions} * iterations <
                  JitCompiler::kMaxIrTierThreshold);
    const std::vector<u8> loop = {0x48, 0xFF, 0xC9, 0x75, 0xFB};
    const GuestAddr stop = kCode64 + loop.size();
    CompiledBlock first{};
    ASSERT_NE(publish(loop, first), nullptr);
    ASSERT_TRUE(m_jit->last_compile_was_tier0());
    const auto sites = tier_sites(first);
    ASSERT_EQ(sites.size(), 1u);

    CpuState cpu = seeded(1);
    cpu.gpr.set64(1, iterations);
    CpuState ref = cpu;
    Interpreter interp(ref, *m_memory);
    for (u32 n = 0; ref.rip != stop && n < 2 * iterations; ++n) {
        const auto result = interp.step();
        ASSERT_TRUE(result == ExecResult::Continue || result == ExecResult::Branch);
    }
    ASSERT_EQ(ref.rip, stop);
    bool valid = true;
    const auto execute = [&] {
        cpu.rip = kCode64;
        cpu.gpr.set64(1, iterations);
        valid &= m_jit->execute(first, cpu) == JitExecResult::Continue;
        valid &= cpu.rip == stop && cpu.gpr.get64(1) == 0;
    };
    for (u32 n = 0; n < warmup; ++n) execute();
    u32* const counter = JitCompiler::tier_counter_base() + sites[0];
    const auto start = std::chrono::steady_clock::now();
    for (u32 batch = 0; batch < batches; ++batch) {
        __atomic_store_n(counter, JitCompiler::kMaxIrTierThreshold - 1,
                         __ATOMIC_RELAXED);
        for (u32 n = 0; n < executions; ++n) execute();
    }
    const double seconds = std::chrono::duration<double>(
        std::chrono::steady_clock::now() - start).count();
    EXPECT_TRUE(valid);
    expect_same_state(cpu, ref, "tier entry benchmark");
    EXPECT_EQ(JitCompiler::tier_counter_value_for_test(sites[0]),
              u64{executions} * iterations);
    std::printf("TIER_ENTRY_BENCH seconds=%.9f entries=%llu ns_per_entry=%.3f\n",
                seconds, static_cast<unsigned long long>(entries),
                seconds * 1e9 / entries);
}

// Blocks that cross the threshold between two dispatcher entries (one linked
// chain) are all serviced by the next one, not only the last to ask.
TEST_F(JitIrTierTest, OneDispatcherEntryServicesEveryBlockThatCrossed) {
    if (!gate_open(true)) GTEST_SKIP() << "VITREO_JIT_IR excludes 64-bit blocks";
    constexpr u32 kThreshold = 4;
    constexpr u32 kBlocks = 3;
    TierThreshold tier(kThreshold);
    // Three distinct one-instruction blocks: add rax, rbx / rcx / rdx.
    const std::vector<u8> codes[kBlocks] = {
        {0x48, 0x01, 0xD8}, {0x48, 0x01, 0xC8}, {0x48, 0x01, 0xD0}};
    const GuestAddr starts[kBlocks] = {kCode64, kCode64 + 0x100, kCode64 + 0x200};
    BasicBlock* cached[kBlocks]{};
    CompiledBlock compiled[kBlocks]{};
    for (u32 b = 0; b < kBlocks; ++b) {
        ASSERT_TRUE(m_memory->write_bytes(starts[b], codes[b].data(), codes[b].size()));
        BasicBlock built = build64(codes[b]);
        built.start_addr = starts[b];  // position-independent encodings
        cached[b] = m_cache->insert(built);
        CompiledBlock* cb = m_jit->compile(*cached[b]);
        ASSERT_NE(cb, nullptr);
        ASSERT_TRUE(m_jit->last_compile_was_tier0());
        compiled[b] = *cb;
        m_jit->publish_compiled_block(*cached[b], *cb);
    }
    const auto s0 = JitCompiler::ir_tier_stats();
    // Interleaved entries past the threshold: a queued block asks once.
    for (u32 k = 0; k < kThreshold + 5; ++k) {
        for (u32 b = 0; b < kBlocks; ++b) {
            CpuState in = seeded(k);
            in.rip = starts[b];
            run_and_compare(compiled[b], in, starts[b] + codes[b].size(), "chain");
        }
    }
    m_jit->service_cold_residency();
    const auto s1 = JitCompiler::ir_tier_stats();
    EXPECT_EQ(s1.requests - s0.requests, kBlocks);
    EXPECT_EQ(s1.withdrawals - s0.withdrawals, kBlocks);
    for (u32 b = 0; b < kBlocks; ++b) {
        EXPECT_EQ(cached[b]->compiled_code, nullptr) << "block " << b;
    }
}

// More blocks cross than one thread's request ring holds: the overflow is
// not lost, it asks again tier_retry_entries() entries later (one entry
// without VITREO_JIT_TIERUP_DRAIN; kTierBackoffEntries with it, so a block
// that finds the ring full no longer calls the tail on every entry).
TEST_F(JitIrTierTest, FullRequestRingRetriesInsteadOfDropping) {
    if (!gate_open(true)) GTEST_SKIP() << "VITREO_JIT_IR excludes 64-bit blocks";
    constexpr u32 kThreshold = 2;
    constexpr u32 kBlocks = JIT_CTX_TIER_REQUEST_RING + 1;
    constexpr u32 kStride = 8;
    TierThreshold tier(kThreshold);
    const std::vector<u8> code = {0x48, 0x01, 0xD8};  // add rax, rbx
    std::vector<BasicBlock*> cached(kBlocks);
    std::vector<CompiledBlock> compiled(kBlocks);
    for (u32 b = 0; b < kBlocks; ++b) {
        const GuestAddr start = kCode64 + GuestAddr{b} * kStride;
        ASSERT_TRUE(m_memory->write_bytes(start, code.data(), code.size()));
        BasicBlock built = build64(code);
        built.start_addr = start;
        cached[b] = m_cache->insert(built);
        CompiledBlock* cb = m_jit->compile(*cached[b]);
        ASSERT_NE(cb, nullptr);
        ASSERT_TRUE(m_jit->last_compile_was_tier0());
        compiled[b] = *cb;
        m_jit->publish_compiled_block(*cached[b], *cb);
    }
    const auto run = [&](u32 b, u64 k) {
        CpuState in = seeded(k);
        in.rip = kCode64 + GuestAddr{b} * kStride;
        run_and_compare(compiled[b], in, in.rip + code.size(), "block");
    };
    const auto s0 = JitCompiler::ir_tier_stats();
    for (u32 k = 0; k < kThreshold; ++k) {
        for (u32 b = 0; b < kBlocks; ++b) run(b, k);
    }
    m_jit->service_cold_residency();
    const auto s1 = JitCompiler::ir_tier_stats();
    EXPECT_EQ(s1.withdrawals - s0.withdrawals, JIT_CTX_TIER_REQUEST_RING);
    const u32 last = kBlocks - 1;
    ASSERT_NE(cached[last]->compiled_code, nullptr) << "the ring held more than it can";

    const u32 retry = JitCompiler::tier_retry_entries();
    for (u32 k = 1; k < retry; ++k) run(last, k);
    m_jit->service_cold_residency();
    EXPECT_NE(cached[last]->compiled_code, nullptr) << "asked before the retry window";
    run(last, retry);
    m_jit->service_cold_residency();
    EXPECT_EQ(JitCompiler::ir_tier_stats().withdrawals - s1.withdrawals, 1u);
    EXPECT_EQ(cached[last]->compiled_code, nullptr);
}

// VITREO_JIT_TIERUP_DRAIN: the entry that queues a tier request leaves W22
// one below the hop budget, so the chain returns to the dispatcher (which
// drains the ring) at its next counted hop instead of up to kMaxLinkedHops
// hops later. Entries that do not ask leave W22 alone, and so does a full
// ring's back-off window, which re-arms for kTierBackoffEntries: a block
// that finds the ring full calls the tail once per window, not per entry.
TEST_F(JitIrTierTest, TierRequestDrainsAtTheNextHopAndFullRingBacksOff) {
    if (!gate_open(true)) GTEST_SKIP() << "VITREO_JIT_IR excludes 64-bit blocks";
    if (!JitCompiler::tierup_drain_enabled()) {
        GTEST_SKIP() << "VITREO_JIT_TIERUP_DRAIN=0";
    }
    constexpr u32 kThreshold = 4;
    TierThreshold tier(kThreshold);
    CompiledBlock cb;
    BasicBlock* cached = publish(kAlu, cb);
    ASSERT_NE(cached, nullptr);
    ASSERT_TRUE(m_jit->last_compile_was_tier0());
    const auto entry = [&](u64 k) {
        CpuState in = seeded(k);
        CpuState jit = in;
        EXPECT_EQ(test::execute_like_dispatcher(*m_jit, cb, jit), JitExecResult::Continue);
        return jit.jit_iters;
    };
    constexpr u32 kForced = JitCompiler::kMaxLinkedHops - 1;  // 0xFFF
    for (u32 k = 0; k + 1 < kThreshold; ++k) {
        EXPECT_LT(entry(k) & 0x1FFFu, kForced) << "entry " << k << " forced a drain";
    }
    const u32 asked = entry(kThreshold);
    EXPECT_GE(asked & 0x1FFFu, kForced) << "the asking entry left the hop budget alone";
    EXPECT_EQ(m_jit->jit_context_for_test().tier_request_count, 1u);
    // Queued (parked): later entries neither ask nor force.
    EXPECT_LT(entry(kThreshold + 1) & 0x1FFFu, kForced);
    EXPECT_EQ(m_jit->jit_context_for_test().tier_request_count, 1u);

    // A full ring: the asking entry still forces the drain, and the site
    // re-arms for the back-off window instead of asking on every entry.
    // Another block (fresh slot), add rax, rdx.
    const std::vector<u8> code2 = {0x48, 0x01, 0xD0};
    const GuestAddr at2 = kCode64 + 0x300;
    ASSERT_TRUE(m_memory->write_bytes(at2, code2.data(), code2.size()));
    BasicBlock built2 = build64(code2);
    built2.start_addr = at2;
    BasicBlock* cached2 = m_cache->insert(built2);
    CompiledBlock* c2 = m_jit->compile(*cached2);
    ASSERT_NE(c2, nullptr);
    ASSERT_TRUE(m_jit->last_compile_was_tier0());
    CompiledBlock cb2 = *c2;
    m_jit->publish_compiled_block(*cached2, *c2);
    m_jit->jit_context_for_test().tier_request_count = JIT_CTX_TIER_REQUEST_RING;
    const auto entry2 = [&](u64 k) {
        CpuState jit = seeded(k);
        jit.rip = at2;
        EXPECT_EQ(test::execute_like_dispatcher(*m_jit, cb2, jit), JitExecResult::Continue);
        return jit.jit_iters;
    };
    for (u32 k = 0; k + 1 < kThreshold; ++k) (void)entry2(k);
    EXPECT_GE(entry2(kThreshold) & 0x1FFFu, kForced) << "full ring did not force a drain";
    u32 forced = 0;
    for (u32 k = 1; k <= JitCompiler::kTierBackoffEntries; ++k) {
        if ((entry2(kThreshold + k) & 0x1FFFu) >= kForced) ++forced;
    }
    EXPECT_EQ(forced, 1u) << "a full ring must ask once per back-off window";
    EXPECT_EQ(m_jit->jit_context_for_test().tier_request_count, JIT_CTX_TIER_REQUEST_RING);
    m_jit->jit_context_for_test().tier_request_count = 0;
}

namespace {

/// LINK_HEAD_PATCH shape: B <entry>; MOVZ W3, #gen; EOR; CBNZ; B <entry>.
[[maybe_unused]] bool head_patched_slot(const u32* g) {
    const auto b_target = [](const u32* at) -> uintptr_t {
        if ((*at & 0xFC000000u) != 0x14000000u) return 0;
        const i32 imm26 = static_cast<i32>(*at << 6) >> 6;
        return reinterpret_cast<uintptr_t>(at) +
               static_cast<intptr_t>(imm26) * 4;
    };
    const u32 movz_w3 = arm64::movz_w(3, 0);
    if ((g[1] & 0xFFE0001Fu) != movz_w3) return false;
    const uintptr_t head = b_target(g);
    return head != 0 && head == b_target(g + 4);
}

/// The generation word of every direct-link slot in `cb` whose B reaches
/// `entry` (test_jit_link_patch.cpp's helper).
std::vector<const u32*> slots_into(const CompiledBlock& cb, uintptr_t entry) {
    const u32 load_gen = arm64::ldr_w_uoff(
        17, REG_JIT_CTX, offsetof(JitContext, link_generation) >> 2);
    std::vector<const u32*> out;
    for (const WordRange& range : block_word_ranges(cb)) {
        for (const u32* g = range.begin; range.end - g >= 5; ++g) {
            // VITREO_JIT_LINK_HEAD_PATCH (default on): a current forward
            // slot's LDR head is patched to the same B as its slot word.
            if (*g != load_gen && !head_patched_slot(g)) continue;
            const u32 b = g[4];
            if ((b & 0xFC000000u) != 0x14000000u) continue;
            const i32 imm26 = static_cast<i32>(b << 6) >> 6;
            if (reinterpret_cast<uintptr_t>(g + 4) +
                    static_cast<intptr_t>(imm26) * 4 == entry) {
                out.push_back(g + 1);
            }
        }
    }
    return out;
}

struct LinkOn {
    LinkOn() { JitCompiler::enable_jit_link(); }
    ~LinkOn() { JitCompiler::disable_jit_link(); }
};

}  // namespace

// A block that tiers up is linked back into its callers when its tier-1
// code is published: the withdrawal fails the caller's edge closed, the
// promoted publish patches the same edge to the tier-1 entry, and the
// chain then runs the tier-1 code with the interpreter's result.
TEST_F(JitIrTierTest, PromotedBlockIsRelinkedIntoItsCallers) {
    if (!gate_open(true)) GTEST_SKIP() << "VITREO_JIT_IR excludes 64-bit blocks";
    LinkOn link;
    constexpr u32 kThreshold = 4;
    TierThreshold tier(kThreshold);
    // S: add rax, rbx ; jmp T          T: add rax, rcx ; jmp T+0x100
    const std::vector<u8> s_code = {0x48, 0x01, 0xD8, 0xE9, 0xF8, 0x00, 0x00, 0x00};
    const std::vector<u8> t_code = {0x48, 0x01, 0xC8, 0xE9, 0xF8, 0x00, 0x00, 0x00};
    const GuestAddr s_at = kCode64, t_at = kCode64 + 0x100, end_at = kCode64 + 0x200;
    ASSERT_TRUE(m_memory->write_bytes(s_at, s_code.data(), s_code.size()));
    ASSERT_TRUE(m_memory->write_bytes(t_at, t_code.data(), t_code.size()));
    const auto place = [&](const std::vector<u8>& code, GuestAddr at) {
        BasicBlock b = build64(code);
        b.start_addr = at;
        return m_cache->insert(b);
    };
    BasicBlock* s_blk = place(s_code, s_at);
    CompiledBlock* s_cb = m_jit->compile(*s_blk);
    ASSERT_NE(s_cb, nullptr);
    const CompiledBlock source = *s_cb;
    m_jit->publish_compiled_block(*s_blk, *s_cb);
    BasicBlock* t_blk = place(t_code, t_at);
    CompiledBlock* t_cb = m_jit->compile(*t_blk);
    ASSERT_NE(t_cb, nullptr);
    ASSERT_TRUE(m_jit->last_compile_was_tier0());
    CompiledBlock target0 = *t_cb;
    m_jit->publish_compiled_block(*t_blk, *t_cb);
    const auto t0_entry = reinterpret_cast<uintptr_t>(target0.link_entry());
    const std::vector<const u32*> edge = slots_into(source, t0_entry);
    ASSERT_FALSE(edge.empty()) << "S was never linked into tier-0 T";

    for (u32 k = 0; k < kThreshold; ++k) {
        CpuState in = seeded(k);
        in.rip = t_at;
        EXPECT_EQ(test::execute_like_dispatcher(*m_jit, target0, in),
                  JitExecResult::Continue);
    }
    m_jit->service_cold_residency();
    ASSERT_EQ(t_blk->compiled_code, nullptr) << "T was not withdrawn for tier-up";
    for (const u32* g : edge) EXPECT_EQ(*g, arm64::movz_w(3, 0)) << "edge not failed closed";

    // The withdrawal dropped the cached block's decoded array; the
    // dispatcher re-decodes, as this does.
    BasicBlock t_fresh = build64(t_code);
    t_fresh.start_addr = t_at;
    CompiledBlock* t1_cb = m_jit->compile(t_fresh);
    ASSERT_NE(t1_cb, nullptr);
    ASSERT_FALSE(m_jit->last_compile_was_tier0()) << "T did not compile tier 1";
    const CompiledBlock target1 = *t1_cb;
    m_jit->publish_compiled_block(*t_blk, *t1_cb);
    const std::vector<const u32*> relinked =
        slots_into(source, reinterpret_cast<uintptr_t>(target1.link_entry()));
    ASSERT_FALSE(relinked.empty()) << "S's edge was not relinked to tier-1 T";
    const u32 gen = JitCompiler::link_generation_for_test();
    for (const u32* g : relinked) EXPECT_EQ(*g, arm64::movz_w(3, static_cast<u16>(gen)));

    // The chain S -> T(tier 1) gives the interpreter's result.
    CompiledBlock src = source;
    run_and_compare(src, seeded(7), end_at, "S -> tier-1 T");
}

// Past the counter-slot cap a block stays at tier 0 with no counter: it is
// neither compiled with the IR up front nor ever asked to tier up.
TEST_F(JitIrTierTest, SlotCapLeavesTierZeroUncounted) {
    if (!gate_open(true)) GTEST_SKIP() << "VITREO_JIT_IR excludes 64-bit blocks";
    constexpr u32 kThreshold = 4;
    TierThreshold tier(kThreshold);
    struct SlotLimit {
        SlotLimit() {
            JitCompiler::set_tier_slot_limit_for_test(
                JitCompiler::tier_slots_used_for_test());
        }
        ~SlotLimit() { JitCompiler::set_tier_slot_limit_for_test(0); }
    } limit;
    const auto s0 = JitCompiler::ir_tier_stats();
    CompiledBlock first{};
    BasicBlock* cached = publish(kAlu, first);
    ASSERT_NE(cached, nullptr);
    EXPECT_TRUE(m_jit->last_compile_was_tier0());
    EXPECT_FALSE(m_jit->ir_emit_active()) << "the cap must not mean IR on first compile";
    EXPECT_TRUE(tier_sites(first).empty()) << "an uncounted site was left callable";
    EXPECT_EQ(JitCompiler::ir_tier_stats().uncounted - s0.uncounted, 1u);
    // Generated code is never stored, so it does not carry the site at all.
    EXPECT_FALSE(JitCompiler::has_unbound_tier_site(
        static_cast<const u32*>(first.code), first.code_size / sizeof(u32)));
    EXPECT_EQ(JitCompiler::ir_tier_stats().tier0_compiles, s0.tier0_compiles);
    for (u32 k = 0; k < 4 * kThreshold; ++k) {
        run_and_compare(first, seeded(k), kCode64 + kAlu.size(), "uncounted tier 0");
        m_jit->service_cold_residency();
    }
    EXPECT_EQ(JitCompiler::ir_tier_stats().requests, s0.requests);
    EXPECT_NE(cached->compiled_code, nullptr);
}

// Sites count with a plain load and store. A thread between the two when
// another one's request is served writes back the queued counter it had read,
// and its own request must still come: the hottest loops have the most threads
// in that window. The same translation adopted again after its tier-1 code was
// dropped must be withdrawn again, too.
TEST_F(JitIrTierTest, ALostCounterResetOnlyDelaysTheOtherThread) {
    if (!gate_open(true)) GTEST_SKIP() << "VITREO_JIT_IR excludes 64-bit blocks";
    JitCompileMemo::clear_compile_memo();
    JitCompileMemo::enable_compile_memo();
    constexpr u32 kThreshold = 8;
    TierThreshold tier(kThreshold);
    CompiledBlock first{};
    BasicBlock* cached = publish(kAlu, first);
    ASSERT_NE(cached, nullptr);
    const auto sites = tier_sites(first);
    ASSERT_EQ(sites.size(), 1u);
    const u32 slot = sites[0];
    u32* const counter = JitCompiler::tier_counter_base() + slot;

    JitCompiler other(*m_memory);
    BlockCache other_cache;
    other.set_block_cache(&other_cache);
    BasicBlock* other_cached = other_cache.insert(build64(kAlu));
    CompiledBlock* shared = other.compile(*other_cached);
    ASSERT_NE(shared, nullptr);
    ASSERT_EQ(shared->code, first.code) << "the memo did not share the tier-0 code";
    CompiledBlock theirs = *shared;
    other.publish_compiled_block(*other_cached, theirs);

    const auto enter = [&](JitCompiler& jit, CompiledBlock& cb) {
        CpuState in = seeded(3);
        ASSERT_EQ(test::execute_like_dispatcher(jit, cb, in), JitExecResult::Continue);
    };
    for (u32 k = 0; k < kThreshold; ++k) enter(*m_jit, first);
    const u32 queued = __atomic_load_n(counter, __ATOMIC_RELAXED);
    ASSERT_GT(queued, 0u);
    m_jit->service_cold_residency();
    ASSERT_EQ(cached->compiled_code, nullptr) << "the asking thread kept tier 0";
    ASSERT_EQ(__atomic_load_n(counter, __ATOMIC_RELAXED), 0u);

    // The other thread had read the queued counter: its store lands now.
    __atomic_store_n(counter, queued - 1, __ATOMIC_RELAXED);
    u32 entries = 0;
    while (other_cached->compiled_code != nullptr && entries < 100000) {
        enter(other, theirs);
        other.service_cold_residency();
        ++entries;
    }
    EXPECT_LE(entries, 4096u) << "the other thread stays at tier 0";

    // Adopted once more: this thread has withdrawn the identity before.
    m_jit->publish_compiled_block(*cached, first);
    ASSERT_NE(cached->compiled_code, nullptr);
    __atomic_store_n(counter, 0u, __ATOMIC_RELAXED);
    enter(*m_jit, first);
    m_jit->service_cold_residency();
    EXPECT_EQ(cached->compiled_code, nullptr) << "withdrawn only once per thread";
}

// A hot block whose IR declines converges on an UNCOUNTED tier-0 translation.
// The tier-up compile is abandoned before emitting anything and its retry
// compiles tier 0 without a counter site (keyed apart in the memo, so it does
// not adopt the counted code). A second thread still running the counted
// translation asks on its next entry -- the counter was zeroed -- and its
// request for the declined identity withdraws that translation instead of
// parking the counter; its next compile adopts the uncounted code. After
// that no entry touches the slot. Parking used to leave the inline
// load/decrement/store of the shared slot on every entry of every thread.
TEST_F(JitIrTierTest, IrDeclineAtTierUpConvergesOnAnUncountedTierZero) {
    if (!gate_open(true)) GTEST_SKIP() << "VITREO_JIT_IR excludes 64-bit blocks";
    // Candidates the Tier-1 frontend or backend may not lower; the first one
    // this build declines is used (asserted below, not assumed).
    // Each is deterministic and defines every RFLAGS bit it changes.
    const std::vector<std::vector<u8>> candidates = {
        {0xD9, 0xE8},                    // fld1
        {0xF2, 0x0F, 0x38, 0xF1, 0xC3},  // crc32 eax, ebx
        {0x66, 0x0F, 0x38, 0x00, 0xC1},  // pshufb xmm0, xmm1
        {0x48, 0x0F, 0xC8},              // bswap rax
        {0xF3, 0x48, 0x0F, 0xB8, 0xC3},  // popcnt rax, rbx
    };
    std::vector<u8> code;
    {
        TierThreshold untiered(0);
        for (const std::vector<u8>& c : candidates) {
            ASSERT_TRUE(m_memory->write_bytes(kCode64, c.data(), c.size()));
            BasicBlock b = build64(c);
            if (b.instruction_count == 0) continue;
            CompiledBlock* cb = m_jit->compile(b);
            if (cb != nullptr && !m_jit->ir_emit_active()) {
                code = c;
                break;
            }
        }
    }
    if (code.empty()) GTEST_SKIP() << "the IR lowers every candidate";
    m_cache = std::make_unique<BlockCache>();
    m_jit->set_block_cache(m_cache.get());
    JitCompileMemo::clear_compile_memo();
    JitCompileMemo::enable_compile_memo();

    constexpr u32 kThreshold = 8;
    TierThreshold tier(kThreshold);
    const GuestAddr stop = kCode64 + code.size();
    CompiledBlock first{};
    BasicBlock* cached = publish(code, first);
    ASSERT_NE(cached, nullptr);
    ASSERT_TRUE(m_jit->last_compile_was_tier0());
    ASSERT_EQ(tier_sites(first).size(), 1u);

    // A second thread runs the same counted translation from the memo.
    JitCompiler other(*m_memory);
    BlockCache other_cache;
    other.set_block_cache(&other_cache);
    BasicBlock* other_cached = other_cache.insert(build64(code));
    CompiledBlock* shared = other.compile(*other_cached);
    ASSERT_NE(shared, nullptr);
    ASSERT_EQ(shared->code, first.code) << "the memo did not share the tier-0 code";
    CompiledBlock shared_copy = *shared;
    other.publish_compiled_block(*other_cached, *shared);

    const auto s0 = JitCompiler::ir_tier_stats();
    for (u32 k = 1; k <= kThreshold; ++k) {
        run_and_compare(first, seeded(k), stop, "tier 0");
        m_jit->service_cold_residency();
    }
    ASSERT_EQ(cached->compiled_code, nullptr) << "the threshold must withdraw";

    BasicBlock redo = build64(code);
    CompiledBlock* again = m_jit->compile(redo);
    ASSERT_NE(again, nullptr);
    const auto s1 = JitCompiler::ir_tier_stats();
    EXPECT_EQ(s1.declines - s0.declines, 1u);
    EXPECT_EQ(s1.tier1_compiles, s0.tier1_compiles);
    EXPECT_EQ(s1.tier0_compiles, s0.tier0_compiles) << "a counted retry";
    EXPECT_EQ(s1.uncounted - s0.uncounted, 1u) << "the retry is not uncounted";
    EXPECT_TRUE(m_jit->last_compile_was_tier0());
    EXPECT_NE(again->code, first.code) << "the counted translation was adopted";
    EXPECT_TRUE(tier_sites(*again).empty()) << "the retry kept a counter site";
    CompiledBlock uncounted = *again;
    m_jit->publish_compiled_block(*cached, *again);

    // The other thread's next entry asks; its request withdraws the counted
    // translation rather than parking the shared counter.
    {
        CpuState in = seeded(40);
        CpuState ref = in;
        {
            Interpreter interp(ref, *m_memory);
            for (u32 n = 0; ref.rip != stop && n < 1000; ++n) {
                const ExecResult r = interp.step();
                ASSERT_TRUE(r == ExecResult::Continue || r == ExecResult::Branch);
            }
        }
        CpuState jit = in;
        ASSERT_EQ(test::execute_like_dispatcher(other, shared_copy, jit),
                  JitExecResult::Continue);
        expect_same_state(jit, ref, "other thread, counted tier 0");
    }
    other.service_cold_residency();
    const auto s2 = JitCompiler::ir_tier_stats();
    EXPECT_EQ(s2.parked, s1.parked) << "the counter was parked, not released";
    EXPECT_EQ(s2.withdrawals - s1.withdrawals, 1u);
    EXPECT_EQ(other_cached->compiled_code, nullptr);
    CompiledBlock* swapped = other.compile(*other_cached);
    ASSERT_NE(swapped, nullptr);
    EXPECT_EQ(swapped->code, uncounted.code) << "the uncounted code was not adopted";
    EXPECT_TRUE(tier_sites(*swapped).empty());
    EXPECT_EQ(JitCompiler::ir_tier_stats().declines, s1.declines);

    // From here on no entry of either thread reaches the counter.
    for (u32 k = 0; k < 4 * kThreshold; ++k) {
        run_and_compare(uncounted, seeded(60 + k), stop, "uncounted tier 0");
        m_jit->service_cold_residency();
        other.service_cold_residency();
    }
    EXPECT_EQ(JitCompiler::ir_tier_stats().requests, s2.requests);

    // With no memo record left, the identity compiles straight to an
    // uncounted tier 0 without building the IR again.
    JitCompileMemo::clear_compile_memo();
    CompiledBlock fresh = recompile(code);
    ASSERT_NE(fresh.code, nullptr);
    EXPECT_TRUE(m_jit->last_compile_was_tier0());
    EXPECT_TRUE(tier_sites(fresh).empty());
    EXPECT_EQ(JitCompiler::ir_tier_stats().declines, s1.declines);
    run_and_compare(fresh, seeded(99), stop, "uncounted tier 0");
}

// A block the IR declines at its tier-up compiles to an uncounted tier 0,
// which still carries cold-entry counters. Its residency request must
// withdraw it (VITREO_JIT_RESIDENCY_REWITHDRAW): the tier-up already used
// the plain identity's once-per-thread withdrawal, and sharing that key left
// every counted piece entry calling the cold-counter tail forever.
TEST_F(JitIrTierTest, DeclinedTierZeroResidencyRequestStillWithdraws) {
    if (!gate_open(true)) GTEST_SKIP() << "VITREO_JIT_IR excludes 64-bit blocks";
    if (!JitCompiler::residency_rewithdraw_enabled()) {
        GTEST_SKIP() << "VITREO_JIT_RESIDENCY_REWITHDRAW=0";
    }
    ResidencyOn on(*m_jit);
    // <declined insn> ; cmp rdx, rcx ; jne +0x10. The arm stays cold (not
    // taken) through the tier-up, so the declined retry keeps its counter,
    // then turns hot.
    const std::vector<std::vector<u8>> candidates = {
        {0xD9, 0xE8},                    // fld1
        {0xF2, 0x0F, 0x38, 0xF1, 0xC3},  // crc32 eax, ebx
        {0x66, 0x0F, 0x38, 0x00, 0xC1},  // pshufb xmm0, xmm1
        {0x48, 0x0F, 0xC8},              // bswap rax
        {0xF3, 0x48, 0x0F, 0xB8, 0xC3},  // popcnt rax, rbx
    };
    const std::vector<u8> tail = {0x48, 0x39, 0xCA, 0x75, 0x10};
    std::vector<u8> code;
    {
        TierThreshold untiered(0);
        for (const std::vector<u8>& c : candidates) {
            std::vector<u8> b = c;
            b.insert(b.end(), tail.begin(), tail.end());
            ASSERT_TRUE(m_memory->write_bytes(kCode64, b.data(), b.size()));
            BasicBlock bb = build64(b);
            if (bb.instruction_count != 3) continue;
            CompiledBlock* cb = m_jit->compile(bb);
            if (cb != nullptr && !m_jit->ir_emit_active()) {
                code = b;
                break;
            }
        }
    }
    if (code.empty()) GTEST_SKIP() << "the IR lowers every candidate";
    m_cache = std::make_unique<BlockCache>();
    m_jit->set_block_cache(m_cache.get());
    JitCompileMemo::clear_compile_memo();
    JitCompileMemo::enable_compile_memo();  // the declined retry is tier 0

    constexpr u32 kThreshold = 8;
    TierThreshold tier(kThreshold);
    const auto enter = [&](const CompiledBlock& c, u64 k, bool taken) {
        CompiledBlock copy = c;
        CpuState jit = seeded(k);
        jit.gpr.set64(1, 0x5555u + k);              // rcx
        jit.gpr.set64(2, taken ? 0x7777u : 0x5555u + k);  // rdx
        EXPECT_EQ(test::execute_like_dispatcher(*m_jit, copy, jit), JitExecResult::Continue);
        EXPECT_EQ(jit.rip, kCode64 + code.size() + (taken ? 0x10 : 0)) << "wrong arm";
    };
    CompiledBlock first{};
    BasicBlock* cached = publish(code, first);
    ASSERT_NE(cached, nullptr);
    ASSERT_TRUE(m_jit->last_compile_was_tier0());
    for (u32 k = 1; k <= kThreshold; ++k) {
        enter(first, k, false);
        m_jit->service_cold_residency();
    }
    ASSERT_EQ(cached->compiled_code, nullptr) << "the threshold must withdraw";

    const auto s0 = JitCompiler::ir_tier_stats();
    BasicBlock redo = build64(code);
    CompiledBlock* again = m_jit->compile(redo);
    ASSERT_NE(again, nullptr);
    const auto s1 = JitCompiler::ir_tier_stats();
    ASSERT_TRUE(m_jit->last_compile_was_tier0())
        << "candidate bytes " << code.size() << " declines +" << (s1.declines - s0.declines)
        << " tier1 +" << (s1.tier1_compiles - s0.tier1_compiles) << " ir "
        << m_jit->ir_emit_active() << " profiles "
        << JitCompiler::cold_residency_stats().profiles;
    ASSERT_EQ(s1.uncounted - s0.uncounted, 1u);
    const CompiledBlock uncounted = *again;
    if (sites_of(uncounted, JitCompiler::cold_counter_site_word()).empty()) {
        GTEST_SKIP() << "the declined retry has no counted cold piece";
    }
    m_jit->publish_compiled_block(*cached, *again);

    const auto r0 = JitCompiler::cold_residency_stats();
    for (u32 k = 0; k < JitCompiler::kColdEntryThreshold &&
                    cached->compiled_code != nullptr; ++k) {
        enter(uncounted, 100 + k, true);
        m_jit->service_cold_residency();
    }
    EXPECT_EQ(cached->compiled_code, nullptr)
        << "the residency request did not withdraw the declined tier 0";
    EXPECT_EQ(JitCompiler::cold_residency_stats().withdrawals - r0.withdrawals, 1u);

    // The variant counts nothing more, and runs the same code path.
    BasicBlock variant_bb = build64(code);
    CompiledBlock* variant = m_jit->compile(variant_bb);
    ASSERT_NE(variant, nullptr);
    EXPECT_TRUE(sites_of(*variant, JitCompiler::cold_counter_site_word()).empty());
    EXPECT_TRUE(tier_sites(*variant).empty());
    enter(*variant, 7, true);
    enter(*variant, 8, false);
}

class JitIrTier32Test : public JitLinearTest {
protected:
    ScopedCompileMemoIsolation m_memo;
};

TEST_F(JitIrTier32Test, CountedStoreDefersSplitUntilPromotion) {
    if (!gate_open(false) || !environment_flag_enabled("VITREO_JIT_SPLIT_COLD", true)) {
        GTEST_SKIP() << "requires x86 tiering and split cold placement";
    }
    constexpr u32 kThreshold = 2;
    TierThreshold tier(kThreshold);
    const std::vector<u8> code = {0x89, 0x03};  // mov [ebx], eax
    ASSERT_TRUE(m_memory->write_bytes(kCode, code.data(), code.size()));
    const BasicBlock decoded = build_block(code);
    BasicBlock* cached = m_cache->insert(decoded);
    CompiledBlock* first = m_jit->compile(*cached);
    ASSERT_NE(first, nullptr);
    ASSERT_TRUE(m_jit->last_compile_was_tier0());
    const bool defer = environment_flag_enabled("VITREO_JIT_DEFER_TIER0_SPLIT", true);
    EXPECT_EQ(first->cold_size == 0, defer);
    m_jit->publish_compiled_block(*cached, *first);

    for (u32 i = 0; i < kThreshold; ++i) {
        CpuState cpu;
        init_cpu(cpu);
        cpu.gpr.set32(static_cast<u8>(RegIndex::RBX), static_cast<u32>(kData));
        cpu.gpr.set32(static_cast<u8>(RegIndex::RAX), 0x12AB3456);
        ASSERT_EQ(test::execute_like_dispatcher(*m_jit, *first, cpu),
                  JitExecResult::Continue);
        ASSERT_FALSE(cpu.pending_raise.active);
        EXPECT_EQ(m_memory->read_u32(kData).value_or(0), 0x12AB3456u);
        m_jit->service_cold_residency();
    }
    EXPECT_EQ(cached->compiled_code, nullptr);
    CompiledBlock* promoted = m_jit->compile(decoded);
    ASSERT_NE(promoted, nullptr);
    EXPECT_FALSE(m_jit->last_compile_was_tier0());
    EXPECT_GT(promoted->cold_size, 0u);
}

TEST_F(JitIrTier32Test, MidBlockLoopBackCountsEveryIteration) {
    if (!gate_open(false)) GTEST_SKIP() << "VITREO_JIT_IR excludes 32-bit blocks";
    constexpr u32 kThreshold = 16;
    TierThreshold tier(kThreshold);
    // mov ecx, 50 ; top: dec ecx ; jnz top -- the loop header is mid-block.
    const std::vector<u8> code = {0xB9, 0x32, 0x00, 0x00, 0x00, 0x49, 0x75, 0xFD};
    ASSERT_TRUE(m_memory->write_bytes(kCode, code.data(), code.size()));
    BasicBlock* cached = m_cache->insert(build_block(code));
    CompiledBlock* cb = m_jit->compile(*cached);
    ASSERT_NE(cb, nullptr);
    CompiledBlock first = *cb;
    m_jit->publish_compiled_block(*cached, *cb);
    if (!m_jit->last_compile_was_tier0()) GTEST_SKIP() << "block not linear 32-bit";
    const std::vector<u32> sites = tier_sites(first);
    ASSERT_EQ(sites.size(), 2u) << "body start and the mid-block loop-back";
    ASSERT_EQ(sites[0], sites[1]) << "one slot per translation";
    u32 preserved_sites = 0;
    for (const WordRange& range : block_word_ranges(first)) {
        for (const u32* site = range.begin;
             site + JitCompiler::kTierSiteWords <= range.end; ++site) {
            if (site[8] == JitCompiler::tier_counter_site_word() &&
                site[9] == kBlrX30 &&
                site[0] == arm64::str_x_uoff(
                    16, REG_JIT_CTX, JIT_CTX_OFF_COLD_COUNTER_SAVE >> 3)) {
                ++preserved_sites;
            }
        }
    }
    EXPECT_GE(preserved_sites, 1u) << "mid-block sites must still preserve X16";

    CpuState ref;
    init_cpu(ref);
    {
        Interpreter interp(ref, *m_memory);
        while (ref.rip != kCode + code.size()) {
            const ExecResult r = interp.step();
            ASSERT_TRUE(r == ExecResult::Continue || r == ExecResult::Branch);
        }
    }
    CpuState jit;
    init_cpu(jit);
    ASSERT_EQ(test::execute_like_dispatcher(*m_jit, first, jit), JitExecResult::Continue);
    expect_same_state(jit, ref, "x86 loop at tier 0");
    EXPECT_GE(JitCompiler::tier_counter_value_for_test(sites[0]), kThreshold);
    m_jit->service_cold_residency();
    EXPECT_EQ(cached->compiled_code, nullptr) << "a hot mid-block loop must tier up";
}

namespace {
// AMD APM vol. 1, near CALL and RET. Compare the pushed return address
// independently before executing RET, including the stack cleanup form.
void check_single_pass_calls(JitCompiler& jit, GuestMemory& memory, bool wide,
                             GuestAddr base, GuestAddr stack) {
    if (!gate_open(wide) || std::getenv("VITREO_JIT_IR_TIER_THRESHOLD"))
        GTEST_SKIP() << "requires default tiering with the IR gate open";
    const u8 call[] = {0xb8, 42, 0, 0, 0, 0xe8, 6, 0, 0, 0};
    const u8 ret[] = {0xc2, 8, 0};
    ASSERT_TRUE(memory.write_bytes(base, call, sizeof(call)));
    ASSERT_TRUE(memory.write_bytes(base + 16, ret, sizeof(ret)));
    auto caller = cli::decode_basic_block(memory, base, wide);
    auto callee = cli::decode_basic_block(memory, base + 16, wide);
    ASSERT_TRUE(caller.short_dynamic_transfer);
    ASSERT_TRUE(callee.short_dynamic_transfer);
    ASSERT_TRUE(cli::decode_basic_block(memory, base, wide).short_dynamic_transfer);
    CompiledBlock compiled[2]{};
    unsigned index = 0;
    for (auto* block : {&caller, &callee}) {
        auto* cb = jit.compile(*block);
        ASSERT_NE(cb, nullptr);
        ASSERT_TRUE(jit.last_compile_was_tier0());
        ASSERT_TRUE(tier_sites(*cb).empty());
        compiled[index++] = *cb;
        jit.publish_compiled_block(*block, *cb);
    }
    const auto before = JitCompiler::ir_tier_stats();
    const usize width = wide ? 8u : 4u;
    for (u32 i = 0; i <= JitCompiler::kDynamicCodeIrTierThreshold; ++i) {
        CpuState cpu;
        if (wide) cpu.init_long_mode();
        else cpu.init_protected_mode();
        cpu.rip = base;
        cpu.gpr.rsp = stack;
        CpuState ref = cpu;
        Interpreter interp(ref, memory);
        ASSERT_EQ(interp.step(), ExecResult::Continue);
        ASSERT_EQ(interp.step(), ExecResult::Branch);
        std::array<Byte, 8> expected{}, actual{};
        ASSERT_TRUE(memory.read_bytes(stack - width, expected.data(), width));
        ASSERT_TRUE(memory.write_bytes(stack - width, actual.data(), width));
        ASSERT_EQ(test::execute_like_dispatcher(jit, compiled[0], cpu), JitExecResult::Continue);
        ASSERT_TRUE(memory.read_bytes(stack - width, actual.data(), width));
        ASSERT_EQ(actual, expected);
        expect_same_state(cpu, ref, "near call");
        ASSERT_EQ(interp.step(), ExecResult::Branch);
        ASSERT_EQ(test::execute_like_dispatcher(jit, compiled[1], cpu), JitExecResult::Continue);
        expect_same_state(cpu, ref, "near return");
        jit.service_cold_residency();
    }
    EXPECT_EQ(JitCompiler::ir_tier_stats().requests, before.requests);
    TierThreshold forced(8);
    auto fresh = cli::decode_basic_block(memory, base, wide);
    auto* counted = jit.compile(fresh);
    ASSERT_NE(counted, nullptr);
    EXPECT_FALSE(tier_sites(*counted).empty());
}

void check_unlinked_transfer(JitCompiler& jit, GuestMemory& memory, bool wide,
                             GuestAddr base, GuestAddr stack) {
    LinkOn link;
    // The x86 stencil uses a software return stack for CALL and has a
    // direct slot for JMP. The x64 CALL itself has a direct slot.
    const u8 transfer[] = {static_cast<u8>(wide ? 0xe8 : 0xe9), 6, 0, 0, 0};
    const auto edge = wide ? JitCompiler::LinkEdge::CallRel
                           : JitCompiler::LinkEdge::JmpRel;
    ASSERT_TRUE(memory.write_bytes(base, transfer, sizeof(transfer)));
    auto caller = cli::decode_basic_block(memory, base, wide);
    auto* block = jit.compile(caller);
    ASSERT_NE(block, nullptr);
    CompiledBlock compiled = *block;
    jit.publish_compiled_block(caller, *block);
    // The initial B and the generation miss must reach the same fallback.
    // Compare the placement with identical bytes on a clean image page.
    if (!std::getenv("VITREO_JIT_SPLIT_COLD") &&
        !std::getenv("VITREO_JIT_IR_TIER_THRESHOLD") &&
        !std::getenv("VITREO_JIT_NATIVE_CALLRET_ARENA") &&
        JitCompiler::link_edge_enabled(edge)) {
        const auto check_slot = [](const CompiledBlock& cb, bool cold) {
            const auto start = reinterpret_cast<uintptr_t>(cb.cold_code());
            for (const auto& range : block_word_ranges(cb)) {
                for (const u32* site = range.begin; site < range.end; ++site) {
                    const auto target = reinterpret_cast<uintptr_t>(site);
                    for (const u32* slot : slots_into(cb, target)) {
                        const u32* miss = slot + 2;
                        EXPECT_EQ(*miss, arm64::cbnz_w(3, static_cast<i32>(
                            target - reinterpret_cast<uintptr_t>(miss))));
                        EXPECT_EQ(target >= start && target - start < cb.cold_size, cold);
                        return;
                    }
                }
            }
            FAIL() << "missing direct-link slot";
        };
        const char* policy = std::getenv("VITREO_JIT_COLD_LINK_FALLBACK");
        check_slot(compiled, !policy || std::strcmp(policy, "0") != 0);
        // The x86 image IR can lower a lone JMP without a patch slot.
        // Check that image with the stencil gate (VITREO_JIT_IR=0).
        if (wide || !gate_open(false)) {
            const GuestAddr pc = base + GUEST_PAGE_SIZE;
            ASSERT_TRUE(memory.write_bytes(pc, transfer, sizeof(transfer)));
            memory.images().register_image(GuestImageIdentity{pc, pc + GUEST_PAGE_SIZE, 0x525ull, pc});
            auto image = cli::decode_basic_block(memory, pc, wide);
            auto* image_cb = jit.compile(image);
            ASSERT_NE(image_cb, nullptr);
            check_slot(*image_cb, policy && std::strcmp(policy, "0") != 0);
        }
    }
    CpuState cpu;
    if (wide) cpu.init_long_mode();
    else cpu.init_protected_mode();
    cpu.rip = base;
    cpu.gpr.rsp = stack;
    CpuState ref = cpu;
    Interpreter interp(ref, memory);
    ASSERT_EQ(interp.step(), ExecResult::Branch);
    const usize width = wide ? 8u : 4u;
    std::array<Byte, 8> expected{}, actual{};
    ASSERT_TRUE(memory.read_bytes(stack - width, expected.data(), width));
    ASSERT_TRUE(memory.write_bytes(stack - width, actual.data(), width));
    ASSERT_EQ(test::execute_like_dispatcher(jit, compiled, cpu), JitExecResult::Continue);
    ASSERT_TRUE(memory.read_bytes(stack - width, actual.data(), width));
    EXPECT_EQ(actual, expected);
    expect_same_state(cpu, ref, "unlinked direct transfer");
}
} // namespace

TEST_F(JitLinearTest, GeneratedTransferColdFallback) {
    check_unlinked_transfer(*m_jit, *m_memory, false, kCode, kData + 256);
}

TEST_F(JitLinear64Test, GeneratedTransferColdFallback) {
    check_unlinked_transfer(*m_jit, *m_memory, true, kCode64, kData64 + 256);
}

TEST_F(JitLinearTest, SinglePassGeneratedCallAndReturn) {
    check_single_pass_calls(*m_jit, *m_memory, false, kCode, kData + 256);
}

TEST_F(JitLinear64Test, SinglePassGeneratedCallAndReturn) {
    check_single_pass_calls(*m_jit, *m_memory, true, kCode64, kData64 + 256);
}

// NASM bits 64: lea rdx,[rel $+128] / mov eax,[rbx+8] / add eax,777 /
// mov r8,rdx / mov r9,rax / mov r10,rdx / call $+512.
TEST_F(JitIrTierTest, DecodedPlanRebindsRipDisplacementLiteralAndCall) {
    if (!gate_open(true)) GTEST_SKIP();
    TierThreshold threshold(1);
    u8 code[] = {0x48, 0x8d, 0x15, 0x79, 0x0, 0x0, 0x0, 0x8b, 0x43, 0x8,
                 0x5, 0x9, 0x3, 0x0, 0x0, 0x49, 0x89, 0xd0, 0x49, 0x89,
                 0xc1, 0x49, 0x89, 0xd2, 0xe8, 0xfb, 0x1, 0x0, 0x0};
    const auto stack = kData64 + 0x3000;
    ASSERT_TRUE(m_memory->write_u32(kData64 + 8, 42));
    ASSERT_TRUE(m_memory->write_u32(kData64 + 12, 99));
    for (u32 i = 0; i < 5; ++i) {
        SCOPED_TRACE(i);
        const auto pc = kCode64 + i * 128;
        code[9] = i == 3 ? 12 : 8;
        const u32 literal = i == 4 ? 0xffffffffu : 777 + i;
        std::memcpy(code + 11, &literal, sizeof literal);
        ASSERT_TRUE(m_memory->write_bytes(pc, code, sizeof code));
        auto block = cli::decode_basic_block(*m_memory, pc, true);
        const auto before = ir::decoded_plan_replays();
        auto* cb = m_jit->compile(block);
        ASSERT_NE(cb, nullptr);
        ASSERT_TRUE(m_jit->ir_emit_active());
        if (i >= 2 && !std::getenv("VITREO_JIT_DECODED_PLANS"))
            EXPECT_GT(ir::decoded_plan_replays(), before);
        auto cpu = cpu64(kData64);
        cpu.rip = pc;
        cpu.gpr.rsp = stack;
        auto ref = cpu;
        Interpreter interpreter(ref, *m_memory);
        (void)interpreter.run(block.instruction_count);
        const auto expected = m_memory->read_u64(stack - 8).value();
        ASSERT_TRUE(m_memory->write_u64(stack - 8, 0));
        ASSERT_EQ(test::execute_like_dispatcher(*m_jit, *cb, cpu), JitExecResult::Continue);
        expect_same_state(cpu, ref, "decoded plan");
        EXPECT_EQ(m_memory->read_u64(stack - 8).value(), expected);
    }
}

// AMD APM vol. 3, CALL rel32. The push belongs to the current guest PC.
// NASM -f bin, BITS 64: mov rdx,imm64 / mov eax,[rbx] / add eax,imm32 /
// test eax,eax / mov [rbx+4],eax / mov r8,rdx / mov r9,rdx / mov r10,rdx / call $+256.
TEST_F(JitIrTierTest, ArmTemplateRebindsLiteralsReturnSiteAndFaultPc) {
    if (!gate_open(true)) GTEST_SKIP();
    TierThreshold threshold(1);
    std::vector<u8> code = {0x48, 0xba, 0xbc, 0x9a, 0x78, 0x56, 0x34, 0x12, 0x00, 0x00, 0x8b, 0x03,
                            0x05, 0x09, 0x03, 0x00, 0x00, 0x85, 0xc0, 0x89, 0x43, 0x04, 0x49, 0x89,
                            0xd0, 0x49, 0x89, 0xd1, 0x49, 0x89, 0xd2, 0xe8, 0xfb, 0x00, 0x00, 0x00};
    const auto stack = kData64 + 0x3000;
    ASSERT_TRUE(m_memory->write_u32(kData64, 42));
    for (unsigned iteration = 0; iteration < 5; ++iteration) {
        SCOPED_TRACE(iteration);
        const auto pc = kCode64 + iteration * 128;
        const u64 literal = iteration == 4 ? 1 : 0x123456789abcull + iteration;
        const u32 addend = iteration >= 3 ? 4096 : 777 + iteration;
        std::memcpy(code.data() + 2, &literal, sizeof literal);
        std::memcpy(code.data() + 13, &addend, sizeof addend);
        ASSERT_TRUE(m_memory->write_bytes(pc, code.data(), code.size()));
        auto block = cli::decode_basic_block(*m_memory, pc, true);
        ASSERT_TRUE(block.short_dynamic_transfer);
        const auto before = m_jit->ir_template_hits();
        auto* cb = m_jit->compile(block);
        ASSERT_NE(cb, nullptr);
        ASSERT_TRUE(m_jit->ir_emit_active());
        if (!std::getenv("VITREO_JIT_IR_TEMPLATES"))
            EXPECT_EQ(m_jit->ir_template_hits() - before, iteration == 1 || iteration == 2);
        auto cpu = cpu64(kData64);
        cpu.rip = pc;
        cpu.gpr.rsp = stack;
        auto ref = cpu;
        Interpreter interp(ref, *m_memory);
        for (u32 i = 0; i < block.instruction_count; ++i) {
            ASSERT_EQ(interp.step(), i + 1 == block.instruction_count
                                         ? ExecResult::Branch : ExecResult::Continue);
        }
        ASSERT_TRUE(m_memory->write_u64(stack - 8, 0));
        ASSERT_TRUE(m_memory->write_u32(kData64 + 4, 0));
        ASSERT_EQ(test::execute_like_dispatcher(*m_jit, *cb, cpu), JitExecResult::Continue);
        expect_same_state(cpu, ref, "relocated prefix");
        EXPECT_EQ(m_memory->read_u32(kData64 + 4).value(), 42u + addend);
        EXPECT_EQ(m_memory->read_u64(stack - 8).value(), pc + code.size());
        if (iteration == 2) {
            ASSERT_TRUE(m_memory->protect_region(kData64, 0x1000, MemoryProtection::Read));
            auto denied = cpu64(kData64);
            denied.rip = pc;
            denied.gpr.rsp = stack;
            ASSERT_EQ(test::execute_like_dispatcher(*m_jit, *cb, denied), JitExecResult::Continue);
            ASSERT_TRUE(denied.pending_raise.active);
            EXPECT_EQ(denied.rip, pc + 19);
            EXPECT_EQ(denied.pending_raise.args[1], kData64 + 4);
            EXPECT_EQ(denied.gpr.rsp, stack);
            ASSERT_TRUE(m_memory->protect_region(kData64, 0x1000, MemoryProtection::ReadWrite));
        }
    }
}

// Same guest trace at independent PCs. Exercise both the rebound taken
// target and the fresh terminal transfer, then change the relative exit.
TEST_F(JitIrTierTest, ArmTemplatePreservesConditionalExits) {
    if (!gate_open(true) || std::getenv("VITREO_JIT_TRACE_SPAN") ||
        std::getenv("VITREO_JIT_MAX_TRACE_JCCS") || std::getenv("VITREO_JIT_TRACES64"))
        GTEST_SKIP();
    TierThreshold threshold(1);
    // As in DistantGuardPreservesBothExits: cmp eax,0 / jne / add ecx,1 / jmp.
    u8 code[] = {0x83, 0xf8, 0, 0x0f, 0x85, 0, 2, 0, 0, 0x83, 0xc1, 1, 0xe9, 0, 2, 0, 0};
    for (u32 i = 0; i < 4; ++i) {
        const auto pc = kCode64 + i * 64;
        if (i == 2) code[6] = 3;
        ASSERT_TRUE(m_memory->write_bytes(pc, code, sizeof code));
        auto block = cli::decode_basic_block(*m_memory, pc, true);
        ASSERT_TRUE(block.traced_distant_guard);
        const auto before = m_jit->ir_template_hits();
        auto* cb = m_jit->compile(block);
        ASSERT_NE(cb, nullptr);
        ASSERT_TRUE(m_jit->ir_emit_active());
        if (!std::getenv("VITREO_JIT_IR_TEMPLATES"))
            EXPECT_EQ(m_jit->ir_template_hits() - before, i % 2);
        for (bool taken : {false, true}) {
            auto cpu = cpu64(0);
            cpu.rip = pc;
            cpu.gpr.set32(EAX, taken ? 1u : 0u);
            cpu.gpr.rcx = 0x7fffffffu;
            auto ref = cpu;
            Interpreter interp(ref, *m_memory);
            (void)interp.run(taken ? 2 : 4);
            ASSERT_EQ(test::execute_like_dispatcher(*m_jit, *cb, cpu), JitExecResult::Continue);
            expect_same_state(cpu, ref, "conditional template");
        }
    }
}

// A jump inside the block to its last instruction, which every block emits
// itself: the copied branch has to reach the new copy of that instruction.
TEST_F(JitIrTierTest, ArmTemplatePreservesAJumpToTheLastInstruction) {
    if (!gate_open(true) || std::getenv("VITREO_JIT_TRACE_SPAN") ||
        std::getenv("VITREO_JIT_MAX_TRACE_JCCS") || std::getenv("VITREO_JIT_TRACES64"))
        GTEST_SKIP();
    TierThreshold threshold(1);
    // test eax,eax / jne $+518 / test edx,edx / je +3 / add ecx,1 / jmp $+517
    const u8 code[] = {0x85, 0xc0, 0x0f, 0x85, 0, 2, 0, 0, 0x85, 0xd2, 0x74, 3,
                       0x83, 0xc1, 1, 0xe9, 0, 2, 0, 0};
    for (u32 i = 0; i < 3; ++i) {
        SCOPED_TRACE(i);
        const auto pc = kCode64 + i * 64;
        ASSERT_TRUE(m_memory->write_bytes(pc, code, sizeof code));
        auto block = cli::decode_basic_block(*m_memory, pc, true);
        ASSERT_EQ(block.instruction_count, 6u);
        ASSERT_TRUE(block.traced_distant_guard);
        const auto before = m_jit->ir_template_hits();
        auto* cb = m_jit->compile(block);
        ASSERT_NE(cb, nullptr);
        ASSERT_TRUE(m_jit->ir_emit_active());
        if (!std::getenv("VITREO_JIT_IR_TEMPLATES"))
            EXPECT_EQ(m_jit->ir_template_hits() - before, i != 0);
        for (const WordRange& words : block_word_ranges(*cb))
            for (const u32* w = words.begin; w < words.end; ++w)
                ASSERT_NE(*w, 0u) << "unfilled word at " << (w - words.begin);
        for (const u32 path : {0u, 1u, 2u}) {
            SCOPED_TRACE(path);
            auto cpu = cpu64(0);
            cpu.rip = pc;
            cpu.gpr.set32(EAX, path == 2 ? 1u : 0u);
            cpu.gpr.rdx = path == 1 ? 1u : 0u;
            cpu.gpr.rcx = 0x7fffffffu;
            auto ref = cpu;
            Interpreter interp(ref, *m_memory);
            (void)interp.run(path == 2 ? 2 : path == 1 ? 6 : 5);
            ASSERT_EQ(test::execute_like_dispatcher(*m_jit, *cb, cpu), JitExecResult::Continue);
            expect_same_state(cpu, ref, "template with a join");
        }
    }
}

// NASM bodycase.asm: mov rax, data / lea rdx,[rax+8] / mov eax,[rdx] /
// add eax,imm / test ecx,ecx / jz $+512 / mov [rbx+4],eax /
// mov r8,rdx / mov r9,rdx / mov r10,rdx / ret.
TEST_F(JitIrTierTest, SharedBodyPreservesCallerOnGuardFaultAndRetirement) {
    ScopedEnvironmentFlag arena_chain_off("VITREO_JIT_NATIVE_CALLRET_ARENA", "0");
    restart_jit();
    if (!gate_open(true) || std::getenv("VITREO_JIT_TRACE_SPAN") ||
        std::getenv("VITREO_JIT_TRACES64")) GTEST_SKIP();
    LinkOn link;
    TierThreshold threshold(1);
    std::vector<u8> code = {0x48, 0xb8, 0, 0, 0, 0x80, 1, 0, 0, 0, 0x48, 0x8d, 0x50, 8, 0x8b, 2,
                            5, 9, 3, 0, 0, 0x85, 0xc9, 0x0f, 0x84, 0xfa, 1, 0, 0, 0x89, 0x43, 4,
                            0x49, 0x89, 0xd0, 0x49, 0x89, 0xd1, 0x49, 0x89, 0xd2, 0xc3};
    const auto stack = kData64 + 0x3000;
    const auto stop = kCode64 + 0x3000;
    ASSERT_TRUE(m_memory->write_u64(stack, stop));
    const u32* common = nullptr;
    CompiledBlock last{};
    for (u32 i = 0; i < 7; ++i) {
        SCOPED_TRACE(i);
        const auto pc = kCode64 + i * 128;
        const u32 addend = 777 + i;
        std::memcpy(code.data() + 17, &addend, sizeof addend);
        ASSERT_TRUE(m_memory->write_bytes(pc, code.data(), code.size()));
        auto* block = m_cache->insert(cli::decode_basic_block(*m_memory, pc, true));
        ASSERT_TRUE(block->traced_distant_guard);
        auto* cb = m_jit->compile(*block);
        ASSERT_NE(cb, nullptr);
        m_jit->publish_compiled_block(*block, *cb);
        last = *cb;
        auto cpu = cpu64(kData64);
        cpu.rip = pc;
        cpu.gpr.rcx = 1;
        cpu.gpr.rsp = stack;
        ASSERT_TRUE(m_memory->write_u32(kData64 + 8, 42));
        ASSERT_TRUE(m_memory->write_u32(kData64 + 4, 0));
        auto ref = cpu;
        Interpreter interpreter(ref, *m_memory);
        (void)interpreter.run(block->instruction_count);
        ASSERT_EQ(ref.rip, stop);
        const auto expected = m_memory->read_u32(kData64 + 4).value();
        ASSERT_TRUE(m_memory->write_u32(kData64 + 4, 0));
        auto actual = cpu;
        ASSERT_EQ(test::execute_like_dispatcher(*m_jit, last, actual), JitExecResult::Continue);
        ASSERT_FALSE(actual.pending_raise.active);
        expect_same_state(actual, ref, "return");
        EXPECT_EQ(m_memory->read_u32(kData64 + 4).value(), expected);
        EXPECT_EQ(m_memory->read_u32(kData64 + 4).value(), 42 + addend);
        if (i < 5) continue;
        const u32* shared = nullptr;
        for (const auto& range : block_word_ranges(last)) {
            for (auto w = range.begin; w + 2 < range.end; ++w) {
                if (w[0] != arm64::adr_x(30, 0) || w[1] != arm64::movz_w(16, addend)) continue;
                const i32 delta = static_cast<i32>(w[2] << 6) >> 4;
                ASSERT_EQ(w[2], arm64::b_imm(delta));
                shared = w + 2 + delta / 4;
                EXPECT_EQ(shared_body::private_pc(reinterpret_cast<uintptr_t>(shared + 3),
                              reinterpret_cast<uintptr_t>(w)), reinterpret_cast<uintptr_t>(w + 3));
            }
        }
        if (!std::getenv("VITREO_JIT_SHARED_BODY") && !std::getenv("VITREO_JIT_IR_TEMPLATES"))
            EXPECT_NE(shared, nullptr) << m_jit->ir_template_hits();
        if (i == 5) common = shared;
        else EXPECT_EQ(shared, common);
        cpu.gpr.rcx = 0;
        run_and_compare(last, cpu, pc + 23 + 512, "taken guard");
        cpu.gpr.rcx = 1;
        // Cross a 16-byte granule on the same shared store. An ordered
        // access must take its alignment retry on the private copy.
        auto unaligned = cpu;
        unaligned.gpr.rbx = kData64 + 11;
        ASSERT_TRUE(m_memory->write_u32(kData64 + 15, 0));
        ASSERT_EQ(test::execute_like_dispatcher(*m_jit, last, unaligned), JitExecResult::Continue);
        ASSERT_FALSE(unaligned.pending_raise.active);
        EXPECT_EQ(unaligned.rip, stop);
        EXPECT_EQ(m_memory->read_u32(kData64 + 15).value(), 42 + addend);
        ASSERT_TRUE(m_memory->protect_region(kData64, 0x1000, MemoryProtection::Read));
        ASSERT_EQ(test::execute_like_dispatcher(*m_jit, last, cpu), JitExecResult::Continue);
        ASSERT_TRUE(cpu.pending_raise.active);
        EXPECT_EQ(cpu.rip, pc + 29);
        EXPECT_EQ(cpu.pending_raise.args[1], kData64 + 4);
        EXPECT_EQ(cpu.gpr.rsp, stack);
        ASSERT_TRUE(m_memory->protect_region(kData64, 0x1000, MemoryProtection::ReadWrite));
    }
    ASSERT_TRUE(m_cache->invalidate(kCode64 + 5 * 128));
    auto cpu = cpu64(kData64);
    cpu.rip = kCode64 + 6 * 128;
    cpu.gpr.rcx = 1;
    cpu.gpr.rsp = stack;
    run_and_compare(last, cpu, stop, "surviving caller");
}

// NASM: mov eax,[rbx+8] / add eax,imm / imul ecx,eax,3 / mov rdx,imm64 /
// test ecx,ecx / jz $+512 / mov [rdx],eax / ret. Both literals change.
TEST_F(JitIrTierTest, SharedBodyBindsEmbeddedAddressAndArithmeticIndependently) {
    ScopedEnvironmentFlag arena_chain_off("VITREO_JIT_NATIVE_CALLRET_ARENA", "0");
    restart_jit();
    if (!gate_open(true) || std::getenv("VITREO_JIT_TRACE_SPAN") ||
        std::getenv("VITREO_JIT_TRACES64")) GTEST_SKIP();
    LinkOn link;
    TierThreshold threshold(1);
    std::vector<u8> code = {0x8b, 0x43, 8, 5, 9, 3, 0, 0, 0x6b, 0xc8, 3, 0x48, 0xba,
                            0x20, 0, 0, 0x80, 1, 0, 0, 0, 0x85, 0xc9, 0x0f, 0x84,
                            0xfa, 1, 0, 0, 0x89, 2, 0xc3};
    const auto stop = kCode64 + 0x3000;
    const auto stack = kData64 + 0x3000;
    ASSERT_TRUE(m_memory->write_u64(stack, stop));
    const u32* common = nullptr;
    for (u32 i = 0; i < 6; ++i) {
        SCOPED_TRACE(i);
        const auto pc = kCode64 + 128 * i;
        const u32 addend = 777 + i;
        const u64 address = kData64 + 32 + 4 * i;
        std::memcpy(code.data() + 4, &addend, sizeof addend);
        std::memcpy(code.data() + 13, &address, sizeof address);
        ASSERT_TRUE(m_memory->write_bytes(pc, code.data(), code.size()));
        auto block = cli::decode_basic_block(*m_memory, pc, true);
        ASSERT_TRUE(block.traced_distant_guard);
        auto* cb = m_jit->compile(block);
        ASSERT_NE(cb, nullptr);
        ASSERT_TRUE(m_memory->write_u32(kData64 + 8, 7));
        auto cpu = cpu64(kData64);
        cpu.rip = pc;
        cpu.gpr.rsp = stack;
        run_and_compare(*cb, cpu, stop, "embedded address");
        ASSERT_TRUE(m_memory->write_u32(address, 0));
        auto actual = cpu;
        ASSERT_EQ(test::execute_like_dispatcher(*m_jit, *cb, actual), JitExecResult::Continue);
        EXPECT_EQ(m_memory->read_u32(address).value(), 7 + addend);
        if (i < 4) continue;
        const u32* target = nullptr;
        for (const auto& range : block_word_ranges(*cb)) {
            for (auto w = range.begin; w + 1 < range.end; ++w) {
                if (*w != arm64::adr_x(30, 0)) continue;
                const i32 delta = static_cast<i32>(w[1] << 6) >> 4;
                ASSERT_EQ(w[1], arm64::b_imm(delta));
                target = w + 1 + delta / 4;
                EXPECT_EQ(shared_body::private_pc(reinterpret_cast<uintptr_t>(target + 5),
                              reinterpret_cast<uintptr_t>(w)), reinterpret_cast<uintptr_t>(w + 2));
            }
        }
        if (!std::getenv("VITREO_JIT_SHARED_BODY")) EXPECT_NE(target, nullptr);
        if (i == 4) common = target;
        else EXPECT_EQ(target, common);
        ASSERT_TRUE(m_memory->write_u32(kData64 + 8, 0u - addend));
        run_and_compare(*cb, cpu, pc + 23 + 512, "taken edge");
        ASSERT_TRUE(m_memory->write_u32(kData64 + 8, 7));
        ASSERT_TRUE(m_memory->protect_region(kData64, 0x1000, MemoryProtection::Read));
        ASSERT_EQ(test::execute_like_dispatcher(*m_jit, *cb, cpu), JitExecResult::Continue);
        ASSERT_TRUE(cpu.pending_raise.active);
        EXPECT_EQ(cpu.rip, pc + 29);
        EXPECT_EQ(cpu.pending_raise.args[1], address);
        ASSERT_TRUE(m_memory->protect_region(kData64, 0x1000, MemoryProtection::ReadWrite));
    }
}


// NASM bits 64: push rbp / mov rbp,rsp / cmp rcx,rbx / jne fast /
// mov eax,47 / call $+512 / fast: mov rdx,0x180000020 / mov eax,[rdx] /
// add eax,777 / test eax,eax / pop rbp / ret. The two immediate bindings vary independently.
TEST_F(JitIrTierTest, SharedBodyGuardedCallResumesAtArgumentSetup) {
    ScopedEnvironmentFlag arena_chain_off("VITREO_JIT_NATIVE_CALLRET_ARENA", "0");
    restart_jit();
    if (!gate_open(true) || std::getenv("VITREO_JIT_TRACES64") ||
        std::getenv("VITREO_JIT_GUARDED_TERMINAL_TRACES")) GTEST_SKIP();
    LinkOn link;
    TierThreshold threshold(1);
    std::vector<u8> code = {
        0x55, 0x48, 0x89, 0xe5, 0x48, 0x39, 0xd9, 0x75, 0x0a, 0xb8, 0x2f, 0x00,
        0x00, 0x00, 0xe8, 0xfb, 0x01, 0x00, 0x00, 0x48, 0xba, 0x20, 0x00, 0x00,
        0x80, 0x01, 0x00, 0x00, 0x00, 0x8b, 0x02, 0x05, 0x09, 0x03, 0x00, 0x00,
        0x85, 0xc0, 0x5d, 0xc3};
    const auto stop = kCode64 + 0x3000;
    const auto stack = kData64 + 0x3000;
    ASSERT_TRUE(m_memory->write_u64(stack, stop));
    // Non-adaptive sites use this same L1 miss path in translation images.
    const u8 jump[] = {0xff, 0xe0};  // NASM bits 64: jmp rax
    const auto from = kCode64 + 0x2000;
    ASSERT_TRUE(m_memory->write_bytes(from, jump, sizeof jump));
    auto caller = cli::decode_basic_block(*m_memory, from, true);
    JitCompiler::set_ind_ic_adapt_for_test(0, -1);
    auto* indirect = m_jit->compile(caller);
    JitCompiler::set_ind_ic_adapt_for_test(-1, -1);
    ASSERT_NE(indirect, nullptr);
    CompiledBlock source = *indirect;
    for (u32 i = 0; i < 7; ++i) {
        SCOPED_TRACE(i);
        const auto pc = kCode64 + i * 128;
        const u64 address = kData64 + 32 + 4 * i;
        const u32 addend = 777 + i;
        std::memcpy(code.data() + 21, &address, sizeof address);
        std::memcpy(code.data() + 32, &addend, sizeof addend);
        ASSERT_TRUE(m_memory->write_u32(address, i));
        ASSERT_TRUE(m_memory->write_bytes(pc, code.data(), code.size()));
        auto* block = m_cache->insert(cli::decode_basic_block(*m_memory, pc, true));
        ASSERT_EQ(block->byte_length, code.size());
        ASSERT_EQ(block->instructions[5].opcode, Opcode::CALL_REL32);
        const auto before = ir::decoded_plan_replays();
        auto* cb = m_jit->compile(*block);
        ASSERT_NE(cb, nullptr);
        EXPECT_EQ(ir::decoded_plan_replays(), before);
        CompiledBlock saved = *cb;
        m_jit->publish_compiled_block(*block, *cb);
        auto cpu = cpu64(0);
        cpu.rip = pc;
        cpu.gpr.rsp = stack;
        cpu.gpr.rcx = 1;
        run_and_compare(saved, cpu, stop, "skip call");
        cpu.gpr.rcx = 0;
        run_and_compare(saved, cpu, pc + 9, "cold side exit");
        if (i < 5 || std::getenv("VITREO_JIT_SHARED_BODY")) continue;
        ASSERT_NE(saved.shared_entry, 0u);
        EXPECT_EQ((saved.shared_entry >> 32) & 4095, addend);
        EXPECT_EQ(saved.shared_entry >> 44, address & 0xffff);
        const usize set = BlockCache::l1_index(pc);
        const usize way = m_cache->l1_view(set).block == block ? set : set + 1;
        ASSERT_EQ(m_cache->l1_view(way).block, block);
        EXPECT_EQ(m_cache->l1_view(way).shared_entry, saved.shared_entry);
        EXPECT_EQ(m_cache->l1_view(way).link_code, saved.link_entry());
        cpu.rip = from;
        cpu.gpr.rax = pc;
        cpu.gpr.rcx = 1;
        run_and_compare(source, cpu, stop, "indirect shared entry");
        if (i == 6) {
            // The same call over and over while another thread keeps taking
            // the stack window away: a thread stopped inside the shared body
            // leaves through its private copy, at one of the block's
            // instructions. The block returns to `again`, which calls it once
            // more, so the thread is in linked code whenever it is stopped.
            std::vector<u8> again = {0x48, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0,  // mov rax,pc
                                     0x49, 0xff, 0xc0,                    // inc r8
                                     0x48, 0x8d, 0x64, 0x24, 0xf8,        // lea rsp,[rsp-8]
                                     0xff, 0xe0};                         // jmp rax
            std::memcpy(again.data() + 2, &pc, sizeof pc);
            CpuState want = cpu;
            Interpreter reference(want, *m_memory);
            while (want.rip != stop) (void)reference.step();
            ASSERT_TRUE(m_memory->write_bytes(stop, again.data(), again.size()));
            auto* back = m_cache->insert(cli::decode_basic_block(*m_memory, stop, true));
            JitCompiler::set_ind_ic_adapt_for_test(0, -1);
            auto* back_code = m_jit->compile(*back);
            JitCompiler::set_ind_ic_adapt_for_test(-1, -1);
            ASSERT_NE(back_code, nullptr);
            m_jit->publish_compiled_block(*back, *back_code);
            std::atomic<bool> done{false};
            std::thread revoker([&] {
                while (!done.load(std::memory_order_relaxed))
                    stack_window::revoke(m_memory.get(), kData64, kData64 + 0x10000);
            });
            u32 inside = 0, rounds = 0;
            u64 laps = 0;
            // Until it was caught there a few times: about one round in 300.
            for (; (rounds < 2000 || (inside < 3 && rounds < 100000)) && !HasFailure(); ++rounds) {
                CpuState c = cpu;
                (void)test::execute_like_dispatcher(*m_jit, source, c);
                if (c.rip > pc && c.rip < pc + code.size()) ++inside;
                c.materialize_lazy_flags();
                Interpreter rest(c, *m_memory);
                for (u32 steps = 0; c.rip != stop && steps < 64; ++steps) (void)rest.step();
                laps += c.gpr.r8 - want.gpr.r8;
                c.gpr.r8 = want.gpr.r8;
                expect_same_state(c, want, "revoked in a shared body");
            }
            done.store(true);
            revoker.join();
            back->compiled_link_code = nullptr;
            m_cache->refresh_l1(back);
            std::printf("  %u of %u left inside the block, %llu laps\n", inside, rounds,
                        static_cast<unsigned long long>(laps));
            EXPECT_GT(inside, 0u) << "no revocation caught the block between its instructions";
        }
        ASSERT_TRUE(m_memory->protect_region(kData64, 0x1000, MemoryProtection::None));
        ASSERT_EQ(test::execute_like_dispatcher(*m_jit, source, cpu), JitExecResult::Continue);
        ASSERT_TRUE(cpu.pending_raise.active);
        EXPECT_EQ(cpu.rip, pc + 29);
        EXPECT_EQ(cpu.pending_raise.args[1], address);
        ASSERT_TRUE(m_memory->protect_region(kData64, 0x1000, MemoryProtection::ReadWrite));
        block->compiled_link_code = nullptr;
        m_cache->refresh_l1(block);
        EXPECT_EQ(m_cache->l1_view(way).shared_entry, 0u);
        EXPECT_EQ(m_cache->l1_view(way).link_code, nullptr);
    }
}

TEST_F(JitIrTierTest, SinglePassGeneratedTransferBoundaries) {
    if (!gate_open(true) || std::getenv("VITREO_JIT_IR_TIER_THRESHOLD"))
        GTEST_SKIP() << "requires default tiering with the IR gate open";
    // NOP padding isolates the block size from the control transfer.
    for (const u32 count : {8u, 9u, 16u, 17u}) {
        const auto pc = kCode64 + count * 64;
        std::vector<u8> bytes(count - 1, 0x90);
        bytes.insert(bytes.end(), {0xe8, 0, 1, 0, 0});
        ASSERT_TRUE(m_memory->write_bytes(pc, bytes.data(), bytes.size()));
        auto block = cli::decode_basic_block(*m_memory, pc, true);
        ASSERT_EQ(block.instruction_count, count);
        ASSERT_EQ(block.short_dynamic_transfer, count <= 16);
        auto* cb = m_jit->compile(block);
        ASSERT_NE(cb, nullptr);
        EXPECT_EQ(m_jit->last_compile_was_tier0(), count <= 8 || count > 16);
        EXPECT_EQ(tier_sites(*cb).empty(), count <= 16);
    }
    // A guarded return preserves tiering for a short trace. A longer
    // trace can use optimized IR immediately.
    if (!std::getenv("VITREO_JIT_TRACES64") && !std::getenv("VITREO_JIT_MAX_TRACE_JCCS")) {
        for (const usize nops : {2u, 8u}) {
            std::vector<u8> bytes = {0x75, 0x20};
            bytes.insert(bytes.end(), nops, 0x90);
            bytes.push_back(0xc3);
            ASSERT_TRUE(m_memory->write_bytes(kCode64, bytes.data(), bytes.size()));
            auto block = cli::decode_basic_block(*m_memory, kCode64, true);
            EXPECT_EQ(block.short_dynamic_transfer, nops == 8);
            EXPECT_EQ(m_jit->ir_tier_threshold_for(block), nops == 8
                ? JitCompiler::kDefaultIrTierThreshold : JitCompiler::kDynamicCodeIrTierThreshold);
        }
    }
    // JMP rel32 to the block start, then to a distant earlier page.
    const u8 local[] = {0xe9, 0xfb, 0xff, 0xff, 0xff};
    const u8 distant[] = {0xe9, 0, 0xe0, 0xff, 0xff};
    ASSERT_TRUE(m_memory->write_bytes(kCode64, local, sizeof(local)));
    EXPECT_FALSE(cli::decode_basic_block(*m_memory, kCode64, true).short_dynamic_transfer);
    ASSERT_TRUE(m_memory->write_bytes(kCode64, distant, sizeof(distant)));
    EXPECT_TRUE(cli::decode_basic_block(*m_memory, kCode64, true).short_dynamic_transfer);
    m_memory->images().register_image(
        GuestImageIdentity{kCode64, kCode64 + 0x4000, 0x52ull, kCode64});
    EXPECT_FALSE(cli::decode_basic_block(*m_memory, kCode64, true).short_dynamic_transfer);
}

// An unpacked or patched image page holds the program's own code: it starts at
// tier 0 and earns the IR, like any code met for the first time. Only code
// outside every image is taken as already chosen by a compiler.
TEST_F(JitIrTierTest, RewrittenImageCodeIsTieredLikeAProgramNotLikeGeneratedCode) {
    if (!gate_open(true) || std::getenv("VITREO_JIT_IR_TIER_THRESHOLD") ||
        std::getenv("VITREO_JIT_TRACES64") || std::getenv("VITREO_JIT_MAX_TRACE_JCCS"))
        GTEST_SKIP() << "requires default tiering and traces with the IR gate open";
    std::vector<u8> call(11, 0x90);  // 12 instructions: straight to the IR if generated
    call.insert(call.end(), {0xe8, 0, 1, 0, 0});
    const std::vector<u8> ret = {0x90, 0xc3};  // final stencils if generated
    // cmp ecx, edx; jne +0x400 (a distant guard); nop; ret
    const std::vector<u8> guard = {0x39, 0xd1, 0x0f, 0x85, 0, 4, 0, 0, 0x90, 0xc3};
    const u64 at[] = {kCode64, kCode64 + 0x40, kCode64 + 0x80};
    ASSERT_TRUE(m_memory->write_bytes(at[0], call.data(), call.size()));
    ASSERT_TRUE(m_memory->write_bytes(at[1], ret.data(), ret.size()));
    ASSERT_TRUE(m_memory->write_bytes(at[2], guard.data(), guard.size()));

    EXPECT_FALSE(m_memory->images().contains(kCode64));
    EXPECT_TRUE(cli::decode_basic_block(*m_memory, at[0], true).short_dynamic_transfer);
    EXPECT_TRUE(cli::decode_basic_block(*m_memory, at[1], true).short_dynamic_transfer);
    EXPECT_TRUE(cli::decode_basic_block(*m_memory, at[2], true).traced_distant_guard);

    m_memory->images().register_image(
        GuestImageIdentity{kCode64, kCode64 + 0x4000, 0x53ull, kCode64});
    EXPECT_TRUE(m_memory->images().contains(kCode64));
    EXPECT_TRUE(m_memory->images().contains(kCode64 + 0x3fff));
    EXPECT_FALSE(m_memory->images().contains(kCode64 + 0x4000));
    EXPECT_FALSE(m_memory->images().contains(kCode64 - 1));
    m_memory->images().note_modified(kCode64, 0x1000);
    GuestImageIdentity image{};
    ASSERT_FALSE(m_memory->images().lookup_clean(kCode64, 1, image));
    EXPECT_TRUE(m_memory->images().contains(kCode64));

    for (const u64 pc : at) {
        const auto block = cli::decode_basic_block(*m_memory, pc, true);
        EXPECT_FALSE(block.short_dynamic_transfer) << std::hex << pc;
        EXPECT_FALSE(block.traced_distant_guard) << std::hex << pc;
        EXPECT_EQ(m_jit->ir_tier_threshold_for(block),
                  JitCompiler::kDynamicCodeIrTierThreshold) << std::hex << pc;
        auto* cb = m_jit->compile(block);
        ASSERT_NE(cb, nullptr);
        EXPECT_TRUE(m_jit->last_compile_was_tier0()) << std::hex << pc;
        EXPECT_FALSE(tier_sites(*cb).empty()) << std::hex << pc;
    }
}

TEST_F(JitIrTierTest, PriorStencilStackAccessCannotRelaxVectorOrdering) {
    if (!gate_open(true)) GTEST_SKIP() << "IR disabled";
    // Encoded with clang -arch x86_64. Intel SDM Vol. 3A, memory ordering:
    // ordinary MOVUPS is ordered regardless of the preceding block's EA.
    for (const std::vector<u8>& code : {std::vector<u8>{0x0f, 0x11, 0x30},
                                       std::vector<u8>{0x0f, 0x10, 0x30}}) {
        TierThreshold tier(2);
        auto stack = build64({0x48, 0x8b, 0x04, 0x24});  // mov rax,[rsp]
        stack.start_addr += 0x100;
        ASSERT_NE(m_jit->compile(stack), nullptr);
        ASSERT_FALSE(m_jit->ir_emit_active());
        JitCompiler::set_ir_tier_threshold_for_test(1);
        auto vector = build64(code);  // movups [rax],xmm6 or movups xmm6,[rax]
        vector.start_addr += 0x200;
        const auto* cb = m_jit->compile(vector);
        ASSERT_NE(cb, nullptr);
        ASSERT_TRUE(m_jit->ir_emit_active());
        const auto ranges = block_word_ranges(*cb);
        ASSERT_FALSE(ranges.empty());
        // The load's fence, or the release write before the store.
        const bool store = code[1] == 0x11;
        EXPECT_NE(std::find(ranges.front().begin, ranges.front().end,
                            store ? arm64::stlr_x(8, 17) : kDmbIsh),
                  ranges.front().end);
    }
}

// Generated by NASM in 64-bit mode. A different IMUL immediate must
// invalidate the plan even when both relocatable literals still fit.
TEST_F(JitIrTierTest, ReturnTemplateSeparatesMultiplyConstants) {
    if (!gate_open(true) || std::getenv("VITREO_JIT_TRACE_SPAN") ||
        std::getenv("VITREO_JIT_TRACES64"))
        GTEST_SKIP();
    LinkOn link;
    TierThreshold threshold(1);
    std::vector<u8> code = {0x8b, 0x43, 0x8,  0x5,  0x9, 0x3,  0x0, 0x0,  0x6b, 0xc8, 0x3,
                            0x48, 0xba, 0x20, 0x0,  0x0, 0x80, 0x1, 0x0,  0x0,  0x0,  0x85,
                            0xc9, 0xf,  0x84, 0xfa, 0x1, 0x0,  0x0, 0x89, 0x2,  0xc3};
    const auto stop = kCode64 + 0x3000;
    const auto stack = kData64 + 0x3000;
    ASSERT_TRUE(m_memory->write_u64(stack, stop));
    for (u32 i = 0; i < 12; ++i) {
        const u64 pc = kCode64 + 128 * i;
        const u32 addend = 777 + i;
        const u64 address = kData64 + 32 + 4 * i;
        std::memcpy(code.data() + 4, &addend, sizeof addend);
        std::memcpy(code.data() + 13, &address, sizeof address);
        code[10] = i < 6 ? 3 : 5;
        ASSERT_TRUE(m_memory->write_bytes(pc, code.data(), code.size()));
        auto block = cli::decode_basic_block(*m_memory, pc, true);
        ASSERT_TRUE(block.traced_distant_guard);
        const auto hits = m_jit->ir_template_hits();
        auto* cb = m_jit->compile(block);
        ASSERT_NE(cb, nullptr);
        if (!std::getenv("VITREO_JIT_IR_TEMPLATES"))
            EXPECT_EQ(m_jit->ir_template_hits() - hits, i % 6 != 0) << i;
        auto cpu = cpu64(kData64);
        cpu.rip = pc;
        cpu.gpr.rsp = stack;
        for (u32 src : {7u, 0x7fffffffu, 0x80000000u, 0u - addend}) {
            ASSERT_TRUE(m_memory->write_u32(kData64 + 8, src));
            run_and_compare(*cb, cpu, src == 0u - addend ? pc + 23 + 512 : stop, "imul");
        }
    }
}
// NASM bits 64, org 0x140000000. RET / MOV EDI,7; JMP near done /
// 8 callers each MOV EDX,i+32; CALL target, 128 bytes apart.
TEST_F(JitIrTierTest, SharedCallFromReturnKeepsDisplacementAndCheckedStore) {
    ScopedEnvironmentFlag arena_chain_off("VITREO_JIT_NATIVE_CALLRET_ARENA", "0");
    restart_jit();
    if (!gate_open(true) || std::getenv("VITREO_JIT_TRACE_SPAN") ||
        std::getenv("VITREO_JIT_TRACES64"))
        GTEST_SKIP();
    LinkOn link;
    constexpr auto target = kCode64 + 128;
    constexpr auto stack = kData64 + 0x1000;
    constexpr auto stop = kCode64 + 0x3000;
    const std::vector<u8> bytes = {0xc3};
    const std::vector<u8> dest = {0xbf, 7, 0, 0, 0, 0xe9, 0x76, 0x2f, 0, 0};
    std::vector<u8> body = {0xba, 0x21, 0, 0, 0, 0xe8, 0xf6, 0xef, 0xff, 0xff};
    ASSERT_TRUE(m_memory->write_bytes(kCode64 + 8192, bytes.data(), bytes.size()));
    ASSERT_TRUE(m_memory->write_bytes(target, dest.data(), dest.size()));
    for (u32 i = 1; i <= 8; ++i) {
        const auto pc = kCode64 + 4096 + i * 128;
        body[1] = i + 32;
        const i32 disp = static_cast<i32>(target - (pc + body.size()));
        std::memcpy(body.data() + 6, &disp, sizeof disp);
        ASSERT_TRUE(m_memory->write_bytes(pc, body.data(), body.size()));
    }
    ASSERT_TRUE(m_memory->protect_region(kCode64, 0x1000, MemoryProtection::ReadWriteExecute));
    const auto install = [&](GuestAddr pc) {
        auto* guest = m_cache->insert(cli::decode_basic_block(*m_memory, pc, true));
        auto* cb = m_jit->compile(*guest);
        EXPECT_NE(cb, nullptr);
        if (!cb) return CompiledBlock{};
        m_jit->publish_compiled_block(*guest, *cb);
        return *cb;
    };
    auto entry = install(kCode64 + 8192);
    auto callee = install(target);
    ASSERT_NE(callee.code, nullptr);
    for (u32 i = 1; i <= 8; ++i) {
        const auto pc = kCode64 + 4096 + i * 128;
        auto compiled = install(pc);
        if (i >= 6) EXPECT_NE(compiled.shared_entry, 0u);
        auto cpu = cpu64(kData64);
        cpu.gpr.rsp = stack;
        ASSERT_TRUE(m_memory->write_u64(stack, pc));
        cpu.rip = kCode64 + 8192;
        auto ref = cpu;
        Interpreter interpreter(ref, *m_memory);
        (void)interpreter.run(5);
        ASSERT_EQ(ref.rip, stop);
        const auto pushed = m_memory->read_u64(stack).value();
        ASSERT_TRUE(m_memory->write_u64(stack, pc));
        auto actual = cpu;
        ASSERT_EQ(test::execute_like_dispatcher(*m_jit, entry, actual), JitExecResult::Continue);
        ASSERT_FALSE(actual.pending_raise.active);
        expect_same_state(actual, ref, "linked return to call");
        EXPECT_EQ(m_memory->read_u64(stack).value(), pushed);
        if (i >= 6) {
            auto* link = static_cast<const u32*>(compiled.link_entry());
            auto* shared = link + static_cast<i32>(compiled.shared_entry) / 4;
            EXPECT_NE(link[0], arm64::adr_x(30, 0));
            const u32 load = arm64::ldr_w_uoff(17, 20, offsetof(JitContext, link_generation) / 4);
            auto* guard = std::find(link, link + 32, load);
            ASSERT_LT(guard, link + 32);
            auto* expected = shared + 2 + (guard - link);
            ASSERT_EQ(expected[0], load);
            EXPECT_EQ(expected[1], guard[1]);
            EXPECT_NE(expected[1], arm64::movz_w(3, 0));
            EXPECT_EQ(expected[4], arm64::add_w_imm(22, 22, 1));
            auto delta = reinterpret_cast<intptr_t>(callee.link_entry()) -
                         reinterpret_cast<intptr_t>(expected + 6);
            EXPECT_EQ(expected[6], arm64::b_imm(delta));
            auto direct = cpu;
            direct.rip = pc;
            direct.gpr.rsp = stack + 8;
            ASSERT_TRUE(m_memory->write_u64(stack, pc));
            ASSERT_EQ(test::execute_like_dispatcher(*m_jit, compiled, direct),
                      JitExecResult::Continue);
            expect_same_state(direct, ref, "direct call");
            EXPECT_EQ(m_memory->read_u64(stack).value(), pushed);
        }
        if (i != 8) continue;
        ASSERT_TRUE(m_memory->write_u64(stack, pc));
        ASSERT_TRUE(m_memory->protect_region(stack, 0x1000, MemoryProtection::Read));
        ASSERT_EQ(test::execute_like_dispatcher(*m_jit, entry, cpu), JitExecResult::Continue);
        ASSERT_TRUE(cpu.pending_raise.active);
        EXPECT_EQ(cpu.rip, pc + 5);
        EXPECT_EQ(cpu.gpr.rsp, stack + 8);
        EXPECT_EQ(cpu.pending_raise.args[1], stack);
        EXPECT_EQ(m_memory->read_u64(stack).value(), pc);
        ASSERT_TRUE(m_memory->protect_region(stack, 0x1000, MemoryProtection::ReadWrite));
        ASSERT_TRUE(m_memory->write_u8(target + 1, 13));
        ASSERT_EQ(m_cache->lookup(target), nullptr);
        auto stale = cpu64(kData64);
        stale.rip = kCode64 + 8192;
        stale.gpr.rsp = stack;
        stale.gpr.rdi = 91;
        ASSERT_EQ(test::execute_like_dispatcher(*m_jit, entry, stale), JitExecResult::Continue);
        EXPECT_EQ(stale.rip, target);
        EXPECT_EQ(stale.gpr.rdi, 91u);
        ASSERT_NE(install(target).code, nullptr);
        ASSERT_TRUE(m_memory->write_u64(stack, pc));
        auto fresh = cpu64(kData64);
        fresh.rip = kCode64 + 8192;
        fresh.gpr.rsp = stack;
        auto oracle = fresh;
        Interpreter updated(oracle, *m_memory);
        (void)updated.run(5);
        ASSERT_EQ(oracle.rip, stop);
        ASSERT_TRUE(m_memory->write_u64(stack, pc));
        ASSERT_EQ(test::execute_like_dispatcher(*m_jit, entry, fresh), JitExecResult::Continue);
        expect_same_state(fresh, oracle, "shared target after rewrite");
    }
}
// NASM bits 64. Eight MOV EDX,33 / MOV ECX,9 / JMP near target blocks.
TEST_F(JitIrTierTest, SharedJumpFromReturnRetainsPrivateFallback) {
    ScopedEnvironmentFlag arena_chain_off("VITREO_JIT_NATIVE_CALLRET_ARENA", "0");
    restart_jit();
    if (!gate_open(true) || std::getenv("VITREO_JIT_TRACE_SPAN") ||
        std::getenv("VITREO_JIT_TRACES64"))
        GTEST_SKIP();
    LinkOn link;
    constexpr auto target = kCode64 + 128;
    constexpr auto stack = kData64 + 0x1000;
    constexpr auto stop = kCode64 + 0x3000;
    const std::vector<u8> bytes = {0xc3};
    const std::vector<u8> dest = {0xbf, 7, 0, 0, 0, 0xe9, 0x76, 0x2f, 0, 0};
    std::vector<u8> body = {0xba, 0x21, 0, 0, 0, 0xb9, 9, 0, 0, 0, 0xe9, 0xf1, 0xef, 0xff, 0xff};
    ASSERT_TRUE(m_memory->write_bytes(kCode64 + 8192, bytes.data(), bytes.size()));
    ASSERT_TRUE(m_memory->write_bytes(target, dest.data(), dest.size()));
    for (u32 i = 1; i <= 8; ++i) {
        const auto pc = kCode64 + 4096 + i * 128;
        const i32 disp = static_cast<i32>(target - (pc + body.size()));
        std::memcpy(body.data() + 11, &disp, sizeof disp);
        ASSERT_TRUE(m_memory->write_bytes(pc, body.data(), body.size()));
    }
    ASSERT_TRUE(m_memory->protect_region(kCode64, 0x1000, MemoryProtection::ReadWriteExecute));
    const auto install = [&](GuestAddr pc) {
        auto* guest = m_cache->insert(cli::decode_basic_block(*m_memory, pc, true));
        auto* cb = m_jit->compile(*guest);
        EXPECT_NE(cb, nullptr);
        if (!cb) return CompiledBlock{};
        m_jit->publish_compiled_block(*guest, *cb);
        return *cb;
    };
    auto entry = install(kCode64 + 8192);
    auto callee = install(target);
    ASSERT_NE(callee.code, nullptr);
    for (u32 i = 1; i <= 8; ++i) {
        const auto pc = kCode64 + 4096 + i * 128;
        auto compiled = install(pc);
        if (i >= 6) EXPECT_NE(compiled.shared_entry, 0u);
        auto cpu = cpu64(kData64);
        cpu.gpr.rsp = stack;
        ASSERT_TRUE(m_memory->write_u64(stack, pc));
        cpu.rip = kCode64 + 8192;
        auto ref = cpu;
        Interpreter interpreter(ref, *m_memory);
        (void)interpreter.run(6);
        ASSERT_EQ(ref.rip, stop);

        ASSERT_EQ(test::execute_like_dispatcher(*m_jit, entry, cpu), JitExecResult::Continue);
        expect_same_state(cpu, ref, "linked return to jump");
        if (i == 7) ASSERT_TRUE(m_cache->invalidate(kCode64 + 4096 + 4 * 128));
    }
}
