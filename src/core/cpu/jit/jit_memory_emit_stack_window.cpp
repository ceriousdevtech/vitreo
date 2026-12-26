// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file jit_memory_emit_stack_window.cpp
/// @brief Emission on a stack window: one test at a block's entry in place of
///        a page check at each of its stack accesses.
///
/// What a window vouches for, and how it is taken back while the block runs,
/// is in core/memory/stack_window.hpp. Here:
///
///  * plan_stack_windows follows RSP through the decoded trace and finds the
///    interval, relative to RSP at entry, that its stack accesses touch;
///  * emit_stack_window_guard tests that interval against the window;
///  * the leaf load and store emitters hand every access they are given to
///    emit_stack_window_access, which takes the ones whose address register is
///    known to be entry RSP plus a constant inside that interval.
///
/// ORDERING is unchanged. A checked access is LDAPR / STLR; a window access is
/// LDAPUR / STLUR, which carry the same Acquire-RCpc and Release semantics
/// (Arm ARM B2.3, "Load-AcquirePC" and "Store-Release") and differ only in
/// their unscaled immediate. That immediate is what saves the address
/// arithmetic: one register, X17, holds a host address near RSP for a run of
/// accesses.
///
/// ALIGNMENT. RSP is a multiple of 8 in every program that follows the x64
/// calling convention, and only displacements that are multiples of the access
/// width are taken, so such an access lies inside one 16-byte granule and is
/// single-copy atomic. (A 16-byte access may start anywhere, as it may on x86,
/// and one that must be aligned keeps its check, once per block: every other
/// address a multiple of 16 bytes away is then aligned too. Its fence follows
/// the rule of emit_linear64_vec128_checked.) A program that does misalign RSP gets the alignment
/// fault LDAPUR / STLUR raise on a granule crossing; the fault handler leaves
/// the block and the instruction is interpreted (classify_stack_window_fault).

#include "jit_compiler.hpp"
#include "jit_compile_internal.hpp"
#include "jit_emit_internal.hpp"
#include "jit_helpers.hpp"
#include "jit_memory_emit_internal.hpp"
#include "core_jit_switches.hpp"

#include <algorithm>
#include <cassert>
#include <sys/sysctl.h>

