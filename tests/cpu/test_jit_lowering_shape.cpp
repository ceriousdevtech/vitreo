// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
// JIT execution tests -- emitted shape of flag records and pinned lowering

#include "jit_exec_test_fixture.hpp"

TEST_F(JitExecTest, AddpsSpecialGateTestsResultNotOperands) {
    // ADD/SUB/MUL PS/PD diverge from ARM only when the RESULT is a NaN
    // (sse_float_semantics.hpp / Intel SDM Vol. 1 §4.8.3.4), and they touch no
    // MXCSR sticky bit. With FPCR.AH installed for every SSE mode even that
    // divergence is gone (math::sse_alternate_nan_handling), so there is no
    // check at all; without it, one FCMEQ on the result replaces the whole
    // per-operand exponent gate. Guarding the shape here: an operand gate that
    // creeps back costs ~5x on every packed-FP instruction. The VALUES are
    // the special-value parity tests' (JitSseFpParityTest and friends).
    const u8 code[] = {0x0F, 0x58, 0xC1};  // addps xmm0,xmm1
    BasicBlock block = build_block(code, sizeof(code));
    CompiledBlock* compiled = m_jit->compile(block);
    ASSERT_NE(compiled, nullptr);

    const bool gated = !vitreo::math::sse_alternate_nan_handling();
    EXPECT_EQ(code_contains_word(
        *compiled, vitreo::cpu::jit::arm64::fcmeq_v(
                       2, 0, 0, vitreo::cpu::jit::arm64::FS_S)), gated)
        << "packed-FP special-value gate is no longer a result NaN test, or "
           "is still emitted under FPCR.AH";
    EXPECT_EQ(code_contains_word(
        *compiled, vitreo::cpu::jit::arm64::uminv_v(
                       2, 2, vitreo::cpu::jit::arm64::VS_B)), gated)
        << "packed-FP gate regressed to scalar lane folding";
    // None of the old operand-inspection shapes may return.
    EXPECT_FALSE(code_contains_word(
        *compiled, vitreo::cpu::jit::arm64::mvni_v4s_finite_threshold(4)));
    EXPECT_FALSE(code_contains_word(
        *compiled, vitreo::cpu::jit::arm64::cmhi_v(
                       2, 2, 4, vitreo::cpu::jit::arm64::VS_S)));
    EXPECT_FALSE(code_contains_word(
        *compiled, vitreo::cpu::jit::arm64::and_v16b(2, 0, 4)));

    // DIVPS keeps its operand gate without FPCR.AH: MXCSR.ZE and the exactness
    // residual are only defined for finite operands. Under it FDIV's own flags
    // are the contract.
    const u8 div_code[] = {0x0F, 0x5E, 0xC1};  // divps xmm0,xmm1
    BasicBlock div_block = build_block(div_code, sizeof(div_code));
    div_block.start_addr = 0x3000;
    CompiledBlock* div = m_jit->compile(div_block);
    ASSERT_NE(div, nullptr);
    EXPECT_EQ(code_contains_word(
        *div, vitreo::cpu::jit::arm64::umaxv_v(
                  2, 2, vitreo::cpu::jit::arm64::VS_B)), gated);
}

// A 64-bit publisher writes flag_dst and flag_src with ONE STP. The layout
// this needs is pinned by static_assert in jit_helpers.hpp, but the EMITTER's
// choice is not: `emit_lazy_flag_store_raw` keeps a two-STR fallback for the
// cases that cannot pair, and falling into it is silent. It is also ~10% on
// sc_blocksize (one store is ~9.9% of bsz1), so this asserts the pair is actually
// emitted.
TEST_F(JitExecTest, Wide64FlagRecordPublishesAsOneStorePair) {
    // add rax, rbx -- a full 64-bit flag writer, nothing after it to kill the
    // record, so the block must publish it.
    const u8 code[] = {0x48, 0x01, 0xD8};
    BasicBlock block = build_block64(code, sizeof(code));
    CompiledBlock* compiled = m_jit->compile(block);
    ASSERT_NE(compiled, nullptr);

    const u32 pair_imm =
        static_cast<u32>(vitreo::cpu::jit::flag_dst_offset() / sizeof(u64));
    bool found = false;
    for (u8 src = 0; src < 32 && !found; ++src) {
        for (u8 dst = 0; dst < 32 && !found; ++dst) {
            found = code_contains_word(
                *compiled,
                vitreo::cpu::jit::arm64::stp_x_off(
                    src, dst, vitreo::cpu::jit::REG_CPU_STATE,
                    static_cast<i32>(pair_imm)));
        }
    }
    EXPECT_TRUE(found)
        << "64-bit flag publication fell back to two separate STRs; "
           "flag_dst/flag_src must stay adjacent, 8-aligned and within STP's "
           "imm7 of the CpuState base";
}

