// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file instruction_compilation.cpp
/// @brief Per-instruction compilation dispatch of the JIT compiler
///
/// compile_instruction and compile_instruction_impl choose the lowering for
/// one decoded instruction (native stencil, locked form, or interpreter
/// delegate). Also holds the flag-neutrality predicates for MOV forms and
/// the floating-point rounding-mode prologue of a block.
///
/// Part of the copy-and-patch JIT compiler, which compiles decoded
/// x86 BasicBlocks into ARM64 machine code using direct instruction encoding
/// and lazy flag evaluation.
///
/// Register convention for JIT code:
///   X19 = CpuState*        (callee-saved, pinned)
///   X20 = JitContext*       (callee-saved, pinned -- helper fn ptrs + memory)
///   W0-W15 = scratch registers
///   X16-X17 = intra-procedure scratch

#include <cstdint>
///   X30 = LR (saved/restored in prologue/epilogue for BLR calls)

#include "jit_compiler.hpp"
#include "stencils.hpp"
#include "jit_coverage.hpp"
#include "jit_stats.hpp"
#include "flag_liveness.hpp"
#include "jit_helpers.hpp"
#include "core/cpu/jit/rotate_lowering_override.hpp"
#include "idiom_detector.hpp"
#include "linear_fault.hpp"
#include "../../memory/jit_region_registry.hpp"
#include "../../memory/mem_watch.hpp"
#include "core/cpu/jit/core_jit_switches.hpp"
#include "core/cpu/x87_moves.hpp"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <sys/mman.h>
#include <pthread.h>
#include <libkern/OSCacheControl.h>

