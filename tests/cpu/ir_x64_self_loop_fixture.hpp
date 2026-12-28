// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file ir_x64_self_loop_fixture.hpp
/// @brief Loops of one long-mode block, compiled by Tier 1 and compared with
///        the interpreter (test_ir_x64_self_loop.cpp, and with a second thread
///        test_ir_x64_self_loop_threads.cpp).

#pragma once

#if defined(__aarch64__)
#include "core/cpu/interpreter/interpreter.hpp"
#include "ir_x64_memory_fixture.hpp"
#include "ir_tier1_first_compile.hpp"
#include "jit_dispatch_execute.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

namespace vitreo::cpu::jit::test::ir_x64_self_loop {

using namespace vitreo::cpu::jit::test::ir_x64_memory;

using Bytes = std::vector<u8>;

struct Loop {
    const char* what;
    Bytes body;      ///< up to the branch
    u8 cc;           ///< of the branch back to the start
    /// The record of the branch's flags is not written inside the loop.
    bool record_leaves{true};
};

inline Bytes operator+(Bytes a, const Bytes& b) {
    a.insert(a.end(), b.begin(), b.end());
    return a;
}

// R8 walks the data upwards, R9 points at writable data, RCX counts.
inline const Bytes kLoad{0x49, 0x8B, 0x00};               // mov rax, [r8]
inline const Bytes kStore{0x49, 0x89, 0x01};              // mov [r9], rax
inline const Bytes kNext{0x49, 0x83, 0xC0, 0x08};         // add r8, 8
inline const Bytes kNextLea{0x4D, 0x8D, 0x40, 0x08};      // lea r8, [r8+8]
inline const Bytes kUp{0x48, 0x8D, 0x49, 0x01};           // lea rcx, [rcx+1]
inline const Bytes kDown{0x48, 0x8D, 0x49, 0xFF};         // lea rcx, [rcx-1]
inline const Bytes kSub1{0x48, 0x83, 0xE9, 0x01};         // sub rcx, 1
inline const Bytes kCmpRdx{0x48, 0x39, 0xD1};             // cmp rcx, rdx

inline constexpr u8 kJb = 2, kJae = 3, kJne = 5, kJbe = 6, kJns = 9, kJp = 10, kJl = 12;

class IrX64SelfLoop : public ::testing::TestWithParam<bool> {
protected:
    static constexpr usize kDataBytes = 0x90000;
    vitreo::cpu::jit::test::IrTier1FirstCompile m_tier1_first_compile;
    void SetUp() override {
        if (!JitCompiler::ir_enabled_for(true))
            GTEST_SKIP() << "x64 IR explicitly disabled by policy";
        if (GetParam()) {
            constexpr usize reservation = usize{16} << 30;
            ASSERT_TRUE(install_linear_fault_handler());
            ASSERT_TRUE(memory.enable_linear_reservation(reservation));
            ASSERT_TRUE(memory.enable_linear_hardware_protection());
            ASSERT_TRUE(register_linear_reservation(memory.linear_base(), reservation));
        }
        ASSERT_TRUE(memory.map_region(kCode, 0x1000, MemoryProtection::ReadWriteExecute));
        ASSERT_TRUE(memory.map_region(kData, kDataBytes, MemoryProtection::ReadWrite));
        ASSERT_TRUE(memory.map_region(kOut, 0x1000, MemoryProtection::ReadWrite));
        std::vector<u8> data(kDataBytes);
        for (usize i = 0; i < data.size(); ++i) data[i] = static_cast<u8>(i * 37 + (i >> 8));
        ASSERT_TRUE(memory.write_bytes(kData, data.data(), data.size()));
    }
    void TearDown() override {
        jit.reset();
        if (memory.is_linear()) unregister_linear_reservation(memory.linear_base());
    }

    /// `body ; jcc start`, at kCode.
    static Bytes with_branch(const Loop& loop) {
        Bytes bytes = loop.body;
        const int back = -static_cast<int>(bytes.size() + 2);
        EXPECT_GE(back, -128);
        bytes.push_back(static_cast<u8>(0x70 | loop.cc));
        bytes.push_back(static_cast<u8>(back));
        return bytes;
    }

