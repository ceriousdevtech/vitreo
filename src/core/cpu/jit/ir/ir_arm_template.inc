// SPDX-License-Identifier: LGPL-2.1-only
// Included by ir_emit_snapshot.cpp after IrSnapshotEmitState is defined.
// A template is a copy of one successful lowering, before any placement,
// branch fixup, link patching or lazy stub generation. Only the register
// plan and the straight-line prefix travel between blocks.
struct JitCompiler::IrArmTemplate {
    using State = IrSnapshotEmitState;
    std::vector<ir::Inst> ops;
    IrSnapshotPlan plan;
    std::vector<State::Patch> patches;
    std::vector<u32> words, begin, end;
    std::vector<i8> undo;
    std::vector<u8> lengths;
    std::array<u8, 16> pins{};
    std::array<State::WrittenReg, 16> written{};
    std::vector<State::ColdExit> exits;
    // Branches to the terminal instruction, which is emitted for every block.
    std::vector<State::JoinEdge> joins;
    std::vector<ColdMemStub> stubs;
    std::vector<FieldAccessPlan::Arm> field_arms;
    LazyFlagState flags;
    u32 owed_recipe{};
    u64 pc{};
    usize start{}, stop{};
    bool links{};

    static bool forward_exit(const JitCompiler &jit, u64 target) {
        return target > jit.m_block_start_addr &&
               !(target >= jit.m_jit_ctx.thunk_region_lo && target < jit.m_jit_ctx.thunk_region_hi);
    }

    // Only scalar operations with no embedded control transfers or
    // helpers. The memory emitter defers each miss to a POD ColdMemStub.
    static bool supported(const JitCompiler &jit, u64 terminal) {
        for (const auto &in : jit.m_ir_block.insts) {
            if (in.guest_rip == terminal) continue;
            switch (in.op) {
            case ir::Op::Const:
            case ir::Op::GprRead:
            case ir::Op::GprWrite:
            case ir::Op::Lea:
            case ir::Op::Sext:
            case ir::Op::Mul:
            case ir::Op::Trunc:
            case ir::Op::And:
            case ir::Op::Or:
            case ir::Op::Xor:
            case ir::Op::Add:
            case ir::Op::Sub:
            case ir::Op::Sar:
            case ir::Op::Shr:
            case ir::Op::Shl:
                break;
            case ir::Op::DefFlags:
                if (ir_is_cf_merge(in)) return false;
                break;
            case ir::Op::Load:
            case ir::Op::Store:
                if (in.mem.width == ir::Type::V128) return false;
                break;
            case ir::Op::CondExit:
                if (!forward_exit(jit, in.branch.target)) return false;
                break;
            default:
                return false;
            }
        }
        return true;
    }

    // The full verified IR (including the terminal instruction) controls
    // allocation. Normalize only relocatable RIPs and captured immediates.
    // Comparing typed fields also ignores indeterminate structure padding.
    bool matches(const JitCompiler &jit, const BasicBlock &block, u64 terminal) const {
        const auto &ir = jit.m_ir_block;
        if (ops.size() != ir.insts.size() || plan.loc.size() != ir.next_value ||
            pins != jit.pin_arm_map() || lengths.size() != block.instruction_count ||
            links != s_jit_link_enabled.load(std::memory_order_acquire))
            return false;
        for (usize i = 0; i < lengths.size(); ++i)
            if (lengths[i] != block.instructions[i].length) return false;
        const u64 delta = block.start_addr - pc;
        usize p = 0;
        for (usize i = 0; i < ops.size(); ++i) {
            auto x = ir.insts[i];
            const auto &y = ops[i];
            if (x.guest_rip == terminal) {
                if (x.op == ir::Op::Jmp) {
                    x.branch.target = y.branch.target;
                    if (x.branch.return_site != ir::kInvalidRip) x.branch.return_site -= delta;
                }
                if (x.op == ir::Op::Const && x.type == ir::Type::I64 &&
                    x.operands[0].payload == ir.insts.back().branch.return_site &&
                    ir.insts.back().branch.return_site != ir::kInvalidRip) {
                    if (!x.operands[0].payload || !y.operands[0].payload) return false;
                    x.operands[0].payload -= delta;
                }
            } else if (x.op == ir::Op::CondExit) {
                if (!forward_exit(jit, x.branch.target)) return false;
                x.branch.target -= delta;
                if (x.branch.fallthrough != ir::kInvalidRip) x.branch.fallthrough -= delta;
            }
            if (p < patches.size() && patches[p].index == i) {
                const auto &patch = patches[p++];
                const auto v = x.operands[0].payload;
                u32 tmp[4];
                if (!v ||
                    (patch.add ? v >= 4096 : encode_mov_imm64(patch.dst, v, tmp) != patch.size))
                    return false;
                x.operands[0].payload = y.operands[0].payload;
            }
            x.guest_rip -= delta;
            if (x != y) return false;
        }
        return true;
    }

