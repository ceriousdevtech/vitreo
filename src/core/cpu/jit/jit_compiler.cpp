// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file jit_compiler.cpp
/// @brief Copy-and-patch JIT compiler implementation (CPU-040)
///
/// Compiles decoded x86 BasicBlocks into ARM64 machine code using
/// direct instruction encoding. Uses lazy flag evaluation to avoid
/// computing x86 flags after every ALU instruction.
///
/// Register convention for JIT code:
///   X19 = CpuState*        (callee-saved, pinned)
///   X20 = JitContext*       (callee-saved, pinned -- helper fn ptrs + memory)
///   W0-W15 = scratch registers
///   X16-X17 = intra-procedure scratch
///   X30 = LR (saved/restored in prologue/epilogue for BLR calls)

#include "direct_access.hpp"
#include "jit_crash_breadcrumbs.hpp"
constinit thread_local volatile vitreo::cpu::jit::JitCrashBreadcrumbs
    vitreo::cpu::jit::jit_crash_breadcrumbs{};

#include "jit_compiler.hpp"
#include "jit_compile_test_hooks.hpp"
#include "jit_inval_stats.hpp"
#include "jit_emit_internal.hpp"
#include "jit_symbol_map.hpp"
#include "jit_split_layout.hpp"
#include "ir/jit_ir.hpp"
#include "stencils.hpp"
#include "jit_coverage.hpp"
#include "jit_stats.hpp"
#include "core/cpu/decode/guest_mapped_reader.hpp"
#include "flag_liveness.hpp"
#include "jit_helpers.hpp"
#include "idiom_detector.hpp"
#include "loop_idiom_gate.hpp"
#include "loop_idiom_matcher.hpp"
#include "loop_idiom_thresholds.hpp"
#include "linear_fault.hpp"
#include "hot_block_dump.hpp"
#include "core/memory/guarded_copy.hpp"
#include "../../memory/jit_region_registry.hpp"
#include "core/cpu/lock_prefix.hpp"
#include "../../memory/mem_watch.hpp"
#include "core/memory/write_watch_traps.hpp"
#include "core/math/host_fenv.hpp"
#include "core/base/perf_window.hpp"
#include "core/cpu/decode/opcodes.hpp"  // inlinable perf_window_active_fast()
#include "core/cpu/jit/core_jit_switches.hpp"
#include <vitreo/hash.hpp>
#include <vitreo/diagnostics.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <sys/mman.h>
#include <pthread.h>
#include <unistd.h>
#include <libkern/OSCacheControl.h>
#include <malloc/malloc.h>
#include "jit_compile_internal.hpp"

namespace vitreo::cpu::jit {

namespace {
std::atomic<compile_test::BeforeBackendHook> g_before_backend_hook{nullptr};
}

void compile_test::set_before_backend_hook(BeforeBackendHook hook) noexcept {
    g_before_backend_hook.store(hook, std::memory_order_release);
}



using namespace jit_detail;

namespace {

bool span_proof_stops(const DecodedInstruction& insn) noexcept {
    const Opcode op = insn.opcode;
    if (op >= Opcode::PUSH_R16 && op <= Opcode::PUSHFQ) return true;
    if (op >= Opcode::POP_R16 && op <= Opcode::POPFQ) return true;
    if (op >= Opcode::CALL_REL16 && op <= Opcode::CALL_M16_64) return true;
    if (op == Opcode::RET_NEAR || op == Opcode::RET_NEAR_IMM16 ||
        op == Opcode::RET_FAR || op == Opcode::RET_FAR_IMM16 ||
        op == Opcode::LEAVE || op == Opcode::ENTER ||
        op == Opcode::IRET || op == Opcode::IRETD || op == Opcode::IRETQ) {
        return true;
    }
    const u8 rsp = static_cast<u8>(RegIndex::RSP);
    for (u8 n = 0; n < insn.operand_count; ++n) {
        const Operand& operand = insn.operands[n];
        if ((operand.type == OperandType::Reg8 ||
             operand.type == OperandType::Reg16 ||
             operand.type == OperandType::Reg32 ||
             operand.type == OperandType::Reg64) &&
            operand.reg == rsp) {
            return true;
        }
    }
    return false;
}

bool span_stack_load(const DecodedInstruction& insn, i32& disp,
                      i32& width) noexcept {
    if (insn.operand_count != 2) return false;
    const bool load64 = insn.opcode == Opcode::MOV_R64_RM64 &&
                        insn.operands[0].type == OperandType::Reg64 &&
                        insn.operands[1].type == OperandType::Mem64;
    const bool load32 = insn.opcode == Opcode::MOV_R32_RM32 &&
                        insn.operands[0].type == OperandType::Reg32 &&
                        insn.operands[1].type == OperandType::Mem32;
    if (!load64 && !load32) return false;
    // MOV into RSP/ESP changes the base for every following stack load
    // (Intel SDM Vol. 2B MOV). Let span_proof_stops end the proof here.
    if (insn.operands[0].reg == static_cast<u8>(RegIndex::RSP)) return false;
    width = load64 ? 8 : 4;
    const MemoryOperand& mem = insn.operands[1].mem;
    if (mem.base != static_cast<u8>(RegIndex::RSP) || mem.has_index() ||
        mem.vsib || mem.has_absolute || mem.segment != SegReg::Default ||
        insn.prefixes.address_size || mem.disp < 0 ||
        mem.disp > 4096 - width) {
        return false;
    }
    disp = mem.disp;
    return true;
}

}  // namespace

using namespace jit_detail;

namespace {
struct CompileWindowTimer {
    const bool on;
    bool memo_hit{false};
    bool success{false};
    /// A store-only attempt (compile_stored) that misses is followed by the
    /// decoded compile of the same block, which is the one counted.
    bool drop_if_failed{false};
    u32 native_bytes{0};
    u32 guest_insns{0};
    u32 guest_bytes{0};
    u64 addr{0};
    std::chrono::steady_clock::time_point t0{};

    explicit CompileWindowTimer(const BasicBlock& block) noexcept
        : on(diagnostics::perf_window_active())
        , guest_insns(block.instruction_count)
        , guest_bytes(block.byte_length)
        , addr(block.start_addr)
        , t0(on ? std::chrono::steady_clock::now()
                : std::chrono::steady_clock::time_point{}) {}

    ~CompileWindowTimer() {
        if (!on || (drop_if_failed && !success)) return;
        const u64 ns = static_cast<u64>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - t0)
                .count());
        diagnostics::perf_note_compile(success, memo_hit, ns, native_bytes,
                                       guest_insns, guest_bytes, addr);
    }
};
}  // namespace

// ============================================================================
// Block compilation
// ============================================================================

JitCompiler::SelectedPinLayout JitCompiler::select_pin_layout(
    const BasicBlock& block) const noexcept {
    // Fixed pins for both bitnesses: the low eight guest GPRs, ESP/EBP in
    // X12/X13. Per-block x64 selection (VITREO_JIT_DYNAMIC_PINS) paid a layout
    // compare on every linked hop and a spill/reload wherever neighbouring
    // blocks chose differently; on a 64-bit title menu the fixed layout
    // measured 18.2 FPS against 16.8 dynamic on the same build (and 18.1-18.8
    // vs 15.1-15.8). Removed.
    SelectedPinLayout selected;
    selected.arm.fill(0xFF);

    if (!g_env_no_pin) {
        selected.pins_live = true;
        selected.arm[0] = 23;
        selected.arm[1] = 24;
        selected.arm[2] = 25;
        selected.arm[3] = 26;
        selected.arm[4] = REG_PIN_ESP;
        selected.arm[5] = REG_PIN_EBP;
        selected.arm[6] = 27;
        selected.arm[7] = 28;
        if (block.is_64bit) {
            for (u8 g = 0; g < 8; ++g) selected.arm[8 + g] = kStdHighPins64[g];
        }
    }

    selected.linear_base_pinned = m_memory.is_linear() &&
        ((!block.is_64bit && m_cfg.linear_jit) ||
         (block.is_64bit && m_cfg.linear64));
    JitPinMap pins = kNoJitPins;
    for (u8 guest = 0; guest < 16; ++guest) {
        pins.host_reg[guest] = selected.arm[guest];
    }
    selected.id = jit_pin_layout_id(pins, block.is_64bit);
    if (selected.linear_base_pinned) selected.id |= u64{1} << 41;
    if (block.is_64bit && m_cfg.linear64 && selected.linear_base_pinned) {
        selected.id |= u64{1} << 42;
    }
    return selected;
}

CompiledBlock* JitCompiler::compile(const BasicBlock& source_block,
                                    std::optional<u64> source_hash) {
    // A compile re-entered from a store-only attempt (a guest callback on
    // this thread) is an ordinary compile; the outer attempt's mode returns
    // with it.
    struct StoreOnlyScope {
        bool& flag;
        const bool saved;
        explicit StoreOnlyScope(bool& f) : flag(f), saved(f) { flag = false; }
        ~StoreOnlyScope() { flag = saved; }
    } store_only_scope{m_store_only};
    m_direct_given_up = m_cfg.linear64_jit_view && direct_access_given_up();
    const bool ts_counting = tstats::measuring();
    const bool ts_timing = tstats::timing();
    const u64 ts_start = ts_timing ? tstats::now_ticks() : 0;
    m_ts_outcome = TranslationOutcome::None;
    m_compile_source_changed = false;
    m_force_no_omit = false;
    m_retry_no_omit = false;
    m_force_no_elide = false;
    m_retry_no_elide = false;
    m_retry_tier0 = false;
    m_cont_limit = kMaxContSegments;
    m_retry_no_cont = false;
    m_force_no_mixed = false;
    m_retry_no_mixed = false;
    m_retry_far_window = false;
    m_far_window = false;
    CompiledBlock* compiled = compile_attempt(source_block, source_hash);
    // An attempt that was given up says what the next one must do without. One
    // compile can meet several of these, in any order; each is met once, but
    // for a refused continuation, which leaves a trace one part shorter.
    bool tier0_retried = false;
    while (compiled == nullptr) {
        if (m_retry_no_cont) {
            // Refused after emission: only the parts ahead of it.
            m_retry_no_cont = false;
            m_cont_limit = std::min(m_cont_retry_limit, m_cont_limit != 0 ? m_cont_limit - 1 : 0);
        } else if (m_retry_no_mixed) {
            // A stencil segment could not be emitted: the trace takes one tier.
            m_retry_no_mixed = false;
            m_force_no_mixed = true;
        } else if (m_retry_tier0 && !tier0_retried) {
            // Stays set: this compile may not abandon the tier again.
            tier0_retried = true;
        } else if (m_retry_no_omit) {
            m_retry_no_omit = false;
            m_force_no_omit = true;
        } else if (m_retry_no_elide) {
            m_retry_no_elide = false;
            m_force_no_elide = true;
        } else if (m_retry_far_window) {
            m_retry_far_window = false;
            m_far_window = true;
        } else {
            break;
        }
        compiled = compile_attempt(source_block, source_hash);
    }
    m_retry_tier0 = false;
    m_force_no_omit = false;
    m_force_no_elide = false;
    m_far_window = false;
    if (ts_counting) {
        tstats::note_compile(compiled != nullptr ? m_ts_outcome : TranslationOutcome::None,
                             ts_timing ? tstats::ticks_to_ns(tstats::now_ticks() - ts_start) : 0);
    }
    return compiled;
}

namespace {
std::atomic<bool> g_reach_knobs_loaded{false};
std::atomic<bool> g_reach_knob_fatal{false};
std::atomic<i64> g_reach_knob_words{0};
}  // namespace

void JitCompiler::reload_branch_reach_test_knobs_for_test() noexcept {
    g_reach_knob_fatal.store(switches::core_jit::jit_test_branch_reach_fatal.read_now(),
                             std::memory_order_relaxed);
    const char* cap = switches::core_jit::jit_test_branch_reach_words.read_now();
    g_reach_knob_words.store(cap != nullptr ? std::atoll(cap) : 0,
                             std::memory_order_relaxed);
    g_reach_knobs_loaded.store(true, std::memory_order_release);
}

// ============================================================================
// compile_attempt, by phase
// ============================================================================
//
// compile_attempt() below is the driver. It owns every object whose lifetime
// spans the attempt (the stable block copy, the compile timer, the arena
// lease, the invalidation timer, the coalescing claim and the compiler lock)
// and calls the phases in this order:
//
//   admission    compile_hash_block, compile_churn_gate, compile_skip_gate
//   reuse        compile_build_memo_key, compile_adopt_memo,
//                compile_coalesce_claim, compile_probe_translation_store
//   plan         compile_reset_emit_state, compile_scan_flag_joins,
//                compile_adopt_pin_layout, compile_tier1_seam
//   prologue     emit_block_entry_prologue, compile_stack_proofs,
//                emit_stack_entry_proof_check, emit_block_entry_probes,
//                emit_block_bulk_prefix
//   body         compile_emit_body
//   exits        compile_flush_block_tails, compile_elided_read_retry
//   publication  compile_finish_block
//
// A phase that can end the attempt returns CompileStep: an engaged value is
// the attempt's result (nullptr included), an empty one means "go on".

/// What flows between the phases of one compile_attempt().
struct JitCompiler::CompileAttempt {
    /// The attempt's own copy of the source block (see compile_attempt).
    const BasicBlock& block;
    CompileWindowTimer& compile_timer;
    const SelectedPinLayout selected_pins;
    const bool memo_on;
    u64 code_hash = 0;
    bool have_hash = false;
    u32 hot_dump_variant = hot_dump::kInvalidCodeVariant;
    JitCompileMemo::CompiledKey compiled_key{};
    bool have_compiled_key = false;
    /// The memo shard's publication sequence at the last adoption miss.
    u64 observed_publications = 0;
    /// Instructions actually lowered (compile-record bookkeeping only).
    u32 lowered_insn_count = 0;
};

/// The translation-store probe of one attempt, read again at publication.
struct JitCompiler::CompileStoreProbe {
    bool candidate = false;
    bool verify = false;
    bool found = false;
    StoredKey key{};
    const u8* code = nullptr;  ///< ts_name_code
};

/// Targets of the block's mid-block backward edges (compile_scan_flag_joins).
struct JitCompiler::CompileFlagJoins {
    std::array<GuestAddr, kMaxInsnArmPos> rips{};
    u32 count = 0;
};

