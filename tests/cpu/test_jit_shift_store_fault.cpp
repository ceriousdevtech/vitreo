// SPDX-License-Identifier: LGPL-2.1-only
//
// SHL/SHR/SAR/SHLD/SHRD and ADD/OR/AND/SUB/XOR with a memory destination on
// a write-protected page. The interpreter writes the destination before any
// flag, so a faulting instruction leaves the lazy flag record, the overlays,
// RFLAGS, every GPR and the operand as they were before the instruction,
// with RIP at the instruction. The JIT (x86 and x64 stencils, x64 Tier 1)
// must raise the same access violation from the same state. A masked count of
// zero moves no flag and no bit but is a write like any other: measured on
// Alder Lake by tools/oracle_probe/shift_zero_count_write_probe.c, which also
// covers the rotates listed here.

#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "core/cpu/interpreter/interpreter.hpp"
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

constexpr int kStencilsOnly = 1 << 30;
constexpr int kIrFirst = 0;

/// `mov eax, 0x12345678`: a successor the JIT block must not run.
const std::vector<u8> kTrailingMovEax{0xB8, 0x78, 0x56, 0x34, 0x12};

class IrTierThreshold {
public:
    explicit IrTierThreshold(int threshold) {
        JitCompiler::set_ir_tier_threshold_for_test(threshold);
    }
    ~IrTierThreshold() { JitCompiler::set_ir_tier_threshold_for_test(-1); }
    IrTierThreshold(const IrTierThreshold&) = delete;
    IrTierThreshold& operator=(const IrTierThreshold&) = delete;
};

struct Form {
    std::string name;
    std::vector<u8> code;
    bool long_mode_only;
    u8 cl;
    u8 compare_bytes = 0;
    bool compare_matches = false;
    bool compare_pair = false;
};

