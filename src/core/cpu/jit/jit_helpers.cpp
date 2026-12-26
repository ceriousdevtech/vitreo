// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file jit_helpers.cpp
/// @brief Integer, flag and CMPXCHG helpers called from JIT code via BLR.
///
/// What is left here: flag materialisation, the 64-bit MUL/DIV/IDIV/ADC/SBB
/// helpers, the per-condition-code helpers, CMPXCHG/CMPXCHG8B and
/// SHLD32/SHRD32. The rest of the extern "C" helpers moved to
/// their own files:
///   - jit_helpers_memory.cpp: checked guest memory read/write wrappers;
///   - jit_helpers_memory_fault.cpp: STATUS_ACCESS_VIOLATION from a failed
///     checked access, and the deferred [jit-av] dump;
///   - jit_helpers_x87.cpp, jit_helpers_x87_op.cpp: x87 state helpers and
///     the jit_fpu_op dispatcher;
///   - jit_helpers_sse_cvt.cpp, jit_helpers_sse.cpp: MXCSR, SSE conversions
///     and the jit_sse_op dispatcher;
///   - jit_helpers_lock.cpp (r/m32), jit_helpers_lock_narrow.cpp,
///     jit_helpers_lock_cmpxchg.cpp, jit_helpers_lock64.cpp,
///     jit_helpers_lock_carry.cpp, jit_helpers_lock_bt.cpp,
///     jit_helpers_string.cpp: LOCK-prefixed and REP string-op helpers;
///   - jit_helpers_fused_memcpy.cpp: the fused memcpy idiom's runtime;
///   - jit_helpers_delegate.cpp: the per-instruction interpreter delegate.

#include "jit_helpers.hpp"
#include "core/cpu/divide64.hpp"
#include "jit_helpers_internal.hpp"

