// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file jit_translation_store_emit.cpp
/// @brief Capture and restore of the emitter state finalize_code consumes,
///        for the persistent translation store (translation_store.hpp).

#include "direct_access.hpp"
#include "jit_compiler.hpp"
#include "jit_compile_internal.hpp"
#include "jit_inval_stats.hpp"
#include "jit_memory_emit_internal.hpp"
#include "jit_stats.hpp"
#include "hot_block_dump.hpp"
#include "core/memory/guest_memory.hpp"
#include "core/cpu/jit/core_jit_switches.hpp"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <iterator>

namespace vitreo::cpu::jit {

void JitCompiler::capture_emission(const BasicBlock& block,
                                   StoredEmission& out) const {
    out.clear();
    out.words = m_code_buf;
    out.hot_end_pos = m_hot_end_pos;
    out.link_entry_pos = m_link_entry_pos;
    out.call_entry_pos = m_call_entry_pos;
    out.insn_pos_count = m_insn_pos_count;
    const u32 n = std::min<u32>(m_insn_pos_count, kMaxInsnArmPos);
    out.insn_arm_pos.assign(m_insn_arm_pos.begin(), m_insn_arm_pos.begin() + n);
    out.insn_arm_end.assign(m_insn_arm_end.begin(), m_insn_arm_end.begin() + n);
    out.insn_rips.assign(m_insn_rips.begin(), m_insn_rips.begin() + n);
    out.insn_flag_recovery.assign(m_insn_flag_recovery.begin(),
                                  m_insn_flag_recovery.begin() + n);
    out.insn_rsp_undo.assign(m_insn_rsp_undo.begin(), m_insn_rsp_undo.begin() + n);
    out.stencil_flag_recovery = m_stencil_flag_recovery;
    out.lean_ranges.reserve(m_lean_variant_ranges.size());
    for (const LeanVariantRange& r : m_lean_variant_ranges) {
        out.lean_ranges.push_back({r.begin, r.end, r.owner});
    }
    out.cold_lazy.reserve(m_cold_lazy_sites.size());
    for (const ColdLazySite& s : m_cold_lazy_sites) {
        out.cold_lazy.push_back({s.slot_pos, s.return_pos, s.mixed_pos, s.guard_pos,
                                 s.raise_kind, s.packed, s.config});
    }
    out.raise_entry_plain_pos = m_raise_entry_plain_pos;
    for (usize i = 0; i < m_raise_entry_restore_pos.size(); ++i) {
        out.raise_entry_restore_pos[i] = m_raise_entry_restore_pos[i];
    }
    out.links = m_emit_links;
    for (usize i = 0; i < 16; ++i) out.pin_arm[i] = m_pin_arm[i];
    out.pin_layout = m_pin_layout;
    out.native_insns = m_block_native_insns;
    out.terminal_opcode = m_block_terminal_opcode;
    out.stack_entry_load_proof = m_stack_entry_load_proof;
    out.instruction_count = block.instruction_count;
    out.ends_with_branch = block.ends_with_branch;
    out.relocs = m_ts_relocs;
    out.process_stubs = m_ts_stubs;
    out.mem_helpers = m_ts_mem_helpers;
}

namespace {

bool same_operand(const Operand& a, const Operand& b) noexcept {
    if (a.type != b.type) return false;
    if (a.type == OperandType::None) return true;
    if (is_memory_operand(a.type)) {
        return a.mem.disp == b.mem.disp && a.mem.base == b.mem.base &&
               a.mem.index == b.mem.index && a.mem.segment == b.mem.segment &&
               a.mem.scale == b.mem.scale && a.mem.vsib == b.mem.vsib &&
               a.mem.has_absolute == b.mem.has_absolute && a.mem.absolute == b.mem.absolute;
    }
    // A register index is the low byte of the word the constructor cleared.
    return a.imm == b.imm;
}

bool same_instruction(const DecodedInstruction& a, const DecodedInstruction& b) noexcept {
    const Prefixes& p = a.prefixes;
    const Prefixes& q = b.prefixes;
    return a.opcode == b.opcode && a.length == b.length && a.operand_count == b.operand_count &&
           p.lock == q.lock && p.rep == q.rep && p.repne == q.repne &&
           p.operand_size == q.operand_size && p.address_size == q.address_size &&
           p.vex == q.vex && p.vex_l == q.vex_l && p.evex == q.evex &&
           p.segment == q.segment && p.rex == q.rex && p.vex_vvvv == q.vex_vvvv &&
           std::equal(std::begin(a.operands), std::end(a.operands), std::begin(b.operands),
                      same_operand);
}

}  // namespace

bool store_bytes_decode_to(const u8* bytes, usize size, const BasicBlock& block) noexcept {
    if (size != block.byte_length || block.instruction_count == 0 ||
        block.instructions.size() != block.instruction_count) {
        return false;
    }
    MemoryByteReader reader(bytes, size);
    const DecodeMode mode = block.is_64bit ? DecodeMode::Mode64 : DecodeMode::Mode32;
    for (const DecodedInstruction& compiled : block.instructions) {
        DecodedInstruction now{};
        if (decode_instruction(reader, mode, now) != DecodeError::Success) return false;
        if (same_instruction(now, compiled)) continue;
        // A forward JMP a trace runs through is kept as a NOP over the bytes
        // it skips (decode_block_instructions, cont_decode_segment).
        const i64 gap = static_cast<i64>(compiled.length) - now.length;
        DecodedInstruction skip{};
        skip.opcode = Opcode::NOP;
        skip.length = compiled.length;
        if ((now.opcode != Opcode::JMP_REL8 && now.opcode != Opcode::JMP_REL32) || gap < 0 ||
            now.operands[0].imm != gap || !same_instruction(skip, compiled) ||
            !reader.skip(static_cast<usize>(gap))) {
            return false;
        }
    }
    return reader.position() == size;
}

GuestImageRegistry::Pages JitCompiler::ts_read_code(GuestAddr addr, u32 size,
                                                    std::vector<u8>& code,
                                                    GuestImageIdentity& image) const {
    using Pages = GuestImageRegistry::Pages;
    code.resize(size);
    if (!m_memory.fetch_bytes(addr, code.data(), size)) return Pages::None;
    // After the read: clean now is clean then, so these are the bytes an
    // earlier decode saw.
    return m_memory.images().pages_at(addr, size, image);
}

bool JitCompiler::ts_code_as_compiled(const StoredKey& key, const u8* digest,
                                      const BasicBlock& block) {
    using Pages = GuestImageRegistry::Pages;
    if ((key.flags & StoredKey::Unpacked) == 0) return true;
    GuestImageIdentity image{};
    if (ts_read_code(block.start_addr, block.byte_length, m_ts_scratch, image) !=
            Pages::Modified ||
        image.base != key.image_base || image.id != key.image_id) {
        return false;
    }
    const GuestCodeDigest now = guest_code_digest(m_ts_scratch.data(), m_ts_scratch.size());
    return std::memcmp(now.data(), digest, now.size()) == 0 &&
           store_bytes_decode_to(m_ts_scratch.data(), m_ts_scratch.size(), block);
}

bool JitCompiler::ts_capture_parts(const StoredKey& key, StoredEmission& out) {
    using Pages = GuestImageRegistry::Pages;
    out.parts.clear();
    for (const InlineCont& ic : m_inline_conts) {
        StoredPart& part = out.parts.emplace_back();
        part.start = ic.lo;
        part.first_word = static_cast<u32>(ic.first_word);
        part.stub = static_cast<u32>(ic.stub);
        part.size = static_cast<u32>(ic.hi - ic.lo);
        GuestImageIdentity image{};
        const Pages pages = ts_read_code(ic.lo, part.size, part.bytes, image);
        if ((pages != Pages::Clean && pages != Pages::Modified) ||
            image.base != key.image_base || image.id != key.image_id) {
            return false;
        }
        if (pages == Pages::Clean) continue;
        const auto seg = std::find_if(m_cont_segs.begin(), m_cont_segs.end(),
                                      [&](const BasicBlock& s) { return s.start_addr == ic.lo; });
        if (seg == m_cont_segs.end() ||
            !store_bytes_decode_to(part.bytes.data(), part.bytes.size(), *seg)) {
            return false;
        }
        const GuestCodeDigest digest = guest_code_digest(part.bytes.data(), part.bytes.size());
        part.digest = true;
        part.bytes.assign(digest.begin(), digest.end());
    }
    return true;
}

bool JitCompiler::ts_parts_current(const StoredKey& key, const StoredEmission& in,
                                   ContPlanPages& pages) {
    if (in.parts.empty()) return true;
    // Before any byte is read: an unlink after this covers them.
    m_cont_unlink_seq = unlink_sequence();
    m_cont_link_gen = s_link_generation.load(std::memory_order_acquire);
    using Pages = GuestImageRegistry::Pages;
    for (const StoredPart& part : in.parts) {
        pages.hold(part.start, part.start + part.size);
        GuestImageIdentity image{};
        if (ts_read_code(part.start, part.size, m_ts_scratch, image) !=
                (part.digest ? Pages::Modified : Pages::Clean) ||
            image.base != key.image_base || image.id != key.image_id) {
            return false;
        }
        if (part.digest) {
            const GuestCodeDigest now = guest_code_digest(m_ts_scratch.data(), part.size);
            m_ts_scratch.assign(now.begin(), now.end());
        }
        if (m_ts_scratch != part.bytes) return false;
    }
    return true;
}

const u8* JitCompiler::ts_name_code(const BasicBlock& block, GuestImageIdentity& image,
                                    bool& unpacked) {
    using Pages = GuestImageRegistry::Pages;
    const Pages pages = ts_read_code(block.start_addr, block.byte_length, m_ts_code, image);
    unpacked = pages == Pages::Modified;
    if (!unpacked && pages != Pages::Clean) return nullptr;
    if (unpacked) {
        const GuestCodeDigest digest = guest_code_digest(m_ts_code.data(), m_ts_code.size());
        m_ts_code.assign(digest.begin(), digest.end());
    }
    return m_ts_code.data();
}

void JitCompiler::ts_note_mem_helper(u32 helper_off, int width, bool is_store) {
    const StoredMemHelper h{helper_off, static_cast<u8>(width),
                            static_cast<u8>(is_store ? 1 : 0)};
    if (std::find(m_ts_mem_helpers.begin(), m_ts_mem_helpers.end(), h) ==
        m_ts_mem_helpers.end()) {
        m_ts_mem_helpers.push_back(h);
    }
}

bool JitCompiler::ts_publish_stubs(const StoredEmission& in) {
    static_assert(stored_stub::kLinkProbeKinds == kLinkProbeKinds);
    static_assert(stored_stub::kDispatchTailKinds == kDispatchTails);
    const u32 bits = in.process_stubs;
    if ((bits & stored_stub::kRaiseExit) != 0 &&
        materialize_process_raise_exit() == nullptr) {
        return false;
    }
    if ((bits & stored_stub::kCaptureCf) != 0 && materialize_capture_cf_stub() == nullptr) {
        return false;
    }
    if ((bits & stored_stub::kRsbPush) != 0 && materialize_rsb_push() == nullptr) {
        return false;
    }
    for (u32 k = 0; k < stored_stub::kLinkProbeKinds; ++k) {
        if ((bits & (1u << (stored_stub::kLinkProbeShift + k))) != 0 &&
            materialize_link_probe(static_cast<u8>(k)) == nullptr) {
            return false;
        }
    }
    for (u32 k = 0; k < stored_stub::kDispatchTailKinds; ++k) {
        if ((bits & (1u << (stored_stub::kDispatchTailShift + k))) != 0 &&
            materialize_dispatch_tail(static_cast<u8>(k)) == nullptr) {
            return false;
        }
    }
    for (u32 slot = 0; slot < stored_stub::kHotWideSlots; ++slot) {
        if ((bits & (1u << (stored_stub::kHotWideShift + slot))) == 0) continue;
        const bool is_store = (slot & 1u) != 0;
        const int width = (slot & 2u) != 0 ? 32 : 16;
        if (linear64_hot_wide_slot(is_store, width) != slot ||
            materialize_linear64_hot_helper(is_store, width) == nullptr) {
            return false;
        }
    }
    for (const StoredMemHelper& h : in.mem_helpers) {
        if (adopt_scalar_mem_helper(h.helper_off, h.width, h.is_store != 0) == nullptr) {
            return false;
        }
    }
    return true;
}

bool JitCompiler::restore_emission(const BasicBlock& block,
                                   StoredEmission& in) {
    // This runs before compile_reset_emit_state: drop whatever the previous
    // compile on this thread left. finalize_code() files m_inline_conts as
    // fail-closed sites at their word offsets; stale entries named words of an
    // unrelated block that a later unlink or link-generation bump then
    // overwrote with a B.
    m_inline_conts.clear();
    for (const StoredPart& part : in.parts) {
        InlineCont ic;
        ic.first_word = part.first_word;
        ic.stub = part.stub;
        ic.lo = part.start;
        ic.hi = part.start + part.size;
        m_inline_conts.push_back(ic);
    }
    m_cont_fallbacks.clear();
    m_cont_ic_rests.clear();
    m_cold_ic_rests.clear();
    m_ic_rest_cold_ok = false;
    m_inline_ret_misses.clear();
    m_cont_segs.clear();
    m_cont_entries.clear();
    m_trace_landings.clear();
    m_trace_exits.clear();
    m_cont_seg_next = 0;
    m_cont_want = false;
    m_cont_pending = false;
    m_in_cont_segment = false;
    if (in.insn_pos_count > kMaxInsnArmPos ||
        in.insn_arm_pos.size() != in.insn_pos_count ||
        in.insn_arm_end.size() != in.insn_pos_count ||
        in.insn_rips.size() != in.insn_pos_count ||
        in.insn_flag_recovery.size() != in.insn_pos_count ||
        in.insn_rsp_undo.size() != in.insn_pos_count ||
        in.instruction_count != block.instruction_count ||
        in.ends_with_branch != block.ends_with_branch) {
        return false;
    }
    // This is an accepted, non-shadow hit. Take its native words and leave
    // the previous scratch allocation for the next store decode to reuse.
    m_code_buf.swap(in.words);
    m_hot_end_pos = in.hot_end_pos;
    m_link_entry_pos = in.link_entry_pos;
    m_call_entry_pos = in.call_entry_pos;
    m_insn_pos_count = in.insn_pos_count;
    for (u32 i = 0; i < in.insn_pos_count; ++i) {
        m_insn_arm_pos[i] = in.insn_arm_pos[i];
        m_insn_arm_end[i] = in.insn_arm_end[i];
        m_insn_rips[i] = in.insn_rips[i];
        m_insn_flag_recovery[i] = in.insn_flag_recovery[i];
        m_insn_rsp_undo[i] = in.insn_rsp_undo[i];
    }
    m_stencil_flag_recovery = in.stencil_flag_recovery;
    m_lean_variant_ranges.clear();
    for (const StoredEmission::LeanRange& r : in.lean_ranges) {
        m_lean_variant_ranges.push_back({static_cast<usize>(r.begin),
                                         static_cast<usize>(r.end), r.owner});
    }
    m_cold_lazy_sites.clear();
    for (const StoredEmission::ColdLazy& s : in.cold_lazy) {
        m_cold_lazy_sites.push_back({static_cast<usize>(s.slot_pos),
                                     static_cast<usize>(s.return_pos),
                                     static_cast<usize>(s.mixed_pos),
                                     static_cast<usize>(s.guard_pos),
                                     s.raise_kind, s.packed, s.config});
    }
    m_raise_entry_plain_pos = static_cast<usize>(in.raise_entry_plain_pos);
    for (usize i = 0; i < m_raise_entry_restore_pos.size(); ++i) {
        m_raise_entry_restore_pos[i] = static_cast<usize>(in.raise_entry_restore_pos[i]);
    }
    m_emit_links = in.links;
    for (usize i = 0; i < 16; ++i) m_pin_arm[i] = in.pin_arm[i];
    m_pin_layout = in.pin_layout;
    m_pins_live = true;
    m_block_native_insns = in.native_insns;
    m_block_terminal_opcode = in.terminal_opcode;
    m_stack_entry_load_proof = in.stack_entry_load_proof;
    m_has_predecoded_delegate = false;
    m_delegate_sites.clear();
    m_branch_reach_exceeded = false;
    m_block_start_addr = block.start_addr;
    m_block_is_64bit = block.is_64bit;
    m_guard_first_slot = block.short_dynamic_transfer && !m_cfg.linear64_jit_view;
    m_ts_relocs = in.relocs;
    m_ts_stubs = in.process_stubs;
    m_ts_mem_helpers = in.mem_helpers;
    return true;
}

void JitCompiler::ts_fill_key(const BasicBlock& block, u64 code_hash, u64 pin_layout,
                              const GuestImageIdentity& image, bool unpacked, StoredKey& key) {
    if (m_ts_cfg_hash == 0) m_ts_cfg_hash = TranslationStore::config_hash(m_cfg) | 1;
    key = StoredKey{};
    key.start_addr = block.start_addr;
    key.code_hash = code_hash;
    key.pin_layout = pin_layout;
    key.image_base = image.base;
    key.image_id = image.id;
    key.thunk_lo = m_jit_ctx.thunk_region_lo;
    key.thunk_hi = m_jit_ctx.thunk_region_hi;
    key.cfg_hash = m_ts_cfg_hash;
    key.guest_size = block.byte_length;
    key.ir_policy = ir_key_policy();
    key.shape = StoredKey::shape_bits(block.instruction_count, block.ends_with_branch);
    u32 flags = 0;
    if (block.is_64bit) flags |= StoredKey::Is64;
    if (unpacked) flags |= StoredKey::Unpacked;
    if (m_cfg.native_ud2_enabled) flags |= StoredKey::NativeUd2;
    if (m_cfg.forward_join_state_enabled) flags |= StoredKey::ForwardJoin;
    if (m_cfg.native_callret_enabled) flags |= StoredKey::NativeCallRet;
    if (m_cfg.shadow_ret_enabled) flags |= StoredKey::ShadowRet;
    if (m_cfg.shadow_call_ind_enabled) flags |= StoredKey::ShadowCallInd;
    if (m_cfg.shadow_rspidx_enabled) flags |= StoredKey::ShadowRspIdx;
    if (direct_codegen()) flags |= StoredKey::Linear64JitView;
    if (inchain_thunks_codegen()) flags |= StoredKey::InchainThunks;
    if (s_jit_link_enabled.load(std::memory_order_acquire)) flags |= StoredKey::LinkEnabled;
    if (m_memory.is_linear()) flags |= StoredKey::LinearMemory;
    if (switches::core_jit::jit_volatile_metadata.read_now()) flags |= StoredKey::VolatileRelax;
    // A shape that does not fit the key's 16 bits is never served without a
    // decode (sidecar_shape refuses it); the decoded lookup still matches.
    if (block.decode_complete && block.instruction_count <= 0xFFFFu) {
        flags |= StoredKey::CompleteShape;
    }
    key.flags = flags;
}

void JitCompiler::ts_adopt_tier_decision(const BasicBlock& block, u64 code_hash,
                                         bool pins_live, u64 pin_layout) {
    // The same eligibility the store section applies to the compile.
    if (!pins_live || !m_tier_counted ||
        translation_store_mode() != TranslationStoreMode::Warm ||
        !TranslationStore::active() || stats::enabled() ||
        g_emit_attribution_on.load(std::memory_order_relaxed) || m_test_reach_words != 0) {
        return;
    }
    GuestImageIdentity image{};
    bool unpacked = false;
    const u8* const code = ts_name_code(block, image, unpacked);
    if (code == nullptr) return;
    // The key the declined retry stored under: the uncounted tier-0 policy.
    StoredKey key{};
    m_tier_counted = false;
    ts_fill_key(block, code_hash, pin_layout, image, unpacked, key);
    m_tier_counted = true;
    key.flags |= StoredKey::TierDeclined;
    if (!TranslationStore::contains(key, code)) return;
    // An authentic record says the IR declined this identity's tier-1
    // compile under this build and configuration (the decline is a function
    // of the identity: ir_build_block / ir_emit_feasible). Settle it as that
    // compile would have, so this one is the uncounted tier 0 it serves.
    mark_tier_declined(block.start_addr, code_hash);
    select_ir_tier(block, code_hash, true);
}

CompiledBlock* JitCompiler::compile_stored(GuestAddr addr, bool is_64bit, BasicBlock& out) {
    // VITREO_JIT_RELEASE_DECODED=0 keeps every cached block's decoded array,
    // which an adoption without a decode cannot provide.
    if (!release_decoded_enabled() ||
        !JitCompileMemo::s_compiled_memo_enabled.load(std::memory_order_acquire) ||
        translation_store_mode() != TranslationStoreMode::Warm) {
        return nullptr;
    }
    TranslationStore::StoredShape shapes[8];
    const usize n = TranslationStore::shapes_at(addr, is_64bit, shapes, std::size(shapes));
    // Only the first translation of an address in a process uses the store
    // without a decode; the exceptions (tier-1, declined) are decoded
    // compiles of a block this process already holds.
    if (n == 0 || TranslationStore::seen(addr)) return nullptr;
    const bool timing = tstats::timing();
    m_direct_given_up = m_cfg.jit_view() && direct_access_given_up();
    // Only a record of the page's own state can match (ts_name_code).
    GuestImageIdentity image{};
    const bool unpacked = m_memory.images().pages_at(addr, 1, image) ==
                          GuestImageRegistry::Pages::Modified;
    for (usize i = 0; i < n; ++i) {
        const u32 count = shapes[i].shape & 0xFFFFu;
        if (count == 0 || shapes[i].guest_size == 0 || shapes[i].unpacked != unpacked) continue;
        BasicBlock block;
        block.start_addr = addr;
        block.is_64bit = is_64bit;
        block.byte_length = shapes[i].guest_size;
        block.instruction_count = count;
        block.ends_with_branch = (shapes[i].shape & (1u << 16)) != 0;
        block.decode_complete = true;
        // The state of a compiled block after release_block_decoded(): every
        // reader that needs the array rebuilds it (and fails closed on a
        // shape mismatch, which a hit here rules out: the stored bytes equal
        // the current ones and the shape is a pure function of them).
        block.instructions_released = true;

        const u64 t0 = timing ? tstats::now_ticks() : 0;
        m_ts_outcome = TranslationOutcome::None;
        m_compile_source_changed = false;
        m_force_no_omit = false;
        m_retry_no_omit = false;
        m_force_no_elide = false;
        m_retry_no_elide = false;
        m_retry_tier0 = false;
        CompiledBlock* compiled = nullptr;
        {
            // Restored, not cleared: nothing below may leave this compiler
            // in (or out of) store-only mode for a caller.
            struct Scope {
                bool& flag;
                const bool saved;
                explicit Scope(bool& f) : flag(f), saved(f) { flag = true; }
                ~Scope() { flag = saved; }
            } scope{m_store_only};
            compiled = compile_attempt(block);
        }
        const u64 ns = timing ? tstats::ticks_to_ns(tstats::now_ticks() - t0) : 0;
        if (compiled != nullptr) {
            tstats::note_compile(m_ts_outcome, ns);
            tstats::note(tstats::Event::FastAdopt);
            if (const Byte* mapped = m_memory.host_ptr(addr, block.byte_length)) {
                compiled->hot_dump_variant = hot_dump::record_compile(
                    addr, mapped, block.byte_length, block.instruction_count, false);
            }
            if (inval_stats::g_enabled && m_emit_has_hash) {
                const int cls = inval_stats::note_compile(addr, m_emit_code_hash);
                if (cls >= 0) inval_stats::note_compile_done(cls, ns, inval_stats::kStoreHit);
            }
            out = std::move(block);
            return compiled;
        }
        tstats::note(tstats::Event::FastMiss);
        tstats::note(tstats::Event::FastMissNs, ns);
        // A sampled shadow verification, an arena deferral or a churn
        // decision is the decoded compile's to make.
        if (m_ts_force_verify_addr == addr || m_compile_deferred) break;
    }
    m_compile_deferred = false;
    return nullptr;
}

}  // namespace vitreo::cpu::jit