namespace {

// Register ALU forms the block-entry stack proof accepts between the stack
// loads (compile_pure_stack_proof).
bool stack_proof_register_alu(Opcode opcode) {
    switch (opcode) {
    case Opcode::ADD_EAX_IMM32:
    case Opcode::ADD_RAX_IMM32:
    case Opcode::ADD_RM32_IMM32:
    case Opcode::ADD_RM64_IMM32:
    case Opcode::ADD_RM32_IMM8:
    case Opcode::ADD_RM64_IMM8:
    case Opcode::ADD_RM32_R32:
    case Opcode::ADD_RM64_R64:
    case Opcode::ADD_R32_RM32:
    case Opcode::ADD_R64_RM64:
    case Opcode::SUB_EAX_IMM32:
    case Opcode::SUB_RAX_IMM32:
    case Opcode::SUB_RM32_IMM32:
    case Opcode::SUB_RM64_IMM32:
    case Opcode::SUB_RM32_IMM8:
    case Opcode::SUB_RM64_IMM8:
    case Opcode::SUB_RM32_R32:
    case Opcode::SUB_RM64_R64:
    case Opcode::SUB_R32_RM32:
    case Opcode::SUB_R64_RM64:
    case Opcode::AND_EAX_IMM32:
    case Opcode::AND_RAX_IMM32:
    case Opcode::AND_RM32_IMM32:
    case Opcode::AND_RM64_IMM32:
    case Opcode::AND_RM32_IMM8:
    case Opcode::AND_RM64_IMM8:
    case Opcode::AND_RM32_R32:
    case Opcode::AND_RM64_R64:
    case Opcode::AND_R32_RM32:
    case Opcode::AND_R64_RM64:
    case Opcode::OR_EAX_IMM32:
    case Opcode::OR_RAX_IMM32:
    case Opcode::OR_RM32_IMM32:
    case Opcode::OR_RM64_IMM32:
    case Opcode::OR_RM32_IMM8:
    case Opcode::OR_RM64_IMM8:
    case Opcode::OR_RM32_R32:
    case Opcode::OR_RM64_R64:
    case Opcode::OR_R32_RM32:
    case Opcode::OR_R64_RM64:
    case Opcode::XOR_EAX_IMM32:
    case Opcode::XOR_RAX_IMM32:
    case Opcode::XOR_RM32_IMM32:
    case Opcode::XOR_RM64_IMM32:
    case Opcode::XOR_RM32_IMM8:
    case Opcode::XOR_RM64_IMM8:
    case Opcode::XOR_RM32_R32:
    case Opcode::XOR_RM64_R64:
    case Opcode::XOR_R32_RM32:
    case Opcode::XOR_R64_RM64:
    case Opcode::CMP_EAX_IMM32:
    case Opcode::CMP_RAX_IMM32:
    case Opcode::CMP_RM32_IMM32:
    case Opcode::CMP_RM64_IMM32:
    case Opcode::CMP_RM32_IMM8:
    case Opcode::CMP_RM64_IMM8:
    case Opcode::CMP_RM32_R32:
    case Opcode::CMP_RM64_R64:
    case Opcode::CMP_R32_RM32:
    case Opcode::CMP_R64_RM64:
    case Opcode::TEST_EAX_IMM32:
    case Opcode::TEST_RAX_IMM32:
    case Opcode::TEST_RM32_IMM32:
    case Opcode::TEST_RM64_IMM32:
    case Opcode::TEST_RM32_R32:
    case Opcode::TEST_RM64_R64:
    case Opcode::INC_R32:
    case Opcode::INC_RM32:
    case Opcode::INC_RM64:
    case Opcode::DEC_R32:
    case Opcode::DEC_RM32:
    case Opcode::DEC_RM64:
    case Opcode::NEG_RM32:
    case Opcode::NEG_RM64:
    case Opcode::NOT_RM32:
    case Opcode::NOT_RM64:
        return true;
    default:
        return false;
    }
}

// DIAGNOSTIC (VITREO_BLOCK_ORIGIN=1): bucket every compiled block by guest
// address. One load compiles ~92k blocks that each execute
// once, and the fix depends on where they come from: static image code
// can be translated once and cached across runs, while code a managed
// runtime generates at runtime cannot and needs a cheaper cold path.
void note_block_origin(const BasicBlock& block) {
    static const bool origin_hist = switches::core_jit::block_origin.enabled();
    if (origin_hist) {
        static std::mutex omu;
        static std::unordered_map<u32, u64> by_mb;
        static u64 total = 0;
        std::lock_guard<std::mutex> lk(omu);
        ++by_mb[static_cast<u32>(block.start_addr >> 20)];  // 1 MiB buckets
        // Block caches are per-thread (guest_run_loop.cpp t_owned_cache), so
        // the same guest code could in principle be compiled once PER THREAD.
        // Measured on that load it is not: dup_factor 1.00 over 60k
        // compiles, max 7 copies of any single address.
        static std::unordered_map<u32, u32> by_addr;
        const u32 dup = ++by_addr[static_cast<u32>(block.start_addr)];
        static u32 max_dup = 0;
        if (dup > max_dup) max_dup = dup;
        if ((++total % 20000) == 0) {
            std::fprintf(stderr,
                "[block-origin] total=%llu distinct=%zu dup_factor=%.2f "
                "max_copies_of_one_addr=%u\n",
                (unsigned long long)total, by_addr.size(),
                static_cast<double>(total) /
                    static_cast<double>(by_addr.size()),
                max_dup);

            std::vector<std::pair<u32, u64>> rows(by_mb.begin(), by_mb.end());
            std::sort(rows.begin(), rows.end(),
                      [](const auto& a, const auto& b) {
                          return a.second > b.second;
                      });
            std::fprintf(stderr,
                         "[block-origin] %llu compiled blocks, top ranges:\n",
                         (unsigned long long)total);
            for (usize i = 0; i < rows.size() && i < 12; ++i) {
                std::fprintf(stderr,
                    "[block-origin]   0x%08x-0x%08x  %llu blocks (%.1f%%)\n",
                    rows[i].first << 20, ((rows[i].first + 1) << 20) - 1,
                    (unsigned long long)rows[i].second,
                    100.0 * static_cast<double>(rows[i].second) /
                        static_cast<double>(total));
            }
        }
    }
}

void trace_block_instruction(const BasicBlock& block, u32 i, u64 rip,
                             const DecodedInstruction& instr) {
    u32 o0b = 0, o0i = 0, o0s = 0, o0d = 0;
    u32 o1b = 0, o1i = 0, o1s = 0, o1d = 0;
    if (instr.operand_count > 0 && is_memory_operand(instr.operands[0].type)) {
        o0b = instr.operands[0].mem.base;
        o0i = instr.operands[0].mem.index;
        o0s = instr.operands[0].mem.scale;
        o0d = static_cast<u32>(instr.operands[0].mem.disp);
    }
    if (instr.operand_count > 1 && is_memory_operand(instr.operands[1].type)) {
        o1b = instr.operands[1].mem.base;
        o1i = instr.operands[1].mem.index;
        o1s = instr.operands[1].mem.scale;
        o1d = static_cast<u32>(instr.operands[1].mem.disp);
    }
    VITREO_TRACE("[jit][op] block=0x%08x i=%u rip=0x%08x opc=%u len=%u op0t=%u op1t=%u\n",
                 static_cast<unsigned>(block.start_addr),
                 static_cast<unsigned>(i),
                 static_cast<unsigned>(rip),
                 static_cast<unsigned>(instr.opcode),
                 static_cast<unsigned>(instr.length),
                 static_cast<unsigned>(instr.operand_count > 0 ? instr.operands[0].type : OperandType::None),
                 static_cast<unsigned>(instr.operand_count > 1 ? instr.operands[1].type : OperandType::None));
    VITREO_TRACE("[jit][opm] o0(b=%u i=%u s=%u d=%d) o1(b=%u i=%u s=%u d=%d)\n",
                 o0b, o0i, o0s, static_cast<int>(o0d),
                 o1b, o1i, o1s, static_cast<int>(o1d));
}

[[gnu::noinline]] bool snapshot_still_matches(GuestMemory& memory, const BasicBlock& block,
                                              u64 source_hash) {
    std::array<Byte, usize{1} << GuestImageRegistry::kPageShift> current;
    return block.byte_length <= current.size() &&
           memory.copy_executable_bytes(block.start_addr, current.data(), block.byte_length) &&
           fnv1a64_bytes(current.data(), block.byte_length) == source_hash;
}

}  // namespace

void JitCompiler::compile_hash_block(CompileAttempt& a) {
    const BasicBlock& block = a.block;
    u64& code_hash = a.code_hash;
    bool& have_hash = a.have_hash;
    u32& hot_dump_variant = a.hot_dump_variant;
    if (block.byte_length != 0) {
        if (const Byte* mapped = m_memory.host_ptr(
                block.start_addr, block.byte_length)) {
            have_hash = guarded_fnv1a64(mapped, block.byte_length, code_hash);
            // compile_stored records a store-only hit itself.
            if (have_hash && !m_store_only) {
                hot_dump_variant = hot_dump::record_compile(
                    block.start_addr, mapped,
                    static_cast<u32>(block.byte_length),
                    block.instruction_count, false);
            }
        } else {
            u8 chunk[64];
            u64 hash = kFnv1a64OffsetBasis;
            usize remaining = block.byte_length;
            GuestAddr cursor = block.start_addr;
            have_hash = true;
            while (remaining != 0) {
                const usize n = remaining < sizeof(chunk) ? remaining : sizeof(chunk);
                if (m_memory.read_bytes(cursor, chunk, n).is_err()) {
                    have_hash = false;
                    break;
                }
                hash = fnv1a64_bytes(chunk, n, hash);
                cursor += static_cast<GuestAddr>(n);
                remaining -= n;
            }
            if (have_hash) {
                code_hash = hash;
            }
        }
    }
    m_emit_code_hash = code_hash;
    m_emit_has_hash = have_hash;
}

JitCompiler::CompileStep JitCompiler::compile_churn_gate(CompileAttempt& a) {
    const BasicBlock& block = a.block;
    const bool memo_on = a.memo_on;
    const u64 code_hash = a.code_hash;
    const bool have_hash = a.have_hash;
    // The process memo counts actual rewrites, not initial compilations or
    // cache evictions. Locally track rewritten addresses as a backstop for
    // translations without a shared record.
    bool shared_identity_tracked = false;
    // Memory released since the last churn decision forgets its history.
    apply_churn_releases();
    const bool shared_accepts = !memo_on || (have_hash
        ? JitCompileMemo::accept_smc_compilation(
              block.start_addr, code_hash, shared_identity_tracked)
        : !JitCompileMemo::shared_smc_demoted(block.start_addr));
    if (!shared_accepts) {
        if (!m_store_only) smc_note_interpret_hit();
        return nullptr;
    }
    if (!shared_identity_tracked && m_store_only) {
        // Leave the churn bookkeeping to the decoded compile that follows.
        std::lock_guard<std::mutex> churn_lock(m_compile_mutex);
        if (m_churn_interpret.count(block.start_addr) != 0 ||
            !memo_on || m_recompile_counts.count(block.start_addr) != 0) {
            return nullptr;
        }
    } else if (!shared_identity_tracked) {
        std::lock_guard<std::mutex> churn_lock(m_compile_mutex);
        if (m_churn_interpret.count(block.start_addr) != 0) {
            smc_note_interpret_hit();
            return nullptr;
        }
        if (!memo_on || m_recompile_counts.count(block.start_addr) != 0) {
            const u32 n = memo_on ? m_recompile_counts.at(block.start_addr)
                                 : ++m_recompile_counts[block.start_addr];
            if (memo_on ? n >= JitCompileMemo::kChurnRecompileLimit : n > JitCompileMemo::kChurnRecompileLimit) {
                m_churn_interpret.insert(block.start_addr);
                m_recompile_counts.erase(block.start_addr);
                smc_note_demote();
                std::fprintf(stderr,
                    "[jit] block 0x%08x reached rewrite/recompile limit (%u) — routing to the"
                    " interpreter (self-modifying or code/data aliased)\n",
                    static_cast<unsigned>(block.start_addr), n);
                return nullptr;
            }
        }
    }
    return std::nullopt;
}

JitCompiler::CompileStep JitCompiler::compile_skip_gate(const BasicBlock& block) {
    // Check skip list -- force interpreter for specific blocks
    for (auto addr : m_cfg.jit_skip) {
        if (block.start_addr == addr) {
            VITREO_TRACE("[jit] SKIP block 0x%08x (in VITREO_JIT_SKIP)\n",
                         static_cast<unsigned>(block.start_addr));
            return nullptr;
        }
    }
    // Range-based skip
    if (m_cfg.jit_skip_above && block.start_addr >= m_cfg.jit_skip_above) {
        return nullptr;
    }
    if (m_cfg.jit_skip_below && block.start_addr < m_cfg.jit_skip_below) {
        return nullptr;
    }
    for (u8 i = 0; i < m_cfg.jit_skip_range_count; ++i) {
        if (block.start_addr >= m_cfg.jit_skip_range_from[i] &&
            block.start_addr < m_cfg.jit_skip_range_to[i]) {
            return nullptr;
        }
    }
    return std::nullopt;
}

void JitCompiler::compile_build_memo_key(CompileAttempt& a) {
    const BasicBlock& block = a.block;
    const SelectedPinLayout& selected_pins = a.selected_pins;
    const bool memo_on = a.memo_on;
    const u64 code_hash = a.code_hash;
    const bool have_hash = a.have_hash;
    JitCompileMemo::CompiledKey& compiled_key = a.compiled_key;
    bool& have_compiled_key = a.have_compiled_key;
    if (memo_on && have_hash) {
        compiled_key = JitCompileMemo::CompiledKey{block.start_addr, code_hash,
                                   selected_pins.id, block.byte_length,
                                   block.is_64bit,
                                   m_cfg.native_ud2_enabled,
                                   m_cfg.forward_join_state_enabled,
                                   m_cfg.native_callret_enabled,
                                   m_cfg.call_cont_inline_enabled &&
                                       m_cont_limit != 0,
                                   m_cfg.native_callret_arena_enabled,
                                   ir_key_policy(),
                                   m_cfg.linear64_jit_view,
                                   inchain_thunks_codegen(),
                                   m_residency_variant,
                                   m_cold_eager_variant};
        compiled_key.relayout_epoch = relayout_epoch();
        have_compiled_key = true;
    }
}

CompiledBlock* JitCompiler::compile_adopt_memo(CompileAttempt& a,
                                               bool compiler_lock_held) {
    const BasicBlock& block = a.block;
    CompileWindowTimer& compile_timer = a.compile_timer;
    const JitCompileMemo::CompiledKey& compiled_key = a.compiled_key;
    const bool have_compiled_key = a.have_compiled_key;
    const u32 hot_dump_variant = a.hot_dump_variant;
    u64& observed_publications = a.observed_publications;
    if (!have_compiled_key) return nullptr;
    g_memo_compile_probes.fetch_add(1, std::memory_order_relaxed);
    JitCompileMemo::Shard& shard = JitCompileMemo::shard_for(block.start_addr);
    std::shared_lock<JitMemoLock> rlock(shard.lock);
    const JitCompileMemo::CompiledEntry* entry = nullptr;
    const JitCompileMemo::CompiledList* list = nullptr;
    if (auto lit = shard.compiled.find(block.start_addr);
        lit != shard.compiled.end()) {
        list = &lit->second;
        entry = lit->second.find(compiled_key);
    }
    if (entry != nullptr &&
        JitCodeArena::arena_code_live(entry->record.code, entry->record.arena_generation) &&
        // A delegate-bearing record is only reusable for a block whose
        // decode has the same shape as the one its stencils point into.
        // The key already pins (address, bytes, size, mode), so this can
        // only differ if decoding is not the pure function of those the
        // memo assumes -- in which case reuse would silently execute the
        // wrong instruction, so refuse and compile locally.
        (!entry->record.insns ||
         entry->record.instruction_count == block.instruction_count) &&
        // A store-only block's shape comes from the unauthenticated
        // address index; the memo record's is a decode's.
        (!m_store_only ||
         (entry->record.instruction_count == block.instruction_count &&
          entry->record.ends_with_branch == block.ends_with_branch))) {
        JitCompileMemo::CompiledRecord rec = entry->record;
        rlock.unlock();
        g_memo_compile_hits.fetch_add(1, std::memory_order_relaxed);
        std::unique_lock<std::mutex> lock(m_compile_mutex, std::defer_lock);
        if (!compiler_lock_held) lock.lock();
        m_compiled_blocks.push_back(CompiledBlock{
            rec.code,
            rec.code_size,
            block.start_addr,
            block.byte_length,
            rec.arena_generation,
            {}
        });
        m_compiled_blocks.back().native_insns = rec.native_insns;
        m_compiled_blocks.back().terminal_opcode = rec.terminal_opcode;
        m_compiled_blocks.back().hot_dump_variant = hot_dump_variant;
        m_compiled_blocks.back().link_code_offset = rec.link_code_offset;
        m_compiled_blocks.back().call_code_offset = rec.call_code_offset;
        m_compiled_blocks.back().requires_protection_lease =
            rec.requires_protection_lease;
        m_compiled_blocks.back().cold_offset = rec.cold_offset;
        m_compiled_blocks.back().cold_size = rec.cold_size;
        m_compiled_blocks.back().pin_layout = compiled_key.pin_layout;
        // Carry the array the shared code dereferences. publish_compiled
        // adopts it into this thread's cache entry, so the baked pointers
        // stay valid even if the memo is later cleared.
        m_compiled_blocks.back().delegate_insns = std::move(rec.insns);
        symbol_map::record(m_compiled_blocks.back());
        if (!rec.links.empty()) {
            m_direct_links[block.start_addr] = rec.links;
        }
        if (m_compiled_blocks.back().delegate_insns) {
            g_memo_delegate_reuses.fetch_add(1, std::memory_order_relaxed);
        } else {
            g_memo_native_reuses.fetch_add(1, std::memory_order_relaxed);
        }
        compile_timer.memo_hit = true;
        compile_timer.success = true;
        compile_timer.native_bytes = rec.code_size;
        m_ts_outcome = TranslationOutcome::MemoHit;
        return &m_compiled_blocks.back();
    }
    if (inval_stats::g_enabled) {
        using namespace inval_stats;
        u32 miss = kMissNoList;
        if (entry != nullptr) {
            miss = JitCodeArena::arena_code_live(entry->record.code,
                                                 entry->record.arena_generation)
                       ? kMissShape
                       : kMissDead;
        } else if (list != nullptr) {
            miss = kMissNoSameBytes;
            list->for_each([&](const JitCompileMemo::CompiledEntry& prior) {
                const auto& k = prior.key;
                if (k.code_hash != compiled_key.code_hash || miss != kMissNoSameBytes) return;
                if (k.ir_policy != compiled_key.ir_policy) { miss = kMissKeyPolicy; return; }
                if (k.cold_residency != compiled_key.cold_residency) { miss = kMissKeyResidency; return; }
                if (k.cold_eager != compiled_key.cold_eager) { miss = kMissKeyColdEager; return; }
                if (k.relayout_epoch != compiled_key.relayout_epoch) { miss = kMissKeyEpoch; return; }
                miss = kMissKeyOther;
            });
        }
        t_memo_miss = miss;
    }
    // Physical retire cleanup can lag a fresh compile. Preserve the
    // working-set feedback for this guest byte identity before re-emitting.
    if (list != nullptr) {
        list->for_each([&](const JitCompileMemo::CompiledEntry& prior) {
            if (prior.key.code_hash == compiled_key.code_hash &&
                !JitCodeArena::arena_code_live(prior.record.code,
                                              prior.record.arena_generation)) {
                JitCodeArena::note_retired_translation(prior.key.start_addr,
                                                       prior.key.code_hash);
            }
        });
    }
    // The read lock orders this miss against complete publications. A
    // later identical sequence means no new adoption candidate exists.
    observed_publications = shard.publication_sequence.load(std::memory_order_relaxed);
    return nullptr;
}