namespace vitreo::cpu::jit {

extern "C" void jit_materialize_flags(CpuState* cpu) {
    cpu->materialize_lazy_flags();
}

extern "C" void jit_mul_rm64(CpuState* cpu, u64 src) {
    // Intel SDM Vol. 2A, MUL r/m64: unsigned RDX:RAX := RAX * SRC; CF and OF
    // are set iff the high half is nonzero. Other status flags are undefined
    // -- leave ZF/SF/PF/AF unchanged (same as the interpreter).
    using u128 = unsigned __int128;
    const u128 result =
        static_cast<u128>(cpu->gpr.get64(static_cast<u8>(RegIndex::RAX))) *
        static_cast<u128>(src);
    cpu->gpr.set64(static_cast<u8>(RegIndex::RAX), static_cast<u64>(result));
    cpu->gpr.set64(static_cast<u8>(RegIndex::RDX),
                   static_cast<u64>(result >> 64));
    cpu->set_flag_op(CpuState::FlagOp::None);
    const bool upper = static_cast<u64>(result >> 64) != 0;
    cpu->flags.set_cf(upper);
    cpu->flags.set_of(upper);
}

extern "C" int jit_div_rm64(CpuState* cpu, u64 src) {
    return divide_rdx_rax<false>(*cpu, src) ? 0 : 1;
}

extern "C" int jit_idiv_rm64(CpuState* cpu, u64 src) {
    return divide_rdx_rax<true>(*cpu, src) ? 0 : 1;
}

extern "C" u64 jit_adc64(CpuState* cpu, u64 dst, u64 src) {
    // Intel SDM Vol. 2A, ADC: DEST := DEST + SRC + CF. ADC overwrites all
    // arithmetic status flags, so only the incoming lazy CF must be read.
    const u64 carry = cpu->lazy_cf() ? 1u : 0u;
    const u64 result = dst + src + carry;
    cpu->set_flag_op(CpuState::FlagOp::None);
    cpu->flags.update_zsp(result);
    cpu->flags.set_cf(result < dst || (carry != 0 && result == dst));
    constexpr u64 sign_bit = u64(1) << 63;
    cpu->flags.set_of(((dst ^ result) & (src ^ result) & sign_bit) != 0);
    cpu->flags.set_af(((dst ^ src ^ result) & 0x10u) != 0);
    return result;
}

extern "C" u64 jit_sbb64(CpuState* cpu, u64 dst, u64 src) {
    // Intel SDM Vol. 2B, SBB: DEST := DEST - (SRC + CF). Same eager-flag
    // contract as jit_adc64 -- there is no FlagOp::Sbb64 lazy producer yet, and
    // an x64 launcher profile shows SBB r64 as a top remaining delegate.
    const u64 carry = cpu->lazy_cf() ? 1u : 0u;
    const u64 result = dst - src - carry;
    cpu->set_flag_op(CpuState::FlagOp::None);
    cpu->flags.update_zsp(result);
    cpu->flags.set_cf(dst < src || (carry != 0 && dst == src));
    constexpr u64 sign_bit = u64(1) << 63;
    cpu->flags.set_of(((dst ^ src) & (dst ^ result) & sign_bit) != 0);
    cpu->flags.set_af(((dst ^ src ^ result) & 0x10u) != 0);
    return result;
}

// ---- Specialized per-cc helpers ----------------------------------------
// Each helper is the cond_code-specialized form of jit_eval_condition.
// At JIT time the cond_code is a compile-time constant, so the JIT
// emit-site can directly load the matching specialized fnptr from
// JitContext::cond_fns[cc] instead of passing cond_code as an argument
// and dispatching through the generic 16-way switch. This drops one
// movz_w per call and lets each leaf inline its single flag formula.
// Each helper first asks the lazy flag state for the single condition it
// needs (CpuState::try_lazy_condition) and materializes the full flag set
// only when the recorded op does not determine that condition. Materializing
// computes all six flags and rewrites rflags; a Jcc needs one or two bits,
// and on flag-dense guest loops that difference is the dominant JIT cost.
// The lazy state is left intact by the fast path, so a later full flag read
// still materializes exactly the same values.
extern "C" u32 jit_cond_o(CpuState* cpu) {
    const int v = cpu->try_lazy_condition(0x0);
    if (v >= 0) return static_cast<u32>(v);
    cpu->materialize_lazy_flags();
    return static_cast<u32>((cpu->flags.rflags >> 11) & 1);
}
extern "C" u32 jit_cond_no(CpuState* cpu) {
    const int v = cpu->try_lazy_condition(0x1);
    if (v >= 0) return static_cast<u32>(v);
    cpu->materialize_lazy_flags();
    return static_cast<u32>(((cpu->flags.rflags >> 11) & 1) ^ 1);
}
extern "C" u32 jit_cond_b(CpuState* cpu) {
    const int v = cpu->try_lazy_condition(0x2);
    if (v >= 0) return static_cast<u32>(v);
    cpu->materialize_lazy_flags();
    return static_cast<u32>(cpu->flags.rflags & 1);
}
extern "C" u32 jit_cond_nb(CpuState* cpu) {
    const int v = cpu->try_lazy_condition(0x3);
    if (v >= 0) return static_cast<u32>(v);
    cpu->materialize_lazy_flags();
    return static_cast<u32>((cpu->flags.rflags & 1) ^ 1);
}
extern "C" u32 jit_cond_z(CpuState* cpu) {
    const int v = cpu->try_lazy_condition(0x4);
    if (v >= 0) return static_cast<u32>(v);
    cpu->materialize_lazy_flags();
    return static_cast<u32>((cpu->flags.rflags >> 6) & 1);
}
extern "C" u32 jit_cond_nz(CpuState* cpu) {
    const int v = cpu->try_lazy_condition(0x5);
    if (v >= 0) return static_cast<u32>(v);
    cpu->materialize_lazy_flags();
    return static_cast<u32>(((cpu->flags.rflags >> 6) & 1) ^ 1);
}
extern "C" u32 jit_cond_be(CpuState* cpu) {
    const int v = cpu->try_lazy_condition(0x6);
    if (v >= 0) return static_cast<u32>(v);
    cpu->materialize_lazy_flags();
    u64 f = cpu->flags.rflags;
    return static_cast<u32>((f & 1) | ((f >> 6) & 1));
}
extern "C" u32 jit_cond_nbe(CpuState* cpu) {
    const int v = cpu->try_lazy_condition(0x7);
    if (v >= 0) return static_cast<u32>(v);
    cpu->materialize_lazy_flags();
    u64 f = cpu->flags.rflags;
    return static_cast<u32>(((f & 1) | ((f >> 6) & 1)) ^ 1);
}
extern "C" u32 jit_cond_s(CpuState* cpu) {
    const int v = cpu->try_lazy_condition(0x8);
    if (v >= 0) return static_cast<u32>(v);
    cpu->materialize_lazy_flags();
    return static_cast<u32>((cpu->flags.rflags >> 7) & 1);
}
extern "C" u32 jit_cond_ns(CpuState* cpu) {
    const int v = cpu->try_lazy_condition(0x9);
    if (v >= 0) return static_cast<u32>(v);
    cpu->materialize_lazy_flags();
    return static_cast<u32>(((cpu->flags.rflags >> 7) & 1) ^ 1);
}
extern "C" u32 jit_cond_p(CpuState* cpu) {
    const int v = cpu->try_lazy_condition(0xA);
    if (v >= 0) return static_cast<u32>(v);
    cpu->materialize_lazy_flags();
    return static_cast<u32>((cpu->flags.rflags >> 2) & 1);
}
extern "C" u32 jit_cond_np(CpuState* cpu) {
    const int v = cpu->try_lazy_condition(0xB);
    if (v >= 0) return static_cast<u32>(v);
    cpu->materialize_lazy_flags();
    return static_cast<u32>(((cpu->flags.rflags >> 2) & 1) ^ 1);
}
extern "C" u32 jit_cond_l(CpuState* cpu) {
    const int v = cpu->try_lazy_condition(0xC);
    if (v >= 0) return static_cast<u32>(v);
    cpu->materialize_lazy_flags();
    u64 f = cpu->flags.rflags;
    return static_cast<u32>(((f >> 7) & 1) ^ ((f >> 11) & 1));
}
extern "C" u32 jit_cond_nl(CpuState* cpu) {
    const int v = cpu->try_lazy_condition(0xD);
    if (v >= 0) return static_cast<u32>(v);
    cpu->materialize_lazy_flags();
    u64 f = cpu->flags.rflags;
    return static_cast<u32>((((f >> 7) & 1) ^ ((f >> 11) & 1)) ^ 1);
}
extern "C" u32 jit_cond_le(CpuState* cpu) {
    const int v = cpu->try_lazy_condition(0xE);
    if (v >= 0) return static_cast<u32>(v);
    cpu->materialize_lazy_flags();
    u64 f = cpu->flags.rflags;
    u32 zf = static_cast<u32>((f >> 6) & 1);
    u32 ne = static_cast<u32>(((f >> 7) & 1) ^ ((f >> 11) & 1));
    return zf | ne;
}
extern "C" u32 jit_cond_nle(CpuState* cpu) {
    const int v = cpu->try_lazy_condition(0xF);
    if (v >= 0) return static_cast<u32>(v);
    cpu->materialize_lazy_flags();
    u64 f = cpu->flags.rflags;
    u32 zf = static_cast<u32>((f >> 6) & 1);
    u32 ne = static_cast<u32>(((f >> 7) & 1) ^ ((f >> 11) & 1));
    return (zf | ne) ^ 1;
}

// Intel SDM Vol. 2 CMPXCHG8B: the destination is always written back, so a
// destination the guest may not write faults before anything is read or
// changed -- a WRITE access violation even for an unmapped page
// (jit_cmpxchg_dest_faults). A silent return would leave ZF and EDX:EAX
// holding whatever the previous instruction put there.
extern "C" void jit_cmpxchg8b(CpuState* cpu, GuestMemory* mem, u64 addr) {
    if (jit_cmpxchg_dest_faults(cpu, mem, addr, 8)) return;
    constexpr u8 rax = static_cast<u8>(RegIndex::RAX);
    constexpr u8 rdx = static_cast<u8>(RegIndex::RDX);
    constexpr u8 rbx = static_cast<u8>(RegIndex::RBX);
    constexpr u8 rcx = static_cast<u8>(RegIndex::RCX);
    const auto observed = mem->read_u64(addr);
    if (!observed) {
        jit_raise_guest_av(cpu, mem, addr, 8, /*is_write=*/true);
        return;
    }
    const u64 expected = (u64{cpu->gpr.get32(rdx)} << 32) | cpu->gpr.get32(rax);
    const bool equal = observed.value() == expected;
    if (equal) {
        const u64 replacement = (u64{cpu->gpr.get32(rcx)} << 32) | cpu->gpr.get32(rbx);
        if (!mem->write_u64(addr, replacement)) {
            jit_raise_guest_av(cpu, mem, addr, 8, /*is_write=*/true);
            return;
        }
    } else {
        cpu->gpr.set32(rax, static_cast<u32>(observed.value()));
        cpu->gpr.set32(rdx, static_cast<u32>(observed.value() >> 32));
    }
    cpu->materialize_lazy_flags();
    cpu->flags.set_zf(equal);
}

extern "C" u32 jit_shld32(CpuState* cpu, u32 dest, u32 src, u32 count) {
    count &= 31;
    if (count == 0) return dest;
    // Intel SDM Vol. 2B (SHLD/SHRD): for a non-zero count CF is the last bit
    // shifted out and SF/ZF/PF are set from the result; AF is undefined and OF
    // is defined only for count == 1. Every architecturally-defined flag is
    // rewritten below, so a pending lazy op contributes nothing that survives
    // -- only AF, and OF when count > 1, could carry over, and the SDM leaves
    // both undefined. Discard the lazy state instead of computing it.
    //
    // This was the single largest source of flag materialization measured on
    // one load: one guest RIP (a table-driven hash inner loop --
    // movzx/shld/shr/xor/table-xor) accounted for 9,871,370 of 15.4M
    // materialize calls, 64% of the total.
    //
    // set_flag_op() also clears cf_overlay/of_overlay, which is correct here:
    // SHLD/SHRD rewrite CF, and OF is either rewritten (count == 1) or
    // undefined. nzcv_kind/nzcv_bits must be cleared too -- they advertise a
    // carried ARM NZCV that a later Jcc would consult in preference to the
    // rflags written below.
    cpu->set_flag_op(CpuState::FlagOp::None);
    cpu->nzcv_kind = 0;
    cpu->nzcv_bits = 0;

    bool cf = (dest >> (32 - count)) & 1;
    u32 result = (dest << count) | (src >> (32 - count));

    u64 rf = cpu->flags.rflags;
    rf = (rf & ~1ULL) | (cf ? 1ULL : 0ULL);
    rf = (rf & ~(1ULL << 6)) | ((result == 0) ? (1ULL << 6) : 0ULL);
    rf = (rf & ~(1ULL << 7)) | (((result >> 31) & 1) ? (1ULL << 7) : 0ULL);
    u8 lo = result & 0xFF;
    lo ^= lo >> 4; lo ^= lo >> 2; lo ^= lo >> 1;
    rf = (rf & ~(1ULL << 2)) | ((lo & 1) == 0 ? (1ULL << 2) : 0ULL);
    // AF is cleared and OF takes the count-of-1 value for the original
    // destination whatever the count (Intel processors;
    // scalar_insn_checksum_probe --all-flags).
    rf &= ~(1ULL << 4);
    {
        bool of = ((dest >> 31) ^ (dest >> 30)) & 1;
        rf = (rf & ~(1ULL << 11)) | (of ? (1ULL << 11) : 0ULL);
    }
    cpu->flags.rflags = rf;
    cpu->set_flag_op(CpuState::FlagOp::None);
    return result;
}

extern "C" u32 jit_shrd32(CpuState* cpu, u32 dest, u32 src, u32 count) {
    count &= 31;
    if (count == 0) return dest;
    // Intel SDM Vol. 2B (SHLD/SHRD): for a non-zero count CF is the last bit
    // shifted out and SF/ZF/PF are set from the result; AF is undefined and OF
    // is defined only for count == 1. Every architecturally-defined flag is
    // rewritten below, so a pending lazy op contributes nothing that survives
    // -- only AF, and OF when count > 1, could carry over, and the SDM leaves
    // both undefined. Discard the lazy state instead of computing it.
    //
    // This was the single largest source of flag materialization measured on
    // one load: one guest RIP (a table-driven hash inner loop --
    // movzx/shld/shr/xor/table-xor) accounted for 9,871,370 of 15.4M
    // materialize calls, 64% of the total.
    //
    // set_flag_op() also clears cf_overlay/of_overlay, which is correct here:
    // SHLD/SHRD rewrite CF, and OF is either rewritten (count == 1) or
    // undefined. nzcv_kind/nzcv_bits must be cleared too -- they advertise a
    // carried ARM NZCV that a later Jcc would consult in preference to the
    // rflags written below.
    cpu->set_flag_op(CpuState::FlagOp::None);
    cpu->nzcv_kind = 0;
    cpu->nzcv_bits = 0;

    bool cf = (dest >> (count - 1)) & 1;
    u32 result = (dest >> count) | (src << (32 - count));

    u64 rf = cpu->flags.rflags;
    rf = (rf & ~1ULL) | (cf ? 1ULL : 0ULL);
    rf = (rf & ~(1ULL << 6)) | ((result == 0) ? (1ULL << 6) : 0ULL);
    rf = (rf & ~(1ULL << 7)) | (((result >> 31) & 1) ? (1ULL << 7) : 0ULL);
    u8 lo = result & 0xFF;
    lo ^= lo >> 4; lo ^= lo >> 2; lo ^= lo >> 1;
    rf = (rf & ~(1ULL << 2)) | ((lo & 1) == 0 ? (1ULL << 2) : 0ULL);
    // AF is cleared and OF takes the count-of-1 value for the original
    // operands whatever the count: the destination's top bit XOR the bit a
    // count of 1 shifts in (Intel processors; scalar_insn_checksum_probe
    // --all-flags).
    rf &= ~(1ULL << 4);
    {
        bool of = ((dest >> 31) ^ src) & 1;
        rf = (rf & ~(1ULL << 11)) | (of ? (1ULL << 11) : 0ULL);
    }
    cpu->flags.rflags = rf;
    cpu->set_flag_op(CpuState::FlagOp::None);
    return result;
}

// Unlocked CMPXCHG r/m16, r/m32, r/m64 with a memory destination. The
// destination check comes first (jit_cmpxchg_dest_faults): on a fault the
// accumulator, flags and memory are untouched and the call site exits on the
// pending raise. Flags are `accumulator - DEST`, measured on real hardware:
// tools/oracle_probe/cmpxchg_flag_probe.c and its recorded output.
extern "C" void jit_cmpxchg32(CpuState* cpu, GuestMemory* mem, u64 addr, u32 reg_val) {
    if (jit_cmpxchg_dest_faults(cpu, mem, addr, 4)) return;
    auto rm_result = mem->read_u32(addr);
    if (!rm_result.is_ok()) {
        jit_raise_guest_av(cpu, mem, addr, 4, /*is_write=*/true);
        return;
    }
    u32 rm_val = rm_result.value();
    u32 eax = static_cast<u32>(cpu->gpr.get64(static_cast<u8>(RegIndex::RAX)));

    if (eax == rm_val) {
        if (!mem->write_u32(addr, reg_val)) {
            jit_raise_guest_av(cpu, mem, addr, 4, /*is_write=*/true);
            return;
        }
    } else {
        cpu->gpr.set32(static_cast<u8>(RegIndex::RAX), rm_val);
    }
    cpu->materialize_lazy_flags();
    u32 cmp_result = eax - rm_val;
    cpu->flags.update_flags_sub(eax, rm_val, cmp_result);
    cpu->set_flag_op(CpuState::FlagOp::None);
}

extern "C" void jit_cmpxchg16(CpuState* cpu, GuestMemory* mem, u64 addr, u32 reg_val) {
    if (jit_cmpxchg_dest_faults(cpu, mem, addr, 2)) return;
    auto rm_result = mem->read_u16(addr);
    if (!rm_result.is_ok()) {
        jit_raise_guest_av(cpu, mem, addr, 2, /*is_write=*/true);
        return;
    }
    const u16 rm_val = rm_result.value();
    const u16 ax = static_cast<u16>(cpu->gpr.get64(static_cast<u8>(RegIndex::RAX)));

    if (ax == rm_val) {
        if (!mem->write_u16(addr, static_cast<u16>(reg_val))) {
            jit_raise_guest_av(cpu, mem, addr, 2, /*is_write=*/true);
            return;
        }
    } else {
        cpu->gpr.set16(static_cast<u8>(RegIndex::RAX), rm_val);
    }
    cpu->materialize_lazy_flags();
    cpu->flags.update_flags_sub(ax, rm_val, static_cast<u16>(ax - rm_val));
    cpu->set_flag_op(CpuState::FlagOp::None);
}

extern "C" void jit_cmpxchg64(CpuState* cpu, GuestMemory* mem, u64 addr, u64 reg_val) {
    if (jit_cmpxchg_dest_faults(cpu, mem, addr, 8)) return;
    auto rm_result = mem->read_u64(addr);
    if (!rm_result.is_ok()) {
        jit_raise_guest_av(cpu, mem, addr, 8, /*is_write=*/true);
        return;
    }
    const u64 rm_val = rm_result.value();
    const u64 rax = cpu->gpr.get64(static_cast<u8>(RegIndex::RAX));

    if (rax == rm_val) {
        if (!mem->write_u64(addr, reg_val)) {
            jit_raise_guest_av(cpu, mem, addr, 8, /*is_write=*/true);
            return;
        }
    } else {
        cpu->gpr.set64(static_cast<u8>(RegIndex::RAX), rm_val);
    }
    cpu->materialize_lazy_flags();
    cpu->flags.update_flags_sub(rax, rm_val, rax - rm_val);
    cpu->set_flag_op(CpuState::FlagOp::None);
}

} // namespace vitreo::cpu::jit
