// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
// JIT execution tests -- host FP environment (MXCSR FTZ/DAZ) across JIT entry

#include "jit_exec_test_fixture.hpp"

// MXCSR.FTZ / DAZ (Intel SDM Vol. 1 10.2.3.3-4) in both engines. Every
// expected word was measured on an Intel i9-12900KF (Windows) with the same
// instructions: FTZ flushes tiny RESULTS only -- a denormal INPUT still takes
// part (den * 2^20 stays 0x0A000000) and CVTSS2SD widens it exactly -- and
// (1 - 2^-24) * FLT_MIN flushes although it rounds to FLT_MIN; DAZ flushes
// denormal INPUTS only, so a tiny result survives. FTZ without DAZ is a mode
// game engines set; the host implements it with FPCR.FZ|AH (host_fenv.cpp).
TEST(HostFpEnvironment, SseCertificateTracksOwnerInvalidationAndThread) {
    const u64* key = math::installed_sse_environment_key();
    math::forget_host_rounding();
    EXPECT_GT(*key, std::numeric_limits<u32>::max());
    math::apply_sse_rounding(0x1F80u);
    EXPECT_EQ(*key, 0x1F80u);
    math::apply_x87_rounding(0x037Fu);
    EXPECT_GT(*key, std::numeric_limits<u32>::max());
    math::apply_sse_rounding(0x9FC0u);
    EXPECT_EQ(*key, 0x9FC0u);
    std::thread other([&] {
        const u64* other_key = math::installed_sse_environment_key();
        EXPECT_NE(other_key, key);
        EXPECT_GT(*other_key, std::numeric_limits<u32>::max());
        math::apply_sse_rounding(0x3F80u);
        EXPECT_EQ(*other_key, 0x3F80u);
    });
    other.join();
    EXPECT_EQ(*key, 0x9FC0u);
    math::forget_host_rounding();
    EXPECT_GT(*key, std::numeric_limits<u32>::max());
    math::apply_sse_rounding(0x1F80u);
}