JitCompiler::CompileStep JitCompiler::compile_coalesce_claim(
    CompileAttempt& a, std::optional<JitCompileMemo::CompilationClaim>& claim) {
    const BasicBlock& block = a.block;
    const JitCompileMemo::CompiledKey& compiled_key = a.compiled_key;
    const bool have_compiled_key = a.have_compiled_key;
    const u64 code_hash = a.code_hash;
    // The diagnostic control affects first misses only. Warm memo adoption
    // above never allocates or locks the active-claim registry.
    // Blocking coalescing reduces duplicate bytes but failed the latency
    // gate. Keep it opt-in; the default late probe below never waits.
    static const bool coalesce_compiles =
        switches::core_jit::jit_coalesce_compiles.enabled();
    if (have_compiled_key && coalesce_compiles && !m_store_only) {
        const u64 source_executable_generation = m_memory.executable_generation();
        const u64 source_backing_generation = m_memory.generation();
        claim.emplace();
        claim->acquire(m_memory, compiled_key, block.instruction_count,
                       source_executable_generation);
        if (claim->waited()) {
            // The source BasicBlock predates the wait. Invalidation can
            // cross both emission and wakeup; never reuse its old decode
            // merely because the former owner published a pointer.
            u64 current_hash = kFnv1a64OffsetBasis;
            bool readable = true;
            u8 bytes[64];
            usize remaining = block.byte_length;
            GuestAddr cursor = block.start_addr;
            while (remaining != 0) {
                const usize count = std::min(remaining, sizeof(bytes));
                if (m_memory.read_bytes(cursor, bytes, count).is_err()) {
                    readable = false;
                    break;
                }
                current_hash = fnv1a64_bytes(bytes, count, current_hash);
                cursor += count;
                remaining -= count;
            }
            if (!readable || current_hash != code_hash ||
                m_memory.executable_generation() != source_executable_generation ||
                m_memory.generation() != source_backing_generation) {
                m_compile_source_changed = true;
                m_compile_deferred = true;
                return nullptr;
            }
        }
        // Every woken follower can adopt concurrently. If the owner
        // failed or could not publish (for example, the IR budget is
        // full), compile privately instead of serializing repeated work
        // behind a succession of claims. Never reuse an unowned result.
        if (auto* reused = compile_adopt_memo(a)) return reused;
    }
    return std::nullopt;
}

JitCompiler::CompileStep JitCompiler::compile_probe_translation_store(
    CompileAttempt& a, CompileStoreProbe& ts, bool allow_persistent_store) {
    const BasicBlock& block = a.block;
    CompileWindowTimer& compile_timer = a.compile_timer;
    const SelectedPinLayout& selected_pins = a.selected_pins;
    const u64 code_hash = a.code_hash;
    JitCompileMemo::CompiledKey& compiled_key = a.compiled_key;
    const bool have_compiled_key = a.have_compiled_key;
    const u32 hot_dump_variant = a.hot_dump_variant;
    // ---- Persistent translation store (VITREO_TRANSLATION_STORE=warm) ----
    // Only the first translation of an image block in this process is
    // looked up or stored; any doubt compiles fresh below.
    m_ts_relocs.clear();
    m_ts_unrelocatable = false;
    m_ts_stubs = 0;
    m_ts_mem_helpers.clear();
    if (!allow_persistent_store) return std::nullopt;
    bool& ts_candidate = ts.candidate;
    bool& ts_verify = ts.verify;
    bool& ts_found = ts.found;
    StoredKey& ts_key = ts.key;
    const u8*& ts_code = ts.code;
    // Event counts belong to the decoded compile that follows a store-only
    // miss; the store's own lookup counters still see both probes.
    const auto ts_note = [this](tstats::Event e) {
        if (!m_store_only) tstats::note(e);
    };
    // A residency variant is laid out from this process's profile.
    if (have_compiled_key && !m_residency_variant && !m_cold_eager_variant &&
        translation_store_mode() == TranslationStoreMode::Warm &&
        TranslationStore::active()) {
        GuestImageIdentity image{};
        bool unpacked = false;
        // The uncounted tier 0 of an IR-declined identity is that identity's
        // final translation. It follows this process's own counted tier 0 of
        // the same bytes (as a tier-1 compile does), so it may still
        // look up and store its own record.
        const bool declined_final = m_tier_active && m_tier_stencil && !m_tier_counted &&
                                    tier_declined(block.start_addr, code_hash);
        if (stats::enabled() || g_emit_attribution_on.load(std::memory_order_relaxed) ||
            m_test_reach_words != 0) {
            ts_note(tstats::Event::SkipDiagnostics);
        } else if ((ts_code = ts_name_code(block, image, unpacked)) == nullptr) {
            ts_note(tstats::Event::SkipNotImage);
        } else if (TranslationStore::seen(block.start_addr) &&
                   !(m_tier_active && !m_tier_stencil) && !declined_final) {
            // A tier-1 compile follows its own tier-0 translation of the same
            // bytes, so it may still look up and store its own record.
            ts_note(tstats::Event::SkipSeen);
        } else if (!selected_pins.pins_live) {
            ts_note(tstats::Event::SkipPinless);
        } else {
            ts_fill_key(block, code_hash, selected_pins.id, image, unpacked, ts_key);
            if (declined_final) ts_key.flags |= StoredKey::TierDeclined;
            const bool passing = ts_passing_tier0(ts_key);
            ts_candidate = true;
            const bool force_verify = m_ts_force_verify_addr == block.start_addr;
            if (force_verify) m_ts_force_verify_addr = ~u64{0};
            bool ts_hit = false;
            if (m_tier_stencil) {
                // A block that reached tier 1 in an earlier process starts
                // there: its stored tier-1 record is the tier-up result.
                StoredKey tier1_key = ts_key;
                tier1_key.ir_policy =
                    ts_key.ir_policy & ~(kIrKeyTier0 | kIrKeyUncounted);
                tier1_key.flags &= ~StoredKey::TierDeclined;
                if (TranslationStore::lookup(tier1_key, ts_code, m_ts_record,
                                             ts_verify, force_verify)) {
                    promote_compile_to_tier1(block.start_addr, code_hash);
                    ts_key = tier1_key;
                    compiled_key.ir_policy = tier1_key.ir_policy;
                    ts_hit = true;
                }
            }
            if (!ts_hit && !passing) {
                ts_hit = TranslationStore::lookup(ts_key, ts_code, m_ts_record,
                                                  ts_verify, force_verify);
            }
            if (!ts_hit && !passing && (ts_key.flags & StoredKey::CompleteShape) == 0) {
                // decode_complete is false for a block whose completeness is
                // unknown (adopted from the memo with its delegate array).
                // Completeness is itself a function of the bytes covered and
                // the decoder configuration -- the decoder's stop after the
                // last instruction depends only on that instruction and the
                // trace state before it -- so a CompleteShape record of the
                // same identity is this block's record.
                // Probed without counters first: the miss is the common case
                // and was counted once already.
                StoredKey complete_key = ts_key;
                complete_key.flags |= StoredKey::CompleteShape;
                if (TranslationStore::contains(complete_key, ts_code) &&
                    TranslationStore::lookup(complete_key, ts_code, m_ts_record,
                                             ts_verify, force_verify)) {
                    ts_key = complete_key;
                    ts_hit = true;
                }
            }
            if (ts_hit && ts_verify && m_store_only) {
                // Shadow verification compiles fresh, which needs the decode
                // this attempt skipped: the decoded compile verifies instead.
                m_ts_force_verify_addr = block.start_addr;
                return nullptr;
            }
            if (ts_hit && !ts_verify) {
                ts_found = true;
                bool pins_match = m_ts_record.pin_layout == selected_pins.id;
                for (u8 g = 0; g < 16 && pins_match; ++g) {
                    pins_match = m_ts_record.pin_arm[g] == selected_pins.arm[g];
                }
                // The stub publishers read the state the emitter would have.
                m_linear_base_pinned = selected_pins.linear_base_pinned;
                m_attr_on = false;
                ContPlanPages part_pages{m_memory, {}};
                const bool restored = pins_match &&
                                      ts_parts_current(ts_key, m_ts_record, part_pages) &&
                                      restore_emission(block, m_ts_record);
                const bool stubs_published = restored && ts_publish_stubs(m_ts_record);
                if (restored && !stubs_published) ts_note(tstats::Event::RejectStub);
                if (stubs_published) {
                    m_ts_outcome = TranslationOutcome::StoreHit;
                    CompiledBlock* adopted = finalize_code(block, &compiled_key);
                    if (adopted == nullptr) {
                        m_ts_outcome = TranslationOutcome::None;
                        return nullptr;
                    }
                    TranslationStore::mark_seen(block.start_addr);
                    adopted->native_insns = m_block_native_insns;
                    adopted->terminal_opcode = m_block_terminal_opcode;
                    adopted->hot_dump_variant = hot_dump_variant;
                    compile_timer.success = true;
                    compile_timer.native_bytes = adopted->code_size;
                    compile_timer.guest_insns = block.instruction_count;
                    return adopted;
                }
                if (!restored) ts_note(tstats::Event::RejectShape);
                // Compile fresh from a clean slate: the restore left the
                // record's relocations and stubs behind.
                m_ts_relocs.clear();
                m_ts_stubs = 0;
                m_ts_mem_helpers.clear();
            }
        }
    }
    return std::nullopt;
}

void JitCompiler::compile_reset_emit_state(CompileAttempt& a) {
    const BasicBlock& block = a.block;
    const SelectedPinLayout& selected_pins = a.selected_pins;
    m_code_buf.clear();
    // A constant EA is proved only at a position in this emission. A new
    // block or retry can reach the same word offset with a different EA.
    m_const_ea.valid = false;
    m_attr_on = g_emit_attribution_on.load(std::memory_order_relaxed);
    m_attr_suspend = 0;
    m_attr_cat = EmitAttribution::Prologue;
    m_attr_mark = 0;
    m_attr_tags.clear();
    m_cold_jcc_exits.clear();
    m_forward_jcc_fixups.clear();
    m_native_ud2_linear_unreachable = false;
    m_block_insn_rip_count = 0;
    m_cold_mem_stubs.clear();
    // Flushing empties these two as well, but an attempt that is abandoned
    // before its flush leaves entries whose positions mean nothing here.
    m_cold_linear_store_stubs.clear();
    m_cold_align_checks.clear();
    m_stack_proof_branch_pos.clear();
    m_stack_proof_mixed_branch_pos.clear();
    m_stack_entry_load_proof = false;
    m_span_stack_proof = false;
    m_span_lease_in_trace = false;
    m_span_stack_load_bits[0] = m_span_stack_load_bits[1] = 0;
    m_span_stack_load_bits[2] = m_span_stack_load_bits[3] = 0;
    m_raise_branch_pos.clear();
    for (auto& branches : m_raise_restore_nzcv_branch_pos) branches.clear();
    m_direct_raise_branch_pos.clear();
    m_cold_lazy_sites.clear();
    m_raise_lazy_plain = false;
    m_raise_lazy_restore.fill(false);
    m_raise_entry_plain_pos = static_cast<usize>(-1);
    m_raise_entry_restore_pos.fill(static_cast<usize>(-1));
    m_cold_ud2_exits.clear();
    for (auto& v : m_continue_exit_pos) v.clear();
    m_continue_exit_body.fill(static_cast<usize>(-1));
    m_api_exit_sites.clear();
    m_api_exit_hot = static_cast<usize>(-1);
    m_api_exit_to_cold = 0;
    m_api_exit_plain = 0;
    m_api_exit_cold_done = false;
    m_deferred_cold_arms.clear();
    m_cold_arm_ranges.clear();
    m_lean_variant_ranges.clear();
    m_field.begin_block();
    m_retry_far_window = false;
    m_flushing_cold_arms = false;
    m_vec_store_splits = false;
    m_cont_tail_stubs.clear();
    m_cont_segs.clear();
    m_mixed_segs.clear();
    m_cont_tiers.clear();
    m_trace_landings.clear();
    m_trace_exits.clear();
    m_trace_part = 0;
    m_mixed_active = false;
    m_mixed_open_end = false;
    m_mixed_failed = false;
    m_mixed_index = 0;
    m_mixed_insns = nullptr;
    m_cont_seg_next = 0;
    m_cont_want = false;
    m_cont_pending = false;
    m_cont_bl_end = 0;
    m_in_cont_segment = false;
    m_cont_fallbacks.clear();
    m_inline_conts.clear();
    m_cont_ic_rests.clear();
    m_inline_ret_misses.clear();
    m_cold_ic_rests.clear();
    {
        static const bool cold_rests =
            switches::core_jit::jit_ind_ic_cold.enabled();
        m_ic_rest_cold_ok = cold_rests;
    }
    m_rip_reg_pos = static_cast<usize>(-1);
    m_link_entry_pos = 1;
    m_hot_end_pos = 0;
    m_call_entry_pos = std::numeric_limits<u32>::max();
    m_emit_links.clear();
    m_block_start_addr = block.start_addr;
    m_block_is_64bit = block.is_64bit;
    m_guard_first_slot = block.short_dynamic_transfer && !m_cfg.linear64_jit_view;
    m_xmm_v0_forward_in = 0xFF;
    m_xmm_cache = 0;
    xmm_dse_reset_block();
    m_xmm_v0_forward_out = 0xFF;
    m_xmm_v0_alias_in = 0xFF;
    m_xmm_v0_alias_out = 0xFF;
    m_x87_d0_forward_in = false;
    m_x87_d0_forward_out = false;
    m_has_predecoded_delegate = false;
    m_block_native_insns = 0;
    m_block_terminal_opcode = block.instructions.size() != 0
        ? static_cast<u16>(block.instructions[block.instructions.size() - 1].opcode)
        : 0;
    m_stats_insns.clear();
    // Blocks are reached from many predecessors: the record's kind byte on
    // entry is whatever the last one left, so no prediction at block start.
    m_flags.static_lazy_kind = kLazyKindUnknown;
    m_flags.nzcv = NzcvState::None;
    // A block is reached from many predecessors, so the host FPU's rounding
    // mode on entry is unknown: the first FP instruction must re-install it.
    m_fp_class_installed = FpRoundingClass::None;
    m_flags.incoming_nzcv = NzcvState::None;
    m_flags.hold_nzcv = false;
    m_flags.nzcv_hold_depth = 0;
    m_flags.hold_nzcv = false;
    m_flags.pending_carry_source = CarrySource::Unknown;
    m_flags.incoming_carry_source = CarrySource::Unknown;
    m_pending_stub_store = PendingStubStore{};
    m_incoming_stub_store = PendingStubStore{};
    m_pending_alu32_nz_result = 0xFF;
    m_incoming_alu32_nz_result = 0xFF;
    m_omit_lazy_current = false;
    m_omit_lazy_keep_overlay = false;
    m_stencil_flag_recovery.clear();
    // Diagnostic control for same-build cold-translation A/B measurements.
    static const bool reuse_flag_scratch =
        switches::core_jit::jit_reuse_flag_scratch.enabled();
    compute_omit_lazy_flags(block, m_omit_lazy, &m_stencil_flag_recovery,
                            &m_elided_span,
                            /*cross_nzcv_readers=*/!m_force_no_omit,
                            reuse_flag_scratch ? &m_flag_liveness_scratch : nullptr);
    if (m_force_no_elide) {
        // Publishing every record is always sound: nothing is elided, so no
        // emitted read can find a stale one.
        m_omit_lazy.assign(m_omit_lazy.size(), 0);
        m_stencil_flag_recovery.clear();
        m_elided_span.assign(m_elided_span.size(), 0);
    }
    m_elided_live_current = false;
    m_elided_record_read = false;
    // Fault recovery can use a host register only while the guest value is
    // pinned there. Otherwise keep the architectural lazy record at its
    // producer; this also covers partially pinned layouts.
    //
    // A 64-bit block is the exception: an unpinned guest register (R8-R15)
    // is written through to CpuState by the instruction that defines it, so
    // its value is in CpuState at every later fault, and both fault paths
    // read it there (JitFlagRecovery::kCpuStateGpr). The 32-bit cold-stub
    // replay (m_ir_stub_replay) needs a host register, so PE32 keeps the
    // pinned-only rule.
    std::erase_if(m_stencil_flag_recovery, [&](const StencilFlagRecovery& plan) {
        if (!plan.active()) return false;
        const bool cpu_state_ok = block.is_64bit;
        const bool unavailable =
            (!plan.src_is_imm && !cpu_state_ok &&
             selected_pins.arm[plan.src_reg] == 0xFF) ||
            (!plan.dst_is_imm && !cpu_state_ok &&
             selected_pins.arm[plan.dst_reg] == 0xFF);
        if (!unavailable) return false;
        GuestAddr rip = block.start_addr;
        for (u32 i = 0; i < block.instruction_count; ++i) {
            if (rip == plan.def_rip) {
                m_omit_lazy[i] = 0;
                // The record is published after all: its span is not elided.
                for (u32& owner : m_elided_span) {
                    if (owner == i + 1) owner = 0;
                }
            }
            rip += block.instructions[i].length;
        }
        return true;
    });
}