// ADD, SUB, CMP and NEG up to 32 bits: every reader takes both operands of the
// record at the operation's width, so one STP publishes the registers as they
// are, with no copy or vector packing first.
TEST_F(JitExecTest, NarrowFlagRecordPublishesItsRegistersAsOneStorePair) {
    using namespace vitreo::cpu::jit;
    const auto holds_pair = [](const CompiledBlock& block) {
        for (u8 dst = 0; dst < 31; ++dst)
            for (u8 src = 0; src < 32; ++src)
                if (code_contains_word(block, arm64::stp_x_off(
                        dst, src, REG_CPU_STATE,
                        static_cast<i32>(flag_dst_offset() / sizeof(u64)))))
                    return true;
        return false;
    };
    const auto packs = [](const CompiledBlock& block) {
        for (u8 vt = 0; vt < 32; ++vt)
            if (code_contains_word(block, arm64::str_q_uoff(
                    vt, REG_CPU_STATE, static_cast<u32>(flag_dst_offset() >> 4))))
                return true;
        return false;
    };
    const std::vector<std::vector<u8>> forms = {
        {0x01, 0xD8},        // add eax,ebx
        {0x29, 0xD8},        // sub eax,ebx
        {0x39, 0xD8},        // cmp eax,ebx
        {0x66, 0x39, 0xD8},  // cmp ax,bx
        {0x38, 0xD8},        // cmp al,bl
        {0x3C, 0x05},        // cmp al,5
        {0xF7, 0xD8},        // neg eax
    };
    GuestAddr at = 0x1000;
    for (const bool wide : {false, true}) {
        for (const auto& code : forms) {
            SCOPED_TRACE(::testing::Message() << "x64 " << wide << " opcode " << std::hex
                                              << int(code[0]) << " " << int(code[1]));
            at += 0x40;
            BasicBlock block = wide ? build_block64_at(at, code.data(), code.size())
                                    : build_block_at(at, code.data(), code.size());
            CompiledBlock* compiled = m_jit->compile(block);
            ASSERT_NE(compiled, nullptr);
            EXPECT_TRUE(holds_pair(*compiled));
            EXPECT_FALSE(packs(*compiled));
        }
    }
}