// Intel SDM Vol. 1 10.2.3: a new MXCSR governs the next SSE instruction. Four
// blocks linked into one chain: convert, LDMXCSR, convert, and an x87 store
// under another FCW rounding before the last conversion. Each block entry only
// tests the chain's dirty word, so every change inside the chain must set it.
TEST_F(JitExecTest, LinkedBlocksFollowMxcsrAndX87ChangesInsideTheChain) {
    JitLinkGuard link_guard;
    ASSERT_TRUE(m_memory->write_u32(0x9000, 0x3FC00000u));  // 1.5f
    for (const bool wide : {false, true}) {
        const auto absolute = [&](std::vector<u8> op, u8 reg, u32 address) {
            op.push_back(static_cast<u8>(0x04 | reg << 3));  // [disp32] through a SIB
            op.push_back(0x25);
            for (int i = 0; i < 4; ++i) op.push_back(static_cast<u8>(address >> (8 * i)));
            return op;
        };
        const auto join = [](std::initializer_list<std::vector<u8>> parts) {
            std::vector<u8> out;
            for (const auto& p : parts) out.insert(out.end(), p.begin(), p.end());
            return out;
        };
        const GuestAddr base = wide ? 0x3000 : 0x5000;
        const std::vector<u8> next = {0xE9, 0, 0, 0, 0};
        std::vector<std::vector<u8>> blocks = {
            join({{0xF3, 0x0F, 0x2D, 0xC4}, next}),                    // cvtss2si eax,xmm4
            join({absolute({0x0F, 0xAE}, 2, 0x9010), next}),           // ldmxcsr [9010]
            join({{0xF3, 0x0F, 0x2D, 0xD4}, next}),                    // cvtss2si edx,xmm4
            join({absolute({0xD9}, 5, 0x9014),                         // fldcw [9014]
                  absolute({0xD9}, 0, 0x9000),                         // fld dword [9000]
                  absolute({0xDB}, 3, 0x9018), next}),                 // fistp dword [9018]
            {0xF3, 0x0F, 0x2D, 0xCC},                                  // cvtss2si ecx,xmm4
        };
        BlockCache cache;
        JitCompiler jit(*m_memory);
        jit.set_block_cache(&cache);
        std::vector<CompiledBlock> compiled(blocks.size());
        for (usize i = blocks.size(); i-- > 0;) {
            const GuestAddr at = base + i * 0x100;
            if (i + 1 < blocks.size()) {
                const u32 delta = static_cast<u32>(0x100 - blocks[i].size());
                for (int b = 0; b < 4; ++b)
                    blocks[i][blocks[i].size() - 4 + b] = static_cast<u8>(delta >> (8 * b));
            }
            BasicBlock* cached = cache.insert(
                wide ? build_block64_at(at, blocks[i].data(), blocks[i].size())
                     : build_block_at(at, blocks[i].data(), blocks[i].size()));
            ASSERT_NE(cached, nullptr);
            CompiledBlock* made = jit.compile(*cached);
            ASSERT_NE(made, nullptr);
            jit.publish_compiled_block(*cached, *made);
            compiled[i] = compiled_from_cache(*cached);
        }
        const auto rounded = [](u32 rc) { return rc == 1 || rc == 3 ? 1u : 2u; };  // of 1.5
        for (int round = 0; round < 2; ++round) {
            for (u32 from = 0; from < 4; ++from) {
                for (u32 to = 0; to < 4; ++to) {
                    for (u32 x87 = 0; x87 < 4; ++x87) {
                        SCOPED_TRACE(::testing::Message() << "x64 " << wide << " rc " << from
                                                          << "->" << to << " fcw " << x87);
                        ASSERT_TRUE(m_memory->write_u32(0x9010, 0x1F80u | to << 13));
                        ASSERT_TRUE(m_memory->write_u16(0x9014, static_cast<u16>(0x037Fu | x87 << 10)));
                        wide ? m_cpu->init_long_mode() : m_cpu->init_protected_mode();
                        m_cpu->rip = base;
                        m_cpu->gpr.rsp = 0x10000;
                        m_cpu->sse.mxcsr = 0x1F80u | from << 13;
                        m_cpu->sse.xmm[4].u32_[0] = 0x3FC00000u;
                        const GuestAddr end = base + 0x400 + 4;
                        for (int hops = 0; m_cpu->rip != end && hops < 8; ++hops) {
                            const usize at = static_cast<usize>(m_cpu->rip - base) / 0x100;
                            ASSERT_LT(at, blocks.size());
                            ASSERT_EQ(vitreo::cpu::jit::test::execute_like_dispatcher(
                                          jit, compiled[at], *m_cpu), JitExecResult::Continue);
                        }
                        ASSERT_EQ(m_cpu->rip, end);
                        EXPECT_EQ(m_cpu->gpr.get32(0), rounded(from));
                        EXPECT_EQ(m_cpu->gpr.get32(2), rounded(to));
                        EXPECT_EQ(m_memory->read_u32(0x9018).value(), rounded(x87));
                        EXPECT_EQ(m_cpu->gpr.get32(1), rounded(to));
                    }
                }
            }
        }
    }
}