// A mid-block backward edge gives its target two predecessors: the
// straight-line preheader and the loop latch.  Their lazy-flag producer
// kinds need not match.  Record those join points up front so instruction
// lowering there cannot specialize an ADC/SBB/INC/DEC (or a later Jcc)
// to metadata that is true only on the first entry.  The generated code
// then consults CpuState's architectural lazy flags on every entry while
// the branch itself can remain an in-JIT backedge.
void JitCompiler::compile_scan_flag_joins(const BasicBlock& block,
                                          CompileFlagJoins& joins) {
    std::array<GuestAddr, kMaxInsnArmPos>& flag_join_rips = joins.rips;
    u32& flag_join_count = joins.count;
    GuestAddr scan_rip = block.start_addr;
    for (u32 i = 0;
         i < block.instruction_count &&
         m_block_insn_rip_count < m_block_insn_rips.size();
         ++i) {
        m_block_insn_rips[m_block_insn_rip_count++] = scan_rip;
        scan_rip += block.instructions[i].length;
    }
    scan_rip = block.start_addr;
    m_vec_store_in_loop = false;
    for (u32 i = 0; i < block.instruction_count; ++i) {
        const DecodedInstruction& instruction = block.instructions[i];
        const bool is_jcc = jcc_condition_code(instruction.opcode) != 0xFF;
        const bool is_loop = instruction.opcode == Opcode::LOOP_REL8 ||
                             instruction.opcode == Opcode::LOOPE_REL8 ||
                             instruction.opcode == Opcode::LOOPNE_REL8;
        if ((is_jcc || is_loop) && instruction.operand_count != 0) {
            const OperandType type = instruction.operands[0].type;
            const bool relative = type == OperandType::Rel8 ||
                                  type == OperandType::Rel16 ||
                                  type == OperandType::Rel32;
            if (relative) {
                const GuestAddr next = scan_rip + instruction.length;
                const GuestAddr target = next +
                    static_cast<u64>(instruction.operands[0].imm);
                if (target >= block.start_addr && target <= scan_rip) {
                    m_vec_store_in_loop = true;
                }
                if (target > block.start_addr && target < scan_rip &&
                    flag_join_count < flag_join_rips.size()) {
                    bool duplicate = false;
                    for (u32 j = 0; j < flag_join_count; ++j) {
                        duplicate |= flag_join_rips[j] == target;
                    }
                    if (!duplicate) flag_join_rips[flag_join_count++] = target;
                }
            }
        }
        scan_rip += instruction.length;
    }
}

void JitCompiler::compile_adopt_pin_layout(const SelectedPinLayout& selected_pins) {
    m_pins_live = selected_pins.pins_live;
    m_linear_base_pinned = selected_pins.linear_base_pinned;
    for (u8 guest = 0; guest < 16; ++guest) {
        m_pin_arm[guest] = selected_pins.arm[guest];
    }
    m_pin_layout = selected_pins.id;
    m_esp_frame_live = false;
}

JitCompiler::CompileStep JitCompiler::compile_tier1_seam(CompileAttempt& a) {
    const BasicBlock& block = a.block;
    const u64 code_hash = a.code_hash;
    const bool have_compiled_key = a.have_compiled_key;
    const u64& observed_publications = a.observed_publications;
    // ---- Seam A: the Tier 1 boundary (ADR-0001) ----------------------------
    //
    // This is the last point at which the decoded instructions, the
    // instruction count and the selected pin ABI are all valid while
    // `m_code_buf` is still EMPTY -- the first ARM word goes in a few lines
    // below. A whole-block attempt has to sit here: Tier 1 is all-or-nothing,
    // so it must decide before Tier 0 has emitted anything it would have to
    // unwind.
    //
    // The verdict is recorded for coverage and then DISCARDED. This milestone
    // ships the IR frontend and its decline path, not an ARM64 backend, so
    // every block continues to Tier 0 immediately below regardless of what the
    // frontend said. When the backend lands (M6) this becomes the branch that
    // returns Tier 1 code, and the accept rate this telemetry is collecting now
    // is what says which opcode families are worth teaching it first.
    //
    // Cost when the gate is off (the default): one relaxed load of a cached
    // static inside `ir_enabled_for`, before any instruction is touched.
    // X15 caches `linear_base + ESP` for ESP-relative stack accesses, and
    // `m_esp_frame_live` says whether the ADD that establishes it has been
    // emitted. It is COMPILE-TIME state describing a RUNTIME register, so it
    // has to be false at the start of every block -- a block is entered fresh
    // from the dispatcher with X15 undefined.
    //
    // It was not reset here. Every other reset lives inside a memory emitter,
    // so the invariant held only by accident: a block reaching an ESP-disp
    // access had almost always executed some other memory op first, and that
    // cleared the flag. When it did not, `try_esp_disp_load32` saw a stale
    // true left by the PREVIOUS block, skipped the establisher, and emitted a
    // bare `LDR Wd,[X15,#disp]` against an undefined register.
    //
    // Host SIGSEGV at guest address 0x30. The crash dump decodes it as
    // `LDR W0,[X15,#44]` with X15 = 4. The fault is pre-existing and belongs
    // to Tier 0; the 8/16-bit tranche only changes which blocks take which
    // path, and therefore how often an unset frame register is consumed.
    m_esp_frame_live = false;

    m_ir_emit_active = false;
    ir_attempt_block(block);
    if (!m_ir_emit_active && !m_tier_stencil && ir_gate_open(block) &&
        mixed_plan_block(block)) {
        m_mixed_active = true;
        m_ir_emit_active = true;
    }
    if (decline_tier1_compile(block.start_addr, code_hash,
                              have_compiled_key && !m_retry_tier0)) {
        m_retry_tier0 = true;
        return nullptr;
    }

    // Another compiler may have published while the liveness, join, pin and
    // optional IR frontend analyses ran. Recheck before the first ARM word,
    // preserving parallel backend work for independent misses. This compiler
    // mutex is already held; no process-wide lock spans backend emission.
    static const bool late_memo_recheck =
        switches::core_jit::jit_late_memo_recheck.enabled();
    if (have_compiled_key && late_memo_recheck) {
        if (auto hook = g_before_backend_hook.load(std::memory_order_acquire))
            hook(block.start_addr);
        const auto& shard = JitCompileMemo::shard_for(block.start_addr);
        if (shard.publication_sequence.load(std::memory_order_acquire) != observed_publications) {
            if (auto* reused = compile_adopt_memo(a, /*compiler_lock_held=*/true)) return reused;
        }
    }
    return std::nullopt;
}

void JitCompiler::emit_block_entry_prologue() {
    const bool shared_entry = shared_prologue_enabled() && std_pin_block() &&
                              m_linear_base_pinned &&
                              materialize_dispatch_tail(kEntryCheckMap) != nullptr;
    // A standard-pin x64 block's dispatcher entry is the same three words in
    // every block -- LR push, then a call to the process-wide pin load --
    // and only the dispatcher runs them: a linked hop enters past them. In
    // the hot part they cost every block 12 bytes of the cache lines its
    // linked entry is fetched from. So the dispatcher performs them itself
    // (execute(): the same LR frame, the same tail) and the block starts at
    // its linked entry. link_code_offset 0 marks such a block: every other
    // block starts with its own STR X30.
    // A block a native CALL can enter keeps the dispatcher framing: its
    // landing pad goes to the cold region (defer_native_call_landing_pad).
    // VITREO_JIT_SHADOW_RSPIDX: the caller pushes before its BL, so a native
    // CALL enters at the linked entry itself; there is no landing pad. A
    // host-stack landing pad (no shadow form) of a dispatcher-framed block
    // goes to the cold region; the VITREO_JIT_SHADOW_RET pad stays inline.
    const bool native_block = native_callret_block();
    const bool host_pad = native_block && !m_cfg.shadow_rspidx_enabled;
    const bool framed_by_dispatcher =
        shared_entry && m_code_buf.empty() &&
        dispatch_entry_frame_enabled() &&
        (!host_pad || (!m_cfg.shadow_ret_enabled && cold_arm_deferrable()));
    if (!framed_by_dispatcher) emit_block_entry_frame(shared_entry);
    m_link_entry_pos = static_cast<u32>(m_code_buf.size());
    if (framed_by_dispatcher && host_pad) {
        defer_native_call_landing_pad();
    }
    if (native_block && m_cfg.shadow_rspidx_enabled) {
        m_call_entry_pos = m_link_entry_pos;
    }
    // VITREO_JIT_PROBE_POISON_LINK_X0=1: **MEASUREMENT PROBE, not an
    // optimisation.** Overwrites X0 at every block's linked entry, so any
    // code that assumed a predecessor left X0 holding this block's RIP reads
    // garbage instead. It audits the contract emit_linked_tail_continue's
    // slot relies on (a direct-linked hop does not materialize X0).
    static const bool probe_poison_link_x0 =
        switches::core_jit::jit_probe_poison_link_x0.enabled();
    if (probe_poison_link_x0) {
        emit(arm64::movz_x(0, 0xDEAD, 48));
    }
}

void JitCompiler::emit_block_entry_frame(bool shared_entry) {
    // Prologue: save LR so BLR calls inside JIT code don't lose it.
    // STR X30, [SP, #-16]!  (pre-index, 16-byte aligned)
    //
    // W22, the chain's count of loop iterations and counted hops, is set to 1
    // by execute() before it calls the block, not here.
    emit(0xF81F0FFEu);

    // Dispatcher entry loads pins from CpuState. Linked hops skip this
    // (compiled_link_code) and keep X23–X28 / X12 / X13 live. A standard-pin
    // x64 block calls the process-wide copy of that load sequence.
    if (shared_entry) {
        emit(arm64::ldr_x_uoff(16, REG_JIT_CTX,
                               (JIT_CTX_OFF_DISPATCH_TAIL >> 3) + kEntryCheckMap));
        emit(0xD63F0200u);  // BLR X16
    } else {
        emit_load_pins();
        if (m_linear_base_pinned) emit_load_linear_base();
        if (m_block_is_64bit && m_cfg.linear64 && m_linear_base_pinned) {
            emit_load_linear64_check_map();
        }
    }
    if (native_callret_block() && !m_cfg.shadow_rspidx_enabled) {
        emit_native_call_landing_pad();
    }
}

