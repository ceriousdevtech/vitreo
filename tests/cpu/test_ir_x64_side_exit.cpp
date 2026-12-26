// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file test_ir_x64_side_exit.cpp
/// @brief Long-mode IR emission: mid-trace conditional exits (Op::CondExit).

// These tests execute emitted ARM64, so Intel hosts must not reference the
// native-only IR backend through this translation unit.
#if defined(__aarch64__)
#include "core/cpu/jit/ir/ir_passes.hpp"
#include "ir_x64_memory_fixture.hpp"

using namespace vitreo;
using namespace vitreo::cpu;
using namespace vitreo::cpu::jit;
using namespace vitreo::cpu::jit::test::ir_x64_memory;

namespace {
// =============================================================================
// Mid-trace conditional exits (Op::CondExit)
// =============================================================================

// A long-mode trace continues past its conditional branches along the
// fall-through, so each Jcc but the last is a side exit. The interpreter steps
// exactly what the native block executes -- up to the first TAKEN branch, or
// through the whole block -- and the two must agree on RIP, every GPR, guest
// memory, and the materialized RFLAGS a successor would see. Operand values
// put every branch on both sides.
class IrEmit64SideExit : public IrEmit64Memory {
protected:
    void expect_trace_matches(const std::vector<u8>& bytes,
                              const std::vector<std::array<u64, 3>>& rcx_rdx_mem) {
        jit = std::make_unique<JitCompiler>(memory);
        auto* native = compile(bytes);
        ASSERT_NE(native, nullptr);
        MemoryByteReader reader(bytes.data(), bytes.size());
        u32 instructions = 0;
        while (reader.remaining()) {
            DecodedInstruction instruction;
            ASSERT_EQ(decode_instruction(reader, DecodeMode::Mode64, instruction),
                      DecodeError::Success);
            ++instructions;
        }
        for (const auto& [rcx, rdx, mem] : rcx_rdx_mem) {
            auto oracle = seed();
            oracle.gpr.rax = 0x1111;
            oracle.gpr.rbx = kData;
            oracle.gpr.rcx = rcx;
            oracle.gpr.rdx = rdx;
            ASSERT_TRUE(memory.write_u64(kData, mem).is_ok());
            auto state = oracle;
            {
                Interpreter interpreter(oracle, memory);
                for (u32 step = 0; step < instructions; ++step) {
                    const ExecResult r = interpreter.step();
                    ASSERT_TRUE(r == ExecResult::Continue || r == ExecResult::Branch);
                    if (r == ExecResult::Branch) break;   // the block exits here
                }
            }
            const auto oracle_memory = memory.read_u64(kData);
            ASSERT_TRUE(memory.write_u64(kData, mem).is_ok());
            ASSERT_EQ(jit->execute(*native, state), JitExecResult::Continue);
            SCOPED_TRACE(testing::Message() << std::hex << "rcx=" << rcx
                                            << " rdx=" << rdx << " mem=" << mem);
            EXPECT_EQ(state.rip, oracle.rip);
            EXPECT_EQ(memory.read_u64(kData).value_or(1), oracle_memory.value_or(2));
            for (u8 index = 0; index < 16; ++index)
                EXPECT_EQ(state.gpr.get64(index), oracle.gpr.get64(index))
                    << "GPR " << unsigned(index);
            state.materialize_lazy_flags();
            oracle.materialize_lazy_flags();
            EXPECT_EQ(state.flags.rflags, oracle.flags.rflags);
        }
    }
    static std::vector<std::array<u64, 3>> cases() {
        std::vector<std::array<u64, 3>> out;
        for (u64 rcx : {0ull, 1ull, 5ull, 0x8000000000000000ull, ~0ull})
            for (u64 rdx : {0ull, 1ull, 5ull, ~0ull})
                for (u64 mem : {0ull, 5ull, 0x7FFFFFFFFFFFFFFFull})
                    out.push_back({rcx, rdx, mem});
        return out;
    }
};

TEST_F(IrEmit64SideExit, CompareExitThenArithmeticAndTerminalBranch) {
    ASSERT_TRUE(memory.map_region(kData, 0x1000, MemoryProtection::ReadWrite));
    // cmp rcx,rdx ; je +0x20 ; add rax,rcx ; cmp rax,rdx ; jb +0x10
    expect_trace_matches({0x48,0x39,0xD1, 0x74,0x20, 0x48,0x01,0xC8,
                          0x48,0x39,0xD0, 0x72,0x10}, cases());
}

TEST_F(IrEmit64SideExit, MemoryAccessesOnBothSidesOfTheExit) {
    ASSERT_TRUE(memory.map_region(kData, 0x1000, MemoryProtection::ReadWrite));
    // mov rax,[rbx] ; cmp rax,rcx ; jb +0x20 ; add rax,rdx ; mov [rbx],rax ;
    // test rax,rax ; jnz +0x10
    expect_trace_matches({0x48,0x8B,0x03, 0x48,0x39,0xC8, 0x72,0x20,
                          0x48,0x01,0xD0, 0x48,0x89,0x03,
                          0x48,0x85,0xC0, 0x75,0x10}, cases());
}

TEST_F(IrEmit64SideExit, ValueReadBeforeTheExitIsUsedAfterIt) {
    ASSERT_TRUE(memory.map_region(kData, 0x1000, MemoryProtection::ReadWrite));
    // mov rax,rcx ; cmp rdx,5 ; je +0x20 ; add rax,rax ; sub rax,rdx ;
    // cmp eax,ecx ; jg +0x10
    expect_trace_matches({0x48,0x89,0xC8, 0x48,0x83,0xFA,0x05, 0x74,0x20,
                          0x48,0x01,0xC0, 0x48,0x29,0xD0,
                          0x39,0xC8, 0x7F,0x10}, cases());
}

TEST_F(IrEmit64SideExit, CarryPreservingIncAfterTheExitAndTwoExits) {
    ASSERT_TRUE(memory.map_region(kData, 0x1000, MemoryProtection::ReadWrite));
    // sub rcx,rdx ; jz +0x30 ; inc rcx ; js +0x20 ; cmp ecx,edx ; ja +0x10
    expect_trace_matches({0x48,0x29,0xD1, 0x74,0x30, 0x48,0xFF,0xC1,
                          0x78,0x20, 0x39,0xD1, 0x77,0x10}, cases());
}

TEST_F(IrEmit64SideExit, ByteCompareExitFromMemory) {
    ASSERT_TRUE(memory.map_region(kData, 0x1000, MemoryProtection::ReadWrite));
    // cmp byte [rbx],5 ; jne +0x20 ; mov eax,[rbx] ; cmp eax,ecx ; jae +0x10
    expect_trace_matches({0x80,0x3B,0x05, 0x75,0x20, 0x8B,0x03,
                          0x39,0xC8, 0x73,0x10}, cases());
}
// A record whose only reader is the exit right after it is published on the
// exit's taken edge, in its cold stub (FlagDef::exit_deferred); the state a
// successor sees there must be the interpreter's, and the fall-through must
// not need the record.
TEST_F(IrEmit64SideExit, ExitDeferredLogicRecordReachesTheTakenEdge) {
    ASSERT_TRUE(memory.map_region(kData, 0x1000, MemoryProtection::ReadWrite));
    // and rdx,0xff ; je +0x20 ; shr ecx,6 ; jnz +0x10
    expect_trace_matches({0x48,0x81,0xE2,0xFF,0x00,0x00,0x00, 0x74,0x20,
                          0xC1,0xE9,0x06, 0x75,0x10}, cases());
}

TEST_F(IrEmit64SideExit, ExitDeferredRecordWithALoadBeforeItsKiller) {
    ASSERT_TRUE(memory.map_region(kData, 0x1000, MemoryProtection::ReadWrite));
    // test rcx,rcx ; je +0x20 ; mov eax,[rbx] ; and edx,eax ; jz +0x10
    expect_trace_matches({0x48,0x85,0xC9, 0x74,0x20, 0x8B,0x03,
                          0x21,0xC2, 0x74,0x10}, cases());
}

TEST_F(IrEmit64SideExit, ExitDeferredRecordNamingAnUnpinnedRegister) {
    ASSERT_TRUE(memory.map_region(kData, 0x1000, MemoryProtection::ReadWrite));
    // mov r9,rcx ; cmp r9,rdx ; jb +0x20 ; add r9,rdx ; mov [rbx],r9 ;
    // test r9,r9 ; jz +0x10
    expect_trace_matches({0x49,0x89,0xC9, 0x49,0x39,0xD1, 0x72,0x20,
                          0x49,0x01,0xD1, 0x4C,0x89,0x0B,
                          0x4D,0x85,0xC9, 0x74,0x10}, cases());
}

TEST_F(IrEmit64SideExit, ExitDeferredByteRecordAndSignedConditions) {
    ASSERT_TRUE(memory.map_region(kData, 0x1000, MemoryProtection::ReadWrite));
    // cmp cl,dl ; je +0x30 ; sub ecx,edx ; jl +0x20 ; add eax,ecx ; js +0x10
    expect_trace_matches({0x38,0xD1, 0x74,0x30, 0x29,0xD1, 0x7C,0x20,
                          0x01,0xC8, 0x78,0x10}, cases());
}

TEST_F(IrEmit64SideExit, ExitDeferredRecordWhoseOperandRegisterIsRewritten) {
    ASSERT_TRUE(memory.map_region(kData, 0x1000, MemoryProtection::ReadWrite));
    // sub rcx,rdx ; jz +0x20 ; mov rdx,rax ; cmp rcx,rdx ; jae +0x10
    // (the record's operands are RCX and RDX; the exit's fall-through
    // rewrites RDX before the killer, the taken edge must not see that)
    expect_trace_matches({0x48,0x29,0xD1, 0x74,0x20, 0x48,0x89,0xC2,
                          0x48,0x39,0xD1, 0x73,0x10}, cases());
}

// Several branches on one compare. Each exit's stub publishes the record, the
// flags stay in host NZCV from one branch to the next, and a constant operand
// takes no register: every pair of conditions, over every kind of record.
TEST_F(IrEmit64SideExit, TwoExitsOnOneDefinitionForEveryPairOfConditions) {
    ASSERT_TRUE(memory.map_region(kData, 0x1000, MemoryProtection::ReadWrite));
    const std::vector<std::vector<u8>> definitions{
        {0x83, 0xF9, 0x05},                          // cmp ecx,5
        {0x48, 0x83, 0xF9, 0xFF},                    // cmp rcx,-1
        {0x81, 0xF9, 0x78, 0x56, 0x34, 0x12},        // cmp ecx,0x12345678
        {0x80, 0xF9, 0x05},                          // cmp cl,5
        {0x66, 0x83, 0xF9, 0x05},                    // cmp cx,5
        {0x39, 0xD1},                                // cmp ecx,edx
        {0x48, 0x83, 0x3B, 0x05},                    // cmp qword [rbx],5
        {0x85, 0xC9},                                // test ecx,ecx
        {0xF6, 0xC1, 0x05},                          // test cl,5
        {0xF7, 0xC1, 0x05, 0x00, 0x00, 0x80},        // test ecx,0x80000005
        {0x83, 0xE9, 0x01},                          // sub ecx,1
        {0x48, 0x83, 0xC1, 0x01},                    // add rcx,1
        {0x83, 0xE1, 0x05},                          // and ecx,5
    };
    for (const auto& definition : definitions) {
        for (u8 first = 0; first < 16; ++first) {
            for (const u8 second : {0x2, 0x4, 0x5, 0x7, 0x8, 0xA, 0xF}) {
                std::vector<u8> code = definition;
                // jcc +0x30 ; jcc +0x20 ; add eax,ecx ; jnz +0x10
                code.insert(code.end(), {static_cast<u8>(0x70 | first), 0x30,
                                         static_cast<u8>(0x70 | second), 0x20,
                                         0x01, 0xC8, 0x75, 0x10});
                SCOPED_TRACE(testing::Message() << "definition " << std::hex
                             << unsigned(definition[0]) << " "
                             << unsigned(definition[1]) << " cc "
                             << unsigned(first) << " " << unsigned(second));
                expect_trace_matches(code, cases());
                if (HasFatalFailure() || HasNonfatalFailure()) return;
            }
        }
    }
}

TEST_F(IrEmit64SideExit, SeveralExitsWithCommitsAndAccessesBetweenThem) {
    ASSERT_TRUE(memory.map_region(kData, 0x1000, MemoryProtection::ReadWrite));
    // cmp ecx,edx ; ja +0x30 ; mov ecx,eax ; je +0x20 ; add eax,ecx ; jnz +0x10
    // (the second exit's record names the ECX that the MOV replaces)
    expect_trace_matches({0x39,0xD1, 0x77,0x30, 0x89,0xC1, 0x74,0x20,
                          0x01,0xC8, 0x75,0x10}, cases());
    // sub rcx,rdx ; jb +0x30 ; mov rdx,rcx ; js +0x20 ; mov [rbx],rdx ;
    // xor eax,eax ; jz +0x10
    expect_trace_matches({0x48,0x29,0xD1, 0x72,0x30, 0x48,0x89,0xCA, 0x78,0x20,
                          0x48,0x89,0x13, 0x31,0xC0, 0x74,0x10}, cases());
    // cmp ecx,5 ; ja +0x30 ; mov eax,[rbx] ; je +0x20 ; add eax,ecx ; jnz +0x10
    expect_trace_matches({0x83,0xF9,0x05, 0x77,0x30, 0x8B,0x03, 0x74,0x20,
                          0x01,0xC8, 0x75,0x10}, cases());
    // cmp ecx,5 ; ja +0x40 ; je +0x30 ; js +0x20 ; inc edx ; jb +0x10
    // (INC keeps the compare's carry)
    expect_trace_matches({0x83,0xF9,0x05, 0x77,0x40, 0x74,0x30, 0x78,0x20,
                          0xFF,0xC2, 0x72,0x10}, cases());
}

TEST_F(IrEmit64SideExit, ExitsBeforeATerminatorThatReadsOrKeepsTheSameFlags) {
    ASSERT_TRUE(memory.map_region(kData, 0x1000, MemoryProtection::ReadWrite));
    // cmp ecx,5 ; ja +0x30 ; je +0x10
    expect_trace_matches({0x83,0xF9,0x05, 0x77,0x30, 0x74,0x10}, cases());
    // test rcx,rcx ; js +0x30 ; jnz +0x10
    expect_trace_matches({0x48,0x85,0xC9, 0x78,0x30, 0x75,0x10}, cases());
    // cmp rcx,rdx ; jl +0x30 ; je +0x20 ; jmp +0x10
    expect_trace_matches({0x48,0x39,0xD1, 0x7C,0x30, 0x74,0x20, 0xEB,0x10}, cases());
}

// `cmp ; ja ; je` is the shape of a switch: the second branch takes the
// compare's own flags, not a copy read back from the record, and the
// fall-through path stores no record at all.
TEST_F(IrEmit64SideExit, SwitchLadderBranchesOnTheFlagsWithoutARecord) {
    if (!ir::pass_enabled(ir::Pass::ExitRecord)) GTEST_SKIP() << "ExitRecord pass off";
    jit = std::make_unique<JitCompiler>(memory);
    // cmp ecx,5 ; ja +0x40 ; je +0x30 ; cmp ecx,2 ; ja +0x20 ; je +0x18 ;
    // add eax,ecx ; jnz +0x10
    auto* native = compile({0x83,0xF9,0x05, 0x77,0x40, 0x74,0x30,
                            0x83,0xF9,0x02, 0x77,0x20, 0x74,0x18,
                            0x01,0xC8, 0x75,0x10});
    ASSERT_NE(native, nullptr);
    const auto* words = static_cast<const u32*>(native->code);
    const usize count = native->code_size / sizeof(u32);
    const u32 record_store = 0xB9000000u | ((flag_word_offset() >> 2) << 10) | (19u << 5);
    const u32 record_load = 0x39400000u | (flag_op_offset() << 10) | (19u << 5);
    usize branches = 0;
    for (usize i = 0; i < count && branches < 4; ++i) {
        EXPECT_NE(words[i] & ~31u, record_store) << "word " << i;
        EXPECT_NE(words[i] & ~31u, record_load) << "word " << i;
        branches += (words[i] & 0xFF000010u) == 0x54000000u;
    }
    EXPECT_EQ(branches, 4u);
}
} // namespace
#endif
