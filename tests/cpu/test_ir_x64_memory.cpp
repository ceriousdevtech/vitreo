// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file test_ir_x64_memory.cpp
/// @brief Long-mode IR emission: 64-bit loads, stores, faults and live snapshots.

// These tests execute emitted ARM64, so Intel hosts must not reference the
// native-only IR backend through this translation unit.
#if defined(__aarch64__)
#include "ir_x64_memory_fixture.hpp"

using namespace vitreo;
using namespace vitreo::cpu;
using namespace vitreo::cpu::jit;
using namespace vitreo::cpu::jit::test::ir_x64_memory;

namespace {
TEST_F(IrEmit64Memory, RipRelativeLoadsAndStoresKeepHighAddress) {
    constexpr GuestAddr data = kCode + 0x2000;
    ASSERT_TRUE(memory.map_region(data, 0x1000, MemoryProtection::ReadWrite));
    constexpr u64 value = 0xFEDCBA9876543210ull;
    for (bool wide : {false, true}) {
        ASSERT_TRUE(memory.write_u64(data, value));
        ASSERT_TRUE(memory.write_u64(data + 8, 0));
        std::vector<u8> bytes;
        if (wide) bytes.push_back(0x48);
        bytes.insert(bytes.end(), {0x8B, 0x05}); // mov eax/rax,[rip+disp32]
        append_disp32(bytes, static_cast<i64>(data - (kCode + bytes.size() + 4)));
        if (wide) bytes.push_back(0x48);
        bytes.insert(bytes.end(), {0x89, 0x05}); // mov [rip+disp32],eax/rax
        append_disp32(bytes, static_cast<i64>(data + 8 - (kCode + bytes.size() + 4)));
        auto* native = compile(bytes);
        ASSERT_NE(native, nullptr);
        auto state = seed();
        ASSERT_EQ(jit->execute(*native, state), JitExecResult::Continue);
        ASSERT_FALSE(state.pending_raise.active);
        const u64 expected = wide ? value : static_cast<u32>(value);
        EXPECT_EQ(state.gpr.rax, expected);
        EXPECT_EQ(memory.read_u64(data + 8).value_or(0), expected);
        state.materialize_lazy_flags();
        EXPECT_EQ(state.flags.rflags, 0xAD7u);
        EXPECT_EQ(state.rip, kCode + bytes.size());
    }
}

TEST_F(IrEmit64Memory, MemoryImmediate64SignExtendsEncoded32Bits) {
    ASSERT_TRUE(memory.map_region(kData, 0x1000, MemoryProtection::ReadWrite));
    for (u32 immediate : {0xFFFFFFFFu, 0x80000000u, 0x7FFFFFFFu}) {
        // REX.W C7 /0: mov qword [r8+8],sign_extended_imm32.
        std::vector<u8> bytes{0x49, 0xC7, 0x40, 0x08};
        append_disp32(bytes, immediate);
        auto* native = compile(bytes);
        ASSERT_NE(native, nullptr);
        auto state = seed();
        state.gpr.r8 = kData;
        ASSERT_EQ(jit->execute(*native, state), JitExecResult::Continue);
        ASSERT_FALSE(state.pending_raise.active);
        const u64 expected = static_cast<u64>(static_cast<i64>(static_cast<i32>(immediate)));
        EXPECT_EQ(memory.read_u64(kData + 8).value_or(0), expected);
        EXPECT_EQ(state.gpr.rax, 0xFEDCBA9876543210ull);
        state.materialize_lazy_flags();
        EXPECT_EQ(state.flags.rflags, 0xAD7u);
    }
}

TEST_F(IrEmit64Memory, LoadAndStoreAcrossSeparateMappedRegions) {
    for (GuestAddr page : {kData, kData + 0x1000, kData + 0x4000, kData + 0x5000})
        ASSERT_TRUE(memory.map_region(page, 0x1000, MemoryProtection::ReadWrite));
    constexpr u64 value = 0x87654321FEDCBA98ull;
    for (bool wide : {false, true}) {
        const usize width = wide ? 8 : 4;
        const GuestAddr source = kData + 0x1000 - width / 2;
        const GuestAddr destination = kData + 0x5000 - width / 2;
        std::array<u8, 8> input{}, zero{};
        for (usize i = 0; i < width; ++i) input[i] = static_cast<u8>(value >> (i * 8));
        ASSERT_TRUE(memory.write_bytes(source, input.data(), width));
        ASSERT_TRUE(memory.write_bytes(destination, zero.data(), width));
        const u8 rex = wide ? 0x49 : 0x41;
        auto* native = compile({rex, 0x8B, 0x00, rex, 0x89, 0x01});
        ASSERT_NE(native, nullptr);
        auto state = seed();
        state.gpr.r8 = source;
        state.gpr.r9 = destination;
        ASSERT_EQ(jit->execute(*native, state), JitExecResult::Continue);
        ASSERT_FALSE(state.pending_raise.active);
        EXPECT_EQ(state.gpr.rax, wide ? value : static_cast<u32>(value));
        std::array<u8, 8> output{};
        ASSERT_TRUE(memory.read_bytes(destination, output.data(), width));
        EXPECT_EQ(output, input);
        state.materialize_lazy_flags();
        EXPECT_EQ(state.flags.rflags, 0xAD7u);
    }
}

TEST_F(IrEmit64Memory, NativeStoreInvalidatesExecutableTarget) {
    ASSERT_TRUE(memory.map_region(kData, 0x4000,
                                  MemoryProtection::ReadWriteExecute));
    const std::array<u8, 5> target_bytes{0xB8, 0x79, 0x35, 0x01, 0};
    ASSERT_TRUE(memory.write_bytes(kData, target_bytes.data(), target_bytes.size()));
    cache = std::make_unique<BlockCache>(4);
    jit->set_block_cache(cache.get());
    BasicBlock target;
    target.start_addr = kData;
    target.byte_length = static_cast<u32>(target_bytes.size());
    target.is_64bit = true;
    MemoryByteReader reader(target_bytes.data(), target_bytes.size());
    DecodedInstruction instruction;
    ASSERT_EQ(decode_instruction(reader, DecodeMode::Mode64, instruction),
              DecodeError::Success);
    target.instructions.push_back(instruction);
    target.instruction_count = 1;
    cache->insert(std::move(target));
    auto* native = compile({0x49, 0x89, 0x00}); // mov [r8],rax
    ASSERT_NE(native, nullptr);
    auto state = seed();
    state.gpr.r8 = kData;
    ASSERT_EQ(jit->execute(*native, state), JitExecResult::Continue);
    ASSERT_FALSE(state.pending_raise.active);
    EXPECT_EQ(memory.read_u64(kData).value_or(0), state.gpr.rax);
    EXPECT_EQ(cache->lookup(kData), nullptr)
        << "executable guest stores must invalidate cached decoded instructions";
}

TEST_F(IrEmit64Memory, UnmappedHighAddressPreservesFaultState) {
    // CMP is a real preceding flag producer; the load must not expose flags
    // from region bounds checks or commit its destination before the fault.
    const std::vector<u8> bytes{0x48, 0x39, 0xD1, 0x49, 0x8B, 0x00};
    auto* native = compile(bytes);
    ASSERT_NE(native, nullptr);
    auto state = seed();
    state.gpr.rcx = 0x8000000000000000ull;
    state.gpr.rdx = 1;
    state.gpr.r8 = kData + 0x8000; // wholly unmapped, including host page
    CpuState oracle = state;
    Interpreter interpreter(oracle, memory);
    ASSERT_EQ(interpreter.step(), ExecResult::Continue);
    oracle.materialize_lazy_flags();
    (void)jit->execute(*native, state);
    ASSERT_TRUE(state.pending_raise.active);
    EXPECT_EQ(state.pending_raise.code, 0xC0000005u);
    ASSERT_GE(state.pending_raise.num_args, 2u);
    EXPECT_EQ(state.pending_raise.args[0], 0u);
    EXPECT_EQ(state.pending_raise.args[1], kData + 0x8000);
    EXPECT_EQ(state.rip, kCode + 3);
    EXPECT_EQ(state.gpr.rax, 0xFEDCBA9876543210ull);
    state.materialize_lazy_flags();
    EXPECT_EQ(state.flags.rflags, oracle.flags.rflags);
}

TEST_F(IrEmit64Memory, LiveScalarSnapshotsSurviveMemoryHelper) {
    ASSERT_TRUE(memory.map_region(kData, 0x1000, MemoryProtection::ReadWrite));
    ASSERT_TRUE(memory.write_u64(kData, 0x8765432112345678ull));
    // Three commoned constants plus intermediate results exceed X0-X2. The
    // load's cold helper must not corrupt the constants reused afterward.
    const std::vector<u8> bytes{
        0x48,0x83,0xC0,1, 0x48,0x83,0xC3,2, 0x48,0x83,0xC2,3,
        0x4D,0x8B,0x08,
        0x48,0x83,0xC0,1, 0x48,0x83,0xC3,2, 0x48,0x83,0xC2,3};
    auto* native = compile(bytes);
    ASSERT_NE(native, nullptr);
    for (u64 value : {0ull, 0x7FFFFFFFFFFFFFFFull, 0xFFFFFFFFFFFFFFFFull}) {
        auto state = seed();
        state.gpr.rax = value;
        state.gpr.rbx = ~value;
        state.gpr.rdx = value ^ 0x8000000000000000ull;
        state.gpr.r8 = kData;
        auto oracle = state;
        Interpreter interpreter(oracle, memory);
        for (unsigned i = 0; i < 7; ++i)
            ASSERT_EQ(interpreter.step(), ExecResult::Continue);
        ASSERT_EQ(jit->execute(*native, state), JitExecResult::Continue);
        ASSERT_FALSE(state.pending_raise.active);
        for (u8 reg = 0; reg < 16; ++reg)
            EXPECT_EQ(state.gpr.get64(reg), oracle.gpr.get64(reg)) << unsigned(reg);
        state.materialize_lazy_flags();
        oracle.materialize_lazy_flags();
        EXPECT_EQ(state.flags.rflags, oracle.flags.rflags);
        EXPECT_EQ(state.rip, oracle.rip);
    }
}

TEST_F(IrEmit64Memory, FaultWithLiveSnapshotsExposesOnlyCommittedGuestState) {
    for (bool store : {false, true}) {
        const std::vector<u8> bytes{
            0x48,0x83,0xC0,1, 0x48,0x83,0xC3,2, 0x48,0x83,0xC2,3,
            0x4D,static_cast<u8>(store ? 0x89 : 0x8B),0x08,
            0x48,0x83,0xC0,1, 0x48,0x83,0xC3,2, 0x48,0x83,0xC2,3};
        auto* native = compile(bytes);
        ASSERT_NE(native, nullptr);
            auto state = seed();
        state.gpr.r8 = kData + 0x8000;
        state.gpr.r9 = 0xABCD0123456789EFull;
        state.gpr.rbx = 0xFFFFFFFFFFFFFFFFull;
        state.gpr.rdx = 0x7FFFFFFFFFFFFFFFull;
        auto oracle = state;
        Interpreter interpreter(oracle, memory);
        for (unsigned i = 0; i < 3; ++i)
            ASSERT_EQ(interpreter.step(), ExecResult::Continue);
        (void)jit->execute(*native, state);
        ASSERT_TRUE(state.pending_raise.active);
        EXPECT_EQ(state.pending_raise.code, 0xC0000005u);
        ASSERT_GE(state.pending_raise.num_args, 2u);
        EXPECT_EQ(state.pending_raise.args[0], store ? 1u : 0u);
        EXPECT_EQ(state.pending_raise.args[1], kData + 0x8000);
        EXPECT_EQ(state.rip, oracle.rip);
        for (u8 reg = 0; reg < 16; ++reg)
            EXPECT_EQ(state.gpr.get64(reg), oracle.gpr.get64(reg)) << unsigned(reg);
        state.materialize_lazy_flags();
        oracle.materialize_lazy_flags();
        EXPECT_EQ(state.flags.rflags, oracle.flags.rflags);
    }
}

TEST_F(IrEmit64Memory, ReadOnlyStoreWithLiveSnapshotsDoesNotCommitFollowingWork) {
    ASSERT_TRUE(memory.map_region(kData, 0x1000, MemoryProtection::Read));
    const std::vector<u8> bytes{
        0x48,0x83,0xC0,1, 0x48,0x83,0xC3,2, 0x48,0x83,0xC2,3,
        0x4D,0x89,0x08,
        0x48,0x83,0xC0,1, 0x48,0x83,0xC3,2, 0x48,0x83,0xC2,3};
    auto* native = compile(bytes);
    ASSERT_NE(native, nullptr);
    auto state = seed();
    state.gpr.r8 = kData;
    state.gpr.r9 = 0x123456789ABCDEF0ull;
    auto oracle = state;
    Interpreter interpreter(oracle, memory);
    for (unsigned i = 0; i < 3; ++i)
        ASSERT_EQ(interpreter.step(), ExecResult::Continue);
    (void)jit->execute(*native, state);
    ASSERT_TRUE(state.pending_raise.active);
    EXPECT_EQ(state.pending_raise.code, 0xC0000005u);
    EXPECT_EQ(state.rip, oracle.rip);
    EXPECT_EQ(memory.read_u64(kData).value_or(~u64{0}), 0u);
    for (u8 reg = 0; reg < 16; ++reg)
        EXPECT_EQ(state.gpr.get64(reg), oracle.gpr.get64(reg)) << unsigned(reg);
    state.materialize_lazy_flags();
    oracle.materialize_lazy_flags();
    EXPECT_EQ(state.flags.rflags, oracle.flags.rflags);
}

TEST_F(IrEmit64Memory, NestedNativeExecutionDuringStorePreservesOuterSnapshots) {
    ASSERT_TRUE(memory.map_region(kData, 0x1000, MemoryProtection::ReadWriteExecute));
    cache = std::make_unique<BlockCache>();
    jit->set_block_cache(cache.get());

    GuestMemory nested_memory;
    ASSERT_TRUE(nested_memory.map_region(kCode, 0x1000, MemoryProtection::ReadWrite));
    const std::vector<u8> nested_bytes{
        0x48,0x83,0xC0,7, 0x48,0x83,0xC3,8, 0x48,0x83,0xC2,9,
        0x48,0x83,0xC0,7, 0x48,0x83,0xC3,8, 0x48,0x83,0xC2,9};
    ASSERT_TRUE(nested_memory.write_bytes(kCode, nested_bytes.data(), nested_bytes.size()));
    JitCompiler nested_jit(nested_memory);
    BasicBlock nested_block;
    nested_block.start_addr = kCode;
    nested_block.is_64bit = true;
    nested_block.byte_length = static_cast<u32>(nested_bytes.size());
    MemoryByteReader reader(nested_bytes.data(), nested_bytes.size());
    while (reader.remaining()) {
        DecodedInstruction instruction;
        ASSERT_EQ(decode_instruction(reader, DecodeMode::Mode64, instruction), DecodeError::Success);
        nested_block.instructions.push_back(instruction);
    }
    nested_block.instruction_count = static_cast<u32>(nested_block.instructions.size());
    auto* nested_native = nested_jit.compile(nested_block);
    ASSERT_NE(nested_native, nullptr);
    ASSERT_TRUE(nested_jit.ir_emit_active());

    const std::vector<u8> bytes{
        0x48,0x83,0xC0,1, 0x48,0x83,0xC3,2, 0x48,0x83,0xC2,3,
        0x4D,0x89,0x08,
        0x48,0x83,0xC0,1, 0x48,0x83,0xC3,2, 0x48,0x83,0xC2,3};
    auto* native = compile(bytes);
    ASSERT_NE(native, nullptr);
    auto state = seed();
    state.gpr.r8 = kData;
    state.gpr.r9 = 0x123456789ABCDEF0ull;
    auto oracle = state;
    Interpreter interpreter(oracle, memory);
    for (unsigned i = 0; i < 7; ++i)
        ASSERT_EQ(interpreter.step(), ExecResult::Continue);
    // The oracle already stored R9 there, and a store of the bytes already in
    // memory changes no translation and notifies nothing: give the JIT's
    // store new bytes to write.
    ASSERT_TRUE(memory.write_u64(kData, 0).is_ok());
    // The store helper only notifies writes that overlap a cached translation,
    // so the destination page must hold a block. Register it *after* the
    // interpreter oracle: that run stores to the same page and the compiler's
    // own observer would invalidate the entry, leaving the page code-free.
    BasicBlock watched;
    watched.start_addr = kData;
    watched.byte_length = 8;
    watched.is_64bit = true;
    cache->insert(std::move(watched));
    ASSERT_TRUE(memory.jit_code_pages_overlap(kData, sizeof(u64)));
    unsigned entries = 0;
    memory.set_thread_executable_write_observer([&](GuestAddr address, usize, u64) {
        if (address != kData) return false;
        ++entries;
        auto nested = seed();
        EXPECT_EQ(nested_jit.execute(*nested_native, nested), JitExecResult::Continue);
        EXPECT_EQ(nested.gpr.rax, 0xFEDCBA9876543210ull + 14);
        EXPECT_EQ(nested.gpr.rbx, 16u);
        EXPECT_EQ(nested.gpr.rdx, 18u);
        return false;
    });
    const auto result = jit->execute(*native, state);
    memory.clear_thread_executable_write_observer();
    ASSERT_EQ(result, JitExecResult::Continue);
    ASSERT_EQ(entries, 1u) << "must re-enter native execution from a guest store helper";
    ASSERT_FALSE(state.pending_raise.active);
    for (u8 reg = 0; reg < 16; ++reg)
        EXPECT_EQ(state.gpr.get64(reg), oracle.gpr.get64(reg)) << unsigned(reg);
    state.materialize_lazy_flags();
    oracle.materialize_lazy_flags();
    EXPECT_EQ(state.flags.rflags, oracle.flags.rflags);
}

// An MRU (key, pointer) cache hit at index ECX that swaps the entry one step
// towards the front, then loads through the hit pointer. The sequence mixes
// SIB forms over R8/R10/R14 with disp32 and REX.R/X/B. A lowering that
// mis-addresses one of them stores a KEY into a POINTER slot, and the final
// load then faults far from the cause. Expected state comes from the
// interpreter.
TEST_F(IrEmit64Memory, MruCacheSwapWithHighRegisterSibFormsMatchesInterpreter) {
    const std::vector<u8> bytes{
        0x4c, 0x89, 0x74, 0x24, 0x60,                    // mov [rsp+0x60],r14
        0x44, 0x8b, 0xf1,                                // mov r14d,ecx
        0x4d, 0x03, 0xf6,                                // add r14,r14
        0x8b, 0xf1,                                      // mov esi,ecx
        0x4b, 0x8b, 0xbc, 0xf2, 0x08, 0x01, 0x00, 0x00,  // mov rdi,[r10+r14*8+0x108]
        0x85, 0xc9,                                      // test ecx,ecx
        0x8d, 0x41, 0xff,                                // lea eax,[rcx-1]
        0x4c, 0x8d, 0x40, 0x10,                          // lea r8,[rax+0x10]
        0x8b, 0xd0,                                      // mov edx,eax
        0x4d, 0x03, 0xc0,                                // add r8,r8
        0x48, 0x8d, 0x4e, 0x10,                          // lea rcx,[rsi+0x10]
        0x48, 0x03, 0xc9,                                // add rcx,rcx
        0x48, 0x03, 0xd2,                                // add rdx,rdx
        0x4b, 0x8b, 0x04, 0xc2,                          // mov rax,[r10+r8*8]
        0x49, 0x89, 0x04, 0xca,                          // mov [r10+rcx*8],rax
        0x49, 0x8b, 0x84, 0xd2, 0x08, 0x01, 0x00, 0x00,  // mov rax,[r10+rdx*8+0x108]
        0x4b, 0x89, 0x84, 0xf2, 0x08, 0x01, 0x00, 0x00,  // mov [r10+r14*8+0x108],rax
        0x48, 0x8b, 0x03,                                // mov rax,[rbx]
        0x4b, 0x89, 0x04, 0xc2,                          // mov [r10+r8*8],rax
        0x48, 0x8b, 0x43, 0x08,                          // mov rax,[rbx+8]
        0x49, 0x89, 0x84, 0xd2, 0x08, 0x01, 0x00, 0x00,  // mov [r10+rdx*8+0x108],rax
        0x4c, 0x8b, 0x74, 0x24, 0x60,                    // mov r14,[rsp+0x60]
        0x49, 0xc1, 0xe9, 0x0c,                          // shr r9,12
        0x41, 0x81, 0xe1, 0xff, 0xff, 0x03, 0x00,        // and r9d,0x3ffff
        0x48, 0x89, 0x7b, 0x08,                          // mov [rbx+8],rdi
        0x4a, 0x8d, 0x04, 0xcf,                          // lea rax,[rdi+r9*8]
        0x4c, 0x89, 0x1b,                                // mov [rbx],r11
        0x48, 0x8b, 0x08,                                // mov rcx,[rax]
    };
    constexpr unsigned kInstructions = 28;
    constexpr GuestAddr table = kData;            // R10
    constexpr GuestAddr front = table + 0x100;    // RBX: entry 0
    constexpr GuestAddr leaves = kData + 0x1000;  // the pointers' targets
    ASSERT_TRUE(memory.map_region(kData, 0x4000, MemoryProtection::ReadWrite));
    ASSERT_TRUE(memory.map_region(kStack, 0x1000, MemoryProtection::ReadWrite));

    const auto run = [&](CompiledBlock* native, const char* tier) {
        ASSERT_NE(native, nullptr) << tier;
        for (u32 hit = 1; hit < 8; ++hit) {
            for (const u64 noise : {0ull, 0x0F0F0F0F0F0F0F0Full, 0xFFFFFFFFFFFFFFFFull}) {
                SCOPED_TRACE(testing::Message() << tier << " hit=" << hit
                                                << " noise=" << std::hex << noise);
                for (u32 i = 0; i < 8; ++i) {
                    // A 1 GiB-aligned key with high bits set, as the guest's are.
                    ASSERT_TRUE(memory.write_u64(front + 16 * i,
                                                 0xFFFF000300000000ull + (u64{i} << 30)));
                    ASSERT_TRUE(memory.write_u64(front + 16 * i + 8, leaves + 0x200 * i));
                    for (u32 slot = 0; slot < 8; ++slot)
                        ASSERT_TRUE(memory.write_u64(leaves + 0x200 * i + 8 * slot,
                                                     0xA000 + 0x10 * i + slot));
                }
                CpuState oracle = seed();
                for (u8 reg = 0; reg < 16; ++reg)
                    oracle.gpr.set64(reg, noise ^ (0x1111111111111111ull * reg));
                oracle.gpr.rcx = hit;                    // ECX: the hit index
                oracle.gpr.r10 = table;
                oracle.gpr.rbx = front;
                oracle.gpr.rsp = kStack + 0x400;
                oracle.gpr.r11 = 0xFFFF000300000000ull + (u64{hit} << 30);
                oracle.gpr.r9 = (u64{5} << 12) | 0x123;  // leaf slot 5
                CpuState state = oracle;
                std::array<u8, 0x200> table_before{};
                ASSERT_TRUE(memory.read_bytes(front, table_before.data(), table_before.size()));
                {
                    Interpreter interpreter(oracle, memory);
                    for (unsigned step = 0; step < kInstructions; ++step)
                        ASSERT_EQ(interpreter.step(), ExecResult::Continue) << step;
                }
                std::array<u8, 0x200> table_oracle{};
                ASSERT_TRUE(memory.read_bytes(front, table_oracle.data(), table_oracle.size()));
                ASSERT_TRUE(memory.write_bytes(front, table_before.data(), table_before.size()));
                ASSERT_EQ(jit->execute(*native, state), JitExecResult::Continue);
                ASSERT_FALSE(state.pending_raise.active);
                std::array<u8, 0x200> table_jit{};
                ASSERT_TRUE(memory.read_bytes(front, table_jit.data(), table_jit.size()));
                for (usize q = 0; q < table_jit.size(); q += 8) {
                    u64 a = 0, b = 0;
                    std::memcpy(&a, table_jit.data() + q, 8);
                    std::memcpy(&b, table_oracle.data() + q, 8);
                    EXPECT_EQ(a, b) << "cache word +0x" << std::hex << q;
                }
                for (u8 reg = 0; reg < 16; ++reg)
                    EXPECT_EQ(state.gpr.get64(reg), oracle.gpr.get64(reg))
                        << "GPR " << unsigned(reg);
            }
        }
    };

    run(compile(bytes), "ir");

    // Tier 0: the stencil backend, compiled the way a first execution is.
    JitCompiler::set_ir_tier_threshold_for_test(-1);
    jit = std::make_unique<JitCompiler>(memory);
    BasicBlock block;
    block.start_addr = kCode;
    block.is_64bit = true;
    MemoryByteReader reader(bytes.data(), bytes.size());
    while (reader.remaining()) {
        DecodedInstruction instruction;
        ASSERT_EQ(decode_instruction(reader, DecodeMode::Mode64, instruction),
                  DecodeError::Success);
        block.instructions.push_back(instruction);
    }
    block.byte_length = static_cast<u32>(bytes.size());
    block.instruction_count = static_cast<u32>(block.instructions.size());
    ASSERT_EQ(block.instruction_count, kInstructions);
    run(jit->compile(block), "stencil");
    JitCompiler::set_ir_tier_threshold_for_test(0);
}
} // namespace
#endif