void JitCompiler::compile_pure_stack_proof(const BasicBlock& block,
                                           i32& stack_min, i32& stack_max) {
    StackProofOutcome outcome = StackProofOutcome::Eligible;
    Opcode rejected_opcode = Opcode::INVALID;
    u32 stack_load_count = 0;
    stack_min = 4095;
    for (u32 i = 0; i < block.instruction_count; ++i) {
        const DecodedInstruction& insn = block.instructions[i];
        const bool has_two_operands = insn.operand_count == 2;
        const bool load64 = has_two_operands &&
                            insn.opcode == Opcode::MOV_R64_RM64 &&
                            insn.operands[0].type == OperandType::Reg64 &&
                            insn.operands[1].type == OperandType::Mem64;
        const bool load32 = has_two_operands &&
                            insn.opcode == Opcode::MOV_R32_RM32 &&
                            insn.operands[0].type == OperandType::Reg32 &&
                            insn.operands[1].type == OperandType::Mem32;
        if (!load64 && !load32) {
            const u8 rsp = static_cast<u8>(RegIndex::RSP);
            // Register ALU between the stack loads does not change RSP
            // or guest memory, so the entry proof still covers every
            // load. Intel SDM Vol. 2A: these forms write a register or
            // flags only. A memory operand or RSP destination is not
            // this case (the memory one falls through and rejects the
            // block, the same as any other stack-relative store).
            if (stack_proof_register_alu(insn.opcode)) {
                bool memory = false;
                bool rsp_write = false;
                for (u8 op_i = 0; op_i < insn.operand_count; ++op_i) {
                    const auto& op = insn.operands[op_i];
                    if (is_memory_operand(op.type)) {
                        memory = true;
                        break;
                    }
                    if ((op.type == OperandType::Reg8 ||
                         op.type == OperandType::Reg16 ||
                         op.type == OperandType::Reg32 ||
                         op.type == OperandType::Reg64) &&
                        op.reg == rsp) {
                        rsp_write = true;
                        break;
                    }
                }
                if (rsp_write) {
                    outcome = StackProofOutcome::RspWrite;
                    break;
                }
                if (!memory) continue;
            }
            const bool mov64_imm =
                insn.opcode == Opcode::MOV_R64_IMM64 &&
                has_two_operands &&
                insn.operands[0].type == OperandType::Reg64 &&
                insn.operands[1].type == OperandType::Imm64;
            const bool mov32_imm =
                (insn.opcode == Opcode::MOV_R32_IMM32 ||
                 insn.opcode == Opcode::MOV_RM32_IMM32) &&
                has_two_operands &&
                insn.operands[0].type == OperandType::Reg32 &&
                insn.operands[1].type == OperandType::Imm32;
            const bool mov64_imm32 =
                insn.opcode == Opcode::MOV_RM64_IMM32 &&
                has_two_operands &&
                insn.operands[0].type == OperandType::Reg64 &&
                insn.operands[1].type == OperandType::Imm32;
            const bool mov64_reg =
                (insn.opcode == Opcode::MOV_R64_RM64 ||
                 insn.opcode == Opcode::MOV_RM64_R64) &&
                has_two_operands &&
                insn.operands[0].type == OperandType::Reg64 &&
                insn.operands[1].type == OperandType::Reg64;
            const bool mov32_reg =
                (insn.opcode == Opcode::MOV_R32_RM32 ||
                 insn.opcode == Opcode::MOV_RM32_R32) &&
                has_two_operands &&
                insn.operands[0].type == OperandType::Reg32 &&
                insn.operands[1].type == OperandType::Reg32;
            // Intel SDM Vol. 2A, LEA: compute EffectiveAddress(SRC),
            // flags affected: none. Its syntactic memory operand never
            // accesses guest memory, so it is a safe proof filler as long
            // as the destination does not mutate RSP.
            const bool lea64 =
                insn.opcode == Opcode::LEA_R64_M && has_two_operands &&
                insn.operands[0].type == OperandType::Reg64 &&
                is_memory_operand(insn.operands[1].type);
            const bool lea32 =
                insn.opcode == Opcode::LEA_R32_M && has_two_operands &&
                insn.operands[0].type == OperandType::Reg32 &&
                is_memory_operand(insn.operands[1].type);
            const bool noop = insn.opcode == Opcode::NOP ||
                              insn.opcode == Opcode::NOP_RM ||
                              insn.opcode == Opcode::PAUSE;
            const bool filler = mov64_imm || mov32_imm || mov64_imm32 ||
                                mov64_reg || mov32_reg || lea64 || lea32;
            if (filler && insn.operands[0].reg == rsp) {
                outcome = StackProofOutcome::RspWrite;
                break;
            }
            if (filler || noop) {
                continue;
            }

            bool has_memory = false;
            for (u8 operand = 0; operand < insn.operand_count; ++operand) {
                has_memory |= is_memory_operand(insn.operands[operand].type);
            }
            outcome = has_memory ? StackProofOutcome::OtherMemory
                                 : StackProofOutcome::OtherOpcode;
            rejected_opcode = insn.opcode;
            break;
        }
        if (insn.operands[0].reg == static_cast<u8>(RegIndex::RSP)) {
            outcome = StackProofOutcome::RspWrite;
            break;
        }
        const i32 width = load64 ? 8 : 4;
        const MemoryOperand& mem = insn.operands[1].mem;
        if (mem.base != static_cast<u8>(RegIndex::RSP) ||
            mem.has_index() || mem.vsib || mem.has_absolute ||
            mem.segment != SegReg::Default ||
            insn.prefixes.address_size || mem.disp < 0 ||
            mem.disp > 4096 - width) {
            outcome = StackProofOutcome::BadStackLoad;
            break;
        }
        ++stack_load_count;
        stack_min = std::min(stack_min, mem.disp);
        stack_max = std::max(stack_max, mem.disp + width - 1);
    }
    if (outcome == StackProofOutcome::Eligible) {
        if (stack_load_count == 0) {
            outcome = StackProofOutcome::NoStackLoad;
        } else if (stack_load_count == 1) {
            outcome = StackProofOutcome::OneStackLoad;
        }
    }
    // A residency profile drops a proof this block keeps failing.
    m_stack_entry_load_proof = outcome == StackProofOutcome::Eligible &&
                               !m_residency_drop_proof;
    record_stack_proof_outcome(outcome, rejected_opcode,
                               stack_load_count);
    assert(!m_stack_entry_load_proof ||
           stack_max - stack_min < (1 << kLinearHostPageShift));
}

void JitCompiler::compile_span_stack_proof(const BasicBlock& block,
                                           i32& stack_min, i32& stack_max) {
    i32 span_min = 4095;
    i32 span_max = 0;
    u32 span_count = 0;
    for (u32 i = 0; i < block.instruction_count; ++i) {
        const DecodedInstruction& insn = block.instructions[i];
        i32 width = 0;
        i32 disp = 0;
        if (span_stack_load(insn, disp, width)) {
            if (i < 256) {
                m_span_stack_load_bits[i >> 6] |= u64{1} << (i & 63);
            }
            span_min = std::min(span_min, disp);
            span_max = std::max(span_max, disp + width - 1);
            ++span_count;
            continue;
        }
        if (span_proof_stops(insn)) break;
    }
    if (span_count >= 2 &&
        span_max - span_min < (1 << kLinearHostPageShift)) {
        // On unless VITREO_JIT_SPAN_STACK=0. The lease is inline (no
        // host call): a call there clobbers caller-saved state a
        // linked guest RET still needs, and Steam branched to 0.
        static const bool span_on = switches::core_jit::jit_span_stack.enabled();
        m_span_stack_proof = span_on;
        stack_min = span_min;
        stack_max = span_max;
    } else {
        m_span_stack_load_bits[0] = m_span_stack_load_bits[1] = 0;
        m_span_stack_load_bits[2] = m_span_stack_load_bits[3] = 0;
    }
}

void JitCompiler::compile_stack_proofs(const BasicBlock& block, i32& stack_min,
                                       i32& stack_max) {
    if (m_block_is_64bit && m_cfg.linear64 && m_cfg.linear64_hw_protect &&
        (block.instruction_count >= 2 || stack_proof_stats_enabled())) {
        compile_pure_stack_proof(block, stack_min, stack_max);

        // Loads the pure-block proof rejected because something else in the
        // block touches memory. RSP is unchanged until a writer, so the
        // same entry check covers every `[rsp+disp]` before that writer.
        if (!m_stack_entry_load_proof && !m_residency_drop_proof) {
            compile_span_stack_proof(block, stack_min, stack_max);
        }
    }
}

void JitCompiler::emit_stack_entry_proof_check(i32 stack_min, i32 stack_max) {
    if (m_stack_entry_load_proof || m_span_stack_proof) {
        if (m_span_stack_proof) emit_span_proof_lease(true);
        if (stack_min == 0) {
            emit(arm64::mov_x(9, REG_PIN_ESP));
        } else {
            emit(arm64::add_x_imm(9, REG_PIN_ESP,
                                  static_cast<u32>(stack_min)));
        }
        emit(arm64::add_x_imm(17, REG_PIN_ESP,
                              static_cast<u32>(stack_max)));
        // Include raw RSP as well as both endpoints: near 2^64, both positive
        // displacement endpoints can wrap low together.
        emit(arm64::orr_x(8, REG_PIN_ESP, 9));
        emit(arm64::orr_x(8, 8, 17));
        emit(arm64::lsr_x_imm(8, 8, m_cfg.linear64_address_bits));
        m_stack_proof_branch_pos.push_back(m_code_buf.size());
        emit(0);

        // The protection lease makes this observation durable until native
        // return. Check both interval endpoints because the stack span may
        // cross a 16 KiB host-page boundary even though every individual load
        // is small. A mixed endpoint deopts the whole block before instruction
        // zero; the interpreter then applies exact 4 KiB guest permissions.
        usize ignored = static_cast<usize>(-1);
        emit_linear64_check_page_test(9, 17, 2, ignored);
        m_stack_proof_mixed_branch_pos.push_back(ignored);
    }
}

void JitCompiler::emit_block_entry_probes(const BasicBlock& block) {
    if (code_watch_hit(block.start_addr)) {
        emit_nzcv_spill();
        emit(arm64::mov_x(0, REG_CPU_STATE));
        emit(arm64::ldr_x_uoff(1, REG_JIT_CTX, JIT_CTX_OFF_MEMORY >> 3));
        emit_mov_imm64(2, block.start_addr);
        note_unrelocatable_host_bake();
        emit_mov_imm64(16, reinterpret_cast<u64>(&report_watched_block));
        emit_helper_blr();
        emit_nzcv_fill();
    }

    if (u64* slot = rip_counter_slot(block.start_addr)) {
        // X0/X1 are caller-saved scratch and carry nothing at a block entry.
        const auto p = reinterpret_cast<u64>(slot);
        note_unrelocatable_host_bake();
        emit(arm64::movz_x(0, static_cast<u16>(p), 0));
        emit(arm64::movk_x(0, static_cast<u16>(p >> 16), 16));
        emit(arm64::movk_x(0, static_cast<u16>(p >> 32), 32));
        emit(arm64::movk_x(0, static_cast<u16>(p >> 48), 48));
        emit(arm64::ldr_x_uoff(1, 0, 0));
        emit(arm64::add_x_imm(1, 1, 1));
        emit(arm64::str_x_uoff(1, 0, 0));
    }
}

void JitCompiler::emit_block_bulk_prefix(const BasicBlock& block) {
    // Scalar byte-zeroing loops are common in allocator and decompressor
    // output paths. Execute up to the normal JIT loop budget with one checked
    // bulk write. If the runtime range is unsafe (zero count, wraparound,
    // protection boundary, or executable memory), branch into the ordinary
    // per-instruction body below with no state changed.
    if (auto zero_loop = detect_zero_fill_loop(block)) {
        emit(arm64::mov_x(0, REG_CPU_STATE));
        emit(arm64::ldr_x_uoff(1, REG_JIT_CTX, JIT_CTX_OFF_MEMORY >> 3));
        emit_mov_imm32(2, zero_loop->dst_reg);
        emit_mov_imm32(3, zero_loop->count_reg);
        emit_mov_imm32(
            4, static_cast<u32>(block.start_addr + zero_loop->branch_offset));
        emit_mov_imm32(
            5, static_cast<u32>(block.start_addr + zero_loop->fallthrough_offset));
        emit(arm64::ldr_x_uoff(
            16, REG_JIT_CTX, JIT_CTX_OFF_ZERO_FILL_LOOP >> 3));
        emit_helper_blr(); // BLR X16

        const usize fallback_pos = m_code_buf.size();
        emit(0); // CBZ W0, ordinary body
        emit_exit_reason(JitExitReason::EpilogueZeroFillLoop);  // DIAGNOSTIC
        emit_epilogue(JitExecResult::Continue);
        const usize ordinary_body_pos = m_code_buf.size();
        m_code_buf[fallback_pos] = arm64::cbz_w(
            0, static_cast<i32>(ordinary_body_pos - fallback_pos) * 4);
    }
    // ---- begin: loop-idiom prologue ----
    // A self-looping copy/fill/scan/compare block (matched by decoded opcode,
    // operand shape and register data flow) runs a bulk prefix of whole
    // iterations in jit_loop_idiom, then re-enters at the loop head; the
    // translated body below always runs the last iteration(s), so every flag,
    // temp, exit RIP and fault is the ordinary path's. When the exit follows
    // the bulk directly the block falls straight into that body for the
    // tail; otherwise it re-dispatches. On decline (inline trip gate or
    // W0 == 0) it falls into the unchanged body with NZCV restored and
    // nothing else changed. Same position as the zero-fill hook:
    // outside m_body_start_pos (not retried per iteration) and ahead of the
    // Tier-1 body, so both tiers get it. VITREO_WS2=0 disables it.
    else if (loop_idiom::enabled() && loop_idiom::has_self_loop_tail(block)) {
        const loop_idiom::MatchConfig cfg{
            m_cfg.tso_mode != TsoMode::Off,
            tso_vector(),
        };
        const loop_idiom::MatchResult mr = loop_idiom::match_loop_idiom(block, cfg);
        // Lowering policy (loop_idiom_thresholds.hpp): only gated shapes the
        // measured table keeps; OnNoThreshold (tests) lowers every match.
        const bool lower =
            mr.match && (loop_idiom::thresholds_bypassed() ||
                         loop_idiom::lowered(mr.match->desc.kind, mr.match->desc.elem_log2,
                                             mr.match->gate.form !=
                                                 loop_idiom::InlineGate::Form::None));
        const std::optional<loop_idiom::Words> words =
            lower ? loop_idiom::pack(mr.match->desc) : std::nullopt;
        if (words) {
            const loop_idiom::Desc& desc = mr.match->desc;
            const loop_idiom::InlineGate& gate = mr.match->gate;
            // Inline trip gate first, without touching NZCV (no CMP): a
            // declined short loop pays a few moves and one TBNZ, and needs
            // no NZCV spill or fill.
            usize gate_branch = static_cast<usize>(-1);
            if (gate.form != loop_idiom::InlineGate::Form::None &&
                !loop_idiom::thresholds_bypassed()) {
                // Remaining trip count >= the measured crossover (and >= 3:
                // the body keeps two iterations, the bulk needs one).
                const u32 need = std::max<u32>(
                    loop_idiom::min_iters(desc.kind, desc.elem_log2), 3u);
                const bool x = gate.wide;
                if (x) emit_load_gpr64(0, gate.reg);
                else emit_load_gpr32(0, gate.reg);
                switch (gate.form) {
                case loop_idiom::InlineGate::Form::NegIndexUp:
                    emit(x ? arm64::sub_x(0, 31, 0) : arm64::sub_w(0, 31, 0));
                    break;
                case loop_idiom::InlineGate::Form::UpToBound:
                    if (gate.bound_is_imm) {
                        if (x) emit_mov_imm64(1, static_cast<i64>(gate.bound_imm));
                        else emit_mov_imm32(1, static_cast<u32>(gate.bound_imm));
                    } else if (x) {
                        emit_load_gpr64(1, gate.bound_reg);
                    } else {
                        emit_load_gpr32(1, gate.bound_reg);
                    }
                    emit(x ? arm64::sub_x(0, 1, 0) : arm64::sub_w(0, 1, 0));
                    if (gate.step_log2 != 0) {
                        emit(x ? arm64::lsr_x_imm(0, 0, gate.step_log2)
                               : arm64::lsr_w_imm(0, 0, gate.step_log2));
                    }
                    break;
                default:
                    break;
                }
                // X0 = remaining, zero-extended for a 32-bit counter (W
                // writes clear the upper half). X0 - need < 0 (bit 63) is
                // remaining < need; a 64-bit remaining >= 2^63 also declines,
                // which is safe (the body runs it).
                emit(arm64::sub_x_imm(0, 0, std::min<u32>(need, 4095u)));
                gate_branch = m_code_buf.size();
                emit(0);  // TBNZ X0, #63, body
            }
            emit_nzcv_spill();
            // Eight arguments: X6/X7 are R9/R10's homes in an x64 block
            // (kStdHighPins64), so the pins go to CpuState before the
            // marshal overwrites them, not at the call.
            if (m_pins_live) emit_store_pins();
            emit(arm64::mov_x(0, REG_CPU_STATE));
            emit(arm64::ldr_x_uoff(1, REG_JIT_CTX, JIT_CTX_OFF_MEMORY >> 3));
            // Guest-only immediates: the block stays relocatable.
            for (u8 i = 0; i < 6; ++i) {
                emit_mov_imm64(static_cast<u8>(2 + i), static_cast<i64>((*words)[i]));
            }
            emit(arm64::ldr_x_uoff(16, REG_JIT_CTX, JIT_CTX_OFF_LOOP_IDIOM >> 3));
            // BLR X16; the pins are reloaded after it.
            emit_helper_blr(/*pins_stored=*/true);
            // W0: 0 declined; 2 ran and only the tail is left (continue into
            // the body: the pins were reloaded from the CpuState the helper
            // updated); 1 ran and more bulk may follow (re-dispatch).
            const usize cbz_pos = m_code_buf.size();
            emit(0);  // CBZ W0, body
            const usize tail_pos = m_code_buf.size();
            emit(0);  // TBNZ W0, #1, body
            // Re-dispatch: restore the incoming flags raw (this path never
            // reaches the body, so the hold depth stays with the body path)
            // and re-dispatch at the loop head.
            emit_nzcv_tmp_save();
            emit(arm64::ldr_x_uoff(11, 31, 1));
            emit(arm64::msr_nzcv(11));
            emit_nzcv_tmp_restore();
            // DIAGNOSTIC: shared with loop idioms.
            emit_exit_reason(JitExitReason::EpilogueZeroFillLoop);
            emit_epilogue(JitExecResult::Continue);
            const usize decline_pos = m_code_buf.size();
            m_code_buf[cbz_pos] =
                arm64::cbz_w(0, static_cast<i32>(decline_pos - cbz_pos) * 4);
            m_code_buf[tail_pos] =
                arm64::tbnz(0, 1, static_cast<i64>(decline_pos - tail_pos) * 4);
            emit_nzcv_fill();
            if (gate_branch != static_cast<usize>(-1)) {
                // NZCV was never spilled on this path: land after the fill.
                const usize body_pos = m_code_buf.size();
                m_code_buf[gate_branch] = arm64::tbnz(
                    0, 63, static_cast<i64>(body_pos - gate_branch) * 4);
            }
        }
    }
}