// The registers of such a record may hold anything above the operation's
// width. Every reader -- SETcc of all sixteen conditions, ADC, PUSHF and the
// materializer -- must still see the interpreter's flags, in a later block.
TEST_F(JitExecTest, NarrowArithmeticFlagRecordMatchesInterpreterForEveryReader) {
    const std::vector<std::vector<u8>> writers = {
        {0x01, 0xD8}, {0x29, 0xD8}, {0x39, 0xD8}, {0xF7, 0xD8}, {0x83, 0xF8, 0x05},
        {0x66, 0x01, 0xD8}, {0x66, 0x29, 0xD8}, {0x66, 0x39, 0xD8}, {0x66, 0xF7, 0xD8},
        {0x00, 0xD8}, {0x28, 0xD8}, {0x38, 0xD8}, {0x38, 0xDC}, {0x3C, 0x05}, {0xF6, 0xD8},
        {0xFF, 0xC0}, {0xFF, 0xC8},
    };
    std::vector<std::vector<u8>> readers;
    for (u8 cc = 0; cc < 16; ++cc)
        readers.push_back({0x0F, static_cast<u8>(0x90 | cc), 0xC2});  // setcc dl
    readers.push_back({0x83, 0xD1, 0x00});                            // adc ecx,0
    readers.push_back({0x9C, 0x5A});                                  // pushf; pop rdx
    const u64 values[] = {0, 1, 5, 0x7F, 0x80, 0xFF, 0x105, 0x7FFF, 0x8000, 0x10005,
                          0x7FFFFFFF, 0x80000000ull, 0xFFFFFFFFull, 0x100000005ull,
                          0x8000000000000000ull, 0x1234567800FF7F00ull, ~0ull};
    constexpr u64 defined = FLAG_CF | FLAG_PF | FLAG_AF | FLAG_ZF | FLAG_SF | FLAG_OF;
    for (const bool wide : {false, true}) {
        GuestAddr at = wide ? 0x1000 : 0x8000;
        std::vector<std::pair<GuestAddr, CompiledBlock>> after;
        const auto compile_at = [&](const std::vector<u8>& code) {
            at += 0x20;
            BasicBlock block = wide ? build_block64_at(at, code.data(), code.size())
                                    : build_block_at(at, code.data(), code.size());
            CompiledBlock* compiled = m_jit->compile(block);
            EXPECT_NE(compiled, nullptr);
            return std::pair{at, compiled != nullptr ? *compiled : CompiledBlock{}};
        };
        for (const auto& code : readers) after.push_back(compile_at(code));
        for (const auto& code : writers) {
            auto writer = compile_at(code);
            ASSERT_NE(writer.second.code, nullptr);
            for (const u64 a : values) {
                for (const u64 b : values) {
                    for (usize r = 0; r < after.size(); ++r) {
                        const auto setup = [&](CpuState& cpu) {
                            wide ? cpu.init_long_mode() : cpu.init_protected_mode();
                            cpu.rip = writer.first;
                            cpu.gpr.rsp = 0x10000;
                            cpu.gpr.rax = wide ? a : static_cast<u32>(a);
                            cpu.gpr.rbx = wide ? b : static_cast<u32>(b);
                            cpu.gpr.rcx = cpu.gpr.rdx = 0;
                            cpu.flags.rflags = 0x2 | FLAG_CF | FLAG_OF;
                        };
                        CpuState want;
                        setup(want);
                        Interpreter interpreter(want, *m_memory);
                        (void)interpreter.run(1);
                        want.rip = after[r].first;
                        (void)interpreter.run(readers[r][0] == 0x9C ? 2 : 1);
                        want.materialize_lazy_flags();
                        setup(*m_cpu);
                        ASSERT_EQ(vitreo::cpu::jit::test::execute_like_dispatcher(
                                      *m_jit, writer.second, *m_cpu), JitExecResult::Continue);
                        m_cpu->rip = after[r].first;
                        ASSERT_EQ(vitreo::cpu::jit::test::execute_like_dispatcher(
                                      *m_jit, after[r].second, *m_cpu), JitExecResult::Continue);
                        m_cpu->materialize_lazy_flags();
                        ASSERT_TRUE(m_cpu->gpr.rdx == want.gpr.rdx && m_cpu->gpr.rcx == want.gpr.rcx &&
                                    m_cpu->gpr.rax == want.gpr.rax &&
                                    ((m_cpu->flags.rflags ^ want.flags.rflags) & defined) == 0)
                            << "x64 " << wide << std::hex << " opcode " << int(code[0]) << " "
                            << int(code[1]) << " reader " << r << " a=" << a << " b=" << b
                            << " flags " << m_cpu->flags.rflags << " want " << want.flags.rflags
                            << " rdx " << m_cpu->gpr.rdx << " want " << want.gpr.rdx;
                    }
                }
            }
        }
    }
}

// AND, OR, XOR and TEST clear CF and OF and set ZF, SF and PF by the result
// (Intel SDM Vol. 2A AND), so their record is the flag word and the result:
// one STP, nothing for flag_src. Every width, register and memory forms.
TEST_F(JitExecTest, LogicFlagRecordPublishesAsOneStorePair) {
    using namespace vitreo::cpu::jit;
    const auto holds_pair = [](const CompiledBlock& block) {
        for (u8 dst = 0; dst < 31; ++dst)
            if (code_contains_word(block, arm64::stp_x_off(
                    REG_SCRATCH3, dst, REG_CPU_STATE,
                    static_cast<i32>(flag_word_offset() / sizeof(u64)))))
                return true;
        return false;
    };
    const std::vector<std::vector<u8>> forms64 = {
        {0x48, 0x21, 0xD8},        // and rax,rbx
        {0x48, 0x85, 0xC0},        // test rax,rax
        {0x31, 0xD8},              // xor eax,ebx
        {0x66, 0x09, 0xD8},        // or ax,bx
        {0x84, 0xD8},              // test al,bl
        {0xF6, 0xC4, 0x81},        // test ah,0x81
    };
    for (const auto& code : forms64) {
        BasicBlock block = build_block64(code.data(), code.size());
        CompiledBlock* compiled = m_jit->compile(block);
        ASSERT_NE(compiled, nullptr);
        EXPECT_TRUE(holds_pair(*compiled)) << "opcode " << std::hex << int(code[0]);
    }
    const u8 test32[] = {0x85, 0xD8};  // test eax,ebx
    BasicBlock block = build_block(test32, sizeof(test32));
    CompiledBlock* compiled = m_jit->compile(block);
    ASSERT_NE(compiled, nullptr);
    EXPECT_TRUE(holds_pair(*compiled));
}