/// /r digit: SHL 4, SHR 5, SAR 7. ModRM mod=00 rm=010 is [rdx]/[edx].
/// ROL 0, ROR 1, RCL 2, RCR 3 are listed with a zero count only (CL = 0x40
/// masks to 0 at every width).
std::vector<Form> forms() {
    struct Op { const char* name; u8 digit; };
    const Op ops[] = {{"shl", 4}, {"shr", 5}, {"sar", 7}};
    struct Width { u8 bits; std::vector<u8> prefix; bool long_only; };
    const Width widths[] = {{8, {}, false}, {16, {0x66}, false},
                            {32, {}, false}, {64, {0x48}, true}};
    std::vector<Form> out;
    for (const Op& op : ops) {
        for (const Width& wd : widths) {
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
            add(",imm 1", byte ? 0xC0 : 0xC1, {0x01}, 0);
            add(",imm 3", byte ? 0xC0 : 0xC1, {0x03}, 0);
        }
    }
    const Op zero_ops[] = {{"rol", 0}, {"ror", 1}, {"rcl", 2}, {"rcr", 3},
                           {"shl", 4}, {"shr", 5}, {"sar", 7}};
    for (const Op& op : zero_ops) {
        for (const Width& wd : widths) {
            const bool byte = wd.bits == 8;
            const u8 modrm = static_cast<u8>(0x02 | (op.digit << 3));
            auto add = [&](const char* suffix, std::vector<u8> tail, u8 cl) {
                std::vector<u8> code = wd.prefix;
                code.insert(code.end(), tail.begin(), tail.end());
                out.push_back({std::string(op.name) + " m" +
                                   std::to_string(wd.bits) + suffix,
                               code, wd.long_only, cl});
            };
            const u8 by_cl = byte ? 0xD2 : 0xD3;
            const u8 by_imm = byte ? 0xC0 : 0xC1;
            // RCL and RCR r/m64 by CL have no lowering: the interpreter runs them.
            if (wd.bits != 64 || (op.digit != 2 && op.digit != 3)) {
                add(",cl=0", {by_cl, modrm}, 0x00);
                add(",cl=0x40", {by_cl, modrm}, 0x40);
            }
            add(",imm 0", {by_imm, modrm, 0x00}, 0);
            add(",imm 0x40", {by_imm, modrm, 0x40}, 0);
        }
    }
    // SHLD 0F A4 ib / 0F A5, SHRD 0F AC ib / 0F AD, source EBX (ModRM
    // reg=011). Counts stay below 16 so m16 results are defined; CL = 0x40
    // and imm 0x40 mask to 0.
    const Width shld_widths[] = {{16, {0x66}, false}, {32, {}, false},
                                 {64, {0x48}, true}};
    for (bool shld : {true, false}) {
        for (const Width& wd : shld_widths) {
            auto add = [&](const std::string& suffix, u8 opcode,
                           std::vector<u8> tail, u8 cl) {
                std::vector<u8> code = wd.prefix;
                code.insert(code.end(), {0x0F, opcode, 0x1A});
                code.insert(code.end(), tail.begin(), tail.end());
                out.push_back({std::string(shld ? "shld" : "shrd") + " m" +
                                   std::to_string(wd.bits) + ",ebx" + suffix,
                               code, wd.long_only, cl});
            };
            const u8 by_imm = shld ? 0xA4 : 0xAC;
            const u8 by_cl = shld ? 0xA5 : 0xAD;
            add(",imm 1", by_imm, {0x01}, 0);
            add(",imm 7", by_imm, {0x07}, 0);
            add(",cl=1", by_cl, {}, 0x01);
            add(",cl=13", by_cl, {}, 0x0D);
            add(",cl=0x40", by_cl, {}, 0x40);
            add(",imm 0x40", by_imm, {0x40}, 0);
        }
    }
    struct Alu { const char* name; u8 base; u8 digit; };
    const Alu alus[] = {{"add", 0x00, 0}, {"or", 0x08, 1}, {"adc", 0x10, 2},
                        {"sbb", 0x18, 3}, {"and", 0x20, 4}, {"sub", 0x28, 5},
                        {"xor", 0x30, 6}};
    for (bool locked : {false, true}) {
        const std::string prefix = locked ? "lock " : "";
        for (const Width& wd : widths) {
            const bool byte = wd.bits == 8;
            auto add = [&](const std::string& name, std::initializer_list<u8> encoding,
                           u8 compare_bytes = 0, bool compare_matches = false,
                           bool compare_pair = false) {
                std::vector<u8> code = wd.prefix;
                if (locked) code.insert(code.begin(), 0xF0);
                code.insert(code.end(), encoding);
                out.push_back({prefix + name, std::move(code), wd.long_only,
                               0, compare_bytes, compare_matches, compare_pair});
            };
            const std::string operand = " m" + std::to_string(wd.bits);
            for (const Alu& alu : alus) {
                const std::string name = alu.name + operand;
                add(name + ",ebx", {static_cast<u8>(alu.base + !byte), 0x1A});
                add(name + ",imm 0xB5", {static_cast<u8>(byte ? 0x80 : 0x83),
                                        static_cast<u8>(0x02 | (alu.digit << 3)), 0xB5});
            }
            add("inc" + operand, {static_cast<u8>(byte ? 0xFE : 0xFF), 0x02});
            add("dec" + operand, {static_cast<u8>(byte ? 0xFE : 0xFF), 0x0A});
            add("not" + operand, {static_cast<u8>(byte ? 0xF6 : 0xF7), 0x12});
            add("neg" + operand, {static_cast<u8>(byte ? 0xF6 : 0xF7), 0x1A});
            add("xadd" + operand, {0x0F, static_cast<u8>(byte ? 0xC0 : 0xC1), 0x1A});
            if (locked) {
                add("xchg" + operand, {static_cast<u8>(byte ? 0x86 : 0x87), 0x1A});
            }
            if (!byte) {
                add("bts" + operand, {0x0F, 0xAB, 0x1A});
                add("btr" + operand, {0x0F, 0xB3, 0x1A});
                add("btc" + operand, {0x0F, 0xBB, 0x1A});
                // The pattern has set and clear bits among these numbers.
                for (u8 bit : {u8{0}, u8{2}, u8{7}}) {
                    const std::string by = ",imm " + std::to_string(bit);
                    add("bts" + operand + by, {0x0F, 0xBA, 0x2A, bit});
                    add("btr" + operand + by, {0x0F, 0xBA, 0x32, bit});
                    add("btc" + operand + by, {0x0F, 0xBA, 0x3A, bit});
                }
            }
            for (bool match : {false, true}) {
                const auto suffix = match ? " equal" : " unequal";
                add("cmpxchg" + operand + suffix,
                    {0x0F, static_cast<u8>(byte ? 0xB0 : 0xB1), 0x1E},
                    wd.bits / 8, match);
                if (wd.bits >= 32) {
                    const u8 bytes = wd.bits == 32 ? 8 : 16;
                    add("cmpxchg" + std::to_string(bytes) + "b" + suffix,
                        {0x0F, 0xC7, 0x0E}, bytes, match, true);
                }
            }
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
    if (f.compare_bytes != 0) {
        cpu.gpr.set64(static_cast<u8>(RegIndex::RSI), ea);
        if (f.compare_matches) {
            const u64 low = rig.mem().read_u64(ea).value();
            const u8 rax = static_cast<u8>(RegIndex::RAX);
            if (f.compare_bytes == 8 && f.compare_pair) {
                cpu.gpr.set32(rax, static_cast<u32>(low));
                cpu.gpr.set32(w::kRdx, static_cast<u32>(low >> 32));
            } else if (f.compare_bytes == 16) {
                cpu.gpr.set64(rax, low);
                cpu.gpr.set64(w::kRdx, rig.mem().read_u64(ea + 8).value());
            } else {
                cpu.gpr.set64(rax, low);
            }
        }
    }
    return cpu;
}

std::vector<u8> snapshot(w::CryptoRig& rig, u64 ea) {
    std::vector<u8> out(16, 0);
    for (usize i = 0; i < out.size(); ++i) {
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
    EXPECT_EQ(got.flag_src, init.flag_src);
    EXPECT_EQ(got.flag_dst, init.flag_dst);
    EXPECT_EQ(got.cf_overlay, init.cf_overlay);
    EXPECT_EQ(got.of_overlay, init.of_overlay);
    CpuState g = got;
    g.materialize_lazy_flags();
    CpuState want = init;
    want.materialize_lazy_flags();
    EXPECT_EQ(g.flags.rflags, want.flags.rflags) << std::hex << g.flags.rflags;
}

void expect_read_only_like_interpreter(w::CryptoRig& rig, const Form& f) {
    const bool b64 = rig.bits64();
    CpuState init = setup(rig, f, kRoEa);
    init.set_flag_op(CpuState::FlagOp::Add32);
    init.flag_src = 1;
    init.flag_dst = 0;
    const std::vector<u8> before = snapshot(rig, kRoEa);

    CpuState interpreted = init;
    EXPECT_TRUE(rig.mem().write_bytes(w::kCode, f.code.data(), f.code.size()));
    Interpreter interpreter(interpreted, rig.mem());
    const ExecResult ir = interpreter.run(1);
    const bool faults = ir == ExecResult::Exception;
    {
        SCOPED_TRACE("interpreter");
        if (faults) {
            const ExecContext& ctx = interpreter.context();
            EXPECT_EQ(cpu_exception_to_status(ctx.exception), kAccessViolation);
            EXPECT_EQ(ctx.exception_error, 1u);
            const u64 addr = b64 ? ctx.exception_addr
                                 : (ctx.exception_addr & 0xFFFFFFFFull);
            EXPECT_EQ(addr, kRoEa) << std::hex << "got 0x" << addr;
            EXPECT_EQ(interpreted.rip, w::kCode);
            expect_gprs_equal(interpreted, init);
            expect_flags_untouched(interpreted, init);
        } else {
            ASSERT_EQ(ir, ExecResult::Continue);
        }
        EXPECT_EQ(snapshot(rig, kRoEa), before);
    }

    for (bool trailing : {false, true}) {
        SCOPED_TRACE(trailing ? "jit, mov eax follows" : "jit");
        std::vector<u8> block = f.code;
        if (trailing)
            block.insert(block.end(), kTrailingMovEax.begin(),
                         kTrailingMovEax.end());
        w::JitRun r = rig.jit(block, init);
        ASSERT_TRUE(r.compiled);
        EXPECT_EQ(snapshot(rig, kRoEa), before);
        if (!faults) {
            EXPECT_FALSE(r.cpu.pending_raise.active);
            if (trailing) continue;
            r.cpu.materialize_lazy_flags();
            CpuState want = interpreted;
            want.materialize_lazy_flags();
            EXPECT_EQ(r.cpu.rip, want.rip);
            expect_gprs_equal(r.cpu, want);
            EXPECT_EQ(r.cpu.flags.rflags, want.flags.rflags);
            continue;
        }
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
void for_each_form(int ir_threshold, bool long_mode_only, Fn&& fn) {
    const IrTierThreshold tier(ir_threshold);
    for (w::MemCfg cfg : w::kAllCfgs) {
        if (long_mode_only && !w::cfg_bits64(cfg)) continue;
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

TEST(JitShiftStoreFault, StencilFaultLeavesPreInstructionState) {
    for_each_form(kStencilsOnly, false, [](w::CryptoRig& rig, const Form& f) {
        expect_read_only_like_interpreter(rig, f);
    });
}

TEST(JitShiftStoreFault, StencilWritablePageMatchesInterpreter) {
    for_each_form(kStencilsOnly, false, [](w::CryptoRig& rig, const Form& f) {
        expect_writable_parity(rig, f);
    });
}

// Tier 1 declines what it cannot lower and the stencils compile it instead,
// so this pins whichever tier production would run.
TEST(JitShiftStoreFault, X64Tier1FaultLeavesPreInstructionState) {
    for_each_form(kIrFirst, true, [](w::CryptoRig& rig, const Form& f) {
        expect_read_only_like_interpreter(rig, f);
    });
}

TEST(JitShiftStoreFault, X64Tier1WritablePageMatchesInterpreter) {
    for_each_form(kIrFirst, true, [](w::CryptoRig& rig, const Form& f) {
        expect_writable_parity(rig, f);
    });
}