/// Drop everything the emitter carries from one instruction to the next that
/// only one edge into the next one need have established. The XMM homes are
/// each tier's own.
void JitCompiler::forget_state_at_join() {
    m_window.forget_path();
    m_field.forget();
    m_flags.nzcv = NzcvState::None;
    m_flags.incoming_nzcv = NzcvState::None;
    // Predecessors may disagree on the record kind; the taken edge
    // skipped whatever the fall-through path published.
    m_flags.static_lazy_kind = kLazyKindUnknown;
    m_flags.pending_carry_source = CarrySource::Unknown;
    m_flags.incoming_carry_source = CarrySource::Unknown;
    m_pending_stub_store = PendingStubStore{};
    m_incoming_stub_store = PendingStubStore{};
    m_pending_alu32_nz_result = 0xFF;
    m_incoming_alu32_nz_result = 0xFF;
    m_xmm_v0_forward_in = 0xFF;
    m_xmm_v0_forward_out = 0xFF;
    m_xmm_v0_alias_in = 0xFF;
    m_xmm_v0_alias_out = 0xFF;
    m_x87_d0_forward_in = false;
    m_x87_d0_forward_out = false;
    m_esp_frame_live = false;
    m_rip_reg_pos = static_cast<usize>(-1);
}

void JitCompiler::compile_bind_instruction_joins(
    u64 rip, const CompileFlagJoins& joins, bool& forward_join,
    bool& homogeneous_forward_join) {
    const std::array<GuestAddr, kMaxInsnArmPos>& flag_join_rips = joins.rips;
    const u32 flag_join_count = joins.count;
    bool have_forward_state = false;
    bool forward_state_conflict = false;
    NzcvState forward_join_nzcv = NzcvState::None;
    CarrySource forward_join_carry = CarrySource::Unknown;
    const usize join_pos = m_code_buf.size();
    for (const ForwardJccFixup& fixup : m_forward_jcc_fixups) {
        if (fixup.target != rip) continue;
        m_code_buf[fixup.branch_pos] = arm64::b_cond(
            fixup.arm_cond,
            cold_branch_disp(fixup.branch_pos, join_pos, 19,
                             "in-block forward Jcc"));
        forward_join = true;
        if (!have_forward_state && !forward_state_conflict) {
            forward_join_nzcv = fixup.nzcv;
            forward_join_carry = fixup.carry;
            have_forward_state = true;
        } else if (fixup.nzcv != forward_join_nzcv ||
                   fixup.carry != forward_join_carry) {
            forward_state_conflict = true;
        }
    }
    homogeneous_forward_join = forward_join && have_forward_state &&
        !forward_state_conflict && m_native_ud2_linear_unreachable &&
        m_cfg.forward_join_state_enabled;
    if (forward_join) {
        std::erase_if(m_forward_jcc_fixups,
                      [rip](const ForwardJccFixup& fixup) {
                          return fixup.target == rip;
                      });
    }
    bool flag_join = false;
    for (u32 j = 0; j < flag_join_count; ++j) {
        flag_join |= flag_join_rips[j] == rip;
    }
    if (flag_join) {
        // A backward predecessor can carry a different lazy-flag record
        // from the guarded forward edge.  Keep loop headers conservative
        // even when the forward sources themselves are homogeneous.
        homogeneous_forward_join = false;
    }
    if (flag_join || forward_join) {
        forget_state_at_join();
        m_xmm_cache = 0;  // predecessors disagree on what V16-V30 hold
        m_xmm_wt_pending = 0;
        if (homogeneous_forward_join) {
            // Intel Jcc and UD2 are flag-neutral, and UD2 cannot fall
            // through. The branch source is therefore this target's only
            // architectural predecessor; restore its compile-time view.
            m_flags.nzcv = forward_join_nzcv;
            m_flags.pending_carry_source = forward_join_carry;
        }
    }
}

void JitCompiler::compile_prepare_instruction_state(const BasicBlock& block,
                                                    u32 i, u64 rip,
                                                    bool is_last) {
    // Bits 0-1 are the publisher's omit state; kInternalJoinJcc (bit 2)
    // rides on a Jcc index and must not be read as an omission here.
    m_ir_stub_replay = StubFlagReplay{};
    for (const StencilFlagRecovery& plan : m_stencil_flag_recovery) {
        // The cold-stub replay below is the 32-bit linear store's; a
        // 64-bit block's software raises are rebuilt by execute() from
        // the published descriptors (raise_block_pc).
        if (!plan.active() || m_block_is_64bit) continue;
        if (rip >= plan.first_rip && rip <= plan.last_rip) {
            m_ir_stub_replay.active = true;
            m_ir_stub_replay.flag_op = plan.flag_op;
            m_ir_stub_replay.recompute = plan.recompute_dst;
            if (plan.src_is_imm) {
                m_ir_stub_replay.src_imm = static_cast<u32>(plan.src_imm);
            } else {
                m_ir_stub_replay.src_reg = pinned_gpr32(plan.src_reg);
            }
            if (plan.dst_is_imm) {
                m_ir_stub_replay.dst_imm = static_cast<u32>(plan.dst_imm);
            } else {
                m_ir_stub_replay.dst_reg = pinned_gpr32(plan.dst_reg);
            }
            break;
        }
    }
    m_omit_lazy_current =
        (i < m_omit_lazy.size() && (m_omit_lazy[i] & 3u) != 0);
    m_elided_live_current =
        i < m_elided_span.size() && m_elided_span[i] != 0;
    m_current_insn_index = i;
    m_omit_lazy_keep_overlay =
        (i < m_omit_lazy.size() && (m_omit_lazy[i] & 3u) == 2);
    m_internal_join_jcc_current =
        (i < m_omit_lazy.size() &&
         (m_omit_lazy[i] & kInternalJoinJcc) != 0);
    m_next_opcode = is_last ? Opcode::INVALID
                            : block.instructions[i + 1].opcode;
    m_next_self_test_gpr = 0xFF;
    if (!is_last) {
        const DecodedInstruction& next = block.instructions[i + 1];
        if (next.opcode == Opcode::TEST_RM32_R32 &&
            next.operand_count >= 2 &&
            is_register_operand(next.operands[0].type) &&
            is_register_operand(next.operands[1].type) &&
            next.operands[0].reg == next.operands[1].reg) {
            m_next_self_test_gpr = next.operands[0].reg;
        }
    }
}

JitCompiler::CompileStep JitCompiler::compile_emit_body(
    CompileAttempt& a, const CompileFlagJoins& joins,
    const BasicBlock* segment) {
    const BasicBlock& block = segment != nullptr ? *segment : a.block;
    // Record the ordinary body start for loop-back branches. The zero-fill
    // prefix above is intentionally outside the loop: a rejected fast path
    // must not be retried on every scalar iteration.
    // Host rounding mode: install the block's class here, once, rather than
    // in front of the first FP instruction where a mid-block loop would
    // re-run it every iteration. See emit_block_fp_rounding_prologue().
    // A mixed-tier trace did all of it once, ahead of its first segment.
    if (!m_mixed_active) {
        emit_block_fp_rounding_prologue(block);
        if (m_ir_emit_active && ir_block_has_minmax(m_ir_block))
            emit_ir_minmax_mask_guard(block);
        m_body_start_pos = static_cast<u32>(m_code_buf.size());
    }
    // After the body start, which in-block loop-backs branch to, so a loop
    // iteration counts as an entry. A continuation segment is not an entry.
    if (segment == nullptr) emit_tier_entry_counter(/*scratch_x16=*/true);
    attr_set(EmitAttribution::Body);
    const u32 site_base = segment != nullptr ? m_insn_pos_count : 0u;
    if (segment == nullptr) m_insn_pos_count = 0;
    // Recovery descriptors are per block; a stale one would tell the fault
    // handler to rebuild a record this block never elided. The stencil
    // emitter records at most one site per decoded instruction. IR can add
    // sites of its own, so it still resets the entire buffer.
    const u32 site_capacity = m_ir_emit_active
        ? kMaxInsnArmPos - site_base
        : std::min(block.instruction_count, kMaxInsnArmPos - site_base);
    std::fill_n(m_insn_flag_recovery.begin() + site_base, site_capacity,
                JitFlagRecovery{});
    std::fill_n(m_insn_rsp_undo.begin() + site_base, site_capacity, i8{0});
    m_current_site = ~0u;

    u64 rip = block.start_addr;
    bool all_compiled = true;
    // Compile-record bookkeeping only (perf window's codegen size model).
    // CompileWindowTimer seeds guest_insns from block.instruction_count, which
    // is the DECODED count. A block that bails on an unsupported opcode emits
    // code for fewer instructions than that, and reporting the decoded count
    // would credit the emitted bytes to guest instructions that were never
    // lowered -- which biases the FIXED/PER_INSN regression downward on
    // exactly the shortest, most numerous blocks. Track what was actually
    // lowered and hand that to the timer instead.
    u32 segment_lowered = 0;
    u32& lowered_insn_count =
        segment != nullptr ? segment_lowered : a.lowered_insn_count;
    lowered_insn_count = block.instruction_count;
    const bool trace_ops = g_env_trace_opcodes;

    // Pre-pass: detect fusable SSE idioms (classification / future bulk
    // paths). SseMemcpy currently compiles as native MOVDQU so XMM state
    // matches the interpreter. Disable detection with VITREO_DISABLE_IDIOMS=1.
    auto idioms = g_env_enable_idioms ? detect_idioms(block)
                                  : std::vector<IdiomMatch>{};
    u32 next_idiom = 0;

    // Tier 1 (ADR-0002) lowers the whole body instead of the stencil loop.
    // The decision was taken at Seam A, before the prologue; by here it is
    // final, and the loop below is skipped in its entirety rather than
    // consulted per instruction.
    if (m_ir_emit_active) ir_emit_block(block);

    for (u32 i = 0; !m_ir_emit_active && i < block.instruction_count; ++i) {
        // Check if this instruction starts a fused idiom
        if (next_idiom < idioms.size() &&
            i == idioms[next_idiom].start_idx) {
            // SseMemcpy compiles as native MOVDQU (XMM + memory). A C++
            // helper BLR lost to that path on the warm-loop scoreboard.
            ++next_idiom;
        }

        // Delegate stencils bake this address (see m_mixed_insns).
        const auto& instr = m_mixed_insns != nullptr ? m_mixed_insns[i]
                                                     : block.instructions[i];
        u64 next_rip = rip + instr.length;
        const bool ends_block = i == block.instruction_count - 1;
        const bool is_last = ends_block && !m_mixed_open_end;
        bool forward_join = false;
        bool homogeneous_forward_join = false;
        compile_bind_instruction_joins(rip, joins, forward_join,
                                       homogeneous_forward_join);
        const bool recorded_insn = m_insn_pos_count < kMaxInsnArmPos;
        const u32 recorded_index = m_insn_pos_count;
        m_current_site = recorded_insn ? recorded_index : ~0u;
        if (recorded_insn) {
            m_insn_rips[m_insn_pos_count] = rip;
            m_insn_arm_pos[m_insn_pos_count] =
                static_cast<u32>(m_code_buf.size());
            ++m_insn_pos_count;
        }
        if (forward_join) m_native_ud2_linear_unreachable = false;

        compile_prepare_instruction_state(block, i, rip, ends_block);
        stack_window_begin_instruction(instr, i);
        field_begin_instruction(m_mixed_insns != nullptr ? m_mixed_insns
                                                         : block.instructions.data(),
                                i, block.instruction_count);

        if (trace_ops) trace_block_instruction(block, i, rip, instr);

        m_vregs_clobbered = false;
        m_xmm_cache_aware = false;
        m_last_ea_stack = false;
        m_vec_nontemporal = instr.opcode == Opcode::MOVNTPS_M128_XMM ||
                            instr.opcode == Opcode::MOVNTPD_M128_XMM ||
                            instr.opcode == Opcode::MOVNTDQ_M128_XMM;
        m_vec_store_splits = !instr.prefixes.vex && !instr.prefixes.evex &&
                             (instr.opcode == Opcode::MOVUPS_XMMM128_XMM ||
                              instr.opcode == Opcode::MOVUPD_XMMM128_XMM ||
                              instr.opcode == Opcode::MOVDQU_XMMM128_XMM);
        if (recorded_insn) {
            m_insn_xmm_in[recorded_index] = m_xmm_cache;
        } else {
            // No fault site to carry a restore map: no dead store may span it.
            m_xmm_dse_site_overflow = true;
            m_xmm_wt_pending = 0;
        }
        const usize insn_start = m_code_buf.size();
        const u16 xmm_in = m_xmm_cache;
        const bool instruction_compiled =
            compile_instruction(instr, rip, next_rip, is_last);
        if (instruction_compiled) xmm_cache_adopt_instruction(instr, insn_start, xmm_in);
        xmm_cache_note_instruction(instr);
        if (!instruction_compiled && m_mixed_active) {
            m_mixed_failed = true;
            return std::nullopt;
        }
        if (!instruction_compiled) {
            // The interpreter runs this instruction from CpuState next; an
            // elided record there would be stale for it.
            note_lazy_record_read(1);
            if (recorded_insn) {
                --m_insn_pos_count;
            }
            VITREO_TRACE("[jit] Block 0x%08x: can't compile opcode %u at insn %u\n",
                         static_cast<unsigned>(block.start_addr),
                         static_cast<unsigned>(instr.opcode), i);
            if (i == 0 && segment == nullptr) {
                return nullptr;
            }
            if (!m_forward_jcc_fixups.empty()) {
                return nullptr;
            }
            u32 ji_off = jit_iters_offset();
            emit(arm64::str_w_uoff(REG_LOOP_CTR, REG_CPU_STATE,
                                    ji_off >> 2));
            emit_update_rip(rip);
            emit_exit_reason(JitExitReason::EpilogueUncompilable);  // DIAGNOSTIC
            emit_epilogue(JitExecResult::Continue);
            all_compiled = false;
            lowered_insn_count = i;  // compile-record bookkeeping only
            break;
        }
        if (recorded_insn) {
            m_insn_arm_end[recorded_index] =
                static_cast<u32>(m_code_buf.size());
        }
        // We skipped recording this producer's lazy flags, so no fused carry
        // claim from it is valid for a following ADC/SBB in this block.
        if (m_omit_lazy_current) {
            m_flags.pending_carry_source = CarrySource::Unknown;
        }

        rip = next_rip;
    }
    return std::nullopt;
}