    CompiledBlock* compile(const Bytes& bytes, bool may_refuse = false) {
        EXPECT_TRUE(memory.write_bytes(kCode, bytes.data(), bytes.size()));
        jit = std::make_unique<JitCompiler>(memory);
        BasicBlock block;
        block.start_addr = kCode;
        block.is_64bit = true;
        MemoryByteReader reader(bytes.data(), bytes.size());
        while (reader.remaining()) {
            DecodedInstruction instruction;
            const DecodeError e = decode_instruction(reader, DecodeMode::Mode64, instruction);
            EXPECT_EQ(e, DecodeError::Success);
            if (e != DecodeError::Success) return nullptr;
            block.instructions.push_back(instruction);
        }
        block.byte_length = static_cast<u32>(bytes.size());
        block.instruction_count = static_cast<u32>(block.instructions.size());
        size = bytes.size();
        CompiledBlock* native = jit->compile(block);
        (void)jit->synchronize_arena_generation();
        EXPECT_NE(native, nullptr);
        if (may_refuse && !jit->ir_emit_active()) return nullptr;
        EXPECT_TRUE(jit->ir_emit_active());
        return native;
    }

    /// @p entry_record: the flags arrive as a lazy record, not in RFLAGS.
    static CpuState seed(u64 r8, u64 count, bool entry_record) {
        CpuState s;
        s.init_long_mode();
        s.rip = kCode;
        s.flags.rflags = 0xAD7;
        for (u8 g = 0; g < 16; ++g) s.gpr.set64(g, 0x0101010101010101ull * g + 0x80000000ull);
        s.gpr.rcx = count;
        s.gpr.rdx = 9;
        s.gpr.r8 = r8;
        s.gpr.r9 = kOut;
        s.gpr.rsp = kOut + 0x800;
        for (u8 x = 0; x < 16; ++x) {
            const u64 half[2] = {0x1111111122222222ull * x + 5, 0x3333333344444444ull * x + 9};
            std::memcpy(&s.sse.xmm[x], half, sizeof(half));
        }
        if (entry_record) {
            s.flag_op = CpuState::FlagOp::Sub32;   // 0x80000000 - 1
            s.flag_src = 1;
            s.flag_dst = 0x7FFFFFFFu;   // OF, AF and PF, and no CF: RFLAGS has it
        }
        return s;
    }

    static bool stepped(Interpreter& interpreter) {
        const ExecResult r = interpreter.step();
        return r == ExecResult::Continue || r == ExecResult::Branch;
    }

    [[nodiscard]] bool inside(u64 rip) const { return rip >= kCode && rip < kCode + size; }

    void expect_same(CpuState& state, CpuState& oracle) {
        EXPECT_EQ(state.rip, oracle.rip);
        for (u8 g = 0; g < 16; ++g)
            EXPECT_EQ(state.gpr.get64(g), oracle.gpr.get64(g)) << "GPR " << unsigned(g);
        for (u8 x = 0; x < 16; ++x)
            EXPECT_EQ(std::memcmp(&state.sse.xmm[x], &oracle.sse.xmm[x], 16), 0)
                << "XMM " << unsigned(x);
        std::string raw;
        for (const CpuState* s : {&state, &oracle}) {
            char line[160];
            std::snprintf(line, sizeof line, "%s RIP %llx, record %u src %llx dst %llx, RFLAGS %llx",
                          s == &state ? "native" : " ; interpreter", s->rip, unsigned(s->flag_op),
                          s->flag_src, s->flag_dst, s->flags.rflags);
            raw += line;
        }
        state.materialize_lazy_flags();
        oracle.materialize_lazy_flags();
        EXPECT_EQ(state.flags.rflags & defined_flags, oracle.flags.rflags & defined_flags) << raw;
    }

