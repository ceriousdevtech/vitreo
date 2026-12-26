// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
//
// Runs x64 test code the way the dispatcher does, in the stencil tier or the
// optimizing tier, on a linear reservation with hardware protection. Shared by
// test_jit_stack_window.cpp and test_jit_field_access.cpp.

#pragma once

#include "jit_linear_fixture.hpp"

#include "core/cpu/seh/seh32.hpp"
#include "ir_tier1_first_compile.hpp"

#include <string>
#include <sstream>
#include <iomanip>
#include <map>
#include <optional>

namespace vitreo::cpu::jit::test {

using Bytes = std::vector<u8>;

enum class Tier { Stencil, Ir };
inline constexpr Tier kTiers[] = {Tier::Stencil, Tier::Ir};
inline const char* name_of(Tier t) { return t == Tier::Ir ? "ir" : "stencil"; }

class JitTierRunTest : public JitLinear64Test {
protected:
    // 128 KiB of stack, then a second stack for a nested chain.
    static constexpr GuestAddr kStack = kData64 + 0x100000;
    static constexpr usize kStackSize = 0x20000;
    static constexpr GuestAddr kRsp = kStack + 0x10000;
    static constexpr GuestAddr kOther = kData64 + 0x200000;

    void SetUp() override {
        JitLinear64Test::SetUp();
        ASSERT_TRUE(m_memory->map_region(kStack, kStackSize, MemoryProtection::ReadWrite));
        ASSERT_TRUE(m_memory->map_region(kOther, kStackSize, MemoryProtection::ReadWrite));
    }

    /// Called on every block run() compiles or takes from its map.
    virtual void inspect(const CompiledBlock&) {}

    void use_tier(Tier tier) {
        m_blocks.clear();
        m_declined = 0;
        m_tier1.reset();
        m_tier0.reset();
        if (tier == Tier::Ir) m_tier1.emplace();
        else m_tier0.emplace();
        m_jit = std::make_unique<JitCompiler>(*m_memory);
        m_cache = std::make_unique<BlockCache>();
        m_jit->set_block_cache(m_cache.get());
    }

    static bool ends_block(const DecodedInstruction& i) {
        switch (i.opcode) {
        case Opcode::CALL_REL32: case Opcode::CALL_RM64: case Opcode::RET_NEAR:
        case Opcode::RET_NEAR_IMM16: case Opcode::JMP_REL8: case Opcode::JMP_REL32:
            return true;
        default:
            return jcc_condition_code(i.opcode) != 0xFF;
        }
    }

    BasicBlock decode_at(const Bytes& code, GuestAddr base, GuestAddr at) {
        BasicBlock b;
        b.start_addr = at;
        b.is_64bit = true;
        const usize skip = static_cast<usize>(at - base);
        MemoryByteReader r(code.data() + skip, code.size() - skip);
        while (r.remaining() > 0) {
            DecodedInstruction i;
            if (decode_instruction(r, DecodeMode::Mode64, i) != DecodeError::Success) {
                ADD_FAILURE() << "test bytes do not decode at +" << skip + r.position();
                break;
            }
            b.instructions.push_back(i);
            // A trace runs on past a branch that skips forward (block_decoder.cpp).
            const bool skip = m_traces && jcc_condition_code(i.opcode) != 0xFF &&
                              i.operands[0].imm > 0;
            if (!skip && ends_block(i)) break;
        }
        b.byte_length = static_cast<u32>(r.position());
        b.instruction_count = static_cast<u32>(b.instructions.size());
        return b;
    }

    CompiledBlock* block_at(const Bytes& code, GuestAddr at, GuestAddr base = kCode64) {
        auto& slot = m_blocks[at];
        if (slot == nullptr) slot = m_jit->compile(decode_at(code, base, at));
        EXPECT_NE(slot, nullptr);
        if (slot != nullptr) inspect(*slot);
        return slot;
    }

    void place(const Bytes& code, GuestAddr at = kCode64) {
        ASSERT_TRUE(m_memory->write_bytes(at, code.data(), code.size()));
        m_blocks.clear();
    }

    /// Run @p code from cpu.rip to its end or to a raise, as the dispatcher
    /// does: a block that declines its entry gives its first instruction to
    /// the interpreter.
    void run(const Bytes& code, CpuState& cpu, u32 budget = 100000) {
        const GuestAddr end = kCode64 + code.size();
        for (; cpu.rip != end && !cpu.pending_raise.active; --budget) {
            if (budget == 0) {
                ADD_FAILURE() << "never reached the end";
                return;
            }
            CompiledBlock* const cb = block_at(code, cpu.rip);
            if (cb == nullptr) return;
            const GuestAddr from = cpu.rip;
            const JitExecResult r = execute_like_dispatcher(*m_jit, *cb, cpu);
            if (r == JitExecResult::Unsupported) {
                ++m_declined;
                // The run loops do this before they interpret anything: the
                // interpreter's shifts write RFLAGS under a pending record.
                cpu.materialize_lazy_flags();
                Interpreter one(cpu, *m_memory);
                if (one.step() == ExecResult::Exception) {
                    const auto& fault = one.context();
                    cpu.pending_raise.active = true;
                    cpu.pending_raise.code = cpu_exception_to_status(fault.exception);
                    cpu.pending_raise.num_args = 2;
                    cpu.pending_raise.args[0] = fault.exception_error;
                    cpu.pending_raise.args[1] = fault.exception_addr;
                }
            } else if (cpu.rip > from && cpu.rip < from + cb->guest_size) {
                ++m_left_inside;
            }
        }
    }

