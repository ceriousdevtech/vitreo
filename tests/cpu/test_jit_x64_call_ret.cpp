// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
// JIT execution tests -- x64 indirect CALL and RET

#include "jit_exec_test_fixture.hpp"

TEST_F(JitExecTest, X64RegisterIndirectCallResolvesTargetDirectlyIntoSafeHome) {
    JitLinkGuard link_guard;
    BlockCache cache;
    JitCompiler jit(*m_memory);
    jit.set_block_cache(&cache);

    // call r10. The target must survive the fault-capable guest stack store,
    // so X21 remains its across-helper home; loading it there directly avoids
    // the former X1 -> X21 copy without changing architectural ordering.
    const u8 code[] = {0x41, 0xFF, 0xD2};
    BasicBlock block = build_block64_at(0x1000, code, sizeof(code));
    CompiledBlock* compiled = jit.compile(block);
    ASSERT_NE(compiled, nullptr);

    EXPECT_FALSE(code_contains_word(
        *compiled, arm64::mov_x(REG_CALL_TMP, REG_SCRATCH1)));

    m_cpu->init_long_mode();
    m_cpu->gpr.rsp = 0x10000;
    m_cpu->gpr.r10 = 0x2000;
    m_cpu->rip = 0x1000;
    ASSERT_EQ(test::execute_like_dispatcher(jit, *compiled, *m_cpu), JitExecResult::Continue);
    EXPECT_EQ(m_cpu->rip, 0x2000u);
    EXPECT_EQ(m_cpu->gpr.rsp, 0xFFF8u);
    EXPECT_EQ(m_memory->read_u64(0xFFF8).value_or(0), 0x1003u);
}

// Same home for a memory operand: call [rbx] loads the target straight into
// X21 rather than into X1 and copying it. RED before the change (the load
// landed in X1, then MOV X21, X1).
TEST_F(JitExecTest, X64MemoryIndirectCallLoadsTargetDirectlyIntoSafeHome) {
    JitLinkGuard link_guard;
    BlockCache cache;
    JitCompiler jit(*m_memory);
    jit.set_block_cache(&cache);

    const u8 code[] = {0xFF, 0x13};  // call qword ptr [rbx]
    BasicBlock block = build_block64_at(0x1000, code, sizeof(code));
    CompiledBlock* compiled = jit.compile(block);
    ASSERT_NE(compiled, nullptr);

    EXPECT_FALSE(code_contains_word(
        *compiled, arm64::mov_x(REG_CALL_TMP, REG_SCRATCH1)));

    ASSERT_TRUE(m_memory->write_u64(0x8000, 0x2000));
    m_cpu->init_long_mode();
    m_cpu->gpr.rsp = 0x10000;
    m_cpu->gpr.rbx = 0x8000;
    m_cpu->rip = 0x1000;
    ASSERT_EQ(test::execute_like_dispatcher(jit, *compiled, *m_cpu), JitExecResult::Continue);
    EXPECT_EQ(m_cpu->rip, 0x2000u);
    EXPECT_EQ(m_cpu->gpr.rsp, 0xFFF8u);
    EXPECT_EQ(m_memory->read_u64(0xFFF8).value_or(0), 0x1002u);
}