JitCompiler::CompileStep JitCompiler::compile_emit_mixed_body(
    CompileAttempt& a, const BasicBlock& block) {
    // One host FP environment install covers every segment unless the trace
    // mixes classes or loads a control word; then each segment does its own.
    emit_block_fp_rounding_prologue(block);
    bool fp_installed = m_fp_class_installed == FpRoundingClass::Sse;
    for (u32 i = 0; i < block.instruction_count; ++i) {
        fp_installed = fp_installed && !writes_fp_control_word(block.instructions[i].opcode);
    }
    // One test at the trace's entry stands for every tier-1 MIN/MAX: a trace
    // that writes MXCSR keeps them in tier 0 (mixed_try_tier1).
    if (std::any_of(m_mixed_segs.begin(), m_mixed_segs.end(),
                    [](const MixedSegment& seg) {
                        return seg.tier1 && ir_block_has_minmax(seg.ir);
                    })) {
        emit_ir_minmax_mask_guard(block);
    }
    m_body_start_pos = static_cast<u32>(m_code_buf.size());
    if (m_trace_part == 0) {
        m_insn_pos_count = 0;
        m_stencil_flag_recovery.clear();
        a.lowered_insn_count = block.instruction_count;
    }
    for (u32 k = 0; k < m_mixed_segs.size(); ++k) {
        MixedSegment& seg = m_mixed_segs[k];
        m_mixed_index = k;
        m_mixed_open_end = k + 1 < m_mixed_segs.size();
        m_mixed_insns = block.instructions.data() + seg.first;
        m_trace_landings.push_back({seg.view.start_addr,
                                    static_cast<u32>(m_code_buf.size()),
                                    m_trace_part, false, seg.flags_dead});
        m_ir_emit_active = seg.tier1;
        mixed_begin_segment(seg, fp_installed);
        if (!fp_installed) emit_block_fp_rounding_prologue(seg.view);
        CompileFlagJoins joins;
        compile_scan_flag_joins(seg.view, joins);
        if (CompileStep done = compile_emit_body(a, joins, &seg.view)) return done;
        if (m_mixed_failed || !m_forward_jcc_fixups.empty()) {
            m_retry_no_mixed = true;
            return nullptr;
        }
    }
    m_mixed_open_end = false;
    m_mixed_insns = nullptr;
    m_ir_emit_active = true;
    return std::nullopt;
}

void JitCompiler::compile_flush_block_tails(const BasicBlock& block) {
    attr_set(EmitAttribution::Other);
    // Deferred items of the block's own instructions read the block start.
    m_block_start_addr = block.start_addr;
    // VITREO_JIT_CALL_CONT_INLINE stubs: in the hot part, so a fail-closed
    // continuation's B always reaches its ordinary continuation.
    emit_flush_cont_stubs();

    // Linked-tail stubs first, adjacent to the body: every block exit that is
    // not direct-linked runs one, so it belongs in the body's last cache line
    // and not past the cold memory stubs. The cold Jcc stubs below may add
    // tails; the second flush places any stub only they use. Shared continue
    // exits last: every stub above ends in one. A block laid out for split
    // placement also flushes the continue exits its hot exits use before
    // the cold region -- every non-hop exit runs one, so they are hot code --
    // and the final flush only adds a variant the cold region alone needs.
    emit_flush_cont_tail_stubs();
    if (split_cold_for_block(block.is_64bit)) {
        // Mid-block Jcc taken exits are warm, not cold: x64 traces absorb
        // forward Jccs, so every taken one runs its exit stub (direct-link
        // slot, then B to the target). They go with the hot part, and the
        // tails and continue exits they add with them.
        emit_flush_mid_jcc_exits();
        emit_flush_cont_tail_stubs();
        emit_flush_api_call_exit_stubs();
        emit_flush_continue_exit_stubs();
    }
    attr_credit();
    m_hot_end_pos = static_cast<u32>(m_code_buf.size());
    emit_flush_cold_jcc_exits();
    emit_flush_cold_ic_rests();
    emit_flush_cont_tail_stubs();
    // Before the continue exits: the in-chain API-call exit ends in one.
    // Its call part is cold: only an in-chain export runs it.
    emit_flush_api_call_exit_stubs();
    emit_flush_api_call_exit_cold();
    emit_flush_continue_exit_stubs();
    m_elided_live_current = false;
}

JitCompiler::CompileStep JitCompiler::compile_elided_read_retry(
    const BasicBlock& block) {
    if (m_elided_record_read) {
        static std::atomic<u32> reported{0};
        if (!m_force_no_omit) {
            // Some emitted code reads a lazy record that liveness elided: the
            // analysis crossed a reader it assumed would fuse from host NZCV.
            // Discard this attempt before anything is published.
            if (reported.fetch_add(1, std::memory_order_relaxed) < 8) {
                const u32 at = m_elided_read_insn;
                const u32 pub = m_elided_read_owner - 1;
                std::fprintf(stderr,
                    "[jit] block 0x%llx reads an elided flag record (%s at "
                    "insn %u %s, publisher insn %u %s); recompiling without "
                    "crossing SETcc/CMOVcc\n",
                    static_cast<unsigned long long>(block.start_addr),
                    m_elided_read_kind ? "truncation" : "record read", at,
                    at < block.instruction_count
                        ? opcode_name(block.instructions[at].opcode) : "?",
                    pub,
                    pub < block.instruction_count
                        ? opcode_name(block.instructions[pub].opcode) : "?");
            }
            m_retry_no_omit = true;
            return nullptr;
        }
        // The analysis that never crosses a reader still elided a record
        // this code reads: a liveness/lowering disagreement to fix. This
        // code would read a stale record, so it is discarded too, and the
        // block is compiled once more publishing every record.
        if (reported.fetch_add(1, std::memory_order_relaxed) < 8) {
            const u32 at = m_elided_read_insn;
            const u32 pub = m_elided_read_owner - 1;
            std::fprintf(stderr,
                "[jit] WARNING: block 0x%llx reads an elided flag record "
                "with reader crossing off (%s at insn %u %s, publisher insn "
                "%u %s); recompiling with no record elided\n",
                static_cast<unsigned long long>(block.start_addr),
                m_elided_read_kind ? "truncation" : "record read", at,
                at < block.instruction_count
                    ? opcode_name(block.instructions[at].opcode) : "?",
                pub,
                pub < block.instruction_count
                    ? opcode_name(block.instructions[pub].opcode) : "?");
        }
        m_retry_no_elide = true;
        return nullptr;
    }
    return std::nullopt;
}

CompiledBlock* JitCompiler::compile_finish_block(CompileAttempt& a,
                                                 const CompileStoreProbe& ts) {
    const BasicBlock& block = a.block;
    CompileWindowTimer& compile_timer = a.compile_timer;
    const JitCompileMemo::CompiledKey& compiled_key = a.compiled_key;
    const bool have_compiled_key = a.have_compiled_key;
    const u32 hot_dump_variant = a.hot_dump_variant;
    // VITREO_JIT_IND_IC_COLD: a path that skipped compile_flush_block_tails
    // must not leave deferred inline-cache rests unemitted.
    if (!m_cold_ic_rests.empty()) emit_flush_cold_ic_rests();
    const u32 lowered_insn_count = a.lowered_insn_count;
    const bool ts_candidate = ts.candidate;
    const bool ts_verify = ts.verify;
    const bool ts_found = ts.found;
    const StoredKey& ts_key = ts.key;
    const u8* const ts_code = ts.code;
    if (m_code_buf.empty()) {
        return nullptr;
    }
    // Too long for its stack window's entry test: compile() makes it again
    // with one that reaches further. An image declines the block (below).
    if (m_retry_far_window && !image_emit_thread()) return nullptr;

    // ---- VITREO_JIT_STATS / VITREO_JIT_DISASM ----
    // Placed after the cold-stub flush so total_arm covers the whole block.
    // The words are captured before finalize_code() (which may relocate them
    // for split placement) but RECORDED only once it succeeds: a block it
    // declines -- a branch that cannot reach, an arena refusal -- never ran
    // and must not count. Purely observational: nothing here emits, patches
    // or reorders code.
    std::vector<u32> stats_words;
    if (stats::enabled()) stats_words = m_code_buf;
    attr_credit();
    const usize attr_words = m_code_buf.size();
    const u32 attr_hot_end = m_hot_end_pos;
    // ----------------------------------------------

    bool ts_capture = false;
    bool ts_rewritten = false;
    if (ts_candidate) {
        if (m_has_predecoded_delegate) {
            tstats::note(tstats::Event::SkipDelegate);
        } else if (m_ts_unrelocatable) {
            tstats::note(tstats::Event::SkipUnrelocatable);
        } else if (!m_pins_live) {
            tstats::note(tstats::Event::SkipPinless);
        } else if (ts_passing_tier0(ts_key)) {
            tstats::note(tstats::Event::SkipTier0);
        } else {
            ts_capture = true;
        }
        if (ts_capture || ts_verify) {
            capture_emission(block, m_ts_fresh);
            if (!ts_capture_parts(ts_key, m_ts_fresh)) {
                if (ts_capture) tstats::note(tstats::Event::SkipNotImage);
                ts_capture = false;
            } else if (!ts_code_as_compiled(ts_key, ts_code, block)) {
                tstats::note(tstats::Event::SkipRewritten);
                ts_rewritten = true;
                ts_capture = false;
            }
        }
        // Another set of functions in the trace is another translation, not a
        // wrong one; so is one of bytes the program has replaced since.
        if (ts_verify && !ts_rewritten && stored_parts_match(m_ts_fresh, m_ts_record)) {
            const char* difference = stored_emission_difference(m_ts_fresh, m_ts_record);
            const bool match = ts_capture && difference == nullptr;
            TranslationStore::note_verification(ts_key, match);
            if (!match) {
                // Only inspect the mismatch after disabling adoption. Keep guest
                // bytes and host addresses out of the diagnostic.
                const auto& fresh = m_ts_fresh.words;
                const auto& stored = m_ts_record.words;
                usize i = 0;
                while (i < fresh.size() && i < stored.size() && fresh[i] == stored[i]) ++i;
                std::fprintf(stderr,
                             "[tstore] block=0x%llx field=%s ir=0x%x key_flags=0x%x "
                             "common_words=%zu fresh=%zu stored=%zu delegate=%d "
                             "unrelocatable=%d pinned=%d continuations=%zu\n",
                             static_cast<unsigned long long>(ts_key.start_addr),
                             difference ? difference : "eligibility", ts_key.ir_policy,
                             static_cast<unsigned>(ts_key.flags), i, fresh.size(), stored.size(),
                             int(m_has_predecoded_delegate), int(m_ts_unrelocatable),
                             int(m_pins_live), m_inline_conts.size());
            }
        }
    }

    if (image_emit_thread()) {
        // DIAGNOSTIC: attribute image emissions too (the hot-block census
        // reads them); the words are final here, the hot end is logical.
        if (m_attr_on) {
            attr_credit();
            m_attr_tags.resize(m_code_buf.size(), EmitAttribution::Other);
            attr_commit();
        }
        // Image emission ends here: nothing is placed, published or stored.
        // The words are shareable only when nothing in them is per-process:
        // no host immediate, no decoded array baked into stencils, a live
        // pin layout, no lazy slot (patched in place), and no
        // counter site bound to this process. Image mode counts nothing, so
        // the binders turn every tier / residency counter site into its
        // fixed branch-over form, the same in every process.
        bind_cold_counters(block.start_addr);
        bind_tier_counter(block.start_addr);
        // cont_plan_segments() never plans inline continuations on the
        // image thread: image code cannot be failed closed.
        assert(m_inline_conts.empty());
        capture_emission(block, m_image_capture);
        m_image_captured = true;
        m_image_decline = m_has_predecoded_delegate ? 1u
                        : m_ts_unrelocatable        ? 2u
                        : !m_pins_live              ? 3u
                        : !m_ts_relocs.empty()      ? 4u
                        : !m_cold_lazy_sites.empty() ? 5u
                        : std::find(m_code_buf.begin(), m_code_buf.end(),
                                    kTsoPatchMarker) != m_code_buf.end() ? 6u
                        : m_branch_reach_exceeded || m_retry_far_window ? 7u
                                                    : 0u;
        m_image_shareable = m_image_decline == 0;
        return nullptr;
    }

    CompiledBlock* compiled = finalize_code(
        block, have_compiled_key ? &compiled_key : nullptr);
    if (compiled != nullptr && ts_candidate) {
        // A record that was found but not adoptable here stays; storing the
        // same block again would only grow the store.
        if (ts_capture && !ts_verify && !ts_found) {
            TranslationStore::offer(ts_key, ts_code, m_ts_fresh);
        }
        TranslationStore::mark_seen(block.start_addr);
        m_ts_outcome = ts_verify ? TranslationOutcome::StoreVerified : TranslationOutcome::Fresh;
    } else if (compiled != nullptr) {
        m_ts_outcome = TranslationOutcome::Fresh;
    }
    if (compiled != nullptr) note_tier1_compile();
    if (compiled != nullptr && stats::enabled()) {
        stats::record_block(static_cast<u64>(block.start_addr),
                            block.byte_length, block.is_64bit,
                            static_cast<u32>(stats_words.size()),
                            m_stats_insns.data(),
                            static_cast<u32>(m_stats_insns.size()));
        if (stats::disasm_enabled()) {
            // host_ptr() may fail for a block spanning a mapping edge; the
            // dump then simply omits the x86 bytes.
            const Byte* guest_bytes =
                m_memory.fetch_ptr(block.start_addr, block.byte_length);
            stats::maybe_dump_block(
                static_cast<u64>(block.start_addr), block.byte_length,
                block.is_64bit, stats_words.data(),
                static_cast<u32>(stats_words.size()), m_stats_insns.data(),
                static_cast<u32>(m_stats_insns.size()),
                reinterpret_cast<const u8*>(guest_bytes));
        }
    }
    if (compiled != nullptr && m_attr_on) {
        m_attr_tags.resize(attr_words, EmitAttribution::Other);
        m_hot_end_pos = attr_hot_end;
        attr_commit();
    }
    if (compiled != nullptr) {
        compiled->native_insns = m_block_native_insns;
        compiled->terminal_opcode = m_block_terminal_opcode;
        compiled->hot_dump_variant = hot_dump_variant;
        if (m_has_predecoded_delegate) {
            compiled->decoded_owner =
                std::make_shared<BasicBlock>(std::move(block));
        }
        compile_timer.success = true;
        compile_timer.native_bytes = compiled->code_size;
        // Compile-record bookkeeping only: report the instructions actually
        // lowered into this buffer, not the decoded count. See
        // `lowered_insn_count` above.
        compile_timer.guest_insns = lowered_insn_count;
    }
    return compiled;
}

