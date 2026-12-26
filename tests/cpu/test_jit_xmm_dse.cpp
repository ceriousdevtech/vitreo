// SPDX-License-Identifier: LGPL-2.1-only
//
// VITREO_JIT_XMM_DSE: a write-through store of a cached XMM that a later
// full store of the same XMM makes dead is dropped, so CpuState lags the
// cache register between the two. Every way out of that window must still
// show the guest the interpreter's state: a faulting access in it (the cold
// memory stub, the lazily materialized scalar stub, the alignment #GP stub,
// the range variant of an EA above the reservation) raises with every XMM
// as the interpreter leaves it, and a block that does not fault ends with
// the interpreter's state.

#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "core/cpu/interpreter/interpreter.hpp"
#include "core/cpu/jit/linear_fault.hpp"
#include "jit_crypto_test_harness.hpp"

using namespace vitreo;
using namespace vitreo::cpu;
using namespace vitreo::cpu::jit;
namespace w = ws3test;

namespace {

constexpr int kStencilsOnly = 1 << 30;

class IrTierThreshold {
public:
    explicit IrTierThreshold(int threshold) {
        JitCompiler::set_ir_tier_threshold_for_test(threshold);
    }
    ~IrTierThreshold() { JitCompiler::set_ir_tier_threshold_for_test(-1); }
    IrTierThreshold(const IrTierThreshold&) = delete;
    IrTierThreshold& operator=(const IrTierThreshold&) = delete;
};

// movaps xmm1,xmm0 ; addps xmm1,xmm2 ; <access> ; addps xmm1,xmm2 ;
// mulps xmm4,xmm1 ; addps xmm4,xmm2
// The second ADDPS makes the first one's store of XMM1 dead across the
// access; the trailing pair keeps XMM4 dirty across nothing (a control).
std::vector<u8> block_with(const std::vector<u8>& access) {
    std::vector<u8> code{0x0F, 0x28, 0xC8, 0x0F, 0x58, 0xCA};
    code.insert(code.end(), access.begin(), access.end());
    const std::vector<u8> tail{0x0F, 0x58, 0xCA, 0x0F, 0x59, 0xE1,
                               0x0F, 0x58, 0xE2};
    code.insert(code.end(), tail.begin(), tail.end());
    return code;
}

usize count_nops(const std::vector<u32>& words) {
    usize n = 0;
    for (u32 w : words) n += w == 0xD503201Fu;
    return n;
}

/// The production x64 memory model: a hardware-protected linear64
/// reservation registered with the fault handler (range-by-fault guards,
/// check bytes, cold stubs and their variants).
class HwLinearRig {
public:
    bool init() {
        if (!install_linear_fault_handler()) return false;
        constexpr usize size = usize{8} * 1024 * 1024 * 1024;
        m_memory = std::make_unique<GuestMemory>();
        if (!m_memory->enable_linear_reservation(size) ||
            !m_memory->enable_linear_hardware_protection() ||
            !m_registration.acquire(m_memory->linear_base(), size)) {
            return false;
        }
        return static_cast<bool>(m_memory->map_region(
            w::kCode, 0x10000, MemoryProtection::ReadWrite));
    }
    GuestMemory& mem() { return *m_memory; }

    w::JitRun jit(const std::vector<u8>& code, const CpuState& init) {
        EXPECT_TRUE(m_memory->write_bytes(w::kCode, code.data(), code.size()));
        w::JitRun r;
        r.cpu = init;
        BasicBlock block;
        block.start_addr = w::kCode;
        block.is_64bit = true;
        MemoryByteReader reader(code.data(), code.size());
        while (reader.remaining() > 0) {
            DecodedInstruction in;
            if (decode_instruction(reader, DecodeMode::Mode64, in) !=
                DecodeError::Success) {
                ADD_FAILURE() << "decode";
                return r;
            }
            block.instructions.push_back(in);
        }
        block.byte_length = static_cast<u32>(reader.position());
        block.instruction_count = static_cast<u32>(block.instructions.size());
        const w::ScopedEnv nd("VITREO_JIT_NO_DELEGATE", "1");
        JitCompiler jitc(*m_memory);
        CompiledBlock* compiled = jitc.compile(block);
        if (!compiled) return r;
        r.compiled = true;
        const auto* bytes = static_cast<const u8*>(compiled->code);
        for (u32 off = 0; off + 4 <= compiled->code_size; off += 4) {
            u32 word = 0;
            std::memcpy(&word, bytes + off, 4);
            r.words.push_back(word);
        }
        r.result = jitc.execute(*compiled, r.cpu);
        return r;
    }

private:
    std::unique_ptr<GuestMemory> m_memory;
    LinearReservationRegistration m_registration;
};

struct Case {
    const char* name;
    std::vector<u8> access;
    u64 rdx;
};

std::vector<Case> cases() {
    return {
        // MOVUPS xmm3,[rdx] -- the vector cold stub.
        {"movups unmapped", {0x0F, 0x10, 0x1A}, 0x00500000},
        {"movups mapped", {0x0F, 0x10, 0x1A}, w::kData},
        // MOVAPS xmm3,[rdx] -- the alignment #GP stub.
        {"movaps misaligned", {0x0F, 0x28, 0x1A}, w::kData + 8},
        // MOVSD xmm3,[rdx] -- a scalar access: the (lazy) scalar stub.
        {"movsd unmapped", {0xF2, 0x0F, 0x10, 0x1A}, 0x00500000},
        // MOV rax,[rdx] -- an integer access between the pair.
        {"mov unmapped", {0x48, 0x8B, 0x02}, 0x00500000},
        {"mov above reservation", {0x48, 0x8B, 0x02}, 0x00007FF000000000ull},
        {"movups above reservation", {0x0F, 0x10, 0x1A}, 0x00007FF000000000ull},
    };
}

}  // namespace