TEST_F(JitExecTest, X64RetUsesGuestModifiedReturnAddress) {
    // Intel SDM Vol. 2 RET: the qword at [RSP] is the architectural return
    // target. A native continuation may predict 0x1005, but it must still
    // observe that the callee replaced the saved RIP with 0x3000.
    JitLinkGuard link_guard;
    BlockCache cache;
    m_jit->set_block_cache(&cache);

    auto publish64 = [&](GuestAddr address, const u8* code, usize length) {
        BasicBlock block = build_block64_at(address, code, length);
        BasicBlock* cached = cache.insert(std::move(block));
        ASSERT_NE(cached, nullptr);
        CompiledBlock* compiled = m_jit->compile(*cached);
        ASSERT_NE(compiled, nullptr);
        publish_compiled(*cached, *compiled);
        ASSERT_NE(cache.lookup(address), nullptr);
    };

    const u8 predicted_return[] = {
        0xB8, 0x11, 0x00, 0x00, 0x00, // mov eax,0x11 (must not execute)
    };
    const u8 alternate_return[] = {
        0xB8, 0x22, 0x00, 0x00, 0x00, // mov eax,0x22
    };
    const u8 callee[] = {
        0x48, 0xB8, 0x00, 0x30, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x48, 0x89, 0x04, 0x24,       // mov [rsp],rax
        0xC3,                         // ret
    };
    publish64(0x1005, predicted_return, sizeof(predicted_return));
    publish64(0x3000, alternate_return, sizeof(alternate_return));
    publish64(0x2000, callee, sizeof(callee));

    const u8 caller[] = {
        0xE8, 0xFB, 0x0F, 0x00, 0x00, // call 0x2000; predicted RIP 0x1005
    };
    BasicBlock caller_block = build_block64_at(0x1000, caller, sizeof(caller));
    CompiledBlock* caller_compiled = m_jit->compile(caller_block);
    ASSERT_NE(caller_compiled, nullptr);

    m_cpu->init_long_mode();
    m_cpu->gpr.rsp = 0x10000;
    m_cpu->gpr.rax = 0;
    m_cpu->rip = 0x1000;
    m_cpu->flags.rflags = 0x8D7u;
    EXPECT_EQ(test::execute_like_dispatcher(*m_jit, *caller_compiled, *m_cpu),
              JitExecResult::Continue);
    m_cpu->materialize_lazy_flags();

    EXPECT_EQ(m_cpu->gpr.rax, 0x22u);
    EXPECT_EQ(m_cpu->gpr.rsp, 0x10000u);
    EXPECT_EQ(m_cpu->rip, 0x3005u);
    EXPECT_EQ(m_cpu->flags.rflags, 0x8D7u);
    m_jit->set_block_cache(nullptr);
}

TEST_F(JitExecTest, X64NestedCallRetImm16RestoresGuestStack) {
    // outer pushes one argument, mid calls inner, then RET 8 releases the
    // outer argument. This exercises nested LIFO return targets plus the
    // zero-extended imm16 cleanup in one linked x64 chain.
    JitLinkGuard link_guard;
    BlockCache cache;
    m_jit->set_block_cache(&cache);

    auto publish64 = [&](GuestAddr address, const u8* code, usize length) {
        BasicBlock block = build_block64_at(address, code, length);
        BasicBlock* cached = cache.insert(std::move(block));
        ASSERT_NE(cached, nullptr);
        CompiledBlock* compiled = m_jit->compile(*cached);
        ASSERT_NE(compiled, nullptr);
        publish_compiled(*cached, *compiled);
        ASSERT_NE(cache.lookup(address), nullptr);
    };

    const u8 outer_return[] = {0x48, 0x89, 0xC2}; // mov rdx,rax
    const u8 mid_return[] = {0xC2, 0x08, 0x00};   // ret 8
    const u8 inner[] = {
        0xB8, 0x07, 0x00, 0x00, 0x00, // mov eax,7
        0xC3,                         // ret
    };
    const u8 mid_call[] = {
        0xE8, 0xFB, 0x0F, 0x00, 0x00, // call 0x3000; return 0x2005
    };
    publish64(0x1007, outer_return, sizeof(outer_return));
    publish64(0x2005, mid_return, sizeof(mid_return));
    publish64(0x3000, inner, sizeof(inner));
    publish64(0x2000, mid_call, sizeof(mid_call));

    const u8 outer[] = {
        0x6A, 0x11,                   // push 0x11
        0xE8, 0xF9, 0x0F, 0x00, 0x00, // call 0x2000; return 0x1007
    };
    BasicBlock outer_block = build_block64_at(0x1000, outer, sizeof(outer));
    CompiledBlock* outer_compiled = m_jit->compile(outer_block);
    ASSERT_NE(outer_compiled, nullptr);

    m_cpu->init_long_mode();
    m_cpu->gpr.rsp = 0x10000;
    m_cpu->gpr.rax = 0;
    m_cpu->gpr.rdx = 0;
    m_cpu->rip = 0x1000;
    m_cpu->flags.rflags = 0x8D7u;
    EXPECT_EQ(test::execute_like_dispatcher(*m_jit, *outer_compiled, *m_cpu),
              JitExecResult::Continue);
    m_cpu->materialize_lazy_flags();

    EXPECT_EQ(m_cpu->gpr.rax, 7u);
    EXPECT_EQ(m_cpu->gpr.rdx, 7u);
    EXPECT_EQ(m_cpu->gpr.rsp, 0x10000u);
    EXPECT_EQ(m_cpu->rip, 0x100Au);
    EXPECT_EQ(m_cpu->flags.rflags, 0x8D7u);
    m_jit->set_block_cache(nullptr);
}

