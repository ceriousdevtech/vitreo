// SPDX-License-Identifier: LGPL-2.1-only
//
// ROL/ROR/RCL/RCR on a write-protected page: the write faults, and the fault
// is precise. The interpreter writes the destination before any flag, so a
// faulting rotate leaves RFLAGS, every GPR and the operand as they were
// before the instruction, with RIP at the instruction. The stencil JIT must
// raise the same access violation from the same state: no CF/OF (or their
// overlays) committed ahead of the faulting store.

#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "core/cpu/interpreter/interpreter.hpp"
#include "core/cpu/jit/rotate_lowering_override.hpp"
#include "core/cpu/seh/seh32.hpp"
#include "jit_crypto_test_harness.hpp"

using namespace vitreo;
using namespace vitreo::cpu;
using namespace vitreo::cpu::jit;
namespace w = ws3test;

namespace {

constexpr u32 kAccessViolation = 0xC0000005u;
constexpr GuestAddr kRoPage = 0x8000;
constexpr GuestAddr kRoEa = kRoPage + 0x40;
constexpr GuestAddr kRwEa = w::kData + 0x40;
constexpr u8 kRcx = static_cast<u8>(RegIndex::RCX);

/// CF and OF both set, so any premature rotate flag write is visible.
static_assert((w::kFlags & 0x801u) == 0x801u);

/// `mov eax, 0x12345678`: a successor the JIT block must not run.
const std::vector<u8> kTrailingMovEax{0xB8, 0x78, 0x56, 0x34, 0x12};

class NativeMemoryRotates {
public:
    NativeMemoryRotates() { set_native_memory_rotate_imm_for_test(true); }
    ~NativeMemoryRotates() { set_native_memory_rotate_imm_for_test(false); }
    NativeMemoryRotates(const NativeMemoryRotates&) = delete;
    NativeMemoryRotates& operator=(const NativeMemoryRotates&) = delete;
};

class StencilTier {
public:
    StencilTier() { JitCompiler::set_ir_tier_threshold_for_test(1 << 30); }
    ~StencilTier() { JitCompiler::set_ir_tier_threshold_for_test(-1); }
    StencilTier(const StencilTier&) = delete;
    StencilTier& operator=(const StencilTier&) = delete;
};

struct Form {
    std::string name;
    std::vector<u8> code;
    bool long_mode_only;
    u8 cl;
};

/// /r digit: ROL 0, ROR 1, RCL 2, RCR 3. ModRM mod=00 rm=010 is [rdx]/[edx].
std::vector<Form> forms() {
    struct Op { const char* name; u8 digit; bool has64; };
    const Op ops[] = {{"rol", 0, true}, {"ror", 1, true},
                      {"rcl", 2, false}, {"rcr", 3, false}};
    struct Width { u8 bits; std::vector<u8> prefix; bool long_only; };
    const Width widths[] = {{8, {}, false}, {16, {0x66}, false},
                            {32, {}, false}, {64, {0x48}, true}};
    std::vector<Form> out;
    for (const Op& op : ops) {
        for (const Width& wd : widths) {
            if (wd.bits == 64 && !op.has64) continue;
            const bool byte = wd.bits == 8;
            const u8 modrm = static_cast<u8>(0x02 | (op.digit << 3));
            auto add = [&](const std::string& suffix, u8 opcode,
                           std::vector<u8> tail, u8 cl) {
                std::vector<u8> code = wd.prefix;
                code.push_back(opcode);
                code.push_back(modrm);
                code.insert(code.end(), tail.begin(), tail.end());
                out.push_back({std::string(op.name) + " m" +
                                   std::to_string(wd.bits) + suffix,
                               code, wd.long_only, cl});
            };
            add(",1", byte ? 0xD0 : 0xD1, {}, 0);
            add(",cl=5", byte ? 0xD2 : 0xD3, {}, 0x05);
            add(",cl=1", byte ? 0xD2 : 0xD3, {}, 0x01);
            add(",cl=0xE3", byte ? 0xD2 : 0xD3, {}, 0xE3);
            // A masked count of zero still writes the operand back.
            add(",cl=0x20", byte ? 0xD2 : 0xD3, {}, 0x20);
            add(",imm 1", byte ? 0xC0 : 0xC1, {0x01}, 0);
            add(",imm 3", byte ? 0xC0 : 0xC1, {0x03}, 0);
        }
    }
    return out;
}

bool init_rig(w::CryptoRig& rig, w::MemCfg cfg) {
    if (!rig.init(cfg)) return false;
    std::vector<u8> pattern(0x1000);
    for (usize i = 0; i < pattern.size(); ++i)
        pattern[i] = static_cast<u8>(0x93 + i * 11);
    EXPECT_TRUE(rig.mem().write_bytes(kRoPage, pattern.data(), pattern.size()));
    EXPECT_TRUE(rig.mem().write_bytes(w::kData, pattern.data(), 0x100));
    EXPECT_TRUE(rig.mem().protect_region(kRoPage, 0x1000, MemoryProtection::Read));
    return true;
}

CpuState setup(w::CryptoRig& rig, const Form& f, u64 ea) {
    CpuState cpu = rig.base();
    const u64 rcx = 0x5A5A5A5A5A5A5A00ull | f.cl;
    if (rig.bits64()) {
        cpu.gpr.set64(w::kRdx, ea);
        cpu.gpr.set64(kRcx, rcx);
    } else {
        cpu.gpr.set32(w::kRdx, static_cast<u32>(ea));
        cpu.gpr.set32(kRcx, static_cast<u32>(rcx));
    }
    return cpu;
}

std::vector<u8> snapshot(w::CryptoRig& rig, u64 ea) {
    std::vector<u8> out(8, 0);
    for (int i = 0; i < 8; ++i) {
        auto b = rig.mem().read_u8(ea + i);
        out[i] = b ? b.value() : 0;
    }
    return out;
}

void expect_gprs_equal(const CpuState& got, const CpuState& want) {
    for (u8 r = 0; r < 16; ++r) {
        SCOPED_TRACE(::testing::Message() << "gpr" << int(r));
        EXPECT_EQ(got.gpr.get64(r), want.gpr.get64(r));
    }
}

/// Lazy flag record and overlays exactly as before the instruction, and the
/// materialized RFLAGS equal to the pre-instruction value.
void expect_flags_untouched(const CpuState& got, const CpuState& init) {
    EXPECT_EQ(got.flag_op, init.flag_op);
    EXPECT_EQ(got.cf_overlay, init.cf_overlay);
    EXPECT_EQ(got.of_overlay, init.of_overlay);
    CpuState g = got;
    g.materialize_lazy_flags();
    EXPECT_EQ(g.flags.rflags, w::kFlags) << std::hex << g.flags.rflags;
}

void expect_write_fault(w::CryptoRig& rig, const Form& f) {
    const bool b64 = rig.bits64();
    const CpuState init = setup(rig, f, kRoEa);
    const std::vector<u8> before = snapshot(rig, kRoEa);

    CpuState interpreted = init;
    EXPECT_TRUE(rig.mem().write_bytes(w::kCode, f.code.data(), f.code.size()));
    Interpreter interpreter(interpreted, rig.mem());
    {
        SCOPED_TRACE("interpreter");
        ASSERT_EQ(interpreter.run(1), ExecResult::Exception);
        const ExecContext& ctx = interpreter.context();
        EXPECT_EQ(cpu_exception_to_status(ctx.exception), kAccessViolation);
        EXPECT_EQ(ctx.exception_error, 1u);
        const u64 addr = b64 ? ctx.exception_addr
                             : (ctx.exception_addr & 0xFFFFFFFFull);
        EXPECT_EQ(addr, kRoEa) << std::hex << "got 0x" << addr;
        EXPECT_EQ(interpreted.rip, w::kCode);
        expect_gprs_equal(interpreted, init);
        expect_flags_untouched(interpreted, init);
        EXPECT_EQ(snapshot(rig, kRoEa), before);
    }

    for (bool trailing : {false, true}) {
        SCOPED_TRACE(trailing ? "jit, mov eax follows" : "jit");
        std::vector<u8> block = f.code;
        if (trailing)
            block.insert(block.end(), kTrailingMovEax.begin(),
                         kTrailingMovEax.end());
        const w::JitRun r = rig.jit(block, init);
        ASSERT_TRUE(r.compiled);
        ASSERT_TRUE(r.cpu.pending_raise.active)
            << "jit result " << static_cast<int>(r.result);
        EXPECT_EQ(r.cpu.pending_raise.code, kAccessViolation);
        ASSERT_EQ(r.cpu.pending_raise.num_args, 2u);
        EXPECT_EQ(r.cpu.pending_raise.args[0], 1u);
        EXPECT_EQ(r.cpu.pending_raise.args[1], kRoEa)
            << std::hex << "got 0x" << r.cpu.pending_raise.args[1];
        EXPECT_EQ(r.cpu.rip, w::kCode) << std::hex << "got 0x" << r.cpu.rip;
        expect_gprs_equal(r.cpu, interpreted);
        expect_flags_untouched(r.cpu, init);
        EXPECT_EQ(snapshot(rig, kRoEa), before);
    }
}

/// The same forms on a writable page: the reordered lowerings still commit
/// the interpreter's result and flags.
void expect_writable_parity(w::CryptoRig& rig, const Form& f) {
    const CpuState init = setup(rig, f, kRwEa);
    const std::vector<u8> before = snapshot(rig, kRwEa);

    CpuState interpreted = init;
    ASSERT_EQ(rig.interp(f.code, interpreted), ExecResult::Continue);
    interpreted.materialize_lazy_flags();
    const std::vector<u8> want = snapshot(rig, kRwEa);

    EXPECT_TRUE(rig.mem().write_bytes(kRwEa, before.data(), before.size()));
    w::JitRun r = rig.jit(f.code, init);
    ASSERT_TRUE(r.compiled);
    EXPECT_FALSE(r.cpu.pending_raise.active);
    r.cpu.materialize_lazy_flags();
    EXPECT_EQ(r.cpu.rip, interpreted.rip);
    expect_gprs_equal(r.cpu, interpreted);
    EXPECT_EQ(r.cpu.flags.rflags, interpreted.flags.rflags)
        << std::hex << "jit 0x" << r.cpu.flags.rflags << " interp 0x"
        << interpreted.flags.rflags;
    EXPECT_EQ(snapshot(rig, kRwEa), want);
    EXPECT_TRUE(rig.mem().write_bytes(kRwEa, before.data(), before.size()));
}

template <typename Fn>
void for_each_form(Fn&& fn) {
    const StencilTier stencils;
    const NativeMemoryRotates native;
    for (w::MemCfg cfg : w::kAllCfgs) {
        w::CryptoRig rig;
        if (!init_rig(rig, cfg)) continue;
        SCOPED_TRACE(w::cfg_name(cfg));
        for (const Form& f : forms()) {
            if (f.long_mode_only && !rig.bits64()) continue;
            SCOPED_TRACE(f.name);
            fn(rig, f);
        }
    }
}

}  // namespace

TEST(JitRotateStoreFault, FaultLeavesPreInstructionStateLikeInterpreter) {
    for_each_form([](w::CryptoRig& rig, const Form& f) {
        expect_write_fault(rig, f);
    });
}

TEST(JitRotateStoreFault, WritablePageMatchesInterpreter) {
    for_each_form([](w::CryptoRig& rig, const Form& f) {
        expect_writable_parity(rig, f);
    });
}