TEST(JitXmmDse, FaultsInsideADroppedStoreRaiseWithTheInterpretersXmms) {
    const IrTierThreshold tier(kStencilsOnly);
    HwLinearRig rig;
    ASSERT_TRUE(rig.init());
    std::vector<u8> pattern(0x100);
    for (usize i = 0; i < pattern.size(); ++i)
        pattern[i] = static_cast<u8>(0x31 + i * 7);
    ASSERT_TRUE(rig.mem().write_bytes(w::kData, pattern.data(), pattern.size()));
    usize applied = 0;
    const std::vector<Case> all = cases();
    for (const Case& c : all) {
        SCOPED_TRACE(c.name);
        const std::vector<u8> code = block_with(c.access);
        CpuState init;
        init.init_long_mode();
        init.gpr.set64(w::kRsp, 0x10000);
        init.rip = w::kCode;
        init.gpr.set64(w::kRdx, c.rdx);
        // Finite floats in every lane, so ADDPS/MULPS results are exact bit
        // patterns on both sides.
        for (int i = 0; i < 16; ++i) {
            for (int l = 0; l < 4; ++l)
                init.sse.xmm[i].f32_[l] = 1.5f + static_cast<float>(i * 4 + l);
        }

        CpuState interpreted = init;
        ASSERT_TRUE(rig.mem().write_bytes(w::kCode, code.data(), code.size()));
        Interpreter interpreter(interpreted, rig.mem());
        const ExecResult ir = interpreter.run(6);

        w::JitRun off, on;
        {
            const w::ScopedEnv env("VITREO_JIT_XMM_DSE", "0");
            off = rig.jit(code, init);
        }
        {
            const w::ScopedEnv env("VITREO_JIT_XMM_DSE", "1");
            on = rig.jit(code, init);
        }
        ASSERT_TRUE(off.compiled);
        ASSERT_TRUE(on.compiled);
        // Both XMM1 pairs and the XMM4 pair: three dropped stores.
        EXPECT_GE(count_nops(on.words), count_nops(off.words) + 3);
        applied += count_nops(on.words) - count_nops(off.words);

        for (const w::JitRun* r : {&off, &on}) {
            SCOPED_TRACE(r == &on ? "dse on" : "dse off");
            if (ir == ExecResult::Exception) {
                EXPECT_TRUE(r->cpu.pending_raise.active);
                EXPECT_EQ(r->cpu.rip, interpreted.rip) << std::hex << r->cpu.rip;
            } else {
                ASSERT_EQ(ir, ExecResult::Continue);
                EXPECT_FALSE(r->cpu.pending_raise.active);
                EXPECT_EQ(r->cpu.rip, interpreted.rip);
                EXPECT_EQ(r->cpu.gpr.get64(0), interpreted.gpr.get64(0));
            }
            for (int i = 0; i < 16; ++i) {
                SCOPED_TRACE(::testing::Message() << "xmm" << i);
                EXPECT_EQ(r->cpu.sse.xmm[i].u64_[0], interpreted.sse.xmm[i].u64_[0]);
                EXPECT_EQ(r->cpu.sse.xmm[i].u64_[1], interpreted.sse.xmm[i].u64_[1]);
            }
        }
    }
    EXPECT_GT(applied, 0u);
}