// The record holds the register the operation left, which may be wider than
// the operation: each reader narrows it. The value and all six flags must be
// the interpreter's for results whose upper bits differ from the narrow ones.
TEST_F(JitExecTest, LogicFlagRecordMatchesInterpreterAtEveryWidth) {
    const std::vector<std::vector<u8>> forms = {
        {0x48, 0x21, 0xD8}, {0x48, 0x09, 0xD8}, {0x48, 0x31, 0xD8}, {0x48, 0x85, 0xD8},
        {0x21, 0xD8}, {0x09, 0xD8}, {0x31, 0xD8}, {0x85, 0xD8},
        {0x66, 0x21, 0xD8}, {0x66, 0x09, 0xD8}, {0x66, 0x31, 0xD8}, {0x66, 0x85, 0xD8},
        {0x20, 0xD8}, {0x08, 0xD8}, {0x30, 0xD8}, {0x84, 0xD8},
        {0x20, 0xDC}, {0x08, 0xE3}, {0xF6, 0xC4, 0x81},
    };
    const u64 values[] = {0, 1, 0x80, 0x100, 0x8000, 0x10000, 0x80000000ull,
                          0x100000000ull, 0x8000000000000000ull, ~0ull,
                          0x1234567800FF7F00ull};
    GuestAddr at = 0x1000;
    for (const auto& code : forms) {
        // One compile for all values, each form at its own address: a block
        // compiled over and over at one address is refused.
        at += 0x40;
        BasicBlock block = build_block64_at(at, code.data(), code.size());
        CompiledBlock* compiled = m_jit->compile(block);
        ASSERT_NE(compiled, nullptr) << "opcode " << std::hex << int(code[0]) << " "
                                     << int(code[1]);
        for (const u64 a : values) {
            for (const u64 b : values) {
                const auto setup = [&](CpuState& cpu) {
                    cpu.init_long_mode();
                    cpu.rip = at;
                    cpu.gpr.rax = a;
                    cpu.gpr.rbx = b;
                    cpu.flags.rflags = 0x2 | FLAG_CF | FLAG_OF;
                };
                CpuState reference;
                setup(reference);
                Interpreter interpreter(reference, *m_memory);
                (void)interpreter.run(1);
                reference.materialize_lazy_flags();
                setup(*m_cpu);
                ASSERT_EQ(vitreo::cpu::jit::test::execute_like_dispatcher(
                              *m_jit, *compiled, *m_cpu), JitExecResult::Continue);
                // Both ways out of the record: a lazy condition and the flags.
                for (int cc = 0; cc < 16; ++cc) {
                    const int lazy = m_cpu->try_lazy_condition(static_cast<u8>(cc));
                    const int want = reference.try_lazy_condition(static_cast<u8>(cc));
                    if (lazy >= 0 && want >= 0) {
                        EXPECT_EQ(lazy, want) << "cc " << cc;
                    }
                }
                m_cpu->materialize_lazy_flags();
                constexpr u64 defined = FLAG_CF | FLAG_PF | FLAG_ZF | FLAG_SF | FLAG_OF;
                EXPECT_EQ(m_cpu->flags.rflags & defined, reference.flags.rflags & defined)
                    << std::hex << int(code[0]) << " a=" << a << " b=" << b;
                EXPECT_EQ(m_cpu->gpr.rax, reference.gpr.rax);
                EXPECT_EQ(m_cpu->gpr.rbx, reference.gpr.rbx);
            }
        }
    }
}