    static bool can_record(const JitCompiler &jit) {
        return !jit.m_stack_entry_load_proof && !jit.m_span_stack_proof && !jit.m_window.active &&
               !jit.m_in_cont_segment &&
               jit.m_insn_pos_count == 0 && jit.m_cold_mem_stubs.empty() && !jit.m_xmm_cache &&
               !jit.m_const_ea.valid && !jit.m_flags.stub_spill_nzcv &&
               jit.m_flags.nzcv_hold_depth == 0 && jit.m_deferred_cold_arms.empty() &&
               jit.m_field.arms.empty() && !jit.m_field.shared.valid;
    }
    bool can_replay(const JitCompiler &jit) const {
        return start == jit.m_code_buf.size() && can_record(jit);
    }

    // A variable literal must have exactly one user. Never generalize
    // an address constant, a flag input or an implicit zero register.
    static bool single_use(const ir::IrBlock &ir, const State::Patch &patch) {
        const auto &def = ir.insts[patch.index];
        if (def.op != ir::Op::Const || def.type != (patch.add ? ir::Type::I32 : ir::Type::I64))
            return false;
        unsigned uses = 0;
        for (const auto &in : ir.insts) {
            for (u32 j = 0; j < in.operand_count; ++j) {
                if (in.operands[j].kind != ir::OperandKind::Value ||
                    in.operands[j].as_value() != def.result)
                    continue;
                if (j != 1 || in.op != (patch.add ? ir::Op::Add : ir::Op::GprWrite)) return false;
                ++uses;
            }
        }
        return uses == 1;
    }

    void capture(const JitCompiler &jit, const State &s, const BasicBlock &block, usize entry,
                 usize op, u64 rip) {
        const u32 n = block.instruction_count - 1;
        if (s.pending_record.valid || jit.m_flags.helper_blr_this_insn || jit.m_const_ea.valid ||
            !jit.m_deferred_cold_arms.empty() || jit.m_insn_pos_count != n ||
            rip != s.ir_block.insts.back().guest_rip || !s.join_stubs.empty() ||
            std::any_of(s.cold_exits.begin(), s.cold_exits.end(),
                        [](const auto &e) { return e.arm < 0; }) ||
            std::any_of(s.join_edges.begin(), s.join_edges.end(),
                        [](const auto &e) { return e.arm < 0; }))
            return;
        start = entry;
        stop = op;
        pc = block.start_addr;
        pins = jit.pin_arm_map();
        links = s_jit_link_enabled.load(std::memory_order_acquire);
        ops = s.ir_block.insts;
        plan = s.plan;
        words.assign(jit.m_code_buf.data() + entry, jit.m_code_buf.data() + jit.m_code_buf.size());
        written = s.written;
        flags = jit.m_flags;
        owed_recipe = s.owed_recipe;
        stubs = jit.m_cold_mem_stubs;
        field_arms = jit.m_field.arms;
        exits = s.cold_exits;
        joins = s.join_edges;
        lengths.clear();
        for (u32 j = 0; j <= n; ++j)
            lengths.push_back(block.instructions[j].length);
        begin.assign(jit.m_insn_arm_pos.begin(), jit.m_insn_arm_pos.begin() + n);
        end.assign(jit.m_insn_arm_end.begin(), jit.m_insn_arm_end.begin() + n);
        undo.assign(jit.m_insn_rsp_undo.begin(), jit.m_insn_rsp_undo.begin() + n);
        patches.clear();
        for (auto patch : s.patches) {
            if (!single_use(s.ir_block, patch)) continue;
            patch.pos -= entry;
            patches.push_back(patch);
        }
        std::sort(patches.begin(), patches.end(),
                  [](const auto &a, const auto &b) { return a.index < b.index; });
    }