    CpuState seeded(GuestAddr rsp = kRsp) {
        CpuState cpu = cpu64(kData64 + 0x800);
        cpu.gpr.rsp = rsp;
        cpu.gpr.rbp = rsp + 0x80;
        cpu.gpr.rax = 0x1122334455667788ull;
        cpu.gpr.rcx = 0x0102030405060703ull;
        cpu.gpr.rdx = 0xFFEEDDCCBBAA9988ull;
        for (u8 r = 8; r < 16; ++r) cpu.gpr.set64(r, 0x1000100010001ull * r);
        for (u8 x = 0; x < 16; ++x) {
            cpu.sse.xmm[x].u64_[0] = 0x3F8000003F000000ull + (u64{x} << 20);
            cpu.sse.xmm[x].u64_[1] = 0x4080000040400000ull + (u64{x} << 16);
        }
        cpu.jit_iters = 0xFFFFFFFFu;
        return cpu;
    }

    void expect_raise(const CpuState& cpu, bool write, u64 address, u64 rip) {
        ASSERT_TRUE(cpu.pending_raise.active);
        EXPECT_EQ(cpu.pending_raise.code, 0xC0000005u);
        ASSERT_EQ(cpu.pending_raise.num_args, 2u);
        EXPECT_EQ(cpu.pending_raise.args[0], write ? 1u : 0u);
        EXPECT_EQ(cpu.pending_raise.args[1], address) << std::hex << address;
        EXPECT_EQ(cpu.rip, rip) << std::hex << cpu.rip;
    }

    /// The words, for a failure's message (feed them to an assembler).
    static std::string listing(const std::vector<u32>& words) {
        std::ostringstream out;
        for (const u32 w : words) out << "\n.inst 0x" << std::hex << std::setw(8) << std::setfill('0') << w;
        return out.str();
    }
    static std::vector<u32> hot_words(const CompiledBlock& cb) {
        const auto* w = static_cast<const u32*>(cb.code);
        return {w, w + cb.code_size / sizeof(u32)};
    }
    static usize page_checks(const std::vector<u32>& words) {
        return static_cast<usize>(std::count_if(words.begin(), words.end(), [](u32 w) {
            return (w & 0xFFE0FFE0u) == (arm64::ldrb_reg(0, REG_LINEAR64_CHECK_MAP, 0) & 0xFFE0FFE0u);
        }));
    }
    /// The access at @p i follows a branch on its own check bytes in X8
    /// (jit_memory_emit_field.cpp).
    static bool is_field_access(const std::vector<u32>& words, usize i) {
        const u32 w = words[i];
        if ((w & 0x3F200C00u) != 0x19000000u || ((w >> 5) & 31u) != 17u) return false;
        if (i < 3) return false;
        const u32 before = words[i - 1];
        if ((before & 0xFF00001Fu) != 0xB5000008u && (before & 0xFFF8001Fu) != 0x37180008u) return false;
        const usize back = words[i - 2] == arm64::and_w_imm(8, 8, 0x08080808u) ? 3 : 2;
        const u32 head = words[i - back];
        // The fault handler replaces the head with a branch to the same place.
        const bool cbnz = (before >> 24) == 0xB5u;
        const i32 to = cbnz ? static_cast<i32>(before << 8) >> 13 : static_cast<i32>(before << 13) >> 18;
        return head == arm64::ldrh_reg(8, REG_LINEAR64_CHECK_MAP, 3) ||
               head == arm64::ldrb_reg(8, REG_LINEAR64_CHECK_MAP, 3) ||
               head == arm64::b_imm((to + static_cast<i32>(back) - 1) * 4);
    }
    static usize field_accesses(const std::vector<u32>& words) {
        usize n = 0;
        for (usize i = 0; i < words.size(); ++i) n += is_field_access(words, i) ? 1 : 0;
        return n;
    }
    static void interpret_to(Interpreter& interp, const CpuState& cpu, GuestAddr end) {
        while (cpu.rip != end) {
            const ExecResult r = interp.step();
            ASSERT_TRUE(r == ExecResult::Continue || r == ExecResult::Branch);
        }
    }

    std::map<GuestAddr, CompiledBlock*> m_blocks;
    bool m_traces = false;
    u64 m_declined = 0;
    u64 m_left_inside = 0;
    std::optional<IrTier1FirstCompile> m_tier1;
    std::optional<IrTier0FirstCompile> m_tier0;
};

}  // namespace vitreo::cpu::jit::test