TEST_F(JitExecTest, SseEnvironmentGuardPreservesRoundingFlushAndFlagsBothModes) {
    // Intel SDM Vol. 1 10.2.3: all RC/FTZ/DAZ combinations, independent
    // x87 ownership, and the same arithmetic contract in x86 and x64.
    // Flush expectations also match X64MxcsrFlushModesMatchX86Silicon below.
    const u8 code[] = {
        0xF3, 0x0F, 0x59, 0xC1, // mulss xmm0,xmm1: denormal * 2^20
        0xF3, 0x0F, 0x59, 0xD3, // mulss xmm2,xmm3: FLT_MIN * 0.5
        0xF3, 0x0F, 0x2D, 0xC4, // cvtss2si eax,xmm4: +1.5
        0xF3, 0x0F, 0x2D, 0xD5, // cvtss2si edx,xmm5: -1.5
    };
    constexpr u32 modes[] = {0x1F80u, 0x3F80u, 0x5F80u, 0x7F80u};
    constexpr u32 positive[] = {2u, 1u, 2u, 1u};
    constexpr i32 negative[] = {-2, -2, -1, -1};
    for (bool wide : {false, true}) {
        auto block = wide ? build_block64(code, sizeof(code))
                          : build_block(code, sizeof(code));
        auto* compiled_ptr = m_jit->compile(block);
        ASSERT_NE(compiled_ptr, nullptr);
        const CompiledBlock compiled = *compiled_ptr;
        for (u32 rc = 0; rc < 4; ++rc) {
            for (u32 flush : {0u, 0x8000u, 0x40u, 0x8040u}) {
                const u32 mxcsr = modes[rc] | flush;
                for (unsigned entry = 0; entry < 4; ++entry) {
                    SCOPED_TRACE(wide);
                    SCOPED_TRACE(mxcsr);
                    SCOPED_TRACE(entry);
                    if (entry == 0) math::apply_x87_rounding(0x0F7Fu);
                    if (entry == 2) math::forget_host_rounding();
                    wide ? m_cpu->init_long_mode() : m_cpu->init_protected_mode();
                    m_cpu->rip = 0x1000;
                    m_cpu->gpr.rsp = 0x10000;
                    m_cpu->flags.rflags = 0x8D7u;
                    m_cpu->sse.mxcsr = mxcsr;
                    m_cpu->sse.xmm[0].u32_[0] = 0x00400000u;
                    m_cpu->sse.xmm[1].u32_[0] = 0x49800000u;
                    m_cpu->sse.xmm[2].u32_[0] = 0x00800000u;
                    m_cpu->sse.xmm[3].u32_[0] = 0x3F000000u;
                    m_cpu->sse.xmm[4].u32_[0] = 0x3FC00000u;
                    m_cpu->sse.xmm[5].u32_[0] = 0xBFC00000u;
                    if (entry == 3) {
                        math::apply_sse_rounding(mxcsr);
                        math::HostFpEnvironmentScope native(
                            m_cpu->fpu.control_word, m_cpu->sse.mxcsr,
                            math::HostFpEnvironmentScope::Restore::OnGuestFpUse);
                    }
                    auto run = compiled;
                    ASSERT_EQ(test::execute_like_dispatcher(*m_jit, run, *m_cpu), JitExecResult::Continue);
                    EXPECT_FALSE(m_cpu->pending_raise.active);
                    EXPECT_EQ(m_cpu->sse.xmm[0].u32_[0],
                              (flush & 0x40u) ? 0u : 0x0A000000u);
                    EXPECT_EQ(m_cpu->sse.xmm[2].u32_[0],
                              (flush & 0x8000u) ? 0u : 0x00400000u);
                    EXPECT_EQ(m_cpu->gpr.get32(EAX), positive[rc]);
                    EXPECT_EQ(m_cpu->gpr.get32(EDX), static_cast<u32>(negative[rc]));
                    m_cpu->materialize_lazy_flags();
                    EXPECT_EQ(m_cpu->flags.rflags, 0x8D7u);
                    EXPECT_EQ(m_cpu->gpr.rsp, 0x10000u);
                }
            }
        }
    }
    math::apply_sse_rounding(0x1F80u);
}