TEST_F(JitExecTest, X64RetUnmappedStackReadFaultIsPrecise) {
    // RET must complete its stack read before changing RSP or RIP. An
    // unmapped [RSP] therefore raises a read AV attributed to RET with all
    // architectural state still at the instruction boundary.
    const u8 code[] = {0xC3};
    BasicBlock block = build_block64(code, sizeof(code));
    CompiledBlock* compiled = m_jit->compile(block);
    ASSERT_NE(compiled, nullptr);

    constexpr u64 unmapped_stack = 0x20000000ull;
    m_cpu->init_long_mode();
    m_cpu->gpr.rsp = unmapped_stack;
    m_cpu->rip = 0x1000;
    m_cpu->flags.rflags = 0x8D7u;
    EXPECT_EQ(test::execute_like_dispatcher(*m_jit, *compiled, *m_cpu), JitExecResult::Continue);
    m_cpu->materialize_lazy_flags();

    ASSERT_TRUE(m_cpu->pending_raise.active);
    EXPECT_EQ(m_cpu->pending_raise.code, 0xC0000005u);
    EXPECT_EQ(m_cpu->pending_raise.args[0], 0u);
    EXPECT_EQ(m_cpu->pending_raise.args[1], unmapped_stack);
    EXPECT_EQ(m_cpu->rip, 0x1000u);
    EXPECT_EQ(m_cpu->gpr.rsp, unmapped_stack);
    EXPECT_EQ(m_cpu->flags.rflags, 0x8D7u);
}