TEST_F(JitExecTest, FlagOverlayPairUsesHalfwordAccesses) {
    const u8 add_code[] = {0x01, 0xD8};  // add eax,ebx
    m_cpu->cf_overlay = 2;
    m_cpu->of_overlay = 2;
    EXPECT_EQ(jit_run(add_code, sizeof(add_code)), JitExecResult::Continue);
    EXPECT_EQ(m_cpu->cf_overlay, 0);
    EXPECT_EQ(m_cpu->of_overlay, 0);

    BasicBlock add_block = build_block(add_code, sizeof(add_code));
    CompiledBlock* add = m_jit->compile(add_block);
    ASSERT_NE(add, nullptr);
    // The write side is now one word store, not a STRB plus a paired STRH: a
    // full flag writer owns CF and OF, so clearing both overlays rides in the
    // same aligned word as the op byte. Publishing the record is what a block
    // boundary costs and the cost is the store COUNT -- one store is ~9.9% of
    // sc_blocksize bsz1 -- so a
    // regression to separate stores here is a measurable throughput
    // regression, which is what this assertion guards.
    EXPECT_TRUE(code_contains_word(
        *add, vitreo::cpu::jit::arm64::str_w_uoff(
                  vitreo::cpu::jit::REG_SCRATCH3,
                  vitreo::cpu::jit::REG_CPU_STATE,
                  vitreo::cpu::jit::flag_word_offset() >> 2)))
        << "full flag writer regressed to separate op / CF / OF stores";

    const u8 jnz_code[] = {0x75, 0x00};  // jnz next instruction
    BasicBlock jnz_block = build_block(jnz_code, sizeof(jnz_code));
    CompiledBlock* jnz = m_jit->compile(jnz_block);
    ASSERT_NE(jnz, nullptr);
    EXPECT_TRUE(code_contains_word(
        *jnz, vitreo::cpu::jit::arm64::ldrh_uoff(
                  2, vitreo::cpu::jit::REG_CPU_STATE,
                  vitreo::cpu::jit::cf_overlay_offset() >> 1)))
        << "lazy condition walk regressed to separate CF/OF overlay loads";
}

TEST_F(JitExecTest, Mode32CmpZeroUsesWzrWithoutMaterializingImmediate) {
    const u8 zero_code[] = {0x83, 0x3E, 0x00};  // cmp dword [esi],0
    BasicBlock zero_block = build_block(zero_code, sizeof(zero_code));
    CompiledBlock* zero = m_jit->compile(zero_block);
    ASSERT_NE(zero, nullptr);
    EXPECT_TRUE(code_contains_word(
        *zero, vitreo::cpu::jit::arm64::subs_w(
                   vitreo::cpu::jit::REG_SCRATCH0,
                   vitreo::cpu::jit::REG_SCRATCH0, 31)));
    EXPECT_FALSE(code_contains_word(
        *zero, vitreo::cpu::jit::arm64::movz_w(
                   vitreo::cpu::jit::REG_SCRATCH1, 0)))
        << "PE32 CMP zero regressed to materializing an immediate";

    const u8 nonzero_code[] = {0x83, 0x3E, 0x01};  // cmp dword [esi],1
    BasicBlock nonzero_block = build_block(nonzero_code,
                                           sizeof(nonzero_code));
    nonzero_block.start_addr = 0x2000;
    CompiledBlock* nonzero = m_jit->compile(nonzero_block);
    ASSERT_NE(nonzero, nullptr);
    EXPECT_TRUE(code_contains_word(
        *nonzero, vitreo::cpu::jit::arm64::movz_w(
                      vitreo::cpu::jit::REG_SCRATCH1, 1)))
        << "nonzero CMP immediate must retain ordinary materialization";
}