TEST_F(JitExecTest, SseEnvironmentEntryPreservesLinkedCompareBothModes) {
    // MULSS and JMP preserve EFLAGS (Intel SDM Vol. 2). The successor's JNZ
    // must consume the predecessor's CMP even when SSE environment entry
    // needs its cold helper rather than the certificate fast path.
    JitLinkGuard link_guard;
    for (bool wide : {false, true}) {
        BlockCache cache;
        m_jit = std::make_unique<JitCompiler>(*m_memory);
        m_jit->set_block_cache(&cache);
        const auto publish = [&](GuestAddr address, const std::vector<u8>& code) {
            BasicBlock block = wide
                ? build_block64_at(address, code.data(), code.size())
                : build_block(code.data(), code.size());
            if (!wide) {
                block.start_addr = address;
                EXPECT_TRUE(m_memory->write_bytes(address, code.data(), code.size()));
            }
            auto* cached = cache.insert(std::move(block));
            EXPECT_NE(cached, nullptr);
            auto* compiled = m_jit->compile(*cached);
            EXPECT_NE(compiled, nullptr);
            if (compiled) publish_compiled(*cached, *compiled);
            return compiled ? *compiled : CompiledBlock{};
        };
        publish(0x3000, {0xBA,0x33,0,0,0}); // taken: mov edx,0x33
        publish(0x200A, {0xBA,0x22,0,0,0}); // fallthrough: mov edx,0x22
        publish(0x1009, {0xBA,0x22,0,0,0}); // first comparison was equal
        publish(0x2000, {0xF3,0x0F,0x59,0xC1,0x0F,0x85,0xF6,0x0F,0,0});
        auto entry = publish(0x1000, {0x83,0xF8,1,0x0F,0x85,0xF7,0x0F,0,0});
        ASSERT_NE(entry.code, nullptr);
        for (unsigned environment : {0u, 1u, 2u}) {
            for (u32 eax : {0u, 1u}) {
                SCOPED_TRACE(wide);
                SCOPED_TRACE(environment);
                SCOPED_TRACE(eax);
                math::apply_sse_rounding(0x1F80u);
                if (environment == 0) math::forget_host_rounding();
                // Same rounding/flush state but a different full certificate:
                // this forces the guarded helper to take its own memo hits.
                if (environment == 2) math::apply_sse_rounding(0x1F81u);
                wide ? m_cpu->init_long_mode() : m_cpu->init_protected_mode();
                m_cpu->rip = 0x1000;
                m_cpu->gpr.rax = eax;
                m_cpu->gpr.rsp = 0x10000;
                m_cpu->sse.xmm[0].u32_[0] = 0x3FC00000u;
                m_cpu->sse.xmm[1].u32_[0] = 0x3F800000u;
                ASSERT_EQ(test::execute_like_dispatcher(*m_jit, entry, *m_cpu), JitExecResult::Continue);
                EXPECT_EQ(m_cpu->gpr.get32(EDX), eax == 1 ? 0x22u : 0x33u);
                EXPECT_EQ(m_cpu->sse.xmm[0].u32_[0], 0x3FC00000u);
            }
        }
        m_jit->set_block_cache(nullptr);
    }
}