// Microsoft x64 ABI: RBX and RBP are nonvolatile. A callee that returns 1
// in EAX, even through a tail JMP, must not replace the caller's RBP. The
// UCRT small-block pop keeps the user pointer in RBP across such a call and
// then does `mov rax, rbp`. Intel SDM Vol. 2
// CALL/RET: the return address of the original CALL is what the tail JMP's
// target returns to, after the frame that used CALL (not JMP) to reach it.
TEST_F(JitExecTest, X64RbpSurvivesTailJmpCalleeThatReturnsOne) {
    JitLinkGuard link_guard;
    BlockCache cache;
    m_jit->set_block_cache(&cache);

    auto publish64 = [&](GuestAddr address, const u8* code, usize length) {
        BasicBlock block = build_block64_at(address, code, length);
        BasicBlock* cached = cache.insert(std::move(block));
        ASSERT_NE(cached, nullptr);
        CompiledBlock* compiled = m_jit->compile(*cached);
        ASSERT_NE(compiled, nullptr);
        publish_compiled(*cached, *compiled);
        ASSERT_NE(cache.lookup(address), nullptr);
    };

    // xor r8d, r8d; jmp 0x2200
    const u8 thunk[] = {
        0x45, 0x33, 0xC0,
        0xE9, 0xF8, 0x00, 0x00, 0x00,
    };
    // mov eax, 1; ret
    const u8 returns_one[] = {
        0xB8, 0x01, 0x00, 0x00, 0x00,
        0xC3,
    };
    // push rbx; sub rsp, 0x20; mov ebx, 1; shl rbx, 1; call 0x2100;
    // add rsp, 0x20; pop rbx; ret
    const u8 frame[] = {
        0x53,
        0x48, 0x83, 0xEC, 0x20,
        0xBB, 0x01, 0x00, 0x00, 0x00,
        0x48, 0xD1, 0xE3,
        0xE8, 0xEE, 0x00, 0x00, 0x00,
        0x48, 0x83, 0xC4, 0x20,
        0x5B,
        0xC3,
    };
    // add rsp, 0x20; pop rbx; ret  -- the call inside the frame ends that block.
    const u8 frame_return[] = {
        0x48, 0x83, 0xC4, 0x20,
        0x5B,
        0xC3,
    };
    // mov rax, rbp -- the caller's continuation after the frame returns.
    const u8 caller_return[] = {0x48, 0x89, 0xE8};
    publish64(0x2100, thunk, sizeof(thunk));
    publish64(0x2200, returns_one, sizeof(returns_one));
    publish64(0x2000, frame, sizeof(frame));
    publish64(0x2012, frame_return, sizeof(frame_return));
    publish64(0x100F, caller_return, sizeof(caller_return));

    // movabs rbp, 0x100000030; call 0x2000; mov rax, rbp
    const u8 caller[] = {
        0x48, 0xBD, 0x30, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
        0xE8, 0xF1, 0x0F, 0x00, 0x00,
        0x48, 0x89, 0xE8,
    };
    BasicBlock caller_block = build_block64_at(0x1000, caller, sizeof(caller));
    CompiledBlock* caller_compiled = m_jit->compile(caller_block);
    ASSERT_NE(caller_compiled, nullptr);

    m_cpu->init_long_mode();
    m_cpu->gpr.rsp = 0x10000;
    m_cpu->gpr.rax = 0;
    m_cpu->gpr.rbx = 0xABCDEF;
    m_cpu->gpr.rbp = 0;
    m_cpu->rip = 0x1000;
    EXPECT_EQ(test::execute_like_dispatcher(*m_jit, *caller_compiled, *m_cpu),
              JitExecResult::Continue);

    EXPECT_EQ(m_cpu->gpr.rax, 0x100000030ull);
    EXPECT_EQ(m_cpu->gpr.rbp, 0x100000030ull);
    EXPECT_EQ(m_cpu->gpr.rbx, 0xABCDEFull);
    EXPECT_EQ(m_cpu->rip, 0x1012u);
    m_jit->set_block_cache(nullptr);
}

// Intel SDM Vol. 2 MOV r32 and ADD r64: `mov ebp, r8d` zero-extends, then
// `add rbp, rdi` is a full 64-bit sum. A 4 GiB-aligned segment plus a low
// 32-bit offset must come back as segment+offset, not the offset alone.
// This is the address the UCRT small-block pop returns in RBP.
TEST_F(JitExecTest, X64SegmentPlusLowOffsetKeepsHighHalf) {
    constexpr GuestAddr kSegment = 0x100000000ull;
    ASSERT_TRUE(m_memory->map_region(kSegment, 0x1000,
                                     MemoryProtection::ReadWrite));
    // count = 1 in bits 32..47, offset = 0x30. The marker sits at the
    // user pointer, past the 8-byte header.
    ASSERT_TRUE(m_memory->write_u64(kSegment, (1ull << 32) | 0x30ull));
    ASSERT_TRUE(m_memory->write_u32(kSegment + 0x30, 0xA1B2C3D4u));

    // mov r8, [rdi]; mov rdx, r8; shr rdx, 0x20; test dx, dx; je +0;
    // dec dx; mov ebp, r8d; add rbp, rdi; mov eax, [rbp]; mov r9, rbp.
    // Count is nonzero, so the je is not taken (rel8 0 falls through).
    const u8 code[] = {
        0x4C, 0x8B, 0x07,
        0x49, 0x8B, 0xD0,
        0x48, 0xC1, 0xEA, 0x20,
        0x66, 0x85, 0xD2,
        0x74, 0x00,
        0x66, 0xFF, 0xCA,
        0x41, 0x8B, 0xE8,
        0x48, 0x03, 0xEF,
        0x8B, 0x45, 0x00,
        0x49, 0x89, 0xE9,
    };
    BasicBlock block = build_block64_at(0x1000, code, sizeof(code));
    CompiledBlock* compiled = m_jit->compile(block);
    ASSERT_NE(compiled, nullptr);

    m_cpu->init_long_mode();
    m_cpu->gpr.rdi = kSegment;
    m_cpu->gpr.rbp = 0x1111111111111111ull;
    m_cpu->rip = 0x1000;
    EXPECT_EQ(test::execute_like_dispatcher(*m_jit, *compiled, *m_cpu),
              JitExecResult::Continue);
    EXPECT_FALSE(m_cpu->pending_raise.active);
    EXPECT_EQ(m_cpu->gpr.r9, kSegment + 0x30);
    EXPECT_EQ(m_cpu->gpr.rbp, kSegment + 0x30);
    EXPECT_EQ(static_cast<u32>(m_cpu->gpr.rax), 0xA1B2C3D4u);
}