namespace vitreo::cpu::jit {

// ============================================================================
// Instruction compilation
// ============================================================================

namespace {

/// True when `instr` is a MOV-family instruction whose 64-bit lowering in
/// compile_64bit is architecturally flag-neutral AND leaves host NZCV intact.
///
/// Intel SDM Vol. 2 "MOV": Flags Affected = None. On the emit side there are
/// exactly two shapes that keep host NZCV:
///
///   * no memory operand at all -- reg<-reg / reg<-imm lowerings are
///     MOV/MOVZ/MOVK/LDR/STR/BFI against CpuState or a pin, none of which
///     writes NZCV, and emit_compute_ea64 is likewise ADD/SUB/LSL/LDR only;
///   * a memory DESTINATION with a non-memory source -- emit_guest_store{8,16,
///     32,64}_64 bracket emit_x64_region_store with emit_nzcv_spill/fill
///     whenever should_hold_nzcv() is true, which it is precisely when a
///     caller is relying on NZCV.
///
/// A memory SOURCE is excluded on purpose. emit_x64_region_load
/// (jit_compiler.cpp) bounds-checks with two SUBS and does not spill/fill, so
/// `MOV r32, [mem]` really does destroy NZCV. Claiming otherwise would
/// silently drop the carry of ADD;MOV r,[mem];ADC
/// (InterpreterOracleContract.BattleNetOpenSslMulAddCarryWindow).
bool mov64_preserves_host_nzcv(const DecodedInstruction& instr) noexcept {
    switch (instr.opcode) {
    case Opcode::MOV_R64_IMM64:
    case Opcode::MOV_R64_RM64:
    case Opcode::MOV_RM64_R64:
    case Opcode::MOV_RM64_IMM32:
    case Opcode::MOV_R32_RM32:
    case Opcode::MOV_RM32_R32:
    case Opcode::MOV_R32_IMM32:
    case Opcode::MOV_RM32_IMM32:
    case Opcode::MOV_R16_RM16:
    case Opcode::MOV_RM16_R16:
    case Opcode::MOV_R16_IMM16:
    case Opcode::MOV_RM16_IMM16:
    case Opcode::MOV_R8_IMM8:
    case Opcode::MOV_R8_RM8:
    case Opcode::MOV_RM8_R8:
    case Opcode::MOV_RM8_IMM8:
        break;
    default:
        return false;
    }
    // Any source operand in memory routes through emit_x64_region_load.
    for (u8 i = 1; i < instr.operand_count; ++i) {
        if (is_memory_operand(instr.operands[i].type)) return false;
    }
    return true;
}

/// MOV / MOVZX / MOVSX / MOVSXD with a memory source: "Flags Affected: None"
/// (Intel SDM Vol. 2). Their linear64 lowering is EA arithmetic, an inline
/// NZCV-clean load whose cold stub saves live NZCV, and a GPR write, so host
/// NZCV survives unless the load reports otherwise (load_clobbered_nzcv).
bool mov64_load_is_flag_neutral(const DecodedInstruction& instr) noexcept {
    switch (instr.opcode) {
    case Opcode::MOV_R64_RM64: case Opcode::MOV_R32_RM32:
    case Opcode::MOV_R16_RM16: case Opcode::MOV_R8_RM8:
    case Opcode::MOVZX_R16_RM8: case Opcode::MOVZX_R32_RM8:
    case Opcode::MOVZX_R64_RM8: case Opcode::MOVZX_R32_RM16:
    case Opcode::MOVZX_R64_RM16:
    case Opcode::MOVSX_R16_RM8: case Opcode::MOVSX_R32_RM8:
    case Opcode::MOVSX_R64_RM8: case Opcode::MOVSX_R32_RM16:
    case Opcode::MOVSX_R64_RM16: case Opcode::MOVSXD_R64_RM32:
        break;
    default:
        return false;
    }
    return instr.operand_count == 2 &&
           is_register_operand(instr.operands[0].type) &&
           is_memory_operand(instr.operands[1].type);
}

/// True when @p instr writes no x86 flag and publishes no lazy-flag record,
/// so a pending CarrySource named by the PREVIOUS instruction is still an
/// accurate description of `flag_op`/`flag_src`/`flag_dst` after it runs.
///
/// This is a strictly weaker requirement than mov64_preserves_host_nzcv, and
/// the two must not be merged: that predicate asks whether the ARM64 PSTATE
/// survives the lowering, which a memory-source MOV's bounds check destroys.
/// The lazy RECORD survives regardless -- it lives in CpuState -- so a
/// carry consumer downstream of `add rax,rbx ; mov rcx,[rdx] ; adc rsi,0`
/// can still emit the one Add64 formula instead of the eight-way dispatch.
///
/// Every opcode here is "Flags Affected: None" in Intel SDM Vol. 2. CMOVcc
/// and SETcc READ flags and are equally transparent, but they are compiled
/// elsewhere and are left out rather than guessed at.
///
/// Only consulted on the natively-compiled path. A delegated instruction runs
/// the interpreter, which may materialize the pending record, so it must keep
/// the conservative Unknown.
bool carry_source_transparent(const DecodedInstruction& instr) noexcept {
    switch (instr.opcode) {
    case Opcode::MOV_R64_IMM64:
    case Opcode::MOV_R64_RM64:
    case Opcode::MOV_RM64_R64:
    case Opcode::MOV_RM64_IMM32:
    case Opcode::MOV_R32_RM32:
    case Opcode::MOV_RM32_R32:
    case Opcode::MOV_R32_IMM32:
    case Opcode::MOV_RM32_IMM32:
    case Opcode::MOV_R16_RM16:
    case Opcode::MOV_RM16_R16:
    case Opcode::MOV_R16_IMM16:
    case Opcode::MOV_RM16_IMM16:
    case Opcode::MOV_R8_IMM8:
    case Opcode::MOV_R8_RM8:
    case Opcode::MOV_RM8_R8:
    case Opcode::MOV_RM8_IMM8:
    case Opcode::MOVZX_R16_RM8:
    case Opcode::MOVZX_R32_RM8:
    case Opcode::MOVZX_R64_RM8:
    case Opcode::MOVZX_R32_RM16:
    case Opcode::MOVZX_R64_RM16:
    case Opcode::MOVSX_R16_RM8:
    case Opcode::MOVSX_R32_RM8:
    case Opcode::MOVSX_R64_RM8:
    case Opcode::MOVSX_R32_RM16:
    case Opcode::MOVSX_R64_RM16:
    case Opcode::MOVSXD_R64_RM32:
    case Opcode::LEA_R32_M:
    case Opcode::LEA_R64_M:
    case Opcode::BSWAP_R32:
    case Opcode::BSWAP_R64:
    case Opcode::XCHG_AX_R16:
    case Opcode::XCHG_EAX_R32:
    case Opcode::XCHG_RAX_R64:
    case Opcode::XCHG_RM8_R8:
    case Opcode::XCHG_RM16_R16:
    case Opcode::XCHG_RM32_R32:
    case Opcode::XCHG_RM64_R64:
    case Opcode::PUSH_R64:
    case Opcode::POP_R64:
    case Opcode::NOP:
    case Opcode::NOP_RM:
        return true;
    default:
        return false;
    }
}

/// VITREO_JIT_DISABLE_FPU_OPS, read once on the first non-LOCK instruction
/// compile_instruction_impl reaches.
bool jit_fpu_ops_disabled() {
    static const bool disable_fpu_ops = switches::core_jit::jit_disable_fpu_ops.enabled();
    return disable_fpu_ops;
}

}  // namespace

JitCompiler::FpRoundingClass
JitCompiler::fp_rounding_class(Opcode op) noexcept {
    const auto u = static_cast<u32>(op);
    // Moves neither round on the host nor raise a host flag: a float return
    // through ST(0) between SSE instructions leaves the SSE class installed.
    if (is_x87_move(op)) return FpRoundingClass::None;
    // x87: the contiguous FNCLEX..FDIVR_M64 block plus the strays that sit
    // outside it. Mirrors is_fpu_opcode() in ops/fpu.cpp.
    if ((u >= static_cast<u32>(Opcode::FNCLEX) &&
         u <= static_cast<u32>(Opcode::FDIVR_M64)) ||
        op == Opcode::FFREE_STI || op == Opcode::FBLD_M80 ||
        op == Opcode::FBSTP_M80) {
        return FpRoundingClass::X87;
    }
    // Intel SDM Vol. 1 10.2.3: these operations also consume DAZ/RC or produce
    // FP status, including exact half widening. Native calls may leave FPCR
    // at host defaults, so they need SSE ownership before executing.
    switch (op) {
    case Opcode::CMPPS_XMM_XMMM128_IMM8:
    case Opcode::CMPPD_XMM_XMMM128_IMM8:
    case Opcode::CMPSS_XMM_XMMM32_IMM8:
    case Opcode::CMPSD_XMM_XMMM64_IMM8:
    case Opcode::COMISS_XMM_XMMM32:
    case Opcode::UCOMISS_XMM_XMMM32:
    case Opcode::COMISD_XMM_XMMM64:
    case Opcode::UCOMISD_XMM_XMMM64:
    case Opcode::ROUNDPS_XMM_XMMM128_IMM8:
    case Opcode::ROUNDPD_XMM_XMMM128_IMM8:
    case Opcode::ROUNDSS_XMM_XMMM32_IMM8:
    case Opcode::ROUNDSD_XMM_XMMM64_IMM8:
    case Opcode::DPPS_XMM_XMMM128_IMM8:
    case Opcode::DPPD_XMM_XMMM128_IMM8:
    case Opcode::VCVTPH2PS_XMM_XMMM64:
    case Opcode::VCVTPH2PS_YMM_XMMM128:
        return FpRoundingClass::Sse;
    default:
        break;
    }
    // Other SSE/AVX opcodes whose result depends on the FP environment. Being
    // over-inclusive here would be wrong in a way that matters: the integer
    // and data-movement SIMD lowerings are asserted to be helper-call free
    // (tests/cpu/test_jit_sse2_native.cpp scans for BLR X16), and a guard in
    // front of PXOR or MOVSS would break a real perf contract for an
    // instruction that cannot round.
    //
    // Three contiguous ranges, each closed by the enum's own section markers
    // in decode/opcodes.hpp:
    //   * SSE/SSE2/SSE3 floating-point arithmetic (ADDSS .. HSUBPS)
    //   * the conversion family (CVTSI2SS .. CVTTPD2PI) -- float<->int and
    //     float<->float both round, and the CVTT* forms that truncate
    //     unconditionally are covered by their own lowering
    //   * FMA3 (every form, VFMADD132PS .. VFMSUBADD231PD), which rounds once
    //     on the fused result and takes its NaN selection from the same mode
    const auto in = [u](Opcode lo, Opcode hi) {
        return u >= static_cast<u32>(lo) && u <= static_cast<u32>(hi);
    };
    if (in(Opcode::ADDSS_XMM_XMMM32, Opcode::HSUBPS_XMM_XMMM128) ||
        in(Opcode::CVTSI2SS_XMM_RM32, Opcode::CVTTPD2PI_MM_XMMM128) ||
        in(Opcode::VFMADD132PS_XMM_XMM_XMMM128,
           Opcode::VFMSUBADD231PD_XMM_XMM_XMMM128)) {
        return FpRoundingClass::Sse;
    }
    return FpRoundingClass::None;
}

bool JitCompiler::writes_fp_control_word(Opcode op) noexcept {
    switch (op) {
    case Opcode::FLDCW_M16:
    case Opcode::FLDENV_M28:
    case Opcode::FRSTOR_M108:
    case Opcode::FNINIT:
    case Opcode::LDMXCSR_M32:
    case Opcode::FXRSTOR_M512:
    // XRSTOR restores MXCSR with the SSE state component, so it changes the
    // SSE rounding and FTZ/DAZ modes exactly like FXRSTOR does.
    case Opcode::XRSTOR_M:
        return true;
    default:
        return false;
    }
}

void JitCompiler::emit_install_fp_rounding(FpRoundingClass cls) {
    // This guard sits in front of an FP instruction that does not write
    // EFLAGS, so it must not disturb a pending compare either: sequences like
    // `SUB ecx,1; MINPS; JNZ` deliberately keep NZCV alive across the SSE op.
    // The test below writes no flags; the helper call destroys NZCV, so the
    // cold arm spills and refills around it.
    //
    // The host environment is nearly always this class's already, so only the
    // test is in line. It must see everything the helper would act on: which
    // class owns FPCR/FPSR, and the control word the class rounds by.
    const usize at = m_code_buf.size();
    const bool x87 = cls == FpRoundingClass::X87;
    usize miss = 0;
    static const bool sse_dirty = switches::core_jit::jit_sse_env_dirty.enabled() &&
        !switches::core_jit::jit_sse_env_dirty_verify.enabled();
    if (x87) {
        constexpr u32 key_off = offsetof(JitContext, installed_x87_rounding);
        constexpr u32 cw_off = offsetof(CpuState, fpu) + offsetof(FpuState, control_word);
        static_assert(key_off % 8 == 0 && key_off / 8 < 4096);
        static_assert(cw_off % 2 == 0 && cw_off / 2 < 4096);
        emit(arm64::ldr_x_uoff(17, REG_JIT_CTX, key_off / 8));
        emit(arm64::ldrh_uoff(16, REG_CPU_STATE, cw_off / 2));
        emit(arm64::ldr_w_uoff(17, 17, 0));
        emit(arm64::ubfx_w(16, 16, 10, 2));  // FCW.RC
        emit(arm64::eor_w(17, 17, 16));
        miss = m_code_buf.size();
        emit(0);  // CBNZ W17
    } else if (sse_dirty) {
        constexpr u32 dirty_off = offsetof(JitContext, sse_env_dirty);
        emit(arm64::ldr_w_uoff(17, REG_JIT_CTX, dirty_off / 4));
        miss = m_code_buf.size();
        emit(0);  // CBNZ W17
    }
    const auto install = [this, x87]() {
        emit_nzcv_spill();
        emit(arm64::mov_x(0, REG_CPU_STATE));
        emit_host_addr_imm64(16, static_cast<i64>(reinterpret_cast<uintptr_t>(
            x87 ? &jit_fpu_apply_rounding : &jit_sse_apply_rounding)));
        emit_helper_blr();
        emit_nzcv_fill();
    };
    if (m_code_buf.size() == at) {
        install();
        return;
    }
    std::vector<ColdArmEntry> entries;
    entries.push_back({miss, [](i32 disp) { return arm64::cbnz_w(17, disp); }});
    defer_cold_arm(std::move(entries), install, /*semantic_helper=*/false);
}

void JitCompiler::emit_block_fp_rounding_prologue(const BasicBlock& block) {
    // The per-instruction guard in compile_instruction() is emitted INSIDE the
    // block body. Any guest loop small enough to be one block therefore
    // re-executes it on every iteration: an NZCV spill, a four-word helper
    // address, a BLR and a fill in front of every ADDPS / MULSS / CVTSI2SD.
    //
    // That is the entire measured gap between packed/scalar FP SSE and integer
    // SSE of identical shape (ANDPS / PXOR are deliberately outside
    // FpRoundingClass and pay nothing): a flat ~3 ns per iteration that does
    // not depend on which FP op it guards, and that survives replacing the
    // lowered FADD with a plain AND.
    //
    // Hoisting keeps the contract intact -- MXCSR.RC / FCW.RC is still
    // installed before the first FP instruction executes, on the dispatcher
    // entry and on a linked hop alike, since this sits after m_link_entry_pos
    // and ahead of m_body_start_pos -- while making it once per block ENTRY
    // instead of once per loop iteration.
    //
    // Restricted to single-class blocks on purpose. The class tracking is
    // linear over the instruction list while control flow is not, so in a
    // block that mixes x87 and SSE a backward edge across a class transition
    // must keep re-installing from inside the body; those blocks keep the
    // per-instruction guard.
    FpRoundingClass cls = FpRoundingClass::None;
    for (u32 i = 0; i < block.instruction_count; ++i) {
        const FpRoundingClass c =
            fp_rounding_class(block.instructions[i].opcode);
        if (c == FpRoundingClass::None) continue;
        if (cls == FpRoundingClass::None) {
            cls = c;
        } else if (cls != c) {
            return;
        }
    }
    // SSE only. The x87 lowerings in ops/fpu.cpp emit their own
    // jit_fpu_apply_rounding calls around the forms that need FCW re-read
    // (measured: hoisting the X87 class loses PC=24 parity on FMUL m32 and
    // FSQRT), so the x87 class keeps the in-body guard it already has.
    if (cls != FpRoundingClass::Sse) return;
    // VITREO_JIT_SSE_KEY_NO_ENTRY (probe): execute() installed the guest
    // MXCSR environment at dispatcher entry; trust it for the whole chain.
    static const bool sse_no_entry =
        switches::core_jit::jit_sse_key_no_entry.enabled();
    if (sse_no_entry) {
        m_fp_class_installed = cls;
        return;
    }
    // One load and CBNZ of the chain's dirty word (JitContext::sse_env_dirty);
    // the install stays out of line. VERIFY keeps the key compare below too.
    static const bool sse_dirty = switches::core_jit::jit_sse_env_dirty.enabled();
    static const bool sse_dirty_verify =
        sse_dirty && switches::core_jit::jit_sse_env_dirty_verify.enabled();
    if (sse_dirty) {
        constexpr u32 dirty_off = offsetof(JitContext, sse_env_dirty);
        static_assert(dirty_off % 4 == 0 && dirty_off / 4 < 4096,
                      "LDR W unsigned offset");
        emit(arm64::ldr_w_uoff(16, REG_JIT_CTX, dirty_off / 4));
        const usize dirty_br = m_code_buf.size();
        emit(0);
        std::vector<ColdArmEntry> dirty_entries;
        dirty_entries.push_back(
            {dirty_br, [](i32 disp) { return arm64::cbnz_w(16, disp); }});
        defer_cold_arm(std::move(dirty_entries), [this]() {
            emit(arm64::mov_x(0, REG_CPU_STATE));
            emit_host_addr_imm64(16, static_cast<i64>(reinterpret_cast<uintptr_t>(
                &jit_sse_apply_rounding)));
            emit_helper_blr();
        }, /*semantic_helper=*/false);
        if (!sse_dirty_verify) {
            m_fp_class_installed = cls;
            return;
        }
    }
    // Intel SDM Vol. 1 10.2.3: MXCSR controls SSE independently of x87.
    // The math bridge certifies both the full MXCSR and SSE ownership, and
    // invalidates that certificate on x87/host-environment transitions.
    // A flag-neutral probe avoids publishing/reloading every GPR pin merely
    // to rediscover an unchanged environment. Null retains the helper path.
    constexpr u32 key_off = offsetof(JitContext, installed_sse_environment);
    constexpr u32 mxcsr_off = offsetof(CpuState, sse) + offsetof(SseState, mxcsr);
    static_assert(key_off % 8 == 0 && key_off / 8 < 4096);
    static_assert(mxcsr_off % 4 == 0 && mxcsr_off / 4 < 4096);
    static const bool short_key =
        switches::core_jit::jit_sse_key_short.enabled();
    usize no_key = static_cast<usize>(-1);
    if (short_key) {
        // The key pointer is never null (kNoInstalledSseKey), so no CBZ; the
        // MXCSR load issues alongside the pointer load instead of behind it.
        emit(arm64::ldr_x_uoff(17, REG_JIT_CTX, key_off / 8));
        emit(arm64::ldr_w_uoff(16, REG_CPU_STATE, mxcsr_off / 4));
        emit(arm64::ldr_x_uoff(17, 17, 0));
    } else {
        emit(arm64::ldr_x_uoff(16, REG_JIT_CTX, key_off / 8));
        no_key = m_code_buf.size();
        emit(0);
        emit(arm64::ldr_x_uoff(17, 16, 0));
        emit(arm64::ldr_w_uoff(16, REG_CPU_STATE, mxcsr_off / 4));
    }
    emit(arm64::eor_x(17, 17, 16));
    const usize not_installed = m_code_buf.size();
    emit(0);
    // The install runs only when the environment changed (or there is no
    // key), so it is out of line: otherwise every block entry would take a
    // branch over its ~22 words.
    std::vector<ColdArmEntry> entries;
    if (no_key != static_cast<usize>(-1)) {
        entries.push_back({no_key, [](i32 disp) { return arm64::cbz_x(16, disp); }});
    }
    entries.push_back(
        {not_installed, [](i32 disp) { return arm64::cbnz_x(17, disp); }});
    defer_cold_arm(std::move(entries), [this]() {
        emit(arm64::mov_x(0, REG_CPU_STATE));
        if (sse_dirty_verify) emit(arm64::mov_x(1, REG_JIT_CTX));
        emit_host_addr_imm64(16, static_cast<i64>(sse_dirty_verify
            ? reinterpret_cast<uintptr_t>(&jit_sse_dirty_verify)
            : reinterpret_cast<uintptr_t>(&jit_sse_apply_rounding)));
        emit_helper_blr();
    }, /*semantic_helper=*/false);
    m_fp_class_installed = cls;
}

// CLC and STC change CF through the overlay and leave the lazy record's KIND
// byte untouched, so a prediction about that byte survives them.
//
// classify_flag_effect() calls them Barrier, which is right for liveness -- they
// do write a flag -- but using it to drop the kind prediction as well is a
// coarser question answered with a finer instrument. The cost of the extra
// conservatism is large and specific: without a prediction, the next
// Jcc/SETcc/CMOVcc emits the generic lazy-condition walk, which tests the kind
// byte against every kind it can evaluate inline. Measured on the emission
// corpus, `ADD; CLC; JB` is then 154 ARM words against 47 for `ADD; JZ`: the
// same branch, three times the code, because one CLC sits in between.
//
// Correctness rests on two things, both verified rather than assumed:
//
//   1. The lowering (ops/arithmetic.cpp) writes rflags and cf_overlay and
//      never flag_op, so the predicted kind is still the byte that is there.
//   2. The predicted walk gates on the CF/OF overlay before its single arm,
//      exactly as the generic walk does, so a live overlay still reaches the
//      cond helper.
//
// CMC is deliberately not here. Its lowering calls a helper to read the
// current CF, and any helper BLR drops the prediction one branch earlier in
// this same function -- listing it would be dead code that reads as intent.
//
// The BT/BTS/BTR/BTC family qualifies for the same reason, checked the same
// way: every one of them writes CF through emit_bt_write_cf(), which stores
// cf_overlay and rflags and nothing else. BTS/BTR/BTC additionally modify the
// destination bit, which is not a flag.
//
// The rotate and shift families are not here, and that is not caution -- their
// lowerings call emit_set_lazy_flags(), so they do rewrite flag_op and a
// prediction cannot survive them.
//
// CMC is also not here. Its lowering calls a helper to read the current CF,
// and any helper BLR drops the prediction one branch earlier in
// compile_instruction() -- listing it would be dead code that reads as intent.
//
// A note on the memory forms of BT: their emitted code can reach a memory
// helper at run time on the cold path without this compile-time function
// having seen an emit_helper_blr(). That does not threaten correctness. The
// predicted walk keeps the runtime `CMP kind; B.NE helper` guard in front of
// its single arm, so a prediction that turns out stale costs a helper call and
// never a wrong answer. The risk of being wrong here is measured in
// instructions, not in semantics.
[[nodiscard]] bool JitCompiler::overlay_only_flag_writer(Opcode op) noexcept {
    if (op == Opcode::CLC || op == Opcode::STC) return true;
    // The 24 BT/BTS/BTR/BTC forms are contiguous in the opcode table.
    return op >= Opcode::BT_RM16_R16 && op <= Opcode::BTC_RM64_IMM8;
}

bool JitCompiler::compile_instruction(const DecodedInstruction& instr,
                                       u64 instr_rip, u64 next_rip,
                                       bool is_last) {
    m_diagnostic_instruction_rip = instr_rip;
    m_diagnostic_instruction_len = instr.length;
    m_vex_bridge_source_proven = false;
    m_last_insn_delegated = false;
    m_flags.lazy_kind_published = kLazyKindUnknown;
    m_flags.lazy_kind_publish_count = 0;
    m_flags.helper_blr_this_insn = false;
    m_flags.load_clobbered_nzcv = false;
    m_flags.semantic_helper_this_insn = false;
    // Forwarding is deliberately one-instruction wide.  Every lowering starts
    // invalid and must explicitly publish a write-through V0 result for the
    // immediately following instruction.
    m_xmm_v0_forward_in = m_xmm_v0_forward_out;
    m_xmm_v0_forward_out = 0xFF;
    m_xmm_v0_alias_in = m_xmm_v0_alias_out;
    m_xmm_v0_alias_out = 0xFF;
    m_x87_d0_forward_in = m_x87_d0_forward_out;
    m_x87_d0_forward_out = false;
    // compile_sse's VEX.128 bridge recursively presents a legacy-shaped
    // instruction to shared lowerings. Preserve the original encoding so the
    // PE32 legacy-only forwarding whitelist cannot consume or publish there.
    m_current_original_vex = instr.prefixes.vex;
    // The compiler only ever grows m_code_buf through emit(), one u32 per ARM
    // instruction, so this delta is the exact emitted-instruction count for
    // this x86 instruction. Reading vector::size() is cheaper than branching
    // on stats::enabled() first, and is observation-only either way.
    // ---- host rounding mode, per instruction CLASS -------------------------
    //
    // x87 arithmetic rounds per FCW.RC and SSE arithmetic per MXCSR.RC; those
    // are independent architectural fields and the host FPCR is one register,
    // so whichever was installed last silently governs the other class. That
    // gives wrong results in both directions: an x87 FLDCW that selects chop
    // would re-round the SSE arithmetic after it, and SSE arithmetic would
    // ignore MXCSR.RC.
    //
    // The interpreter installs the right mode at exec_fpu / exec_sse_arith
    // entry. The JIT's native lowerings emit bare ARM fadd/fdiv, so they need
    // the same guarantee -- but emitting a guard before every FP instruction
    // would put a call on the SSE hot path. Instead the class is tracked at
    // COMPILE time and a guard is emitted only where it actually changes:
    // once for the first FP instruction of a block (the host mode on entry is
    // unknown, since blocks are reached from many predecessors) and again at
    // each x87<->SSE transition. A run of same-class ops emits nothing.
    //
    // The helper itself memoises on the mode already installed, so the common
    // repeat execution is a load, a compare and a not-taken branch.
    //
    // An x87 move right before x87 arithmetic takes the arithmetic's install:
    // between the two the operand may live in D0 (m_x87_d0_forward_out).
    const bool leads_x87 = is_x87_move(instr.opcode) &&
        fp_rounding_class(m_next_opcode) == FpRoundingClass::X87;
    const FpRoundingClass fp_class =
        leads_x87 ? FpRoundingClass::X87 : fp_rounding_class(instr.opcode);
    if (fp_class != FpRoundingClass::None && fp_class != m_fp_class_installed) {
        emit_install_fp_rounding(fp_class);
        m_fp_class_installed = fp_class;
    }

    const usize stats_arm_before = m_code_buf.size();
    const bool compiled =
        compile_instruction_impl(instr, instr_rip, next_rip, is_last);

    // Anything that loads a control word changes the mode the NEXT op of that
    // class needs, so force the next FP instruction to re-install rather than
    // trusting the tracked class. (Those stencils install their own mode when
    // they execute, but the tracking cannot know which value they loaded.)
    if (writes_fp_control_word(instr.opcode)) {
        m_fp_class_installed = FpRoundingClass::None;
    }
    if (compiled) {
        // Lazy-record kind prediction (see m_flags.static_lazy_kind). A single
        // central publish this instruction is the new kind. A delegate or
        // any C++ helper may have rewritten the record; a flag writer that
        // did not go through a central publisher (or went through several)
        // is unknown; a flag-neutral instruction or a Jcc leaves it alone.
        if (m_last_insn_delegated || m_flags.helper_blr_this_insn) {
            m_flags.static_lazy_kind = kLazyKindUnknown;
        } else if (m_flags.lazy_kind_publish_count == 1) {
            m_flags.static_lazy_kind = m_flags.lazy_kind_published;
        } else if (m_flags.lazy_kind_publish_count > 1) {
            m_flags.static_lazy_kind = kLazyKindUnknown;
        } else if (classify_flag_effect(instr) != FlagEffect::Neutral &&
                   !is_jcc_opcode(instr.opcode) &&
                   !overlay_only_flag_writer(instr.opcode)) {
            m_flags.static_lazy_kind = kLazyKindUnknown;
        }
        if (!m_last_insn_delegated) {
            ++m_block_native_insns;
        }
        if (coverage::enabled()) {
            // Three-way, keyed by form. `Helper` is an instruction whose
            // architectural result is computed by jit_sse_op / jit_fpu_op and
            // friends: emitted ARM64 exists, but it is a call into the
            // interpreter's own semantics, so it is not a native lowering.
            const LowerKind kind =
                m_last_insn_delegated          ? LowerKind::Delegate
                : m_flags.semantic_helper_this_insn ? LowerKind::Helper
                                                    : LowerKind::Native;
            coverage::record_compiled(instr.opcode, form_key(instr),
                                      m_block_is_64bit, kind);
        }
        // ---- VITREO_JIT_STATS / VITREO_JIT_DISASM: emitted-ARM accounting ----
        if (stats::enabled()) {
            const u32 arm_words =
                static_cast<u32>(m_code_buf.size() - stats_arm_before);
            stats::record_insn(instr.opcode, m_block_is_64bit,
                               !m_last_insn_delegated, arm_words);
            u8 mem = 0;
            for (u8 i = 0; i < instr.operand_count; ++i) {
                if (is_memory_operand(instr.operands[i].type)) {
                    mem |= 1u;
                    if (i == 0) mem |= 2u;
                }
            }
            m_stats_insns.push_back(stats::InsnSite{
                instr_rip, static_cast<u32>(instr.opcode),
                static_cast<u32>(instr.length),
                static_cast<u32>(stats_arm_before), arm_words, mem,
                static_cast<u8>(m_last_insn_delegated ? 0u : 1u)});
        }
        // ---------------------------------------------------------------------
    }
    return compiled;
}

void JitCompiler::begin_instruction_flag_handoff() {
    // Carry the NZCV validity from the previous instruction into this one (the
    // Jcc reads m_flags.incoming_nzcv), then clear it so only a fusable compare
    // emitted below can re-arm it for the *next* instruction.
    m_flags.incoming_nzcv = m_flags.nzcv;
    m_flags.nzcv = NzcvState::None;
    m_flags.incoming_carry_source = m_flags.pending_carry_source;
    m_flags.pending_carry_source = CarrySource::Unknown;
    // Only the instruction immediately after a publisher may claim its
    // skipped flag store; anything further along may have clobbered the
    // operand registers.
    m_incoming_stub_store = m_pending_stub_store;
    m_pending_stub_store = PendingStubStore{};
    m_incoming_alu32_nz_result = m_pending_alu32_nz_result;
    m_pending_alu32_nz_result = 0xFF;
}

bool JitCompiler::compile_flag_dead_register_incdec(
        const DecodedInstruction& instr) {
    const auto& dst = instr.operands[0];
    const bool increment = instr.opcode <= Opcode::INC_RM64;
    const u8 width = operand_size(dst.type);
    const bool rex = instr.prefixes.has_rex();
    switch (width) {
    case 1: emit_load_gpr8(REG_SCRATCH0, dst.reg, rex); break;
    case 2: emit_load_gpr16(REG_SCRATCH0, dst.reg); break;
    case 4: emit_load_gpr32(REG_SCRATCH0, dst.reg); break;
    case 8: emit_load_gpr64(REG_SCRATCH0, dst.reg); break;
    default: return false;
    }
    if (width == 8) {
        emit(increment ? arm64::add_x_imm(REG_SCRATCH0, REG_SCRATCH0, 1)
                       : arm64::sub_x_imm(REG_SCRATCH0, REG_SCRATCH0, 1));
    } else {
        emit(increment ? arm64::add_w_imm(REG_SCRATCH0, REG_SCRATCH0, 1)
                       : arm64::sub_w_imm(REG_SCRATCH0, REG_SCRATCH0, 1));
    }
    switch (width) {
    case 1: emit_store_gpr8(REG_SCRATCH0, dst.reg, rex); break;
    case 2: emit_store_gpr16(REG_SCRATCH0, dst.reg); break;
    case 4: emit_store_gpr32(REG_SCRATCH0, dst.reg); break;
    case 8: emit_store_gpr64(REG_SCRATCH0, dst.reg); break;
    }
    return true;
}

void JitCompiler::note_native32_mov_flags(const DecodedInstruction& instr) {
    m_flags.pending_carry_source = m_flags.incoming_carry_source;
    // MOV is flag-neutral. Register MOVs emit only ldr/str/movz/movk.
    // Linear 32-bit MOV r, [mem] is a UXTW LDR (no SUBS). Non-linear
    // loads still clobber NZCV on the bounds check. MOV [mem], r
    // spills/fills when predecessor NZCV is live. LEA only ADDs an
    // EA, so NZCV from a prior CMP survives (`CMP; LEA; Jcc`).
    const bool lea = instr.opcode == Opcode::LEA_R32_M ||
                     instr.opcode == Opcode::LEA_R64_M;
    const bool reg_src = instr.operand_count > 1 &&
        !is_memory_operand(instr.operands[1].type);
    const bool linear_load = !m_block_is_64bit && m_cfg.linear_jit &&
        m_memory.is_linear() && instr.operand_count > 1 &&
        is_memory_operand(instr.operands[1].type);
    const bool mem_dst = instr.operand_count > 0 &&
        is_memory_operand(instr.operands[0].type);
    if (lea || reg_src || linear_load) {
        m_flags.nzcv = m_flags.incoming_nzcv;
    } else if (mem_dst) {
        // MOV [mem], r spills/fills NZCV when an earlier instruction's
        // flags are live (should_hold_nzcv). Keep the compile-time kind
        // so `CMP; MOV [mem], r; Jcc` fuses from the restored NZCV
        // (Intel SDM Vol. 2 MOV / Jcc).
        m_flags.nzcv = m_flags.incoming_nzcv;
    }
    // Otherwise this is a NON-LINEAR MOV r, [mem]: the two-region
    // bounds check in emit_guest_load32 is a pair of SUBS, and unlike
    // the store path it does not spill/fill NZCV. So NZCV really is
    // destroyed and m_flags.nzcv must stay None.
    //
    // So a load must not take the store arm above and claim that the flags
    // survive. The consumer that would believe it is ADC/SBB: `ADD eax,ecx;
    // MOV ecx,[ebp+0x10]; ADC esi,0` would take the "directly preceding ADD
    // leaves NZCV live" fast path in compile_arithmetic and do CSET CS on
    // whatever the bounds check left behind, silently dropping the carry
    // (InterpreterOracleContract.BattleNetOpenSslMulAddCarryWindow).
}

void JitCompiler::note_native32_arithmetic_carry_source(
        const DecodedInstruction& instr) {
    switch (instr.opcode) {
    case Opcode::ADD_RM32_R32:
    case Opcode::ADD_R32_RM32:
    case Opcode::ADD_RM32_IMM32:
    case Opcode::ADD_RM32_IMM8:
    case Opcode::ADD_EAX_IMM32:
        m_flags.pending_carry_source = CarrySource::Add32;
        break;
    case Opcode::ADC_R32_RM32:
    case Opcode::ADC_RM32_R32:
    case Opcode::ADC_RM32_IMM32:
    case Opcode::ADC_RM32_IMM8:
    case Opcode::ADC_EAX_IMM32:
        m_flags.pending_carry_source = CarrySource::Adc32;
        break;
    case Opcode::SUB_RM32_R32:
    case Opcode::SUB_R32_RM32:
    case Opcode::SUB_RM32_IMM32:
    case Opcode::SUB_RM32_IMM8:
    case Opcode::SUB_EAX_IMM32:
    case Opcode::CMP_RM32_R32:
    case Opcode::CMP_R32_RM32:
    case Opcode::CMP_RM32_IMM32:
    case Opcode::CMP_RM32_IMM8:
    case Opcode::CMP_EAX_IMM32:
        m_flags.pending_carry_source = CarrySource::Sub32;
        break;
    case Opcode::SBB_R32_RM32:
    case Opcode::SBB_RM32_R32:
    case Opcode::SBB_RM32_IMM32:
    case Opcode::SBB_RM32_IMM8:
    case Opcode::SBB_EAX_IMM32:
        m_flags.pending_carry_source = CarrySource::Sbb32;
        break;
    case Opcode::AND_RM32_R32:
    case Opcode::AND_R32_RM32:
    case Opcode::AND_RM32_IMM32:
    case Opcode::AND_RM32_IMM8:
    case Opcode::AND_EAX_IMM32:
    case Opcode::OR_RM32_R32:
    case Opcode::OR_R32_RM32:
    case Opcode::OR_RM32_IMM32:
    case Opcode::OR_RM32_IMM8:
    case Opcode::OR_EAX_IMM32:
    case Opcode::XOR_RM32_R32:
    case Opcode::XOR_R32_RM32:
    case Opcode::XOR_RM32_IMM32:
    case Opcode::XOR_RM32_IMM8:
    case Opcode::XOR_EAX_IMM32:
    case Opcode::TEST_RM32_R32:
    case Opcode::TEST_RM32_IMM32:
    case Opcode::TEST_EAX_IMM32:
        m_flags.pending_carry_source = CarrySource::Logic32;
        break;
    case Opcode::NOT_RM8:
    case Opcode::NOT_RM16:
    case Opcode::NOT_RM32:
    case Opcode::BSWAP_R32:
    case Opcode::BSWAP_R64:
    case Opcode::CLD:
    case Opcode::STD:
        m_flags.pending_carry_source = m_flags.incoming_carry_source;
        break;
    default:
        break;
    }
}

void JitCompiler::note_native32_sse_flags(const DecodedInstruction& instr) {
    // Intel SDM Vol. 2: packed/scalar SSE arith, moves, and shuffles
    // do not write EFLAGS. Only register-only NEON that is LDR/STR
    // plus a flag-neutral vector op may keep a prior CMP/SUB NZCV
    // (`SUB ecx,1; MINPS; JNZ`). ADDPS/MULSS/DIVPS spill/fill
    // around their Inf/NaN SUBS gates. COMISS writes EFLAGS.
    const bool writes_eflags =
        instr.opcode == Opcode::COMISS_XMM_XMMM32 ||
        instr.opcode == Opcode::UCOMISS_XMM_XMMM32 ||
        instr.opcode == Opcode::COMISD_XMM_XMMM64 ||
        instr.opcode == Opcode::UCOMISD_XMM_XMMM64 ||
        instr.opcode == Opcode::PTEST_XMM_XMMM128 ||
        instr.opcode == Opcode::PCMPISTRI_XMM_XMMM128_IMM8 ||
        instr.opcode == Opcode::PCMPISTRM_XMM_XMMM128_IMM8 ||
        instr.opcode == Opcode::PCMPESTRI_XMM_XMMM128_IMM8 ||
        instr.opcode == Opcode::PCMPESTRM_XMM_XMMM128_IMM8;
    bool any_mem = false;
    for (u8 oi = 0; oi < instr.operand_count; ++oi) {
        if (is_memory_operand(instr.operands[oi].type)) {
            any_mem = true;
            break;
        }
    }
    const bool host_nzcv_safe =
        instr.opcode == Opcode::MINPS_XMM_XMMM128 ||
        instr.opcode == Opcode::MAXPS_XMM_XMMM128 ||
        instr.opcode == Opcode::MINPD_XMM_XMMM128 ||
        instr.opcode == Opcode::MAXPD_XMM_XMMM128 ||
        instr.opcode == Opcode::ANDPS_XMM_XMMM128 ||
        instr.opcode == Opcode::ORPS_XMM_XMMM128 ||
        instr.opcode == Opcode::XORPS_XMM_XMMM128 ||
        instr.opcode == Opcode::ANDNPS_XMM_XMMM128 ||
        instr.opcode == Opcode::ANDPD_XMM_XMMM128 ||
        instr.opcode == Opcode::ORPD_XMM_XMMM128 ||
        instr.opcode == Opcode::XORPD_XMM_XMMM128 ||
        instr.opcode == Opcode::ANDNPD_XMM_XMMM128 ||
        instr.opcode == Opcode::MOVAPS_XMM_XMMM128 ||
        instr.opcode == Opcode::MOVAPS_XMMM128_XMM ||
        instr.opcode == Opcode::MOVSS_XMM_XMMM32 ||
        instr.opcode == Opcode::MOVSS_XMMM32_XMM ||
        instr.opcode == Opcode::MOVSD_XMM_XMMM64 ||
        instr.opcode == Opcode::MOVSD_XMMM64_XMM ||
        instr.opcode == Opcode::SHUFPS_XMM_XMMM128_IMM8 ||
        instr.opcode == Opcode::SHUFPD_XMM_XMMM128_IMM8 ||
        instr.opcode == Opcode::ADDSS_XMM_XMMM32 ||
        instr.opcode == Opcode::ADDSD_XMM_XMMM64 ||
        instr.opcode == Opcode::SUBSS_XMM_XMMM32 ||
        instr.opcode == Opcode::SUBSD_XMM_XMMM64 ||
        instr.opcode == Opcode::MULSS_XMM_XMMM32 ||
        instr.opcode == Opcode::MULSD_XMM_XMMM64 ||
        instr.opcode == Opcode::DIVSS_XMM_XMMM32 ||
        instr.opcode == Opcode::DIVSD_XMM_XMMM64 ||
        instr.opcode == Opcode::ADDPS_XMM_XMMM128 ||
        instr.opcode == Opcode::ADDPD_XMM_XMMM128 ||
        instr.opcode == Opcode::SUBPS_XMM_XMMM128 ||
        instr.opcode == Opcode::SUBPD_XMM_XMMM128 ||
        instr.opcode == Opcode::MULPS_XMM_XMMM128 ||
        instr.opcode == Opcode::MULPD_XMM_XMMM128 ||
        instr.opcode == Opcode::DIVPS_XMM_XMMM128 ||
        instr.opcode == Opcode::DIVPD_XMM_XMMM128;
    if (!writes_eflags) {
        m_flags.pending_carry_source = m_flags.incoming_carry_source;
        const bool dest_mem = instr.operand_count > 0 &&
            is_memory_operand(instr.operands[0].type);
        const bool linear_mem = any_mem && !m_block_is_64bit &&
            m_cfg.linear_jit && m_memory.is_linear();
        // Register-only and linear loads emit no SUBS. 32-bit
        // stores (emit_guest_store32) and 128-bit MOVAPS/MOVUPS
        // stores spill/fill when NZCV is live.
        if (host_nzcv_safe &&
            ((!any_mem) ||
             (linear_mem && !dest_mem) ||
             (dest_mem && should_hold_nzcv()))) {
            m_flags.nzcv = m_flags.incoming_nzcv;
        }
    }
}

bool JitCompiler::compile_native32(const DecodedInstruction& instr,
                                   u64 instr_rip, u64 next_rip,
                                   bool is_last, bool disable_fpu_ops) {
    if (compile_mov(instr, instr_rip, next_rip, is_last)) {
        note_native32_mov_flags(instr);
        return true;
    }
    if (compile_arithmetic(instr, instr_rip, next_rip, is_last)) {
        note_native32_arithmetic_carry_source(instr);
        return true;
    }
    if (compile_shifts(instr, instr_rip, next_rip, is_last)) return true;
    if (compile_mul_div(instr, instr_rip, next_rip, is_last)) {
        if (instr.opcode == Opcode::MUL_RM32
            || instr.opcode == Opcode::MUL_RM16
            || instr.opcode == Opcode::MUL_RM8) {
            m_flags.pending_carry_source = CarrySource::Mul32;
        }
        return true;
    }
    if (compile_control(instr, instr_rip, next_rip, is_last)) return true;
    if (compile_stack(instr, instr_rip, next_rip, is_last)) {
        // Intel SDM Vol. 2 PUSH/POP: EFLAGS unchanged. Carry a live
        // CMP/TEST NZCV so `CMP; POP; Jcc` fuses from the compare
        // (hash-table end-iterator checks) instead of a helper that
        // can see stale lazy flags. PUSH stores spill/fill when NZCV
        // is live; linear POP is a flag-neutral LDR.
        if (m_flags.incoming_nzcv != NzcvState::None) {
            m_flags.nzcv = m_flags.incoming_nzcv;
        }
        return true;
    }
    if (compile_memory_ops(instr, instr_rip, next_rip, is_last)) {
        // Intel SDM Vol. 2 XCHG: operands swap; EFLAGS unchanged.
        switch (instr.opcode) {
        case Opcode::XCHG_EAX_R32:
        case Opcode::XCHG_RM16_R16:
        case Opcode::XCHG_RM32_R32:
        case Opcode::XCHG_RM64_R64:
            if (m_flags.incoming_nzcv != NzcvState::None) {
                m_flags.nzcv = m_flags.incoming_nzcv;
            }
            break;
        default:
            break;
        }
        return true;
    }
    if (compile_string_ops(instr, instr_rip, next_rip, is_last)) return true;
    if (!disable_fpu_ops && compile_fpu(instr, instr_rip, next_rip, is_last)) {
        // Intel SDM Vol. 2 FLD/FST/FSTP: EFLAGS unchanged. Native
        // paths spill/fill around their Inf/NaN SUBS gates.
        switch (instr.opcode) {
        case Opcode::FLD_M32:
        case Opcode::FST_M32:
        case Opcode::FSTP_M32:
            m_flags.nzcv = m_flags.incoming_nzcv;
            break;
        default:
            break;
        }
        return true;
    }
    // Native MMX packed ops before compile_sse: SSE still has helper
    // cases for PAND/POR/PXOR/PADDQ/PUNPCK* MM that would otherwise win.
    if (compile_mmx(instr, instr_rip, next_rip, is_last)) {
        return true;
    }
    if (compile_sse(instr, instr_rip, next_rip, is_last)) {
        note_native32_sse_flags(instr);
        return true;
    }
    return false;
}

bool JitCompiler::compile_native64(const DecodedInstruction& instr,
                                   u64 instr_rip, u64 next_rip,
                                   bool is_last, bool disable_fpu_ops) {
    bool has_implicit_memory_operand = false;
    // String ops decode with ZERO operands -- their memory access is
    // implicit through RSI/RDI -- so the loop above misses them while
    // compile_string_ops still emits guest loads and stores. An access
    // violation inside one would then be raised at whatever RIP the
    // previous memory-operand instruction left behind, because
    // jit_raise_access_violation deliberately does not set RIP (it assumes
    // the caller already did). SEH/VEH would dispatch with the wrong
    // ExceptionAddress and the wrong resume point.
    switch (instr.opcode) {
    case Opcode::MOVSB: case Opcode::MOVSW:
    case Opcode::MOVSD_STR: case Opcode::MOVSQ:
    case Opcode::STOSB: case Opcode::STOSW:
    case Opcode::STOSD: case Opcode::STOSQ:
    case Opcode::LODSB: case Opcode::LODSW:
    case Opcode::LODSD: case Opcode::LODSQ:
    case Opcode::SCASB: case Opcode::SCASW:
    case Opcode::SCASD: case Opcode::SCASQ:
    case Opcode::CMPSB: case Opcode::CMPSW:
    case Opcode::CMPSD_STR: case Opcode::CMPSQ:
        has_implicit_memory_operand = true;
        break;
    default:
        break;
    }
    // Explicit native memory operands recover signal faults from the
    // host-PC map, while their checked-helper tails publish RIP only when
    // the cold path is taken. String operations remain helper-oriented and
    // retain their instruction-entry publication.
    if (has_implicit_memory_operand) {
        emit_update_rip(instr_rip);
    }
    if (!rotate_memory_immediate_delegated(instr) &&
        compile_64bit(instr, instr_rip, next_rip, is_last)) {
        // Flag-neutral instructions must hand the predecessor's NZCV
        // kind on to the next one, or a Jcc one instruction away from
        // its CMP falls off fused_arm_cond and pays the ~230-instruction
        // emit_eval_lazy_condition walk instead of one B.cond.
        //
        // The 32-bit path does the same (note_native32_mov_flags). Intel SDM
        // Vol. 2: MOV and LEA both list "Flags Affected: None".
        if (instr.opcode == Opcode::LEA_R64_M ||
            instr.opcode == Opcode::LEA_R32_M ||
            mov64_preserves_host_nzcv(instr) ||
            (mov64_load_is_flag_neutral(instr) &&
             !m_flags.load_clobbered_nzcv &&
             !m_flags.helper_blr_this_insn &&
             m_cfg.linear64 && m_linear_base_pinned)) {
            m_flags.nzcv = m_flags.incoming_nzcv;
        }
        // The lazy record outlives the host PSTATE, so the carry source
        // forwards across a wider set of instructions than NZCV does.
        // Without this the source dies at the first flag-neutral
        // instruction that happens to clobber NZCV, and the consumer pays
        // the eight-way FlagOp dispatch with a perfectly good answer
        // already named.
        if (carry_source_transparent(instr)) {
            m_flags.pending_carry_source = m_flags.incoming_carry_source;
        }
        return true;
    }
    // SSE/SSE2 lowerings live in compile_sse. emit_compute_ea forwards to
    // emit_compute_ea64 in long mode, so the same lowerings are safe here
    // (MOVD/MOVQ/PUNPCKLDQ/ADDSD/MULSD and the others).
    if (compile_mmx(instr, instr_rip, next_rip, is_last)) {
        return true;
    }
    if (compile_sse(instr, instr_rip, next_rip, is_last)) {
        if (instr.opcode == Opcode::CRC32_R32_RM8
            || instr.opcode == Opcode::CRC32_R64_RM8
            || instr.opcode == Opcode::CRC32_R32_RM16
            || instr.opcode == Opcode::CRC32_R32_RM32
            || instr.opcode == Opcode::CRC32_R64_RM64) {
            m_flags.pending_carry_source = m_flags.incoming_carry_source;
            if (instr.operand_count < 2
                || !is_memory_operand(instr.operands[1].type)) {
                m_flags.nzcv = m_flags.incoming_nzcv;
            }
        }
        return true;
    }
    // 32-bit BT/BSF/SETcc/CMOV lowerings in compile_memory_ops are valid in
    // long mode too (destinations are zero-extended 32-bit writes). Their
    // EA path forwards to emit_compute_ea64.
    if (compile_memory_ops(instr, instr_rip, next_rip, is_last)) {
        return true;
    }
    // x87 in long mode. The x87 register file is the stack, not the GPRs,
    // so none of the REX / upper-half / 32-bit-register concerns that make
    // the other 32-bit lowerings unsafe here apply. The one thing that IS
    // different is the effective address -- RIP-relative operands, R8-R15
    // bases, full 64-bit displacements -- and emit_compute_ea already
    // forwards to emit_compute_ea64 in long mode.
    //
    // Without this call every x87 instruction in a 64-bit block would go to
    // the interpreter delegate. Validated by tests/oracle/test_oracle_x87_64.cpp,
    // which exercises loads/stores/arith through a 64-bit base, the
    // integer-operand family, the control/status word, and the compares.
    if (!disable_fpu_ops
        && compile_fpu(instr, instr_rip, next_rip, is_last)) {
        return true;
    }
    return false;
}

void JitCompiler::emit_delegate_rip_divergence_exit(u64 next_rip) {
    u32 rip_off = rip_offset();
    if (m_block_is_64bit) {
        // 64-bit guests need a full u64 compare -- RIP may be in the
        // upper canonical range (the default x64 image base is 0x140000000).
        emit(arm64::ldr_x_uoff(REG_SCRATCH0, REG_CPU_STATE, rip_off >> 3));
        u32 nlo = static_cast<u32>(next_rip);
        u32 nhi = static_cast<u32>(next_rip >> 32);
        emit_mov_imm32(REG_SCRATCH1, nlo);
        if (nhi != 0) {
            emit_mov_imm32(REG_SCRATCH2, nhi);
            // ORR X1, X1, X2, LSL #32
            emit(0xAA000000u
                 | (static_cast<u32>(REG_SCRATCH2) << 16)
                 | (32u << 10)
                 | (static_cast<u32>(REG_SCRATCH1) << 5)
                 | static_cast<u32>(REG_SCRATCH1));
        }
        emit(arm64::subs_x(31, REG_SCRATCH0, REG_SCRATCH1));
    } else {
        emit(arm64::ldr_w_uoff(REG_SCRATCH0, REG_CPU_STATE, rip_off >> 2));
        emit_mov_imm32(REG_SCRATCH1, static_cast<u32>(next_rip));
        emit(arm64::subs_w(31, REG_SCRATCH0, REG_SCRATCH1));
    }
    u32 b_eq_idx = static_cast<u32>(m_code_buf.size());
    emit(0);  // placeholder B.EQ skip_exit
    u32 ji_off = jit_iters_offset();
    emit(arm64::str_w_uoff(REG_LOOP_CTR, REG_CPU_STATE, ji_off >> 2));
    emit_epilogue(JitExecResult::Continue);
    u32 after = static_cast<u32>(m_code_buf.size());
    i32 disp = static_cast<i32>((after - b_eq_idx) * 4);
    m_code_buf[b_eq_idx] = arm64::b_cond(arm64::EQ, disp);
}

bool JitCompiler::compile_interpreter_delegate(const DecodedInstruction& instr,
                                               u64 instr_rip, u64 next_rip,
                                               bool is_last) {
    // No native stencil claimed this opcode. Emit a generic delegate that
    // calls the interpreter for exactly one instruction. The helper sets
    // cpu->rip = instr_rip, materialises any pending lazy flags (so the
    // interpreter sees canonical eflags), decodes & executes one
    // instruction via Interpreter::step(), and advances cpu->rip.
    // After return, cpu->rip == next_rip (for non-control-flow ops) and
    // lazy-flag state is clean (FlagOp::None) -- so subsequent JIT code in
    // this block can safely read GPR/XMM/flags from CpuState.
    //
    // Note: control-flow ops (Jcc, JMP, RET, CALL) must not reach this
    // path -- they all have native stencils. Delegated ops are pure-data
    // instructions (SIMD, string, BCD, rare arithmetic), whose rip advance
    // matches compile-time next_rip exactly.
    //
    // NOT a function-local static. Caching this latches whatever the
    // environment held at the FIRST delegate decision in the process, which
    // in a shared-process gtest binary is set by whichever test ran first.
    // check_native_parity relies on VITREO_JIT_NO_DELEGATE taking effect
    // per-test; with a cached read all 282 of those call sites silently
    // degrade to ordinary parity tests that a delegate satisfies. Compile
    // time only -- never on an executed path.
    const bool disable_delegate =
        switches::core_jit::jit_no_delegate.read_now();
    if (disable_delegate) {
        return false;
    }

    // A VITREO_JIT_CALL_CONT_INLINE segment takes no delegate: it exits to
    // the dispatcher here.
    if (m_in_cont_segment) return false;

    // Everything below this point is the delegate path: no native lowering
    // claimed this opcode. Recorded by the compile_instruction wrapper.
    m_last_insn_delegated = true;

    // Delegate one instruction to the interpreter: pass its pre-decoded
    // DecodedInstruction so the interpreter skips fetch and decode, which
    // would otherwise dominate the cost. The record is written
    // behind the block's own code (write_delegate_records), so it lives
    // exactly as long as the code that reads it, whatever becomes of the
    // cache entry or of the block's decoded array.
    emit(arm64::mov_x(0, REG_CPU_STATE));
    emit(arm64::ldr_x_uoff(1, REG_JIT_CTX, JIT_CTX_OFF_MEMORY >> 3));
    if (image_emit_thread() &&
        switches::core_jit::jit_image_step_delegate.read_now()) {
        // A translation image is shared by every process, so it cannot bake
        // this process's decoded array: the delegate decodes at the RIP from
        // guest memory instead (jit_interpret_step, same semantics, one
        // decode per execution). An image block's bytes are the image's, so
        // the decode is the one this block was compiled from.
        emit_mov_imm64(2, static_cast<i64>(instr_rip));
        emit(arm64::ldr_x_uoff(16, REG_JIT_CTX, JIT_CTX_OFF_INTERP_STEP >> 3));
    } else {
        // X2 = the record ; X3 = instr_rip (full u64).
        m_has_predecoded_delegate = true;
        note_delegate_site(instr);
        emit(kDelegateRecordLoad);
        emit_mov_imm64(3, static_cast<i64>(instr_rip));
        emit(arm64::ldr_x_uoff(16, REG_JIT_CTX,
                                JIT_CTX_OFF_INTERP_DECODED >> 3));
    }
    emit_helper_blr();  // BLR X16
    emit_exit_if_pending_raise();

    switch (instr.opcode) {
        case Opcode::JMP_PTR16_16:
        case Opcode::JMP_PTR16_32:
        case Opcode::JMP_M16_16:
        case Opcode::JMP_M16_32:
        case Opcode::JMP_M16_64:
        case Opcode::CALL_PTR16_16:
        case Opcode::CALL_PTR16_32:
        case Opcode::CALL_M16_16:
        case Opcode::CALL_M16_32:
        case Opcode::CALL_M16_64:
        case Opcode::RET_FAR:
        case Opcode::RET_FAR_IMM16:
        case Opcode::IRET:
        case Opcode::IRETD:
        case Opcode::IRETQ:
        // POPF (like IRET) can set EFLAGS.TF; the dispatcher must see it
        // before the next instruction runs (trap_flag_probe).
        case Opcode::POPF:
        case Opcode::POPFQ:
            // Even a far branch to next_rip can change decoding mode.
            emit(arm64::str_w_uoff(REG_LOOP_CTR, REG_CPU_STATE,
                                   jit_iters_offset() >> 2));
            emit_epilogue(JitExecResult::Continue);
            return true;
        default:
            break;
    }

    // Post-delegate rip-divergence check.  Most delegated opcodes leave
    // cpu->rip == next_rip (compile-time fall-through). But some (LOOP,
    // JCXZ/JECXZ, INTO, BOUND, plus future control-flow ops without a
    // native stencil) write a different rip.  In that case the JIT block
    // must exit immediately; otherwise it would keep running at the
    // compile-time next_rip and silently skip the branch.
    emit_delegate_rip_divergence_exit(next_rip);

    if (is_last) {
        u32 ji_off = jit_iters_offset();
        emit(arm64::str_w_uoff(REG_LOOP_CTR, REG_CPU_STATE, ji_off >> 2));
        emit_update_rip(next_rip);
        emit_epilogue(JitExecResult::Continue);
    }
    return true;
}

bool JitCompiler::compile_instruction_impl(const DecodedInstruction& instr,
                                            u64 instr_rip, u64 next_rip,
                                            bool is_last) {
    begin_instruction_flag_handoff();

    // INT_1 (F1, ICEBP) belongs with the others: Intel SDM Vol. 2 INT n/INTO/
    // INT3/INT1 -- it raises #DB directly rather than through the IDT, which
    // exec_int_ops models and no lowering here does. Without it the JIT would
    // run the instruction as a no-op and continue, while the interpreter traps.
    if (instr.opcode == Opcode::HLT || instr.opcode == Opcode::SYSCALL ||
        instr.opcode == Opcode::SYSENTER || instr.opcode == Opcode::SYSEXIT ||
        instr.opcode == Opcode::INT_IMM8 || instr.opcode == Opcode::INTO ||
        instr.opcode == Opcode::INT_1) {
        return false;
    }

    if (instr.prefixes.lock) {
        // Native LOCK helpers (INC/DEC/XADD/CMPXCHG/OR/AND). On miss, skip
        // non-atomic native stencils and use the interpreter delegate below so
        // mid-block LOCK OR/AND (atomic flag words and work-queue sets) stay
        // atomic instead of truncating the JIT block -- Intel SDM Vol. 2 LOCK.
        if (compile_locked(instr, instr_rip, next_rip, is_last)) {
            return true;
        }
    } else {
    // ROL/ROR of a memory operand by an immediate above one writes OF by the
    // by-CL rule on real hardware (rotate_flags.hpp). The interpreter
    // delegate runs those forms. The stencil lowerings can write that OF
    // (emit_rotate_of_overlay_w; JitParity64Test.RotateMemoryByImmediate*
    // match the interpreter), but with them a packed executable's unpacker can
    // end the process at start with exit code 0xdeadc0de. The cause of that
    // divergence is not known, so these forms stay delegated.
    const bool has_native = has_stencil(instr.opcode) &&
                            !rotate_memory_immediate_delegated(instr);

    const bool disable_fpu_ops = jit_fpu_ops_disabled();

    // A register INC/DEC whose flags die at the next non-faulting full writer
    // needs only the value update. Use the normal width-aware register helpers
    // so AH/REX byte selection, partial writes, and x64 zero-extension retain
    // their usual contract. The liveness proof never crosses an observer or
    // fault and never marks a memory/LOCK form (Intel SDM Vol. 2A INC/DEC).
    if (m_omit_lazy_current &&
        instr.operand_count == 1 && is_register_operand(instr.operands[0].type) &&
        instr.opcode >= Opcode::INC_R16 && instr.opcode <= Opcode::DEC_RM64) {
        return compile_flag_dead_register_incdec(instr);
    }

    // In 64-bit (long) mode, every native stencil is unsafe -- they all
    // assume 32-bit x86 guest register semantics (no REX, no upper-half
    // GPRs, 32-bit RIP advance). Route every instruction through the
    // universal interpreter-delegate path below. This preserves correctness
    // 100% (the interpreter is the source of truth for x64 semantics) and
    // still gains block-level dispatch amortization vs. the interpreter's
    // per-insn main loop.
    if (!m_block_is_64bit && has_native) {
        if (compile_native32(instr, instr_rip, next_rip, is_last,
                             disable_fpu_ops)) {
            return true;
        }
    }

    // MMX (MOVD/MOVQ/PMULUDQ/PSRLQ/PSLLQ) has no stencil, so has_native is
    // false for it and the block above is skipped -- call compile_mmx directly.
    // A decompressor in a 32-bit installer runs these in its hot loop, so
    // these ops must be JIT'd in 32-bit mode, not just 64-bit.
    if (!m_block_is_64bit
        && compile_mmx(instr, instr_rip, next_rip, is_last)) {
        return true;
    }

    // 64-bit native codegen for hot REX.W opcodes (MOV/ALU/LEA/PUSH/POP/...).
    // Falls through to the delegate fallback below for any opcode not yet
    // covered, so correctness is preserved.
    if (m_block_is_64bit) {
        if (compile_native64(instr, instr_rip, next_rip, is_last,
                             disable_fpu_ops)) {
            return true;
        }
    }
    }  // !instr.prefixes.lock -- native (non-LOCK) stencils only

    // Intel SDM Vol. 2 UD2: raise #UD at the UD2 address and change no
    // architectural register or flag.  Guarded-terminal trace widening can
    // retain many such cold islands in one hot block; delegating each one
    // retains the full decoded IR and emits a large interpreter call body.
    // Publish the site-specific fault RIP here and share the cold exception
    // body across the block.  The constructor-captured opt-in is also part of
    // JitCompileMemo::CompiledKey, so process-wide memo reuse cannot alias the two encodings.
    if (m_block_is_64bit && instr.opcode == Opcode::UD2 &&
        m_cfg.native_ud2_enabled) {
        m_cold_ud2_exits.push_back(ColdUd2Exit{m_code_buf.size(), instr_rip});
        emit(0);  // B .cold_ud2 -- patched after the block body
        m_native_ud2_linear_unreachable = true;
        return true;
    }

    return compile_interpreter_delegate(instr, instr_rip, next_rip, is_last);
}

} // namespace vitreo::cpu::jit