TEST_F(JitExecTest, X64MxcsrFlushModesMatchX86Silicon) {
    const u8 code[] = {
        0xF3, 0x0F, 0x59, 0xC1,        // mulss    xmm0, xmm1
        0xF3, 0x0F, 0x59, 0xD3,        // mulss    xmm2, xmm3
        0xF3, 0x0F, 0x59, 0xE5,        // mulss    xmm4, xmm5
        0xF3, 0x0F, 0x5A, 0xF7,        // cvtss2sd xmm6, xmm7
        0xF2, 0x45, 0x0F, 0x5A, 0xC1,  // cvtsd2ss xmm8, xmm9
    };
    constexpr u32 kDen = 0x00400000u;        // 2^-127, a single denormal
    constexpr u32 kFltMin = 0x00800000u;
    struct Expect {
        u32 mxcsr;
        u32 den_times_one;          // xmm0: den * 1.0
        u32 just_below_flt_min;     // xmm2: (1 - 2^-24) * FLT_MIN
        u32 den_times_2_20;         // xmm4: den * 2^20
        u64 widened_den;            // xmm6: cvtss2sd(den)
        u32 narrowed_tiny;          // xmm8: cvtsd2ss(2^-130)
    };
    constexpr Expect modes[] = {
        {0x1F80u, kDen, kFltMin, 0x0A000000u, 0x3800000000000000ull,
         0x00080000u},                                          // neither
        {0x9F80u, 0u, 0u, 0x0A000000u, 0x3800000000000000ull, 0u},  // FTZ
        {0x9FC0u, 0u, 0u, 0u, 0ull, 0u},                        // FTZ | DAZ
        {0x1FC0u, 0u, kFltMin, 0u, 0ull, 0x00080000u},          // DAZ
    };
    const auto seed = [&](CpuState& cpu, u32 mxcsr) {
        cpu.init_long_mode();
        cpu.gpr.rsp = 0x10000;
        cpu.rip = 0x1000;
        cpu.sse.mxcsr = mxcsr;
        cpu.sse.xmm[0].u32_[0] = kDen;
        cpu.sse.xmm[1].u32_[0] = 0x3F800000u;      // 1.0
        cpu.sse.xmm[2].u32_[0] = 0x3F7FFFFFu;      // 1 - 2^-24
        cpu.sse.xmm[3].u32_[0] = kFltMin;
        cpu.sse.xmm[4].u32_[0] = kDen;
        cpu.sse.xmm[5].u32_[0] = 0x49800000u;      // 2^20
        cpu.sse.xmm[7].u32_[0] = kDen;
        cpu.sse.xmm[9].u64_[0] = 0x37D0000000000000ull;  // 2^-130
    };
    const auto check = [](const CpuState& cpu, const Expect& e,
                          const char* engine) {
        EXPECT_EQ(cpu.sse.xmm[0].u32_[0], e.den_times_one)
            << engine << " mxcsr " << std::hex << e.mxcsr;
        EXPECT_EQ(cpu.sse.xmm[2].u32_[0], e.just_below_flt_min)
            << engine << " mxcsr " << std::hex << e.mxcsr;
        EXPECT_EQ(cpu.sse.xmm[4].u32_[0], e.den_times_2_20)
            << engine << " mxcsr " << std::hex << e.mxcsr;
        EXPECT_EQ(cpu.sse.xmm[6].u64_[0], e.widened_den)
            << engine << " mxcsr " << std::hex << e.mxcsr;
        EXPECT_EQ(cpu.sse.xmm[8].u32_[0], e.narrowed_tiny)
            << engine << " mxcsr " << std::hex << e.mxcsr;
    };
    ASSERT_TRUE(m_memory->write_bytes(0x1000, code, sizeof(code)));
    for (const Expect& e : modes) {
        CpuState reference;
        seed(reference, e.mxcsr);
        Interpreter interpreter(reference, *m_memory);
        (void)interpreter.run(5);
        check(reference, e, "interpreter");

        seed(*m_cpu, e.mxcsr);
        EXPECT_EQ(jit_run64(code, sizeof(code)), JitExecResult::Continue);
        check(*m_cpu, e, "jit");
    }
    // Leave this thread's host FP environment at the default for later tests.
    vitreo::math::apply_sse_rounding(0x1F80u);
}

TEST(HostFpEnvironment, X87RoundingCertificateTracksOwnerAndMode) {
    const u32* key = math::installed_x87_rounding();
    math::forget_host_rounding();
    EXPECT_EQ(*key, math::kNoInstalledX87Rounding);
    math::apply_x87_rounding(0x037Fu);
    EXPECT_EQ(*key, 0u);
    math::apply_x87_rounding(0x0F7Fu);
    EXPECT_EQ(*key, 3u);
    math::apply_sse_rounding(0x1F80u);
    EXPECT_EQ(*key, math::kNoInstalledX87Rounding);
    math::apply_x87_rounding(0x077Fu);
    {
        const u16 cw = 0x077Fu;
        const u32 mxcsr = 0x1F80u;
        const math::HostFpEnvironmentScope scope(cw, mxcsr);
        EXPECT_EQ(*key, math::kNoInstalledX87Rounding);
    }
    EXPECT_EQ(*key, 1u);
    math::apply_sse_rounding(0x1F80u);
}

