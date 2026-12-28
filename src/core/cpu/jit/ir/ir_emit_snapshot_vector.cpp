// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file ir_emit_snapshot_vector.cpp
/// @brief Snapshot emitter: XMM homes and the vector (SSE) lowerings.
///
/// Every lowering computes the value the interpreter computes, exceptions
/// flags included, with the same ARM operations the stencil tier uses
/// (ops/sse_*.cpp). The registers come from `ir_plan_vectors`; a result
/// register may be either operand's, so a lowering reads both operands before
/// its first partial write of the result. V2, V3, V4, X3 and X4 are scratch.
///
/// The FP lowerings assume FPCR.AH (math::sse_alternate_nan_handling), which
/// the frontend requires before it builds any of them: NaN selection, the sign
/// of the default NaN and MIN/MAX are then x86's. AH comes with NEP here, which
/// keeps a scalar result's upper lanes from the first operand -- or, for a
/// one-operand instruction, from the destination register.

#include "ir_emit_snapshot_state.hpp"
#include "../ops/sse_shuffle_plan.hpp"
#include "core/math/host_fenv.hpp"

#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstdlib>

namespace vitreo::cpu::jit {

namespace {

constexpr u8 kHomeBase = 16;
constexpr u8 kHomes = 15;

/// The lowering may call a helper on its hot path, or read CpuState's XMMs.
bool may_call_helper(const ir::Inst& in) noexcept {
    if (ir::is_vector_op(in.op)) return false;
    switch (in.op) {
    case ir::Op::Const: case ir::Op::GprRead: case ir::Op::GprWrite:
    case ir::Op::Lea: case ir::Op::Trunc: case ir::Op::Zext: case ir::Op::Sext:
    case ir::Op::SegBase: case ir::Op::CtxLoad:
    case ir::Op::Add: case ir::Op::Sub: case ir::Op::And: case ir::Op::Or:
    case ir::Op::Xor: case ir::Op::Not: case ir::Op::Neg:
    case ir::Op::Shl: case ir::Op::Shr: case ir::Op::Sar:
    case ir::Op::Rol: case ir::Op::Ror: case ir::Op::Mul: case ir::Op::SMulH:
    case ir::Op::UMulH: case ir::Op::Clz: case ir::Op::Ctz:
    case ir::Op::Popcnt: case ir::Op::Bswap:
    case ir::Op::SetCf: case ir::Op::SetOf:
    case ir::Op::AddCarry: case ir::Op::SubBorrow:
    case ir::Op::Select: case ir::Op::FlagsIn: case ir::Op::Join:
    case ir::Op::Load: case ir::Op::Store:   // helpers only in cold stubs
    case ir::Op::Jcc:   // the homes are stored in front of it, or it does so itself
        return false;
    case ir::Op::DefFlags:
        return ir_is_cf_merge(in);
    default:
        return true;
    }
}

/// Condition readers: their one possible helper call goes through
/// `ir_snap_xmm_lazy_condition`, which looks after the homes itself.
bool reads_condition(const ir::Inst& in) noexcept {
    return in.op == ir::Op::EvalCc || in.op == ir::Op::CondExit;
}

[[noreturn]] void homes_violation(const char* what) {
    std::fprintf(stderr, "[vitreo] FATAL: IR XMM homes: %s\n", what);
    std::abort();
}

constexpr u32 movi_v4s(u8 d, u8 imm) noexcept {   // MOVI Vd.4S, #imm8
    return 0x4F000400u | (static_cast<u32>(imm >> 5) << 16) |
           (static_cast<u32>(imm & 31) << 5) | d;
}
constexpr u32 uqxtn_2s_2d(u8 d, u8 n) noexcept {   // UQXTN Vd.2S, Vn.2D
    return 0x2EA14800u | (static_cast<u32>(n) << 5) | d;
}
constexpr u32 scvtf_2d(u8 d, u8 n) noexcept {   // SCVTF Vd.2D, Vn.2D
    return 0x4E61D800u | (static_cast<u32>(n) << 5) | d;
}
constexpr u32 mov_v8b(u8 d, u8 n) noexcept {   // MOV Vd.8B, Vn.8B: zeroes 127:64
    return arm64::mov_v16b(d, n) & ~(1u << 30);
}
/// USRA Vd.T, Vn.T, #shift: Vd += Vn >> shift, per element.
constexpr u32 usra_v(u8 d, u8 n, u32 shift, arm64::VSize sz) noexcept {
    return arm64::ushr_v_imm(d, n, shift, sz) | 0x1000u;
}
constexpr u32 orr_w_imm(u8 d, u8 n, u64 bitmask) noexcept {
    return 0x32000000u | (arm64::logical_imm("orr_w_imm", bitmask, 32) << 10) |
           (static_cast<u32>(n) << 5) | d;
}
constexpr u32 csinc_w(u8 d, u8 n, u8 m, arm64::Cond cc) noexcept {
    return 0x1A800400u | (static_cast<u32>(m) << 16) |
           (static_cast<u32>(cc) << 12) | (static_cast<u32>(n) << 5) | d;
}

}  // namespace

// ---- XMM homes --------------------------------------------------------------

void JitCompiler::ir_snap_xmm_begin_block(IrSnapshotEmitState& s,
                                          const BasicBlock& block) {
    m_xmm_cache = 0;
    s.xmm_homes_persist = s.ir_block.is_64bit && m_cfg.xmm_cache &&
        m_cfg.linear64 && m_cfg.linear64_hw_protect && m_linear_base_pinned &&
        !m_store_ring_stores &&
        m_insn_pos_count + block.instruction_count <= kMaxInsnArmPos;
}

void JitCompiler::ir_snap_xmm_store(IrSnapshotEmitState& s, u16 mask) {
    mask = static_cast<u16>(mask & s.xmm_dirty);
    emit_xmm_dse_flush(mask);
    s.xmm_dirty = static_cast<u16>(s.xmm_dirty & ~mask);
}

/// Load the homes in @p mask from CpuState, where their registers are current.
void JitCompiler::ir_snap_xmm_load(IrSnapshotEmitState& s, u16 mask) {
    if ((s.xmm_dirty & mask) != 0) homes_violation("a dirty register was reloaded");
    for (u8 n = 0; n < kHomes; ++n) {
        if ((mask & (1u << n)) == 0) continue;
        const u32 slot = xmm_u64_off(n, 0) >> 4;
        const u8 v = static_cast<u8>(kHomeBase + n);
        if (n + 1 < kHomes && (mask & (2u << n)) != 0 && slot < 64) {
            emit(arm64::ldp_q_off(v, static_cast<u8>(v + 1), REG_CPU_STATE, slot));
            ++n;
            continue;
        }
        emit(arm64::ldr_q_uoff(v, REG_CPU_STATE, slot));
    }
    s.xmm_live = static_cast<u16>(s.xmm_live | mask);
    m_xmm_cache = s.xmm_live;
}

/// Load what the loop keeps in its homes (IrSnapshotEmitState::SelfLoop). Not in
/// a loop that drops them on every iteration, to a helper: it would only load
/// them once more.
void JitCompiler::ir_snap_xmm_begin_loop(IrSnapshotEmitState& s) {
    if (!s.xmm_homes_persist) return;
    u16 used = 0, written = 0;
    for (const ir::Inst& in : s.ir_block.insts) {
        if (may_call_helper(in) && !reads_condition(in) && !ir::is_terminator(in.op)) return;
        if (in.op != ir::Op::XmmRead && in.op != ir::Op::XmmWrite) continue;
        const u8 n = in.operands[0].reg_index;
        if (n >= kHomes) continue;
        used = static_cast<u16>(used | (1u << n));
        if (in.op == ir::Op::XmmWrite) written = static_cast<u16>(written | (1u << n));
    }
    if (used == 0) return;
    ir_snap_xmm_load(s, used);
    s.xmm_dirty = written;
    s.loop.xmm = used;
    s.loop.written = written;
}

void JitCompiler::ir_snap_xmm_drop(IrSnapshotEmitState& s) {
    if (s.xmm_dirty != 0) homes_violation("a dirty register was dropped");
    s.xmm_live = 0;
    m_xmm_cache = 0;
}

void JitCompiler::ir_snap_xmm_begin_instruction(IrSnapshotEmitState& s,
                                                usize first_op, u64 rip,
                                                u32 recorded) {
    if (s.xmm_live != 0) {
        bool faults = false, calls = false, leaves = false;
        for (usize i = first_op; i < s.op_count &&
             s.ir_block.insts[i].guest_rip == rip; ++i) {
            const ir::Inst& in = s.ir_block.insts[i];
            faults |= in.may_fault;
            calls |= may_call_helper(in);
            leaves |= ir::is_terminator(in.op);
        }
        // The loop's own branch keeps them; its other edge stores them.
        if (leaves && s.loop.active) leaves = false;
        // The fault descriptor is one per instruction: it cannot say that the
        // homes were current for one of its accesses and gone for the next.
        if (leaves || (faults && calls)) ir_snap_xmm_store(s, s.xmm_dirty);
        if (leaves) ir_snap_xmm_drop(s);
    }
    if (recorded < kMaxInsnArmPos)
        m_insn_flag_recovery[recorded].xmm_in_v = s.xmm_dirty;
}

JitCompiler::IrXmmAccessMark JitCompiler::ir_snap_xmm_before_op(
        IrSnapshotEmitState& s, const IrSnapshotOp& o) {
    m_vregs_clobbered = false;
    if (may_call_helper(o.in) && !reads_condition(o.in))
        ir_snap_xmm_store(s, s.xmm_dirty);
    return {m_cold_mem_stubs.size(), m_cold_align_checks.size(),
            m_deferred_cold_arms.size(), m_field.arms.size()};
}

void JitCompiler::ir_snap_xmm_after_op(IrSnapshotEmitState& s,
                                       const IrSnapshotOp& o,
                                       const IrXmmAccessMark& mark) {
    if (s.xmm_dirty != 0) {
        // The stubs reload every live home after their helper, and a raise
        // leaves with CpuState: they store the homes first.
        for (usize i = mark.stubs; i < m_cold_mem_stubs.size(); ++i)
            m_cold_mem_stubs[i].xmm_flush = m_cold_mem_stubs[i].xmm_cache_live;
        for (usize i = mark.checks; i < m_cold_align_checks.size(); ++i)
            m_cold_align_checks[i].xmm_flush = s.xmm_dirty;
        for (usize i = mark.fields; i < m_field.arms.size(); ++i)
            m_field.arms[i].xmm_flush = m_field.arms[i].xmm_live;
        // An arm without a helper call (a signed image's granule crossing)
        // leaves V registers alone, and a fault inside it reads the homes
        // through its instruction's descriptor.
        for (usize i = mark.arms; i < m_deferred_cold_arms.size(); ++i) {
            if (m_deferred_cold_arms[i].calls_helper)
                homes_violation("a cold arm was deferred over a dirty register");
        }
    }
    const bool called = may_call_helper(o.in) && !reads_condition(o.in);
    if (called || m_vregs_clobbered || (o.in.may_fault && !s.xmm_homes_persist))
        ir_snap_xmm_drop(s);
}

void JitCompiler::ir_snap_xmm_lazy_condition(IrSnapshotEmitState& s, u8 cc) {
    ir_snap_xmm_store(s, s.xmm_dirty);
    emit_eval_lazy_condition(cc);
    ir_snap_xmm_drop(s);
}

// ---- Dispatch ---------------------------------------------------------------

void JitCompiler::ir_snap_emit_vector_op(IrSnapshotEmitState& s, IrSnapshotOp& o) {
    const ir::Inst& in = o.in;
    switch (in.op) {
    case ir::Op::XmmRead: {
        const u8 n = in.operands[0].reg_index;
        const u8 v = s.plan.vreg[in.result];
        if (n < kHomes) {
            if ((s.xmm_live & (1u << n)) != 0) return;
            s.xmm_live = static_cast<u16>(s.xmm_live | (1u << n));
            if (s.xmm_homes_persist) m_xmm_cache = s.xmm_live;
        }
        emit(arm64::ldr_q_uoff(v, REG_CPU_STATE, xmm_u64_off(n, 0) >> 4));
        return;
    }
    case ir::Op::XmmWrite: {
        const u8 n = in.operands[0].reg_index;
        const u8 v = s.plan.vreg[in.operands[1].as_value()];
        if (n >= kHomes) {
            emit(arm64::str_q_uoff(v, REG_CPU_STATE, xmm_u64_off(n, 0) >> 4));
            return;
        }
        const u8 home = static_cast<u8>(kHomeBase + n);
        if (v != home) emit(arm64::mov_v16b(home, v));
        s.xmm_live = static_cast<u16>(s.xmm_live | (1u << n));
        if (s.xmm_homes_persist) {
            m_xmm_cache = s.xmm_live;
            s.xmm_dirty = static_cast<u16>(s.xmm_dirty | (1u << n));
        } else {
            emit(arm64::str_q_uoff(home, REG_CPU_STATE, xmm_u64_off(n, 0) >> 4));
        }
        return;
    }
    case ir::Op::VInsertLow32: case ir::Op::VZext32: case ir::Op::VLow32:
    case ir::Op::VInsertLow64: case ir::Op::VZext64: case ir::Op::VLow64:
        ir_snap_emit_vector_scalar_move(s, o);
        return;
    case ir::Op::FAddSd: case ir::Op::FSubSd: case ir::Op::FMulSd:
    case ir::Op::VBinaryFn:
        ir_snap_emit_vector_binary_fn(s, o);
        return;
    case ir::Op::VUnaryFn:
        ir_snap_emit_vector_unary_fn(s, o);
        return;
    case ir::Op::VTernaryFn:
        ir_snap_emit_vector_fma_lane(s, o);
        return;
    case ir::Op::YmmClearHigh:
        emit(arm64::movi_v16b(2, 0));
        emit(arm64::str_q_uoff(2, REG_CPU_STATE,
                               ymm_high_u64_off(in.operands[0].reg_index, 0) >> 4));
        return;
    case ir::Op::VToGprFn:
        ir_snap_emit_vector_to_gpr(s, o);
        return;
    case ir::Op::CvtSi2Sd: case ir::Op::VFromGprFn:
        ir_snap_emit_vector_from_gpr(s, o);
        return;
    default:
        ir_snap_emit_vector_int(s, o);
        return;
    }
}

void JitCompiler::ir_snap_emit_vector_access(IrSnapshotEmitState& s,
                                             IrSnapshotOp& o) {
    const ir::Inst& in = o.in;
    const u8 ea = o.source(0);
    note_stack_window_address(in.operands[0].as_value(), ea);
    if (direct_access_possible()) note_field_address(in.operands[0].as_value());
    if (in.mem.align16 && !in.mem.align_proven) emit_align_check(ea, false);
    if (in.op == ir::Op::Store) {
        const u8 v = s.plan.vreg[in.operands[1].as_value()];
        m_vec_nontemporal = in.mem.nontemporal;
        // The frontend builds a store without the check from MOVUPS, MOVUPD
        // and MOVDQU alone.
        m_vec_store_splits = !in.mem.align16;
        emit_guest_store128(v, ea, in.mem.align16);
        m_vec_nontemporal = false;
        m_vec_store_splits = false;
        m_field.straight = false;
        return;
    }
    const u8 v = s.plan.vreg[in.result];
    // A dirty home still holds the only copy of the register if this load
    // faults: the value goes through scratch, and the home is replaced after.
    const bool dirty_home = v >= kHomeBase &&
                            (s.xmm_dirty & (1u << (v - kHomeBase))) != 0;
    const u8 dst = dirty_home ? u8{4} : v;
    emit_guest_load128(dst, ea, in.mem.align16);
    m_field.straight = false;
    if (dirty_home) emit(arm64::mov_v16b(v, dst));
}

// ---- Integer and logic ------------------------------------------------------

void JitCompiler::ir_snap_emit_vector_int(IrSnapshotEmitState& s, IrSnapshotOp& o) {
    const ir::Inst& in = o.in;
    const u8 v = s.plan.vreg[in.result];
    const u8 a = s.plan.vreg[in.operands[0].as_value()];
    const auto sz = static_cast<arm64::VSize>(in.vec_elem);
    switch (in.op) {
    case ir::Op::VAbs: emit(arm64::abs_v(v, a, sz)); return;
    case ir::Op::VShlImm: case ir::Op::VShrImm: case ir::Op::VSarImm: {
        const u8 n = static_cast<u8>(in.operands[1].payload);
        emit(in.op == ir::Op::VShlImm ? arm64::shl_v_imm(v, a, n, sz)
           : in.op == ir::Op::VShrImm ? arm64::ushr_v_imm(v, a, n, sz)
                                      : arm64::sshr_v_imm(v, a, n, sz));
        return;
    }
    default: break;
    }
    const u8 b = s.plan.vreg[in.operands[1].as_value()];
    switch (in.op) {
    case ir::Op::VXor:
        // MOVI breaks the dependency on the old value; EOR v,v,v does not.
        emit(a == b ? arm64::movi_v16b(v, 0) : arm64::eor_v16b(v, a, b));
        return;
    case ir::Op::VAnd:   emit(arm64::and_v16b(v, a, b)); return;
    case ir::Op::VOr:    emit(arm64::orr_v16b(v, a, b)); return;
    case ir::Op::VAdd:   emit(arm64::add_v(v, a, b, sz)); return;
    case ir::Op::VSub:   emit(arm64::sub_v(v, a, b, sz)); return;
    case ir::Op::VCmpEq: emit(arm64::cmeq_v(v, a, b, sz)); return;
    case ir::Op::VCmpGt: emit(arm64::cmgt_v(v, a, b, sz)); return;
    case ir::Op::VMinU:  emit(arm64::umin_v(v, a, b, sz)); return;
    case ir::Op::VMaxU:  emit(arm64::umax_v(v, a, b, sz)); return;
    case ir::Op::VMinS:  emit(arm64::smin_v(v, a, b, sz)); return;
    case ir::Op::VMaxS:  emit(arm64::smax_v(v, a, b, sz)); return;
    case ir::Op::VMulLo: emit(arm64::mul_v(v, a, b, sz)); return;
    case ir::Op::VAvgU:  emit(arm64::urhadd_v(v, a, b, sz)); return;
    case ir::Op::VQAddS: emit(arm64::sqadd_v(v, a, b, sz)); return;
    case ir::Op::VQAddU: emit(arm64::uqadd_v(v, a, b, sz)); return;
    case ir::Op::VQSubS: emit(arm64::sqsub_v(v, a, b, sz)); return;
    case ir::Op::VQSubU: emit(arm64::uqsub_v(v, a, b, sz)); return;
    case ir::Op::VZipLo: emit(arm64::zip1_v(v, a, b, sz)); return;
    case ir::Op::VZipHi: emit(arm64::zip2_v(v, a, b, sz)); return;
    case ir::Op::VPackS: case ir::Op::VPackU: {
        // The destination's elements become the LOW half and the source's the
        // high half (Intel SDM Vol. 2 PACKSSWB/PACKUSWB). PACKUS saturates a
        // SIGNED source into an UNSIGNED element: SQXTUN, not UQXTN. The first
        // narrow writes the whole register, so it must not be the source's.
        const bool u = in.op == ir::Op::VPackU;
        const u8 t = v == b ? u8{2} : v;
        emit(u ? arm64::sqxtun_v(t, a, sz) : arm64::sqxtn_v(t, a, sz));
        emit(u ? arm64::sqxtun2_v(t, b, sz) : arm64::sqxtn2_v(t, b, sz));
        if (t != v) emit(arm64::mov_v16b(v, t));
        return;
    }
    default:
        homes_violation("no lowering for a vector op");
    }
}

void JitCompiler::ir_snap_emit_vector_scalar_move(IrSnapshotEmitState& s,
                                                  IrSnapshotOp& o) {
    const ir::Inst& in = o.in;
    switch (in.op) {
    case ir::Op::VZext32:   // FMOV Sd,Wn / Dd,Xn zero the rest of the register
        emit(arm64::fmov_s_from_w(s.plan.vreg[in.result], o.source(0)));
        return;
    case ir::Op::VZext64:
        emit(arm64::fmov_d_from_x(s.plan.vreg[in.result], o.source(0)));
        return;
    case ir::Op::VLow32:
        emit(arm64::fmov_w_from_s(o.dst, s.plan.vreg[in.operands[0].as_value()]));
        return;
    case ir::Op::VLow64:
        emit(arm64::fmov_x_from_d(o.dst, s.plan.vreg[in.operands[0].as_value()]));
        return;
    case ir::Op::VInsertLow32: {
        const u8 v = s.plan.vreg[in.result];
        const u8 a = s.plan.vreg[in.operands[0].as_value()];
        if (v != a) emit(arm64::mov_v16b(v, a));
        emit(arm64::ins_v_gpr(v, 0, o.source(1), arm64::VS_S));
        return;
    }
    default: {   // VInsertLow64: the low half of b under the high half of a
        const u8 v = s.plan.vreg[in.result];
        const u8 a = s.plan.vreg[in.operands[0].as_value()];
        const u8 b = s.plan.vreg[in.operands[1].as_value()];
        if (v == b) {
            emit(arm64::ins_v_elem(v, 1, a, 1, arm64::VS_D));
            return;
        }
        if (v != a) emit(arm64::mov_v16b(v, a));
        emit(arm64::ins_v_elem(v, 0, b, 0, arm64::VS_D));
        return;
    }
    }
}

// ---- Functions --------------------------------------------------------------

void JitCompiler::ir_snap_emit_vector_binary_fn(IrSnapshotEmitState& s,
                                                IrSnapshotOp& o) {
    const ir::Inst& in = o.in;
    using Fn = ir::VecFn;
    const u8 v = s.plan.vreg[in.result];
    const u8 a = s.plan.vreg[in.operands[0].as_value()];
    const u8 b = s.plan.vreg[in.operands[1].as_value()];
    const Fn fn = in.op == ir::Op::FAddSd ? Fn::FAdd
                : in.op == ir::Op::FSubSd ? Fn::FSub
                : in.op == ir::Op::FMulSd ? Fn::FMul : in.vec_fn;
    const bool scalar = in.op != ir::Op::VBinaryFn || in.vec_scalar;
    const bool dbl = in.op != ir::Op::VBinaryFn || in.vec_elem == arm64::VS_D;
    const auto fs = dbl ? arm64::FS_D : arm64::FS_S;
    const auto sz = static_cast<arm64::VSize>(in.vec_elem);

    switch (fn) {
    case Fn::FAdd: case Fn::FSub: case Fn::FMul: case Fn::FDiv:
    case Fn::FMin: case Fn::FMax: {
        if (!scalar) {
            emit(fn == Fn::FAdd ? arm64::fadd_v(v, a, b, fs)
               : fn == Fn::FSub ? arm64::fsub_v(v, a, b, fs)
               : fn == Fn::FMul ? arm64::fmul_v(v, a, b, fs)
               : fn == Fn::FDiv ? arm64::fdiv_v(v, a, b, fs)
               : fn == Fn::FMin ? arm64::fmin_v(v, a, b, fs)
                                : arm64::fmax_v(v, a, b, fs));
            return;
        }
        const bool merges = math::sse_scalar_merges_in_place();
        const u8 t = merges ? v : u8{4};
        emit(fn == Fn::FAdd ? arm64::fadd_s_scalar(t, a, b, fs)
           : fn == Fn::FSub ? arm64::fsub_s_scalar(t, a, b, fs)
           : fn == Fn::FMul ? arm64::fmul_s_scalar(t, a, b, fs)
           : fn == Fn::FDiv ? arm64::fdiv_s_scalar(t, a, b, fs)
           : fn == Fn::FMin ? arm64::fmin_s_scalar(t, a, b, fs)
                            : arm64::fmax_s_scalar(t, a, b, fs));
        if (merges) return;
        if (v != a) emit(arm64::mov_v16b(v, a));
        emit(arm64::ins_v_elem(v, 0, t, 0, dbl ? arm64::VS_D : arm64::VS_S));
        return;
    }
    case Fn::FCmp:
        if (!scalar) {
            emit_fp_cmp_predicate(v, static_cast<u8>(in.vec_imm), dbl, a, b);
            return;
        }
        emit_fp_cmp_predicate(4, static_cast<u8>(in.vec_imm), dbl, a, b, true);
        if (v != a) emit(arm64::mov_v16b(v, a));
        emit(arm64::ins_v_elem(v, 0, 4, 0, sz));
        return;
    case Fn::FSqrtLane: case Fn::FRecipLane: case Fn::FRsqrtLane:
    case Fn::FCvtLane:
        ir_snap_emit_vector_lane_fn(s, o);
        return;
    case Fn::FHAdd:   emit(arm64::faddp_v(v, a, b, fs)); return;
    case Fn::AndNot:  emit(arm64::bic_v16b(v, b, a)); return;
    case Fn::Shuffle: {
        ShuffleLanes lanes{};
        for (u32 i = 0; i < 4; ++i) lanes[i] = (in.vec_imm >> (3 * i)) & 7;
        ShufflePlans::emit([this](u32 w) { emit(w); }, v, a, b, 2, lanes);
        return;
    }
    case Fn::PShufB:
        // Index bit 7 selects zero; TBL gives zero for an index >= 16.
        emit(arm64::movi_v16b(3, 0x8F));
        emit(arm64::and_v16b(2, b, 3));
        emit(arm64::tbl_v16b_1(v, a, 2));
        return;
    case Fn::ByteAlign:
        if (in.vec_imm != 0) emit(arm64::ext_v16b(v, b, a, in.vec_imm));
        else if (v != b) emit(arm64::mov_v16b(v, b));
        return;
    case Fn::ShlV: case Fn::ShrV: case Fn::SarV: {
        // The count is operand 1's low qword; one past the width shifts
        // everything out (or in, for SAR). USHL/SSHL take a signed byte per
        // element, so clamp to the width and negate for a right shift.
        const u8 width = static_cast<u8>(8u << in.vec_elem);
        emit(uqxtn_2s_2d(2, b));
        emit(movi_v4s(3, width));
        emit(arm64::umin_v(2, 2, 3, arm64::VS_S));
        emit(arm64::dup_v_elem0(2, 2, sz));
        if (fn != Fn::ShlV) emit(arm64::neg_v(2, 2, sz));
        emit(fn == Fn::SarV ? arm64::sshl_v(v, a, 2, sz)
                            : arm64::ushl_v(v, a, 2, sz));
        return;
    }
    default:
        homes_violation("no lowering for a two-operand vector function");
    }
}

/// Lane 0 = f(operand 1's lane 0), the other lanes from operand 0.
void JitCompiler::ir_snap_emit_vector_lane_fn(IrSnapshotEmitState& s,
                                              IrSnapshotOp& o) {
    const ir::Inst& in = o.in;
    using Fn = ir::VecFn;
    const u8 v = s.plan.vreg[in.result];
    const u8 a = s.plan.vreg[in.operands[0].as_value()];
    const u8 b = s.plan.vreg[in.operands[1].as_value()];
    const bool dbl = in.vec_elem == arm64::VS_D;
    // The result's element: FCvtLane's is the other precision.
    const auto out = (dbl != (in.vec_fn == Fn::FCvtLane)) ? arm64::VS_D
                                                          : arm64::VS_S;
    if (in.vec_fn == Fn::FRecipLane || in.vec_fn == Fn::FRsqrtLane) {
        u8 x = b;
        if (in.vec_fn == Fn::FRsqrtLane) {
            // Copied first: under NEP the one-operand form also reads its
            // destination, and V3's old value has no business in this chain.
            emit(arm64::mov_v16b(3, b));
            emit(arm64::fsqrt_s_scalar(3, 3, arm64::FS_S));
            x = 3;
        }
        emit(arm64::fmov_v4s_one(2));
        emit(arm64::fdiv_s_scalar(4, 2, x, arm64::FS_S));
        if (v != a) emit(arm64::mov_v16b(v, a));
        emit(arm64::ins_v_elem(v, 0, 4, 0, arm64::VS_S));
        return;
    }
    const auto lane = [&](u8 d, u8 n) {
        emit(in.vec_fn == Fn::FSqrtLane
                 ? arm64::fsqrt_s_scalar(d, n, dbl ? arm64::FS_D : arm64::FS_S)
             : dbl ? arm64::fcvt_s_from_d(d, n)
                   : arm64::fcvt_d_from_s(d, n));
    };
    if (math::sse_scalar_merges_in_place() && (v == a || v != b)) {
        if (v != a) emit(arm64::mov_v16b(v, a));
        lane(v, b);
        return;
    }
    emit(arm64::mov_v16b(4, b));
    lane(4, 4);
    if (v != a) emit(arm64::mov_v16b(v, a));
    emit(arm64::ins_v_elem(v, 0, 4, 0, out));
}

/// One rounding, as x86's: lane 0 = +-(a * b) +- c, the other lanes from the
/// operand vec_imm names. Under FPCR.AH the host picks among NaN operands in
/// the x86 order (emit_x86_fma_nan_fixup).
void JitCompiler::ir_snap_emit_vector_fma_lane(IrSnapshotEmitState& s,
                                               IrSnapshotOp& o) {
    const ir::Inst& in = o.in;
    const u8 v = s.plan.vreg[in.result];
    std::array<u8, 3> r{};
    for (u32 k = 0; k < 3; ++k) r[k] = s.plan.vreg[in.operands[k].as_value()];
    const u8 keep = r[in.vec_imm & ir::kFmaMergeMask];
    const bool dbl = in.vec_elem == arm64::VS_D;
    const auto fs = dbl ? arm64::FS_D : arm64::FS_S;
    // Under NEP the other lanes come from the addend.
    const bool in_place = math::sse_scalar_merges_in_place() && keep == r[2];
    const u8 t = in_place ? v : u8{4};
    const bool minus_product = (in.vec_imm & ir::kFmaNegateProduct) != 0;
    const bool minus_addend = (in.vec_imm & ir::kFmaNegateAddend) != 0;
    emit(minus_product
             ? (minus_addend ? arm64::fnmadd_s_scalar(t, r[0], r[1], r[2], fs)
                             : arm64::fmsub_s_scalar(t, r[0], r[1], r[2], fs))
             : (minus_addend ? arm64::fnmsub_s_scalar(t, r[0], r[1], r[2], fs)
                             : arm64::fmadd_s_scalar(t, r[0], r[1], r[2], fs)));
    if (in_place) return;
    if (v != keep) emit(arm64::mov_v16b(v, keep));
    emit(arm64::ins_v_elem(v, 0, 4, 0, dbl ? arm64::VS_D : arm64::VS_S));
}

void JitCompiler::ir_snap_emit_vector_unary_fn(IrSnapshotEmitState& s,
                                               IrSnapshotOp& o) {
    const ir::Inst& in = o.in;
    using Fn = ir::VecFn;
    const u8 v = s.plan.vreg[in.result];
    const u8 a = s.plan.vreg[in.operands[0].as_value()];
    const bool dbl = in.vec_elem == arm64::VS_D;
    const auto fs = dbl ? arm64::FS_D : arm64::FS_S;
    switch (in.vec_fn) {
    case Fn::FSqrt: emit(arm64::fsqrt_v(v, a, fs)); return;
    case Fn::FRecip:
        emit(arm64::fmov_v4s_one(2));
        emit(arm64::fdiv_v(v, 2, a, arm64::FS_S));
        return;
    case Fn::FRsqrt:
        emit(arm64::fsqrt_v(3, a, arm64::FS_S));
        emit(arm64::fmov_v4s_one(2));
        emit(arm64::fdiv_v(v, 2, 3, arm64::FS_S));
        return;
    case Fn::PShufD: {
        ShuffleLanes lanes{};
        for (u32 i = 0; i < 4; ++i) lanes[i] = (in.vec_imm >> (2 * i)) & 3;
        ShufflePlans::emit([this](u32 w) { emit(w); }, v, a, a, 2, lanes);
        return;
    }
    case Fn::PShufLW: case Fn::PShufHW: {
        const u8 base = in.vec_fn == Fn::PShufHW ? 4 : 0;
        u8 from = a;
        if (v == a) {
            emit(arm64::mov_v16b(2, a));
            from = 2;
        } else {
            emit(arm64::mov_v16b(v, a));
        }
        for (u8 i = 0; i < 4; ++i) {
            const u8 lane = (in.vec_imm >> (2 * i)) & 3;
            if (lane == i) continue;
            emit(arm64::ins_v_elem(v, base + i, from, base + lane, arm64::VS_H));
        }
        return;
    }
    case Fn::ShlBytes: case Fn::ShrBytes:
        emit(arm64::movi_v16b(2, 0));
        emit(in.vec_fn == Fn::ShrBytes
                 ? arm64::ext_v16b(v, a, 2, in.vec_imm)
                 : arm64::ext_v16b(v, 2, a, 16u - in.vec_imm));
        return;
    case Fn::CvtDq2Ps: emit(arm64::scvtf_v4s(v, a)); return;
    case Fn::CvtDq2Pd:   // exact
        emit(arm64::sxtl_v(v, a, arm64::VS_D));
        emit(scvtf_2d(v, v));
        return;
    case Fn::CvtF2Dq: case Fn::CvttF2Dq: {
        // FRINT32 gives INT32_MIN for a NaN or an out-of-range value, with
        // Invalid: x86's integer indefinite. FCVTZS is then exact.
        const bool truncate = in.vec_fn == Fn::CvttF2Dq;
        emit(arm64::frint_range_v(v, a, fs, false, truncate));
        emit(arm64::fcvtzs_v(v, v, fs));
        if (dbl) emit(arm64::xtn_2s_2d(v, v));
        return;
    }
    case Fn::CvtPs2Pd: emit(arm64::fcvtl_2d_2s(v, a)); return;
    case Fn::CvtPd2Ps: emit(arm64::fcvtn_2s_2d(v, a)); return;
    case Fn::LowQword: emit(mov_v8b(v, a)); return;
    default:
        homes_violation("no lowering for a one-operand vector function");
    }
}

void JitCompiler::ir_snap_emit_vector_to_gpr(IrSnapshotEmitState& s,
                                             IrSnapshotOp& o) {
    const ir::Inst& in = o.in;
    using Fn = ir::VecFn;
    const u8 a = s.plan.vreg[in.operands[0].as_value()];
    const auto sz = static_cast<arm64::VSize>(in.vec_elem);
    switch (in.vec_fn) {
    case Fn::MoveMask:
        if (sz == arm64::VS_D) {
            // EXTR of the two halves' sign bits: hi:lo >> 63.
            emit(arm64::ushr_v_imm(2, a, 63, arm64::VS_D));
            emit(arm64::fmov_x_from_d(o.dst, 2));
            emit(arm64::umov_x_d(REG_SCRATCH3, 2, 1));
            emit(arm64::orr_w_lsl(o.dst, o.dst, REG_SCRATCH3, 1));
            return;
        }
        // Gather each half's sign bits into its low byte, then join the two.
        if (sz == arm64::VS_S) {
            emit(arm64::ushr_v_imm(2, a, 31, arm64::VS_S));
            emit(usra_v(2, 2, 31, arm64::VS_D));
        } else {
            emit(arm64::ushr_v_imm(2, a, 7, arm64::VS_B));
            emit(usra_v(2, 2, 7, arm64::VS_H));
            emit(usra_v(2, 2, 14, arm64::VS_S));
            emit(usra_v(2, 2, 28, arm64::VS_D));
        }
        emit(arm64::umov_w_b(o.dst, 2, 0));
        emit(arm64::umov_w_b(REG_SCRATCH3, 2, 8));
        emit(arm64::orr_w_lsl(o.dst, o.dst, REG_SCRATCH3,
                              sz == arm64::VS_S ? 2 : 8));
        return;
    case Fn::CvtF2Int: case Fn::CvttF2Int: {
        const bool x = in.type == ir::Type::I64;
        const auto fs = sz == arm64::VS_D ? arm64::FS_D : arm64::FS_S;
        emit(arm64::mov_v16b(4, a));   // NEP: FRINT reads its destination
        emit(arm64::frint_range_scalar(4, 4, fs, x, in.vec_fn == Fn::CvttF2Int));
        emit(arm64::fcvtzs_gpr(o.dst, 4, fs, x));
        return;
    }
    case Fn::ExtractLane:
        emit(sz == arm64::VS_B ? arm64::umov_w_b(o.dst, a, in.vec_imm)
           : sz == arm64::VS_H ? arm64::umov_w_h(o.dst, a, in.vec_imm)
           : sz == arm64::VS_S ? arm64::umov_w_s(o.dst, a, in.vec_imm)
                               : arm64::umov_x_d(o.dst, a, in.vec_imm));
        return;
    default:
        homes_violation("no lowering for a vector to integer function");
    }
}

void JitCompiler::ir_snap_emit_vector_from_gpr(IrSnapshotEmitState& s,
                                               IrSnapshotOp& o) {
    const ir::Inst& in = o.in;
    const u8 v = s.plan.vreg[in.result];
    const u8 a = s.plan.vreg[in.operands[0].as_value()];
    const u8 src = o.source(1);
    if (in.op == ir::Op::VFromGprFn && in.vec_fn == ir::VecFn::InsertLane) {
        if (v != a) emit(arm64::mov_v16b(v, a));
        emit(arm64::ins_v_gpr(v, in.vec_imm, src,
                              static_cast<arm64::VSize>(in.vec_elem)));
        return;
    }
    const bool dbl = in.op == ir::Op::CvtSi2Sd || in.vec_elem == arm64::VS_D;
    const bool x = in.operands[1].type == ir::Type::I64;
    const auto convert = [&](u8 d) {
        emit(!dbl ? arm64::scvtf_s_gpr(d, src, x)
           : x    ? arm64::scvtf_d_from_x(d, src)
                  : arm64::scvtf_d_from_w(d, src));
    };
    if (math::sse_scalar_merges_in_place()) {
        if (v != a) emit(arm64::mov_v16b(v, a));
        convert(v);
        return;
    }
    convert(4);
    if (v != a) emit(arm64::mov_v16b(v, a));
    emit(arm64::ins_v_elem(v, 0, 4, 0, dbl ? arm64::VS_D : arm64::VS_S));
}

// ---- Compares that write EFLAGS ---------------------------------------------

void JitCompiler::ir_snap_emit_vector_flags(IrSnapshotEmitState& s,
                                            IrSnapshotOp& o) {
    const ir::Inst& in = o.in;
    const bool dead = in.flags.repr == ir::FlagRepr::Dead;
    const u8 a = s.plan.vreg[in.operands[0].as_value()];
    const u8 b = s.plan.vreg[in.operands[1].as_value()];
    constexpr u8 kCf = REG_SCRATCH3, kPf = REG_SCRATCH4;
    // Every other scratch register may be an operand's home.
    if (in.vec_fn == ir::VecFn::PTest) {
        if (dead) return;
        // ZF = (b & a) == 0, CF = (b & ~a) == 0; the other four are cleared.
        const auto is_zero = [&](u8 gpr, u8 vec) {
            emit(arm64::umaxv_v(vec, vec, arm64::VS_S));
            emit(arm64::fmov_w_from_s(gpr, vec));
            emit(arm64::cmp_w_imm(gpr, 0));
            emit(arm64::cset_w(gpr, arm64::EQ));
        };
        emit(arm64::and_v16b(2, b, a));
        is_zero(kPf, 2);
        if (a == b) {
            emit(arm64::movz_w(kCf, 1));
        } else {
            emit(arm64::bic_v16b(3, b, a));
            is_zero(kCf, 3);
        }
        emit(arm64::orr_w_lsl(kCf, kCf, kPf, 6));
    } else {
        // Intel SDM Vol. 2: COMISS signals Invalid for a QNaN, UCOMISS only
        // for an SNaN -- FCMPE and FCMP. FCMP leaves less N, equal ZC,
        // greater C, unordered CV, so CF = LT, PF = VS, ZF = EQ or VS.
        const u32 cmp = in.vec_elem == arm64::VS_D ? arm64::fcmp_d(a, b)
                                                   : arm64::fcmp_s(a, b);
        emit(in.vec_fn == ir::VecFn::FComi ? cmp | 0x10u : cmp);
        o.flags_written = true;
        if (dead) return;
        // PF and ZF in one register: PF = p, ZF = eq ? 1 : p.
        static_assert(FLAG_CF == 1u && FLAG_PF == (1u << 2) &&
                      FLAG_ZF == (1u << 6));
        emit(arm64::cset_w(kPf, arm64::VS));
        emit(arm64::cset_w(kCf, arm64::LT));
        emit(arm64::orr_w_lsl(kCf, kCf, kPf, 2));
        emit(csinc_w(kPf, kPf, 31, arm64::NE));
        emit(arm64::orr_w_lsl(kCf, kCf, kPf, 6));
    }
    // OF, SF, AF are cleared; the low byte is the whole of the rest, with
    // EFLAGS bit 1 always set. No arithmetic flag lives above bit 11.
    emit(orr_w_imm(kCf, kCf, 2));
    const u32 rflags = cpu_rflags_offset() >> 3;
    emit(arm64::ldr_x_uoff(kPf, REG_CPU_STATE, rflags));
    static_assert(FLAG_OF == (1u << 11));
    emit(arm64::and_w_imm(kPf, kPf, ~u32{FLAG_OF}));
    emit(arm64::bfi_w(kPf, kCf, 0, 8));
    emit(arm64::str_x_uoff(kPf, REG_CPU_STATE, rflags));
    // The pending lazy record is dead: every bit it owned was just written.
    static_assert(static_cast<u8>(CpuState::FlagOp::None) == 0);
    emit(arm64::strb_uoff(31, REG_CPU_STATE, flag_op_offset()));
    note_lazy_kind_publish(CpuState::FlagOp::None);
    emit_clear_cf_overlay();
    if (in.flags.nzcv == ir::NzcvKind::FpCmp) m_flags.nzcv = NzcvState::FpCmp;
}

// ---- MINPS / MAXPS with an unmasked exception ---------------------------------

bool JitCompiler::ir_block_has_minmax(const ir::IrBlock& block) noexcept {
    return std::any_of(block.insts.begin(), block.insts.end(), [](const ir::Inst& in) {
        return in.op == ir::Op::VBinaryFn &&
               (in.vec_fn == ir::VecFn::FMin || in.vec_fn == ir::VecFn::FMax);
    });
}

void JitCompiler::emit_ir_minmax_mask_guard(const BasicBlock& block) {
    // The interpreter delivers MIN/MAX's unmasked Invalid and Denormal as a
    // precise #XM; FMIN/FMAX only record them. The stencil tier tests
    // MXCSR.IM/DM at each instruction. No block the IR takes writes MXCSR, so
    // one test at its entry stands for all of them: with either unmasked, the
    // block is refused before its first instruction and the dispatcher
    // interprets there, as it does for a refused stack proof.
    constexpr u32 mxcsr = static_cast<u32>(offsetof(CpuState, sse) +
                                           offsetof(SseState, mxcsr));
    emit(arm64::ldr_w_uoff(REG_SCRATCH2, REG_CPU_STATE, mxcsr >> 2));
    emit(arm64::mvn_w(REG_SCRATCH3, REG_SCRATCH2));
    static_assert(u32(MXCSR_DM) == u32(MXCSR_IM) << 1);
    emit(arm64::ubfx_w(REG_SCRATCH3, REG_SCRATCH3,
                       static_cast<u8>(std::countr_zero(u32(MXCSR_IM))), 2));
    std::vector<ColdArmEntry> entries;
    entries.push_back({m_code_buf.size(), [](i32 disp) {
        return arm64::cbnz_w(REG_SCRATCH3, disp);
    }});
    emit(0);
    // Not owned by an instruction: the site map still holds another block's.
    const u32 sites = m_insn_pos_count;
    m_insn_pos_count = 0;
    defer_cold_arm(std::move(entries), [this, rip = block.start_addr]() {
        emit(arm64::str_w_uoff(31, REG_CPU_STATE, jit_iters_offset() >> 2));
        emit_update_rip(rip);
        emit_epilogue(JitExecResult::Unsupported);
    }, /*semantic_helper=*/false, /*calls_helper=*/false, /*resumes=*/false);
    m_insn_pos_count = sites;
}

}  // namespace vitreo::cpu::jit