// The UCRT small-block pop keeps that pointer in RBP across LOCK CMPXCHG
// and two calls that return 1, then copies it to RAX. Microsoft x64 ABI:
// RBP is nonvolatile, so those calls must not replace it. Intel SDM Vol. 2
// CMPXCHG: RAX is the accumulator; a matching exchange leaves RBP alone.
TEST_F(JitExecTest, X64SmallBinPopKeepsPointerAcrossCallsThatReturnOne) {
    JitLinkGuard link_guard;
    BlockCache cache;
    m_jit->set_block_cache(&cache);

    CompiledBlock* start = nullptr;
    auto publish64 = [&](GuestAddr address, const u8* code, usize length) {
        BasicBlock block = build_block64_at(address, code, length);
        BasicBlock* cached = cache.insert(std::move(block));
        ASSERT_NE(cached, nullptr);
        CompiledBlock* compiled = m_jit->compile(*cached);
        ASSERT_NE(compiled, nullptr);
        publish_compiled(*cached, *compiled);
        ASSERT_NE(cache.lookup(address), nullptr);
        if (address == 0x1000) start = compiled;
    };

    constexpr GuestAddr kSegment = 0x100000000ull;
    ASSERT_TRUE(m_memory->map_region(kSegment, 0x1000,
                                     MemoryProtection::ReadWrite));
    ASSERT_TRUE(m_memory->write_u64(kSegment, (1ull << 32) | 0x30ull));
    ASSERT_TRUE(m_memory->write_u32(kSegment + 0x30, 0));

    // Through the first call. je/jne miss to 0x1080. call -> 0x1400.
    const u8 pop[] = {
        0x4C, 0x8B, 0x07, 0x49, 0x8B, 0xD0, 0x48, 0xC1, 0xEA, 0x20, 0x66,
        0x85, 0xD2, 0x74, 0x71, 0x66, 0xFF, 0xCA, 0x41, 0x8B, 0xE8, 0x48,
        0x03, 0xEF, 0x49, 0x8B, 0xC0, 0x48, 0xC1, 0xE8, 0x30, 0x66, 0xFF,
        0xC0, 0x0F, 0xB7, 0xC8, 0x48, 0xC1, 0xE1, 0x10, 0x0F, 0xB7, 0xC2,
        0x48, 0x0B, 0xC8, 0x8B, 0x45, 0x00, 0x48, 0xC1, 0xE1, 0x20, 0x48,
        0x0B, 0xC8, 0x49, 0x8B, 0xC0, 0xF0, 0x48, 0x0F, 0xB1, 0x0F, 0x4C,
        0x3B, 0xC0, 0x75, 0x3A, 0xE8, 0xB5, 0x03, 0x00, 0x00,
    };
    // call 0x1400; the return block is published at 0x1050.
    const u8 second_call[] = {0xE8, 0xB0, 0x03, 0x00, 0x00};
    const u8 finish[] = {0x48, 0x89, 0xE8, 0xC3};
    const u8 fail[] = {0x31, 0xC0, 0xC3};
    const u8 returns_one[] = {0xB8, 0x01, 0x00, 0x00, 0x00, 0xC3};

    publish64(0x1400, returns_one, sizeof(returns_one));
    publish64(0x1080, fail, sizeof(fail));
    publish64(0x1050, finish, sizeof(finish));
    publish64(0x104B, second_call, sizeof(second_call));
    publish64(0x1000, pop, sizeof(pop));

    m_cpu->init_long_mode();
    m_cpu->gpr.rdi = kSegment;
    m_cpu->gpr.rbp = 0x1111111111111111ull;
    m_cpu->gpr.rsp = 0x9000;
    m_cpu->rip = 0x1000;
    ASSERT_NE(start, nullptr);
    EXPECT_EQ(test::execute_like_dispatcher(*m_jit, *start, *m_cpu),
              JitExecResult::Continue);
    EXPECT_FALSE(m_cpu->pending_raise.active);
    EXPECT_EQ(m_cpu->gpr.rax, kSegment + 0x30);
    EXPECT_EQ(m_cpu->gpr.rbp, kSegment + 0x30);
    m_jit->set_block_cache(nullptr);
}