TEST_F(JitExecTest, Mode32AdcSbbZeroUseWzrAndSkipSourcePackOr) {
    const struct {
        std::array<u8, 3> code;
        u32 arithmetic;
    } cases[] = {
        {{{0x83, 0xD1, 0x00}},
         vitreo::cpu::jit::arm64::adcs_w(
             vitreo::cpu::jit::REG_SCRATCH0,
             vitreo::cpu::jit::REG_SCRATCH0, 31)},  // adc ecx,0
        {{{0x83, 0xD9, 0x00}},
         vitreo::cpu::jit::arm64::sbcs_w(
             vitreo::cpu::jit::REG_SCRATCH0,
             vitreo::cpu::jit::REG_SCRATCH0, 31)},  // sbb ecx,0
    };
    for (const auto& c : cases) {
        BasicBlock block = build_block(c.code.data(), c.code.size());
        CompiledBlock* compiled = m_jit->compile(block);
        ASSERT_NE(compiled, nullptr);
        EXPECT_TRUE(code_contains_word(*compiled, c.arithmetic));
        EXPECT_FALSE(code_contains_word(
            *compiled, vitreo::cpu::jit::arm64::movz_w(
                           vitreo::cpu::jit::REG_SCRATCH1, 0)));
        EXPECT_FALSE(code_contains_word(*compiled, 0xAA010084u))
            << "zero source must not be ORed into packed lazy flag_src";
        const u32 src_off = vitreo::cpu::jit::flag_src_offset();
        const u32 dst_off = vitreo::cpu::jit::flag_dst_offset();
        EXPECT_TRUE(code_contains_word(
            *compiled, vitreo::cpu::jit::arm64::add_x_imm(
                           vitreo::cpu::jit::REG_SCRATCH3,
                           vitreo::cpu::jit::REG_CPU_STATE, dst_off)));
        EXPECT_TRUE(code_contains_word(
            *compiled, vitreo::cpu::jit::arm64::stp_x_off(
                           vitreo::cpu::jit::REG_SCRATCH0,
                           vitreo::cpu::jit::REG_SCRATCH4,
                           vitreo::cpu::jit::REG_SCRATCH3, 0)));
        EXPECT_FALSE(code_contains_word(
            *compiled, vitreo::cpu::jit::arm64::str_x_uoff(
                           vitreo::cpu::jit::REG_SCRATCH4,
                           vitreo::cpu::jit::REG_CPU_STATE, src_off >> 3)));
        EXPECT_FALSE(code_contains_word(
            *compiled, vitreo::cpu::jit::arm64::str_x_uoff(
                           vitreo::cpu::jit::REG_SCRATCH3,
                           vitreo::cpu::jit::REG_CPU_STATE, dst_off >> 3)));
        EXPECT_FALSE(code_contains_word(
            *compiled, vitreo::cpu::jit::arm64::mov_w(
                           vitreo::cpu::jit::REG_SCRATCH3,
                           vitreo::cpu::jit::REG_SCRATCH0)));
    }
}

TEST_F(JitExecTest, Mode32MovWritesPinnedDestinationDirectly) {
    const u8 reg_code[] = {0x89, 0xD0};  // mov eax,edx
    BasicBlock block = build_block(reg_code, sizeof(reg_code));
    CompiledBlock* compiled = m_jit->compile(block);
    ASSERT_NE(compiled, nullptr);
    EXPECT_TRUE(code_contains_word(
        *compiled, vitreo::cpu::jit::arm64::mov_w(23, 25)));
    EXPECT_FALSE(code_contains_word(
        *compiled, vitreo::cpu::jit::arm64::mov_w(0, 25)));
    EXPECT_FALSE(code_contains_word(
        *compiled, vitreo::cpu::jit::arm64::mov_w(23, 0)));

    const u8 imm_code[] = {0xB8, 0x42, 0x00, 0x00, 0x00};
    block = build_block(imm_code, sizeof(imm_code));
    compiled = m_jit->compile(block);
    ASSERT_NE(compiled, nullptr);
    EXPECT_TRUE(code_contains_word(
        *compiled, vitreo::cpu::jit::arm64::movz_w(23, 0x42)));
    EXPECT_FALSE(code_contains_word(
        *compiled, vitreo::cpu::jit::arm64::movz_w(0, 0x42)));
    EXPECT_FALSE(code_contains_word(
        *compiled, vitreo::cpu::jit::arm64::mov_w(23, 0)));
}

