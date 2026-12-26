// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file constructor_destructor.cpp
/// @brief JitCompiler lifetime and code-cache synchronization
///
/// The JitCompiler constructor and destructor, self-modifying-code demotion
/// accounting, deferred release of invalidated blocks, block-cache
/// attachment and revalidation, and synchronization of compiled code with
/// guest writes to executable pages and with the arena generation.
///
/// Part of the copy-and-patch JIT compiler (CPU-040), which compiles decoded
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

#include "stack_window_jit.hpp"
#include "jit_compiler.hpp"
#include "jit_host_helpers.hpp"
#include "stencils.hpp"
#include "jit_helpers.hpp"
#include "idiom_detector.hpp"
#include "loop_idiom_runtime.hpp"
#include "linear_fault.hpp"
#include "../../memory/jit_region_registry.hpp"
#include "../../memory/mem_watch.hpp"
#include "core/memory/write_watch_traps.hpp"
#include "core/base/memory_watch_switches.hpp"
#include "core/base/runtime_shared_switches.hpp"
#include "core/cpu/jit/core_jit_switches.hpp"

#include <vitreo/hash.hpp>
#include <vitreo/diagnostics.hpp>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <sys/mman.h>
#include <pthread.h>
#include <libkern/OSCacheControl.h>
#include "jit_inval_stats.hpp"