    void replay(JitCompiler &jit, State &s, usize &op, u64 &rip) const {
        auto &code = jit.m_code_buf;
        code.insert(code.end(), words.begin(), words.end());
        for (const auto &patch : patches) {
            const auto v = s.ir_block.insts[patch.index].operands[0].payload;
            auto *w = code.data() + start + patch.pos;
            if (patch.add)
                *w = arm64::add_w_imm(patch.dst, patch.src, static_cast<u32>(v));
            else {
                u32 tmp[4];
                encode_mov_imm64(patch.dst, v, tmp);
                std::copy_n(tmp, patch.size, w);
            }
        }
        jit.m_cold_mem_stubs = stubs;
        jit.m_field.arms = field_arms;
        s.cold_exits = exits;
        for (auto &e : s.cold_exits)
            e.target += rip - pc;
        s.join_edges = joins;
        for (auto &e : s.join_edges)
            e.target += rip - pc;
        s.written = written;
        s.loc = plan.loc;
        s.mat_seg = plan.mat_seg;
        jit.m_flags = flags;
        s.owed_recipe = owed_recipe;
        const auto n = static_cast<u32>(begin.size());
        for (u32 i = 0; i < n; ++i) {
            jit.m_insn_arm_pos[i] = begin[i];
            jit.m_insn_arm_end[i] = end[i];
            jit.m_insn_rsp_undo[i] = undo[i];
            jit.m_insn_rips[i] = rip;
            rip += lengths[i];
        }
        jit.m_insn_pos_count = n;
        jit.m_block_native_insns += n;
        op = stop;
    }
};

bool JitCompiler::ir_template_plan(const BasicBlock &block) {
    m_ir_template_hit = nullptr;
    m_ir_template_fill = nullptr;
    static const bool enabled = switches::core_jit::jit_ir_templates.enabled();
    const auto &ops = m_ir_block.insts;
    const u32 count = block.instruction_count;
    if (!enabled || !(block.traced_distant_guard || block.short_dynamic_transfer) ||
        !block.is_64bit || count < 4 || count > 64 || ops.empty() || ops.size() > 256 ||
        !(ops.back().op == ir::Op::Jmp || ops.back().op == ir::Op::JmpIndirect) ||
        !m_cfg.linear64 || !m_cfg.linear64_hw_protect ||
        !m_linear_base_pinned || !m_pins_live || m_in_cont_segment || image_emit_thread() ||
        m_store_ring_stores || m_attr_on || stats::enabled() || coverage::enabled() ||
        ir_const_bitmask_on() || block.start_addr != m_block_start_addr ||
        block.start_addr + block.byte_length < block.start_addr)
        return false;
    const auto terminal =
        block.start_addr + block.byte_length - block.instructions[count - 1].length;
    if (ops.back().guest_rip != terminal) return false;
    auto &slot = m_ir_templates[(ops.size() + count * 3) % m_ir_templates.size()];
    if (slot && slot->matches(*this, block, terminal)) {
        m_ir_plan = slot->plan;
        for (const auto &in : ops)
            if (in.op == ir::Op::Const) m_ir_plan.remat_bits[in.result] = in.operands[0].payload;
        m_ir_template_hit = slot.get();
        return true;
    }
    if (IrArmTemplate::supported(*this, terminal)) {
        if (!slot) slot = std::make_shared<IrArmTemplate>();
        m_ir_template_fill = slot.get();
    }
    return false;
}