    /// Run the loop to its end or its exception, on both sides.
    void expect_matches(CompiledBlock& native, const CpuState& start, u64 out_value) {
        CpuState oracle = start, state = start;
        ASSERT_TRUE(memory.write_u64(kOut, out_value).is_ok());
        ASSERT_TRUE(memory.write_u64(kOut + 8, ~out_value).is_ok());
        restore_data();
        bool raised = false;
        {
            oracle.materialize_lazy_flags();   // as every caller of the interpreter does
            Interpreter interpreter(oracle, memory);
            for (u32 i = 0; i < 4000000 && !raised && inside(oracle.rip); ++i)
                raised = !stepped(interpreter);
        }
        ASSERT_TRUE(raised || !inside(oracle.rip)) << "the loop does not end";
        const Bytes walked = data_end();
        restore_data();
        const u64 low = memory.read_u64(kOut).value_or(1), high = memory.read_u64(kOut + 8).value_or(1);
        ASSERT_TRUE(memory.write_u64(kOut, out_value).is_ok());
        ASSERT_TRUE(memory.write_u64(kOut + 8, ~out_value).is_ok());
        entries = 0;
        do {
            ASSERT_LT(++entries, 100u);
            (void)test::execute_like_dispatcher(*jit, native, state);
        } while (!state.pending_raise.active && state.rip == kCode);
        EXPECT_EQ(state.pending_raise.active, raised);
        expect_same(state, oracle);
        EXPECT_EQ(memory.read_u64(kOut).value_or(2), low);
        EXPECT_EQ(memory.read_u64(kOut + 8).value_or(2), high);
        EXPECT_EQ(data_end(), walked) << "the data differs";
    }

    /// The end of the data, for a loop that writes it.
    Bytes data_end() {
        Bytes bytes(random_data != nullptr ? random_data->size() : 0);
        if (!bytes.empty()) {
            EXPECT_TRUE(memory.read_bytes(kData + kDataBytes - bytes.size(), bytes.data(), bytes.size()));
        }
        return bytes;
    }
    void restore_data() {
        if (random_data == nullptr) return;
        EXPECT_TRUE(memory.write_bytes(kData + kDataBytes - random_data->size(), random_data->data(),
                                       random_data->size()));
    }
    const Bytes* random_data{nullptr};

    /// The words from the loop's label to its branch back, if it has them in
    /// this order; empty for a loop made any other way.
    static std::vector<u32> loop_words(const CompiledBlock& native) {
        const auto* w = static_cast<const u32*>(native.code);
        for (usize i = 0; i < native.code_size / sizeof(u32); ++i) {
            const bool cond = (w[i] & 0xFF000010u) == 0x54000000u;
            const bool cbnz = (w[i] & 0xFF00001Fu) == 0x35000000u;
            if (!cond && !cbnz) continue;
            const i32 disp = static_cast<i32>(w[i] << 8) >> 13;
            if (disp < 0 && static_cast<usize>(-disp) <= i) return {w + i + disp, w + i + 1};
        }
        return {};
    }
    /// Stores into CpuState (X19) in @p words: STR/STP W, X or Q, unsigned or
    /// pair offset.
    static usize state_stores(const std::vector<u32>& words) {
        return static_cast<usize>(std::count_if(words.begin(), words.end(), [](u32 w) {
            const bool x19 = ((w >> 5) & 31u) == 19u;
            const u32 single = w & 0xFFC00000u, pair = w & 0xFFC00000u;
            return x19 && (single == 0xB9000000u || single == 0xF9000000u ||
                           single == 0x3D800000u || pair == 0xA9000000u ||
                           pair == 0xAD000000u || pair == 0x29000000u);
        }));
    }

    static constexpr GuestAddr kOut = 0x210010000ull;
    GuestMemory memory;
    std::unique_ptr<JitCompiler> jit;
    usize size{0};
    u32 entries{0};
    u64 defined_flags{~u64{0}};
};

}  // namespace vitreo::cpu::jit::test::ir_x64_self_loop
#endif