namespace vitreo::cpu::jit {

namespace {

constexpr u8 kAnchor = StackWindowPlan::kAnchor;
constexpr u8 kRsp = static_cast<u8>(RegIndex::RSP);
constexpr i32 kUnknown = StackWindowPlan::kUnknown;

}  // namespace

bool have_lrcpc2() noexcept {
    static const bool have = [] {
        int value = 0;
        size_t size = sizeof(value);
        return sysctlbyname("hw.optional.arm.FEAT_LRCPC2", &value, &size,
                            nullptr, 0) == 0 && value != 0;
    }();
    return have;
}

namespace {

/// LDUR / STUR Qt, [X17, #disp].
[[nodiscard]] constexpr u32 vector_unscaled(bool store, u8 vt, i32 disp) noexcept {
    return (store ? 0x3C800000u : 0x3CC00000u) |
           ((static_cast<u32>(disp) & 0x1FFu) << 12) | (u32{kAnchor} << 5) | vt;
}
static_assert(vector_unscaled(false, 2, 16) == 0x3CC10222u);  // LDUR Q2,[X17,#16]

/// Whether @p insn may write RSP other than in a way rsp_change follows.
[[nodiscard]] bool may_move_rsp(const DecodedInstruction& insn) noexcept {
    const Opcode op = insn.opcode;
    if ((op >= Opcode::PUSH_R16 && op <= Opcode::PUSHFQ) ||
        (op >= Opcode::POP_R16 && op <= Opcode::POPFQ) ||
        (op >= Opcode::CALL_REL16 && op <= Opcode::CALL_M16_64)) {
        return true;
    }
    switch (op) {
    case Opcode::RET_NEAR: case Opcode::RET_NEAR_IMM16:
    case Opcode::RET_FAR: case Opcode::RET_FAR_IMM16:
    case Opcode::LEAVE: case Opcode::ENTER:
    case Opcode::IRET: case Opcode::IRETD: case Opcode::IRETQ:
        return true;
    default:
        break;
    }
    for (u8 n = 0; n < insn.operand_count; ++n) {
        const Operand& o = insn.operands[n];
        if ((o.type == OperandType::Reg8 || o.type == OperandType::Reg16 ||
             o.type == OperandType::Reg32 || o.type == OperandType::Reg64) &&
            o.reg == kRsp) {
            return true;
        }
    }
    return false;
}

/// RSP's change over @p insn, or kUnknown.
[[nodiscard]] i32 rsp_change(const DecodedInstruction& insn) noexcept {
    const Operand& op0 = insn.operands[0];
    const Operand& op1 = insn.operands[1];
    const bool rsp_dst = insn.operand_count >= 1 &&
                         op0.type == OperandType::Reg64 && op0.reg == kRsp;
    switch (insn.opcode) {
    case Opcode::PUSH_R64:
    case Opcode::PUSH_RM64:
    case Opcode::PUSH_IMM8:
    case Opcode::PUSH_IMM32:
        return insn.prefixes.operand_size ? kUnknown : -8;
    case Opcode::POP_R64:
    case Opcode::POP_RM64:
        return insn.prefixes.operand_size || rsp_dst ? kUnknown : 8;
    case Opcode::SUB_RM64_IMM8:
    case Opcode::SUB_RM64_IMM32:
    case Opcode::ADD_RM64_IMM8:
    case Opcode::ADD_RM64_IMM32: {
        if (!rsp_dst) return 0;
        const i64 imm = static_cast<i64>(op1.type == OperandType::Imm8
                                             ? static_cast<i64>(static_cast<i8>(op1.imm))
                                             : static_cast<i64>(static_cast<i32>(op1.imm)));
        const bool sub = insn.opcode == Opcode::SUB_RM64_IMM8 ||
                         insn.opcode == Opcode::SUB_RM64_IMM32;
        if (imm > (1 << 24) || imm < -(1 << 24)) return kUnknown;
        return static_cast<i32>(sub ? -imm : imm);
    }
    case Opcode::LEA_R64_M:
        if (!rsp_dst) return 0;
        if (op1.mem.base != kRsp || !op1.mem.has_base() || op1.mem.has_index() ||
            op1.mem.has_absolute || op1.mem.is_rip_relative() ||
            insn.prefixes.address_size) {
            return kUnknown;
        }
        return static_cast<i32>(op1.mem.disp);
    // RSP as a value only.
    case Opcode::MOV_R64_RM64:
    case Opcode::MOV_RM64_R64:
        return rsp_dst ? kUnknown : 0;
    case Opcode::CMP_RM64_R64:
    case Opcode::CMP_R64_RM64:
        return 0;
    default:
        return may_move_rsp(insn) ? kUnknown : 0;
    }
}

[[nodiscard]] bool is_counted_branch(Opcode op) noexcept {
    return op == Opcode::LOOP_REL8 || op == Opcode::LOOPE_REL8 ||
           op == Opcode::LOOPNE_REL8 || op == Opcode::JCXZ_REL8 ||
           op == Opcode::JECXZ_REL8 || op == Opcode::JRCXZ_REL8;
}

[[nodiscard]] int access_width(OperandType type) noexcept {
    switch (type) {
    case OperandType::Mem8: return 1;
    case OperandType::Mem16: return 2;
    case OperandType::Mem32: return 4;
    case OperandType::Mem64: return 8;
    case OperandType::Mem128: return 16;
    default: return 0;
    }
}

[[nodiscard]] bool names_memory_only(Opcode op) noexcept {
    return op == Opcode::LEA_R16_M || op == Opcode::LEA_R32_M ||
           op == Opcode::LEA_R64_M || op == Opcode::NOP_RM ||
           op == Opcode::CLFLUSH_M8;
}

/// Lowerings that form the address of their one memory operand, use it once,
/// and hold no branch around the access: the address word can go, and what
/// they leave in the anchor register is there on every path.
[[nodiscard]] bool straight_single_access(const DecodedInstruction& insn) noexcept {
    switch (insn.opcode) {
    case Opcode::MOV_R64_RM64: case Opcode::MOV_RM64_R64:
    case Opcode::MOV_R32_RM32: case Opcode::MOV_RM32_R32:
    case Opcode::MOV_RM64_IMM32: case Opcode::MOV_RM32_IMM32:
    case Opcode::MOV_R8_RM8: case Opcode::MOV_RM8_R8: case Opcode::MOV_RM8_IMM8:
    case Opcode::MOVSXD_R64_RM32:
    case Opcode::MOVSX_R64_RM8: case Opcode::MOVZX_R64_RM8:
    case Opcode::MOVSX_R64_RM16: case Opcode::MOVZX_R64_RM16:
    case Opcode::MOVZX_R32_RM8: case Opcode::MOVZX_R32_RM16:
    case Opcode::MOVSX_R32_RM8: case Opcode::MOVSX_R32_RM16:
        return true;
    case Opcode::MOVAPS_XMM_XMMM128: case Opcode::MOVAPS_XMMM128_XMM:
    case Opcode::MOVUPS_XMM_XMMM128: case Opcode::MOVUPS_XMMM128_XMM:
    case Opcode::MOVAPD_XMM_XMMM128: case Opcode::MOVAPD_XMMM128_XMM:
    case Opcode::MOVUPD_XMM_XMMM128: case Opcode::MOVUPD_XMMM128_XMM:
    case Opcode::MOVDQA_XMM_XMMM128: case Opcode::MOVDQA_XMMM128_XMM:
    case Opcode::MOVDQU_XMM_XMMM128: case Opcode::MOVDQU_XMMM128_XMM:
        return !insn.prefixes.vex && !insn.prefixes.evex;
    default:
        return false;
    }
}

/// PUSH, POP, CALL and RET keep the address in a register they go on using.
[[nodiscard]] bool straight_stack_op(const DecodedInstruction& insn) noexcept {
    switch (insn.opcode) {
    case Opcode::PUSH_R64: case Opcode::PUSH_IMM8: case Opcode::PUSH_IMM32:
    case Opcode::POP_R64: case Opcode::CALL_REL32: case Opcode::CALL_RM64:
    case Opcode::RET_NEAR: case Opcode::RET_NEAR_IMM16:
        return true;
    default:
        return false;
    }
}

}  // namespace

bool JitCompiler::stack_window_possible() const noexcept {
    return m_block_is_64bit && m_cfg.linear64 && m_cfg.linear64_hw_protect &&
           !m_cfg.linear64_jit_view && m_linear_base_pinned && m_pins_live &&
           m_pin_arm[kRsp] == REG_PIN_ESP && m_cfg.tso_mode != TsoMode::Off &&
           m_cfg.tso_use_ldapr && m_cfg.tso_scalar_stack &&
           !switches::core_jit::jit_probe_scalar_plain.enabled() &&
           !m_store_ring_stores && have_lrcpc2() &&
           m_jit_ctx.stack_window.shoot_down != nullptr;
}

namespace {

/// A branch out of the straight line, and RSP where it is taken.
struct StackEdge {
    u64 target{0};
    i32 rsp{kUnknown};
};

/// What one part of a trace does to RSP and touches through it. Offsets are
/// from RSP at the entry test that vouches for the part, which is not
/// necessarily the part's own entry.
struct StackUse {
    std::vector<i32> rsp;   ///< before each instruction; empty: not followed
    std::vector<StackEdge> edges;
    i32 end{kUnknown};      ///< behind the last instruction
    i32 lo{0};
    i32 hi{0};
    u32 count{0};           ///< accesses the test can vouch for ...
    u32 far{0};             ///< ... and those too far from it
    bool loops{false};
    bool loop_moves_rsp{false};
};

[[nodiscard]] StackUse follow_stack(const BasicBlock& block, i32 entry,
                                    bool (*ea_is_stack)(const MemoryOperand&) noexcept) {
    StackUse use;
    use.rsp.assign(block.instruction_count, kUnknown);
    std::vector<u64> rips(block.instruction_count);
    u64 at = block.start_addr;
    for (u32 i = 0; i < block.instruction_count; ++i) {
        rips[i] = at;
        at += block.instructions[i].length;
    }

    constexpr i32 kNone = kUnknown - 1;
    std::vector<i32> joined(block.instruction_count, kNone);
    i32 rsp = entry;
    bool followed = true;
    const auto touch = [&](i64 from, int width) {
        if (width == 0 || (width <= 8 && (from & (width - 1)) != 0)) return;
        if (from < -static_cast<i64>(StackWindow::kBelow) ||
            from + width > static_cast<i64>(StackWindow::kAbove)) {
            ++use.far;
            return;
        }
        use.lo = std::min(use.lo, static_cast<i32>(from));
        use.hi = std::max(use.hi, static_cast<i32>(from) + width);
        ++use.count;
    };
    for (u32 i = 0; i < block.instruction_count; ++i) {
        const DecodedInstruction& insn = block.instructions[i];
        // Reached by a branch from inside the block as well: RSP is known only
        // when both ways agree.
        if (joined[i] != kNone && joined[i] != rsp) rsp = kUnknown;
        use.rsp[i] = rsp;
        const u8 cc = jcc_condition_code(insn.opcode);
        const bool jump = insn.opcode == Opcode::JMP_REL8 || insn.opcode == Opcode::JMP_REL32;
        const bool counted = is_counted_branch(insn.opcode);
        if (cc != 0xFF || jump || counted) {
            const u64 target = rips[i] + insn.length +
                               static_cast<u64>(static_cast<i64>(insn.operands[0].imm));
            use.edges.push_back({target, rsp});
            if (target == block.start_addr) {
                use.loops = true;
                if (rsp != entry) {
                    // The lowering of LOOP and JrCXZ (compile_control_loop)
                    // always takes its native way back.
                    followed = followed && !counted;
                    use.loop_moves_rsp = true;
                }
            } else if (target > block.start_addr && target <= rips[i]) {
                // A loop into the block's middle: this walk would need a
                // second pass over what it jumps back to.
                followed = false;
            }
            for (u32 t = i + 1; t < block.instruction_count; ++t) {
                if (rips[t] != target) continue;
                if (joined[t] == kNone) joined[t] = rsp;
                else if (joined[t] != rsp) joined[t] = kUnknown;
                break;
            }
        }
        if (rsp == kUnknown) continue;
        const i32 change = rsp_change(insn);
        if (!insn.prefixes.lock && !insn.prefixes.address_size &&
            !names_memory_only(insn.opcode)) {
            for (u8 n = 0; n < insn.operand_count; ++n) {
                const Operand& o = insn.operands[n];
                const int width = access_width(o.type);
                if (width == 0 || !ea_is_stack(o.mem) || o.mem.has_index() || o.mem.vsib) {
                    continue;
                }
                touch(static_cast<i64>(rsp) + o.mem.disp, width);
            }
        }
        i32 last = change == kUnknown ? kUnknown : rsp + change;
        switch (insn.opcode) {
        case Opcode::PUSH_R64: case Opcode::PUSH_RM64:
        case Opcode::PUSH_IMM8: case Opcode::PUSH_IMM32:
            if (!insn.prefixes.operand_size) touch(static_cast<i64>(rsp) - 8, 8);
            break;
        case Opcode::CALL_REL32: case Opcode::CALL_RM64:
            if (insn.prefixes.operand_size) break;
            touch(static_cast<i64>(rsp) - 8, 8);
            last = rsp - 8;  // in the callee
            break;
        case Opcode::POP_R64: case Opcode::POP_RM64:
            if (!insn.prefixes.operand_size) touch(rsp, 8);
            break;
        case Opcode::RET_NEAR: case Opcode::RET_NEAR_IMM16:
            if (insn.prefixes.operand_size) break;
            touch(rsp, 8);
            last = rsp + 8;
            if (insn.opcode == Opcode::RET_NEAR_IMM16) {
                last += static_cast<i32>(static_cast<u16>(insn.operands[0].imm));
            }
            break;
        default:
            break;
        }
        rsp = last;
        if (rsp != kUnknown && (rsp < -(1 << 24) || rsp > (1 << 24))) rsp = kUnknown;
    }
    if (!followed) {
        use.rsp.clear();
        return use;
    }
    use.end = rsp;
    return use;
}

}  // namespace

/// One test may stand for several parts of a trace. The parts of an inlined
/// function, the code behind its CALL and the target of a followed JMP run on
/// an RSP that is still entry RSP plus a constant, and control has not left
/// the translation since the test: what was proved there holds, as it does
/// from one end of a long block to the other. A part a native CALL returns
/// into is another matter. Any amount of code ran in between, so it tests.
void JitCompiler::plan_stack_windows(const BasicBlock& block) {
    m_window = StackWindowPlan{};
    m_window_trace_start = block.start_addr;
    const usize parts = 1 + m_cont_segs.size();
    m_part_windows.assign(parts, StackWindowPlan{});
    if (!stack_window_possible() || m_residency_drop_proof ||
        block.instructions.size() != block.instruction_count) {
        return;
    }
    static const bool share = switches::core_jit::jit_stack_window_shared.enabled();
    const auto part = [&](usize k) -> const BasicBlock& {
        return k == 0 ? block : m_cont_segs[k - 1];
    };
    std::vector<StackUse> uses;
    uses.reserve(parts);
    usize head = 0;
    const auto close = [&](usize end) {
        StackUse all;
        bool loops = false;
        for (usize k = head; k < end; ++k) {
            const StackUse& use = uses[k];
            if (use.rsp.empty()) continue;
            all.lo = std::min(all.lo, use.lo);
            all.hi = std::max(all.hi, use.hi);
            all.count += use.count;
            loops = loops || (use.loops && !use.loop_moves_rsp && use.count != 0);
        }
        // The entry test is five words and a checked access five or six,
        // against one or two on the window: two accesses pay for it. A loop
        // tests once.
        if (all.count < (loops ? 1u : 2u)) return;
        for (usize k = head; k < end; ++k) {
            if (uses[k].rsp.empty()) continue;
            StackWindowPlan& w = m_part_windows[k];
            w.active = true;
            w.shared = k != head;
            w.lo = all.lo;
            w.hi = all.hi;
            w.loop_moves_rsp = uses[k].loop_moves_rsp;
            w.rsp = std::move(uses[k].rsp);
        }
    };
    for (usize k = 0; k < parts; ++k) {
        const u64 start = part(k).start_addr;
        bool shared = share && k != 0 && m_cont_entries[k - 1] != PartEntry::Return &&
                      uses[k - 1].end != kUnknown;
        // A branch from an earlier part may land on this one's start
        // (trace_landing): it has to bring the same proof and the same RSP.
        for (usize j = 0; shared && j < k; ++j) {
            for (const StackEdge& e : uses[j].edges) {
                if (e.target == start && (j < head || e.rsp != uses[k - 1].end)) {
                    shared = false;
                }
            }
        }
        StackUse use = follow_stack(part(k), shared ? uses[k - 1].end : 0, &ea_is_stack);
        // Far below the test in a nest of large frames: a test of its own.
        if (shared && use.far >= 2) {
            shared = false;
            use = follow_stack(part(k), 0, &ea_is_stack);
        }
        if (!shared && k != 0) {
            close(k);
            head = k;
        }
        uses.push_back(std::move(use));
    }
    close(parts);
}

void JitCompiler::begin_stack_window(usize part) {
    m_window = std::move(m_part_windows[part]);
    emit_stack_window_guard();
}

void JitCompiler::emit_stack_window_guard() {
    if (!m_window.active || m_window.shared) return;
    using namespace arm64;
    constexpr u32 kWindow = JIT_CTX_OFF_STACK_WINDOW;
    static_assert(offsetof(StackWindow, guard_far) == 0 &&
                  offsetof(StackWindow, guard_lo) == 8 &&
                  offsetof(StackWindow, guard_near) == 16);
    // guard_lo <= RSP <= bound, on the sign of the two differences (every
    // bound is a user address, below 2^63). No flags: a linked predecessor's
    // may be live.
    [[maybe_unused]] const usize start = m_code_buf.size();
    if (m_window.hi <= static_cast<i32>(StackWindow::kNear)) {
        emit(ldp_x_off(8, 3, REG_JIT_CTX, (kWindow + 8) / 8));
    } else {
        emit(ldp_x_off(3, 8, REG_JIT_CTX, kWindow / 8));
    }
    emit(sub_x(8, REG_PIN_ESP, 8));
    emit(sub_x(3, 3, REG_PIN_ESP));
    emit(orr_x(8, 8, 3));
    if (m_far_window) emit(tbz(8, 63, 2 * sizeof(u32)));
    const usize test = m_code_buf.size();
    emit(0);  // TBNZ X8, #63, .near_an_end
    assert(m_far_window || m_code_buf.size() == start + StackWindowPlan::kGuardWords);

    std::vector<ColdArmEntry> entries;
    entries.push_back({test, [this, test](i32 disp) {
        const usize to = test + static_cast<usize>(disp / 4);
        if (m_far_window) return b_imm(cold_branch_disp(test, to, 26, "stack window guard"));
        if (to - test >= (1u << 13)) {
            m_retry_far_window = true;  // compile_finish_block gives this up
            return u32{0};
        }
        return tbnz(8, 63, cold_branch_disp(test, to, 14, "stack window guard"));
    }});
    const auto body = [this, lo = m_window.lo, hi = m_window.hi,
                       pins = pin_arm_map(), start = m_block_start_addr,
                       trace = m_window_trace_start]() {
        const std::array<u8, 16> saved = pin_arm_map();
        set_pin_arm_map(pins);
        // The interval this block touches: X8 up to X3.
        if (lo < 0) emit(sub_x_imm(8, REG_PIN_ESP, static_cast<u32>(-lo)));
        else emit(mov_x(8, REG_PIN_ESP));
        emit(add_x_imm(3, REG_PIN_ESP, static_cast<u32>(hi)));
        // The stub compares it with the whole window, and looks for a new one
        // when it is outside: another stack, one that grew, or a window taken
        // back.
        emit(0xF81F0FFEu);  // STR X30, [SP, #-16]!
        emit(ldr_x_uoff(16, REG_JIT_CTX,
                        (kWindow + static_cast<u32>(offsetof(StackWindow, refresh_stub))) >> 3));
        emit(0xD63F0200u);  // BLR X16
        emit(0xF84107FEu);  // LDR X30, [SP], #16
        const usize refreshed = m_code_buf.size();
        emit(0);  // CBNZ X8, .resume
        // The touched bytes are not all plain read-write memory (a guard page,
        // a watched page, code on the stack). Nothing of this part has run: the
        // interpreter takes its first instruction, and a block this keeps
        // happening to is recompiled without a window (note_stack_proof_deopt).
        // A later part names the trace: RIP says only where to go on.
        if (trace != start) {
            constexpr u32 kRefused = offsetof(JitContext, window_refused_block);
            static_assert(kRefused % 8 == 0 && kRefused / 8 < 4096);
            emit_mov_imm64(16, static_cast<i64>(trace));
            emit(str_x_uoff(16, REG_JIT_CTX, kRefused >> 3));
        }
        emit(str_w_uoff(31, REG_CPU_STATE, jit_iters_offset() >> 2));
        emit_update_rip(start);
        emit_epilogue(JitExecResult::Unsupported);
        const usize resume = m_code_buf.size();
        m_code_buf[refreshed] = cbnz_x(8, static_cast<i32>(resume - refreshed) * 4);
        set_pin_arm_map(saved);
    };
    defer_cold_arm(std::move(entries), body, /*semantic_helper=*/false,
                   /*calls_helper=*/false);
}

void JitCompiler::stack_window_begin_instruction(const DecodedInstruction& insn,
                                                 u32 index) {
    StackWindowPlan& w = m_window;
    if (!w.active) return;
    w.ea = {};
    w.current = w.rsp_before(index);
    // (Under a 67h prefix [ESP + d] is another address than [RSP + d].)
    w.pin = {w.current != kUnknown && !insn.prefixes.address_size, REG_PIN_ESP, false,
             w.current, m_code_buf.size()};
    w.single = straight_single_access(insn);
    w.straight = w.single || straight_stack_op(insn);
}

void JitCompiler::stack_window_note(u8 reg, i32 offset, bool only_use) {
    StackWindowPlan& w = m_window;
    if (!w.active || offset == kUnknown) return;
    StackWindowPlan::Note& note = reg == REG_PIN_ESP ? w.pin : w.ea;
    note = {true, reg, only_use, offset, m_code_buf.size()};
}

bool JitCompiler::register_written_since(usize pos, u8 reg) const noexcept {
    if (pos > m_code_buf.size()) return true;
    for (usize i = pos; i < m_code_buf.size(); ++i) {
        if (reg == kAnchor ? word_ends_anchor(m_code_buf[i])
                           : word_may_write(m_code_buf[i], reg)) {
            return true;
        }
    }
    return false;
}

StackWindowPlan::Note* JitCompiler::stack_window_address(u8 reg) {
    StackWindowPlan& w = m_window;
    if (!w.active) return nullptr;
    StackWindowPlan::Note& note = reg == REG_PIN_ESP && !w.ea_is(reg) ? w.pin : w.ea;
    if (!note.valid || note.reg != reg || register_written_since(note.pos, reg)) return nullptr;
    return &note;
}

bool JitCompiler::stack_window_aligned16(u8 reg) {
    const StackWindowPlan::Note* const note = stack_window_address(reg);
    return note != nullptr && m_window.aligned.valid &&
           ((note->offset - m_window.aligned.offset) & 15) == 0;
}

void JitCompiler::stack_window_note_aligned16(StackWindowPlan::Note* note) {
    if (note == nullptr) return;
    // The check's cold side reads the address, and it raises: what goes on
    // past the check is the path that branched nowhere.
    note->only_use = false;
    note->pos = m_code_buf.size();
    if (m_window.straight) m_window.aligned = {true, note->offset};
}

bool JitCompiler::emit_stack_window_access(u8 value, u8 addr, int width, bool store,
                                           bool aligned16) {
    using namespace arm64;
    StackWindowPlan& w = m_window;
    const bool vector = width == 16;
    if (!vector && value == kAnchor) return false;
    const StackWindowPlan::Note* const found = stack_window_address(addr);
    if (found == nullptr) return false;
    const StackWindowPlan::Note note = *found;
    const i32 offset = note.offset;
    if (offset < w.lo || offset + width > w.hi || (!vector && (offset & (width - 1)) != 0)) {
        return false;
    }

    // The address word, when it is the last one emitted and nothing else reads
    // its result: `ADD/SUB Xaddr, Xsrc, #imm`.
    u8 source = addr;
    i32 disp = 0;
    bool drop = false;
    // Only inside this guest instruction: the words of the one before it are
    // its fault range already.
    const usize first = m_insn_pos_count != 0 ? m_insn_arm_pos[m_insn_pos_count - 1] : 0;
    if (note.only_use && note.pos == m_code_buf.size() && m_code_buf.size() > first) {
        const u32 word = m_code_buf.back();
        const bool add = (word & 0xFFC00000u) == 0x91000000u;
        const bool sub = (word & 0xFFC00000u) == 0xD1000000u;
        if ((add || sub) && (word & 31u) == addr && ((word >> 5) & 31u) != 31u) {
            const i32 imm = static_cast<i32>((word >> 10) & 0xFFFu);
            source = static_cast<u8>((word >> 5) & 31u);
            disp = add ? imm : -imm;
            drop = true;
        }
    }
    if (drop) m_code_buf.pop_back();
    const auto unscaled = [](i32 d) { return d >= -256 && d <= 255; };
    const bool fence = vector && vector_access_fenced(store);
    // vector_store_order. RSP is a multiple of 8, or the first STLUR that
    // crosses 16 bytes faults and the block gives up its window. (A run of
    // MOVAPS saves gains nothing from the STADDL form: the stack is in the L1
    // cache.)
    const bool halves = vector && store && !aligned16 && (offset & 7) == 0 &&
                        vector_store_order(false) == VecStoreOrder::Halves;
    const auto access = [&](i32 at) {
        if (!vector) {
            emit(ordered_unscaled(store, value, kAnchor, at, width));
            return;
        }
        if (halves && at <= 247) {
            emit(fmov_x_from_d(8, value));
            emit(ordered_unscaled(true, 8, kAnchor, at, 8));
            emit(umov_x_d(8, value, 1));
            emit(ordered_unscaled(true, 8, kAnchor, at + 8, 8));
            return;
        }
        if (store && fence) emit_vector_tso_fence();
        emit(vector_unscaled(store, value, at));
        if (!store && fence) emit_vector_tso_fence();
    };

    StackWindowPlan::Anchor& a = w.anchor;
    if (a.valid && register_written_since(a.pos, kAnchor)) a.valid = false;
    const i32 delta = a.valid ? offset - a.offset : 0;
    if (a.valid && unscaled(delta)) {
        access(delta);
    } else if (a.valid && delta > -4096 && delta < 4096) {
        emit(delta > 0 ? add_x_imm(kAnchor, kAnchor, static_cast<u32>(delta))
                       : sub_x_imm(kAnchor, kAnchor, static_cast<u32>(-delta)));
        a.offset = offset;
        access(0);
    } else if (drop && unscaled(disp)) {
        emit(add_x(kAnchor, REG_LINEAR_BASE, source));
        a.offset = offset - disp;
        access(disp);
    } else {
        if (drop) {
            emit(disp >= 0 ? add_x_imm(addr, source, static_cast<u32>(disp))
                           : sub_x_imm(addr, source, static_cast<u32>(-disp)));
        }
        emit(add_x(kAnchor, REG_LINEAR_BASE, addr));
        a.offset = offset;
        access(0);
    }
    // An anchor set up inside a lowering that may branch around it is not
    // there for the next instruction.
    a.valid = w.straight;
    a.pos = m_code_buf.size();
    m_esp_frame_live = false;
    return true;
}

void JitCompiler::plan_stack_window_values(const ir::IrBlock& block,
                                           const BasicBlock& source) {
    m_window_value_offset.clear();
    m_window_value_uses.clear();
    if (!m_window.active) return;
    m_window_value_offset.assign(block.next_value, kUnknown);
    m_window_value_uses.assign(block.next_value, 0);
    i32 rsp = m_window.rsp_before(0);
    const auto constant = [&](const ir::Operand& o, i64& out) {
        if (o.kind != ir::OperandKind::Value) return false;
        for (const ir::Inst& def : block.insts) {
            if (def.result != o.as_value() || !def.defines_value()) continue;
            if (def.op != ir::Op::Const) return false;
            out = static_cast<i64>(def.operands[0].payload);
            return true;
        }
        return false;
    };
    const auto offset_of = [&](const ir::Operand& o) {
        return o.kind == ir::OperandKind::Value && o.as_value() < block.next_value
                   ? m_window_value_offset[o.as_value()] : kUnknown;
    };
    for (const ir::Inst& in : block.insts) {
        for (u32 n = 0; n < in.operand_count; ++n) {
            if (in.operands[n].kind == ir::OperandKind::Value &&
                in.operands[n].as_value() < block.next_value) {
                ++m_window_value_uses[in.operands[n].as_value()];
            }
        }
        i64 value = 0;
        bool known = false;
        switch (in.op) {
        case ir::Op::GprRead: {
            const ir::GuestReg r = in.operands[0].as_gpr();
            if (r.index == kRsp && r.width == ir::Type::I64 && rsp != kUnknown) {
                value = rsp;
                known = true;
            }
            break;
        }
        case ir::Op::Lea:
            if (in.type == ir::Type::I64 && in.operands[1].kind == ir::OperandKind::None &&
                offset_of(in.operands[0]) != kUnknown) {
                value = i64{offset_of(in.operands[0])} + static_cast<i64>(in.operands[3].payload);
                known = true;
            }
            break;
        case ir::Op::Add:
        case ir::Op::Sub: {
            i64 imm = 0;
            if (in.type == ir::Type::I64 && offset_of(in.operands[0]) != kUnknown &&
                constant(in.operands[1], imm) && imm > -(1 << 24) && imm < (1 << 24)) {
                value = i64{offset_of(in.operands[0])} + (in.op == ir::Op::Add ? imm : -imm);
                known = true;
            }
            break;
        }
        case ir::Op::Join: {
            // Reached over a branch as well, on which RSP may be another.
            // follow_stack has compared the ways.
            u32 index = 0;
            for (u64 at = source.start_addr; index < source.instruction_count &&
                                             at != in.guest_rip; ++index) {
                at += source.instructions[index].length;
            }
            rsp = m_window.rsp_before(index);
            break;
        }
        case ir::Op::GprWrite: {
            const ir::GuestReg r = in.operands[0].as_gpr();
            if (ir::architectural_gpr(r.width, r.index) == kRsp) {
                rsp = r.width == ir::Type::I64 ? offset_of(in.operands[1]) : kUnknown;
            }
            break;
        }
        default:
            break;
        }
        if (known && in.defines_value() && value > -(1 << 24) && value < (1 << 24)) {
            m_window_value_offset[in.result] = static_cast<i32>(value);
        }
    }
}

void JitCompiler::note_stack_window_operand(const MemoryOperand& mem) {
    // POP [RSP + d] forms its address after RSP has moved (Intel SDM Vol. 2B,
    // POP): what is known about RSP is good only while nothing wrote it.
    const StackWindowPlan::Note& rsp = m_window.pin;
    if (!m_window.active || !rsp.valid || !ea_is_stack(mem) ||
        register_written_since(rsp.pos, REG_PIN_ESP)) {
        return;
    }
    stack_window_note(9, rsp.offset + static_cast<i32>(mem.disp), m_window.single);
}

void JitCompiler::note_stack_window_address(u32 value, u8 reg) {
    if (!m_window.active) return;
    m_window.ea = {};
    m_window.pin = {};
    // The optimizing tier emits a memory operation as a straight line.
    m_window.straight = true;
    if (value >= m_window_value_offset.size() || m_window_value_offset[value] == kUnknown) {
        return;
    }
    m_window.ea = {true, reg, m_window_value_uses[value] == 1,
                   m_window_value_offset[value], m_code_buf.size()};
}

}  // namespace vitreo::cpu::jit