TEST_F(JitExecTest, Mode32BinaryAluWritesPinnedDestinationDirectly) {
    const u8 reg_code[] = {0x01, 0xD0};  // add eax,edx
    BasicBlock block = build_block(reg_code, sizeof(reg_code));
    CompiledBlock* compiled = m_jit->compile(block);
    ASSERT_NE(compiled, nullptr);
    EXPECT_TRUE(code_contains_word(
        *compiled, vitreo::cpu::jit::arm64::adds_w(23, 23, 25)));
    EXPECT_FALSE(code_contains_word(
        *compiled, vitreo::cpu::jit::arm64::mov_w(0, 23)));
    EXPECT_FALSE(code_contains_word(
        *compiled, vitreo::cpu::jit::arm64::mov_w(1, 25)));
    EXPECT_FALSE(code_contains_word(
        *compiled, vitreo::cpu::jit::arm64::mov_w(23, 0)));

    m_cpu->gpr.set32(EAX, 0xFFFFFFFFu);
    m_cpu->gpr.set32(EDX, 1u);
    EXPECT_EQ(jit_run(reg_code, sizeof(reg_code)), JitExecResult::Continue);
    EXPECT_EQ(m_cpu->gpr.get32(EAX), 0u);
    m_cpu->materialize_lazy_flags();
    EXPECT_TRUE(m_cpu->flags.cf());
    EXPECT_TRUE(m_cpu->flags.zf());

    // Preserve both pre-write operands for lazy flags on a self-operation.
    const u8 self_code[] = {0x01, 0xC0};  // add eax,eax
    block = build_block(self_code, sizeof(self_code));
    block.start_addr = 0x2000;
    compiled = m_jit->compile(block);
    ASSERT_NE(compiled, nullptr);
    EXPECT_TRUE(code_contains_word(
        *compiled, vitreo::cpu::jit::arm64::mov_w(0, 23)));
    EXPECT_TRUE(code_contains_word(
        *compiled, vitreo::cpu::jit::arm64::mov_w(1, 23)));
    EXPECT_TRUE(code_contains_word(
        *compiled, vitreo::cpu::jit::arm64::adds_w(0, 0, 1)));

    // A direct write to the ESP pin must invalidate the cached [esp+disp]
    // frame before the following memory access.
    const u8 esp_code[] = {
        0x8B, 0x4C, 0x24, 0x04,  // mov ecx,[esp+4]
        0x83, 0xC4, 0x04,        // add esp,4
        0x8B, 0x44, 0x24, 0x04,  // mov eax,[esp+4]
    };
    m_cpu->rip = 0x1000;
    m_cpu->gpr.set32(ESP, 0x4000);
    ASSERT_TRUE(m_memory->write_u32(0x4004, 0x11111111u));
    ASSERT_TRUE(m_memory->write_u32(0x4008, 0x22222222u));
    CpuState reference = *m_cpu;
    ASSERT_TRUE(m_memory->write_bytes(0x1000, esp_code, sizeof(esp_code)));
    Interpreter interpreter(reference, *m_memory);
    ASSERT_EQ(interpreter.run(3), ExecResult::Continue);
    EXPECT_EQ(jit_run(esp_code, sizeof(esp_code)), JitExecResult::Continue);
    EXPECT_EQ(m_cpu->gpr.get32(ESP), reference.gpr.get32(ESP));
    EXPECT_EQ(m_cpu->gpr.get32(ECX), reference.gpr.get32(ECX));
    EXPECT_EQ(m_cpu->gpr.get32(EAX), reference.gpr.get32(EAX));
}

TEST_F(JitExecTest, Mode32ShiftWritesPinnedDestinationDirectly) {
    const u8 code[] = {0xD1, 0xE0};  // shl eax,1
    BasicBlock block = build_block(code, sizeof(code));
    CompiledBlock* compiled = m_jit->compile(block);
    ASSERT_NE(compiled, nullptr);
    EXPECT_TRUE(code_contains_word(
        *compiled, vitreo::cpu::jit::arm64::mov_w(4, 23)));
    EXPECT_TRUE(code_contains_word(
        *compiled, vitreo::cpu::jit::arm64::lsl_w_imm(23, 23, 1)));
    EXPECT_FALSE(code_contains_word(
        *compiled, vitreo::cpu::jit::arm64::mov_w(0, 23)));
    EXPECT_FALSE(code_contains_word(
        *compiled, vitreo::cpu::jit::arm64::mov_w(4, 0)));
    EXPECT_FALSE(code_contains_word(
        *compiled, vitreo::cpu::jit::arm64::mov_w(23, 0)));

    m_cpu->gpr.set32(EAX, 0x80000001u);
    EXPECT_EQ(jit_run(code, sizeof(code)), JitExecResult::Continue);
    EXPECT_EQ(m_cpu->gpr.get32(EAX), 2u);
    m_cpu->materialize_lazy_flags();
    EXPECT_TRUE(m_cpu->flags.cf());
    EXPECT_TRUE(m_cpu->flags.of());
    EXPECT_FALSE(m_cpu->flags.zf());
    EXPECT_FALSE(m_cpu->flags.sf());

    // Intel SDM Vol. 2: a masked count of zero preserves destination and flags.
    const u8 cl_zero[] = {0xD3, 0xE0};  // shl eax,cl
    m_cpu->gpr.set32(EAX, 0x12345678u);
    m_cpu->gpr.set32(ECX, 0u);
    m_cpu->flags.rflags = 0x8D7u;
    m_cpu->flag_op = CpuState::FlagOp::None;
    const u64 flags_before = m_cpu->flags.rflags;
    EXPECT_EQ(jit_run(cl_zero, sizeof(cl_zero)), JitExecResult::Continue);
    EXPECT_EQ(m_cpu->gpr.get32(EAX), 0x12345678u);
    EXPECT_EQ(m_cpu->flags.rflags, flags_before);
    EXPECT_EQ(m_cpu->flag_op, CpuState::FlagOp::None);
}