CompiledBlock* JitCompiler::compile_attempt(const BasicBlock& source_block,
                                            std::optional<u64> source_hash) {
    m_compile_deferred = false;
    m_emit_has_hash = false;
    m_branch_reach_exceeded = false;
    // TEST-ONLY knobs; no guest run sets them. FATAL turns every branch-reach
    // decline into an abort (the CPU test binary sets it, so CI cannot miss
    // one); WORDS caps every deferred branch's reach so a test can provoke the
    // decline in an ordinary block. Cached: libc getenv takes a process-wide
    // lock, and every compiling thread passes here.
    {
        if (!g_reach_knobs_loaded.load(std::memory_order_acquire)) {
            reload_branch_reach_test_knobs_for_test();
        }
        m_test_reach_fatal = g_reach_knob_fatal.load(std::memory_order_relaxed);
        m_test_reach_words = g_reach_knob_words.load(std::memory_order_relaxed);
    }
    // A full arena slot fails at JitCodeArena::alloc() *after* the whole block has been
    // emitted, and a deferred compile is deliberately not recorded as a failure
    // so that a rollover does not permanently demote everything hot at that
    // instant. Together that means a block whose allocation cannot succeed is
    // re-emitted and thrown away on every single execution -- strictly worse
    // than interpreting it. Bail out before doing any of that work, and keep
    // asking for the rollover that would make room (the request is throttled by
    // its own backoff, so this is cheap even when reclamation never succeeds).
    if (!JitCodeArena::has_room(m_arena)) {
        // has_room() already tried to take a chunk and, failing that,
        // asked for the gate fallback when appropriate.
        m_compile_deferred = true;
        return nullptr;
    }
    // A block with no instructions cannot represent any guest code, so there
    // is nothing to emit and -- more importantly -- nothing to emit a terminal
    // branch for: compiling one produces a bare prologue whose execution runs
    // off the end into unwritten arena and kills the host with SIGILL.
    // A 64-bit title does this live: a guest thread calls through a null
    // function pointer, and the rip=0 block that reaches this point is a
    // zeroed husk (0 instructions, 0 bytes). Refusing it permanently, rather
    // than deferring it, routes the dispatcher to the interpreter, which
    // raises the access violation the guest's own exception handling expects.
    if (source_block.instruction_count == 0) {
        return nullptr;
    }
    // `source_block` is a REFERENCE into this thread's BlockCache. Anything
    // that synchronously re-enters guest execution during this compile shares
    // that cache and can replace or evict the entry, dangling the reference:
    // a guest callback (cli::run_guest_callback) does exactly that, on any
    // thread.
    //
    // Measured: SIGSEGV in compute_omit_lazy_flags reading block.instructions,
    // under JitCompiler::compile <- run_guest_callback, when a launcher UI
    // callback ran mid-compile. flag_liveness, idiom_detector and the emit
    // loops all index by instruction_count and trust the array behind it.
    //
    // Copying unconditionally is cheap and is what makes this safe: BasicBlock
    // is POD fields plus a shared_ptr to the decoded array, so this is a
    // refcount bump -- NOT a clone of the instructions -- and that reference
    // keeps the array alive even if the cache entry disappears underneath us.
    // (The old "a cold compile storm must not clone every decoded block"
    // reasoning predates DecodedInsns holding the array by shared_ptr.)
    const BasicBlock stable_block = source_block;
    const BasicBlock& block = stable_block;
    CompileWindowTimer compile_timer(block);
    compile_timer.drop_if_failed = m_store_only;

    // Reclamation cannot overwrite arena bytes while a compile is reusing a
    // memo record or publishing a newly emitted block.
    JitCodeArena::ArenaReadLease arena_lease;
    if (!arena_lease) {
        // The arena gate is closed for an imminent slot rollover. Nothing is
        // wrong with this block; it simply cannot be emitted this instant.
        m_compile_deferred = true;
        return nullptr;
    }

    // Rate-limit: a slideshow cold-compile can emit thousands of these into
    // a multi-hundred-MiB VITREO_TRACE log and dominate wall-clock time on
    // the UI thread.
    {
        static std::atomic<u32> s_compile_trace{0};
        const u32 n = s_compile_trace.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n <= 8u || (n & 0xFFu) == 0u) {
            VITREO_TRACE("[jit] compile block 0x%08x (insns=%u bytes=%u) (#%u)\n",
                         static_cast<unsigned>(block.start_addr),
                         static_cast<unsigned>(block.instruction_count),
                         static_cast<unsigned>(block.byte_length),
                         n);
        }
    }

    // Hash the block's current code bytes once, up front for the process-wide
    // compile memo further down. Walk the guest mapping in place: a cold
    // compile storm must not heap-allocate a second copy of every block.
    CompileAttempt a{
        block, compile_timer, select_pin_layout(block),
        // Image emission shares nothing with this process's memo, claims or
        // store: its words differ (eager cold paths, no counters) under the
        // same identity, and a store record of them would fail verification.
        !image_emit_thread() &&
            JitCompileMemo::s_compiled_memo_enabled.load(std::memory_order_acquire)};
    const SelectedPinLayout& selected_pins = a.selected_pins;
    const bool memo_on = a.memo_on;
    if (source_hash) {
        if (!snapshot_still_matches(m_memory, block, *source_hash)) {
            m_compile_source_changed = true;
            return nullptr;
        }
        a.code_hash = m_emit_code_hash = *source_hash;
        a.have_hash = m_emit_has_hash = true;
    } else {
        compile_hash_block(a);
    }
    const u64 code_hash = a.code_hash;
    const bool have_hash = a.have_hash;
    struct InvalStatsCompileTimer {
        int cls{-1};
        u64 start{0};
        u32 outcome{inval_stats::kOtherExit};
        ~InvalStatsCompileTimer() {
            if (cls >= 0)
                inval_stats::note_compile_done(cls, inval_stats::now_ns() - start, outcome);
        }
    } inval_stats_timer;
    // A store-only attempt (compile_stored) that misses is followed by the
    // decoded compile of the same block: count only that one.
    if (inval_stats::g_enabled && have_hash && !m_store_only) {
        inval_stats_timer.cls = inval_stats::note_compile(block.start_addr, code_hash);
        inval_stats_timer.start = inval_stats::now_ns();
    }
    select_ir_tier(block, code_hash, have_hash);
    if (m_tier_counted && memo_on) {
        ts_adopt_tier_decision(block, code_hash, selected_pins.pins_live,
                               selected_pins.id);
    }
    select_cold_residency(block.start_addr, code_hash, have_hash, block.is_64bit);
    // A mixed-page take deferred by cold_mixed_take_defers is honoured by
    // the first compile that is not a counted tier 0.
    m_cold_eager_variant =
        cold_lazy_enabled() &&
        (cold_eager_requested(block.start_addr, block.byte_length) ||
         (!(m_tier_stencil && m_tier_counted) &&
          cold_mixed_requested(block.start_addr, block.byte_length)));

    // The image builder captures words without installing executable
    // blocks. Counting each emission as a rewrite both demotes unchanged
    // bytes on rebuild and scans the builder's entire history on unrelated
    // releases. Only runtime compiles participate in churn accounting.
    if (!image_emit_thread()) {
        if (CompileStep done = compile_churn_gate(a)) return *done;
    }

    if (CompileStep done = compile_skip_gate(block)) return *done;

    // Stage A2: process-wide compile memo.  If another thread (or this
    // thread on a previous block-cache eviction) already compiled this
    // guest VA, reuse the existing arena code without re-decoding or
    // re-emitting ARM64.  The arena is immutable RX, so sharing the
    // pointer across threads is safe.  Reuses the byte hash computed above.
    compile_build_memo_key(a);
    const bool have_compiled_key = a.have_compiled_key;
    if (have_compiled_key && memo_stats_enabled()) {
        memo_stats_arm_atexit();
    }
    if (auto* reused = compile_adopt_memo(a)) {
        inval_stats_timer.outcome = inval_stats::kMemoAdopt;
        return reused;
    }

    std::optional<JitCompileMemo::CompilationClaim> claim;
    if (CompileStep done = compile_coalesce_claim(a, claim)) return *done;

    std::lock_guard<std::mutex> lock(m_compile_mutex);

    CompileStoreProbe ts;
    // A prediction warms this process's memo only. Persisting predictions
    // would train the translation store on code the guest may never reach.
    if (CompileStep done = compile_probe_translation_store(a, ts, !source_hash)) {
        if (*done != nullptr) inval_stats_timer.outcome = inval_stats::kStoreHit;
        return *done;
    }
    // A store-only attempt never emits: the block it carries has no decode.
    // Nor may any compile emit from a block whose decoded array is not
    // there (every emitter indexes it by instruction_count).
    if (m_store_only) return nullptr;
    if (block.instructions.size() != block.instruction_count) {
        static std::atomic<u32> logged{0};
        if (logged.fetch_add(1, std::memory_order_relaxed) < 4) {
            std::fprintf(stderr,
                         "[jit] block 0x%llx reached emission without its decoded "
                         "array (%zu of %u instructions); not compiled\n",
                         static_cast<unsigned long long>(block.start_addr),
                         block.instructions.size(), block.instruction_count);
        }
        m_compile_deferred = true;
        return nullptr;
    }

    compile_reset_emit_state(a);
    CompileFlagJoins joins;
    compile_scan_flag_joins(block, joins);
    compile_adopt_pin_layout(selected_pins);
    ContPlanPages cont_pages{m_memory, {}};
    cont_plan_segments(block, cont_pages);
    cont_plan_tiers();
    if (CompileStep done = compile_tier1_seam(a)) return *done;
    const bool block_mixed = m_mixed_active;
    const bool block_tier1 = m_ir_emit_active;

    emit_block_entry_prologue();

    // Deliberately narrow block-entry proof: two or more native
    // MOV r{32,64},[rsp+disp] loads, with non-negative small displacements,
    // plus only flag-neutral register/immediate MOVs and true no-ops. The
    // explicit filler whitelist proves RSP is invariant, introduces neither
    // memory nor helpers, and keeps every guest access inside the interval.
    i32 stack_min = 0;
    i32 stack_max = 0;
    plan_stack_windows(block);
    begin_stack_window(0);
    // The proof names instructions by their index in the block, and a loop
    // back into a mixed-tier trace must not meet one. A process with the
    // direct view keeps to checks, as it does without stack windows and field
    // sites (jit_memory_emit_stack_window.cpp), also once it has given up.
    if (!m_mixed_active && !stack_window_possible() && !m_cfg.linear64_jit_view) {
        compile_stack_proofs(block, stack_min, stack_max);
        emit_stack_entry_proof_check(stack_min, stack_max);
    }

    note_block_origin(block);
    emit_block_entry_probes(block);
    emit_block_bulk_prefix(block);

    m_cont_want = !m_cont_segs.empty();
    inval_stats_timer.outcome =
        m_tier_stencil ? inval_stats::kEmitTier0 : inval_stats::kEmitTier1;
    if (CompileStep done = m_mixed_active ? compile_emit_mixed_body(a, block)
                                          : compile_emit_body(a, joins)) {
        return *done;
    }

    if (!m_forward_jcc_fixups.empty()) {
        return nullptr;
    }
    // VITREO_JIT_CALL_CONT_INLINE: each segment starts at the word after the
    // BL that returns into it.
    while (m_cont_pending) {
        m_cont_pending = false;
        m_cont_retry_limit = m_cont_seg_next;
        if (m_code_buf.size() != m_cont_bl_end ||
            m_cont_seg_next >= m_cont_segs.size()) {
            m_retry_no_cont = true;
            return nullptr;
        }
        std::vector<MixedSegment>& tiers = m_cont_tiers[m_cont_seg_next];
        const BasicBlock& seg = m_cont_segs[m_cont_seg_next++];
        InlineCont ic;
        ic.first_word = m_code_buf.size();
        ic.lo = seg.start_addr;
        ic.hi = seg.start_addr + seg.byte_length;
        ic.call_seg_start = m_block_start_addr;
        ic.edge = m_cont_pending_edge;
        ic.hop_cap = m_cont_pending_hop_cap;
        m_inline_conts.push_back(ic);
        const bool delegate_before = m_has_predecoded_delegate;
        m_trace_part = m_cont_seg_next;
        m_trace_landings.push_back({seg.start_addr,
                                    static_cast<u32>(ic.first_word),
                                    m_trace_part, true,
                                    flags_dead_from(seg, 0)});
        cont_begin_segment(seg, /*stencils=*/tiers.empty());
        m_cont_want = m_cont_seg_next < m_cont_segs.size();
        m_mixed_active = !tiers.empty();
        begin_stack_window(m_cont_seg_next);
        if (m_mixed_active) {
            m_mixed_segs.swap(tiers);
            if (CompileStep done = compile_emit_mixed_body(a, seg)) {
                m_retry_no_mixed = false;
                m_retry_no_cont = true;
                return *done;
            }
            m_mixed_segs.swap(tiers);
        } else {
            m_ir_emit_active = false;
            CompileFlagJoins seg_joins;
            compile_scan_flag_joins(seg, seg_joins);
            if (CompileStep done = compile_emit_body(a, seg_joins, &seg)) {
                m_retry_no_cont = true;
                return *done;
            }
        }
        if (!m_forward_jcc_fixups.empty()) {
            m_retry_no_cont = true;
            return nullptr;
        }
        if (!delegate_before && m_has_predecoded_delegate) {
            // Its stencils would point into a decoded array nothing keeps.
            m_retry_no_cont = true;
            return nullptr;
        }
        if (m_code_buf.size() == m_inline_conts.back().first_word) {
            m_retry_no_cont = true;
            return nullptr;
        }
    }
    m_cont_want = false;
    m_in_cont_segment = false;
    m_mixed_active = block_mixed;
    m_ir_emit_active = block_tier1;
    trace_flush_side_exits();
    compile_flush_block_tails(block);
    if (CompileStep done = compile_elided_read_retry(block)) return *done;

    return compile_finish_block(a, ts);
}

void JitCompiler::emit_span_proof_lease(bool enter) {
    // The first part of a trace takes it, and any part may hold it where the
    // trace ends: a side exit of the first part is emitted after the last.
    if (enter) m_span_lease_in_trace = true;
    if (!m_span_lease_in_trace) return;
    using namespace arm64;
    // GuestMemory::try_enter_linear_proof_lease / exit_linear_proof_lease,
    // inlined. A host call is not usable here: it clobbers X0-X18, NZCV, X30
    // and the caller-saved vector file, and a linked tail still needs X0 (the
    // guest target), NZCV, the pins, and XMM. execute() publishes this
    // thread's shard counter and the writer word in JitContext, so the
    // lease is one LDR + LDADDAL either way (it used to hash TPIDRRO_EL0
    // inline: ~13 words on every entry and exit), and execute()'s own drop
    // meets the same counter.
    constexpr u32 kFlag = static_cast<u32>(offsetof(JitContext, linear_proof_lease_held));
    constexpr u32 kShard = static_cast<u32>(offsetof(JitContext, linear_proof_shard));
    constexpr u32 kWriter = static_cast<u32>(offsetof(JitContext, linear_proof_writer));
    constexpr u8 kScratch = 16;
    constexpr u8 kTmp = 17;

    emit(ldr_w_uoff(kTmp, REG_JIT_CTX, kFlag >> 2));
    const usize held_br = m_code_buf.size();
    emit(0);
    if (!enter) {
        emit(str_w_uoff(31, REG_JIT_CTX, kFlag >> 2));
        emit(ldr_x_uoff(kScratch, REG_JIT_CTX, kShard >> 3));
        emit(movn_x(kTmp, 0, 0));
        emit(lse_al(LseOp::Add, 3, kTmp, kTmp, kScratch));
        const usize skip = m_code_buf.size();
        m_code_buf[held_br] = cbz_w(kTmp, static_cast<i64>(skip - held_br) * 4);
        return;
    }
    emit(ldr_x_uoff(kScratch, REG_JIT_CTX, kShard >> 3));
    emit(movz_x(kTmp, 1, 0));
    emit(lse_al(LseOp::Add, 3, kTmp, kTmp, kScratch));
    emit(ldr_x_uoff(kTmp, REG_JIT_CTX, kWriter >> 3));
    emit(ldar_w(kTmp, kTmp));
    const usize ok_br = m_code_buf.size();
    emit(0);
    // A writer is revoking proofs: drop the lease and leave before the body.
    // As with the range/mixed-page entry deopt, no guest instruction ran.
    // A linked predecessor need not have published this block's RIP.
    const auto bail = [this](const std::array<u8, 16>& pins) {
        const std::array<u8, 16> saved = pin_arm_map();
        set_pin_arm_map(pins);
        emit(movn_x(kTmp, 0, 0));
        emit(lse_al(LseOp::Add, 3, kTmp, kTmp, kScratch));
        emit(str_w_uoff(31, REG_CPU_STATE, jit_iters_offset() >> 2));
        emit_update_rip(m_block_start_addr);
        emit_epilogue(JitExecResult::Unsupported);
        set_pin_arm_map(saved);
    };
    if (switches::core_jit::jit_lease_bail_cold.read_now() && cold_arm_deferrable()) {
        // Never taken unless a writer is mid-change: a cold arm with the
        // block-entry pin map, since the body may rename pins before the
        // flush.
        std::vector<ColdArmEntry> entries;
        entries.push_back({ok_br, [this, ok_br](i32 disp) {
            const usize to = ok_br + static_cast<usize>(disp / 4);
            return cbnz_w(kTmp, cold_branch_disp(ok_br, to, 19, "proof lease writer"));
        }});
        defer_cold_arm(std::move(entries),
                       [bail, pins = pin_arm_map()]() { bail(pins); },
                       /*semantic_helper=*/false, /*calls_helper=*/false,
                       /*resumes=*/false);
    } else {
        bail(pin_arm_map());
        const usize mark = m_code_buf.size();
        m_code_buf[ok_br] = cbz_w(kTmp, static_cast<i64>(mark - ok_br) * 4);
    }
    emit(movz_x(kTmp, 1, 0));
    emit(str_w_uoff(kTmp, REG_JIT_CTX, kFlag >> 2));
    const usize done = m_code_buf.size();
    m_code_buf[held_br] = cbnz_w(kTmp, static_cast<i64>(done - held_br) * 4);
}

} // namespace vitreo::cpu::jit