// UCRT segment init: each free slot
// stores the offset of the next slot, `low32(current + size) - low32(segment)`.
// Intel SDM Vol. 2 LEA / SUB r32: the stored dword is the next offset, so a
// 4-slot run of 0x20-byte blocks starting at segment+0x30 yields 0x50, 0x70,
// 0x90. A self-link (each slot storing its own offset) hands every pop the
// same pointer.
TEST_F(JitExecTest, X64FreelistInitStoresNextOffset) {
    JitLinkGuard link_guard;
    BlockCache cache;
    m_jit->set_block_cache(&cache);

    CompiledBlock* at_1000 = nullptr;
    CompiledBlock* at_101f = nullptr;
    CompiledBlock* at_1022 = nullptr;
    CompiledBlock* at_1036 = nullptr;
    auto publish64 = [&](GuestAddr address, const u8* code, usize length) {
        BasicBlock block = build_block64_at(address, code, length);
        BasicBlock* cached = cache.insert(std::move(block));
        ASSERT_NE(cached, nullptr);
        CompiledBlock* compiled = m_jit->compile(*cached);
        ASSERT_NE(compiled, nullptr);
        publish_compiled(*cached, *compiled);
        if (address == 0x1000) at_1000 = compiled;
        else if (address == 0x101F) at_101f = compiled;
        else if (address == 0x1022) at_1022 = compiled;
        else if (address == 0x1036) at_1036 = compiled;
    };

    const u8 head[] = {
        0x0F, 0xB7, 0x9F, 0x90, 0x00, 0x00, 0x00,
        0x0F, 0xB7, 0x8F, 0x92, 0x00, 0x00, 0x00,
        0x8D, 0x43, 0xFF,
        0x0F, 0xAF, 0xC1,
        0x4C, 0x63, 0xD0,
        0x4C, 0x03, 0xD2,
        0x49, 0x3B, 0xD2,
        0x73, 0x17,
    };
    const u8 enter[] = {
        0x44, 0x8B, 0xD9,
        0x4B, 0x8D, 0x0C, 0x03,
        0x8B, 0xC1,
        0x41, 0x2B, 0xC1,
        0x41, 0x89, 0x00,
        0x4C, 0x8B, 0xC1,
        0x49, 0x3B, 0xCA,
        0x72, 0xEC,
    };
    const u8 body[] = {
        0x4B, 0x8D, 0x0C, 0x03,
        0x8B, 0xC1,
        0x41, 0x2B, 0xC1,
        0x41, 0x89, 0x00,
        0x4C, 0x8B, 0xC1,
        0x49, 0x3B, 0xCA,
        0x72, 0xEC,
    };
    const u8 done[] = {0xC3};
    publish64(0x1036, done, sizeof(done));
    publish64(0x1022, body, sizeof(body));
    publish64(0x101F, enter, sizeof(enter));
    publish64(0x1000, head, sizeof(head));

    constexpr GuestAddr kSegment = 0x6204000ull;
    ASSERT_TRUE(m_memory->map_region(kSegment, 0x1000,
                                     MemoryProtection::ReadWrite));
    ASSERT_TRUE(m_memory->write_u16(0x2000 + 0x90, 4));
    ASSERT_TRUE(m_memory->write_u16(0x2000 + 0x92, 0x20));

    m_cpu->init_long_mode();
    m_cpu->gpr.rdi = 0x2000;
    m_cpu->gpr.r9 = kSegment;
    m_cpu->gpr.rdx = kSegment + 0x30;
    m_cpu->gpr.r8 = kSegment + 0x30;
    m_cpu->gpr.rsp = 0x9000;
    ASSERT_TRUE(m_memory->write_u64(0x9000, 0xDEAD));
    m_cpu->rip = 0x1000;
    ASSERT_NE(at_1000, nullptr);
    for (int step = 0; step < 16 && m_cpu->rip != 0xDEAD; ++step) {
        CompiledBlock* next = nullptr;
        if (m_cpu->rip == 0x1000) next = at_1000;
        else if (m_cpu->rip == 0x101F) next = at_101f;
        else if (m_cpu->rip == 0x1022) next = at_1022;
        else if (m_cpu->rip == 0x1036) next = at_1036;
        ASSERT_NE(next, nullptr) << "stopped at rip 0x" << std::hex << m_cpu->rip;
        EXPECT_EQ(test::execute_like_dispatcher(*m_jit, *next, *m_cpu),
                  JitExecResult::Continue);
        EXPECT_FALSE(m_cpu->pending_raise.active);
    }
    EXPECT_EQ(m_cpu->rip, 0xDEADu);

    auto dword_at = [&](GuestAddr addr) {
        auto read = m_memory->read_u32(addr);
        EXPECT_TRUE(read.is_ok());
        return read.is_ok() ? read.value() : 0xffffffffu;
    };
    EXPECT_EQ(dword_at(kSegment + 0x30), 0x50u);
    EXPECT_EQ(dword_at(kSegment + 0x50), 0x70u);
    EXPECT_EQ(dword_at(kSegment + 0x70), 0x90u);
    m_jit->set_block_cache(nullptr);
}

