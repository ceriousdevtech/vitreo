// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file jit_execute.cpp
/// @brief Dispatcher entry: JitCompiler::execute
///
/// Split out of jit_compiler.cpp by pure code motion; see that file for
/// the JIT register convention.

#include "jit_crash_breadcrumbs.hpp"

#include "jit_compiler.hpp"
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
#include "linear_fault.hpp"
#include "hot_block_dump.hpp"
#include "../../memory/jit_region_registry.hpp"
#include "core/cpu/lock_prefix.hpp"
#include "core/cpu/seh/seh32.hpp"
#include "../../memory/mem_watch.hpp"
#include "core/memory/write_watch_traps.hpp"
#include "core/math/host_fenv.hpp"
#include "core/base/perf_window.hpp"
#include "core/cpu/decode/opcodes.hpp"  // inlinable perf_window_active_fast()
#include "core/cpu/jit/core_jit_switches.hpp"
#include <vitreo/diagnostics.hpp>

#include <array>
#include <atomic>
#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <sys/mman.h>
#include <pthread.h>
#include <unistd.h>
#include <libkern/OSCacheControl.h>
#include <malloc/malloc.h>
#include "jit_compile_internal.hpp"
#include "translation_image.hpp"

namespace vitreo::cpu::jit {

using namespace jit_detail;

// Per-thread tracking of the current JIT W^X state.  On Apple Silicon
// pthread_jit_write_protect_np() is a real syscall (manipulates per-thread
// APRR/MMU state) and is hot in profiles when called millions of times for
// short JIT blocks.  Skip redundant toggles when the requested state matches.
//
// New threads start with MAP_JIT pages executable (write-protected), so the
// initial cached state must be `false` (executable).  If we cached `true`
// here, the first finalize_code() call on a worker thread would skip the
// transition to writable and SIGBUS on memcpy into the arena.
constinit thread_local __attribute__((tls_model("initial-exec")))
    bool t_jit_writable = false;  // Default: executable (the macOS
                                  // per-thread default for MAP_JIT).

namespace {
u64 current_native_sp_floor() noexcept {
    pthread_t thread = pthread_self();
    const auto stack_high = reinterpret_cast<uintptr_t>(
        pthread_get_stackaddr_np(thread));
    const usize stack_size = pthread_get_stacksize_np(thread);
    if (stack_high == 0 || stack_size > stack_high) return kNativeCallNoFrames;

    // An upper bound on the chain's dispatcher frame: execute() pushes its
    // saved registers and the LR frame below this marker before entering.
    const u8 stack_marker = 0;
    const auto current_sp = reinterpret_cast<uintptr_t>(&stack_marker);
    return native_sp_floor_for_stack(
        current_sp, stack_high - stack_size, stack_high);
}

thread_local __attribute__((tls_model("initial-exec")))
    JitCompiler* t_execute_jit = nullptr;
}  // namespace

namespace {
/// Rebuild the lazy-flag record that a block elided under a recovery plan,
/// after a SOFTWARE raise out of it (see JitContext::raise_block_pc). The
/// descriptor names host registers; the raise exit's store_pins has written
/// each pinned guest register back, so the operand is read from the guest
/// register that host register pins. A descriptor naming an unpinned host
/// register cannot be published, so failing to find one leaves the state as
/// it is rather than guessing.
///
/// The raise exit has published W22 as `jit_iters`; @p loop_entry_hops is what a
/// looping block stored of it on entry (JitFlagRecovery::kLoopCarried).
void rebuild_flags_after_software_raise(uintptr_t block_pc, CpuState& cpu,
                                        u64 loop_entry_hops) {
    JitFaultMetadata md{};
    if (!jit_flag_recovery_for_guest_rip(block_pc, cpu.rip, md) ||
        !md.has_guest_rip) {
        return;
    }
    // An instruction that moved RSP before the access that raised (see
    // JitFlagRecovery::rsp_undo): store_pins published the moved RSP.
    if (md.flags.rsp_undo != 0) {
        if (cpu.is_64bit()) {
            cpu.gpr.set64(4, cpu.gpr.get64(4) +
                                 static_cast<u64>(static_cast<i64>(md.flags.rsp_undo)));
        } else {
            cpu.gpr.set32(4, cpu.gpr.get32(4) +
                                 static_cast<u32>(static_cast<i32>(md.flags.rsp_undo)));
        }
    }
    if (!md.flags.active()) return;
    const bool iterated = cpu.jit_iters != static_cast<u32>(loop_entry_hops);
    bool found = true;
    const auto guest_value = [&](u8 host) -> u64 {
        if (!JitFlagRecovery::names_register(host)) return 0;
        host = JitFlagRecovery::register_of(host);
        if (JitFlagRecovery::is_cpu_state_gpr(host)) {
            return cpu.gpr.get64(host - JitFlagRecovery::kCpuStateGpr);
        }
        for (u8 guest = 0; guest < 16; ++guest) {
            if (md.pins.host_reg[guest] == host) {
                return cpu.gpr.get64(guest);
            }
        }
        found = false;
        return 0;
    };
    (void)guest_value(md.flags.src_reg);
    (void)guest_value(md.flags.dst_reg);
    if ((md.flags.mode & JitFlagRecovery::kLoopCarried) != 0 &&
        (md.flags.mode & JitFlagRecovery::kModeMask) == JitFlagRecovery::MergeCf)
        (void)guest_value(jit_carried_record(md.flags).dst_reg);
    if (!found) return;
    (void)jit_recover_flag_record(md.flags, iterated, guest_value, cpu);
}
}  // namespace

// Called at entry to the scalar memory helpers, before they resolve the
// access. Emitted code trusts a slot only while protect_sequence_seen equals
// the live sequence, and only execute() used to advance it: after any
// map/commit/protect anywhere in the process, every scattered access of a
// linked chain missed its slot and came here until the chain next returned
// to the dispatcher -- for an x64 guest that is every access to a DLL loaded
// above the linear window. Draining here first, then resolving, keeps the
// seen sequence at or behind what the published slots reflect.
void jit_revalidate_memory_caches(JitContext* ctx) noexcept {
    // The running block belongs to this thread's compiler, which execute()
    // publishes in t_execute_jit for exactly as long as it runs.
    JitCompiler* const jit = t_execute_jit;
    if (jit == nullptr || ctx == nullptr || &jit->m_jit_ctx != ctx) return;
    if (jit->m_cfg.no_jitcache || ctx->cpu == nullptr) return;
    // 32-bit guest-base execution uses no slots and never drains (execute()).
    if (jit->m_memory.is_linear() && !ctx->cpu->is_64bit() &&
        jit->m_cfg.linear_jit) {
        return;
    }
    jit->revalidate_memory_caches();
}

// ============================================================================
// Execution
// ============================================================================

// Phases of execute(). It runs once per dispatcher entry, so every phase on
// the common path is forced inline; the rare ones (one-time thread binding,
// the no_jitcache debug mode, the perf-window accounting) stay out of line.

/// One-time capture of this thread's TLS slots on the compiler's first entry.
void JitCompiler::bind_execute_thread_state() {
    m_arena_tls = JitCodeArena::ArenaReadLease::thread_state();
    m_tls_execute_jit = &t_execute_jit;
    m_tls_last_block_pc = &last_jit_block_pc();
    m_tls_jit_writable = &t_jit_writable;
    m_tls_crash = &jit_crash_breadcrumbs;
}

/// Publish the chain-stable JitContext fields this entry runs under: CPU,
/// SSE environment key, L1, pin layout, link generation, predictor epoch.
[[gnu::always_inline]] void JitCompiler::publish_dispatch_context(
    CompiledBlock& block, CpuState& cpu) {
    // Recent-hit sample for chunk victim selection: one shared RMW per 64
    // dispatcher entries, never per hop.
    if ((++m_exec_sample & 63u) == 0) {
        JitCodeArena::note_chunk_hit(block.code, 64);
    }

    // Wire current CpuState into JitContext so slow-path helpers can
    // raise pending exceptions (e.g. STATUS_ACCESS_VIOLATION) on the
    // active CPU when guest code dereferences an unmapped address.
    // cpu / L1 are stable across a dispatch chain; rewriting them every
    // block dirties the line the linked tail loads. Restore L1 when SMC
    // nulls it. The hop budget needs no reset here: it counts in W22, which
    // the prologue sets to 1 on every entry.
    if (m_jit_ctx.cpu != &cpu) {
        m_jit_ctx.cpu = &cpu;
    }
    // The compiler may be executed on a different host thread from the one
    // that constructed it. Never bake a TLS address into shared native code.
    static const bool sse_environment_guard =
        switches::core_jit::jit_sse_env_guard.enabled();
    m_jit_ctx.installed_sse_environment = sse_environment_guard
        ? math::installed_sse_environment_key() : &kNoInstalledSseKey;
    m_jit_ctx.installed_x87_rounding = math::installed_x87_rounding();
    m_sse_dirty_binding = math::sse_dirty_binding();
    static const bool sse_at_dispatch =
        switches::core_jit::jit_sse_key_no_entry.enabled();
    if (sse_at_dispatch &&
        *math::installed_sse_environment_key() != u64{cpu.sse.mxcsr}) {
        math::apply_sse_rounding(cpu.sse.mxcsr);
    }
    // Never null: with no cache the probes read the always-empty table.
    void** const l1 = reinterpret_cast<void**>(
        m_block_cache ? m_block_cache->l1_base() : BlockCache::empty_l1());
    if (m_jit_ctx.block_cache_l1 != l1) {
        m_jit_ctx.block_cache_l1 = l1;
    }
    // Predictor host pointers and linked entries are valid only for the pin
    // ABI of the chain that created them. A dispatcher transition is the
    // canonical place to discard predictions before a different layout runs.
    if (m_jit_ctx.active_pin_layout != block.pin_layout) {
        invalidate_return_predictors();
        m_jit_ctx.active_pin_layout = block.pin_layout;
    }
    // A block left this thread's cache (eviction, invalidation, withdrawal):
    // L1 forgot it, so the predictors that hold host links outside L1 (the
    // indirect-target inline cache above all, which x64 RET and CALL/JMP r/m
    // tails read before L1) forget it too, before any native code runs.
    if (m_block_cache != nullptr) {
        const u64 drops = m_block_cache->predictor_drop_count();
        if (drops != m_seen_predictor_drops) {
            m_seen_predictor_drops = drops;
            invalidate_return_predictors();
        }
    }
    // Publish link generation and drop stale RSB host pointers after SMC /
    // arena reclaim (bump_link_generation). Prefer C++ clear over emitted
    // per-RET generation checks.
    // A guest code write no longer moves the link generation (it unlinks
    // only the edges into the rewritten bytes), but every thread's return
    // predictors still go: they follow s_predictor_epoch, which both advance.
    {
        const u32 gen = s_link_generation.load(std::memory_order_relaxed);
        m_jit_ctx.link_generation = gen;
        m_jit_ctx.image_link_token = timage::current_link_token();
        // This thread's span-proof lease shard (the compiler may run on
        // another thread than last time): emitted code adds to it directly.
        m_jit_ctx.linear_proof_shard = m_memory.linear_proof_lease_counter();
        m_jit_ctx.linear_proof_writer = m_memory.linear_proof_writer_word();
        const u32 epoch = s_predictor_epoch.load(std::memory_order_relaxed);
        if (m_jit_ctx.rsb_link_generation != epoch) {
            invalidate_return_predictors();
            m_jit_ctx.rsb_link_generation = epoch;
        }
    }
}

/// Publish this compiler as the thread's executing compiler and install its
/// LOCK reader slot; returns the compiler published before this entry.
[[gnu::always_inline]] JitCompiler* JitCompiler::install_execute_thread_hooks() {
    // Leave the compiler published across sequential execute() calls on this
    // thread. Re-writing the thread_local on every block was _tlv_get_addr
    // in the sample. Only swap when a nested compiler takes over.
    JitCompiler* const previous_execute_jit = *m_tls_execute_jit;
    if (previous_execute_jit != this) {
        *m_tls_execute_jit = this;
    }
    // The native LOCK fast path's reader slot is this thread's. JitCompiler is
    // thread-local, so the first execute() is on the thread that owns it.
    if (m_jit_ctx.lock_reader_active == nullptr) [[unlikely]] {
        m_jit_ctx.lock_reader_active =
            &lock_prefix_slot(g_lock_prefix_tls).active;
        m_jit_ctx.lock_prefix_writers = &lock_prefix_writers();
    }
    return previous_execute_jit;
}

/// Per-entry telemetry and fault/write attribution for `block`.
[[gnu::always_inline]] void JitCompiler::record_block_entry_telemetry(
    CompiledBlock& block, CpuState& cpu) {
    // Denominator for the delegate telemetry: instructions this block runs
    // natively. Counted per block entry, not per instruction, so the cost is
    // one relaxed atomic add per dispatch and only when telemetry is enabled.
    // Natively-linked hops to other blocks are not counted here -- see
    // jit_coverage.hpp for what the resulting figure does and does not cover.
    if (coverage::enabled()) {
        coverage::record_block_exec(block.native_insns, cpu.is_64bit());
    }

    // Execution weight for the emitted-ARM report. Same dispatcher-only blind
    // spot as the line above: natively-linked hops never come back here, so
    // these counts are a lower bound (jit_stats.hpp documents it).
    if (stats::enabled()) {
        stats::record_block_exec(static_cast<u64>(block.guest_addr));
    }

    // Attribute watched writes to the block that performed them. Only the
    // interpreter publishes a per-instruction RIP, so without this a write
    // done by JIT code is reported against whatever RIP was interpreted last
    // -- usually a thunk, thousands of instructions away. Block granularity is
    // enough to name the guest function.
    if (mem_watch_enabled()) mem_watch_cur_rip() = block.guest_addr;

    // Same attribution problem, but for faults rather than writes: when compiled
    // code branches to an unmapped address the interpreter reports the fault, and
    // it needs to name the block that branched. Unconditional because a fault can
    // happen on any dispatch and one store per block is noise next to the call.
    *m_tls_last_block_pc = block.guest_addr;
}

/// Debug mode (no_jitcache): force every memory access through the slow path.
void JitCompiler::clear_memory_caches_for_no_jitcache() {
    m_jit_ctx.region_base = 0;
    m_jit_ctx.region_end = 0;
    m_jit_ctx.region_host_base = nullptr;
    m_jit_ctx.region2_base = 0;
    m_jit_ctx.region2_end = 0;
    m_jit_ctx.region2_host_base = nullptr;
    m_jit_ctx.wregion_base = 0;
    m_jit_ctx.wregion_end = 0;
    m_jit_ctx.wregion_host_base = nullptr;
    m_jit_ctx.wregion2_base = 0;
    m_jit_ctx.wregion2_end = 0;
    m_jit_ctx.wregion2_host_base = nullptr;
    m_jit_ctx.x64_read16_region_base = 0;
    m_jit_ctx.x64_read16_region_end = 0;
    m_jit_ctx.x64_read16_region_host_base = nullptr;
    m_jit_ctx.x64_read16_region2_base = 0;
    m_jit_ctx.x64_read16_region2_end = 0;
    m_jit_ctx.x64_read16_region2_host_base = nullptr;
    m_x64_rslots_used.clear(m_x64_rslots.data());
    m_x64_wslots_used.clear(m_x64_wslots.data());
}

/// 32-bit region JIT: seed region1 from the block and region2 / wregion1
/// from the stack pointer.
[[gnu::always_inline]] void JitCompiler::seed_legacy_region_caches(
    CompiledBlock& block, CpuState& cpu) {
    // Update region1 to track the region containing the current block (code/data).
    auto block_addr = static_cast<GuestAddr>(block.guest_addr);
    if (block_addr < m_jit_ctx.region_base || block_addr >= m_jit_ctx.region_end) {
        // Use the cached (TLB-backed) lookup -- under multi-threaded
        // workloads, the uncached path's shared_mutex becomes the dominant
        // bottleneck (4+ JIT threads each ping-pong on lock_shared).
        auto code_region = m_memory.get_region_info_cached(block_addr);
        m_jit_ctx.region_base = code_region.base;
        m_jit_ctx.region_end = code_region.end;
        m_jit_ctx.region_host_base = code_region.host_ptr;
    }

    // Proactively seed region2 from the stack pointer so that the very
    // first stack access in a block hits the inline fast path instead of
    // falling through to the slow helper + region refresh.
    auto sp = static_cast<GuestAddr>(cpu.sp());
    if (sp < m_jit_ctx.region2_base || sp >= m_jit_ctx.region2_end) {
        // Validate the cached stack region against the memory generation;
        // a map/unmap/protect bump invalidates it.
        u64 mem_gen = m_memory.generation();
        if (m_jit_ctx.stack_region_gen != mem_gen) {
            m_jit_ctx.stack_region_host_base = nullptr;
            m_jit_ctx.stack_region_gen = mem_gen;
        }
        if (m_jit_ctx.stack_region_host_base &&
            sp >= m_jit_ctx.stack_region_base &&
            sp < m_jit_ctx.stack_region_end) {
            // Cache hit -- promote the cached stack region into region2
            // without paying for another TLB / region lookup.
            m_jit_ctx.region2_base = m_jit_ctx.stack_region_base;
            m_jit_ctx.region2_end = m_jit_ctx.stack_region_end;
            m_jit_ctx.region2_host_base = m_jit_ctx.stack_region_host_base;
        } else {
            auto stack_region = m_memory.get_region_info_cached(sp);
            if (stack_region.host_ptr) {
                m_jit_ctx.region2_base = stack_region.base;
                m_jit_ctx.region2_end = stack_region.end;
                m_jit_ctx.region2_host_base = stack_region.host_ptr;
                m_jit_ctx.stack_region_base = stack_region.base;
                m_jit_ctx.stack_region_end = stack_region.end;
                m_jit_ctx.stack_region_host_base = stack_region.host_ptr;
            }
        }
    }

    // Seed the first inline-store region from the stack. The stack is the one
    // region a block can be sure it will store into, and it is writable and
    // code-free in every normal case -- so this makes the very first push /
    // spill in a block hit the inline path instead of paying a helper call to
    // discover the same thing. Anything that fails the checks (a stack the
    // guest made read-only, a stack page holding compiled code) is left
    // unpublished and falls back to the helper.
    if (sp < m_jit_ctx.wregion_base || sp >= m_jit_ctx.wregion_end) {
        auto info = m_memory.probe_access(sp, 1);
        if (info.region_host_base && info.writable &&
            (!m_block_cache ||
             m_block_cache->range_is_code_free(
                 info.region_base, info.region_end - info.region_base))) {
            m_jit_ctx.wregion_base = info.region_base;
            m_jit_ctx.wregion_end = info.region_end;
            m_jit_ctx.wregion_host_base = info.region_host_base;
        }
    }
}

/// Seed or drain the memory-access caches this entry will use; returns
/// whether the block runs on the 32-bit linear (guest-base) path.
[[gnu::always_inline]] bool JitCompiler::seed_memory_caches(
    CompiledBlock& block, CpuState& cpu) {
    // 32-bit linear accesses never use region slots. Long mode also uses
    // validated slots for scattered/mixed-page accesses outside its direct
    // fast path, so it must drain the same invalidations as the region JIT.
    const bool executing_linear =
        m_memory.is_linear() &&
        !cpu.is_64bit() && m_cfg.linear_jit;
    if (executing_linear) {
        // nothing to seed; linear_base + code_span are published below.
    } else
    // Debug: force all memory accesses through slow path
    if (m_cfg.no_jitcache) {
        clear_memory_caches_for_no_jitcache();
    } else {
    revalidate_memory_caches();

    // Long-mode blocks use the full-width x64 read/write slot tables. The
    // legacy region1/region2/wregion caches have 32-bit bounds and cannot
    // represent normal PE32+ code, data, or stack addresses. Seeding them on
    // every x64 dispatcher entry therefore misses repeatedly and convoys on
    // GuestMemory's region-map lock without serving any emitted x64 access.
    if (!cpu.is_64bit()) {
    seed_legacy_region_caches(block, cpu);
    }
    } // !m_cfg.no_jitcache
    return executing_linear;
}

/// Crash breadcrumbs and the linear base / compiled-code span publishes.
[[gnu::always_inline]] void JitCompiler::publish_execute_crumbs_and_spans(
    CompiledBlock& block, CpuState& cpu, bool executing_linear) {
    // Diagnostics belong to the executing thread. Shared volatile stores here
    // raced across workers and bounced one cache line on every block entry.
    auto& crash = *m_tls_crash;
    crash.last_block_addr = block.guest_addr;
    crash.guest_esp = static_cast<uint32_t>(cpu.sp());
    // Linear JIT never seeds region1/region2; the crash-dump crumbs would
    // just rewrite stale zeros on every dispatcher entry.
    if (!executing_linear) {
        crash.region1_base = m_jit_ctx.region_base;
        crash.region1_end = m_jit_ctx.region_end;
        crash.region2_base = m_jit_ctx.region2_base;
        crash.region2_end = m_jit_ctx.region2_end;
        crash.region1_host = reinterpret_cast<uint64_t>(m_jit_ctx.region_host_base);
        crash.region2_host = reinterpret_cast<uint64_t>(m_jit_ctx.region2_host_base);
    }

    // Persist stable JitContext publishes across sequential execute()
    // calls. write_watch_pages is the process-wide slot address (not the
    // map); the constructor publishes it once and the 32-bit
    // emit_mark_write_watch double-loads it. The x64 guest-base path no longer
    // reads it at all -- a watched host page states itself through
    // kLinearCheckWatched in the check byte. code_page_map / chunk tables are
    // GuestMemory-owned and never relocate. The compiled-code span can grow --
    // republish only when the acquire-load differs so SMC coverage stays
    // current.
    if (u8* linear = m_memory.linear_base(); m_jit_ctx.linear_base != linear) {
        m_jit_ctx.linear_base = linear;
    }
    if (const u64 view = m_memory.linear_jit_view_base(); m_jit_ctx.linear32_view_base != view) {
        m_jit_ctx.linear32_view_base = view;
    }
    // x64 code runs on the stack window's copy of the base. The window belongs
    // to the thread that proved it. 32-bit code reads neither.
    if (cpu.is_64bit()) {
        StackWindow& window = m_jit_ctx.stack_window;
        // (A new thread may get a finished one's pthread_t, but not its port.)
        const pthread_t self = pthread_self();
        if (window.owner != self ||
            window.port != static_cast<u32>(pthread_mach_thread_np(self))) {
            stack_window::adopt(window);
        }
        const u64 base = reinterpret_cast<u64>(m_jit_ctx.linear_base);
        if ((__atomic_load_n(&window.base, __ATOMIC_RELAXED) & ~StackWindow::kPoison) != base) {
            __atomic_store_n(&window.base, base, __ATOMIC_RELAXED);
        }
    }
    const u32 span_lo = m_memory.jit_code_span_low();
    const u32 span_hi = m_memory.jit_code_span_high();
    if (m_jit_ctx.code_span_lo != span_lo) {
        m_jit_ctx.code_span_lo = span_lo;
    }
    if (m_jit_ctx.code_span_hi != span_hi) {
        m_jit_ctx.code_span_hi = span_hi;
    }
    const auto* span64_lo = m_memory.jit_code_span64_low_atomic();
    const auto* span64_hi = m_memory.jit_code_span64_high_atomic();
    if (m_jit_ctx.code_span64_lo != span64_lo) {
        m_jit_ctx.code_span64_lo = span64_lo;
    }
    if (m_jit_ctx.code_span64_hi != span64_hi) {
        m_jit_ctx.code_span64_hi = span64_hi;
    }
    if (m_jit_ctx.code_page_map == nullptr) {
        m_jit_ctx.code_page_map = m_memory.jit_code_page_map();
        m_jit_ctx.code_chunk_pages = m_memory.jit_code_chunk_pages();
    }
}

/// Whether the pending exception is a read fault of an instruction that reads
/// and writes its memory operand. The native code reads first, the processor
/// asks for write access first: another access type and, for an operand across
/// two pages, possibly another address. The state is the one before the
/// instruction, so the interpreter can run it and record what Windows reports.
[[gnu::cold, gnu::noinline]] static bool is_read_fault_of_rewrite(
    const CpuState& cpu, GuestMemory& memory) {
    const auto& pending = cpu.pending_raise;
    if (!pending.from_helper || pending.code != STATUS_ACCESS_VIOLATION ||
        pending.num_args != 2 || pending.args[0] != 0 ||
        pending.args[1] == ~u64{0}) {
        return false;
    }
    GuestMappedByteReader reader(memory, cpu.rip, kMaxInstructionLength);
    DecodedInstruction instr{};
    const auto mode = cpu.is_64bit() ? DecodeMode::Mode64 : DecodeMode::Mode32;
    return decode_instruction(reader, mode, instr) == DecodeError::Success &&
           instr.operand_count > 0 && is_memory_operand(instr.operands[0].type) &&
           opcode_rewrites_destination(instr.opcode);
}

/// Leave the proof leases and settle the raise / cold-side-exit requests the
/// native chain left behind.
[[gnu::always_inline]] void JitCompiler::finish_native_exit(
    CpuState& cpu, bool protection_lease) {
    if (protection_lease) {
        m_memory.exit_linear_proof_lease();
    }
    if (m_jit_ctx.linear_proof_lease_held != 0) {
        m_memory.exit_linear_proof_lease();
        m_jit_ctx.linear_proof_lease_held = 0;
    }

    // A delegated instruction completed and its store rewrote translated code
    // (jit_helpers_delegate.cpp, Intel SDM Vol. 3A 11.6): the block left
    // through its raise exit only so the stale rest of it would not run. RIP
    // is already the next instruction and the delegate left RFLAGS
    // architectural, so there is no faulting instruction whose flag record or
    // RSP the rebuild below should restore; consume the request before it.
    if (cpu.pending_raise.active && cpu.pending_raise.from_helper &&
        cpu.pending_raise.code == CpuState::kPendingResumeAfterCodeWrite)
        [[unlikely]] {
        cpu.pending_raise.clear();
        m_jit_ctx.raise_block_pc = 0;
    }

    // A software raise out of a block that elided flag records: rebuild the
    // record the faulting instruction's state must carry (Intel SDM Vol. 3A
    // 6.6) from that block's descriptor, now that store_pins has made the
    // guest registers authoritative.
    if (const u64 raise_pc = m_jit_ctx.raise_block_pc; raise_pc != 0) [[unlikely]] {
        m_jit_ctx.raise_block_pc = 0;
        if (cpu.pending_raise.active || m_jit_ctx.cold_side_exit) {
            rebuild_flags_after_software_raise(
                static_cast<uintptr_t>(raise_pc), cpu, m_jit_ctx.loop_entry_hops);
        }
    }
    // A lazy slow path that could not be materialized left the block at its
    // instruction, in the state a raise there would leave: run it here.
    // A store helper that found its target inside the running code left the
    // same way, with nothing written (jit_store_rewrites_running_code) and
    // has named the instruction in cold_side_exit_rip.
    if (cpu.pending_raise.active && cpu.pending_raise.from_helper &&
        (cpu.pending_raise.code == CpuState::kPendingReinterpretInstruction ||
         is_read_fault_of_rewrite(cpu, m_memory)))
        [[unlikely]] {
        cpu.pending_raise.clear();
        // An exchange helper has no JitContext: the instruction is the one
        // its lowering published, which the raise exit leaves in RIP.
        if (!m_jit_ctx.cold_side_exit) {
            m_jit_ctx.cold_side_exit = true;
            m_jit_ctx.cold_side_exit_rip = cpu.rip;
        }
    }
    if (m_jit_ctx.cold_side_exit) [[unlikely]] finish_cold_side_exit(cpu);

    // The [jit-av] register dump is deferred to here on purpose: a memory
    // helper runs with RAX/RCX/RDX/RBX/RSI/RDI still in their callee-saved
    // ARM pins (emit_memory_helper_blr spills only RSP/RBP), so CpuState is
    // authoritative for all sixteen GPRs only after the raise-exit stub's
    // store_pins has run -- which is now. Printing from inside the helper
    // would silently report six stale registers.
    if (cpu.pending_raise.active) jit_flush_pending_av_dump();
}

/// Give a nested entry's executing compiler back and run the amortized
/// heartbeat.
[[gnu::always_inline]] void JitCompiler::restore_execute_jit_and_heartbeat(
    CpuState& cpu, JitCompiler* previous_execute_jit) {
    if (previous_execute_jit != nullptr && previous_execute_jit != this) {
        *m_tls_execute_jit = previous_execute_jit;
    }
    // Heartbeats must fire during long linked walks too, or the thread looks
    // hung in the log; one in 16 entries keeps the cost off the dispatcher.
    if (++m_execute_heartbeat_count >= 16) {
        m_execute_heartbeat_count = 0;
        if (pthread_main_np() != 0) {
            diagnostics::phase_note_guest_exec(
                cpu.rip,
                cpu.gpr.get32(static_cast<u8>(RegIndex::RAX)),
                cpu.gpr.get32(static_cast<u8>(RegIndex::RCX)));
        }
        diagnostics::phase_maybe_heartbeat();
    }
}

/// DIAGNOSTIC (perf window only): dispatcher-entry, exit-reason and linked
/// predictor accounting for this entry.
void JitCompiler::record_perf_window_exit(
    CompiledBlock& block, CpuState& cpu, u32 result_code, bool perf_exit_stats) {
    // jit_iters is W22 as the chain left it: its counted hops and its
    // in-block loop iterations together. A hop-cap exit leaves bit 12 of
    // it set (kHopCapTestWord); other exits may too, so this is approximate.
    const u32 chain = cpu.jit_iters;
    diagnostics::perf_add_dispatcher_entry(chain);
    if ((chain & kMaxLinkedHops) != 0) {
        diagnostics::perf_note_hop_limit_fallback();
    }
    const u32 iters = cpu.jit_iters != 0 ? cpu.jit_iters : 1u;
    diagnostics::perf_add_jit_insns(
        static_cast<u64>(block.native_insns) * iters);

    // DIAGNOSTIC: attribute this dispatcher entry. Exactly one bucket is
    // bumped per perf_add_dispatcher_entry() above, so the histogram
    // always sums to the dispatcher-entry total. When the window opened
    // *during* this block's execution the slot was never cleared, so the
    // entry is charged to Unattributed rather than to a stale label.
    if (perf_exit_stats && m_jit_ctx.thunk_region_hi > m_jit_ctx.thunk_region_lo &&
        cpu.rip >= m_jit_ctx.thunk_region_lo &&
        cpu.rip < m_jit_ctx.thunk_region_hi) {
        // The probe cannot find a thunk in the L1 (thunks are not
        // blocks); say so instead of reporting a cache miss.
        if (m_jit_ctx.exit_reason ==
            static_cast<u32>(JitExitReason::IndTailL1AddrMismatch) ||
            m_jit_ctx.exit_reason ==
            static_cast<u32>(JitExitReason::IndTailL1Empty)) {
            m_jit_ctx.exit_reason =
                static_cast<u32>(JitExitReason::IndTailThunkTarget);
        } else if (m_jit_ctx.exit_reason ==
                       static_cast<u32>(JitExitReason::ConstTailL1AddrMismatch) ||
                   m_jit_ctx.exit_reason ==
                       static_cast<u32>(JitExitReason::ConstTailL1Empty)) {
            m_jit_ctx.exit_reason =
                static_cast<u32>(JitExitReason::ConstTailThunkTargetRuntime);
        }
    }
    diagnostics::perf_add_jit_exit(
        perf_exit_stats ? m_jit_ctx.exit_reason
                        : static_cast<u32>(JitExitReason::Unattributed),
        result_code, cpu.pending_raise.active);
    if (perf_exit_stats &&
        m_jit_ctx.exit_reason == static_cast<u32>(JitExitReason::Unattributed)) {
        static const bool s_namer_set = [] {
            diagnostics::perf_set_opcode_namer([](u32 op) {
                return cpu::opcode_name(static_cast<cpu::Opcode>(op));
            });
            return true;
        }();
        (void)s_namer_set;
        diagnostics::perf_add_jit_exit_unattributed_terminal(
            block.terminal_opcode);
    }

    // Drain the per-thread linked-tail predictor counters. JitContext is
    // owned by this JitCompiler (one per guest thread), so these are
    // plain non-atomic u32s bumped by generated code and folded into the
    // process-wide relaxed atomics here, off the linked-hop fast path.
    // (Cleared before the BLR above, so no reset is needed here.)
    if (perf_exit_stats &&
        (m_jit_ctx.ret_sticky0_hits | m_jit_ctx.ret_sticky1_hits |
         m_jit_ctx.ret_rsb_hits | m_jit_ctx.ret_l1_hits |
         m_jit_ctx.ind_l1_hits) != 0) {
        diagnostics::perf_add_link_predictor(
            m_jit_ctx.ret_sticky0_hits, m_jit_ctx.ret_sticky1_hits,
            m_jit_ctx.ret_rsb_hits, m_jit_ctx.ret_l1_hits,
            m_jit_ctx.ind_l1_hits);
    }
}

JitExecResult JitCompiler::execute(CompiledBlock& block, CpuState& cpu) {
    // A dispatch chain owns one epoch for all of its blocks. Standalone users
    // (including tests and nested entry paths) acquire one here so reclamation
    // can never unmap the native pointer between validation and entry.
    JitCodeArena::ArenaReadLease execute_lease{JitCodeArena::ArenaReadLease::DeferAcquire{}};
    // JitCompiler is thread-local, so the first execute() is on the thread
    // that owns it (the LOCK reader slot below rests on the same fact).
    // Resolving the lease state once removes two thread_local lookups --
    // two `_tlv_get_addr` calls on Darwin -- from every dispatched block.
    if (m_arena_tls == nullptr) [[unlikely]] {
        bind_execute_thread_state();
    }
    const auto arena_tls = m_arena_tls;
    if (!JitCodeArena::ArenaReadLease::thread_holds_at(arena_tls) &&
        !execute_lease.acquire()) {
        cpu.jit_iters = 0;
        return JitExecResult::StaleCode;
    }
    // A chain lease can live for a long time; move its published epoch
    // forward here, where every pointer this thread will enter through is
    // re-validated below, so a retirement that happened during the chain
    // stops waiting on this thread. Not nested under an outer entry's chain
    // (native_sp_base is that entry's while it is suspended in a helper): its
    // native CALL frames hold return addresses into arena code this entry
    // never sees.
    if (!m_cfg.native_callret_enabled || m_jit_ctx.native_sp_base == 0) {
        JitCodeArena::ArenaReadLease::refresh_epoch_at(arena_tls);
    }
    // The retirement sequence and the pointer's chunk generation are read
    // here, under the lease (and after the epoch publication above), because
    // only that makes them decisive: a retirement can otherwise land between
    // a dispatcher's synchronize_arena_generation() and its entry into native
    // code, leaving this thread's L1 holding pointers into a retired chunk.
    // The JIT-emitted link tail tests only compiled_link_code for null, never
    // a generation, so it would branch straight into that chunk -- and once
    // recycled the address holds other code, which makes it a wrong-execution
    // bug rather than a fault. Purging before the first entry closes that
    // window for every dispatch site at the cost of two loads and compares.
    const u64 retire_seq = JitCodeArena::s_arena_retire_seq.load(std::memory_order_acquire);
    if (retire_seq != m_arena_retire_seq) {
        (void)synchronize_arena_generation();
        cpu.jit_iters = 0;
        return JitExecResult::StaleCode;
    }
    if (!JitCodeArena::arena_code_live(block.code, block.arena_generation)) {
        cpu.jit_iters = 0;
        return JitExecResult::StaleCode;
    }
    publish_dispatch_context(block, cpu);

    JitCompiler* const previous_execute_jit = install_execute_thread_hooks();

    record_block_entry_telemetry(block, cpu);

    const bool executing_linear = seed_memory_caches(block, cpu);

    sync_process_wide_stubs();

    // Every native chain gets independent temporary spill backing. A helper
    // can enter execute() recursively; the outer pointer and contents survive
    // that invocation. Guest faults return through the existing native frame
    // ABI and then destroy this scope normally.
    ir::SpillFrameScope spill_frame(m_jit_ctx.ir_spill_frame);

    using JitFunc = u32(*)();
    auto func = reinterpret_cast<JitFunc>(block.code);
    // A block that starts at its linked entry (link_code_offset 0,
    // emit_block_entry_prologue) leaves its dispatcher entry to this call:
    // the LR frame its STR X30 would have pushed, then the process-wide pin
    // load it would have BLR'd. Null: the block frames itself.
    void* entry_tail = nullptr;
    if (block.link_code_offset == 0) {
        entry_tail = m_jit_ctx.dispatch_tail[kEntryCheckMap];
        if (entry_tail == nullptr) entry_tail = materialize_dispatch_tail(kEntryCheckMap);
        if (entry_tail == nullptr) {
            cpu.jit_iters = 0;
            return JitExecResult::Unsupported;
        }
    }

    // Ensure JIT pages are in execute mode (no-op if already executable)
    jit_set_writable_at(m_tls_jit_writable, false);

    publish_execute_crumbs_and_spans(block, cpu, executing_linear);

    u32 result_code;

    // DIAGNOSTIC (perf window only): clear the exit-reason slot so a return
    // through a path that stores no reason (any emit_epilogue(), a raised
    // guest exception, a thunk return) is reported as Unattributed instead of
    // inheriting the previous entry's label. One relaxed load + one store
    // when the window is on; nothing at all when it is off. The same local is
    // reused after the BLR so the clear and the read can never straddle a
    // window start and mis-attribute.
    // The linked-tail predictor counters are cleared here too, not after the
    // drain below: generated code keeps bumping them whenever
    // jit_exit_stats_enabled() is on, including before a phase-triggered
    // window ever opens, and folding that pre-window backlog into the first
    // in-window sample would silently inflate the totals.
    const bool perf_exit_stats = diagnostics::perf_window_active_fast();
    if (perf_exit_stats) {
        m_jit_ctx.exit_reason = static_cast<u32>(JitExitReason::Unattributed);
        m_jit_ctx.ret_sticky0_hits = 0;
        m_jit_ctx.ret_sticky1_hits = 0;
        m_jit_ctx.ret_rsb_hits = 0;
        m_jit_ctx.ret_l1_hits = 0;
        m_jit_ctx.ind_l1_hits = 0;
    }

    const bool protection_lease = block.requires_protection_lease;
    if (protection_lease &&
        !m_memory.try_enter_linear_proof_lease()) {
        cpu.jit_iters = 0;
        return JitExecResult::Unsupported;
    }

    if (hot_dump::enabled()) {
        hot_dump::record_exec(block.guest_addr, block.hot_dump_variant,
                              block.native_insns);
    }

    // Set pinned registers: X19 = CpuState*, X20 = JitContext*
    // NOTE: The ldp must come before the mov to the output operand,
    // because the compiler may assign the output to w19/w20.  If the
    // mov came first, the ldp would clobber the result.
    // Restore NZCV saved on a linked-tail miss. Must happen after X19 is
    // CpuState* and immediately before BLR so the compiler's "cc" clobber
    // cannot kill the flags the Jcc-first path is about to read.
    // Native guest-CALL frames are pushed below this entry's dispatcher LR
    // frame and discarded by restoring SP to native_sp_base, so each entry
    // publishes its own base and floor and a nested entry (a guest callback
    // under a helper of the outer chain) gives the outer ones back.
    // Bind this chain's dirty word for exactly the chain's lifetime, so
    // core/math can mark every change of the environment inside it.
    u32** const sse_dirty_binding = m_sse_dirty_binding;
    u32* const outer_sse_dirty = *sse_dirty_binding;
    *sse_dirty_binding = &m_jit_ctx.sse_env_dirty;
    m_jit_ctx.sse_env_dirty =
        sse_key_serves(*m_jit_ctx.installed_sse_environment, cpu.sse.mxcsr) ? 0 : 1;
    // This chain starts at a block entry, so a revocation that came before it
    // is over for it. It is not over for a chain suspended under this one (a
    // guest callback inside a helper): that one is given the poison back below,
    // for its own revocations and for any that happen from here on.
    StackWindow& window = m_jit_ctx.stack_window;
    const u64 window_revocations = __atomic_load_n(&window.revocations, __ATOMIC_SEQ_CST);
    const bool window_was_revoked =
        (__atomic_load_n(&window.base, __ATOMIC_SEQ_CST) & StackWindow::kPoison) != 0;
    if (window_was_revoked) {
        (void)__atomic_fetch_and(&window.base, ~StackWindow::kPoison, __ATOMIC_SEQ_CST);
    }
    ++m_execute_depth;
    const u64 outer_native_sp_base = m_jit_ctx.native_sp_base;
    const u64 outer_native_sp_floor = m_jit_ctx.native_sp_floor;
    const u64 outer_loop_entry_hops = m_jit_ctx.loop_entry_hops;
    m_jit_ctx.native_sp_floor = m_cfg.native_callret_enabled
                                    ? current_native_sp_floor()
                                    : kNativeCallNoFrames;
    // The {0, 0} pair pushed right before the BLR sits directly above the
    // block prologue's 16-byte LR frame: it is the frame a native RET at the
    // bottom of the chain inspects, and its zero tag never matches.
    __asm__ volatile(
        "stp x19, x20, [sp, #-16]!\n\t"
        "stp x23, x24, [sp, #-16]!\n\t"
        "stp x25, x26, [sp, #-16]!\n\t"
        "stp x27, x28, [sp, #-16]!\n\t"
        "stp xzr, xzr, [sp, #-16]!\n\t"
        // The block and the entry tail first: an input may sit in X19/X20.
        "mov x17, %3\n\t"
        "mov x16, %[tail]\n\t"
        "mov x19, %1\n\t"
        "mov x20, %2\n\t"
        "sub x3, sp, #16\n\t"
        "str x3, [x20, %[sboff]]\n\t"
        // W22 = 1: the chain's loop-iteration and counted-hop count starts
        // here for every dispatcher entry (kMaxLinkedHops).
        "mov w22, #1\n\t"
        "cbz x16, 3f\n\t"
        // The block's own prologue, done here: the LR frame (returning to
        // 2:), the pin-load tail, then the block at its linked entry. None of
        // these words touches NZCV.
        "adr x30, 2f\n\t"
        "str x30, [sp, #-16]!\n\t"
        "blr x16\n\t"
        "br x17\n\t"
        "3:\n\t"
        "blr x17\n\t"
        "2:\n\t"
        "add sp, sp, #16\n\t"
        "ldp x27, x28, [sp], #16\n\t"
        "ldp x25, x26, [sp], #16\n\t"
        "ldp x23, x24, [sp], #16\n\t"
        "ldp x19, x20, [sp], #16\n\t"
        "mov %w0, w0\n\t"
        : "=r"(result_code)
        : "r"(&cpu), "r"(&m_jit_ctx), "r"(func), [tail] "r"(entry_tail),
          [sboff] "i"(JIT_CTX_OFF_NATIVE_SP_BASE)
        : "x0", "x1", "x2", "x3", "x4", "x5", "x6", "x7",
          "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15",
          "x16", "x17", "x21", "x22", "x30", "memory", "cc",
          // Translated code uses the vector file freely -- V0-V9 as lowering
          // scratch, V31 for lazy-flag publication, D13-D15 to carry a
          // memory-destination flag writer's operands across its store,
          // V16-V30 for the XMM register cache -- and saves none of it,
          // including the AAPCS64 callee-saved low halves of V8-V15 (which
          // is what lets D13-D15 survive a helper). Without these the compiler
          // may keep a value in a V register across this call.
          "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7",
          "v8", "v9", "v10", "v11", "v12", "v13", "v14", "v15",
          "v16", "v17", "v18", "v19", "v20", "v21", "v22", "v23",
          "v24", "v25", "v26", "v27", "v28", "v29", "v30", "v31"
    );

    m_jit_ctx.native_sp_base = outer_native_sp_base;
    if (--m_execute_depth != 0 &&
        (window_was_revoked ||
         __atomic_load_n(&window.revocations, __ATOMIC_SEQ_CST) != window_revocations)) {
        (void)__atomic_fetch_or(&window.base, StackWindow::kPoison, __ATOMIC_SEQ_CST);
    }
    *sse_dirty_binding = outer_sse_dirty;
    // A nested chain (callback) may have changed FPCR: the outer re-checks.
    if (outer_sse_dirty != nullptr) *outer_sse_dirty = 1;
    m_jit_ctx.native_sp_floor = outer_native_sp_floor;

    finish_native_exit(cpu, protection_lease);
    m_jit_ctx.loop_entry_hops = outer_loop_entry_hops;
    if (m_jit_ctx.ic_demote_head != 0) [[unlikely]] service_ic_demote();

    restore_execute_jit_and_heartbeat(cpu, previous_execute_jit);
    if (diagnostics::perf_window_active()) {
        record_perf_window_exit(block, cpu, result_code, perf_exit_stats);
    }
    // A stack-entry proof rejected the block at cpu.rip (possibly a linked
    // successor of `block`) before it ran an instruction, or a later part of
    // the trace it names.
    if (result_code == static_cast<u32>(JitExecResult::Unsupported)) {
        const GuestAddr trace = std::exchange(m_jit_ctx.window_refused_block, 0);
        note_stack_proof_deopt(trace != 0 ? trace : cpu.rip);
    }
    return static_cast<JitExecResult>(result_code);
}

void JitCompiler::free_block(CompiledBlock& block) {
    // Arena-allocated -- individual blocks are not freed.
    // Memory is reclaimed when the slab allocator is destroyed.
    block.code = nullptr;
    block.code_size = 0;
}

} // namespace vitreo::cpu::jit