TEST_F(JitExecTest, Mode32LoopBackUsesBitTestIterationCap) {
    const u8 code[] = {
        0x40,                         // inc eax
        0x83, 0xE9, 0x01,             // sub ecx,1
        0x75, 0xFA,                   // jnz loop header
    };
    BasicBlock block = build_block(code, sizeof(code));
    CompiledBlock* compiled = m_jit->compile(block);
    ASSERT_NE(compiled, nullptr);

    EXPECT_TRUE(code_contains_word(
        *compiled, vitreo::cpu::jit::arm64::add_w_imm(
                       vitreo::cpu::jit::REG_LOOP_CTR,
                       vitreo::cpu::jit::REG_LOOP_CTR, 1)));
    EXPECT_TRUE(code_contains_word(
        *compiled, vitreo::cpu::jit::arm64::tbnz(
                       vitreo::cpu::jit::REG_LOOP_CTR, 16, 8)));
    EXPECT_TRUE(code_contains_word(
        *compiled, vitreo::cpu::jit::arm64::sub_w_imm(
                       vitreo::cpu::jit::REG_LOOP_CTR,
                       vitreo::cpu::jit::REG_LOOP_CTR, 1)));
    EXPECT_FALSE(code_contains_word(
        *compiled, vitreo::cpu::jit::arm64::movz_w(
                       vitreo::cpu::jit::REG_SCRATCH1, 0xFFFFu)));
    EXPECT_FALSE(code_contains_word(
        *compiled, vitreo::cpu::jit::arm64::subs_w(
                       31, vitreo::cpu::jit::REG_LOOP_CTR,
                       vitreo::cpu::jit::REG_SCRATCH1)));
}

TEST_F(JitExecTest, Mode32PinEntryUsesFourPairLoadsAndPreservesHighHalves) {
    const u8 code[] = {0x90};  // nop
    for (u8 reg = 0; reg < 8; ++reg) {
        m_cpu->gpr.r[reg] = (0xA0B0C000ull + reg) << 32
                          | (0x10203040ull + reg);
    }
    const std::array<u64, 8> before = {
        m_cpu->gpr.r[0], m_cpu->gpr.r[1], m_cpu->gpr.r[2], m_cpu->gpr.r[3],
        m_cpu->gpr.r[4], m_cpu->gpr.r[5], m_cpu->gpr.r[6], m_cpu->gpr.r[7],
    };

    BasicBlock block = build_block(code, sizeof(code));
    CompiledBlock* compiled = m_jit->compile(block);
    ASSERT_NE(compiled, nullptr);

    EXPECT_TRUE(code_contains_word(
        *compiled, vitreo::cpu::jit::arm64::ldp_x_off(
                       23, 24, vitreo::cpu::jit::REG_CPU_STATE, 0)));
    EXPECT_TRUE(code_contains_word(
        *compiled, vitreo::cpu::jit::arm64::ldp_x_off(
                       25, 26, vitreo::cpu::jit::REG_CPU_STATE, 2)));
    EXPECT_TRUE(code_contains_word(
        *compiled, vitreo::cpu::jit::arm64::ldp_x_off(
                       12, 13, vitreo::cpu::jit::REG_CPU_STATE, 4)));
    EXPECT_TRUE(code_contains_word(
        *compiled, vitreo::cpu::jit::arm64::ldp_x_off(
                       27, 28, vitreo::cpu::jit::REG_CPU_STATE, 6)));
    for (u8 reg = 0; reg < 8; ++reg) {
        EXPECT_FALSE(code_contains_word(
            *compiled, vitreo::cpu::jit::arm64::ldr_w_uoff(
                           static_cast<u8>(reg < 4 ? 23 + reg
                                                   : reg < 6 ? 8 + reg
                                                             : 21 + reg),
                           vitreo::cpu::jit::REG_CPU_STATE,
                           vitreo::cpu::jit::gpr_off(reg) >> 2)));
    }

    EXPECT_EQ(test::execute_like_dispatcher(*m_jit, *compiled, *m_cpu), JitExecResult::Continue);
    for (u8 reg = 0; reg < 8; ++reg) {
        EXPECT_EQ(m_cpu->gpr.r[reg], before[reg]);
    }
}