// UCRT small-bin free, through the successful cmpxchg.
// Intel SDM Vol. 2 AND/SUB/MOV/CMPXCHG: freeing a block that is not the
// freelist head stores the old head offset at the block and swings the head
// to that block. A self-link here (the stored dword equals the freed block's
// own offset) makes every later pop return the same pointer.
TEST_F(JitExecTest, X64FreelistPushStoresOldHead) {
    JitLinkGuard link_guard;
    BlockCache cache;
    m_jit->set_block_cache(&cache);

    const u8 push[] = {
        0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10, 0x57,
        0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0xDA, 0x44, 0x8B, 0xD2, 0x48,
        0x81, 0xE3, 0x00, 0xC0, 0xFF, 0xFF, 0x4C, 0x8B, 0xCA, 0x48, 0x8B,
        0xF9, 0x44, 0x2B, 0xD3, 0x4C, 0x8B, 0x03, 0x49, 0x8B, 0xC8, 0x45,
        0x89, 0x01, 0x48, 0xC1, 0xE9, 0x20, 0x66, 0xFF, 0xC1, 0x66, 0x3B,
        0x8F, 0x90, 0x00, 0x00, 0x00, 0x66, 0x1B, 0xC0, 0x66, 0x23, 0xC1,
        0x0F, 0xB7, 0xD0, 0x49, 0x8B, 0xC0, 0x48, 0xC1, 0xE8, 0x30, 0x66,
        0xFF, 0xC0, 0x0F, 0xB7, 0xC8, 0x49, 0x8B, 0xC0, 0x48, 0xC1, 0xE1,
        0x10, 0x48, 0x0B, 0xCA, 0x48, 0xC1, 0xE1, 0x20, 0x49, 0x0B, 0xCA,
        0xF0, 0x48, 0x0F, 0xB1, 0x0B, 0x4C, 0x3B, 0xC0, 0x74, 0x05,
    };
    BasicBlock block = build_block64_at(0x1000, push, sizeof(push));
    BasicBlock* cached = cache.insert(std::move(block));
    ASSERT_NE(cached, nullptr);
    CompiledBlock* compiled = m_jit->compile(*cached);
    ASSERT_NE(compiled, nullptr);
    publish_compiled(*cached, *compiled);

    constexpr GuestAddr kSegment = 0x6204000ull;
    constexpr GuestAddr kBlock = kSegment + 0x90;
    ASSERT_TRUE(m_memory->map_region(kSegment, 0x1000, MemoryProtection::ReadWrite));
    ASSERT_TRUE(m_memory->write_u64(kSegment, (1ull << 48) | (0x10ull << 32) | 0x50ull));
    ASSERT_TRUE(m_memory->write_u32(kBlock, 0));
    ASSERT_TRUE(m_memory->write_u16(0x2000 + 0x90, 0x3fc));

    m_cpu->init_long_mode();
    m_cpu->gpr.rcx = 0x2000;
    m_cpu->gpr.rdx = kBlock;
    m_cpu->gpr.rsp = 0x8000;
    m_cpu->rip = 0x1000;
    EXPECT_EQ(test::execute_like_dispatcher(*m_jit, *compiled, *m_cpu),
              JitExecResult::Continue);
    EXPECT_FALSE(m_cpu->pending_raise.active);
    EXPECT_EQ(m_cpu->rip, 0x1072u);

    auto dword_at = [&](GuestAddr addr) {
        auto read = m_memory->read_u32(addr);
        EXPECT_TRUE(read.is_ok());
        return read.is_ok() ? read.value() : 0xffffffffu;
    };
    auto qword_at = [&](GuestAddr addr) {
        auto read = m_memory->read_u64(addr);
        EXPECT_TRUE(read.is_ok());
        return read.is_ok() ? read.value() : ~0ull;
    };
    EXPECT_EQ(dword_at(kBlock), 0x50u);
    EXPECT_EQ(qword_at(kSegment), (2ull << 48) | (0x11ull << 32) | 0x90ull);
    m_jit->set_block_cache(nullptr);
}

