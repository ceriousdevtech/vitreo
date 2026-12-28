// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file stage_b1_inline_block_link.cpp
/// @brief Block exits and block linking of the JIT compiler
///
/// Emits the tail of a block: inline block-link tails for direct, indirect,
/// call and return transfers with a direct patch of the link site, the
/// return-stack-buffer push, shared continue exits, API-call exits and their
/// cold stubs, link probes, and exit-reason and link-hit counters.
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
#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <unordered_map>
#include <vector>
///   X30 = LR (saved/restored in prologue/epilogue for BLR calls)

#include "jit_compiler.hpp"
#include "core/cpu/decode/guest_mapped_reader.hpp"
#include "core/cpu/jit/core_jit_switches.hpp"
#include "jit_emit_internal.hpp"
#include "jit_code_arena.hpp"
#include "jit_stats.hpp"
#include "stencils.hpp"
#include "jit_helpers.hpp"
#include "jit_split_layout.hpp"
#include "idiom_detector.hpp"
#include "linear_fault.hpp"
#include "../../memory/jit_region_registry.hpp"
#include "../../memory/mem_watch.hpp"

#include <atomic>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <string>
#include <sys/mman.h>
#include <pthread.h>
#include <libkern/OSCacheControl.h>

namespace vitreo::cpu::jit {

bool JitCompiler::l1_way1_fallthrough_enabled() noexcept {
    static const bool on = switches::core_jit::jit_l1_way1_fallthrough.enabled();
    return on;
}

namespace {

bool can_duplicate_l1_suffix(u32* words, usize count) noexcept {
    // All words stay on the same side, so this validates without modifying
    // them. Reject future outbound PC-relative references (including ADR or
    // literal loads); callers then retain the original branch-to-hit path.
    // The null-code and hop-cap branches are still placeholders and their
    // copies are independently patched to the existing fallback below.
    return JitCompiler::l1_way1_fallthrough_enabled() &&
           relocate_split_branches(words, count, count, 0);
}

constexpr u32 rsb_base_off() noexcept {
    return static_cast<u32>(offsetof(JitContext, rsb));
}
constexpr u32 rsb_top_off() noexcept {
    return static_cast<u32>(offsetof(JitContext, rsb_top));
}
constexpr u32 sticky_rip_off() noexcept {
    return static_cast<u32>(offsetof(JitContext, ret_sticky_rip));
}
constexpr u32 sticky_host_off() noexcept {
    return static_cast<u32>(offsetof(JitContext, ret_sticky_host));
}
constexpr u32 sticky_i_off() noexcept {
    return static_cast<u32>(offsetof(JitContext, ret_sticky_i));
}
constexpr u32 cont_sticky_rip_off() noexcept {
    return static_cast<u32>(offsetof(JitContext, cont_sticky_rip));
}
constexpr u32 cont_sticky_host_off() noexcept {
    return static_cast<u32>(offsetof(JitContext, cont_sticky_host));
}
constexpr u32 cont_sticky_i_off() noexcept {
    return static_cast<u32>(offsetof(JitContext, cont_sticky_i));
}

static_assert((rsb_base_off() & 7) == 0, "JitContext::rsb must be 8-aligned");
static_assert(sizeof(JitContext::RsbEntry) == 16,
              "RsbEntry must be 16 bytes for idx<<4 addressing");
static_assert((JitContext::kRsbDepth & (JitContext::kRsbDepth - 1)) == 0,
              "kRsbDepth must be a power of two");
static_assert((rsb_top_off() & 3) == 0, "rsb_top must be 4-byte aligned");
static_assert((rsb_top_off() >> 2) < 4096, "rsb_top must fit ldr_w_uoff");
static_assert((sticky_rip_off() & 7) == 0, "ret_sticky_rip must be 8-aligned");
static_assert((sticky_host_off() & 7) == 0, "ret_sticky_host must be 8-aligned");
static_assert((sticky_rip_off() >> 3) < 4096, "ret_sticky_rip[0] must fit ldr_x_uoff");
static_assert(((sticky_rip_off() + 8) >> 3) < 4096,
              "ret_sticky_rip[1] must fit ldr_x_uoff");
static_assert((sticky_host_off() >> 3) < 4096,
              "ret_sticky_host[0] must fit ldr_x_uoff");
static_assert(((sticky_host_off() + 8) >> 3) < 4096,
              "ret_sticky_host[1] must fit ldr_x_uoff");
static_assert((sticky_i_off() & 3) == 0, "ret_sticky_i must be 4-byte aligned");
static_assert((sticky_i_off() >> 2) < 4096, "ret_sticky_i must fit ldr_w_uoff");
static_assert((cont_sticky_rip_off() & 7) == 0,
              "cont_sticky_rip must be 8-aligned");
static_assert((cont_sticky_host_off() & 7) == 0,
              "cont_sticky_host must be 8-aligned");
static_assert((cont_sticky_rip_off() >> 3) < 4096,
              "cont_sticky_rip[0] must fit ldr_x_uoff");
static_assert(((cont_sticky_rip_off() + 8) >> 3) < 4096,
              "cont_sticky_rip[1] must fit ldr_x_uoff");
static_assert((cont_sticky_host_off() >> 3) < 4096,
              "cont_sticky_host[0] must fit ldr_x_uoff");
static_assert(((cont_sticky_host_off() + 8) >> 3) < 4096,
              "cont_sticky_host[1] must fit ldr_x_uoff");
static_assert((cont_sticky_i_off() & 3) == 0,
              "cont_sticky_i must be 4-byte aligned");
static_assert((cont_sticky_i_off() >> 2) < 4096,
              "cont_sticky_i must fit ldr_w_uoff");

// Measurement gate: VITREO_JIT_SHARED_EXITS=0 emits every tail inline again,
// so a single binary can be A/B'd on a real guest without a second build.
// Default ON. Off is a strictly larger, behaviourally identical translation.
static bool shared_exits_enabled() noexcept {
    static const bool on = switches::core_jit::jit_shared_exits.enabled();
    return on;
}

// DIAGNOSTIC gate for the dispatcher exit-reason histogram and the linked-tail
// hit counters. Process-wide and resolved exactly once, so every block in the
// process is instrumented the same way -- a block compiled before the perf
// window opens still stores its reason, which a compile-time gate on
// perf_window_active() would silently miss.
//
// OFF (the default) emits not one extra instruction and not one extra byte of
// generated code: the translation is byte-identical to a build without this
// diagnostic. ON costs 2 ARM instructions on a dispatcher-exit path (never on
// a successful linked hop) and 3 ARM instructions per successful RET /
// indirect hop, all flag-neutral.
static bool jit_exit_stats_enabled() noexcept {
    static const bool on = [] {
        if (const char* v = std::getenv("VITREO_JIT_EXIT_STATS")) {
            return v[0] != '0';
        }
        // The histogram is only ever *reported* through the perf window, so
        // follow it by default rather than making the user set two variables.
        const char* w = std::getenv("VITREO_PERF_WINDOW");
        return w != nullptr && w[0] != '\0';
    }();
    return on;
}

} // namespace

void JitCompiler::emit_exit_reason(JitExitReason reason) {
    AttrScope attr_scope(*this, EmitAttribution::ExitDispatch);
    if (!jit_exit_stats_enabled()) return;
    using namespace arm64;
    constexpr u32 off = static_cast<u32>(offsetof(JitContext, exit_reason));
    static_assert((off & 3) == 0, "exit_reason must be 4-byte aligned");
    static_assert((off >> 2) < 4096, "exit_reason must fit str_w_uoff");
    static_assert(static_cast<u32>(JitExitReason::Count) <= 0xFFFFu,
                  "JitExitReason must fit a MOVZ Wd, #imm16");
    // MOVZ + STR are both flag-neutral, so a caller whose fallback carries
    // live guest NZCV into emit_shared_continue_exit(false) is unaffected.
    emit(movz_w(3, static_cast<u16>(reason)));
    emit(str_w_uoff(3, REG_JIT_CTX, off >> 2));
}

void JitCompiler::emit_link_hit_counter(u32 field_off) {
    AttrScope attr_scope(*this, EmitAttribution::ExitDispatch);
    if (!jit_exit_stats_enabled()) return;
    using namespace arm64;
    // Callers pass offsetof(JitContext, <u32 counter>); assert the encoding
    // range dynamically because the offset is a runtime argument here.
    assert((field_off & 3) == 0 && (field_off >> 2) < 4096 &&
           "linked-tail hit counter must fit ldr_w_uoff/str_w_uoff");
    emit(ldr_w_uoff(3, REG_JIT_CTX, field_off >> 2));
    emit(add_w_imm(3, 3, 1));  // ADD, not ADDS: must not disturb PSTATE
    emit(str_w_uoff(3, REG_JIT_CTX, field_off >> 2));
}

// After a validated indirect L1 hit and hop-cap check, X17 still
// names the matched way and X16 is its non-null private entry. The
// alternate entry belongs to the same arena generation. It reads its
// immutable bindings and reconstructs every fault PC relative to X30.
// The ordinary BR X16 immediately follows this sequence.
void JitCompiler::emit_shared_entry_probe() {
    using namespace arm64;
    emit(ldr_x_uoff(3, 17, offsetof(BlockCache::L1Entry, shared_entry) / sizeof(u64)));
    emit(cbz_x(3, 5 * sizeof(u32)));
    emit_shared_entry_branch();
}

// X3 holds the signed byte displacement in bits 0..31 and the
// per-instance constants above it. Leave those bits intact for the
// shared prelude. No operation here modifies the guest flags.
void JitCompiler::emit_shared_entry_branch() {
    using namespace arm64;
    emit(mov_x(30, 16));
    emit(sxtw_x(17, 3));
    emit(add_x(17, 16, 17));
    emit(br(17));
}

u32 JitCompiler::l1_load_word(u8 base) noexcept {
    return arm64::ldr_x_uoff(base, REG_JIT_CTX, JIT_CTX_OFF_L1_BASE >> 3);
}

void JitCompiler::emit_l1_index(u8 dst, u8 src) {
    using namespace arm64;
    // Must stay bit-identical to BlockCache::l1_set_index().
    emit(eor_x_lsr(dst, src, src, static_cast<u8>(BlockCache::l1_index_fold())));
    emit(ubfx_x(dst, dst, static_cast<u8>(BlockCache::l1_index_shift()),
                static_cast<u8>(BlockCache::l1_index_bits())));
}

void JitCompiler::emit_l1_set_address(u8 dst, u8 base, u8 set) {
    // Way 0 is there and way 1 is one entry further.
    static_assert(BlockCache::kL1Ways * sizeof(BlockCache::L1Entry) == 64);
    emit(arm64::add_x_lsl(dst, base, set, 6));
}

// ----------------------------------------------------------------------------
// Stage B1: inline block-link tail.
//
// At the end of a basic block whose terminator is a direct unconditional
// JMP REL with a known compile-time target, instead of returning to the
// C++ dispatcher (which would re-do the BlockCache lookup, the BLR back
// into JIT'd code, and the prologue), we emit an inline lookup that:
//
//   1. Loads BlockCache::m_l1[0] from JitContext
//   2. CBZ → fallback if linking disabled (block_cache_l1 == nullptr)
//   3. Loads m_l1[target & (L1-1)] (register-offset; L1 may exceed
//      ldr_x_uoff's 4096-slot imm12)
//   4. CBZ → fallback if slot empty
//   5. Loads slot->start_addr (offset 0) and compares against target
//   6. B.NE → fallback on mismatch
//   7. Loads slot->compiled_link_code
//   8. CBZ → fallback if not yet compiled
//   9. BR Xt -- tail-jump past the target's LR save, pin load, and
//      linear-base load. Pins stay in X23–X28 / X12 / X13. Fallback
//      (emit_epilogue) stores them into CpuState before returning.
//
// The fallback emits the standard epilogue and pops the one LR frame owned by
// the whole chain. Successful links neither pop the current frame nor push a
// new one, and they do not store or reload GPR pins.
//
// Safety: BlockCache is per-thread (each thread has its own JitCompiler
// and its own BlockCache).  The L1 array, BasicBlock entries, and the
// arena code are all touched only by the owning thread, so the inline
// load/compare sequence is race-free without any synchronization.  If
// the cache is invalidated (SMC or LRU eviction), the L1 slot becomes
// nullptr or its start_addr no longer matches -- the lookup misses and
// the fallback returns to the dispatcher, which handles re-decode.
std::vector<u32> JitCompiler::emit_for_test(TestEmitter which) {
    m_code_buf.clear();
    switch (which) {
    case TestEmitter::LazyFlagStoreNarrow:
        emit_lazy_flag_store_raw(CpuState::FlagOp::Sub32, 5, 6, /*wide=*/false);
        break;
    case TestEmitter::LazyFlagStoreWide:
        emit_lazy_flag_store_raw(CpuState::FlagOp::Sub64, 5, 6, /*wide=*/true);
        break;
    case TestEmitter::SetLazyFlagsPreserveCf:
        emit_set_lazy_flags_preserve_cf(CpuState::FlagOp::Add32, 5, 6, 7);
        break;
    case TestEmitter::ClearCfOverlay:
        emit_clear_cf_overlay();
        break;
    }
    std::vector<u32> out = m_code_buf;
    m_code_buf.clear();
    return out;
}

void JitCompiler::emit_tail_link_or_exit(u64 target, LinkEdge edge) {
    AttrScope attr_scope(*this, EmitAttribution::ExitDispatch);
    if (emit_linked_tail_continue(target, edge)) return;
    emit(arm64::str_w_uoff(REG_LOOP_CTR, REG_CPU_STATE,
                           jit_iters_offset() >> 2));
    emit_epilogue(JitExecResult::Continue);
}

bool JitCompiler::emit_linked_tail_continue(u64 target, LinkEdge edge) {
    AttrScope attr_scope(*this, EmitAttribution::ExitDispatch);
    // An entry-authorized load block owns a GuestMemory protection lease for
    // this native entry only. Returning to the dispatcher releases it;
    // carrying it into an arbitrary successor could enter a helper while a
    // writer waits.
    if (m_stack_entry_load_proof) {
        return false;
    }
    emit_span_proof_lease(false);
    if (!s_jit_link_enabled.load(std::memory_order_acquire)) {
        return false;
    }
    // Full 64-bit compare path -- works for both 32-bit and 64-bit guest
    // targets (a 64-bit image lives at the default base 0x140000000 and would otherwise
    // always bail to the dispatcher here).
    constexpr u32 cc_off =
        static_cast<u32>(offsetof(BasicBlock, compiled_link_code));
    static_assert((cc_off & 7) == 0,
                  "BasicBlock::compiled_link_code must be 8-byte aligned");
    static_assert(cc_off < 32768,
                  "BasicBlock::compiled_link_code offset must fit ldr_x_uoff");
    static_assert(offsetof(BasicBlock, start_addr) == 0,
                  "emit_linked_tail_continue assumes start_addr at offset 0");
    static_assert(sizeof(BasicBlock::start_addr) == 8,
                  "emit_linked_tail_continue assumes 64-bit start_addr");
    // The index formula itself is asserted in emit_l1_index(), which is the
    // only thing that emits it.

    using namespace arm64;
    // Pins stay in registers across a successful hop. emit_epilogue on
    // the fallback path below stores them before the dispatcher reads
    // CpuState.

    // emit_update_rip() leaves X0 holding `target` and, for the usual
    // adjacent tail, has just published the same value to CpuState. A linked
    // successor does not need that publication: its precise-fault side table
    // identifies its own guest instruction, and every eventual dispatcher
    // exit publishes the live X0 below. This is the constant-target analogue
    // of emit_linked_tail_reg(), which already keeps RIP register-only on a
    // successful indirect/RET hop.
    //
    // Keep this as an exact one-word peephole. If a caller emits anything
    // between emit_update_rip() and the tail, or the RIP store shape changes,
    // leave the architectural publication untouched and merely perform the
    // harmless fallback store again.
    constexpr u32 state_rip_off = static_cast<u32>(offsetof(CpuState, rip));
    const u32 publish_rip = str_x_uoff(
        REG_SCRATCH0, REG_CPU_STATE, state_rip_off >> 3);
    if (m_rip_reg_pos == m_code_buf.size() && !m_code_buf.empty() &&
        m_rip_reg_value == target && m_code_buf.back() == publish_rip) {
        m_code_buf.pop_back();
        // The live-X0 proof remains valid at the new end of the buffer.
        m_rip_reg_pos = m_code_buf.size();
    }

    // CALL/JMP rel with a fixed thunk target: never probe L1 -- same as
    // emit_linked_tail_reg's runtime range check, but decided at emit time.
    // Decided before anything is emitted: this path never runs the probe, so
    // the predecessor's flags are still live in PSTATE and the shared
    // live-PSTATE continue exit publishes them directly.
    const u64 thunk_lo = m_jit_ctx.thunk_region_lo;
    const u64 thunk_hi = m_jit_ctx.thunk_region_hi;
    if (thunk_hi > thunk_lo && target >= thunk_lo && target < thunk_hi) {
        emit(str_w_uoff(REG_LOOP_CTR, REG_CPU_STATE,
                        jit_iters_offset() >> 2));
        emit(publish_rip);
        // After RIP is stored: the flag store may clobber X0. Unarmed,
        // this emits nothing and the tail stays byte-identical.
        emit_link_miss_flags();
        emit_exit_reason(JitExitReason::ConstTailThunkTarget);  // DIAGNOSTIC
        // L3: offered to the in-chain exit, whose slot-map test decides
        // whether this thunk is an in-chain export.
        emit_shared_api_call_exit();
        return true;
    }

    // ---- Backedge safepoint (phase 1) ----------------------------------
    // The hop budget exists so a linked chain still returns to execute()
    // for thread control and so JitCodeArena::ArenaReadLease holds stay bounded. It
    // is not a throughput cap. Keep it only on guest-BACKWARD edges, i.e.
    // edges whose target does not increase the guest start RIP.
    //
    // Safety: at run time the L1 probe only hops when the resolved block's
    // start_addr == `target`, so a taken hop moves the "current block start
    // RIP" from m_block_start_addr to exactly `target`. A chain built solely
    // from forward edges therefore has a STRICTLY INCREASING sequence of
    // block start RIPs, so it can never revisit a block and can never be a
    // cycle. Every cycle in guest-RIP space contains at least one edge with
    // target <= source start, so every unbounded chain still hits a counted
    // edge. Indirect/RET tails (emit_linked_tail_reg) keep their budget
    // unconditionally, which covers cycles closed through a return.
    const bool backward_edge = (target <= m_block_start_addr);

    // Direct-edge patch slot, one per constant FORWARD edge of an enabled
    // class. Ordering matches the original Jcc-only slot exactly: the nzcv
    // kind is published before the slot when the flags do not stay live in
    // PSTATE, and guest RIP is not stored on the patched hop -- the L1
    // fallthrough below still stores it, unchanged.
    //
    // The edge classes (JMP rel, CALL rel, both terminal Jcc legs,
    // fall-throughs, backward edges) are gated one by one with
    // VITREO_JIT_LINK_EDGES. A fault in one of them can show only as a program
    // that keeps running without presenting a frame, and the gate then names
    // the class that causes it.
    //
    // A backward edge may now carry a slot too, when the direction is enabled.
    // emit_direct_link_slot puts the same counted hop budget inside the slot
    // that the backward stub below carries, so a patched backward chain is
    // still bounded and still returns to execute(). A hop that falls through
    // is counted once: the slot's count is taken back ahead of the stub.
    // VITREO_JIT_PROBE_CALLREL_RANGE=<lo>:<hi> (hex guest addresses):
    // **MEASUREMENT PROBE.** Admit CALL rel slots only for source blocks that
    // start inside [lo, hi), to bisect which code's linked calls a behaviour
    // depends on. The range comes from the environment; nothing is named here.
    static const auto callrel_range = []() -> std::pair<u64, u64> {
        const char* env = switches::core_jit::jit_probe_callrel_range.c_str();
        if (env == nullptr || env[0] == '\0') return {0, ~u64{0}};
        char* end = nullptr;
        const u64 lo = std::strtoull(env, &end, 16);
        const u64 hi = (end != nullptr && *end == ':')
                           ? std::strtoull(end + 1, nullptr, 16) : ~u64{0};
        return {lo, hi};
    }();
    const bool callrel_admitted =
        edge != LinkEdge::CallRel ||
        (m_block_start_addr >= callrel_range.first &&
         m_block_start_addr < callrel_range.second);
    const bool emits_slot = edge != LinkEdge::None && slot_edge_enabled(edge) &&
                            callrel_admitted &&
                            (!backward_edge || backward_link_enabled()) &&
                            s_jit_link_enabled.load(std::memory_order_acquire);
    std::vector<ColdArmEntry> slot_fallback;
    bool hop_counted = false;
    if (emits_slot) {
        // The patched hop does not read X0 either: a linked entry starts with
        // the successor's own code, which never assumes X0 (the RET/indirect
        // tails enter it with X0 = whatever the probe left). Only this tail's
        // fallthrough reads the target from X0, so emit_update_rip's
        // materialization moves behind the slot: the code below rebuilds X0
        // when nothing left it there. VITREO_JIT_PROBE_POISON_LINK_X0 audits
        // the "never assumes X0" half (jit_compiler.cpp, block prologue);
        // VITREO_JIT_TAIL_X0_BEFORE_SLOT=1 restores the old order.
        static const bool keep_x0_before_slot =
            switches::core_jit::jit_tail_x0_before_slot.enabled();
        if (!keep_x0_before_slot && m_rip_reg_pos == m_code_buf.size() &&
            m_rip_reg_value == target &&
            m_rip_reg_start != static_cast<usize>(-1) &&
            m_rip_reg_start <= m_code_buf.size()) {
            m_code_buf.resize(m_rip_reg_start);
            m_rip_reg_pos = static_cast<usize>(-1);
            m_rip_reg_start = static_cast<usize>(-1);
        }
        hop_counted = emit_direct_link_slot(target, edge, &slot_fallback);
    }
    // Image slot (emit_direct_link_slot's image form): everything after it
    // runs only when the slot fails or was never linked, so it is a cold arm
    // that never resumes -- the same words as below, out of the hot lines.
    if (!slot_fallback.empty()) {
        // An armed link-miss record (arena form only, see
        // arena_cold_link_fallback) is published at the head of the cold
        // arm: it runs with the registers of the slot's fallthrough, and the
        // slot writes only X17/W3/W4, which no record operand uses.
        const LinkMissFlags miss = m_link_miss_flags;
        m_link_miss_flags.armed = false;
        defer_cold_arm(std::move(slot_fallback),
                       [this, target, backward_edge, miss, hop_counted]() {
                           // The probe tail below counts this hop itself.
                           if (hop_counted) emit(arm64::sub_w_imm(REG_LOOP_CTR, REG_LOOP_CTR, 1));
                           const LinkMissFlags outer = m_link_miss_flags;
                           m_link_miss_flags = miss;
                           emit_link_miss_flags();
                           m_link_miss_flags = outer;
                           emit_cont_tail_site(target, backward_edge);
                       },
                       /*semantic_helper=*/false, /*calls_helper=*/false,
                       /*resumes=*/false);
        return true;
    }
    // The slot's patched branch jumps over this store into the successor.
    // Every other path (unpatched slot, no slot, hop-budget bailout) falls
    // through and publishes before the dispatcher can observe the flags.
    // A block that did not prove the successor kills the record leaves
    // this as a no-op, so its tail stays byte-identical.
    if (hop_counted) emit(arm64::sub_w_imm(REG_LOOP_CTR, REG_LOOP_CTR, 1));
    emit_link_miss_flags();
    emit_cont_tail_site(target, backward_edge);
    return true;
}

void JitCompiler::emit_cont_tail_site(u64 target, bool backward_edge) {
    AttrScope attr_scope(*this, EmitAttribution::ExitDispatch);
    // The whole tail is out of line in a per-block stub keyed by
    // backward_edge. The stub reads the target out of REG_SCRATCH0,
    // which emit_update_rip has just left holding exactly `target` at every
    // call site, so the site itself is one branch.
    //
    // The register handoff is only taken when emit_update_rip left exactly
    // this target in REG_SCRATCH0 and nothing has been emitted since. Any
    // other caller shape rematerializes the target here, so no site can
    // inherit a stale X0.
    if (m_rip_reg_pos != m_code_buf.size() || m_rip_reg_value != target) {
        emit_mov_imm64(REG_SCRATCH0, static_cast<i64>(target));
    }

    if (!shared_exits_enabled()) {
        emit_cont_tail_stub_body(backward_edge);
        return;
    }

    for (ContTailStub& stub : m_cont_tail_stubs) {
        if (stub.backward == backward_edge) {
            stub.sites.push_back(m_code_buf.size());
            emit(0);
            return;
        }
    }
    m_cont_tail_stubs.push_back(ContTailStub{backward_edge, {}});
    m_cont_tail_stubs.back().sites.push_back(m_code_buf.size());
    emit(0);
}

bool JitCompiler::emit_linked_call_continue(u64 target, u64 next_rip) {
    AttrScope attr_scope(*this, EmitAttribution::ExitLink);
    // Native guest CALL: a patchable direct BL into the callee's landing pad
    // (emit_native_call_landing_pad), so the callee's RET can return with a
    // real RET to the continuation right after it -- predicted by the host
    // return stack instead of an L1 probe and an indirect BR. Caller
    // contract: the guest CALL has retired (return RIP pushed, RSP updated).
    // Translation images (native_callret_block): their builder links the BL
    // in-image; arena code only under VITREO_JIT_NATIVE_CALLRET_ARENA.
    if (!native_callret_block() ||
        (m_cfg.shadow_rspidx_enabled && !shadow_rspidx_active()) ||
        m_stack_entry_load_proof ||
        !s_jit_link_enabled.load(std::memory_order_acquire) ||
        !slot_edge_enabled(LinkEdge::CallRel)) {
        return false;
    }
    if (part_next(PartEntry::Callee, target)) return emit_inlined_call(target);
    emit_span_proof_lease(false);
    const u64 thunk_lo = m_jit_ctx.thunk_region_lo;
    const u64 thunk_hi = m_jit_ctx.thunk_region_hi;
    if (thunk_hi > thunk_lo && target >= thunk_lo && target < thunk_hi) {
        return false;
    }
    const bool backward_edge = (target <= m_block_start_addr);
    if (backward_edge && !backward_link_enabled()) return false;

    using namespace arm64;
    // A callee's linked entry reads its incoming flags from the lazy record,
    // exactly as on the ordinary CALL tail.

    // Translation image: the image-token guard (emit_image_link_slot's), the
    // return RIP, the BL build_image_payload links to the callee's landing
    // pad, then the continuation a native RET lands on -- and everything an
    // unlinked or failed call runs is a cold arm.
    if (image_cold_link_fallback()) {
        std::vector<ColdArmEntry> fallback;
        emit(ldr_w_uoff(17, REG_JIT_CTX, JIT_CTX_OFF_IMAGE_LINK_TOKEN >> 2));
        const usize token_miss = m_code_buf.size();
        const u32 token_offset = static_cast<u32>(token_miss * sizeof(u32));
        emit(0);  // CBZ W17, .fallback
        fallback.push_back({token_miss, [this, token_miss](i32 disp) {
            const usize to = token_miss + static_cast<usize>(disp / 4);
            return cbz_w(17, cold_branch_disp(token_miss, to, 19, "native CALL token"));
        }});
        if (backward_edge) {
            const bool tbnz = hop_cap_tbnz();
            const usize hop_cap = emit_hop_cap_test(tbnz);
            fallback.push_back({hop_cap, [this, hop_cap, tbnz](i32 disp) {
                const usize to = hop_cap + static_cast<usize>(disp / 4);
                return tbnz ? hop_cap_branch(true, hop_cap, to)
                            : cbnz_w(4, cold_branch_disp(hop_cap, to, 19,
                                                         "native CALL hop budget"));
            }});
        }
        if (m_cfg.shadow_rspidx_enabled) emit_shadow_tab_push(next_rip);
        else emit_mov_imm64(REG_CALL_TMP, static_cast<i64>(next_rip));
        const usize call_pos = m_code_buf.size();
        emit(0);  // BL <callee's native entry> once linked, else BL .fallback
        fallback.push_back({call_pos, [this, call_pos](i32 disp) {
            const usize to = call_pos + static_cast<usize>(disp / 4);
            return bl_imm(cold_branch_disp(call_pos, to, 26, "native CALL initial fallback"));
        }});
        m_emit_links.push_back(JitCompileMemo::DirectLinkMeta{
            static_cast<u32>(call_pos * sizeof(u32)), token_offset, target});
        if (stats::report_enabled()) {
            stats::record_link_slot(static_cast<u32>(LinkEdge::CallRel));
        }
        m_vregs_clobbered = true;
        emit_update_rip(next_rip);
        const bool continuation = emit_linked_tail_continue(
            next_rip, LinkEdge::CallRel);
        assert(continuation && "native CALL continuation must retain linked tail");
        (void)continuation;
        defer_cold_arm(std::move(fallback),
                       [this, target]() {
                           const auto pending = m_link_miss_flags;
                           m_link_miss_flags.armed = false;
                           emit_update_rip(target);
                           emit_tail_link_or_exit(target,
                                                  LinkEdge::None);
                           m_link_miss_flags = pending;
                       },
                       /*semantic_helper=*/false, /*calls_helper=*/false,
                       /*resumes=*/false);
        return true;
    }

    // Same guard as emit_direct_link_slot: the patched BL is valid only for
    // the link generation it was written under, and a backward call pays the
    // counted hop budget (it can close a cycle; a forward call cannot).
    // VITREO_JIT_CALL_HEAD_PATCH: the push and a backward call's hop budget go
    // first, so the slot has the direct-link shape LDR; MOVZ; EOR; CBNZ; BL and
    // try_patch_direct_link can patch the LDR into B over the guard to the BL
    // (the push's ADR already names the word after the BL). An unlinked,
    // stale-guard or out-of-budget fallback leaves the entry behind: it names
    // the continuation compiled for exactly this return RIP, as any stale
    // entry does.
    const bool push_first = m_cfg.shadow_rspidx_enabled && call_head_patch_on();
    usize hop_cap_pos = static_cast<usize>(-1);
    const auto emit_hop_budget = [&] {
        if (backward_edge) hop_cap_pos = emit_hop_cap_test(/*tbnz=*/false);
    };
    if (push_first) {
        constexpr u32 kGuardAndCall = 5, kHopBudget = 3;
        emit_shadow_tab_push(next_rip,
                             kGuardAndCall - 1 + (backward_edge ? kHopBudget : 0));
        emit_hop_budget();
    }
    constexpr u32 gen_off =
        static_cast<u32>(offsetof(JitContext, link_generation));
    static_assert((gen_off & 3) == 0 && (gen_off >> 2) < 4096);
    emit(ldr_w_uoff(17, REG_JIT_CTX, gen_off >> 2));
    const u32 gen_offset = static_cast<u32>(m_code_buf.size() * sizeof(u32));
    emit(movz_w(3, 0));
    emit(eor_w(3, 3, 17));
    std::vector<usize> to_fallback;
    to_fallback.push_back(m_code_buf.size());
    emit(0);  // CBNZ W3, .fallback
    if (!push_first) emit_hop_budget();  // CBNZ W4, .fallback
    // The landing pad records the guest return RIP from X21 (or, under
    // VITREO_JIT_SHADOW_PAD_STACK_RIP, straight from guest [RSP]).
    if (push_first) {
        // pushed before the guard
    } else if (m_cfg.shadow_rspidx_enabled) {
        emit_shadow_tab_push(next_rip);  // the BL slot is the next word
    } else if (!shadow_pad_stack_rip()) {
        emit_mov_imm64(REG_CALL_TMP, static_cast<i64>(next_rip));
    }
    // Patched to BL <callee call entry>. Until then it is a BL to the
    // fallback -- the BL opcode is what tells try_patch_direct_link that this
    // site wants the callee's landing pad rather than its linked entry.
    const usize call_pos = m_code_buf.size();
    emit(0);
    m_emit_links.push_back(JitCompileMemo::DirectLinkMeta{
        static_cast<u32>(call_pos * sizeof(u32)), gen_offset, target});
    if (stats::report_enabled()) {
        stats::record_link_slot(static_cast<u32>(LinkEdge::CallRel));
    }

    // VITREO_JIT_CALL_CONT_INLINE: the next planned segment is compiled from
    // the word after this BL (compile_attempt); the fallback goes out of line.
    if (cont_inline_next(next_rip)) {
        m_vregs_clobbered = true;
        m_link_miss_flags.armed = false;
        ContCallFallback fb;
        fb.cbnz = std::move(to_fallback);
        fb.hop_cap = hop_cap_pos;
        fb.bl = call_pos;
        fb.target = target;
        fb.seg_start = m_block_start_addr;
        m_cont_fallbacks.push_back(std::move(fb));
        m_cont_pending = true;
        m_cont_pending_edge = LinkEdge::CallRel;
        m_cont_pending_hop_cap = static_cast<usize>(-1);
        m_cont_bl_end = m_code_buf.size();
        return true;
    }

    // A native RET from the callee lands here, with the callee's pins and the
    // flag state its RET tail publishes. The callee may have changed any XMM.
    m_vregs_clobbered = true;
    emit_update_rip(next_rip);
    const bool continuation = emit_linked_tail_continue(
        next_rip, LinkEdge::CallRel);
    assert(continuation && "native CALL continuation must retain linked tail");
    (void)continuation;

    // Unpatched, stale-generation or out-of-budget: the CALL has already
    // retired, so continue to the target on the ordinary path.
    const usize fallback = m_code_buf.size();
    for (const usize pos : to_fallback) {
        m_code_buf[pos] = cbnz_w(3, cold_branch_disp(
            pos, fallback, 19, "native CALL generation fallback"));
    }
    if (hop_cap_pos != static_cast<usize>(-1)) {
        m_code_buf[hop_cap_pos] = cbnz_w(4, cold_branch_disp(
            hop_cap_pos, fallback, 19, "native CALL hop budget"));
    }
    m_code_buf[call_pos] = bl_imm(cold_branch_disp(
        call_pos, fallback, 26, "native CALL initial fallback"));
    emit_update_rip(target);
    emit_tail_link_or_exit(target, LinkEdge::None);
    return true;
}

bool JitCompiler::emit_native_indirect_call(u8 target_reg, u64 next_rip) {
    AttrScope attr_scope(*this, EmitAttribution::ExitLink);
    // Same applicability as the direct native CALL, minus the static target
    // tests (the target is data), plus the indirect tail's own gates: the
    // stub ends in emit_linked_tail_reg, which must not decline after the
    // BL and continuation are already emitted.
    // The VITREO_JIT_SHADOW_RET forms keep no host-stack frames (their RET
    // checks the ring / table), so the host-frame stub does not apply.
    if (!native_callret_block() || m_cfg.shadow_ret_enabled ||
        !switches::core_jit::jit_native_icall.read_now() ||
        m_stack_entry_load_proof ||
        !s_jit_link_enabled.load(std::memory_order_acquire) ||
        !switches::core_jit::jit_link_indirect.read_now() ||
        target_reg == 3 || target_reg == 4 || target_reg == 5 ||
        target_reg == 16 || target_reg == 17 || target_reg == 30) {
        return false;
    }
    using namespace arm64;
    static_assert(kNativeCallFrameSize == 32 &&
                  kNativeCallGuestRipOffset == 16 &&
                  kNativeCallTagOffset == 24,
                  "native CALL stub STP encodings follow the frame ABI");
    // BL .stub: X30 = the continuation below, so the callee's native RET is
    // a matched host BL/RET pair.
    const usize call_pos = m_code_buf.size();
    emit(0);
    // A native RET from the callee lands here, with the callee's pins and the
    // flag state its RET tail publishes (as after a direct native CALL). An
    // in-chain API call resumes here too (emit_native_ret_or_br16_from_state).
    m_vregs_clobbered = true;
    emit_update_rip(next_rip);
    const bool continuation = emit_linked_tail_continue(
        next_rip, LinkEdge::CallRel);
    assert(continuation && "native CALL continuation must retain linked tail");
    (void)continuation;
    // .stub: the landing pad's words (emit_native_call_landing_pad), with the
    // return RIP in X4 -- W3/W4 are the tail's scratch, free until it runs.
    const usize stub = m_code_buf.size();
    m_code_buf[call_pos] = bl_imm(static_cast<i32>(stub - call_pos) * 4);
    emit_mov_imm64(4, static_cast<i64>(next_rip));
    emit(ldr_x_uoff(3, REG_JIT_CTX, JIT_CTX_OFF_NATIVE_SP_FLOOR >> 3));
    emit(sub_x_sp_reg(3, 3));  // X3 = SP - floor
    const usize below = m_code_buf.size();
    emit(0);  // TBNZ X3, #63, .join -- below the floor: push nothing
    emit(0xA9BE7FFEu);  // STP X30, XZR, [SP, #-32]!
    emit(stp_x_off(4, REG_JIT_CTX, 31, kNativeCallGuestRipOffset / sizeof(u64)));
    m_code_buf[below] =
        tbnz(3, 63, static_cast<i32>(m_code_buf.size() - below) * 4);
    // .join: the ordinary CALL r/m tail. The kind is already stored.
    if (!emit_linked_tail_reg(target_reg,
                              /*try_rsb_first=*/false, /*native_ret=*/false,
                              /*api_call_tail=*/true)) {
        // Not reached with the gates above; kept exact anyway. The epilogue
        // discards the frame just pushed.
        emit(str_x_uoff(target_reg, REG_CPU_STATE, rip_offset() >> 3));
        emit(str_w_uoff(REG_LOOP_CTR, REG_CPU_STATE, jit_iters_offset() >> 2));
        emit_epilogue(JitExecResult::Continue);
    }
    return true;
}

void JitCompiler::emit_native_ret_or_br16_from_state() {
    using namespace arm64;
    // X16 = the successor's link entry, CpuState.rip = its guest RIP (the
    // crossing's return address). A frame for exactly that RIP owned by this
    // chain names the continuation that resumes it -- the same proof as
    // emit_native_ret_check, with the RIP read from CpuState. W3/W4/X5 are
    // free here (the hop test just used W4).
    constexpr u32 state_rip_off = static_cast<u32>(offsetof(CpuState, rip));
    static_assert(state_rip_off % 8 == 0 && state_rip_off / 8 < 4096);
    emit(ldr_x_uoff(5, REG_CPU_STATE, state_rip_off >> 3));
    emit(ldp_x_off(3, 4, 31, kNativeCallGuestRipOffset / sizeof(u64)));
    emit(eor_x(3, 3, 5));
    emit(eor_x(4, 4, REG_JIT_CTX));
    emit(orr_x(3, 3, 4));
    const usize miss = m_code_buf.size();
    emit(0);  // CBNZ X3, .br
    emit(0xF84207FEu);  // LDR X30, [SP], #32
    emit(ret());
    m_code_buf[miss] = cbnz_x(3, static_cast<i32>(m_code_buf.size() - miss) * 4);
    emit(br(16));
}

// Body of one shared linked-tail stub. Entered with the guest target in
// REG_SCRATCH0 (emit_update_rip left it there).
void JitCompiler::emit_cont_tail_stub_body(bool backward) {
    AttrScope attr_scope(*this, EmitAttribution::ExitProbe);
    using namespace arm64;

    constexpr u32 cc_off =
        static_cast<u32>(offsetof(BasicBlock, compiled_link_code));

    if (shared_link_probe_enabled() &&
        emit_shared_link_probe(backward ? kProbeL1Counted : kProbeL1)) {
        emit_shared_continue_exit(false);
        return;
    }

    // 1. LDR X17, [X20, #JIT_CTX_OFF_L1_BASE] -- &m_l1[0], or the always-
    //    empty table (BlockCache::empty_l1) when no cache is attached, so the
    //    probe needs no null test (l1_always_present()).
    emit(l1_load_word(17));
    const usize cbz_l1_pos =
        l1_always_present() ? static_cast<usize>(-1) : m_code_buf.size();
    if (cbz_l1_pos != static_cast<usize>(-1)) emit(0);

    // 2. X17 = &m_l1[l1_index(target)], computed from the live target
    //    register rather than a per-site immediate. One shifted ADD scales
    //    the index by sizeof(L1Entry); a register offset also lets L1 grow
    //    past ldr_x_uoff's 4095-element imm12.
    // See emit_l1_index() for the formula and its agreement assert.
    static_assert(sizeof(BlockCache::L1Entry) == 32,
                  "cont-tail stub scales the L1 set index by 64");
    emit_l1_index(3, REG_SCRATCH0);
    emit_l1_set_address(17, 17, 3);        // X17 = &set (way 0)

    // 3. ONE load for both halves of the slot.
    //
    //    This is the change the whole per-transition cost hangs on. The slot
    //    used to hold a BasicBlock*, so the probe was a THREE-DEEP dependent
    //    load chain (ctx -> base, base -> slot, slot -> tag, slot -> code),
    //    and `sc_blocksize` measured the result at ~49 cycles per transition
    //    on x64. Inlining tag and entry pointer into the slot makes it
    //    base -> LDP: one load, both halves.
    //
    //    An empty slot has tag 0, and guest address 0 is never executable, so
    //    the tag compare subsumes the old "slot is null" test -- one branch
    //    fewer on every hop. EOR/CBNZ rather than SUBS/B.NE so a predecessor's
    //    live NZCV still survives the probe untouched.
    static_assert(offsetof(BlockCache::L1Entry, tag) == 0 &&
                      offsetof(BlockCache::L1Entry, link_code) == 8,
                  "cont-tail stub LDPs tag/link_code as one pair");
        emit(ldp_x_off(3, 16, 17, 0));       // X3 = tag, X16 = link_code (way 0)
    emit(eor_x(3, 3, REG_SCRATCH0));
    // A way-0 hit -- the common case -- falls straight through to the BR.
    // Way 1 is probed out of line after it, so a hop costs no taken branch
    // beyond the BR itself (the front end pays for every taken branch).
    const usize w0_miss = m_code_buf.size();
    emit(0);                              // CBNZ X3 -> .way1
    const usize hit_pos = m_code_buf.size();
    const usize cbz_cc_pos = m_code_buf.size();
    emit(0);

    (void)cc_off;

    usize bhs_pos = static_cast<usize>(-1);
    if (backward) {
        static_assert(kMaxLinkedHops == (1u << 12),
                      "hop-cap UBFX #12 must match the limit");
        // ADD W22 + UBFX + CBNZ -- NOT CMP + B.HS. None of them writes or
        // reads NZCV, so the budget no longer clobbers it and the
        // spill/fill/persist trio below disappears from every backward hop.
        //
        // This is the same sequence emit_linked_tail_reg uses on the
        // indirect/RET tail.
        emit(add_w_imm(REG_LOOP_CTR, REG_LOOP_CTR, 1));
        emit(kHopCapTestWord);  // UBFX W4, W22, #12, #1
        bhs_pos = m_code_buf.size();
        emit(0);  // CBNZ W4, .fallback
    }

    // 5. BR X16 -- tail-jump immediately after target's native prologue
    emit(br(16));
    const usize hit_end = m_code_buf.size();

    // Everything past the BR -- way 1, its copy of the hit path, the miss
    // pads and .fallback -- runs only when way 0 misses. In the hot lines it
    // cost 8-12 words per stub (a quarter of a hot block's exit tail) that a
    // way-0 hop never fetches, so it is a cold arm (defer_cold_arm): way 1
    // then costs a branch to a cold line, which a way-0 miss already pays.
    const auto miss_side = [this, w0_miss, hit_pos, hit_end, cbz_l1_pos,
                            cbz_cc_pos, bhs_pos]() {
        emit_cont_tail_miss_side(w0_miss, hit_pos, hit_end, cbz_l1_pos,
                                 cbz_cc_pos, bhs_pos);
    };
    if (switches::core_jit::jit_probe_miss_cold.read_now() &&
        !cont_way1_inline() && cold_arm_deferrable()) {
        std::vector<ColdArmEntry> entries;
        entries.push_back({w0_miss, [this, w0_miss](i32 disp) {
            const usize to = w0_miss + static_cast<usize>(disp / 4);
            return cbnz_x(3, cold_branch_disp(w0_miss, to, 19, "L1 way-1 arm"));
        }});
        defer_cold_arm(std::move(entries), miss_side,
                       /*semantic_helper=*/false, /*calls_helper=*/false,
                       /*resumes=*/false);
        return;
    }
    m_code_buf[w0_miss] =
        cbnz_x(3, static_cast<i32>(m_code_buf.size() - w0_miss) * 4);
    miss_side();
}

void JitCompiler::emit_cont_tail_miss_side(usize w0_miss, usize hit_pos,
                                           usize hit_end, usize cbz_l1_pos,
                                           usize cbz_cc_pos, usize bhs_pos) {
    AttrScope attr_scope(*this, EmitAttribution::ExitProbe);
    using namespace arm64;
    constexpr u32 state_rip_off = static_cast<u32>(offsetof(CpuState, rip));
    (void)w0_miss;  // already pointed here by the caller

    // .way1: way 0 missed. Probe way 1 at +32, leaving X17 on it so the
    // layout load reads the way that matched, and rejoin the hit path.
    emit(add_x_imm(17, 17, sizeof(BlockCache::L1Entry)));
    emit(ldp_x_off(3, 16, 17, 0));       // X3 = tag, X16 = link_code (way 1)
    emit(eor_x(3, 3, REG_SCRATCH0));
    const usize bne_pos = m_code_buf.size();
    emit(0);                              // CBNZ X3 -> miss
    usize duplicate_hit = static_cast<usize>(-1);
    if (can_duplicate_l1_suffix(m_code_buf.data() + hit_pos, hit_end - hit_pos)) {
        duplicate_hit = m_code_buf.size();
        for (usize i = hit_pos; i < hit_end; ++i) emit(m_code_buf[i]);
    } else {
        emit(b_imm((static_cast<i32>(hit_pos) -
                    static_cast<i32>(m_code_buf.size())) * 4));  // B .hit
    }

    // ---- DIAGNOSTIC: per-cause landing pads --------------------------------
    // Each probe failure gets its own three-word pad (MOVZ reason, STR, B
    // .fallback) so the perf-window histogram can tell an L1 conflict miss
    // apart from "target not compiled yet" and from the hop cap. The pads sit
    // between the hit path and .fallback and are reached only by a branch
    // that used to jump straight to .fallback, so they cost NOTHING on a
    // successful hop and 3 ARM instructions on an exit.
    //
    // With jit_exit_stats_enabled() false, no pad is emitted, `patch_off_to()`
    // sends every site straight to .fallback, and this stub is byte-identical
    // to the uninstrumented one.
    const bool exit_stats = jit_exit_stats_enabled();
    std::vector<usize> pad_to_fallback;
    auto make_pad = [&](JitExitReason reason) -> usize {
        if (!exit_stats) return static_cast<usize>(-1);
        const usize pos = m_code_buf.size();
        emit_exit_reason(reason);
        pad_to_fallback.push_back(m_code_buf.size());
        emit(0);  // B .fallback -- patched below
        return pos;
    };
    const usize pad_l1_null  = make_pad(JitExitReason::ConstTailLinkDisabled);
    // ConstTailL1Empty no longer has a site of its own: an empty slot has
    // tag 0 and now fails the address compare like any other miss, so it is
    // counted as ConstTailL1AddrMismatch.
    const usize pad_addr     = make_pad(JitExitReason::ConstTailL1AddrMismatch);
    const usize pad_no_code  = make_pad(JitExitReason::ConstTailNoCompiledCode);
    const usize pad_hop_cap  = (bhs_pos != static_cast<usize>(-1))
                                   ? make_pad(JitExitReason::ConstTailHopCap)
                                   : static_cast<usize>(-1);
    // ------------------------------------------------------------------------

    // .fallback:
    const usize fallback_pos = m_code_buf.size();
    for (const usize pos : pad_to_fallback) {
        m_code_buf[pos] =
            b_imm(static_cast<i32>(fallback_pos - pos) * 4);
    }
    auto patch_off = [&](usize from) -> i32 {
        return static_cast<i32>(fallback_pos - from) * 4;
    };
    // Destination for one miss site: its own reason pad when instrumented,
    // otherwise .fallback exactly as before.
    auto patch_off_to = [&](usize from, usize pad) -> i32 {
        if (pad == static_cast<usize>(-1)) return patch_off(from);
        return static_cast<i32>(pad - from) * 4;
    };
    // Every branch here is a CBZ/CBNZ/B.cond imm19 (+-1 MiB) reaching
    // forward to a .fallback in the same block (its cold region when the
    // miss side is a cold arm), so none can overflow its field (and the
    // encoders refuse, rather than mask, if one did).
    if (cbz_l1_pos != static_cast<usize>(-1)) {
        assert(patch_off(cbz_l1_pos) > 0 && patch_off(cbz_l1_pos) < (1 << 20)
               && "cont-tail fallback branch out of imm19 range");
        m_code_buf[cbz_l1_pos] = cbz_x(17, patch_off_to(cbz_l1_pos, pad_l1_null));
    }
    m_code_buf[bne_pos]       = cbnz_x(3, patch_off_to(bne_pos, pad_addr));
    m_code_buf[cbz_cc_pos]    = cbz_x(16, patch_off_to(cbz_cc_pos, pad_no_code));
    if (bhs_pos != static_cast<usize>(-1)) {
        m_code_buf[bhs_pos]   = cbnz_w(4, patch_off_to(bhs_pos, pad_hop_cap));
    }
    if (duplicate_hit != static_cast<usize>(-1)) {
        const usize no_code = duplicate_hit + cbz_cc_pos - hit_pos;
        m_code_buf[no_code] = cbz_x(16, patch_off_to(no_code, pad_no_code));
        if (bhs_pos != static_cast<usize>(-1)) {
            const usize cap = duplicate_hit + bhs_pos - hit_pos;
            m_code_buf[cap] = cbnz_w(4, patch_off_to(cap, pad_hop_cap));
        }
    }

    // .fallback: publish the retiring block's iteration count, then pop the
    // chain frame. Successful links deliberately skip the
    // CpuState store; the linked target starts its own count in REG_LOOP_CTR.
    emit(str_x_uoff(REG_SCRATCH0, REG_CPU_STATE, state_rip_off >> 3));
    emit(str_w_uoff(REG_LOOP_CTR, REG_CPU_STATE,
                    jit_iters_offset() >> 2));
    emit_shared_continue_exit(false);
}

void JitCompiler::emit_flush_cont_tail_stubs() {
    AttrScope attr_scope(*this, EmitAttribution::ExitProbe);
    for (ContTailStub& stub : m_cont_tail_stubs) {
        if (stub.sites.empty()) continue;
        const bool emitted = stub.emitted_pos != static_cast<usize>(-1);
        const usize dest = emitted ? stub.emitted_pos : m_code_buf.size();
        for (const usize pos : stub.sites) {
            const i64 words =
                static_cast<i64>(dest) - static_cast<i64>(pos);
            // B is imm26 (+-128 MiB): out of reach, the block is declined.
            const i32 disp = cold_branch_disp(pos, dest, 26, "cont-tail stub");
            // The last site often sits right before its stub. A branch to
            // the next word is still a taken branch for the front end.
            m_code_buf[pos] = words == 1 ? arm64::nop() : arm64::b_imm(disp);
        }
        stub.sites.clear();
        if (!emitted) {
            stub.emitted_pos = dest;
            emit_cont_tail_stub_body(stub.backward);
        }
    }
}

// ---------------------------------------------------------------------------
// Shared per-block "continue" exit stub.
//
// See the declaration comment in jit_compiler.hpp. The body reads only X19
// (CpuState), the pins, and the block's fixed [SP,#8] NZCV spill slot, so it
// is identical for every tail in the block that selects the same persist
// mode. Sites emit a placeholder that emit_flush_continue_exit_stubs()
// rewrites into a B.
// ---------------------------------------------------------------------------
void JitCompiler::emit_shared_continue_exit(bool spilled) {
    AttrScope attr_scope(*this, EmitAttribution::ExitDispatch);
    if (!shared_exits_enabled()) {
        emit_epilogue(JitExecResult::Continue);
        return;
    }
    m_continue_exit_pos[spilled ? 1u : 0u].push_back(m_code_buf.size());
    emit(0);
}

void JitCompiler::emit_flush_continue_exit_stubs() {
    AttrScope attr_scope(*this, EmitAttribution::ExitDispatch);
    for (u32 v = 0; v < kContinueExitVariants; ++v) {
        std::vector<usize>& sites = m_continue_exit_pos[v];
        if (sites.empty()) continue;
        const bool emitted = m_continue_exit_body[v] != static_cast<usize>(-1);
        const usize dest = emitted ? m_continue_exit_body[v] : m_code_buf.size();
        for (const usize pos : sites) {
            const i64 words =
                static_cast<i64>(dest) - static_cast<i64>(pos);
            // B is imm26 (+-128 MiB): out of reach, the block is declined.
            const i32 disp = cold_branch_disp(pos, dest, 26, "continue-exit stub");
            m_code_buf[pos] = words == 1 ? arm64::nop() : arm64::b_imm(disp);
        }
        sites.clear();
        if (emitted) continue;
        m_continue_exit_body[v] = dest;
        if (emit_dispatch_tail(v == 1u ? kTailContinueSpilled
                                       : kTailContinueLive)) {
            continue;
        }
        emit_epilogue(JitExecResult::Continue);
    }
}

void JitCompiler::emit_rsb_push(u64 return_rip) {
    AttrScope attr_scope(*this, EmitAttribution::ExitProbe);
    if (!s_jit_link_enabled.load(std::memory_order_acquire)) {
        return;
    }
    constexpr u32 rsb_off = rsb_base_off();
    constexpr u32 top_off = rsb_top_off();
    constexpr u8 kIdxBits = 4;  // log2(kRsbDepth)
    static_assert(JitContext::kRsbDepth == (1u << kIdxBits),
                  "kIdxBits must match kRsbDepth");

    using namespace arm64;

    if (shared_rsb_push_enabled() && materialize_rsb_push() != nullptr) {
        emit_mov_imm64(2, static_cast<i64>(return_rip));
        emit(ldr_x_uoff(16, REG_JIT_CTX, JIT_CTX_OFF_RSB_PUSH >> 3));
        emit(0xD63F0200u);  // BLR X16
        return;
    }

    emit_mov_imm64(2, static_cast<i64>(return_rip));
    // L1 already publishes the guest tag and native link as a pair. Read
    // both directly, keeping NZCV and the guest stack untouched.
    static_assert(sizeof(BlockCache::L1Entry) == 32);
    static_assert(offsetof(BlockCache::L1Entry, tag) == 0 &&
                  offsetof(BlockCache::L1Entry, link_code) == 8);
    emit(l1_load_word(16));
    const usize no_l1 = m_code_buf.size();
    emit(0);  // CBZ X16 -> .miss
    emit_l1_index(3, 2);
    emit_l1_set_address(16, 16, 3);
    emit(ldp_x_off(3, 17, 16, 0));
    emit(eor_x(3, 3, 2));
    const usize way0_hit = m_code_buf.size();
    emit(0);  // CBZ X3 -> .store
    emit(ldp_x_off(3, 17, 16, 4));
    emit(eor_x(3, 3, 2));
    const usize way1_hit = m_code_buf.size();
    emit(0);  // CBZ X3 -> .store

    const usize miss = m_code_buf.size();
    emit(movz_x(17, 0, 0));
    const usize store = m_code_buf.size();
    auto disp = [](usize from, usize to) {
        return static_cast<i32>(to - from) * 4;
    };
    m_code_buf[no_l1] = cbz_x(16, disp(no_l1, miss));
    m_code_buf[way0_hit] = cbz_x(3, disp(way0_hit, store));
    m_code_buf[way1_hit] = cbz_x(3, disp(way1_hit, store));

    emit(ldr_w_uoff(3, REG_JIT_CTX, top_off >> 2));
    emit(ubfx_x(4, 3, 0, kIdxBits));

    if (rsb_off <= 4095) {
        emit(add_x_imm(16, REG_JIT_CTX, rsb_off));
    } else {
        emit_mov_imm32(16, rsb_off);
        emit(add_x(16, REG_JIT_CTX, 16));
    }
    emit(add_x_lsl(16, 16, 4, 4));  // X16 = &rsb[idx]

    emit(stp_x_off(2, 17, 16, 0));

    emit(add_w_imm(3, 3, 1));
    emit(str_w_uoff(3, REG_JIT_CTX, top_off >> 2));
}

bool JitCompiler::emit_linked_tail_ret(u8 target_reg) {
    AttrScope attr_scope(*this, EmitAttribution::ExitProbe);
    // Diagnostic/correctness gate for the return-stack-buffer fast path.
    // Keep ordinary JIT compilation and other linked exits active.
    if (!switches::core_jit::jit_link_ret.read_now()) return false;
    return emit_linked_tail_reg(target_reg, true);
}

bool JitCompiler::emit_linked_tail_reg(u8 target_reg, bool try_rsb_first,
                                      bool native_ret, bool api_call_tail,
                                      u64 ic_site) {
    AttrScope attr_scope(*this, EmitAttribution::ExitProbe);
    if (!try_rsb_first) {
        if (!switches::core_jit::jit_link_indirect.read_now()) return false;
    }
    if (!s_jit_link_enabled.load(std::memory_order_acquire)) {
        return false;
    }
    // target_reg is live through the lookup. X16/X17/W3/W4/W5 are scratch.
    if (target_reg == 16 || target_reg == 17 || target_reg == 3
        || target_reg == 4 || target_reg == 5) {
        return false;
    }
    // Inline lease: X16/X17 only. target_reg (including X0/X1) stays live.
    emit_span_proof_lease(false);
    constexpr u32 cc_off =
        static_cast<u32>(offsetof(BasicBlock, compiled_link_code));
    static_assert((cc_off & 7) == 0,
                  "BasicBlock::compiled_link_code must be 8-byte aligned");
    static_assert(cc_off < 32768,
                  "BasicBlock::compiled_link_code offset must fit ldr_x_uoff");
    static_assert(offsetof(BasicBlock, start_addr) == 0,
                  "emit_linked_tail_reg assumes start_addr at offset 0");
    // Index-formula asserts live in emit_l1_index().
    constexpr u32 state_rip_off = static_cast<u32>(offsetof(CpuState, rip));
    static_assert((state_rip_off & 7) == 0,
                  "CpuState::rip must be 8-byte aligned");
    static_assert((state_rip_off >> 3) < 4096,
                  "CpuState::rip must fit STR X unsigned offset");

    using namespace arm64;
    if (native_ret && emit_inlined_ret(target_reg, ic_site)) return true;
    // A RET whose native continuation frame matches returns from here with
    // exactly the flag state this tail would hand its L1 target.
    if (native_ret) emit_native_ret_check(target_reg);

    if (shared_link_probe_enabled()) {
        const u8 kind = try_rsb_first ? kProbeRet : kProbeL1Counted;
        if (materialize_link_probe(kind) != nullptr) {
            if (target_reg != REG_SCRATCH0) {
                emit(mov_x(REG_SCRATCH0, target_reg));
            }
            emit_shared_link_probe(kind);
            if (api_call_tail) {
                emit_shared_api_call_exit();
            } else {
                emit_shared_continue_exit(false);
            }
            return true;
        }
    }

    // x64 RET / CALL r/m / JMP r/m: the per-site inline cache, then L1 with
    // both ways inline (emit_linked_tail_reg_ic).
    if (ic_site != 0 && !try_rsb_first && m_jit_ctx.ind_ic != nullptr &&
        (api_call_tail ? call_ic_enabled() : ret_ic_enabled())) {
        emit_linked_tail_reg_ic(target_reg, api_call_tail, ic_site);
        return true;
    }

    // Every lookup below validates the exact guest RIP before using a host
    // link. Thunks are not compiled and therefore miss naturally. Keeping a
    // separate range check here used two flag-setting comparisons on every
    // indirect edge, forcing RET to spill and refill live x86 flags even on a
    // warm RSB/sticky hit. Equality probes and the hop-limit check are kept
    // flag-neutral instead, so the predecessor's PSTATE can flow unchanged
    // into the linked target.

    // Optional sticky → RSB prefix. Shared .hop_and_br keeps a single NZCV
    // fill for depth accounting (sticky/RSB/L1 hits are alternate paths).
    LinkedTailRsbSites rsb;
    bool rsb_emitted = false;

    if (try_rsb_first) {
        rsb_emitted = true;
        emit_linked_tail_reg_rsb_prefix(target_reg, rsb);
    }

    LinkedTailL1Sites l1;
    emit_linked_tail_reg_l1_hit(target_reg, try_rsb_first, rsb_emitted, rsb,
                                l1);

    (void)cc_off;

    // Way 1, its hit copy, the pads and .fallback run only on a way-0 miss:
    // a cold arm, as in emit_cont_tail_stub_body. Not on an API-call tail:
    // a thunk is never a block, so every API call misses L1 and runs the
    // miss side and its in-chain slot test, which belongs in the hot part.
    if (!api_call_tail && switches::core_jit::jit_probe_miss_cold.read_now() &&
        cold_arm_deferrable()) {
        const usize w0 = l1.w0_miss;
        std::vector<ColdArmEntry> entries;
        entries.push_back({w0, [this, w0](i32 disp) {
            const usize to = w0 + static_cast<usize>(disp / 4);
            return cbnz_x(3, cold_branch_disp(w0, to, 19, "L1 way-1 arm"));
        }});
        defer_cold_arm(std::move(entries),
                       [this, target_reg, try_rsb_first, api_call_tail, l1]() {
            emit_linked_tail_reg_miss(target_reg, try_rsb_first, api_call_tail, l1);
        }, /*semantic_helper=*/false, /*calls_helper=*/false, /*resumes=*/false);
        return true;
    }
    m_code_buf[l1.w0_miss] =
        cbnz_x(3, static_cast<i32>(m_code_buf.size() - l1.w0_miss) * 4);
    emit_linked_tail_reg_miss(target_reg, try_rsb_first, api_call_tail, l1);
    return true;
}

// ---------------------------------------------------------------------------
// VITREO_JIT_RET_IC: the per-site indirect-target inline cache.
//
// The x64 RET and CALL/JMP r/m tails used to reach every target through the
// L1 hash probe, with way 1 of the 2-way set in the cold region behind the
// kColdCounter call. Here a tail
// first probes the set of this thread's inline-cache table chosen at compile
// time from the tail's own guest RIP:
//
//   ldr  x5, [x20, #ind_ic]          ; per-thread table, never null
//   add  x5, x5, #set*32             ; 0-2 words
//   ldp  x3, x16, [x5]               ; entry 0: {guest_rip, host_link}
//   eor  x3, x3, target
//   cbnz x3, .ic1
//   cbz  x16, .l1                    ; tag 0 / target 0 of a cleared entry
// .hop:
//   add w22, w22, #1 ; ubfx w4, w22, #12, #1 ; cbnz w4, .fallback
//   br   x16
// .ic1:  entry 1 likewise, then b .hop
// .l1:   the ordinary L1 probe, way 0 and way 1 both inline; a hit moves
//        entry 0 to entry 1 and writes {target, link} as entry 0, then
//        b .hop. A miss is today's fallback (pads, RIP publish, exit).
//
// The set does not depend on the target, so its load issues in parallel
// with the guest stack load that produces it; only EOR+CBNZ wait for it.
// A return site is monomorphic per caller and a vtable call site usually
// is; two entries cover a recursive function's two return sites.
//
// Correctness: an entry is used only on an exact guest-RIP match, and its
// host link is one this thread's L1 handed out, so it is exactly as valid
// as a sticky-ring entry. invalidate_return_predictors() wipes the table
// (SMC, withdraw/promotion, arena reclaim via the predictor epoch, pin-layout
// change, cache clear), as it does the rings. Nothing is pushed or popped,
// so longjmp, PUSH+RET, exceptions and skipped returns cannot desynchronise
// anything: they are just a different target that misses. Every word is
// flag-neutral, so the predecessor's live NZCV still flows across the hop.
// The table is per thread (JitContext), so threads never share entries.
// ---------------------------------------------------------------------------
namespace {
std::atomic<int> g_ind_ic_override{-1};
}  // namespace

bool JitCompiler::ret_ic_enabled() noexcept {
    const int forced = g_ind_ic_override.load(std::memory_order_relaxed);
    if (forced >= 0) return forced != 0;
    static const bool on = switches::core_jit::jit_ret_ic.enabled();
    return on;
}

bool JitCompiler::call_ic_enabled() noexcept {
    const int forced = g_ind_ic_override.load(std::memory_order_relaxed);
    if (forced >= 0) return forced != 0;
    static const bool on = switches::core_jit::jit_ind_ic.enabled();
    return on;
}

void JitCompiler::set_ind_ic_for_test(int value) noexcept {
    g_ind_ic_override.store(value, std::memory_order_relaxed);
}

// ---------------------------------------------------------------------------
// VITREO_JIT_IND_IC_ADAPT: miss-adaptive inline cache.
//
// A site whose two entries are both valid and both wrong (a "full miss")
// pays the probe, the L1 probe and the refill, and gains nothing: sf_mix
// bigskew's 512-target dispatch CALL [m] did that on every iteration (+2.3%
// against no IC). Each 64-byte set holds its u32 full-miss counter at
// +kIndIcCtrOff, after its two entries. At 2^bit full misses the tail leaves the site's
// first probe word (.head), its IC-free L1 probe (.dem) and the counter in
// JitContext::ic_demote_* and exits as an L1 miss would; execute() then
// patches .head to `B .dem` (service_ic_demote). Monomorphic and 2-target
// sites only full-miss on a set collision, so they keep the cache; an
// empty entry (after a wipe) is a cold miss and is not counted.
// The tail zeroes the counter as it exits, so a refused patch (chunk gone,
// already patched by another thread; image code never asks) costs one exit
// per budget. A full miss costs LDR/ADD/STR/TBNZ; any entry-1 hit (one STR
// WZR) restarts the run, so only ~0%-hit sites reach the budget.
// ---------------------------------------------------------------------------
namespace {
struct IcProfSlot {
    u64 rip, is_ir, full, cold, mask, dem_hits, hits, pad;
};
static_assert(sizeof(IcProfSlot) == 64);
constexpr usize kIcProfSlots = usize{1} << 20;
std::mutex g_ic_prof_mu;
IcProfSlot* g_ic_prof{nullptr};
usize g_ic_prof_n{0};
std::atomic<u64> g_ic_demoted{0};
std::atomic<u64> g_ic_refused{0};
}  // namespace
extern std::atomic<u64> g_ic_wipe_full;
extern std::atomic<u64> g_ic_purges;
extern std::atomic<u64> g_ic_wipe_part;
namespace {

const char* ic_prof_path() noexcept {
    static const char* p = switches::core_jit::jit_ind_ic_profile.read_now();
    return (p != nullptr && *p != 0) ? p : nullptr;
}

void ic_prof_dump() {
    const char* path = ic_prof_path();
    if (path == nullptr || g_ic_prof == nullptr) return;
    FILE* f = std::strcmp(path, "-") == 0 ? stderr : std::fopen(path, "w");
    if (f == nullptr) return;
    struct Agg { u64 rip; u64 ir; u64 n; u64 hits, full, cold, dem; u64 mask; };
    std::unordered_map<u64, Agg> by;
    std::lock_guard<std::mutex> lock(g_ic_prof_mu);
    for (usize i = 0; i < g_ic_prof_n; ++i) {
        const IcProfSlot& s = g_ic_prof[i];
        const u64 key = (s.rip << 1) | (s.is_ir & 1);
        Agg& a = by[key];
        a.rip = s.rip; a.ir = s.is_ir; a.n += 1;
        a.hits += s.hits; a.full += s.full; a.cold += s.cold;
        a.dem += s.dem_hits; a.mask |= s.mask;
    }
    std::vector<Agg> v;
    v.reserve(by.size());
    u64 th = 0, tf = 0, tc = 0, td = 0;
    for (auto& [k, a] : by) {
        v.push_back(a);
        th += a.hits; tf += a.full; tc += a.cold; td += a.dem;
    }
    std::sort(v.begin(), v.end(), [](const Agg& x, const Agg& y) {
        return x.hits + x.full + x.cold + x.dem > y.hits + y.full + y.cold + y.dem;
    });
    std::fprintf(f, "# ind-ic profile: sites=%zu emissions=%zu hits=%llu full=%llu "
                 "cold=%llu demoted_execs=%llu demotes=%llu refused=%llu "
                 "wipes_full=%llu wipes_part=%llu purges=%llu\n",
                 v.size(), g_ic_prof_n, (unsigned long long)th,
                 (unsigned long long)tf, (unsigned long long)tc,
                 (unsigned long long)td,
                 (unsigned long long)g_ic_demoted.load(),
                 (unsigned long long)g_ic_refused.load(),
                 (unsigned long long)g_ic_wipe_full.load(),
                 (unsigned long long)g_ic_wipe_part.load(),
                 (unsigned long long)g_ic_purges.load());
    std::fprintf(f, "# rip tier emissions execs hit%% hits full cold demoted_execs "
                 "target_bits(>=distinct targets, max 64)\n");
    const usize top = std::min<usize>(v.size(), 80);
    for (usize i = 0; i < top; ++i) {
        const Agg& a = v[i];
        const u64 ex = a.hits + a.full + a.cold + a.dem;
        std::fprintf(f, "%#llx %s %llu %llu %.1f %llu %llu %llu %llu %d\n",
                     (unsigned long long)a.rip, a.ir ? "ir" : "st",
                     (unsigned long long)a.n, (unsigned long long)ex,
                     ex ? 100.0 * double(a.hits) / double(ex) : 0.0,
                     (unsigned long long)a.hits, (unsigned long long)a.full,
                     (unsigned long long)a.cold, (unsigned long long)a.dem,
                     __builtin_popcountll(a.mask));
    }
    if (f != stderr) std::fclose(f);
}

u64 ic_prof_slot(u64 rip, bool ir) {
    if (ic_prof_path() == nullptr) return 0;
    std::lock_guard<std::mutex> lock(g_ic_prof_mu);
    if (g_ic_prof == nullptr) {
        void* p = ::mmap(nullptr, kIcProfSlots * sizeof(IcProfSlot),
                         PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (p == MAP_FAILED) return 0;
        g_ic_prof = static_cast<IcProfSlot*>(p);
        std::atexit(ic_prof_dump);
    }
    if (g_ic_prof_n >= kIcProfSlots) return 0;
    IcProfSlot* s = &g_ic_prof[g_ic_prof_n++];
    s->rip = rip;
    s->is_ir = ir ? 1 : 0;
    return reinterpret_cast<u64>(s);
}
}  // namespace

namespace {
std::atomic<int> g_ic_adapt_override{-1};
std::atomic<int> g_ic_adapt_bit_override{-1};
}  // namespace

bool JitCompiler::ind_ic_adapt_enabled() noexcept {
    const int forced = g_ic_adapt_override.load(std::memory_order_relaxed);
    if (forced >= 0) return forced != 0;
    static const bool on = switches::core_jit::jit_ind_ic_adapt.enabled();
    return on;
}

u32 JitCompiler::ind_ic_adapt_bit() noexcept {
    const int forced = g_ic_adapt_bit_override.load(std::memory_order_relaxed);
    if (forced >= 1 && forced <= 24) return static_cast<u32>(forced);
    static const u32 bit = [] {
        const char* s = switches::core_jit::jit_ind_ic_adapt_bits.read_now();
        long v = (s != nullptr && *s != 0) ? std::strtol(s, nullptr, 10) : 10;
        if (v < 1) v = 1;
        if (v > 24) v = 24;
        return static_cast<u32>(v);
    }();
    return bit;
}

void JitCompiler::set_ind_ic_adapt_for_test(int on, int bit) noexcept {
    g_ic_adapt_override.store(on, std::memory_order_relaxed);
    g_ic_adapt_bit_override.store(bit, std::memory_order_relaxed);
}

u64 JitCompiler::ind_ic_demotions_for_test() noexcept {
    return g_ic_demoted.load(std::memory_order_relaxed);
}

std::atomic<u64> g_ic_wipe_full{0};
std::atomic<u64> g_ic_wipe_part{0};

void JitCompiler::wipe_ind_ic() noexcept {
    static_assert(JitContext::kIcFillWords * 64 == kIndIcSets);
    u64* const bits = m_jit_ctx.ic_fill_bits;
    u32 n = 0;
    for (u32 w = 0; w < JitContext::kIcFillWords; ++w) {
        n += static_cast<u32>(__builtin_popcountll(bits[w]));
    }
    if (n == 0) return;
    u8* const tab = static_cast<u8*>(m_jit_ctx.ind_ic);
    if (n > kIndIcSets / 4) {
        g_ic_wipe_full.fetch_add(1, std::memory_order_relaxed);
        std::memset(tab, 0, kIndIcBytes);
        std::memset(bits, 0, sizeof(m_jit_ctx.ic_fill_bits));
        return;
    }
    g_ic_wipe_part.fetch_add(1, std::memory_order_relaxed);
    for (u32 w = 0; w < JitContext::kIcFillWords; ++w) {
        u64 m = bits[w];
        bits[w] = 0;
        while (m != 0) {
            const u32 b = static_cast<u32>(__builtin_ctzll(m));
            m &= m - 1;
            std::memset(tab + usize{w * 64 + b} * kIndIcSetBytes, 0,
                        kIndIcSetBytes);
        }
    }
}

std::atomic<u64> g_ic_purges{0};

void JitCompiler::purge_ind_ic_tag(u64 tag) noexcept {
    g_ic_purges.fetch_add(1, std::memory_order_relaxed);
    u8* const tab = static_cast<u8*>(m_jit_ctx.ind_ic);
    for (u32 w = 0; w < JitContext::kIcFillWords; ++w) {
        u64 m = m_jit_ctx.ic_fill_bits[w];
        while (m != 0) {
            const u32 b = static_cast<u32>(__builtin_ctzll(m));
            m &= m - 1;
            u64* const e = reinterpret_cast<u64*>(
                tab + usize{w * 64 + b} * kIndIcSetBytes);
            if (e[0] == tag) { e[0] = 0; e[1] = 0; }
            if (e[2] == tag) { e[2] = 0; e[3] = 0; }
        }
    }
}

void JitCompiler::service_ic_demote() noexcept {
    using namespace arm64;
    auto* head = reinterpret_cast<u32*>(m_jit_ctx.ic_demote_head);
    const auto* to = reinterpret_cast<const u32*>(m_jit_ctx.ic_demote_to);
    m_jit_ctx.ic_demote_head = 0;
    m_jit_ctx.ic_demote_to = 0;
    m_jit_ctx.ic_demote_ctr = 0;
    constexpr u32 ic_off = static_cast<u32>(offsetof(JitContext, ind_ic));
    const u32 head_word = ldr_x_uoff(5, REG_JIT_CTX, ic_off >> 3);
    const u32 dem_word = l1_load_word(16);
    const i64 bytes = reinterpret_cast<const u8*>(to) -
                      reinterpret_cast<const u8*>(head);
    const bool ok = head != nullptr && bytes > 0 && bytes < (i64{1} << 26) &&
                    (bytes & 3) == 0 &&
                    JitCodeArena::arena_patch_word_expect(
                        head, head_word, to, dem_word,
                        b_imm(static_cast<i32>(bytes)));
    if (ok) {
        g_ic_demoted.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    // The tail zeroed the counter before it exited: a refused site asks
    // again after another full budget. Refusals are rare: image code never
    // emits the request, and a site another thread already patched no
    // longer runs its probe.
    g_ic_refused.fetch_add(1, std::memory_order_relaxed);
}

bool JitCompiler::cont_way1_inline() noexcept {
    static const bool on = switches::core_jit::jit_cont_way1_inline.enabled();
    const int forced = g_ind_ic_override.load(std::memory_order_relaxed);
    return on && forced != 0;
}

bool JitCompiler::shadow_call_ind_enabled() const noexcept {
    return m_cfg.shadow_call_ind_enabled && native_callret_block() &&
           (!m_cfg.shadow_rspidx_enabled || shadow_rspidx_active());
}

bool JitCompiler::shadow_pad_stack_rip() const noexcept {
    static const bool on = switches::core_jit::jit_shadow_pad_stack_rip.enabled();
    const u8 rsp = static_cast<u8>(RegIndex::RSP);
    return on && m_cfg.shadow_ret_enabled && native_callret_block() &&
           m_cfg.linear64 && m_linear_base_pinned && m_pins_live &&
           m_pin_arm[rsp] != 0xFF;
}

bool JitCompiler::shadow_rspidx_active() const noexcept {
    const u8 rsp = static_cast<u8>(RegIndex::RSP);
    return m_cfg.shadow_rspidx_enabled && native_callret_block() &&
           (m_cfg.linear64 || !m_block_is_64bit) && m_linear_base_pinned &&
           m_pins_live && m_pin_arm[rsp] != 0xFF;
}

bool JitCompiler::call_head_patch_on() noexcept {
    static const bool on = switches::core_jit::jit_call_head_patch.enabled();
    return on;
}

void JitCompiler::emit_load_pushed_return_rip(u8 dst) {
    // One word, through the mapping the CALL has just stored it through: a
    // load through the other one would have to wait for that store to leave
    // the store buffer.
    const u8 rsp = m_pin_arm[static_cast<u8>(RegIndex::RSP)];
    emit(direct_access_possible() ? arm64::ordered_unscaled(false, dst, rsp, 0, 8)
                                  : arm64::ldr_x_reg(dst, REG_LINEAR_BASE, rsp));
}

u8 JitCompiler::pushed_return_rip_reg() const noexcept {
    // The register the CALL's store took the return RIP from, when that store
    // is the last word: `STLUR Xt, [Xrsp]`. A direct access that is refused
    // completes with every register kept (linear_fault_direct.cpp), so Xt
    // holds the RIP on every way to here.
    if (!direct_access_possible() || m_code_buf.empty()) return 0xFF;
    const u32 word = m_code_buf.back();
    const u8 value = static_cast<u8>(word & 31u);
    if (value == 3 || value == 4 || value == 17 || value == 31) return 0xFF;
    const u8 rsp = m_pin_arm[static_cast<u8>(RegIndex::RSP)];
    return word == arm64::ordered_unscaled(true, value, rsp, 0, 8) ? value : u8{0xFF};
}

void JitCompiler::emit_shadow_tab_push(u64 ret_rip, u32 words_to_bl) {
    using namespace arm64;
    const bool wide = m_block_is_64bit;
    const u8 rsp = m_pin_arm[static_cast<u8>(RegIndex::RSP)];
    u8 rip = wide ? pushed_return_rip_reg() : u8{4};
    // X3 = the end of the slot's entry (shadow_tab_entry).
    emit(and_w_imm(4, rsp, wide ? kShadowTabRspMask : kShadowTabEspMask));
    emit(sub_x_lsl(3, REG_JIT_CTX, 4, wide ? 1 : 2));
    if (!wide) emit_mov_imm32(4, static_cast<u32>(ret_rip));
    else if (rip == 0xFF) emit_load_pushed_return_rip(rip = 4);
    // The word after the BL/BLR that follows (words_to_bl words later).
    emit(adr_x(17, static_cast<i64>(3 + words_to_bl) * 4));
    emit(stp_x_off(rip, 17, 3, -2));
}

void JitCompiler::emit_shadow_call_blr(u64 ret_rip) {
    using namespace arm64;
    if (m_cfg.shadow_rspidx_enabled) {
        emit_shadow_tab_push(ret_rip);
        emit(0xD63F0200u);  // BLR X16
        m_vregs_clobbered = true;
        m_link_miss_flags.armed = false;
        // VITREO_JIT_CALL_CONT_INLINE: the next segment follows the BLR; the
        // inline-cache miss paths go out of line (emit_linked_tail_reg_ic).
        if (cont_inline_next(ret_rip)) {
            m_cont_pending = true;
            m_cont_pending_edge = LinkEdge::JmpRel;
            m_cont_pending_hop_cap = static_cast<usize>(-1);
            m_cont_bl_end = m_code_buf.size();
            return;
        }
        emit_update_rip(ret_rip);
        emit_tail_link_or_exit(ret_rip, LinkEdge::JmpRel);
        return;
    }
    // X16 = the callee's linked entry; X3/X4/X5/X17 are free at .hop.
    emit(ldr_x_uoff(3, REG_JIT_CTX, JIT_CTX_OFF_SHADOW_RET_TOP >> 3));
    emit(add_x_imm(4, 3, 16));
    emit(bfi_x(3, 4, 0, kShadowRetWrapBits));
    emit_mov_imm64(4, static_cast<i64>(ret_rip));
    const usize adr_pos = m_code_buf.size();
    emit(0);  // ADR X17, .cont
    emit(stp_x_off(4, 17, 3, 0));
    emit(str_x_uoff(3, REG_JIT_CTX, JIT_CTX_OFF_SHADOW_RET_TOP >> 3));
    emit(0xD63F0200u);  // BLR X16: the host return stack gets .cont
    const usize cont = m_code_buf.size();
    m_code_buf[adr_pos] =
        adr_x(17, static_cast<i64>(cont - adr_pos) * 4);
    // .cont: entered only by the callee's native RET (emit_native_ret_check),
    // with the callee's pins and the flag state its RET tail publishes. The
    // callee may have changed any XMM; nothing pending from this block's
    // flag producers applies any more.
    m_vregs_clobbered = true;
    m_link_miss_flags.armed = false;
    emit_update_rip(ret_rip);
    emit_tail_link_or_exit(ret_rip, LinkEdge::JmpRel);
}

void JitCompiler::emit_linked_tail_reg_ic(u8 t, bool api_call_tail,
                                          u64 site_rip) {
    using namespace arm64;
    constexpr u32 ic_off = static_cast<u32>(offsetof(JitContext, ind_ic));
    constexpr u32 dirty_off =
        static_cast<u32>(offsetof(JitContext, ind_ic_dirty));
    static_assert((ic_off & 7) == 0 && (ic_off >> 3) < 4096,
                  "JitContext::ind_ic must fit ldr_x_uoff");
    static_assert((dirty_off & 7) == 0 && (dirty_off >> 3) < 4096,
                  "JitContext::ind_ic_dirty must fit str_x_uoff");
    static_assert(kIndIcSetBytes == 64 && kIndIcBytes <= (1u << 24),
                  "set offsets are formed with ADD #imm12 and ADD #imm12, LSL #12");
    static_assert(sizeof(BlockCache::L1Entry) == 32 &&
                      offsetof(BlockCache::L1Entry, tag) == 0 &&
                      offsetof(BlockCache::L1Entry, link_code) == 8,
                  "the L1 part LDPs tag/link_code and reads way 1 at +32");
    static const bool one_way = switches::core_jit::jit_ret_ic_1way.enabled();
    const bool two_way = !one_way;
    auto here = [this]() { return m_code_buf.size(); };

    const u32 off = ind_ic_set_index(site_rip) * kIndIcSetBytes;
    // VITREO_JIT_IND_IC_ADAPT: image code is never patched.
    const bool adapt = ind_ic_adapt_enabled() && !image_emit_thread();
    const u64 prof = ic_prof_slot(site_rip, m_ic_emit_ir);
    if (prof != 0) note_unrelocatable_host_bake();
    const usize head_pos = here();
    emit(ldr_x_uoff(5, REG_JIT_CTX, ic_off >> 3));
    if ((off >> 12) != 0) emit(add_x_imm_lsl12(5, 5, off >> 12));
    if ((off & 0xFFFu) != 0) emit(add_x_imm(5, 5, off & 0xFFFu));
    emit(ldp_x_off(3, 16, 5, 0));
    emit(eor_x(3, 3, t));
    const usize ic0_miss = here();
    emit(0);  // CBNZ X3 -> .ic1 (or .l1)
    const usize ic0_null = here();
    emit(0);  // CBZ X16 -> .l1
    // VITREO_JIT_IND_IC_PROFILE: entry 0 and entry 1 hits count here.
    const usize hit_pos = here();
    if (prof != 0) {
        emit_mov_imm64(4, static_cast<i64>(prof + 6 * 8));
        emit(ldr_x_uoff(3, 4, 0));
        emit(add_x_imm(3, 3, 1));
        emit(str_x_uoff(3, 4, 0));
    }
    // .hop: host link in X16, shared by every hit.
    const usize hop_pos = here();
    const bool tb = hop_cap_tbnz();
    const usize cap_pos = emit_hop_cap_test(tb);
    const bool pending_before = m_cont_pending;
    if (m_shadow_call_ret_rip != 0 && api_call_tail) {
        emit_shadow_call_blr(m_shadow_call_ret_rip);
    } else {
        emit(br(16));
    }
    IndIcRest rest;
    rest.t = t;
    rest.api_call_tail = api_call_tail;
    rest.two_way = two_way;
    rest.tb = tb;
    rest.ic0_miss = ic0_miss;
    rest.ic0_null = ic0_null;
    rest.hop_pos = hop_pos;
    rest.cap_pos = cap_pos;
    rest.seg_start = m_block_start_addr;
    rest.head_pos = head_pos;
    rest.set_idx = off / kIndIcSetBytes;
    rest.adapt = adapt;
    rest.shadow_blr = m_shadow_call_ret_rip != 0 && api_call_tail;
    rest.hit_pos = hit_pos;
    rest.prof = prof;
    if (!pending_before && m_cont_pending &&
        m_code_buf.size() == m_cont_bl_end) {
        // An inline continuation starts right after the hop's BLR.
        m_cont_ic_rests.push_back(rest);
        return;
    }
    if (m_ic_rest_cold_ok) {
        m_cold_ic_rests.push_back(rest);
        return;
    }
    emit_ind_ic_rest(rest);
}

void JitCompiler::emit_flush_cold_ic_rests() {
    m_ic_rest_cold_ok = false;
    if (m_cold_ic_rests.empty()) return;
    AttrScope attr_scope(*this, EmitAttribution::ExitProbe);
    const u64 saved_start = m_block_start_addr;
    std::vector<IndIcRest> rests;
    rests.swap(m_cold_ic_rests);
    for (const IndIcRest& r : rests) {
        m_block_start_addr = r.seg_start;
        m_link_miss_flags.armed = false;
        emit_ind_ic_rest(r);
    }
    m_block_start_addr = saved_start;
}

void JitCompiler::emit_ind_ic_rest(const IndIcRest& r) {
    using namespace arm64;
    constexpr usize npos = static_cast<usize>(-1);
    auto here = [this]() { return m_code_buf.size(); };
    auto disp = [](usize from, usize to) {
        return static_cast<i32>(static_cast<i64>(to) - static_cast<i64>(from)) * 4;
    };
    const u8 t = r.t;
    const bool api_call_tail = r.api_call_tail;
    const bool two_way = r.two_way;
    const bool tb = r.tb;
    const usize ic0_miss = r.ic0_miss;
    const usize ic0_null = r.ic0_null;
    const usize hop_pos = r.hop_pos;
    const usize cap_pos = r.cap_pos;

    const bool adapt = r.adapt;
    const u64 prof = r.prof;
    auto prof_bump = [&](u32 field) {
        if (prof == 0) return;
        emit_mov_imm64(4, static_cast<i64>(prof + field * 8));
        emit(ldr_x_uoff(3, 4, 0));
        emit(add_x_imm(3, 3, 1));
        emit(str_x_uoff(3, 4, 0));
    };
    const bool count_full = adapt || prof != 0;

    usize ic1_miss = npos, ic1_null = npos, ic1_b = npos, ic1_pos = npos;
    if (two_way) {
        // Entry 1. Empty (link 0): a cold miss. Valid but another target,
        // after entry 0 missed too: a full miss (VITREO_JIT_IND_IC_ADAPT).
        ic1_pos = here();
        emit(ldp_x_off(3, 16, 5, 2));  // entry 1 at +16
        ic1_null = here();
        emit(0);  // CBZ X16 -> .cold / .l1
        emit(eor_x(3, 3, t));
        ic1_miss = here();
        emit(0);  // CBNZ X3 -> .full / .l1
        // Any entry-1 hit restarts the site's full-miss run: only a site
        // that misses 2^bit times with no entry-1 hit between is demoted.
        if (adapt) emit(str_w_uoff(31, 5, kIndIcCtrOff >> 2));
        ic1_b = here();
        emit(0);  // B .hit
    }
    // .cold (profile only): count, then .l1.
    usize cold_pos = npos, cold_b = npos;
    if (prof != 0) {
        cold_pos = here();
        prof_bump(3);
        cold_b = here();
        emit(0);  // B .l1
    }
    // .full: count, demote at the budget, else fall into .l1. X5 (the set)
    // is live; X3/X4/X16/X17 are free until .l1 reloads them.
    usize full_pos = npos, ctr_demote = npos;
    if (count_full) {
        full_pos = here();
        if (prof != 0) {
            prof_bump(2);
            // Target spread: bit ((target >> 4) & 63) of the mask word.
            emit_mov_imm64(4, static_cast<i64>(prof + 4 * 8));
            emit(ubfx_x(17, t, 4, 6));
            emit(movz_x(16, 1, 0));
            emit(lslv_x(16, 16, 17));
            emit(ldr_x_uoff(3, 4, 0));
            emit(orr_x(3, 3, 16));
            emit(str_x_uoff(3, 4, 0));
        }
        if (adapt) {
            emit(ldr_w_uoff(3, 5, kIndIcCtrOff >> 2));
            emit(add_w_imm(3, 3, 1));
            emit(str_w_uoff(3, 5, kIndIcCtrOff >> 2));
            ctr_demote = here();
            emit(0);  // TBNZ W3, #bit -> .demote
        }
    }

    // .l1: the ordinary probe; X5 (the set) stays live across it.
    const usize l1_pos = here();
    emit(l1_load_word(16));
    const usize cbz_l1 = l1_always_present() ? npos : here();
    if (cbz_l1 != npos) emit(0);
    emit_l1_index(3, t);
    emit_l1_set_address(17, 16, 3);  // X17 = &set (way 0)
    emit(ldp_x_off(3, 16, 17, 0));
    emit(eor_x(3, 3, t));
    const usize l1w0_miss = here();
    emit(0);  // CBNZ X3 -> .l1w1
    // .l1_hit: X16 = link_code of the matching way.
    const usize l1_hit = here();
    const usize l1_nocode = here();
    emit(0);  // CBZ X16 -> no compiled code
    emit_link_hit_counter(static_cast<u32>(offsetof(JitContext, ind_l1_hits)));
    // Image sites cannot rewrite their IC head after a long run of
    // misses. A shared body can be reached directly from a validated
    // slot, without evicting either cached private entry. Preserve the
    // normal call continuation protocol for shadow BLR sites.
    usize shared_cap = npos;
    if (!r.shadow_blr && !adapt) {
        emit(ldr_x_uoff(3, 17, offsetof(BlockCache::L1Entry, shared_entry) / sizeof(u64)));
        const usize no_shared = here();
        emit(0);
        shared_cap = emit_hop_cap_test(tb);
        emit_shared_entry_branch();
        m_code_buf[no_shared] = cbz_x(3, disp(no_shared, here()));
    }
    if (two_way) {
        emit(ldp_x_off(3, 4, 5, 0));
        emit(stp_x_off(3, 4, 5, 2));
    }
    // Mark the set for a selective wipe (wipe_ind_ic) on its first fill
    // since the last one: a set whose entry 0 was live is marked already.
    {
        constexpr u32 bits_off =
            static_cast<u32>(offsetof(JitContext, ic_fill_bits));
        const u32 word_off = bits_off + (r.set_idx / 64) * 8;
        const u64 bit = u64{1} << (r.set_idx % 64);
        usize skip = npos;
        if (two_way) {
            skip = here();
            emit(0);  // CBNZ X4 -> .marked (entry 0 was live)
        }
        emit(ldr_x_uoff(3, REG_JIT_CTX, word_off >> 3));
        emit(0xB2000000u | (logical_imm("orr_x_imm", bit, 64) << 10) |
             (3u << 5) | 3u);  // ORR X3, X3, #bit
        emit(str_x_uoff(3, REG_JIT_CTX, word_off >> 3));
        if (skip != npos) m_code_buf[skip] = cbnz_x(4, disp(skip, here()));
    }
    emit(stp_x_off(t, 16, 5, 0));
    const usize l1_b = here();
    emit(0);  // B .hop
    // .l1w1
    const usize l1w1 = here();
    emit(add_x_imm(17, 17, sizeof(BlockCache::L1Entry)));
    emit(ldp_x_off(3, 16, 17, 0));
    emit(eor_x(3, 3, t));
    const usize l1w1_miss = here();
    emit(0);  // CBNZ X3 -> address mismatch
    const usize l1w1_b = here();
    emit(0);  // B .l1_hit

    // ---- DIAGNOSTIC landing pads (VITREO_JIT_EXIT_STATS), as in
    // emit_linked_tail_reg_miss.
    const bool exit_stats = jit_exit_stats_enabled();
    std::vector<usize> pad_to_fallback;
    auto make_pad = [&](JitExitReason reason) -> usize {
        if (!exit_stats) return npos;
        const usize pos = here();
        emit_exit_reason(reason);
        pad_to_fallback.push_back(here());
        emit(0);  // B .fallback
        return pos;
    };
    const usize pad_l1_null = make_pad(JitExitReason::IndTailLinkDisabled);
    const usize pad_addr = make_pad(JitExitReason::IndTailL1AddrMismatch);
    const usize pad_no_code = make_pad(JitExitReason::IndTailNoCompiledCode);
    const usize pad_hop_cap = make_pad(JitExitReason::IndTailHopCap);
    const usize fallback_pos = here();
    for (const usize pos : pad_to_fallback) {
        m_code_buf[pos] = b_imm(disp(pos, fallback_pos));
    }
    auto dest = [&](usize pad) { return pad != npos ? pad : fallback_pos; };

    const usize l1_target_full = count_full ? full_pos : l1_pos;
    const usize l1_target_cold = cold_pos != npos ? cold_pos : l1_pos;
    m_code_buf[ic0_miss] = cbnz_x(3, disp(ic0_miss, two_way ? ic1_pos : l1_target_full));
    m_code_buf[ic0_null] = cbz_x(16, disp(ic0_null, l1_target_cold));
    m_code_buf[cap_pos] = hop_cap_branch(tb, cap_pos, dest(pad_hop_cap));
    if (two_way) {
        m_code_buf[ic1_null] = cbz_x(16, disp(ic1_null, l1_target_cold));
        m_code_buf[ic1_miss] = cbnz_x(3, disp(ic1_miss, l1_target_full));
        m_code_buf[ic1_b] = b_imm(disp(ic1_b, r.hit_pos));
    }
    if (cold_b != npos) m_code_buf[cold_b] = b_imm(disp(cold_b, l1_pos));
    if (cbz_l1 != npos) m_code_buf[cbz_l1] = cbz_x(16, disp(cbz_l1, dest(pad_l1_null)));
    m_code_buf[l1w0_miss] = cbnz_x(3, disp(l1w0_miss, l1w1));
    m_code_buf[l1_nocode] = cbz_x(16, disp(l1_nocode, dest(pad_no_code)));
    if (shared_cap != npos)
        m_code_buf[shared_cap] = hop_cap_branch(tb, shared_cap, dest(pad_hop_cap));
    m_code_buf[l1_b] = b_imm(disp(l1_b, hop_pos));
    m_code_buf[l1w1_miss] = cbnz_x(3, disp(l1w1_miss, dest(pad_addr)));
    m_code_buf[l1w1_b] = b_imm(disp(l1w1_b, l1_hit));

    // Same exit as emit_linked_tail_reg_miss: publish RIP and the hop count
    // only when leaving for the dispatcher (or the in-chain API exit).
    constexpr u32 state_rip_off = static_cast<u32>(offsetof(CpuState, rip));
    emit(str_x_uoff(t, REG_CPU_STATE, state_rip_off >> 3));
    emit(str_w_uoff(REG_LOOP_CTR, REG_CPU_STATE, jit_iters_offset() >> 2));
    if (api_call_tail) {
        emit_shared_api_call_exit();
    } else {
        emit_shared_continue_exit(false);
    }
    if (!adapt) return;

    // .demote: name the site, restart its budget, leave as an L1 miss.
    constexpr u32 dh_off = static_cast<u32>(offsetof(JitContext, ic_demote_head));
    constexpr u32 dt_off = static_cast<u32>(offsetof(JitContext, ic_demote_to));
    constexpr u32 dc_off = static_cast<u32>(offsetof(JitContext, ic_demote_ctr));
    const usize demote_pos = here();
    m_code_buf[ctr_demote] = tbnz(3, ind_ic_adapt_bit(), disp(ctr_demote, demote_pos));
    const usize adr_head = here();
    emit(0);  // ADR X16, .head
    const usize adr_dem = here();
    emit(0);  // ADR X17, .dem
    emit(str_x_uoff(16, REG_JIT_CTX, dh_off >> 3));
    emit(str_x_uoff(17, REG_JIT_CTX, dt_off >> 3));
    emit(str_x_uoff(5, REG_JIT_CTX, dc_off >> 3));
    emit(str_w_uoff(31, 5, kIndIcCtrOff >> 2));  // WZR: a refused patch costs one exit per budget
    const usize demote_b = here();
    emit(0);  // B .fallback
    m_code_buf[demote_b] = b_imm(disp(demote_b, fallback_pos));

    // .dem: the demoted site's L1 probe (both ways), no inline-cache words,
    // no refill; .head becomes `B .dem`. Same exits as the L1 probe above.
    const usize dem_pos = here();
    m_code_buf[adr_head] = adr_x(16, disp(adr_head, r.head_pos));
    m_code_buf[adr_dem] = adr_x(17, disp(adr_dem, dem_pos));
    emit(l1_load_word(16));
    const usize d_cbz = l1_always_present() ? npos : here();
    if (d_cbz != npos) emit(0);
    emit_l1_index(3, t);
    emit_l1_set_address(17, 16, 3);
    emit(ldp_x_off(3, 16, 17, 0));
    emit(eor_x(3, 3, t));
    const usize d_w0 = here();
    emit(0);  // CBNZ X3 -> .dw1
    const usize d_hit = here();
    emit(0);  // CBZ X16 -> no compiled code
    emit_link_hit_counter(static_cast<u32>(offsetof(JitContext, ind_l1_hits)));
    prof_bump(5);
    usize d_cap = npos, d_b = npos;
    if (r.shadow_blr) {
        d_b = here();
        emit(0);  // B .hop (its BLR form)
    } else {
        d_cap = emit_hop_cap_test(tb);
        emit_shared_entry_probe();
        emit(br(16));
    }
    const usize d_w1 = here();
    emit(add_x_imm(17, 17, sizeof(BlockCache::L1Entry)));
    emit(ldp_x_off(3, 16, 17, 0));
    emit(eor_x(3, 3, t));
    const usize d_w1_miss = here();
    emit(0);  // CBNZ X3 -> address mismatch
    const usize d_w1_b = here();
    emit(0);  // B .dhit
    if (d_cbz != npos) m_code_buf[d_cbz] = cbz_x(16, disp(d_cbz, dest(pad_l1_null)));
    m_code_buf[d_w0] = cbnz_x(3, disp(d_w0, d_w1));
    m_code_buf[d_hit] = cbz_x(16, disp(d_hit, dest(pad_no_code)));
    if (d_cap != npos) m_code_buf[d_cap] = hop_cap_branch(tb, d_cap, dest(pad_hop_cap));
    if (d_b != npos) m_code_buf[d_b] = b_imm(disp(d_b, hop_pos));
    m_code_buf[d_w1_miss] = cbnz_x(3, disp(d_w1_miss, dest(pad_addr)));
    m_code_buf[d_w1_b] = b_imm(disp(d_w1_b, d_hit));
}

void JitCompiler::emit_linked_tail_reg_rsb_prefix(u8 target_reg,
                                                  LinkedTailRsbSites& rsb) {
    using namespace arm64;
    constexpr u32 rsb_off = rsb_base_off();
    constexpr u32 top_off = rsb_top_off();
    constexpr u32 sticky_rip = sticky_rip_off();
    constexpr u32 sticky_host = sticky_host_off();
    constexpr u8 kIdxBits = 4;

    // 2-deep sticky ring: probe slot0 then slot1 before RSB.
    emit(ldr_x_uoff(17, REG_JIT_CTX, sticky_rip >> 3));
    emit(ldr_x_uoff(16, REG_JIT_CTX, sticky_host >> 3));
    emit(eor_x(17, target_reg, 17));
    const usize sticky0_bne = m_code_buf.size();
    emit(0);  // CBNZ X17 → .sticky1
    const usize sticky0_cbz = m_code_buf.size();
    emit(0);  // CBZ X16 → .sticky1
    // DIAGNOSTIC: ret_sticky_*[0] supplied the host link.
    emit_link_hit_counter(
        static_cast<u32>(offsetof(JitContext, ret_sticky0_hits)));
    rsb.sticky0_b_hop = m_code_buf.size();
    emit(0);  // B .hop_and_br (host already in X16)

    // .sticky1:
    const usize sticky1_pos = m_code_buf.size();
    m_code_buf[sticky0_bne] =
        cbnz_x(17, static_cast<i32>(sticky1_pos - sticky0_bne) * 4);
    m_code_buf[sticky0_cbz] =
        cbz_x(16, static_cast<i32>(sticky1_pos - sticky0_cbz) * 4);

    emit(ldr_x_uoff(17, REG_JIT_CTX, (sticky_rip + 8) >> 3));
    emit(ldr_x_uoff(16, REG_JIT_CTX, (sticky_host + 8) >> 3));
    emit(eor_x(17, target_reg, 17));
    const usize sticky1_bne = m_code_buf.size();
    emit(0);  // CBNZ X17 → .rsb_or_l1
    const usize sticky1_cbz = m_code_buf.size();
    emit(0);  // CBZ X16 → .rsb_or_l1
    // DIAGNOSTIC: ret_sticky_*[1] supplied the host link.
    emit_link_hit_counter(
        static_cast<u32>(offsetof(JitContext, ret_sticky1_hits)));
    rsb.sticky1_b_hop = m_code_buf.size();
    emit(0);  // B .hop_and_br

    // .rsb_or_l1:
    const usize rsb_or_l1_pos = m_code_buf.size();
    m_code_buf[sticky1_bne] =
        cbnz_x(17, static_cast<i32>(rsb_or_l1_pos - sticky1_bne) * 4);
    m_code_buf[sticky1_cbz] =
        cbz_x(16, static_cast<i32>(rsb_or_l1_pos - sticky1_cbz) * 4);

    emit(ldr_w_uoff(3, REG_JIT_CTX, top_off >> 2));
    rsb.rsb_b_l1_empty = m_code_buf.size();
    emit(0);  // CBZ W3 → .l1 (empty)

    emit(sub_w_imm(3, 3, 1));
    emit(str_w_uoff(3, REG_JIT_CTX, top_off >> 2));

    emit(ubfx_x(4, 3, 0, kIdxBits));
    if (rsb_off <= 4095) {
        emit(add_x_imm(16, REG_JIT_CTX, rsb_off));
    } else {
        emit_mov_imm32(17, rsb_off);
        emit(add_x(16, REG_JIT_CTX, 17));
    }
    emit(add_x_lsl(16, 16, 4, 4));  // &rsb[idx]

    emit(ldp_x_off(17, 16, 16, 0));  // guest_rip and host_link
    emit(eor_x(17, 17, target_reg));
    rsb.rsb_bne_l1 = m_code_buf.size();
    emit(0);  // CBNZ X17 → .l1 (top already popped)

    rsb.rsb_b_l1_null = m_code_buf.size();
    emit(0);  // CBZ X16 → .l1 (already popped; do not clear RSB)

    // DIAGNOSTIC: the software RSB supplied the host link.
    emit_link_hit_counter(
        static_cast<u32>(offsetof(JitContext, ret_rsb_hits)));
    rsb.rsb_b_hop = m_code_buf.size();
    emit(0);  // B .hop_and_br
}

void JitCompiler::emit_linked_tail_reg_l1_hit(u8 target_reg,
                                              bool try_rsb_first,
                                              bool rsb_emitted,
                                              const LinkedTailRsbSites& rsb,
                                              LinkedTailL1Sites& l1) {
    using namespace arm64;
    constexpr u32 sticky_rip = sticky_rip_off();
    constexpr u32 sticky_host = sticky_host_off();
    constexpr u32 sticky_i = sticky_i_off();

    // .l1:
    const usize l1_pos = m_code_buf.size();
    if (rsb_emitted) {
        m_code_buf[rsb.rsb_b_l1_empty] =
            cbz_w(3, static_cast<i32>(l1_pos - rsb.rsb_b_l1_empty) * 4);
        m_code_buf[rsb.rsb_bne_l1] =
            cbnz_x(17, static_cast<i32>(l1_pos - rsb.rsb_bne_l1) * 4);
        m_code_buf[rsb.rsb_b_l1_null] =
            cbz_x(16, static_cast<i32>(l1_pos - rsb.rsb_b_l1_null) * 4);
    }

    emit(l1_load_word(16));
    // Never null (BlockCache::empty_l1), so no null test unless asked for.
    l1.cbz_l1_pos =
        l1_always_present() ? static_cast<usize>(-1) : m_code_buf.size();
    if (l1.cbz_l1_pos != static_cast<usize>(-1)) emit(0);

    // index = rip & (L1-1); slot = l1[index]
    emit_l1_index(3, target_reg);
    // X17 = &m_l1[idx]; one LDP then gets both the tag and the entry pointer.
    // This is the indirect/RET dispatch tail -- the OTHER hot path, and the one
    // a switch-dispatch loop takes on its jump table. Same reasoning as
    // emit_cont_tail_stub_body(): the slot used to be a BasicBlock*, so this
    // was three dependent loads deep.
    static_assert(sizeof(BlockCache::L1Entry) == 32,
                  "reg tail scales the L1 set index by 64");
    emit_l1_set_address(17, 16, 3);    // X17 = &set (way 0)

    // An empty slot has tag 0 and fails the compare like any other miss, so
    // the old "slot is null" branch is gone.
    emit(ldp_x_off(3, 16, 17, 0));   // X3 = tag, X16 = link_code (way 0)
    emit(eor_x(3, 3, target_reg));
    // Way-0 hits fall through; way 1 is probed out of line after the BR (see
    // emit_cont_tail_stub_body).
    l1.w0_miss = m_code_buf.size();
    emit(0);                          // CBNZ X3 -> .way1
    l1.hit_pos = m_code_buf.size();
    l1.cbz_cc_pos = m_code_buf.size();
    emit(0);

    // DIAGNOSTIC: only the L1 path falls through to here; the sticky/RSB hits
    // branch to .hop_and_br below and so skip this counter.
    emit_link_hit_counter(static_cast<u32>(
        try_rsb_first ? offsetof(JitContext, ret_l1_hits)
                      : offsetof(JitContext, ind_l1_hits)));

    // .hop_and_br: host in X16 (sticky/RSB hit branch here; L1 falls through)
    const usize hop_pos = m_code_buf.size();
    if (rsb_emitted) {
        m_code_buf[rsb.sticky0_b_hop] =
            b_imm(static_cast<i32>(hop_pos - rsb.sticky0_b_hop) * 4);
        m_code_buf[rsb.sticky1_b_hop] =
            b_imm(static_cast<i32>(hop_pos - rsb.sticky1_b_hop) * 4);
        m_code_buf[rsb.rsb_b_hop] =
            b_imm(static_cast<i32>(hop_pos - rsb.rsb_b_hop) * 4);
    }

    // ADD W22 + UBFX + CBNZ (or, in an image, TBNZ W22) are flag-neutral, so
    // the guest's carried NZCV can flow into the linked target; the count
    // stays in a register, so a hop pays no JitContext load/store for it.
    l1.hop_cap_tbnz = hop_cap_tbnz();
    l1.bhs_pos = emit_hop_cap_test(l1.hop_cap_tbnz);

    // MRU-write sticky ring on every successful RET hop (not JMP/CALL).
    if (try_rsb_first) {
        emit(ldr_w_uoff(3, REG_JIT_CTX, sticky_i >> 2));
        emit(ubfx_x(4, 3, 0, 1));       // idx = i & 1
        emit(add_w_imm(3, 3, 1));
        emit(str_w_uoff(3, REG_JIT_CTX, sticky_i >> 2));
        emit(lsl_x_imm(4, 4, 3));       // byte offset = idx * 8
        if (sticky_rip <= 4095) {
            emit(add_x_imm(17, REG_JIT_CTX, sticky_rip));
        } else {
            emit_mov_imm32(3, sticky_rip);
            emit(add_x(17, REG_JIT_CTX, 3));
        }
        emit(str_x_reg(target_reg, 17, 4));
        if (sticky_host <= 4095) {
            emit(add_x_imm(17, REG_JIT_CTX, sticky_host));
        } else {
            emit_mov_imm32(3, sticky_host);
            emit(add_x(17, REG_JIT_CTX, 3));
        }
        emit(str_x_reg(16, 17, 4));
    }
    // Sticky and RSB hits have no validated way. An IR return
    // with a scalar binding can itself become a shared body. Keep
    // its terminal BR unchanged for shared_body::place.
    if (!try_rsb_first && !rsb_emitted) {
        const auto has_binding = [&] {
            for (const u32 w : m_code_buf) {
                const u32 imm = (w >> 10) & 4095;
                if (imm && (w & 31) != REG_LOOP_CTR &&
                    w == add_w_imm(w & 31, (w >> 5) & 31, imm))
                    return true;
            }
            return false;
        };
        if (!m_ir_emit_active || m_ir_block.insts.empty() ||
            !m_ir_block.insts.back().branch.is_return) {
            emit_shared_entry_probe();
        } else if (!has_binding()) {
            emit(ldr_x_uoff(3, 17, offsetof(BlockCache::L1Entry, shared_entry) / sizeof(u64)));
            emit_shared_entry_branch();
            l1.hit_end = m_code_buf.size();
            return;
        }
    }
    emit(br(16));
    l1.hit_end = m_code_buf.size();
}

void JitCompiler::emit_linked_tail_reg_miss(u8 target_reg, bool try_rsb_first,
                                            bool api_call_tail,
                                            const LinkedTailL1Sites& l1) {
    using namespace arm64;
    constexpr u32 state_rip_off = static_cast<u32>(offsetof(CpuState, rip));

    // .way1: probe way 1 at +32, leaving X17 on the matching way. The
    // caller has already pointed l1.w0_miss here (a cold arm by default).
    emit(add_x_imm(17, 17, sizeof(BlockCache::L1Entry)));
    emit(ldp_x_off(3, 16, 17, 0));   // way 1
    emit(eor_x(3, 3, target_reg));
    const usize bne_pos = m_code_buf.size();
    emit(0);                          // CBNZ X3 -> miss
    usize duplicate_hit = static_cast<usize>(-1);
    if (can_duplicate_l1_suffix(m_code_buf.data() + l1.hit_pos,
                                l1.hit_end - l1.hit_pos)) {
        duplicate_hit = m_code_buf.size();
        for (usize i = l1.hit_pos; i < l1.hit_end; ++i) emit(m_code_buf[i]);
    } else {
        emit(b_imm((static_cast<i32>(l1.hit_pos) -
                    static_cast<i32>(m_code_buf.size())) * 4));  // B .hit
    }

    // ---- DIAGNOSTIC: per-cause landing pads --------------------------------
    // Same shape as emit_cont_tail_stub_body(). Reaching any of these on a
    // RET tail means the sticky ring, the RSB and L1 ALL failed, which is
    // exactly the return-predictor miss the report needs.
    const bool exit_stats = jit_exit_stats_enabled();
    std::vector<usize> pad_to_fallback;
    auto make_pad = [&](JitExitReason reason) -> usize {
        if (!exit_stats) return static_cast<usize>(-1);
        const usize pos = m_code_buf.size();
        emit_exit_reason(reason);
        pad_to_fallback.push_back(m_code_buf.size());
        emit(0);  // B .fallback -- patched below
        return pos;
    };
    const usize pad_l1_null = make_pad(
        try_rsb_first ? JitExitReason::RetTailLinkDisabled
                      : JitExitReason::IndTailLinkDisabled);
    // *L1Empty no longer has a site of its own: an empty slot has tag 0 and
    // now fails the address compare like any other miss.
    const usize pad_addr = make_pad(
        try_rsb_first ? JitExitReason::RetTailL1AddrMismatch
                      : JitExitReason::IndTailL1AddrMismatch);
    const usize pad_no_code = make_pad(
        try_rsb_first ? JitExitReason::RetTailNoCompiledCode
                      : JitExitReason::IndTailNoCompiledCode);
    const usize pad_hop_cap = make_pad(
        try_rsb_first ? JitExitReason::RetTailHopCap
                      : JitExitReason::IndTailHopCap);
    // ------------------------------------------------------------------------

    const usize fallback_pos = m_code_buf.size();
    for (const usize pos : pad_to_fallback) {
        m_code_buf[pos] =
            b_imm(static_cast<i32>(fallback_pos - pos) * 4);
    }
    auto patch_off_to = [&](usize from, usize pad) -> i32 {
        const usize dest = (pad != static_cast<usize>(-1)) ? pad : fallback_pos;
        return static_cast<i32>(dest - from) * 4;
    };
    if (l1.cbz_l1_pos != static_cast<usize>(-1)) {
        m_code_buf[l1.cbz_l1_pos] =
            cbz_x(16, patch_off_to(l1.cbz_l1_pos, pad_l1_null));
    }
    m_code_buf[bne_pos]       = cbnz_x(3, patch_off_to(bne_pos, pad_addr));
    m_code_buf[l1.cbz_cc_pos] =
        cbz_x(16, patch_off_to(l1.cbz_cc_pos, pad_no_code));
    const auto cap_dest = [&](usize pad) {
        return pad != static_cast<usize>(-1) ? pad : fallback_pos;
    };
    m_code_buf[l1.bhs_pos] =
        hop_cap_branch(l1.hop_cap_tbnz, l1.bhs_pos, cap_dest(pad_hop_cap));
    if (duplicate_hit != static_cast<usize>(-1)) {
        const usize no_code = duplicate_hit + l1.cbz_cc_pos - l1.hit_pos;
        const usize cap = duplicate_hit + l1.bhs_pos - l1.hit_pos;
        m_code_buf[no_code] = cbz_x(16, patch_off_to(no_code, pad_no_code));
        m_code_buf[cap] = hop_cap_branch(l1.hop_cap_tbnz, cap, cap_dest(pad_hop_cap));
    }

    // Successful links keep the dynamic target live in a register and never
    // expose CpuState::rip or jit_iters. Publish both only when the probe
    // actually returns to the dispatcher; the linked target publishes its
    // own RIP before any faulting operation.
    emit(str_x_uoff(target_reg, REG_CPU_STATE, state_rip_off >> 3));
    emit(str_w_uoff(REG_LOOP_CTR, REG_CPU_STATE,
                    jit_iters_offset() >> 2));
    // An indirect CALL/JMP misses L1 on every API call (a thunk is never a
    // block): offer the target to the in-chain thunk exit. Anything else
    // leaves through the plain continue exit, unchanged.
    if (api_call_tail) {
        emit_shared_api_call_exit();
    } else {
        emit_shared_continue_exit(false);
    }
}

// ---------------------------------------------------------------------------
// L3: the in-chain API-call exit.
//
// Entered by a B from an API-call tail whose L1 probe missed (or from a
// constant CALL/JMP to a thunk), with CpuState::rip and jit_iters published
// and the predecessor's NZCV live in PSTATE. That is the same state the
// shared continue exit is entered with, and every path out of the body that
// does not resume in translated code is that continue exit, so a target
// that is not an in-chain export (any guest code, a kernel32 thunk, the CFG
// dispatch) costs the 12-word slot test on top of today's dispatcher round
// trip, and only an in-chain export calls out.
//
// One body per block, in two parts. The HOT part is what every miss runs:
//
//   .test:   slot = (rip - thunk_lo) >> 4; leave via .plain unless
//            slot < map.count and map.eligible[slot] (JitContext::
//            inchain_slot_map, the registry's per-slot InChainClass bit).
//            SUB/LSR/LDR/CBZ only: flag-neutral, PSTATE untouched.
//            B .call                            -- to the cold part
//   .plain:  B shared continue exit (live-PSTATE persist + epilogue)
//
// The COLD part (after m_hot_end_pos, moved out of line under split
// placement) is what only an in-chain export runs:
//
//   .call:   persist live NZCV; store pins     -- CpuState is the whole guest
//            LDR X16, [X20, #inchain_trampoline]; BLR X16
//            ... returns here only to resume, with X0 = the successor's link
//            entry; every other outcome leaves execute() from the
//            trampoline itself, without touching arena code
//            MOV X16, X0
//            reload pins, X14 (linear base), X15 (check map) from CpuState /
//            JitContext -- the call clobbered X0-X18 and changed RAX/RSP
//            restore NZCV from CpuState exactly as execute()'s asm does
//            counted hop (ADD W22; UBFX; CBNZ .hop) -- an API-calling loop
//            still returns to the dispatcher for the pump and suspension
//            BR X16
//   .hop:    STR W22 -> jit_iters; B .plain (pins and NZCV equal CpuState)
//
// The two parts are joined by plain B (imm26), which the split relocator
// re-targets; neither part has a PC-relative word of any other form.
// The only V registers the block keeps are the XMM register cache, which is
// write-through and empty at every block entry, so the C++ call's V-register
// clobbers lose nothing. W22 (the hop count), X19-X21 and X23-X28 are
// callee-saved across the call; X29 is saved by the trampoline.
// ---------------------------------------------------------------------------
void JitCompiler::emit_shared_api_call_exit() {
    emit_span_proof_lease(false);
    // An entry-authorized load block holds a GuestMemory protection lease
    // for this native entry only (execute() takes and drops it): a host
    // call made under it could wait on a writer that waits on the lease.
    if (!inchain_thunks_codegen() || m_jit_ctx.inchain_trampoline == nullptr ||
        m_stack_entry_load_proof) {
        emit_shared_continue_exit(false);
        return;
    }
    if (!shared_exits_enabled()) {
        // Inline copy (VITREO_JIT_SHARED_EXITS=0): both parts in place.
        usize to_cold = 0;
        usize plain = 0;
        emit_api_call_exit_hot(to_cold, plain);
        patch_api_call_b(to_cold, m_code_buf.size());
        emit_api_call_exit_cold(plain);
        return;
    }
    m_api_exit_sites.push_back(m_code_buf.size());
    emit(0);  // B .api_exit -- patched by emit_flush_api_call_exit_stubs
}

void JitCompiler::patch_api_call_b(usize from, usize to) {
    const i64 words = static_cast<i64>(to) - static_cast<i64>(from);
    // B is imm26 (+-128 MiB): out of reach, the block is declined to the
    // interpreter (cold_branch_disp), like every other deferred branch.
    const i32 disp = cold_branch_disp(from, to, 26, "api-call exit");
    // The body's site often sits right before the hot part. A branch to the
    // next word is still a taken branch for the front end.
    m_code_buf[from] = words == 1 ? arm64::nop() : arm64::b_imm(disp);
}

void JitCompiler::emit_api_call_exit_hot(usize& to_cold, usize& plain) {
    using namespace arm64;
    // Shared slot test: .plain must be one word (the B to the continue exit)
    // so the test's eligible return, X30 + 4, is the B .call below it.
    if (shared_exits_enabled() && shared_dispatch_tail_enabled() &&
        materialize_dispatch_tail(kTailApiTest) != nullptr) {
        emit(adr_x(30, 3 * 4));  // .plain
        emit(ldr_x_uoff(16, REG_JIT_CTX,
                        (JIT_CTX_OFF_DISPATCH_TAIL >> 3) + kTailApiTest));
        emit(br(16));
        plain = m_code_buf.size();
        emit_shared_continue_exit(false);
        assert(m_code_buf.size() == plain + 1);
        to_cold = m_code_buf.size();
        emit(0);  // B .call (cold part) -- patched when the cold part is placed
        return;
    }
    emit_api_test_inline(to_cold, plain);
    emit_shared_continue_exit(false);
}

void JitCompiler::emit_api_test_body() {
    using namespace arm64;
    usize to_eligible = 0;
    usize plain = 0;
    emit_api_test_inline(to_eligible, plain);
    // .plain, not eligible: back to the site's .plain.
    emit(br(30));
    // Eligible: the site's B .call, one word past .plain.
    const usize eligible = m_code_buf.size();
    m_code_buf[to_eligible] = b_imm(static_cast<i32>(eligible - to_eligible) * 4);
    emit(add_x_imm(30, 30, 4));
    emit(br(30));
}

void JitCompiler::emit_api_test_inline(usize& to_cold, usize& plain) {
    using namespace arm64;
    constexpr u32 rip_off = static_cast<u32>(offsetof(CpuState, rip));
    constexpr u32 lo_off =
        static_cast<u32>(offsetof(JitContext, thunk_region_lo));
    constexpr u32 map_off =
        static_cast<u32>(offsetof(JitContext, inchain_slot_map));
    static_assert(rip_off % 8 == 0 && rip_off / 8 < 4096);
    static_assert(lo_off % 8 == 0 && lo_off / 8 < 4096);
    static_assert(map_off % 8 == 0 && map_off / 8 < 4096);
    static_assert(kInChainSlotShift == 4,
                  "the slot index LSR below assumes 16-byte thunk spacing");
    // .test: slot = (rip - thunk_lo) >> 4; leave unless slot < map.count and
    // map[slot] != 0. A rip below thunk_lo wraps to an index far past any
    // count, so one unsigned compare covers both ends.
    emit(ldr_x_uoff(16, REG_CPU_STATE, rip_off >> 3));
    emit(ldr_x_uoff(17, REG_JIT_CTX, lo_off >> 3));
    emit(sub_x(16, 16, 17));
    emit(lsr_x_imm(16, 16, kInChainSlotShift));  // X16 = slot index
    emit(ldr_x_uoff(17, REG_JIT_CTX, map_off >> 3));
    emit(ldr_x_uoff(3, 17, 0));                    // X3 = map.count
    emit(sub_x(3, 16, 3));
    emit(lsr_x_imm(3, 3, 63));                     // 1 iff slot < count
    const usize past_count = m_code_buf.size();
    emit(0);  // CBZ X3, .plain
    emit(add_x_imm(17, 17, 8));
    emit(ldrb_reg(3, 17, 16));                     // W3 = map.eligible[slot]
    const usize not_eligible = m_code_buf.size();
    emit(0);  // CBZ W3, .plain
    to_cold = m_code_buf.size();
    emit(0);  // B .call (cold part) -- patched when the cold part is placed
    // .plain
    plain = m_code_buf.size();
    // Both are CBZ (imm19, +-1 MiB) forward by a few words.
    assert(plain - past_count < (1u << 18) && "api-call exit branch range");
    m_code_buf[past_count] =
        cbz_x(3, static_cast<i32>(plain - past_count) * 4);
    m_code_buf[not_eligible] =
        cbz_w(3, static_cast<i32>(plain - not_eligible) * 4);
}

void JitCompiler::emit_api_call_exit_cold(usize plain) {
    if (m_linear_base_pinned && emit_dispatch_tail(kApiCrossing)) {
        m_vregs_clobbered = true;
        return;
    }
    emit_api_crossing_body(plain, false);
    m_vregs_clobbered = true;
}

void JitCompiler::emit_api_crossing_body(usize plain, bool shared) {
    using namespace arm64;
    constexpr u32 tramp_off =
        static_cast<u32>(offsetof(JitContext, inchain_trampoline));
    constexpr u32 kind_off = static_cast<u32>(offsetof(CpuState, nzcv_kind));
    constexpr u32 bits_off = static_cast<u32>(offsetof(CpuState, nzcv_bits));
    static_assert(tramp_off % 8 == 0 && tramp_off / 8 < 4096,
                  "inchain_trampoline must fit LDR X unsigned offset");
    static_assert(kind_off < 4096, "nzcv_kind must fit LDRB unsigned offset");
    static_assert(bits_off % 4 == 0 && bits_off / 4 < 4096);
    static_assert(kMaxLinkedHops == (1u << 12),
                  "hop-cap UBFX #12 must match the limit");
    // Shared emission must also work during store adoption, before a block
    // has established any compiler-local pin or memory configuration.
    if (shared) {
        for (u8 i = 0; i < 8; i += 2) {
            emit(stp_x_off(kStdPins64[i], kStdPins64[i + 1], REG_CPU_STATE, i));
        }
        emit_std_high_pins(/*store=*/true);
    } else {
        emit_store_pins();
    }
    emit(ldr_x_uoff(16, REG_JIT_CTX, tramp_off >> 3));
    emit(0xD63F0200u);  // BLR X16
    emit(mov_x(16, 0));
    if (shared) {
        for (u8 i = 0; i < 8; i += 2) {
            emit(ldp_x_off(kStdPins64[i], kStdPins64[i + 1], REG_CPU_STATE, i));
        }
        emit_std_high_pins(/*store=*/false);
        emit(ldr_x_uoff(REG_LINEAR_BASE, REG_JIT_CTX,
                        JIT_CTX_OFF_WINDOW_BASE >> 3));
        emit(ldr_x_uoff(REG_LINEAR64_CHECK_MAP, REG_JIT_CTX,
                        JIT_CTX_OFF_LINEAR_CHECK_MAP >> 3));
    } else {
        emit_load_pins();
        if (m_linear_base_pinned) emit_load_linear_base();
        if (m_block_is_64bit && m_cfg.linear64 && m_linear_base_pinned) {
            emit_load_linear64_check_map();
        }
    }
    // NZCV, exactly as execute() restores it before entering a block: a
    // constant thunk tail can hand over a live kind (a Tier-0 fused Jcc leg,
    // x86 JMP rel, a block-cap fallthrough), and a Jcc-first successor then
    // branches on PSTATE.
    emit(ldrb_uoff(3, REG_CPU_STATE, kind_off));
    const usize no_kind = m_code_buf.size();
    emit(0);  // CBZ W3, .nzcv_done
    emit(ldr_w_uoff(3, REG_CPU_STATE, bits_off >> 2));
    emit(msr_nzcv(3));
    m_code_buf[no_kind] =
        cbz_w(3, static_cast<i32>(m_code_buf.size() - no_kind) * 4);
    // Counted hop: ADD W22 + UBFX + CBNZ are flag-neutral.
    emit(add_w_imm(REG_LOOP_CTR, REG_LOOP_CTR, 1));
    emit(kHopCapTestWord);  // UBFX W4, W22, #12, #1
    const usize hop_cap = m_code_buf.size();
    emit(0);  // CBNZ W4, .hop
    // A native CALL r/m pushed a continuation frame before this crossing
    // (emit_native_indirect_call): resume through it, or the frame would
    // stay on top and turn every enclosing native RET of the chain into a
    // probe. With the feature off no frame exists and this is a plain BR.
    if (m_cfg.native_callret_enabled && !m_cfg.shadow_ret_enabled &&
        switches::core_jit::jit_native_icall.read_now()) {
        emit_native_ret_or_br16_from_state();
    } else {
        emit(br(16));
    }
    // .hop
    m_code_buf[hop_cap] =
        cbnz_w(4, static_cast<i32>(m_code_buf.size() - hop_cap) * 4);
    emit(str_w_uoff(REG_LOOP_CTR, REG_CPU_STATE, jit_iters_offset() >> 2));
    if (shared) {
        emit(ldr_x_uoff(16, REG_JIT_CTX,
                        (JIT_CTX_OFF_DISPATCH_TAIL >> 3) + kTailContinueLive));
        emit(br(16));
        return;
    }
    const usize back = m_code_buf.size();
    emit(0);  // B .plain (hot part)
    patch_api_call_b(back, plain);
}

void JitCompiler::emit_flush_api_call_exit_stubs() {
    AttrScope attr_scope(*this, EmitAttribution::ExitOther);
    if (m_api_exit_sites.empty()) return;
    if (m_api_exit_hot == static_cast<usize>(-1)) {
        m_api_exit_hot = m_code_buf.size();
        emit_api_call_exit_hot(m_api_exit_to_cold, m_api_exit_plain);
    }
    for (const usize pos : m_api_exit_sites) {
        patch_api_call_b(pos, m_api_exit_hot);
    }
    m_api_exit_sites.clear();
}

void JitCompiler::emit_flush_api_call_exit_cold() {
    AttrScope attr_scope(*this, EmitAttribution::ExitOther);
    if (m_api_exit_hot == static_cast<usize>(-1) || m_api_exit_cold_done) {
        return;
    }
    m_api_exit_cold_done = true;
    patch_api_call_b(m_api_exit_to_cold, m_code_buf.size());
    emit_api_call_exit_cold(m_api_exit_plain);
}

// ---------------------------------------------------------------------------
// Process-wide linked-tail probes and RSB push.
//
// The probe bodies above are identical in every block: they read only the
// target, the running thread's JitContext (X20), W22 and the scratch
// registers. One immortal copy per kind replaces a per-block copy of 15-50
// words. A site keeps everything block-specific: its NZCV-kind store, its
// native-RET check, and its miss continuation (the block's shared continue
// or in-chain API exit). The probe is BLR'd and RETs the link target in X16,
// or zero after publishing RIP and the loop counter exactly as the inline
// fallback does. The hop itself stays a per-site BR X16. X30 is free inside
// a block: the chain's dispatcher LR is on the stack.
//
// The shared probe is opt-in (VITREO_JIT_LINK_PROBE_SHARED=1). It is on
// every linked hop, and the extra BLR/RET and shared branches between a
// call site and the callee's RET cost ~35 cycles per CALL or RET hop on
// call_ret (1.86 s -> 3.0-3.5 s), though an isolated BLR/RET round trip
// costs ~2: the polymorphic RET BR loses the path history that predicted
// it. Only exit-side tails (never on a hop) are shared by default.
// ---------------------------------------------------------------------------
bool JitCompiler::shared_link_probe_enabled() noexcept {
    static const bool on = switches::core_jit::jit_link_probe_shared.enabled();
    if (jit_exit_stats_enabled()) return false;
    const int forced = shared_exit_stubs_override();
    return forced >= 0 ? forced != 0 : on;
}

// Opt-in (VITREO_JIT_RSB_PUSH_SHARED=1) for the same reason: the BLR/RET on
// every x86 CALL cost x86 call_ret 18% (3.20 s -> 3.78 s).
bool JitCompiler::shared_rsb_push_enabled() noexcept {
    static const bool on = switches::core_jit::jit_rsb_push_shared.enabled();
    const int forced = shared_exit_stubs_override();
    return forced >= 0 ? forced != 0 : on;
}

bool JitCompiler::emit_shared_link_probe(u8 kind) {
    AttrScope attr_scope(*this, EmitAttribution::ExitProbe);
    if (materialize_link_probe(kind) == nullptr) return false;
    using namespace arm64;
    emit(ldr_x_uoff(16, REG_JIT_CTX, (JIT_CTX_OFF_LINK_PROBE >> 3) + kind));
    emit(0xD63F0200u);  // BLR X16
    emit(cbz_x(16, 2 * 4));  // .miss
    emit(br(16));
    return true;
}

void JitCompiler::emit_link_probe_body(u8 kind) {
    using namespace arm64;
    constexpr u8 t = REG_SCRATCH0;
    constexpr u32 state_rip_off = static_cast<u32>(offsetof(CpuState, rip));
    static_assert(offsetof(BlockCache::L1Entry, tag) == 0 &&
                      offsetof(BlockCache::L1Entry, link_code) == 8 &&
                      sizeof(BlockCache::L1Entry) == 32,
                  "link probe LDPs tag/link_code and scales the set by 64");
    static_assert(kMaxLinkedHops == (1u << 12),
                  "hop-cap UBFX #12 must match the limit");
    const bool ret = kind == kProbeRet;
    const bool counted = kind != kProbeL1;

    // Every miss branch, patched to .fallback at the end.
    struct Miss { usize pos; u8 op; u8 reg; };  // op: 0 CBZ X, 1 CBNZ X, 2 CBZ W, 3 CBNZ W
    std::vector<Miss> misses;
    std::vector<usize> to_hop;
    auto local = [&](usize from, usize to) {
        return static_cast<i32>(static_cast<i64>(to) - static_cast<i64>(from)) * 4;
    };

    usize l1_skips[3]{};
    usize l1_skip_n = 0;
    if (ret) {
        constexpr u32 sticky_rip = sticky_rip_off();
        constexpr u32 sticky_host = sticky_host_off();
        constexpr u32 rsb_off = rsb_base_off();
        constexpr u32 top_off = rsb_top_off();
        constexpr u8 kIdxBits = 4;
        static_assert(JitContext::kRsbDepth == (1u << kIdxBits));
        // Sticky ring, slot 0 then slot 1.
        for (u32 slot = 0; slot < 2; ++slot) {
            emit(ldr_x_uoff(17, REG_JIT_CTX, (sticky_rip + slot * 8) >> 3));
            emit(ldr_x_uoff(16, REG_JIT_CTX, (sticky_host + slot * 8) >> 3));
            emit(eor_x(17, t, 17));
            const usize bne = m_code_buf.size();
            emit(0);
            const usize cbz = m_code_buf.size();
            emit(0);
            to_hop.push_back(m_code_buf.size());
            emit(0);  // B .hop
            m_code_buf[bne] = cbnz_x(17, local(bne, m_code_buf.size()));
            m_code_buf[cbz] = cbz_x(16, local(cbz, m_code_buf.size()));
        }
        // Software RSB: pop the top entry, use it only on an exact RIP match.
        emit(ldr_w_uoff(3, REG_JIT_CTX, top_off >> 2));
        l1_skips[l1_skip_n++] = m_code_buf.size();
        emit(0);  // CBZ W3 -> .l1
        emit(sub_w_imm(3, 3, 1));
        emit(str_w_uoff(3, REG_JIT_CTX, top_off >> 2));
        emit(ubfx_x(4, 3, 0, kIdxBits));
        if (rsb_off <= 4095) {
            emit(add_x_imm(16, REG_JIT_CTX, rsb_off));
        } else {
            emit_mov_imm32(17, rsb_off);
            emit(add_x(16, REG_JIT_CTX, 17));
        }
        emit(add_x_lsl(16, 16, 4, 4));
        emit(ldp_x_off(17, 16, 16, 0));
        emit(eor_x(17, 17, t));
        l1_skips[l1_skip_n++] = m_code_buf.size();
        emit(0);  // CBNZ X17 -> .l1
        l1_skips[l1_skip_n++] = m_code_buf.size();
        emit(0);  // CBZ X16 -> .l1
        to_hop.push_back(m_code_buf.size());
        emit(0);  // B .hop
        const usize l1 = m_code_buf.size();
        m_code_buf[l1_skips[0]] = cbz_w(3, local(l1_skips[0], l1));
        m_code_buf[l1_skips[1]] = cbnz_x(17, local(l1_skips[1], l1));
        m_code_buf[l1_skips[2]] = cbz_x(16, local(l1_skips[2], l1));
    }

    // .l1
    emit(l1_load_word(16));
    misses.push_back({m_code_buf.size(), 0, 16});
    emit(0);
    emit_l1_index(3, t);
    emit_l1_set_address(17, 16, 3);
    emit(ldp_x_off(3, 16, 17, 0));
    emit(eor_x(3, 3, t));
    const usize w0_miss = m_code_buf.size();
    emit(0);  // CBNZ X3 -> .way1
    const usize hit = m_code_buf.size();
    misses.push_back({m_code_buf.size(), 0, 16});
    emit(0);  // CBZ X16 -> .fallback (not compiled)

    // .hop
    const usize hop = m_code_buf.size();
    for (const usize pos : to_hop) m_code_buf[pos] = b_imm(local(pos, hop));
    if (counted) {
        emit(add_w_imm(REG_LOOP_CTR, REG_LOOP_CTR, 1));
        emit(kHopCapTestWord);  // UBFX W4, W22, #12, #1
        misses.push_back({m_code_buf.size(), 3, 4});
        emit(0);
    }
    if (ret) {
        // MRU-write the sticky ring on every successful RET hop.
        constexpr u32 sticky_rip = sticky_rip_off();
        constexpr u32 sticky_host = sticky_host_off();
        constexpr u32 sticky_i = sticky_i_off();
        emit(ldr_w_uoff(3, REG_JIT_CTX, sticky_i >> 2));
        emit(ubfx_x(4, 3, 0, 1));
        emit(add_w_imm(3, 3, 1));
        emit(str_w_uoff(3, REG_JIT_CTX, sticky_i >> 2));
        emit(lsl_x_imm(4, 4, 3));
        if (sticky_rip <= 4095) {
            emit(add_x_imm(17, REG_JIT_CTX, sticky_rip));
        } else {
            emit_mov_imm32(3, sticky_rip);
            emit(add_x(17, REG_JIT_CTX, 3));
        }
        emit(str_x_reg(t, 17, 4));
        if (sticky_host <= 4095) {
            emit(add_x_imm(17, REG_JIT_CTX, sticky_host));
        } else {
            emit_mov_imm32(3, sticky_host);
            emit(add_x(17, REG_JIT_CTX, 3));
        }
        emit(str_x_reg(16, 17, 4));
    }
    emit(arm64::ret());
    const usize hit_end = m_code_buf.size();

    // .way1
    m_code_buf[w0_miss] = cbnz_x(3, local(w0_miss, m_code_buf.size()));
    emit(add_x_imm(17, 17, sizeof(BlockCache::L1Entry)));
    emit(ldp_x_off(3, 16, 17, 0));
    emit(eor_x(3, 3, t));
    misses.push_back({m_code_buf.size(), 1, 3});
    emit(0);
    if (can_duplicate_l1_suffix(m_code_buf.data() + hit, hit_end - hit)) {
        const usize duplicate = m_code_buf.size();
        for (usize i = hit; i < hit_end; ++i) emit(m_code_buf[i]);
        const usize original_misses = misses.size();
        for (usize i = 0; i < original_misses; ++i) {
            const Miss m = misses[i];
            if (m.pos >= hit && m.pos < hit_end)
                misses.push_back({duplicate + m.pos - hit, m.op, m.reg});
        }
    } else {
        emit(b_imm(local(m_code_buf.size(), hit)));
    }

    // .fallback: exactly the inline tails' dispatcher publication.
    const usize fallback = m_code_buf.size();
    for (const Miss& m : misses) {
        const i32 d = local(m.pos, fallback);
        m_code_buf[m.pos] = m.op == 0 ? cbz_x(m.reg, d)
                          : m.op == 1 ? cbnz_x(m.reg, d)
                          : m.op == 2 ? cbz_w(m.reg, d)
                                      : cbnz_w(m.reg, d);
    }
    emit(str_x_uoff(t, REG_CPU_STATE, state_rip_off >> 3));
    emit(str_w_uoff(REG_LOOP_CTR, REG_CPU_STATE, jit_iters_offset() >> 2));
    emit(movz_x(16, 0, 0));
    emit(arm64::ret());
}

void JitCompiler::emit_rsb_push_body() {
    using namespace arm64;
    constexpr u32 rsb_off = rsb_base_off();
    constexpr u32 top_off = rsb_top_off();
    constexpr u8 kIdxBits = 4;
    static_assert(JitContext::kRsbDepth == (1u << kIdxBits));
    // L1 already publishes the guest tag and native link as a pair. Read
    // both directly, keeping NZCV and the guest stack untouched.
    static_assert(sizeof(BlockCache::L1Entry) == 32);
    static_assert(offsetof(BlockCache::L1Entry, tag) == 0 &&
                  offsetof(BlockCache::L1Entry, link_code) == 8);
    emit(l1_load_word(16));
    const usize no_l1 = m_code_buf.size();
    emit(0);  // CBZ X16 -> .miss
    emit_l1_index(3, 2);
    emit_l1_set_address(16, 16, 3);
    emit(ldp_x_off(3, 17, 16, 0));
    emit(eor_x(3, 3, 2));
    const usize way0_hit = m_code_buf.size();
    emit(0);  // CBZ X3 -> .store
    emit(ldp_x_off(3, 17, 16, 4));
    emit(eor_x(3, 3, 2));
    const usize way1_hit = m_code_buf.size();
    emit(0);  // CBZ X3 -> .store

    const usize miss = m_code_buf.size();
    emit(movz_x(17, 0, 0));
    const usize store = m_code_buf.size();
    auto disp = [](usize from, usize to) {
        return static_cast<i32>(to - from) * 4;
    };
    m_code_buf[no_l1] = cbz_x(16, disp(no_l1, miss));
    m_code_buf[way0_hit] = cbz_x(3, disp(way0_hit, store));
    m_code_buf[way1_hit] = cbz_x(3, disp(way1_hit, store));

    // .store: rsb[top & 15] = {return RIP, host link}; top++.
    emit(ldr_w_uoff(3, REG_JIT_CTX, top_off >> 2));
    emit(ubfx_x(4, 3, 0, kIdxBits));
    if (rsb_off <= 4095) {
        emit(add_x_imm(16, REG_JIT_CTX, rsb_off));
    } else {
        emit_mov_imm32(16, rsb_off);
        emit(add_x(16, REG_JIT_CTX, 16));
    }
    emit(add_x_lsl(16, 16, 4, 4));
    emit(stp_x_off(2, 17, 16, 0));
    emit(add_w_imm(3, 3, 1));
    emit(str_w_uoff(3, REG_JIT_CTX, top_off >> 2));
    emit(ret());
}


// ---- VITREO_JIT_CALL_CONT_INLINE ------------------------------------------

namespace {

std::atomic<bool> g_cont_in_cold_code{false};  // tests only

// The block decoder's block-ending classes (runtime/execution/
// block_decoder.cpp classify_block_end), plus LOOPE/LOOPNE.
bool cont_segment_ends(Opcode op) noexcept {
    switch (op) {
    case Opcode::JMP_REL8:   case Opcode::JMP_REL32:
    case Opcode::JMP_RM32:   case Opcode::JMP_RM64:
    case Opcode::JMP_M16_16: case Opcode::JMP_M16_32:
    case Opcode::JMP_M16_64:
    case Opcode::CALL_REL32: case Opcode::CALL_RM32:
    case Opcode::CALL_RM64:
    case Opcode::CALL_M16_16: case Opcode::CALL_M16_32:
    case Opcode::CALL_M16_64:
    case Opcode::RET_NEAR:   case Opcode::RET_NEAR_IMM16:
    case Opcode::RET_FAR:    case Opcode::RET_FAR_IMM16:
    case Opcode::IRETQ:
    case Opcode::INT_3:      case Opcode::UD2:
    case Opcode::LOOP_REL8:  case Opcode::LOOPE_REL8:
    case Opcode::LOOPNE_REL8:
    case Opcode::JECXZ_REL8: case Opcode::JRCXZ_REL8:
    case Opcode::POPF:       case Opcode::POPFQ:
    case Opcode::IRET:       case Opcode::IRETD:
    case Opcode::INT_IMM8:
    case Opcode::SYSCALL:    case Opcode::SYSENTER:
    case Opcode::SYSEXIT:
    // Outside long mode only.
    case Opcode::JCXZ_REL8:  case Opcode::INTO:
    case Opcode::JMP_PTR16_16:  case Opcode::JMP_PTR16_32:
    case Opcode::CALL_PTR16_16: case Opcode::CALL_PTR16_32:
        return true;
    default:
        return jcc_condition_code(op) != 0xFF;
    }
}

}  // namespace

void JitCompiler::set_inline_cont_in_cold_code_for_test(bool on) noexcept {
    g_cont_in_cold_code.store(on, std::memory_order_relaxed);
}

static bool is_jmp_rel(Opcode op) noexcept {
    return op == Opcode::JMP_REL8 || op == Opcode::JMP_REL32;
}

bool JitCompiler::cont_call_opcode(Opcode op) const noexcept {
    // CALL r/m returns natively only through the SHADOW_CALL_IND hop.
    return op == Opcode::CALL_REL32 ||
           ((op == Opcode::CALL_RM64 || op == Opcode::CALL_RM32) &&
            m_cfg.call_cont_inline_ind_enabled);
}

bool JitCompiler::cont_decode_segment(u64 start, BasicBlock& out) {
    // The block decoder's trace rules for image code (block_decoder.cpp
    // decode_block_instructions): a segment has the shape the block at its
    // address would have had -- one cut at its first Jcc measured +1.9% on
    // sf_mix branchy (an extra linked hop and flag publication per iteration).
    const auto knob = [](const char* name, u32 fallback) {
        const char* e = std::getenv(name);
        return e != nullptr ? static_cast<u32>(std::strtoul(e, nullptr, 0)) : fallback;
    };
    const auto not_zero = [](const char* name) {
        const char* e = std::getenv(name);
        return e == nullptr || std::strcmp(e, "0") != 0;
    };
    static const bool traces64 = not_zero("VITREO_JIT_TRACES64");
    static const bool traces32 = not_zero("VITREO_JIT_TRACES");
    const bool is_64bit = m_block_is_64bit;
    const bool traces = is_64bit ? traces64 : traces32;
    static const u32 max_trace_jccs = knob("VITREO_JIT_MAX_TRACE_JCCS", 32);
    static const u32 max_trace_jmps = knob("VITREO_JIT_MAX_TRACE_JMPS", 4);
    static const bool explicit_span = std::getenv("VITREO_JIT_TRACE_SPAN") != nullptr;
    static const u64 trace_span = knob("VITREO_JIT_TRACE_SPAN", 128);
    const auto page = [](u64 at) { return at >> 12; };
    GuestMappedByteReader reader(m_memory, start);
    std::vector<DecodedInstruction> insns;
    insns.reserve(16);
    u64 rip = start;
    bool ends = false;
    u32 trace_jccs = 0;
    u32 trace_jmps = 0;
    for (u32 i = 0; i < kMaxContSegmentInsns; ++i) {
        DecodedInstruction insn{};
        if (decode_instruction(reader, is_64bit ? DecodeMode::Mode64 : DecodeMode::Mode32,
                               insn) != DecodeError::Success) {
            break;
        }
        insns.push_back(insn);
        rip += insn.length;
        if (!cont_segment_ends(insn.opcode)) continue;
        if (traces && insn.operand_count != 0) {
            const i64 disp = static_cast<i64>(insn.operands[0].imm);
            const u64 target = rip + static_cast<u64>(disp);
            const bool rel32 = insn.operands[0].type == OperandType::Rel32;
            if (jcc_condition_code(insn.opcode) != 0xFF && target > rip &&
                trace_jccs < max_trace_jccs &&
                (trace_span == 0 || target - rip <= trace_span ||
                 (!explicit_span && is_64bit && rel32 && page(start) == page(rip)))) {
                ++trace_jccs;
                continue;
            }
            // A short forward JMP stays as a NOP that covers what it skips.
            if ((insn.opcode == Opcode::JMP_REL8 || insn.opcode == Opcode::JMP_REL32) &&
                (rel32 || insn.operands[0].type == OperandType::Rel8) &&
                trace_jmps < max_trace_jmps && disp >= 0 &&
                disp + insn.length <= std::numeric_limits<u8>::max() &&
                page(rip - 1) == page(target) &&
                reader.skip(static_cast<usize>(disp))) {
                insns.back() = DecodedInstruction{};
                insns.back().opcode = Opcode::NOP;
                insns.back().length = static_cast<u8>(insn.length + disp);
                rip = target;
                ++trace_jmps;
                continue;
            }
        }
        ends = true;
        break;
    }
    if (insns.empty()) return false;
    out = BasicBlock{};
    out.start_addr = start;
    out.byte_length = static_cast<u32>(rip - start);
    out.instruction_count = static_cast<u32>(insns.size());
    out.instructions.assign(insns.begin(), insns.end());
    out.is_64bit = is_64bit;
    out.ends_with_branch = ends;
    out.decode_complete = true;
    return true;
}

void JitCompiler::ContPlanPages::hold(GuestAddr lo, GuestAddr hi) {
    for (GuestAddr page = lo & ~GuestAddr{0xFFF}; page < hi; page += 0x1000) {
        if (std::find(pages.begin(), pages.end(), page) != pages.end()) continue;
        (void)memory.retain_jit_code_page(page, 0);
        pages.push_back(page);
    }
    memory.add_jit_code_lines(lo, hi);
}

JitCompiler::ContPlanPages::~ContPlanPages() {
    for (const GuestAddr page : pages) memory.release_jit_code_page(page);
}

void JitCompiler::cont_plan_segments(const BasicBlock& block, ContPlanPages& pages) {
    m_cont_segs.clear();
    m_cont_entries.clear();
    if (m_cont_limit == 0 || !m_cfg.call_cont_inline_enabled ||
        !m_cfg.native_callret_enabled || !m_cfg.native_callret_arena_enabled ||
        !m_cfg.shadow_rspidx_enabled ||
        !(block.is_64bit ? m_cfg.linear64 : callret_table32()) ||
        m_store_only || image_emit_thread() ||
        // Cold code: compiled small, and kept storable.
        (m_tier_active && m_tier_stencil && !m_tier_final &&
         !g_cont_in_cold_code.load(std::memory_order_relaxed)) ||
        block.instruction_count == 0 ||
        block.instructions.size() != block.instruction_count) {
        return;
    }
    const Opcode last = block.instructions[block.instruction_count - 1].opcode;
    if (!cont_call_opcode(last) && !is_jmp_rel(last)) return;
    // Before any segment byte is read: an unlink after this covers them.
    m_cont_unlink_seq = unlink_sequence();
    m_cont_link_gen = s_link_generation.load(std::memory_order_acquire);
    ContPlan plan{block, pages, block.instruction_count};
    (void)cont_plan_rest(plan, 0, kMaxContTotalInsns);
}

bool JitCompiler::branch_target_inlinable(u64 target) const {
    // Code compiled as a block of its own: its pages are executable and
    // nothing of the runtime's answers at its address. What any thread
    // compiled is in the memo, which is all a helper has to go by.
    if (m_queued_tier1 == nullptr) {
        if (m_block_cache == nullptr) return false;
        const BasicBlock* const block = m_block_cache->lookup(target);
        if (block == nullptr || block->is_64bit != m_block_is_64bit || block->compile_failed) {
            return false;
        }
        if (block->compiled_link_code != nullptr) return true;
        // Hot itself: this thread has given up its tier-0 code a moment ago.
    }
    return JitCompileMemo::has_live_translation(target, m_block_is_64bit);
}

bool JitCompiler::cont_plan_part(ContPlan& plan, u64 start, PartEntry entry) {
    if (m_cont_segs.size() >= m_cont_limit ||
        (entry == PartEntry::Return && plan.returns >= kMaxContReturns)) {
        return false;
    }
    BasicBlock seg;
    // A write between this decode and the filing of the continuation is seen
    // only if its lines are marked first. How many there are takes a decode:
    // that one counts when no store came near before they were marked.
    plan.pages.hold(start, start + 1);
    const u64 writes = m_memory.code_write_sequence(start);
    if (!cont_decode_segment(start, seg)) return false;
    plan.pages.hold(start, start + seg.byte_length);
    if (m_memory.code_write_sequence(start) != writes ||
        ((start ^ (start + seg.byte_length - 1)) >> 12) != 0) {
        const u32 length = seg.byte_length;
        if (!cont_decode_segment(start, seg) || seg.byte_length > length) return false;
    }
    if (plan.total + seg.instruction_count > kMaxContTotalInsns) return false;
    // No guest byte twice in a trace: per-instruction records are keyed by
    // guest address (cont_begin_segment). Recursion ends here too.
    const auto overlaps = [&](const BasicBlock& part) {
        return start < part.start_addr + part.byte_length &&
               part.start_addr < start + seg.byte_length;
    };
    if (overlaps(plan.block) ||
        std::any_of(m_cont_segs.begin(), m_cont_segs.end(), overlaps)) {
        return false;
    }
    plan.total += seg.instruction_count;
    plan.returns += entry == PartEntry::Return;
    plan.jumps += entry == PartEntry::Jump;
    m_cont_segs.push_back(std::move(seg));
    m_cont_entries.push_back(entry);
    return true;
}

bool JitCompiler::cont_plan_rest(ContPlan& plan, u32 depth, u32 insn_limit) {
    for (;;) {
        const BasicBlock& part = m_cont_segs.empty() ? plan.block : m_cont_segs.back();
        const DecodedInstruction last = part.instructions[part.instruction_count - 1];
        const u64 next = part.start_addr + part.byte_length;
        if (plan.total > insn_limit) return false;
        if (last.opcode == Opcode::RET_NEAR || last.opcode == Opcode::RET_NEAR_IMM16) {
            return depth != 0;
        }
        if (is_jmp_rel(last.opcode)) {
            const u64 target =
                next + static_cast<u64>(static_cast<i64>(last.operands[0].imm));
            if (plan.jumps >= kMaxContJumps ||
                !switches::core_jit::jit_jump_inline.read_now() ||
                !branch_target_inlinable(target) ||
                !cont_plan_part(plan, target, PartEntry::Jump)) {
                return false;
            }
            continue;
        }
        if (!cont_call_opcode(last.opcode)) return false;
        if (last.opcode == Opcode::CALL_REL32 && depth < kMaxCalleeDepth &&
            switches::core_jit::jit_callee_inline.read_now()) {
            const u64 target =
                next + static_cast<u64>(static_cast<i64>(last.operands[0].imm));
            const ContPlan before = plan;
            const usize parts = m_cont_segs.size();
            const u32 limit = depth != 0
                ? insn_limit : std::min(kMaxContTotalInsns, plan.total + kMaxCalleeInsns);
            if (branch_target_inlinable(target) &&
                cont_plan_part(plan, target, PartEntry::Callee) &&
                cont_plan_rest(plan, depth + 1, limit) &&
                cont_plan_part(plan, next, PartEntry::InlineReturn)) {
                continue;
            }
            m_cont_segs.resize(parts);
            m_cont_entries.resize(parts);
            plan.total = before.total;
            plan.returns = before.returns;
            plan.jumps = before.jumps;
        }
        if (!cont_plan_part(plan, next, PartEntry::Return)) return false;
    }
}

bool JitCompiler::emit_inlined_call(u64 target) {
    emit_part_entry(target, LinkEdge::CallRel);
    return true;
}

bool JitCompiler::emit_inlined_jump(u64 target) {
    if (m_stack_entry_load_proof || !part_next(PartEntry::Jump, target) ||
        !s_jit_link_enabled.load(std::memory_order_acquire)) {
        return false;
    }
    emit_part_entry(target, LinkEdge::JmpRel);
    return true;
}

void JitCompiler::emit_part_entry(u64 target, LinkEdge edge) {
    emit_span_proof_lease(false);
    // As on the branch's ordinary tail: the part reads its incoming flags
    // from the lazy record, and only a backward branch can close a cycle.
    m_cont_pending_hop_cap = target <= m_block_start_addr
        ? emit_hop_cap_test(hop_cap_tbnz()) : static_cast<usize>(-1);
    m_vregs_clobbered = true;
    m_link_miss_flags.armed = false;
    m_cont_pending = true;
    m_cont_pending_edge = edge;
    m_cont_bl_end = m_code_buf.size();
}

bool JitCompiler::emit_inlined_ret(u8 target_reg, u64 ic_site) {
    if (!m_cont_want || m_cont_seg_next >= m_cont_segs.size() ||
        m_cont_entries[m_cont_seg_next] != PartEntry::InlineReturn) {
        return false;
    }
    // The guest may have changed the return address or the stack pointer.
    emit_mov_imm64(3, static_cast<i64>(m_cont_segs[m_cont_seg_next].start_addr));
    emit(arm64::eor_x(3, 3, target_reg));
    m_inline_ret_misses.push_back(
        {m_code_buf.size(), target_reg, ic_site, m_block_start_addr, m_ret_release});
    emit(0);  // CBNZ X3, the ordinary RET tail
    emit_span_proof_lease(false);
    m_vregs_clobbered = true;
    m_link_miss_flags.armed = false;
    m_cont_pending = true;
    m_cont_pending_edge = LinkEdge::CallRel;
    m_cont_pending_hop_cap = static_cast<usize>(-1);
    m_cont_bl_end = m_code_buf.size();
    return true;
}

bool JitCompiler::part_may_begin_with_link(const BasicBlock& seg) noexcept {
    bool only_nops = true;
    for (u32 i = 0; i < seg.instruction_count; ++i) {
        const Opcode op = seg.instructions[i].opcode;
        if (jit_detail::jcc_condition_code(op) != 0xFF) return true;
        if (i + 1 < seg.instruction_count) only_nops &= op == Opcode::NOP;
    }
    return only_nops;
}

void JitCompiler::cont_begin_segment(const BasicBlock& seg, bool stencils) {
    // As for a block entered through its linked entry at seg.start_addr.
    m_in_cont_segment = true;
    reset_segment_flow_state();
    m_block_start_addr = seg.start_addr;
    if (!stencils) return;  // mixed_begin_segment plans each of its segments
    static const bool reuse_flag_scratch =
        switches::core_jit::jit_reuse_flag_scratch.enabled();
    std::vector<StencilFlagRecovery> recovery;
    compute_omit_lazy_flags(seg, m_omit_lazy, &recovery,
                            &m_elided_span,
                            /*cross_nzcv_readers=*/!m_force_no_omit,
                            reuse_flag_scratch ? &m_flag_liveness_scratch : nullptr);
    if (m_force_no_elide) {
        m_omit_lazy.assign(m_omit_lazy.size(), 0);
        m_elided_span.assign(m_elided_span.size(), 0);
        return;
    }
    // Finalization matches a plan to its instructions by guest address: the
    // parts of the trace share one list.
    m_stencil_flag_recovery.insert(m_stencil_flag_recovery.end(),
                                   recovery.begin(), recovery.end());
}

void JitCompiler::emit_flush_cont_stubs() {
    if (m_cont_fallbacks.empty() && m_inline_conts.empty() &&
        m_cont_ic_rests.empty() && m_inline_ret_misses.empty()) {
        return;
    }
    AttrScope attr_scope(*this, EmitAttribution::ExitLink);
    using namespace arm64;
    const u64 saved_start = m_block_start_addr;
    const bool saved_segment = m_in_cont_segment;
    m_in_cont_segment = false;
    // CALL r/m inline-cache miss paths (way 1, L1, exits) whose hop BLR is
    // followed by an inline continuation. Their branches back to the hop and
    // the exits they end in are position-independent of the segments.
    for (const IndIcRest& r : m_cont_ic_rests) {
        m_block_start_addr = r.seg_start;
        m_link_miss_flags.armed = false;
        emit_ind_ic_rest(r);
    }
    // Unpatched, stale-generation or out-of-budget native CALL: the CALL has
    // retired, continue to its target on the ordinary path (the code
    // emit_linked_call_continue places after the continuation otherwise).
    for (const ContCallFallback& fb : m_cont_fallbacks) {
        const usize fallback = m_code_buf.size();
        for (const usize pos : fb.cbnz) {
            m_code_buf[pos] = cbnz_w(3, cold_branch_disp(
                pos, fallback, 19, "native CALL generation fallback"));
        }
        if (fb.hop_cap != static_cast<usize>(-1)) {
            m_code_buf[fb.hop_cap] = cbnz_w(4, cold_branch_disp(
                fb.hop_cap, fallback, 19, "native CALL hop budget"));
        }
        m_code_buf[fb.bl] = bl_imm(cold_branch_disp(
            fb.bl, fallback, 26, "native CALL initial fallback"));
        m_block_start_addr = fb.seg_start;
        m_link_miss_flags.armed = false;
        emit_update_rip(fb.target);
        emit_tail_link_or_exit(fb.target, LinkEdge::None);
    }
    for (const InlineRetMiss& miss : m_inline_ret_misses) {
        m_code_buf[miss.branch] = cbnz_x(3, cold_branch_disp(
            miss.branch, m_code_buf.size(), 19, "inlined RET address check"));
        m_block_start_addr = miss.seg_start;
        m_link_miss_flags.armed = false;
        m_ret_release = miss.ret_release;
        const bool tail = emit_linked_tail_reg(
            miss.target_reg, /*try_rsb_first=*/false,
            /*native_ret=*/true, /*api_call_tail=*/false, miss.ic_site);
        assert(tail && "an inlined RET's tail was accepted when it was planned");
        (void)tail;
    }
    // The ordinary continuation of each inline one, entered only once a write
    // to the segment's bytes (or a link-generation bump) has rewritten the
    // segment's first word into a B here. Same state as at that word: the
    // callee's pins and published flags, any XMM changed. For an inlined
    // function that is the ordinary call, its CALL retired.
    for (InlineCont& ic : m_inline_conts) {
        ic.stub = m_code_buf.size();
        if (ic.hop_cap != static_cast<usize>(-1)) {
            m_code_buf[ic.hop_cap] =
                hop_cap_branch(hop_cap_tbnz(), ic.hop_cap, ic.stub);
        }
        m_block_start_addr = ic.call_seg_start;
        m_link_miss_flags.armed = false;
        m_vregs_clobbered = true;
        emit_update_rip(ic.lo);
        emit_tail_link_or_exit(ic.lo, ic.edge);
    }
    m_block_start_addr = saved_start;
    m_in_cont_segment = saved_segment;
}

} // namespace vitreo::cpu::jit