// 32-bit code returns floats in ST(0), so SSE arithmetic is full of FLD and
// FSTP. They convert exactly whatever MXCSR says, and the SSE instructions
// after them still follow it: here FTZ, DAZ and round down, in a loop whose
// back edge skips the block entry. The denormal FLD and FSTP take the helpers.
TEST_F(JitExecTest, X87MovesBetweenSseArithmeticKeepBothEnvironments) {
    ASSERT_TRUE(m_memory->write_u32(0x2000, 0x00800000u));  // FLT_MIN
    ASSERT_TRUE(m_memory->write_u32(0x2004, 0x3F000000u));  // 0.5f
    ASSERT_TRUE(m_memory->write_u32(0x2008, 0x00000123u));  // a denormal
    ASSERT_TRUE(m_memory->write_u32(0x200C, 0x3F800000u));  // 1.0f
    ASSERT_TRUE(m_memory->write_u32(0x2010, 0x33FFFFFFu));  // just under 2^-23
    const u8 code[] = {
        0xF3, 0x0F, 0x10, 0x05, 0x00, 0x20, 0x00, 0x00,  // top: movss xmm0,[2000]
        0xF3, 0x0F, 0x59, 0x05, 0x04, 0x20, 0x00, 0x00,  // mulss xmm0,[2004]: flushed
        0xF3, 0x0F, 0x58, 0xD0,                          // addss xmm2,xmm0
        0xD9, 0x05, 0x08, 0x20, 0x00, 0x00,              // fld dword [2008]
        0xD9, 0x1D, 0x20, 0x20, 0x00, 0x00,              // fstp dword [2020]
        0xF3, 0x0F, 0x10, 0x1D, 0x0C, 0x20, 0x00, 0x00,  // movss xmm3,[200C]
        0xF3, 0x0F, 0x58, 0x1D, 0x10, 0x20, 0x00, 0x00,  // addss xmm3,[2010]: down to 1
        0x49,                                            // dec ecx
        0x75, 0xCD,                                      // jnz top
    };
    m_cpu->sse.mxcsr = 0x1F80u | 0x8000u | 0x0040u | 0x2000u;
    m_cpu->gpr.set32(ECX, 3);
    // What the test program's own arithmetic left belongs to no guest class.
    (void)math::harvest_x87_exceptions();
    (void)math::harvest_sse_exceptions();
    EXPECT_EQ(jit_run(code, sizeof(code)), JitExecResult::Continue);
    EXPECT_EQ(m_cpu->gpr.get32(ECX), 0u);
    EXPECT_EQ(m_memory->read_u32(0x2020).value_or(0), 0x00000123u);
    u32 lane = 0;
    std::memcpy(&lane, &m_cpu->sse.xmm[2], 4);
    EXPECT_EQ(lane, 0u) << "a tiny product was not flushed after an x87 move";
    std::memcpy(&lane, &m_cpu->sse.xmm[3], 4);
    EXPECT_EQ(lane, 0x3F800000u) << "MXCSR.RC was lost across an x87 move";
    // The loads' and stores' own status goes to FSW alone.
    m_cpu->fpu.record_exceptions(math::harvest_x87_exceptions());
    EXPECT_EQ(m_cpu->fpu.status_word & FPU_SW_PE, 0);
    EXPECT_NE(math::harvest_sse_exceptions() & 0x20u, 0);
}

// SSE arithmetic, then a run that starts with FLD: the x87 class is installed
// before the FLD, whose operand the FADD takes from a host register.
TEST_F(JitExecTest, X87RunAfterSseArithmeticRoundsByItsOwnControlWord) {
    const auto put = [&](GuestAddr at, double v) {
        u64 bits = 0;
        std::memcpy(&bits, &v, 8);
        ASSERT_TRUE(m_memory->write_u64(at, bits));
    };
    put(0x2000, 1.0);
    put(0x2008, 0x1.8p-53);  // 1 + this: up to 1 + 2^-52, down to 1
    const u8 code[] = {
        0xF3, 0x0F, 0x58, 0xC1,              // addss xmm0,xmm1
        0xDD, 0x05, 0x00, 0x20, 0x00, 0x00,  // fld qword [2000]
        0xDC, 0x05, 0x08, 0x20, 0x00, 0x00,  // fadd qword [2008]
        0xDD, 0x1D, 0x10, 0x20, 0x00, 0x00,  // fstp qword [2010]
        0xF3, 0x0F, 0x58, 0xC1,              // addss xmm0,xmm1
    };
    for (const u16 rc : {u16{0}, u16{1}, u16{2}, u16{3}}) {
        SCOPED_TRACE(rc);
        m_cpu->rip = 0x1000;
        m_cpu->fpu.reset();
        m_cpu->fpu.control_word = static_cast<u16>(0x027Fu | rc << 10);
        m_cpu->sse.mxcsr = 0x1F80u;
        EXPECT_EQ(jit_run(code, sizeof(code)), JitExecResult::Continue);
        const u64 up = 0x3FF0000000000001ull, down = 0x3FF0000000000000ull;
        EXPECT_EQ(m_memory->read_u64(0x2010).value_or(0), (rc == 0 || rc == 2) ? up : down);
    }
}