// The UCRT pop installs the dword at the popped block as the new freelist
// head. Intel SDM Vol. 2 MOV r32: the load
// zero-extends, so the high half of a recycled block (user bytes the free
// path did not overwrite) must not become part of the header, and the old
// head offset must not be reused in its place.
TEST_F(JitExecTest, X64FreelistPopInstallsLoadedNextOffset) {
    constexpr GuestAddr kSegment = 0x6204000ull;
    constexpr GuestAddr kBlock = kSegment + 0x1690;
    ASSERT_TRUE(m_memory->map_region(kSegment, 0x2000, MemoryProtection::ReadWrite));
    constexpr u64 kOld = 0xf8014800001690ull;
    ASSERT_TRUE(m_memory->write_u64(kSegment, kOld));
    ASSERT_TRUE(m_memory->write_u64(kBlock, 0x5445475f000016b0ull));

    // mov eax, [rbp]; shl rcx, 0x20; or rcx, rax; mov rax, r8;
    // lock cmpxchg [rdi], rcx; ret
    const u8 code[] = {
        0x8B, 0x45, 0x00,
        0x48, 0xC1, 0xE1, 0x20,
        0x48, 0x0B, 0xC8,
        0x49, 0x8B, 0xC0,
        0xF0, 0x48, 0x0F, 0xB1, 0x0F,
        0xC3,
    };
    BasicBlock block = build_block64(code, sizeof(code));
    CompiledBlock* compiled = m_jit->compile(block);
    ASSERT_NE(compiled, nullptr);

    m_cpu->init_long_mode();
    m_cpu->gpr.rdi = kSegment;
    m_cpu->gpr.rbp = kBlock;
    m_cpu->gpr.r8 = kOld;
    m_cpu->gpr.rcx = (0xf9ull << 16) | 0x147ull;
    m_cpu->gpr.rsp = 0x9000;
    ASSERT_TRUE(m_memory->write_u64(0x9000, 0xDEAD));
    m_cpu->rip = 0x1000;
    EXPECT_EQ(test::execute_like_dispatcher(*m_jit, *compiled, *m_cpu),
              JitExecResult::Continue);
    EXPECT_FALSE(m_cpu->pending_raise.active);
    EXPECT_EQ(m_cpu->rip, 0xDEADu);
    auto header = m_memory->read_u64(kSegment);
    ASSERT_TRUE(header.is_ok());
    EXPECT_EQ(header.value(), (0xf9ull << 48) | (0x147ull << 32) | 0x16b0ull);
}