namespace vitreo::cpu::jit {

// Self-modifying-code demotion accounting.
//
// Repeatedly invalidated blocks eventually use the interpreter to bound
// compilation cost; occasional guest code patches remain eligible for JIT.
//
// `g_smc_demoted` is how many
// distinct blocks are permanently interpreted; `g_smc_interpret_hits` is how
// often that decision actually costs an execution. One relaxed increment each.
std::atomic<u64> g_smc_demoted{0};
std::atomic<u64> g_smc_interpret_hits{0};

void smc_note_demote() noexcept {
    const u64 n = g_smc_demoted.fetch_add(1, std::memory_order_relaxed) + 1;
    if ((n & (n - 1)) == 0 || (n % 512) == 0) {  // powers of two, then every 512
        std::fprintf(stderr,
            "[jit-smc] blocks permanently interpreted: %llu "
            "(executions routed so far: %llu)\n",
            static_cast<unsigned long long>(n),
            static_cast<unsigned long long>(
                g_smc_interpret_hits.load(std::memory_order_relaxed)));
    }
}

void smc_note_interpret_hit() noexcept {
    const u64 n = g_smc_interpret_hits.fetch_add(1, std::memory_order_relaxed) + 1;
    if ((n % 250000) == 0) {
        std::fprintf(stderr,
            "[jit-smc] %llu executions routed to the interpreter across %llu "
            "demoted blocks\n",
            static_cast<unsigned long long>(n),
            static_cast<unsigned long long>(
                g_smc_demoted.load(std::memory_order_relaxed)));
    }
}


namespace {

// Constructor phase: inline-cache switch and the 32-bit linear (guest-base)
// memory path with its per-host-page check map. Returns whether the
// reservation is recoverable, which the linear64 phase also needs.
bool configure_linear32_memory_model(JitConfig& cfg,
                                     GuestMemory& memory) noexcept {
    // Check if inline region cache should be disabled (debugging aid).
    cfg.no_jitcache = switches::core_jit::no_jitcache.read_now();

    // Linear (guest-base) memory path is the 32-bit production default. It only
    // takes effect for GuestMemory with a reservation; VITREO_JIT_LINEAR=0
    // keeps the region-cache path available for compatibility bisection.
    const bool recoverable_linear =
        memory.is_identity() ||
        linear_reservation_registered(memory.linear_base(),
                                      memory.linear_size());
    cfg.linear_jit = switches::runtime_shared::jit_linear.read_now() &&
                   recoverable_linear;
    // Same fold the x64 store got (see the measurement below): the code-span
    // compare, the 2 MiB chunk table, the 4 KiB code-page map and the inline
    // write-watch mark are all one LDRB of the per-host-page check byte. The
    // emitted index is a bare UBFX with no bound test, so the map must cover
    // every address a 32-bit guest can form; a shorter reservation keeps the
    // legacy probe. VITREO_JIT_LINEAR32_CHECKMAP=0 restores it for bisection.
    //
    // The emitted index is a bare UBFX with no bound test, so its width is
    // taken from the reservation: every byte it can address is inside the map.
    // That is exactly the assumption the inline store beside it already makes
    // (it stores at linear_base + zext(addr) with no bound test either), so a
    // guest address the reservation does not cover is out of contract for this
    // memory model whichever check is emitted.
    {
        const usize linear_size = memory.linear_size();
        const bool pow2 = linear_size != 0 &&
                          (linear_size & (linear_size - 1)) == 0 &&
                          linear_size > (usize{1} << kLinearHostPageShift) &&
                          linear_size <= (usize{1} << 32);
        usize bits = 0;
        for (usize v = linear_size; v > 1; v >>= 1) ++bits;
        cfg.linear32_check_map =
            pow2 && memory.linear_check_page_map() != nullptr &&
            memory.linear_check_page_count() >=
                (linear_size >> kLinearHostPageShift) &&
            switches::core_jit::jit_linear32_checkmap.read_now();
        cfg.linear32_check_index_bits =
            cfg.linear32_check_map
                ? static_cast<u8>(bits - kLinearHostPageShift)
                : 0;
    }
    return recoverable_linear;
}

// Constructor phase: x64 guest-base (linear64) memory path and the code
// generation options resolved alongside it.
void configure_linear64_memory_model(JitConfig& cfg, GuestMemory& memory,
                                     JitContext& ctx,
                                     bool recoverable_linear) noexcept {
    // x64 guest-base is the production default now that guest protection is
    // enforced by hardware inside the reservation. VITREO_JIT_LINEAR64=0 keeps
    // the region-cache path available for compatibility bisection; an absent or
    // unregistered reservation can never reach the direct emitter regardless.
    // It was once default off, for a recorded reason that was later measured
    // and found wrong, so do not reason from it. The record said the ~70% launcher
    // splash-to-window regression (73s/71s on versus 41s/43s off) was
    // "suspected mprotect traffic" from hardware-enforced protection. It was
    // not measured, and the real cost was in the emitted store:
    //
    //   MOV r/m32,r32   region 22.43 ARM/x86   guest-base 30.00 ARM/x86
    //   MOV r32,r/m32   region 20.86 ARM/x86   guest-base 18.86 ARM/x86
    //
    // The +7.6 per store was the per-store code-span compare -- two LDR+LDAR
    // +SUBS+B.cond pairs re-deriving, through ACQUIRE loads, a fact that only
    // changes when a new code page is first translated. A store-light
    // microbenchmark cannot see it; an application stores constantly. That
    // compare is now one bit of the per-host-page check byte
    // (kLinearCheckHoldsCode). A second per-store test of global state went the
    // same way: the write-watch published-map slot became kLinearCheckWatched,
    // which freed the pinned x15 to hold the check-map base and removed that
    // reload too. The store is now 13 emitted instructions with one dependent
    // load, no acquire load and no NZCV clobber:
    //
    //   MOV r/m32,r32   region 22.43   guest-base 30.00 -> 22.43 -> 19.91
    //   MOV r32,r/m32   region 20.86   guest-base 18.86 -> 17.86
    //
    // Both directions are now cheaper than the region path. Measured on the
    // bench kernels, normalised to the untouched `alu` control (these predate
    // the write-watch fold, so they understate it):
    //
    //   storemem     region 0.780   guest-base 0.913 before -> 0.766 after
    //   submem_jcc   region 1.743   guest-base 2.303 before -> 1.691 after
    //   load_chain   region 2.440   guest-base 1.151 before -> 1.104 after
    //
    // Post-fix application A/B reached a launcher's first window/device/draw with
    // hardware enforcement and stayed alive through the bounded run. The
    // software-only mode instead deterministically exposed an uncaught guest
    // exception, so it remains available only through explicit opt-in.
    // The check-page map is not optional: a direct store learns that its host
    // page holds translated code from that byte and from nothing else, so
    // without the map there is no safe direct store to emit.
    // Default mode is hardware-only: if the host cannot enforce guest page
    // protection, stay on the established region JIT instead of silently
    // entering the software-linear bisection path. Explicit =1 retains that
    // path for diagnostics and performance experiments; explicit =0 disables
    // linear64 entirely.
    cfg.linear64 = linear64_fast_path_requested(
                     memory.linear_hardware_protection()) &&
                 memory.is_linear() && !memory.is_identity() &&
                 recoverable_linear &&
                 memory.linear_check_page_map() != nullptr;
    cfg.native_ud2_enabled = switches::core_jit::jit_native_ud2.read_now();
    cfg.forward_join_state_enabled = switches::core_jit::jit_forward_join_state.read_now();
    cfg.native_callret_enabled = switches::core_jit::jit_native_callret.read_now();
    cfg.native_callret_arena_enabled =
        cfg.native_callret_enabled &&
        switches::core_jit::jit_native_callret_arena.read_now();
    cfg.shadow_ret_enabled = cfg.native_callret_enabled &&
                             switches::core_jit::jit_shadow_ret.read_now();
    cfg.shadow_call_ind_enabled =
        cfg.shadow_ret_enabled &&
        switches::core_jit::jit_shadow_call_ind.read_now();
    // Its code needs the pinned RSP of a linear64 block; elsewhere the ring.
    cfg.shadow_rspidx_enabled = cfg.shadow_ret_enabled && cfg.linear64 &&
                                switches::core_jit::jit_shadow_rspidx.read_now();
    cfg.call_cont_inline_enabled =
        cfg.shadow_rspidx_enabled &&
        switches::core_jit::jit_call_cont_inline.read_now();
    cfg.call_cont_inline_ind_enabled =
        cfg.call_cont_inline_enabled && cfg.shadow_call_ind_enabled &&
        switches::core_jit::jit_call_cont_inline_ind.read_now();
    // On by default: +1.8..4.3% title-menu FPS over 8 interleaved runs.
    // VITREO_JIT_SPLIT_COLD=0 places every block contiguously, as before.
    cfg.split_cold = switches::core_jit::jit_split_cold.read_now();
    cfg.hot_arena = switches::core_jit::jit_hot_arena.read_now();
    {
        const char* s = switches::core_jit::jit_hot_align.c_str();
        unsigned long v = (s != nullptr && *s != '\0') ? std::strtoul(s, nullptr, 0) : 16;
        if (v < 16 || v > 128 || (v & (v - 1)) != 0) v = 16;
        cfg.hot_align = static_cast<u32>(v);
    }
    // Counted x86 blocks start contiguous and can split when promoted.
    static const bool defer_tier0_split =
        switches::core_jit::jit_defer_tier0_split.enabled();
    cfg.defer_tier0_split = defer_tier0_split;
    // On by default: see the member's comment. VITREO_JIT_LINEAR64_PERMGUARD=0
    // is a measurement/bisection lever only -- it makes VirtualProtect
    // invisible to direct linear64 accesses and is not a shippable mode.
    cfg.linear64_perm_guard =
        switches::core_jit::jit_linear64_permguard.read_now();
    cfg.linear64_vec128 = true;
    // Hardware enforcement replaces the eleven-instruction permission probe
    // with a one-byte mixed-page test. It is a property of the GuestMemory,
    // not a JIT option: the reservation either carries the guest's protections
    // or it does not.
    cfg.linear64_hw_protect = memory.linear_hardware_protection();
    cfg.xmm_cache = switches::core_jit::jit_xmm_cache.read_now();
    cfg.xmm_dse = cfg.xmm_cache && switches::core_jit::jit_xmm_dse.read_now();
    cfg.native_cvtsi2sd = switches::core_jit::jit_native_cvtsi2sd.read_now();
    cfg.tso_vector_nt = switches::core_jit::jit_tso_vector_nt.read_now();
    cfg.tso_vector_stack = switches::core_jit::jit_tso_vector_stack.read_now();
    cfg.tso_scalar_stack = switches::core_jit::jit_tso_scalar_stack.read_now();
    cfg.probe_poison_vregs =
        switches::core_jit::jit_probe_poison_vregs.read_now();
    cfg.linear64_range_by_fault =
        cfg.linear64_hw_protect &&
        memory.linear_check_map_ends_at_va_limit() &&
        switches::core_jit::jit_range_fault.read_now();
    ctx.linear_check_map = memory.linear_check_page_map();
    ctx.linear_subpage_map = memory.linear_subpage_map();
    if (cfg.linear64) {
        // Every shift/mask emitter bounds an EA with this shift, then reads
        // the EA's check byte before it touches the reservation. Where the
        // check map has an entry for the whole 2^47 guest user space
        // (GuestMemory::linear_check_map_span_bits) the bound is that span:
        // a page of the extension above the power-of-two core takes the
        // inline path, and a page past the window reads all-ones and takes
        // the helper. Bounding by the core sent every such access (block
        // stack proofs, PUSH/POP runs, vector pairs, LOCK) to the helper for
        // any allocation in the upper half of the guest's address space,
        // where an allocator with random 47-bit hints puts half its heaps.
        const u8 span_bits =
            cfg.linear64_range_by_fault ? memory.linear_check_map_span_bits() : u8{0};
        usize size = span_bits != 0 ? usize{1} << span_bits
                                    : memory.linear_power_of_two_size();
        if (size == 0 || (size & (size - 1)) != 0) {
            cfg.linear64 = false;
        } else {
            while (size > 1) {
                ++cfg.linear64_address_bits;
                size >>= 1;
            }
        }
    }
    ctx.linear64_window_bytes =
        cfg.linear64 && cfg.linear64_hw_protect ? memory.linear_size() : 0;
}

// Constructor phase: x86-TSO ordering policy, the JIT view, and the
// [jit-config] dump taken once every field is final.
void configure_tso_policy(JitConfig& cfg, GuestMemory& memory,
                          JitContext& ctx) noexcept {
    // x86-TSO ordering policy (Ordered by default).
    //
    // Ordered uses LDAPR/STLR. With FEAT_LSE2 those forms handle unaligned
    // addresses, but raise an Alignment fault when an access straddles a
    // 16-byte granule -- which x86 permits. The fault handler backpatches the
    // two-word site to [plain, DMB] / [DMB, plain] outside signal context.
    // Without that handler we fail closed to Fence.
    //
    // Fence (VITREO_JIT_STRICT_TSO=1 or VITREO_JIT_TSO_ORDERED=0): DMB ISH.
    // Off (VITREO_JIT_NO_TSO=1): plain LDR/STR for cost measurement.
    if (switches::core_jit::jit_no_tso.read_now()) {
        cfg.tso_mode = TsoMode::Off;
        cfg.strict_tso = false;
        cfg.tso_fault_patch = false;
    } else if (switches::core_jit::jit_strict_tso.read_now() ||
               !switches::core_jit::jit_tso_ordered.read_now()) {
        cfg.tso_mode = TsoMode::Fence;
        cfg.strict_tso = true;
        cfg.tso_fault_patch = install_linear_fault_handler();
    } else if (install_linear_fault_handler()) {
        cfg.tso_mode = TsoMode::Ordered;
        cfg.strict_tso = false;
        cfg.tso_fault_patch = true;
    } else {
        cfg.tso_mode = TsoMode::Fence;
        cfg.strict_tso = true;
        cfg.tso_fault_patch = false;
    }
    // Fence mode used to bracket every 32-bit guest store with TWO DMB ISHs.
    // Only the leading one is x86-TSO: the trailing one adds the store->load
    // edge, which is precisely the reordering x86 permits (Intel SDM Vol. 3A
    // 9.2.2 -- "loads may be reordered with older stores to different
    // locations"). store->store is already ordered by the NEXT store's
    // leading barrier, and older-load->store by that load's trailing barrier.
    // VITREO_JIT_TSO_STORE_TAIL=1 restores the second fence for bisection.
    cfg.tso_store_tail_fence =
        switches::core_jit::jit_tso_store_tail.read_now();
    cfg.tso_crossing_fault =
        cfg.tso_fault_patch &&
        switches::core_jit::jit_tso_crossing_fault.read_now();
    cfg.tso_use_ldapr = host_supports_lrcpc();
    cfg.linear64_jit_view =
        switches::runtime_shared::jit_view.read_now() && cfg.linear64 &&
        cfg.linear64_hw_protect && cfg.tso_crossing_fault &&
        memory.linear_jit_view_enabled() &&
        linear_jit_view_registered(memory.linear_jit_view_low(),
                                   memory.linear_size());
    // Intel SDM Vol. 3A section 9.2 requires ordinary WB stores, including
    // temporal SSE stores, to become visible in program order. ARM64 LDR/STR Q
    // provide no acquire/release form, so vector accesses need the DMB fences
    // emitted by emit_vector_tso_fence(). Leaving these off lets a scalar
    // publication become visible before the vector-initialized object it
    // publishes. VITREO_JIT_TSO_VECTOR=0 remains a performance/bisection
    // override, but the correctness default must preserve x86 TSO.
    cfg.tso_vector = switches::core_jit::jit_tso_vector.read_now();
    // Print after every field above is resolved -- a dump taken before TSO
    // install reported Ordered with fault_patch=0 (struct defaults) and was
    // actively misleading.
    if (switches::core_jit::jit_config.read_now()) {
        static std::once_flag once;
        std::call_once(once, [&cfg] {
            std::fprintf(stderr, "[jit-config]\n%s\n", cfg.describe().c_str());
        });
    }
    ctx.read16_diag_enabled =
        switches::core_jit::jit_read16_diag.read_now();
}

// Constructor phase: VITREO_JIT_SKIP / SKIP_ABOVE / SKIP_BELOW / SKIP_RANGE
// debugging lists.
void parse_jit_skip_lists(JitConfig& cfg) noexcept {
    // Parse block skip list for debugging: VITREO_JIT_SKIP=0x404e86,0x404f6f,...
    if (const char* skip_env = switches::core_jit::jit_skip.read_now()) {
        std::string s(skip_env);
        size_t pos = 0;
        while (pos < s.size()) {
            size_t comma = s.find(',', pos);
            if (comma == std::string::npos) comma = s.size();
            std::string tok = s.substr(pos, comma - pos);
            if (!tok.empty()) {
                cfg.jit_skip.push_back(static_cast<GuestAddr>(std::strtoul(tok.c_str(), nullptr, 16)));
            }
            pos = comma + 1;
        }
    }

    // Range-based skip for binary search debugging
    if (const char* above = switches::core_jit::jit_skip_above.read_now()) {
        cfg.jit_skip_above = static_cast<GuestAddr>(std::strtoul(above, nullptr, 16));
    }
    if (const char* below = switches::core_jit::jit_skip_below.read_now()) {
        cfg.jit_skip_below = static_cast<GuestAddr>(std::strtoul(below, nullptr, 16));
    }
    // Closed-open guest ranges (comma-separated):
    // VITREO_JIT_SKIP_RANGE=0x0042b000-0x0042d000,0x00482800-0x00484200
    // A store- or launcher-started guest does not reliably inherit the
    // environment, and an environment range reaches every process of the
    // capsule (each 64-bit EXE sits at the same default base). The marker
    // file /tmp/vitreo-jit-skip-range-<host process name> holds the same
    // text and applies to that one process.
    std::string marker_ranges;
    const char* range = switches::core_jit::jit_skip_range.read_now();
    if (range == nullptr) {
        const char* name = ::getprogname();
        if (name != nullptr && name[0] != '\0') {
            char marker[256];
            std::snprintf(marker, sizeof(marker),
                          "/tmp/vitreo-jit-skip-range-%s", name);
            if (std::FILE* f = std::fopen(marker, "r")) {
                char text[512];
                const usize n = std::fread(text, 1, sizeof(text) - 1, f);
                std::fclose(f);
                text[n] = '\0';
                marker_ranges.assign(text);
                while (!marker_ranges.empty() &&
                       (marker_ranges.back() == '\n' || marker_ranges.back() == '\r' ||
                        marker_ranges.back() == ' ')) {
                    marker_ranges.pop_back();
                }
                if (!marker_ranges.empty()) range = marker_ranges.c_str();
            }
        }
    }
    if (range != nullptr) {
        const char* p = range;
        while (*p != '\0' && cfg.jit_skip_range_count < JitConfig::kMaxJitSkipRanges) {
            while (*p == ' ' || *p == ',') {
                ++p;
            }
            if (*p == '\0') {
                break;
            }
            char* end = nullptr;
            const unsigned long lo = std::strtoul(p, &end, 16);
            if (end == nullptr || (*end != '-' && *end != ',')) {
                break;
            }
            if (*end != '-') {
                p = end;
                continue;
            }
            const unsigned long hi = std::strtoul(end + 1, &end, 16);
            if (hi > lo) {
                const u8 i = cfg.jit_skip_range_count++;
                cfg.jit_skip_range_from[i] = static_cast<GuestAddr>(lo);
                cfg.jit_skip_range_to[i] = static_cast<GuestAddr>(hi);
                std::fprintf(stderr,
                    "[jit] SKIP_RANGE interpret [0x%08lx, 0x%08lx)\n",
                    lo, hi);
            }
            p = (end != nullptr) ? end : "";
        }
    }
}

// Constructor phase: the persistent JitContext helper table.
void install_jit_helper_table(JitContext& ctx, GuestMemory& memory) noexcept {
    // Initialize persistent JIT context -- function pointers are constant.
    ctx.memory = &memory;
    ctx.write_watch_pages =
        reinterpret_cast<u8*>(write_watch::published_map_slot());
    ctx.read32 = jit_mem_read32;
    ctx.write32 = jit_mem_write32;
    ctx.eval_cond = jit_eval_condition;
    ctx.read8 = jit_mem_read8;
    ctx.write8 = jit_mem_write8;
    ctx.read16 = jit_mem_read16;
    ctx.write16 = jit_mem_write16;
    ctx.read64 = jit_mem_read64;
    ctx.write64 = jit_mem_write64;
    ctx.write_span = jit_mem_write_span;
    ctx.read_span = jit_mem_read_span;
    ctx.require_stack_limit = jit_require_stack_limit;
    ctx.rep_movsd = jit_rep_movsd;
    ctx.rep_stosd = jit_rep_stosd;
    ctx.materialize_flags = jit_materialize_flags;
    ctx.capture_cf = jit_capture_cf;
    ctx.zero_fill_loop = jit_zero_fill_loop;
    ctx.loop_idiom = jit_loop_idiom;
    ctx.cmpxchg8b = jit_cmpxchg8b;
    ctx.fpu_op = jit_fpu_op;
    ctx.sse_op = jit_sse_op;
    ctx.cmpxchg32 = jit_cmpxchg32;
    ctx.shld32 = jit_shld32;
    ctx.rep_movsb = jit_rep_movsb;
    ctx.atomic_xchg32 = jit_atomic_xchg32;
    ctx.lock_inc32 = jit_lock_inc32;
    ctx.lock_dec32 = jit_lock_dec32;
    ctx.lock_xadd32 = jit_lock_xadd32;
    ctx.lock_cmpxchg32 = jit_lock_cmpxchg32;
    ctx.lock_cmpxchg8b = jit_lock_cmpxchg8b;
    ctx.lock_or32 = jit_lock_or32;
    ctx.lock_and32 = jit_lock_and32;
    ctx.lock_add32 = jit_lock_add32;
    ctx.lock_sub32 = jit_lock_sub32;
    ctx.lock_cmpxchg8 = jit_lock_cmpxchg8;
    ctx.lock_or16 = jit_lock_or16;
    ctx.lock_and16 = jit_lock_and16;
    ctx.fpu_peek_m32 = jit_fpu_peek_m32;
    ctx.fpu_peek_m64 = jit_fpu_peek_m64;
    ctx.fpu_peek_int = jit_fpu_peek_int;
    ctx.fpu_pop = jit_fpu_pop;
    ctx.fused_memcpy = jit_fused_memcpy;
    ctx.shrd32 = jit_shrd32;
    ctx.interpret_step = jit_interpret_step;
    ctx.interpret_decoded = jit_interpret_decoded;
    ctx.rep_stosb   = jit_rep_stosb;
    ctx.rep_stosw   = jit_rep_stosw;
    ctx.rep_movsw   = jit_rep_movsw;
    ctx.repe_cmpsb  = jit_repe_cmpsb;
    ctx.repne_scasb = jit_repne_scasb;
    ctx.repe_cmpsw  = jit_repe_cmpsw;
    ctx.repe_cmpsd  = jit_repe_cmpsd;
    ctx.repne_cmpsw = jit_repne_cmpsw;
    ctx.repne_cmpsd = jit_repne_cmpsd;
    ctx.repe_scasw  = jit_repe_scasw;
    ctx.repe_scasd  = jit_repe_scasd;
    ctx.repne_scasw = jit_repne_scasw;
    ctx.repne_scasd = jit_repne_scasd;
    ctx.repe_scasb  = jit_repe_scasb;
    ctx.repne_cmpsb = jit_repne_cmpsb;
    ctx.pdep64 = jit_pdep64;
    ctx.pext64 = jit_pext64;
    ctx.rep_stosq   = jit_rep_stosq;
    ctx.rep_movsq   = jit_rep_movsq;
    ctx.repe_cmpsq  = jit_repe_cmpsq;
    ctx.repne_cmpsq = jit_repne_cmpsq;
    ctx.repe_scasq  = jit_repe_scasq;
    ctx.repne_scasq = jit_repne_scasq;
    ctx.rep_lodsb   = jit_rep_lodsb;
    ctx.rep_lodsw   = jit_rep_lodsw;
    ctx.rep_lodsd   = jit_rep_lodsd;

    // Specialized condition-evaluation helpers -- indexed by x86 cc value.
    ctx.cond_fns[0x0] = jit_cond_o;
    ctx.cond_fns[0x1] = jit_cond_no;
    ctx.cond_fns[0x2] = jit_cond_b;
    ctx.cond_fns[0x3] = jit_cond_nb;
    ctx.cond_fns[0x4] = jit_cond_z;
    ctx.cond_fns[0x5] = jit_cond_nz;
    ctx.cond_fns[0x6] = jit_cond_be;
    ctx.cond_fns[0x7] = jit_cond_nbe;
    ctx.cond_fns[0x8] = jit_cond_s;
    ctx.cond_fns[0x9] = jit_cond_ns;
    ctx.cond_fns[0xA] = jit_cond_p;
    ctx.cond_fns[0xB] = jit_cond_np;
    ctx.cond_fns[0xC] = jit_cond_l;
    ctx.cond_fns[0xD] = jit_cond_nl;
    ctx.cond_fns[0xE] = jit_cond_le;
    ctx.cond_fns[0xF] = jit_cond_nle;
}

}  // namespace

// ============================================================================
// Constructor / Destructor
// ============================================================================

JitCompiler::JitCompiler(GuestMemory& memory) noexcept
    : m_memory(memory)
{
    m_code_buf.reserve(512);

    init_stack_window(m_jit_ctx);
    m_jit_ctx.x64_rslots = m_x64_rslots.data();
    m_jit_ctx.x64_wslots = m_x64_wslots.data();
    m_jit_ctx.x64_rslots_used = &m_x64_rslots_used;
    m_jit_ctx.x64_wslots_used = &m_x64_wslots_used;
    // Indirect-target inline cache: zero-filled anonymous pages, so a thread
    // that never runs an indirect tail never touches them. Always present
    // (see kIndIcSets); a failed map leaves nullptr and the emitter falls
    // back to the plain L1 tail for this compiler's own blocks.
    {
        void* table = mmap(nullptr, kIndIcBytes, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        m_jit_ctx.ind_ic = table == MAP_FAILED ? nullptr : table;
    }
    // VITREO_JIT_SHADOW_RET ring: every context has one (a block compiled by
    // one thread runs on others), page-aligned so the emitted wrap is a BFI.
    // Untouched pages cost nothing when the feature is off.
    {
        void* ring = mmap(nullptr, kShadowRetRingBytes, PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (ring == MAP_FAILED) {
            std::fprintf(stderr, "[vitreo] jit: shadow-ret ring mmap failed\n");
            std::abort();
        }
        m_jit_ctx.shadow_ret_top = static_cast<u64*>(ring);
        // VITREO_JIT_SHADOW_RSPIDX table.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Winvalid-offsetof"
        static_assert(offsetof(JitCompiler, m_jit_ctx) ==
                          offsetof(JitCompiler, m_shadow_tab) + kShadowTabBytes,
                      "emitted code finds the table right below the context");
#pragma clang diagnostic pop
        m_jit_ctx.shadow_tab = m_shadow_tab;
    }
    // L3: the host trampoline in-chain API-call exits BLR to
    // (jit_inchain_thunk.cpp), and the compiler its C++ half reaches.
    m_jit_ctx.inchain_trampoline =
        reinterpret_cast<void*>(&vitreo_jit_inchain_trampoline);
    m_jit_ctx.inchain_owner = this;
    // Lazy cold memory stubs (jit_cold_lazy.cpp): its C++ half also reaches
    // this compiler through inchain_owner.
    m_jit_ctx.cold_lazy_entry = cold_lazy_trampoline_address();
    m_jit_ctx.direct_slow_entry = direct_slow_entry_address();
    m_jit_ctx.protect_sequence_live = m_memory.protect_sequence_slot();
    m_jit_ctx.code_generation_live = m_memory.jit_code_generation_slot();
    m_jit_ctx.watch_generation_live = &write_watch::g_table_gen;
    // Image code calls host helpers through this table by stable ID
    // (emit_host_addr_imm64): every context has it before any code runs.
    std::copy_n(host_helper_table(), kHostHelperCount, m_jit_ctx.host_helpers);

    const bool recoverable_linear =
        configure_linear32_memory_model(m_cfg, m_memory);
    configure_linear64_memory_model(m_cfg, m_memory, m_jit_ctx,
                                    recoverable_linear);
    // The store ring records inline stores without changing the memory
    // model. Value watches still need writes to pass through GuestMemory.
    m_store_ring_stores = (switches::memory_watch::store_ring.read_now() != nullptr);
    if (std::getenv("VITREO_WATCH_VALUE") != nullptr) {
        m_cfg.linear_jit = false;
        m_cfg.linear64 = false;
        m_cfg.no_jitcache = true;
    }
    diagnostics::perf_note_memory_model(
        m_memory.is_linear(), m_cfg.linear_jit, m_cfg.linear64, m_cfg.no_jitcache);
    configure_tso_policy(m_cfg, m_memory, m_jit_ctx);

    parse_jit_skip_lists(m_cfg);

    install_jit_helper_table(m_jit_ctx, m_memory);

    // Initialize the process-wide shared MAP_JIT arena (once). The once_flag
    // and the initialiser are the arena's business; a compiler only asks.
    JitCodeArena::ensure_initialized();
    // The arena does not know what a compile memo is. Tell it who to call so a
    // retired translation cannot be adopted after its chunk is reused.
    // Many guest threads construct compilers concurrently. Publish the one
    // process-wide observer once, before any of those compilers can retire
    // code, rather than racing identical writes to the arena's callback.
    static std::once_flag retirement_observer_once;
    std::call_once(retirement_observer_once, [] {
        JitCodeArena::set_retirement_observer(
            &JitCompileMemo::queue_retired_generations,
            &JitCompileMemo::maintain_retirements);
    });
    m_arena_retire_seq =
        JitCodeArena::s_arena_retire_seq.load(std::memory_order_acquire);
    // Last: m_cfg is final, and from here other threads' publishers write
    // the process-wide stubs into m_jit_ctx.
    register_live_jit_context();
}

JitCompiler::~JitCompiler() {
    unregister_live_jit_context();
    stack_window::remove(m_jit_ctx.stack_window);
    if (m_jit_ctx.ind_ic != nullptr) {
        munmap(m_jit_ctx.ind_ic, kIndIcBytes);
        m_jit_ctx.ind_ic = nullptr;
    }
    if (m_jit_ctx.shadow_ret_top != nullptr) {
        munmap(shadow_ret_ring_base(m_jit_ctx.shadow_ret_top),
               kShadowRetRingBytes);
        m_jit_ctx.shadow_ret_top = nullptr;
    }
    if (m_jit_ctx.read16_diag_enabled && m_jit_ctx.read16_diag_calls != 0) {
        std::array<JitContext::Read16DiagRegion, 64> regions =
            m_jit_ctx.read16_diag_regions;
        std::array<JitContext::Read16DiagRip, 64> rips =
            m_jit_ctx.read16_diag_rips;
        std::sort(regions.begin(), regions.end(),
                  [](const auto& lhs, const auto& rhs) {
                      return lhs.calls > rhs.calls;
                  });
        std::sort(rips.begin(), rips.end(),
                  [](const auto& lhs, const auto& rhs) {
                      return lhs.calls > rhs.calls;
                  });
        std::fprintf(
            stderr,
            "[jit-read16-diag] calls=%llu low=%llu high=%llu "
            "x86=%llu x64=%llu unknown_mode=%llu "
            "distinct_regions=%llu region_collisions=%llu "
            "rip_collisions=%llu\n",
            static_cast<unsigned long long>(m_jit_ctx.read16_diag_calls),
            static_cast<unsigned long long>(m_jit_ctx.read16_diag_low_calls),
            static_cast<unsigned long long>(m_jit_ctx.read16_diag_high_calls),
            static_cast<unsigned long long>(m_jit_ctx.read16_diag_x86_calls),
            static_cast<unsigned long long>(m_jit_ctx.read16_diag_x64_calls),
            static_cast<unsigned long long>(
                m_jit_ctx.read16_diag_unknown_mode_calls),
            static_cast<unsigned long long>(
                m_jit_ctx.read16_diag_distinct_regions),
            static_cast<unsigned long long>(
                m_jit_ctx.read16_diag_region_collisions),
            static_cast<unsigned long long>(
                m_jit_ctx.read16_diag_rip_collisions));
        for (usize i = 0; i < 8 && regions[i].calls != 0; ++i) {
            std::fprintf(
                stderr,
                "[jit-read16-diag] region base=0x%llx end=0x%llx "
                "calls=%llu\n",
                static_cast<unsigned long long>(regions[i].base),
                static_cast<unsigned long long>(regions[i].end),
                static_cast<unsigned long long>(regions[i].calls));
        }
        for (usize i = 0; i < 8 && rips[i].calls != 0; ++i) {
            std::fprintf(
                stderr,
                "[jit-read16-diag] rip=0x%llx calls=%llu\n",
                static_cast<unsigned long long>(rips[i].rip),
                static_cast<unsigned long long>(rips[i].calls));
        }
    }
    // Arena code and direct patches are process-shared. Invalidate the
    // embedded targets before dropping this compiler's final page/IR leases;
    // another compiler may still reuse the patched source bytes.
    if (switches::core_jit::jit_link_audit.enabled()) audit_direct_links();
    if (!m_direct_patch_targets.empty()) unlink_own_direct_sites();
    release_direct_link_targets();
    m_direct_patch_targets.clear();
    m_recorded_link_sources.clear();
    m_memory.clear_thread_executable_write_observer();
    // The chunk keeps its code (other threads may adopt it through the memo);
    // the next compiler resumes allocating after it.
    JitCodeArena::release_chunk(m_arena);
}

void JitCompiler::apply_churn_releases_locked() {
    const u64 now = JitCompileMemo::churn_release_sequence();
    if (now == m_churn_release_seq) return;
    std::vector<JitCompileMemo::ReleasedRange> ranges;
    if (!JitCompileMemo::churn_releases_after(m_churn_release_seq, ranges)) {
        // Lagged past the ring: forgetting all of it only allows recompiles
        // the limit would have refused; it never runs stale code.
        m_recompile_counts.clear();
        m_churn_interpret.clear();
        m_churn_release_seq = now;
        return;
    }
    m_churn_release_seq += ranges.size();
    if (m_recompile_counts.empty() && m_churn_interpret.empty()) return;
    for (const auto& r : ranges) {
        m_recompile_counts.erase(m_recompile_counts.lower_bound(r.lo),
                                 m_recompile_counts.lower_bound(r.hi));
        m_churn_interpret.erase(m_churn_interpret.lower_bound(r.lo),
                                m_churn_interpret.lower_bound(r.hi));
    }
}

void JitCompiler::apply_churn_releases() {
    if (JitCompileMemo::churn_release_sequence() == m_churn_release_seq) return;
    std::lock_guard<std::mutex> lock(m_compile_mutex);
    apply_churn_releases_locked();
}

void JitCompiler::note_invalidated_blocks(const std::vector<GuestAddr>& removed) {
    if (!JitCompileMemo::s_compiled_memo_enabled.load(std::memory_order_acquire)) return;
    std::lock_guard<std::mutex> lock(m_compile_mutex);
    apply_churn_releases_locked();
    for (GuestAddr addr : removed) {
        // Retain a local backstop even when the shared record was evicted or
        // denied admission. Ordinary, never-rewritten blocks need no entry.
        if (m_churn_interpret.count(addr) == 0) {
            auto& count = m_recompile_counts[addr];
            if (count < JitCompileMemo::kChurnRecompileLimit) ++count;
        }
    }
}

usize JitCompiler::revalidate_cached_range(GuestAddr addr, usize size,
                                           std::vector<GuestAddr>& removed) {
    if (m_block_cache == nullptr || size == 0) return 0;
    GuestMemory& memory = m_memory;
    const std::function<bool(const BasicBlock&)> keep =
        [&memory](const BasicBlock& block) {
            return JitCompileMemo::translation_matches_current_bytes(memory,
                                                                     block);
        };
    return m_block_cache->revalidate_range(addr, size, keep, &removed);
}

void JitCompiler::set_block_cache(BlockCache* cache) {
    static std::once_flag range_released_hook_once;
    std::call_once(range_released_hook_once, [] {
        GuestMemory::set_range_released_hook(
            &JitCompileMemo::forget_churn_in_range);
    });
    m_block_cache = cache;
    if (cache) {
        cache->bind_guest_memory(&m_memory);
    }
    // As in synchronize_executable_writes: the unlink sequence first, then
    // the write generation this cache starts from.
    m_unlink_seq_at_sync = unlink_sequence();
    m_patched_since_sync = false;
    m_patched_targets_since_sync.clear();
    m_compact_patched_targets_at = kCompactPatchedTargetsAt;
    m_executable_generation = m_memory.executable_generation();
    m_jit_ctx.block_cache = cache;
    m_jit_ctx.block_cache_l1 = reinterpret_cast<void**>(
        cache ? cache->l1_base() : BlockCache::empty_l1());
    // A different (or no) cache: nothing the predictors learned from the old
    // one may survive it (invalidate_return_predictors' contract).
    invalidate_return_predictors();
    m_seen_predictor_drops = cache ? cache->predictor_drop_count() : 0;
    if (cache) {
        // Invalidate immediately; compile() bounds repeated recompilation.
        m_memory.set_thread_executable_write_observer(
            [this](GuestAddr addr, usize size, u64 generation) -> bool {
                if (!m_block_cache) {
                    m_executable_generation = generation;
                    return false;
                }
                // (0, 0) is GuestMemory's lost-history overflow sentinel, not
                // Win32 FlushInstructionCache(NULL).
                if (addr == 0 && size == 0) {
                    std::lock_guard<std::mutex> lock(m_compile_mutex);
                    m_block_cache->clear();
                    m_jit_ctx.block_cache_l1 = reinterpret_cast<void**>(BlockCache::empty_l1());
                    invalidate_return_predictors();
                    bump_link_generation(1);
                    m_memory.note_links_failed_through(generation);
                    m_executable_generation = generation;
                    return true;
                }
                // This notification covers only this write. Its generation
                // may already include foreign-thread patches that this cache
                // has not consumed. Only synchronize_executable_writes may
                // advance the ranged-log cursor after processing those events.
                // Revalidation (VirtualProtect to executable,
                // FlushInstructionCache): keep what still translates the
                // bytes in memory, retranslate only what changed.
                const bool revalidate =
                    GuestMemory::executable_write_is_revalidation();
                std::vector<GuestAddr> removed;
                const usize invalidated = revalidate
                    ? revalidate_cached_range(addr, size, removed)
                    : m_block_cache->invalidate_if_cached_page(addr, size, nullptr, &removed);
                if (inval_stats::g_enabled) {
                    inval_stats::note_event(size, removed.size());
                    for (GuestAddr a : removed) inval_stats::note_removed(a);
                }
                GuestMemory* const verify = revalidate ? &m_memory : nullptr;
                if (invalidated == 0) {
                    // A direct incoming edge independently retains its
                    // target page after the target BlockCache entry is
                    // evicted, and so does a shared-table record no thread
                    // currently caches. Such a write has no local block to
                    // remove, but it still invalidates the embedded host
                    // branch and the shared record.
                    if (m_memory.jit_code_pages_overlap(addr, size)) {
                        const usize purged =
                            JitCompileMemo::purge_shared_records_overlapping(
                                addr, size, generation, verify);
                        // The unlink ring entry is always recorded (a
                        // patcher racing this write must see it); the
                        // predictor epoch moves only if a translated BYTE
                        // was hit: a shared record or an incoming link.
                        const usize linked = unlink_direct_links_overlapping(
                            addr, size, /*writer=*/true,
                            /*epoch_only_on_hit=*/true);
                        if (purged == 0 && linked == 0) {
                            // A data store beside code: nothing this thread
                            // or the shared table translated was touched.
                            GuestMemory::note_observer_found_no_translation();
                            return true;
                        }
                        if (linked == 0) bump_predictor_epoch();
                        m_jit_ctx.block_cache_l1 = reinterpret_cast<void**>(BlockCache::empty_l1());
                        invalidate_return_predictors();
                        return true;
                    }
                    return false;
                }
                // One owner for invalidation: the writing thread removes the
                // shared record so no thread can adopt it afterwards. Other
                // threads' L1/sticky entries converge at their own sync.
                (void)JitCompileMemo::purge_shared_records_overlapping(
                    addr, size, generation, verify);
                m_jit_ctx.block_cache_l1 = reinterpret_cast<void**>(BlockCache::empty_l1());
                invalidate_return_predictors();
                unlink_direct_links_overlapping(addr, size);
                note_invalidated_blocks(removed);
                return true;
            });
    } else {
        m_memory.clear_thread_executable_write_observer();
    }
}

bool JitCompiler::synchronize_executable_writes() {
    // Read before the events: an unlink recorded after this point may belong
    // to a write this sync does not see yet (try_patch_direct_link checks).
    const u64 unlink_seq = unlink_sequence();
    const bool writers_quiet =
        m_patched_since_sync && m_memory.executable_writers_quiet();
    const u64 generation = m_memory.executable_generation();
    if (generation == m_executable_generation) {
        // The sites patched so far need no replay later. A write reported
        // before one of them was filed is published by now, and this thread
        // has consumed it; one reported after it unlinks the site itself.
        // Without this the record grows into every page of linked code, and
        // the next thread to lose the write history unlinks all of it.
        if (writers_quiet) {
            m_patched_since_sync = false;
            m_patched_targets_since_sync.clear();
            m_compact_patched_targets_at = kCompactPatchedTargetsAt;
        }
        return false;
    }
    m_unlink_seq_at_sync = unlink_seq;
    // Sites this thread patched since its last sync may lead into a
    // translation one of these writes made stale, if the write's observer
    // unlinked before the site was filed: replay the unlink for every event.
    const bool replay_all = m_patched_since_sync;
    m_patched_since_sync = false;
    std::vector<std::pair<GuestAddr, GuestAddr>> patched_targets;
    patched_targets.swap(m_patched_targets_since_sync);
    m_compact_patched_targets_at = kCompactPatchedTargetsAt;
    if (!m_block_cache) {
        m_executable_generation = generation;
        return true;
    }
    // Only a write that reaches one of those targets has anything to replay.
    // Every thread wakes to the same events; walking the link registry for
    // each of them, on each thread, queued them all on its lock.
    merge_targets_into_pages(patched_targets);
    const auto patched_in = [&patched_targets](GuestAddr addr, usize size) {
        const GuestAddr end = addr + size < addr ? ~GuestAddr{0} : addr + size;
        const auto next = std::ranges::upper_bound(
            patched_targets, addr, {},
            &std::pair<GuestAddr, GuestAddr>::second);
        return next != patched_targets.end() && next->first < end;
    };

    // Foreign-thread FlushInstructionCache / executable stores bump the
    // process-wide generation. Apply the retained ranged log instead of
    // wiping the entire block cache -- GPU-process self-modifying code made the
    // old clear()+bzero path dominate the main thread.
    const auto events =
        m_memory.collect_executable_writes_after(m_executable_generation);
    // No guest code runs between the events: the L1 and the predictors are
    // dropped once for all of them.
    bool drop_predictors = false;
    for (const auto& event : events) {
        if (event.addr == 0 && event.size == 0) {
            std::lock_guard<std::mutex> lock(m_compile_mutex);
            m_block_cache->clear();
            drop_predictors = true;
            // This thread missed the writes, not the process. When every one
            // was purged by its writer (shared records gone, incoming links
            // unlinked at write time), its own cache is all that can still be
            // stale, and it is now empty -- apart from the sites this thread
            // patched since its last sync, which a lost write may have made
            // stale after its writer's unlink ran (the replay a ranged event
            // would have done). Unlink every target they linked to: a
            // superset of that replay. Otherwise no thread may have unlinked
            // those writes yet: fail every patched site in the process closed,
            // unless another thread that missed them already has.
            if (!event.writer_purged &&
                reset_links_for_lost_writes(event.unpurged_generation)) {
                continue;
            }
            if (replay_all) {
                for (const auto& [lo, hi] : patched_targets) {
                    unlink_direct_links_overlapping(
                        lo, static_cast<usize>(hi - lo), /*writer=*/false);
                }
            }
            continue;
        }
        const bool revalidate = event.revalidate;
        std::vector<GuestAddr> removed;
        const usize invalidated = revalidate
            ? revalidate_cached_range(event.addr, event.size, removed)
            : m_block_cache->invalidate_if_cached_page(
                  event.addr, event.size, nullptr, &removed);
        if (inval_stats::g_enabled) {
            for (GuestAddr a : removed) inval_stats::note_removed(a);
        }
        // The writer's observer already purged the shared table when the
        // writer had a JIT; a foreign writer (host-side FlushInstructionCache)
        // has none, so the purge must also run here. Replaying an already
        // purged write on every thread serialised them all on the memo lock.
        if (!event.writer_purged) {
            (void)JitCompileMemo::purge_shared_records_overlapping(
                event.addr, event.size, event.generation,
                revalidate ? &m_memory : nullptr);
        }
        if (invalidated == 0 && event.writer_clean) {
            // The writer found no translated byte there in the shared table
            // or the link registry, and this cache holds none either: this
            // thread's predictors and L1 cannot point at anything the write
            // touched. Only a site this thread patched since its last sync
            // still needs the unlink replay.
            if (patched_in(event.addr, event.size)) {
                unlink_direct_links_overlapping(event.addr, event.size,
                                                /*writer=*/false);
            }
            continue;
        }
        if (invalidated == 0) {
            // The writer's observer only reports a write that touched JIT
            // code, and already unlinked the edges into it. Re-scanning (a
            // shared lock for high pages) on every thread serialised them.
            if (event.writer_purged) {
                drop_predictors = true;
                if (patched_in(event.addr, event.size)) {
                    unlink_direct_links_overlapping(event.addr, event.size,
                                                    /*writer=*/false);
                }
                continue;
            }
            if (m_memory.jit_code_pages_overlap(event.addr, event.size)) {
                drop_predictors = true;
                // A foreign writer had no observer: nothing unlinked yet.
                unlink_direct_links_overlapping(event.addr, event.size,
                                                /*writer=*/false);
            }
            continue;
        }
        drop_predictors = true;
        // This thread held a translation of the written page: any site it
        // patched into one after the writer's unlink is failed closed here.
        // A foreign writer unlinked nothing.
        if (!event.writer_purged || patched_in(event.addr, event.size)) {
            unlink_direct_links_overlapping(event.addr, event.size,
                                            /*writer=*/false);
        }
        note_invalidated_blocks(removed);
    }
    if (drop_predictors) {
        m_jit_ctx.block_cache_l1 = reinterpret_cast<void**>(BlockCache::empty_l1());
        invalidate_return_predictors();
    }

    m_executable_generation = generation;
    return true;
}

bool JitCompiler::synchronize_arena_generation() {
    const u64 retire_seq = JitCodeArena::s_arena_retire_seq.load(std::memory_order_acquire);
    // Taking or arming a chunk invalidates nothing. An arena retirement
    // or image withdrawal drops only the translations that are no longer live.
    if (retire_seq == m_arena_retire_seq) {
        return false;
    }
    m_arena_retire_seq = retire_seq;
#if defined(__aarch64__)
    // A retirement rewrote patch sites in live chunks (incoming direct links
    // failed closed) and invalidated their I-cache lines before bumping the
    // sequence this thread just observed. The context synchronisation makes
    // sure nothing this core prefetched through an old patch survives into
    // the native code it is about to enter.
    __asm__ volatile("isb" ::: "memory");
#endif
    if (m_block_cache) {
        // Drop the compiled pointers, keep the decodes: the guest bytes did
        // not change, so re-decoding every cached block would be pure loss.
        //
        // Each dropped translation is also reported to the arena's
        // retirement-thrash accounting, keyed by its guest address and the
        // hash of the guest bytes it was compiled from (the same FNV-1a
        // compile_attempt() keys the memo with). The bytes are unchanged
        // while the block is cached: an executable write removes the entry.
        m_block_cache->drop_compiled_if([this](const BasicBlock& block) {
            if (JitCodeArena::arena_code_live(block.compiled_code,
                                              block.compiled_arena_generation)) {
                return false;
            }
            if (block.compiled_arena_generation != kImageCodeGeneration &&
                block.byte_length != 0) {
                if (const Byte* bytes =
                        m_memory.fetch_ptr(block.start_addr, block.byte_length)) {
                    const u64 hash = fnv1a64_bytes(bytes, block.byte_length);
                    JitCodeArena::note_retired_translation(block.start_addr,
                                                           hash);
                }
            }
            return true;
        });
        m_jit_ctx.block_cache_l1 = reinterpret_cast<void**>(BlockCache::empty_l1());
        invalidate_return_predictors();
    }
    {
        std::lock_guard<std::mutex> lock(m_compile_mutex);
        // Erase only retired records. A surviving record may own the decoded
        // array whose element addresses live generated code baked in, so
        // clearing wholesale would free memory that mapped code still reads.
        std::erase_if(m_compiled_blocks, [](const CompiledBlock& block) {
            return !JitCodeArena::arena_code_live(block.code, block.arena_generation);
        });
        // A patch site whose own chunk died must never be written again; its
        // target retains go with it. Sites in live chunks whose TARGET died
        // were already failed closed by the retirement and are re-patched
        // when the target is recompiled, so they stay.
        // The retains are per target and serve every site into it, so they
        // go only when the target's LAST site goes.
        m_recorded_link_sources.erase_if([](const RecordedSource& source) {
            return !JitCodeArena::arena_code_live(source.code, source.arena_generation);
        });
        m_direct_patch_targets.erase_if(
            [this](GuestAddr target, DirectPatchTarget& entry) {
                entry.erase_if([](const DirectPatchSite& site) {
                    return !JitCodeArena::arena_code_live(site.code,
                                                          site.arena_generation);
                });
                if (!entry.empty()) return false;
                release_patch_target_retains(target, entry);
                return true;
            });
    }
    return true;
}

// Inline block-link tail enable flag (Stage B1).  Default OFF.
std::atomic<bool>                                              JitCompiler::s_jit_link_enabled{false};
std::atomic<u32>                                               JitCompiler::s_link_generation{1};
std::atomic<u32>                                               JitCompiler::s_predictor_epoch{1};

} // namespace vitreo::cpu::jit