// FSTP m32 rounds in line under RC = nearest with #P masked. Value, FSW (PE,
// C1, OE, UE) and TOP must be FpuState::store_m32's for every control word.
TEST_F(JitExecTest, FstpM32RoundsLikeTheSoftwareStore) {
    const u64 significands[] = {
        0x8000000000000000ull, 0x8000000000000001ull, 0x8000007FFFFFFFFFull,
        0x8000008000000000ull, 0x8000008000000001ull, 0x8000017FFFFFFFFFull,
        0x8000018000000000ull, 0x8000018000000001ull, 0xFFFFFE8000000000ull,
        0xFFFFFF7FFFFFFFFFull, 0xFFFFFF8000000000ull, 0xFFFFFFFFFFFFFFFFull,
        0xB504F333F9DE6484ull, 0x7000018000000001ull,
    };
    const u16 exponents[] = {0x3FFF, 0x3FFE, 0x407E, 0x407F, 0x3F81, 0x3F80, 0x3F6A, 0x4001};
    const u8 code[] = {0xD9, 0x1D, 0x00, 0x20, 0x00, 0x00};  // fstp dword [2000]
    BasicBlock block = build_block(code, sizeof(code));
    CompiledBlock* cb = m_jit->compile(block);
    ASSERT_NE(cb, nullptr);
    EXPECT_EQ(count_word(*cb, arm64::lsr_x_imm(2, 2, 39)), 1u) << "no in-line rounding";
    for (const u16 cw : {0x027F, 0x037F, 0x007F, 0x067F, 0x0A7F, 0x0E7F, 0x025F, 0x026F}) {
        for (const u16 exponent : exponents) {
            for (const u64 significand : significands) {
                for (const u16 sign : {u16{0}, u16{0x8000}}) {
                    SCOPED_TRACE(::testing::Message() << std::hex << "cw " << cw << " value "
                                 << (exponent | sign) << ":" << significand);
                    m_cpu->fpu.reset();
                    m_cpu->fpu.control_word = cw;
                    Float80 value;
                    value.mantissa = significand;
                    value.exponent_sign = static_cast<u16>(exponent | sign);
                    m_cpu->fpu.push(value);
                    m_cpu->fpu.status_word |= FPU_SW_C1;
                    FpuState expected = m_cpu->fpu;
                    const float stored = expected.store_m32(expected.read_src(0));
                    u32 bits = 0;
                    std::memcpy(&bits, &stored, 4);
                    const bool commit = expected.memory_store_result_committable();
                    if (commit) (void)expected.pop();
                    ASSERT_TRUE(m_memory->write_u32(0x2000, 0xCCCCCCCCu));
                    m_cpu->rip = 0x1000;
                    (void)test::execute_like_dispatcher(*m_jit, *cb, *m_cpu);
                    ASSERT_EQ(m_memory->read_u32(0x2000).value_or(0), commit ? bits : 0xCCCCCCCCu);
                    ASSERT_EQ(m_cpu->fpu.status_word, expected.status_word);
                    ASSERT_EQ(m_cpu->fpu.tag_word, expected.tag_word);
                }
            }
        }
    }
}
