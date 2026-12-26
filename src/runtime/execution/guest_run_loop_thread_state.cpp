// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
// Execution loop: per-thread guest run state (JIT block cache and
// compiler, dispatch-block preparation, module manager, active CPU).
// Split out of guest_run_loop.cpp as verbatim code motion.

#include "runtime/execution/guest_run_loop.hpp"
#include "runtime/execution/guest_run_loop_internal.hpp"
#include "core/cpu/state/cpu_state.hpp"
#include "core/cpu/jit/block_cache.hpp"
#include "core/cpu/jit/jit_compiler.hpp"
#include "core/cpu/jit/translation_store_stats.hpp"
#include "winapi/core/thunk_registry.hpp"
#include "core/memory/guest_memory.hpp"
#include "core/memory/mem_watch.hpp"
#include <vitreo/diagnostics.hpp>
#include <vitreo/wait_trace.hpp>
#include "core/base/perf_window.hpp"
#include "runtime/diagnostics/pc_trace.hpp"
#include "runtime/execution/block_decoder.hpp"
#include "runtime/execution/runtime_execution_switches.hpp"
#include <cstdlib>
#include <memory>

#if defined(VITREO_ARCH_ARM64)
#include "runtime/execution/translation_image_runtime.hpp"
#endif

namespace vitreo::cli {

// ============================================================================
// Per-thread JIT state -- shared between the main loop and callbacks
// ============================================================================

constinit thread_local cpu::jit::BlockCache*  t_block_cache   = nullptr;
constinit thread_local cpu::jit::JitCompiler* t_jit_compiler  = nullptr;
constinit thread_local bool                   t_jit_enabled   = false;
constinit thread_local winapi::ModuleManager* t_module_manager = nullptr;

// Block caches are per guest thread while compiled translations are retained
// in the process-wide memo. An evicted block that runs again is not free: it is
// re-decoded and re-adopted from the memo (and re-linked), and on a thread
// whose working set exceeds the cap that churn sits on the critical path.
//
// The cost of an entry: an LRU list node holding a BasicBlock (128 bytes), an
// addr->iterator hash node, a page refcount node and a page->blocks set node.
// The decoded-instruction array (144 bytes per instruction) is not a per-entry
// cost any more: a compiled block releases it
// (release_block_decoded) and rebuilds it only when something walks it.
//
// History: 262,144, then cut to 65,536 because cached entries then retained
// their decoded arrays (measured at 65,536: ~2.0M live mallocs, 435 MB, in a
// 1.9 GB launcher process); 16,384 cost a 22% startup regression (~12 s of ~43
// s splash-to-window) and was reverted to 65,536. After
// decoded-array release, 262,144 vs 65,536 on the same launcher binary,
// interleaved, per navigation: a view switch
// -29%, a content page -41%, the first visit of that view -30..-41%, renderer
// CPU -34..-47%; whole-tree RSS unchanged within the run-to-run spread (8.3 GB
// both). Override with VITREO_JIT_BLOCK_CACHE to re-measure. Now
// 1,048,576. A JavaScript main thread running 60,000 baseline functions once
// needs more than 262,144 blocks: 8.7 s at 262,144, 3.8 s here, for 5% more
// memory. No difference at 24,000 functions. It is a bound, not an allocation:
// a thread pays only for the blocks it runs.
static constexpr usize kDefaultBlockCacheCapacity = 1048576;

/// Per-thread decoded-block cache capacity, overridable for measurement.
/// `VITREO_JIT_BLOCK_CACHE` is a block count; 0 or unset keeps the default.
usize per_thread_block_cache_capacity() {
    static const usize cap = [] {
        const char* env = switches::runtime_execution::jit_block_cache.c_str();
        if (env == nullptr) return kDefaultBlockCacheCapacity;
        const long long parsed = std::atoll(env);
        if (parsed <= 0) return kDefaultBlockCacheCapacity;
        return static_cast<usize>(parsed);
    }();
    return cap;
}

/// Rebuild a released block's decoded array before the interpreter walks it.
/// @return true when @p block is safe to interpret; false when the entry is
///         stale and the caller must fall back to single-stepping.
bool ensure_block_decoded(GuestMemory& memory,
                                 cpu::jit::BlockCache& cache,
                                 cpu::jit::BasicBlock& block) {
    if (block.instructions.size() == block.instruction_count) return true;
    if (rematerialize_block_instructions(memory, block)) return true;
    // The guest bytes behind this entry changed. Drop it so the next dispatch
    // decodes and compiles the code that is actually there.
    (void)cache.invalidate(block.start_addr);
    return false;
}

/// Publish a selected compilation, retaining decoded operands when required.
DispatchCompileResult compile_and_publish_dispatch_block(
    cpu::jit::BasicBlock& block, cpu::jit::JitCompiler& compiler,
    std::span<GuestAddr> direct_targets) {
    // Counted as a block when it was fetched.
    const diagnostics::wait_trace::Translating translating(0);
    if (auto* compiled = compiler.compile(block)) {
        // Publication may retire the compiler's transient CompiledBlock record.
        // Capture every property needed below before transferring it to cache.
        const u32 code_size = compiled->code_size;
        const bool baked = compiled->decoded_owner != nullptr ||
                           compiled->delegate_insns != nullptr;
        compiler.copy_pending_direct_targets(block.start_addr, direct_targets);
        compiler.publish_compiled_block(block, *compiled);
        if (block.compiled_code != nullptr) {
            (void)cpu::jit::release_block_decoded(block, baked);
        }
        return {DispatchCompileStatus::Published, code_size};
    }

    if (compiler.compile_source_changed()) {
        // Waiting for another compiler can cross an executable write. Neither
        // old native entries nor the old decoded array may reach fallback.
        // Rebuild from current guest bytes, or single-step if its shape changed.
        cpu::jit::publish_compiled(block, cpu::jit::CompiledBlock{});
        block.instructions.reset();
        block.instructions_released = true;
        block.compile_failed = false;
        return {DispatchCompileStatus::Deferred, 0};
    }

    // Arena pressure is transient: the next dispatch must be allowed to retry.
    if (compiler.compile_deferred()) {
        return {DispatchCompileStatus::Deferred, 0};
    }
    block.compile_failed = true;
    return {DispatchCompileStatus::Failed, 0};
}

/// Count this execution once and apply the same compilation policy in both
/// dispatch loops. A missing compiler means interpreted execution.
DispatchCompileResult compile_dispatch_block(
    cpu::jit::BasicBlock& block, cpu::jit::JitCompiler* compiler,
    std::span<GuestAddr> direct_targets) {
    const bool compile_now = compiler && !block.compiled_code &&
        !block.compile_failed &&
        cpu::jit::JitCompiler::execution_reaches_hot_threshold(block);
    ++block.execution_count;
    if (!compile_now) return {};
    return compile_and_publish_dispatch_block(block, *compiler, direct_targets);
}

/// Resolve one dispatch entry for both the main loop and nested callbacks.
/// A null compiler keeps the callback's decoded-block interpreter mode. Native
/// code is synchronized before lookup and adopted code is linked only after
/// runtime probe/thunk vetoes. Scheduling, compilation and execution remain
/// with the calling loop.
cpu::jit::BasicBlock* prepare_dispatch_block(
    cpu::CpuState& cpu, GuestMemory& memory, cpu::jit::BlockCache& block_cache,
    cpu::jit::JitCompiler* jit_compiler,
    winapi::ThunkRegistry& thunk_registry) {
    if (jit_compiler) {
        // The reserved region, not the allocated prefix: the emitter's
        // "target is a thunk" decisions (and store keys) then stay fixed as
        // exports are added. Unallocated slots hold no guest code.
        jit_compiler->set_thunk_region(thunk_registry.thunk_base(),
                                       thunk_registry.thunk_region_end());
        // L3: which of those thunks an API-call tail may serve in-chain.
        jit_compiler->set_inchain_slot_map(thunk_registry.in_chain_slot_map());
        // Reclaim only between native entries, then discard stale local state.
        (void)cpu::jit::JitCodeArena::reclaim_arena_if_requested();
        (void)jit_compiler->synchronize_arena_generation();
        // Executable writes and FlushInstructionCache affect all guest threads.
        (void)jit_compiler->synchronize_executable_writes();
        jit_compiler->service_cold_residency();
    }
    auto* block = block_cache.lookup(cpu.rip);
    const diagnostics::wait_trace::Translating translating(1, block == nullptr);
    bool adopted_shared = false;
#if defined(VITREO_ARCH_ARM64)
    if (!block) translation_image_on_miss(memory, thunk_registry, cpu.rip, cpu.is_64bit());
#endif
    // The bytes of a new block are read before the cache marks their lines as
    // code, and a store to an unmarked line is not reported to anyone
    // (GuestMemory::publish_executable_change). When one came near in between,
    // the block is taken again with its lines held: from then on a store to
    // them reaches this thread as an executable write.
    struct HeldLines {
        GuestMemory& memory;
        GuestAddr lo{0}, hi{0};
        void hold(GuestAddr from, GuestAddr to) {
            memory.retain_jit_code_range(from, to);
            release();
            lo = from;
            hi = to;
        }
        void release() {
            if (lo != hi) memory.release_jit_code_range(lo, hi);
            lo = hi = 0;
        }
        ~HeldLines() { release(); }
    } held{memory};
    u64 writes = 0;
    const auto keep = [&](cpu::jit::BlockCache& cache) {
        const GuestAddr lo = block->start_addr, hi = lo + block->byte_length;
        if (memory.code_write_sequence(cpu.rip) == writes ||
            (held.lo <= lo && hi <= held.hi)) {
            return true;
        }
        held.hold(lo, hi);
        (void)cache.invalidate_range(lo, block->byte_length);
        block = nullptr;
        return false;
    };
    while (!block) {
        writes = memory.code_write_sequence(cpu.rip);
        cpu::jit::BasicBlock shared_block;
        cpu::jit::CompiledBlock* stored = nullptr;
        // Memo first: a warm hit is cheap. Image next so a cold miss still
        // maps shared .tci code instead of copying from the store into the
        // private arena. (A brief image-before-memo ordering paid adopt cost
        // on every miss and felt slower on Steam.)
        if (jit_compiler && jit_compiler->try_adopt_shared_block(
                cpu.rip, cpu.is_64bit(), shared_block)) {
            block = block_cache.insert(std::move(shared_block));
            if (!keep(block_cache)) continue;
            adopted_shared = true;
#if defined(VITREO_ARCH_ARM64)
        } else if (jit_compiler &&
                   cpu::jit::JitCompiler::execution_reaches_hot_threshold(
                       cpu::jit::BasicBlock{}) &&
                   !mem_watch_force_interpreter().load(std::memory_order_relaxed) &&
                   !thunk_registry.is_in_thunk_region(cpu.rip) &&
                   (stored = jit_compiler->adopt_from_image(
                        cpu.rip, cpu.is_64bit(), shared_block)) != nullptr) {
            diagnostics::perf_note_block_miss(cpu.rip, false);
            block = block_cache.insert(std::move(shared_block));
            if (!keep(block_cache)) continue;
            jit_compiler->publish_adopted_block(*block, *stored);
            adopted_shared = true;
#endif
        } else if (jit_compiler &&
                   cpu::jit::JitCompiler::execution_reaches_hot_threshold(
                       cpu::jit::BasicBlock{}) &&
                   !mem_watch_force_interpreter().load(std::memory_order_relaxed) &&
                   !thunk_registry.is_in_thunk_region(cpu.rip) &&
                   (stored = jit_compiler->compile_stored(
                        cpu.rip, cpu.is_64bit(), shared_block)) != nullptr) {
            // A store hit at the miss itself: no decode. The entry is in the
            // state release_block_decoded leaves a compiled block in, and is
            // linked below only once the vetoes have passed.
            diagnostics::perf_note_block_miss(cpu.rip, false);
            block = block_cache.insert(std::move(shared_block));
            if (!keep(block_cache)) continue;
            jit_compiler->publish_adopted_block(*block, *stored);
            adopted_shared = true;
        } else {
            const bool ts_timing = cpu::jit::tstats::timing();
            const u64 ts_start = ts_timing ? cpu::jit::tstats::now_ticks() : 0;
            auto new_block = decode_basic_block(memory, cpu.rip, cpu.is_64bit());
            cpu::jit::tstats::note_decode(
                ts_timing ? cpu::jit::tstats::ticks_to_ns(
                                cpu::jit::tstats::now_ticks() - ts_start)
                          : 0);
            const bool empty = new_block.instruction_count == 0;
            diagnostics::perf_note_block_miss(cpu.rip, empty);
            if (empty) break;
            block = block_cache.insert(std::move(new_block));
            if (!keep(block_cache)) continue;
        }
    }
    // Probe ranges require interpreter-visible writes. Thunk-region entries
    // must never become native chain targets.
    if (block &&
        (mem_watch_force_interpreter().load(std::memory_order_relaxed) ||
         pctrace_overlaps(block->start_addr, block->byte_length) ||
         pc_watch_overlaps(block->start_addr, block->byte_length) ||
         thunk_registry.is_in_thunk_region(block->start_addr))) {
        block->compile_failed = true;
        block->compiled_code = nullptr;
        block->compiled_link_code = nullptr;
        block->compiled_call_code = nullptr;
        block->compiled_pin_layout = 0;
        block->compiled_requires_protection_lease = false;
        // L1 copies compiled_link_code, so withdraw its cached pointer too.
        cpu::jit::l1_note_published(*block);
        return nullptr;
    }

    // Native entries may have released their decoded array. Only a block that
    // will be interpreted or compiled needs it restored at this point.
    if (block && !block->compiled_code && block->instruction_count > 0 &&
        block->instructions.size() != block->instruction_count &&
        !ensure_block_decoded(memory, block_cache, *block)) {
        return nullptr;
    }
    if (adopted_shared && block && block->compiled_code) {
        jit_compiler->link_adopted_block(*block);
    }
    return block;
}

winapi::ModuleManager*              g_module_manager = nullptr;
constinit thread_local cpu::CpuState*         t_active_guest_cpu = nullptr;

void set_module_manager(winapi::ModuleManager* mgr) {
    const winapi::ModuleManager* const previous = t_module_manager;
    t_module_manager = mgr;
    pctrace_set_module_manager(mgr);
    // Primary guest execution often hops off the thread that called this
    // (AppKit main vs CPU thread). Worker threads never see the thread-local.
    // Keep a process-wide fallback so x64 .pdata dispatch can find modules.
    // Clearing takes back only the manager this thread had set.
    if (mgr != nullptr || g_module_manager == previous) {
        g_module_manager = mgr;
    }
}

cpu::CpuState* active_guest_cpu() noexcept {
    return t_active_guest_cpu;
}

cpu::CpuState& active_guest_cpu_or(cpu::CpuState& fallback) noexcept {
    return t_active_guest_cpu != nullptr ? *t_active_guest_cpu : fallback;
}
// Owned JIT state for worker threads (main thread uses stack locals)
static thread_local std::unique_ptr<cpu::jit::BlockCache>  t_owned_cache;
static thread_local std::unique_ptr<cpu::jit::JitCompiler> t_owned_compiler;

void configure_jit_block_linking() {
    // Links can skip dispatcher boundaries required by the PC trace.
    if (switches::runtime_execution::jit_link.read_now() && !pctrace_enabled()) {
        cpu::jit::JitCompiler::enable_jit_link();
    }
}

void init_thread_jit_state(GuestMemory& memory) {
    if (t_block_cache) return;  // already initialized
    bool jit_ok = (std::getenv("VITREO_NO_JIT") == nullptr);
    if (!jit_ok) return;
    configure_jit_block_linking();
    t_owned_cache =
        std::make_unique<cpu::jit::BlockCache>(per_thread_block_cache_capacity());
    t_owned_compiler = std::make_unique<cpu::jit::JitCompiler>(memory);
    t_block_cache  = t_owned_cache.get();
    t_jit_compiler = t_owned_compiler.get();
    t_jit_compiler->set_block_cache(t_block_cache);
    t_jit_enabled  = true;
}

} // namespace vitreo::cli
