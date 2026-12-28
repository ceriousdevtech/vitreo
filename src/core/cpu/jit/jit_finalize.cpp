// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file jit_finalize.cpp
/// @brief Code placement and publication into the arena
///
/// See jit_compiler.cpp for the JIT register convention.

#include "direct_access.hpp"
#include "jit_crash_breadcrumbs.hpp"

#include "jit_compiler.hpp"
#include "jit_emit_internal.hpp"
#include "jit_symbol_map.hpp"
#include "jit_split_layout.hpp"
#include "ir/jit_ir.hpp"
#include "stencils.hpp"
#include "jit_shared_body.hpp"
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
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <new>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <sys/mman.h>
#include <pthread.h>
#include <unistd.h>
#include <libkern/OSCacheControl.h>
#include <malloc/malloc.h>
#include "jit_compile_internal.hpp"
#include "core/base/status_log.hpp"

namespace vitreo::cpu::jit {

using namespace jit_detail;

// ---- Cached diagnostic env knobs -------------------------------------------
// Namespace scope, initialised once at image load. The alternatives both cost
// real time on paths that run per compiled instruction and per dispatched
// block: a bare `std::getenv()` takes an environ lock and a linear scan
// (`__findenv_locked` shows up in a CPU profile), and a
// function-local `static const bool` pays a guard check on every call, which
// on Apple is a `_tlv_get_addr` call. Every knob below is process-wide and
// fixed for the run, so one read at image load gives the same answer.
const bool g_env_no_pin = switches::core_jit::jit_no_pin.enabled();
const bool g_env_trace_opcodes =
    switches::core_jit::jit_trace_opcodes.enabled();
const bool g_env_enable_idioms =
    !switches::core_jit::disable_idioms.enabled();

namespace {
const bool g_env_jit_map = switches::core_jit::jit_map.enabled();
const bool g_env_jit_site_map = switches::core_jit::jit_map_sites.enabled();
const u64 g_env_jit_site_map_limit = [] {
    const char* value = switches::core_jit::jit_map_sites_limit.c_str();
    if (!g_env_jit_site_map || value == nullptr) return u64{4000000};
    u64 limit = 0;
    for (const char* digit = value; *digit != '\0'; ++digit) {
        if (*digit < '0' || *digit > '9' ||
            limit > (64000000u - static_cast<u64>(*digit - '0')) / 10u) {
            std::fprintf(stderr, "[vitreo] invalid VITREO_JIT_MAP_SITES_LIMIT: expected 1..64000000\n");
            std::abort();
        }
        limit = limit * 10u + static_cast<u64>(*digit - '0');
    }
    if (limit == 0) {
        std::fprintf(stderr, "[vitreo] invalid VITREO_JIT_MAP_SITES_LIMIT: expected 1..64000000\n");
        std::abort();
    }
    return limit;
}();

// VITREO_JIT_MAP records go to a fully buffered per-process file,
// $VITREO_LOG_DIR/jitmap_<pid>.txt (stderr when the directory is unset). One
// unbuffered stderr line per compiled block would be a write() per block, which
// slows the startup of a multi-process program enough to change its thread
// interleaving. The file is flushed at most once a second so a live `sample`
// can still be attributed.
// `hot_bytes`: how much of [native, native+size) is the block's hot part;
// kAllHot means all of it. The cold part of a split-placed block is its own
// record with hot=0.
constexpr u32 kAllHot = std::numeric_limits<u32>::max();
void jit_map_record(const void* native, usize size, u64 guest, u32 bytes,
                    bool site = false, const char* opcode = "unknown",
                    u32 hot_bytes = kAllHot) {
    static std::mutex mutex;
    static std::FILE* const file = [] {
        const char* dir = std::getenv("VITREO_LOG_DIR");
        if (dir == nullptr || dir[0] == '\0') return stderr;
        char path[1024];
        std::snprintf(path, sizeof(path), "%s/jitmap_%d.txt", dir,
                      static_cast<int>(::getpid()));
        std::FILE* opened = std::fopen(path, "a");
        if (opened == nullptr) return stderr;
        std::setvbuf(opened, nullptr, _IOFBF, usize{1} << 20);
        return opened;
    }();
    static auto last_flush = std::chrono::steady_clock::now();
    static u64 site_records = 0;
    std::lock_guard<std::mutex> lock(mutex);
    if (site) {
        // Bound diagnostic output independently of the block map. Missing
        // intervals remain unattributed, never guessed from a nearby site.
        const u64 limit = g_env_jit_site_map_limit;
        if (site_records >= limit) {
            if (site_records == limit) {
                std::fprintf(file, "[jit-site-map-limit] records=%llu\n",
                             static_cast<unsigned long long>(limit));
                std::fflush(file);
                ++site_records;
            }
            return;
        }
        ++site_records;
        std::fprintf(file, "[jit-site-map] native=%p size=%zu guest=0x%llx opcode=%s\n",
                     native, size, static_cast<unsigned long long>(guest), opcode);
    } else {
        std::fprintf(file, "[jit-map] native=%p size=%zu guest=0x%llx bytes=%u hot=%u\n",
                     native, size, static_cast<unsigned long long>(guest), bytes,
                     hot_bytes != kAllHot ? hot_bytes : static_cast<u32>(size));
    }
    const auto now = std::chrono::steady_clock::now();
    if (now - last_flush >= std::chrono::seconds(1)) {
        std::fflush(file);
        last_flush = now;
    }
}
}  // namespace

namespace {
// VITREO_JIT_SPLIT_COLD: how each block was placed. Printed every 65536
// blocks so a killed run still reports it.
enum class SplitOutcome : u8 {
    Placed,       // hot and cold parts placed apart
    Deferred,     // placement deferred until the tier or residency changes
    NoCold,       // nothing after the hot part
    Entry,        // a linked or CALL entry lies in the cold part
    Fallthrough,  // the hot part's last word can fall through
    TooBig,       // the two parts do not fit one split window
    Site,         // an instruction interval straddles the split
    PcRel,        // a PC-relative word the relocator cannot place
    Relocate,     // a crossing branch left its range after allocation
    Count,
};
std::array<std::atomic<u64>, static_cast<usize>(SplitOutcome::Count)>
    g_split_outcomes{};
std::atomic<u64> g_split_total{0};
std::atomic<u64> g_split_hot_bytes{0};
std::atomic<u64> g_split_cold_bytes{0};

void note_split_outcome(SplitOutcome outcome, usize hot_bytes,
                        usize cold_bytes) noexcept {
    g_split_outcomes[static_cast<usize>(outcome)].fetch_add(
        1, std::memory_order_relaxed);
    if (outcome == SplitOutcome::Placed) {
        g_split_hot_bytes.fetch_add(hot_bytes, std::memory_order_relaxed);
        g_split_cold_bytes.fetch_add(cold_bytes, std::memory_order_relaxed);
    }
    const u64 n = g_split_total.fetch_add(1, std::memory_order_relaxed) + 1;
    if ((n & 0xFFFFu) != 0 && n != 1) return;
    if (!::vitreo::diagnostics::log_enabled()) return;
    const auto get = [](SplitOutcome o) {
        return static_cast<unsigned long long>(
            g_split_outcomes[static_cast<usize>(o)].load(
                std::memory_order_relaxed));
    };
    std::fprintf(stderr,
                 "[jit] split-cold blocks=%llu placed=%llu hot=%lluKB "
                 "cold=%lluKB contiguous: deferred=%llu no-cold=%llu entry=%llu "
                 "fallthrough=%llu too-big=%llu site=%llu pcrel=%llu "
                 "relocate=%llu\n",
                 static_cast<unsigned long long>(n), get(SplitOutcome::Placed),
                 static_cast<unsigned long long>(
                     g_split_hot_bytes.load(std::memory_order_relaxed) >> 10),
                 static_cast<unsigned long long>(
                     g_split_cold_bytes.load(std::memory_order_relaxed) >> 10),
                 get(SplitOutcome::Deferred),
                 get(SplitOutcome::NoCold), get(SplitOutcome::Entry),
                 get(SplitOutcome::Fallthrough), get(SplitOutcome::TooBig),
                 get(SplitOutcome::Site), get(SplitOutcome::PcRel),
                 get(SplitOutcome::Relocate));
    if (JitCompiler::cold_lazy_enabled()) {
        const ColdLazyStats lazy = cold_lazy_stats();
        std::fprintf(stderr,
                     "[jit] lazy-cold sites=%llu materialized=%llu (%lluKB) "
                     "races=%llu side-exits=%llu eager-withdrawn=%llu "
                     "mixed-eager=%llu mixed-deferred=%llu\n",
                     static_cast<unsigned long long>(lazy.sites),
                     static_cast<unsigned long long>(lazy.materialized),
                     static_cast<unsigned long long>(lazy.materialized_bytes >> 10),
                     static_cast<unsigned long long>(lazy.races),
                     static_cast<unsigned long long>(lazy.side_exits),
                     static_cast<unsigned long long>(lazy.eager_withdrawn),
                     static_cast<unsigned long long>(lazy.mixed_eager),
                     static_cast<unsigned long long>(lazy.mixed_deferred));
    }
}
std::array<std::atomic<u64>, ColdTailFootprint::Count> g_cold_tail_words{};
}  // namespace

ColdTailFootprint cold_tail_footprint() noexcept {
    ColdTailFootprint out;
    for (u32 i = 0; i < ColdTailFootprint::Count; ++i) {
        out.words[i] = g_cold_tail_words[i].load(std::memory_order_relaxed);
    }
    out.split_placed =
        g_split_outcomes[static_cast<usize>(SplitOutcome::Placed)].load(
            std::memory_order_relaxed);
    out.split_hot_bytes = g_split_hot_bytes.load(std::memory_order_relaxed);
    out.split_cold_bytes = g_split_cold_bytes.load(std::memory_order_relaxed);
    return out;
}

void reset_cold_tail_footprint() noexcept {
    for (auto& w : g_cold_tail_words) w.store(0, std::memory_order_relaxed);
    for (auto& o : g_split_outcomes) o.store(0, std::memory_order_relaxed);
    g_split_total.store(0, std::memory_order_relaxed);
    g_split_hot_bytes.store(0, std::memory_order_relaxed);
    g_split_cold_bytes.store(0, std::memory_order_relaxed);
}

void note_cold_tail_words(ColdTailFootprint::Piece piece, u64 words) noexcept {
    if (words != 0) {
        g_cold_tail_words[piece].fetch_add(words, std::memory_order_relaxed);
    }
}

u32 JitCompiler::collect_rip_sites(const RipSiteSource& from, bool split, u32 split_bytes,
                                   u32 cold_delta_bytes, std::vector<JitRipSite>& sites) {
    const usize insns = from.arm_pos.size();
    // Tier-0 kept-by-fault elision: translate guest-level recovery plans into
    // per-instruction descriptors the fault handler can rebuild from.
    for (const StencilFlagRecovery& plan : from.plans) {
        if (!plan.active()) continue;
        JitFlagRecovery fr{};
        fr.flag_op = plan.flag_op;
        fr.width = plan.width;
        fr.mode = plan.merge_cf ? JitFlagRecovery::MergeCf
                  : plan.recompute_dst ? JitFlagRecovery::RecomputeDst
                                       : JitFlagRecovery::DirectDst;
        if (plan.loop_carried) fr.mode |= JitFlagRecovery::kLoopCarried;
        bool ok = true;
        const auto place = [&](bool is_imm, u8 guest, u64 imm, u8& out_reg,
                               u64& out_imm) {
            out_imm = imm;
            if (is_imm) {
                out_reg = JitFlagRecovery::kImmediate;
                return;
            }
            if (!JitFlagRecovery::names_register(guest)) {
                out_reg = guest;
                return;
            }
            const u8 high = guest & JitFlagRecovery::kHighByte;
            guest = JitFlagRecovery::register_of(guest);
            const u8 pin = guest < 16 ? from.pins.host_reg[guest] : 0xFF;
            if (pin == 0xFF) {
                // 64-bit: an unpinned guest register lives in CpuState
                // (see the plan filter in compile_attempt).
                if (!from.is_64bit || guest >= 16) { ok = false; return; }
                out_reg = static_cast<u8>((JitFlagRecovery::kCpuStateGpr + guest) | high);
                return;
            }
            out_reg = static_cast<u8>(pin | high);
        };
        place(plan.src_is_imm, plan.src_reg, plan.src_imm, fr.src_reg,
              fr.src_imm);
        place(plan.dst_is_imm, plan.dst_reg, plan.dst_imm, fr.dst_reg,
              fr.dst_imm);
        if (plan.merge_cf && plan.loop_carried && plan.carry_op != 0) {
            u8 reg = JitFlagRecovery::kImmediate;
            u64 none = 0;
            place(false, plan.carry_dst, 0, reg, none);
            fr.dst_imm = pack_carried_record(plan.carry_op, plan.carry_width, reg,
                                             plan.carry_recompute);
        }
        if (!ok) {
            std::fprintf(stderr,
                         "[jit] FATAL: stencil flag-recovery plan names an "
                         "unpinned guest register; block 0x%llx\n",
                         static_cast<unsigned long long>(from.start_addr));
            std::abort();
        }
        for (usize si = 0; si < insns; ++si) {
            if (from.rips[si] >= plan.first_rip && from.rips[si] <= plan.last_rip) {
                const u16 xmm_in_v = from.flags[si].xmm_in_v;
                from.flags[si] = fr;
                from.flags[si].xmm_in_v = xmm_in_v;
            }
        }
    }

    sites.resize(insns + from.lean.size());
    u32 count = 0;
    for (usize i = 0; i < insns; ++i) {
        if (from.arm_end[i] <= from.arm_pos[i]) continue;
        sites[count++] = JitRipSite{
            from.arm_pos[i] * static_cast<u32>(sizeof(u32)),
            from.arm_end[i] * static_cast<u32>(sizeof(u32)),
            from.rips[i],
            from.flags[i],
        };
        sites[count - 1].flags.rsp_undo = from.rsp_undo[i];
    }
    // The cold side of an access is its instruction's second interval: a
    // fault there (the host-view access of a page the guest denies) is that
    // instruction's fault, with its flag-recovery descriptor.
    for (const LeanVariantRange& r : from.lean) {
        if (r.end <= r.begin || r.owner >= insns) continue;
        sites[count++] = JitRipSite{
            static_cast<u32>(r.begin * sizeof(u32)),
            static_cast<u32>(r.end * sizeof(u32)),
            from.rips[r.owner],
            from.flags[r.owner],
        };
        sites[count - 1].flags.rsp_undo = from.rsp_undo[r.owner];
        // xmm_in_v stays the owner's: a variant is entered straight from the
        // hot site (a fault-patched B) and leaves V16-V30 as it found them.
    }
    if (!from.lean.empty()) {
        std::sort(sites.begin(), sites.begin() + count,
                  [](const JitRipSite& a, const JitRipSite& b) {
                      return a.host_begin < b.host_begin;
                  });
    }
    // A split block's sites are addressed from its start in both parts, the
    // cold ones by their placed offset. None straddles the split, so order
    // holds.
    for (u32 i = 0; split && i < count; ++i) {
        if (sites[i].host_begin < split_bytes) continue;
        sites[i].host_begin += cold_delta_bytes;
        sites[i].host_end += cold_delta_bytes;
    }
    return count;
}

bool JitCompiler::publish_block_rip_map(const BasicBlock& block, void* mem,
                                        usize code_size, bool split, u32 split_bytes,
                                        u32 cold_delta_bytes, usize cold_size,
                                        u32& rip_site_count, bool& needs_metadata) {
    RipSiteSource from;
    const usize insns = m_insn_pos_count;
    from.start_addr = block.start_addr;
    from.is_64bit = m_block_is_64bit;
    from.arm_pos = std::span<const u32>(m_insn_arm_pos).first(insns);
    from.arm_end = std::span<const u32>(m_insn_arm_end).first(insns);
    from.rips = std::span<const u64>(m_insn_rips).first(insns);
    from.flags = std::span<JitFlagRecovery>(m_insn_flag_recovery).first(insns);
    from.rsp_undo = std::span<const i8>(m_insn_rsp_undo).first(insns);
    from.plans = m_stencil_flag_recovery;
    from.lean = m_lean_variant_ranges;
    for (u8 guest = 0; guest < 16; ++guest) {
        from.pins.host_reg[guest] = m_pin_arm[guest];
    }
    // Scratch reused across blocks (publish_jit_rip_block copies the sites);
    // a vector per block would be a heap round trip on every adoption.
    std::vector<JitRipSite>& rip_sites = m_rip_sites_scratch;
    rip_site_count = collect_rip_sites(from, split, split_bytes, cold_delta_bytes, rip_sites);
    // A block with no instruction site emitted no guest-attributable code:
    // every instruction lowered to nothing (a 64-bit `mov rax, rax`). Nothing
    // in it can fault with a guest RIP, so it has no map to publish -- and no
    // per-access fallback is missing.
    needs_metadata = rip_site_count != 0;
    if (direct_codegen()) note_direct_instructions(rip_site_count);
    return needs_metadata &&
        publish_jit_rip_block(reinterpret_cast<uintptr_t>(mem),
                              static_cast<u32>(code_size), rip_sites.data(),
                              rip_site_count, from.pins,
                              split ? split_bytes + cold_delta_bytes : 0,
                              static_cast<u32>(cold_size));
}

/// finalize_code's placement of the emitted words: where the hot and cold
/// parts went in the arena and how far the cold part moved.
struct JitCompiler::FinalizePlacement {
    usize code_size{0};
    usize cold_size{0};
    u8* cold_mem{nullptr};
    u32 cold_delta_bytes{0};
    u64 chunk_generation{0};
    void* mem{nullptr};
    u64 shared_entry{0};
    u32 transfer_guard_offset{0};
    bool split{false};
    u32 split_bytes{0};
};

void JitCompiler::report_branch_reach_decline(const BasicBlock& block) {
    const u64 n = stats::record_branch_reach_decline();
    // Rate-limited: the first eight, then every 256th.
    if (n <= 8 || n % 256 == 0) {
        std::fprintf(stderr,
                     "[jit] block 0x%llx declined to the interpreter "
                     "(branch-reach decline #%llu): %s displacement %lld "
                     "words exceeds the imm%u branch field%s\n",
                     static_cast<unsigned long long>(block.start_addr),
                     static_cast<unsigned long long>(n), m_reach_what,
                     static_cast<long long>(m_reach_words), m_reach_bits,
                     m_test_reach_words > 0
                         ? " (or the VITREO_JIT_TEST_BRANCH_REACH_WORDS cap)"
                         : "");
    }
    if (m_ir_emit_active) {
        ir::BuildResult declined{};
        declined.ok = false;
        declined.reason = ir::DeclineReason::BranchReach;
        ir::stats::record(declined);
    }
}

bool JitCompiler::place_block_code(const BasicBlock& block,
                                   FinalizePlacement& placed) {
    const usize total_words = m_code_buf.size();
    // Code that reached the promotion threshold goes to the hot area
    // (JitConfig::hot_arena): a tier-1 compile, or the final tier-0 one of a
    // block tier 1 declined. Its linked entry -- where every linked hop lands
    // -- gets JitConfig::hot_align.
    const bool hot = m_cfg.hot_arena && m_tier_active &&
                     (!m_tier_stencil || m_tier_final);
    const usize entry_offset =
        hot && m_link_entry_pos < total_words ? m_link_entry_pos * sizeof(u32) : 0;

    // Split placement (JitConfig::split_cold, jit_split_layout.hpp): the hot
    // part [0, m_hot_end_pos) goes to `mem`, the rest to `cold_mem` higher in
    // the same arena window. Everything that keeps a block placeable is
    // checked before allocating, so a block that cannot be split costs no
    // window space.
    SplitBranchPlan split_branches;
    const auto split_outcome = [&]() -> SplitOutcome {
        const usize hot = m_hot_end_pos;
        if (hot == 0 || hot >= total_words) return SplitOutcome::NoCold;
        // A native call entry may be in the cold part (the landing pad of a
        // dispatcher-framed block is a cold arm); call_entry() maps it.
        if (m_link_entry_pos >= hot) {
            return SplitOutcome::Entry;
        }
        if (!ends_control_flow(m_code_buf[hot - 1])) {
            return SplitOutcome::Fallthrough;
        }
        if (!JitCodeArena::split_fits(hot * sizeof(u32),
                                      (total_words - hot) * sizeof(u32))) {
            return SplitOutcome::TooBig;
        }
        for (u32 i = 0; i < m_insn_pos_count; ++i) {
            if (m_insn_arm_pos[i] < hot && m_insn_arm_end[i] > hot) {
                return SplitOutcome::Site;
            }
        }
        // Validate all PC-relative forms and remember the crossings before
        // reserving arena space.
        if (!split_branches.prepare(m_code_buf.data(), total_words, hot)) {
            return SplitOutcome::PcRel;
        }
        return SplitOutcome::Placed;
    };
    SplitOutcome outcome = SplitOutcome::Count;
    if (m_cfg.split_cold) {
        outcome = split_cold_for_block(block.is_64bit)
            ? split_outcome() : SplitOutcome::Deferred;
    }

    usize& code_size = placed.code_size;
    usize& cold_size = placed.cold_size;
    u8*& cold_mem = placed.cold_mem;
    u32& cold_delta_bytes = placed.cold_delta_bytes;
    u64& chunk_generation = placed.chunk_generation;
    void*& mem = placed.mem;
    code_size = total_words * sizeof(u32);
    cold_size = 0;
    cold_mem = nullptr;
    cold_delta_bytes = 0;
    chunk_generation = 0;
    mem = nullptr;
    if (outcome == SplitOutcome::Placed) {
        const usize hot_words = m_hot_end_pos;
        const usize hot_size = hot_words * sizeof(u32);
        const usize split_cold_size = code_size - hot_size;
        void* cold = nullptr;
        // The hot area needs a chunk of its own; when the arena has none to
        // give, the block still fits wherever this compiler already is.
        if (!(hot && JitCodeArena::alloc_hot_split(
                         hot_size, split_cold_size, mem, cold, chunk_generation,
                         entry_offset, m_cfg.hot_align)) &&
            !JitCodeArena::alloc_split(m_arena, hot_size, split_cold_size, mem,
                                       cold, chunk_generation)) {
            // Same transient refusal as alloc() below.
            m_compile_deferred = true;
            return false;
        }
        const i64 delta_words =
            (static_cast<u8*>(cold) - static_cast<u8*>(mem)) /
                static_cast<i64>(sizeof(u32)) -
            static_cast<i64>(hot_words);
        if (split_branches.relocate(delta_words)) {
            code_size = hot_size;
            cold_size = split_cold_size;
            cold_mem = static_cast<u8*>(cold);
            cold_delta_bytes = static_cast<u32>(delta_words) * sizeof(u32);
        } else {
            // Cannot happen inside one window (every distance in it fits
            // TBZ); the space taken is lost, the block placed contiguously.
            outcome = SplitOutcome::Relocate;
            mem = nullptr;
        }
    }
    if (m_cfg.split_cold) note_split_outcome(outcome, code_size, cold_size);
    if (mem == nullptr) {
        if (hot) {
            mem = JitCodeArena::alloc_hot(code_size, chunk_generation,
                                          entry_offset, m_cfg.hot_align);
        }
        if (mem == nullptr) {
            mem = JitCodeArena::alloc(m_arena, code_size, chunk_generation);
        }
    }
    if (!mem) {
        // Out of arena space is a transient, retryable condition: every
        // chunk is live or still pending its epoch, and a safe-point sweep
        // frees one. Say so, because the caller's other reason for a null
        // return -- this block cannot be compiled at all -- is permanent, and
        // conflating them blacklists a perfectly compilable block from the JIT
        // for the life of the process on every retirement.
        m_compile_deferred = true;
        return false;
    }
    placed.split = cold_mem != nullptr;
    placed.split_bytes = placed.split ? static_cast<u32>(code_size) : 0;
    return true;
}

#include "jit_shared_body.inc"

/// Where what a block may share with others begins: its first instruction, and
/// the stack window's entry test in front of that.
u32 JitCompiler::shared_body_start() const noexcept {
    const u32 first = m_insn_arm_pos[0];
    return m_window.active && first == m_link_entry_pos + StackWindowPlan::kGuardWords
               ? m_link_entry_pos : first;
}

void JitCompiler::write_placed_code(const BasicBlock& block,
                                    FinalizePlacement& placed) {
    void* const mem = placed.mem;
    const usize code_size = placed.code_size;
    const usize cold_size = placed.cold_size;
    u8* const cold_mem = placed.cold_mem;
    const u32 cold_delta_bytes = placed.cold_delta_bytes;
    const u64 chunk_generation = placed.chunk_generation;
    const bool split = placed.split;
    const u32 split_bytes = placed.split_bytes;

    g_fresh_emits.fetch_add(1, std::memory_order_relaxed);
    if (m_emit_has_hash) {
        // Retirement thrash: is this a translation a recent round retired?
        JitCodeArena::note_fresh_translation(
            block.start_addr, m_emit_code_hash, code_size + cold_size);
    }
    jit_set_writable(true);
    std::memcpy(mem, m_code_buf.data(), code_size);
    static const bool share = switches::core_jit::jit_shared_body.enabled();
    if (share && m_ir_emit_active && !m_mixed_active && jit_link_enabled() && block.is_64bit &&
        (block.traced_distant_guard || block.short_dynamic_transfer) &&
        m_cfg.linear64 && m_cfg.linear64_hw_protect && !m_cfg.linear64_jit_view &&
        m_linear_base_pinned && m_pins_live && !m_in_cont_segment && !image_emit_thread() &&
        !m_store_ring_stores && !m_attr_on && !stats::enabled() && !coverage::enabled() &&
        m_inline_conts.empty() && m_delegate_sites.empty() && m_ir_plan.snapshot_path &&
        block.start_addr == m_block_start_addr && block.instruction_count >= 4 &&
        m_insn_pos_count == block.instruction_count && !m_ir_block.insts.empty() &&
        m_ir_block.insts.back().op == ir::Op::JmpIndirect &&
        m_ir_block.insts.back().branch.is_return &&
        m_ir_block.insts.back().guest_rip == m_insn_rips[m_insn_pos_count - 1]) {
        const u32 first = shared_body_start();
        const u32 terminal = m_insn_arm_pos[m_insn_pos_count - 1];
        const u32 limit = std::min(m_hot_end_pos, static_cast<u32>(code_size / sizeof(u32)));
        if (first < terminal && terminal < limit)
            shared_body::place(static_cast<u32*>(mem) + first, terminal - first,
                               limit - first, chunk_generation,
                               first == m_link_entry_pos ? &placed.shared_entry : nullptr);
    }
    if (share && !m_ir_emit_active && jit_link_enabled() && block.is_64bit &&
        block.short_dynamic_transfer && m_cfg.linear64 && m_cfg.linear64_hw_protect &&
        !m_cfg.linear64_jit_view && m_linear_base_pinned && m_pins_live && !m_in_cont_segment &&
        !image_emit_thread() && !m_store_ring_stores && !m_attr_on && !stats::enabled() &&
        !coverage::enabled() && m_inline_conts.empty() && m_delegate_sites.empty() &&
        !m_span_stack_proof &&
        !m_stack_entry_load_proof && block.start_addr == m_block_start_addr &&
        block.instruction_count >= 2 && m_insn_pos_count == block.instruction_count &&
        block.instructions.size() == block.instruction_count &&
        (block.instructions[block.instruction_count - 1].opcode == Opcode::CALL_REL32 ||
         block.instructions[block.instruction_count - 1].opcode == Opcode::JMP_REL32) &&
        m_emit_links.size() == 1 && shared_body_start() == m_link_entry_pos) {
        const auto& last = block.instructions[block.instruction_count - 1];
        const u64 ret = block.start_addr + block.byte_length;
        const auto& link = m_emit_links.front();
        const auto first = m_link_entry_pos;
        if (link.gen_offset > first * 4 && link.gen_offset % sizeof(u32) == 0 &&
            link.patch_offset == link.gen_offset + 20 && link.patch_offset < code_size &&
            link.patch_offset > link.gen_offset &&
            link.target == ret + static_cast<u64>(static_cast<i64>(last.operands[0].imm))) {
            shared_body::place_transfer(static_cast<u32*>(mem) + first, link.gen_offset / 4 - 1 - first,
                                        m_insn_arm_pos[m_insn_pos_count - 1] - first, ret, link.target,
                                        chunk_generation, placed.shared_entry,
                                        last.opcode == Opcode::CALL_REL32, m_pin_layout,
                                        placed.transfer_guard_offset);
        }
    }
    if (split) {
        std::memcpy(cold_mem, m_code_buf.data() + m_hot_end_pos, cold_size);
    }
    if (!m_cold_lazy_sites.empty()) {
        cold_lazy_write_records(static_cast<u8*>(mem), split_bytes,
                                cold_delta_bytes);
    }
    if (!m_delegate_sites.empty()) {
        write_delegate_records(static_cast<u8*>(mem), split_bytes,
                               cold_delta_bytes);
    }
    jit_set_writable(false);

    sys_icache_invalidate(mem, code_size);
    if (split) sys_icache_invalidate(cold_mem, cold_size);

    // Direct-link slots are addressed from the block base; one in the cold
    // part (a mid-block Jcc exit's) moves with it.
    if (split) {
        for (JitCompileMemo::DirectLinkMeta& link : m_emit_links) {
            link.patch_offset = split_placed_offset(link.patch_offset,
                                                    split_bytes,
                                                    cold_delta_bytes);
            link.gen_offset = split_placed_offset(link.gen_offset, split_bytes,
                                                  cold_delta_bytes);
        }
    }
    if (!m_inline_conts.empty()) {
        cont_register_sites(static_cast<u8*>(mem), split, split_bytes,
                            cold_delta_bytes, chunk_generation);
    }
    // The scan reads the hot part as instructions, as the split relocator
    // does; lazy and delegate records are data and live past m_hot_end_pos.
    if (!m_emit_links.empty() && jcc_retarget_enabled() &&
        (m_hot_end_pos != 0 ||
         (m_cold_lazy_sites.empty() && m_delegate_sites.empty()))) {
        const usize hot_words =
            split || m_hot_end_pos == 0 ? code_size / sizeof(u32) : m_hot_end_pos;
        note_jcc_retarget_candidates(static_cast<u8*>(mem),
                                     static_cast<u32>(hot_words * sizeof(u32)),
                                     chunk_generation);
    }
}

void JitCompiler::note_delegate_site(const DecodedInstruction& insn) {
    static_assert(kDelegateRecordLoad == arm64::adr_x(2, 0));
    // Code is only ever appended, so a site at or past the end belongs to a
    // lowering that was taken back.
    const usize word = m_code_buf.size();
    while (!m_delegate_sites.empty() && m_delegate_sites.back().word >= word) {
        m_delegate_sites.pop_back();
    }
    m_delegate_sites.push_back(DelegateSite{word, insn});
}

void JitCompiler::reserve_delegate_records() {
    std::erase_if(m_delegate_sites, [&](const DelegateSite& site) {
        return site.word >= m_code_buf.size() ||
               m_code_buf[site.word] != kDelegateRecordLoad;
    });
    if (m_delegate_sites.empty()) return;
    static_assert(sizeof(DecodedInstruction) % sizeof(u32) == 0);
    static_assert(alignof(DecodedInstruction) == 2 * sizeof(u32));
    // One word more than the records take: which words are 8-byte aligned is
    // only known once the block's cold part has its address. BRK #0 in the
    // first keeps the code in front free of data words.
    m_delegate_records_pos = m_code_buf.size();
    const usize end = m_delegate_records_pos + 1 +
        m_delegate_sites.size() * (sizeof(DecodedInstruction) / sizeof(u32));
    // ADR reaches as far as an imm19 branch.
    (void)cold_branch_disp(m_delegate_sites.front().word, end, 19,
                           "delegate record");
    m_code_buf.resize(end);
    m_code_buf[m_delegate_records_pos] = 0xD4200000u;
}

void JitCompiler::write_delegate_records(u8* base, u32 split_bytes,
                                         u32 cold_delta_bytes) {
    static_assert(std::is_trivially_copyable_v<DecodedInstruction> &&
                  std::is_trivially_destructible_v<DecodedInstruction>);
    const auto placed = [&](usize word) {
        return base + split_placed_offset(static_cast<u32>(word * sizeof(u32)),
                                          split_bytes, cold_delta_bytes);
    };
    constexpr uintptr_t kMask = alignof(DecodedInstruction) - 1;
    u8* record = placed(m_delegate_records_pos);
    record += (0 - reinterpret_cast<uintptr_t>(record)) & kMask;
    for (const DelegateSite& site : m_delegate_sites) {
        ::new (static_cast<void*>(record)) DecodedInstruction(site.insn);
        u8* const load = placed(site.word);
        *reinterpret_cast<u32*>(load) = arm64::adr_x(2, record - load);
        record += sizeof(DecodedInstruction);
    }
}

void JitCompiler::report_rip_map_failure(const BasicBlock& block, void* mem,
                                         usize code_size, u32 rip_site_count) {
    // Existing per-access RIP stores remain the correctness fallback for
    // the fixed pin layout.
    std::fprintf(stderr,
                 "[linear-fault] WARNING: precise RIP map publication failed "
                 "guest=%llx native=%p bytes=%zu sites=%u\n",
                 static_cast<unsigned long long>(block.start_addr), mem,
                 code_size, rip_site_count);
    // A block published without a RIP map can execute off its own end into
    // zeroed arena, which shows as a SIGILL with guest=0. Dump what was
    // compiled so that such a crash names the content.
    {
        std::string words;
        for (usize i = 0; i < m_code_buf.size() && i < 16; ++i) {
            char one[12];
            std::snprintf(one, sizeof one, " %08x", m_code_buf[i]);
            words += one;
        }
        std::fprintf(stderr,
                     "[linear-fault]   block insns=%u bytes=%u 64bit=%d"
                     " arm_words=%zu:%s\n",
                     block.instruction_count, block.byte_length,
                     block.is_64bit ? 1 : 0, m_code_buf.size(),
                     words.c_str());
    }
}

// Diagnostic only: do not infer an opcode from the neighboring site when
// its guest bytes cannot be decoded (for example SMC).
static auto finalize_site_opcode(GuestMemory& memory, const BasicBlock& block,
                                 const JitRipSite& site) {
    GuestMappedByteReader reader(memory, site.guest_rip);
    DecodedInstruction instruction;
    const bool decoded = decode_instruction(reader,
        block.is_64bit ? DecodeMode::Mode64 : DecodeMode::Mode32,
        instruction) == DecodeError::Success;
    return decoded ? opcode_name(instruction.opcode) : "unknown";
}

void JitCompiler::record_native_pc_maps(const BasicBlock& block,
                                        const FinalizePlacement& placed,
                                        bool metadata_published,
                                        u32 rip_site_count) {
    void* const mem = placed.mem;
    const usize code_size = placed.code_size;
    const usize cold_size = placed.cold_size;
    u8* const cold_mem = placed.cold_mem;
    const u32 cold_delta_bytes = placed.cold_delta_bytes;
    const bool split = placed.split;
    const u32 split_bytes = placed.split_bytes;
    std::vector<JitRipSite>& rip_sites = m_rip_sites_scratch;

    // Optional native-PC map for correlating macOS `sample` output (which
    // reports generated code as "unknown binary") with guest blocks.
    if (g_env_jit_map) {
        jit_map_record(mem, code_size, block.start_addr, block.byte_length,
                       false, "unknown",
                       split || m_hot_end_pos == 0
                           ? kAllHot
                           : m_hot_end_pos * static_cast<u32>(sizeof(u32)));
        if (split) {
            jit_map_record(cold_mem, cold_size, block.start_addr, 0, false,
                           "unknown", 0);
        }
    }
    if (g_env_jit_site_map && metadata_published) {
        // Reuse the already published precise-RIP intervals. No lowering,
        // native instruction, guest state, or recovery metadata is changed.
        // Prologues, epilogues, and shared helpers have no guessed owner.
        // The cold side of an access is published for faults only: it is
        // cold code that runs after a patch, so the symbol map (and the hot
        // word census read from it) leaves it out.
        std::vector<u32> variant_begins;
        for (const LeanVariantRange& r : m_lean_variant_ranges) {
            u32 begin = static_cast<u32>(r.begin * sizeof(u32));
            if (split && begin >= split_bytes) begin += cold_delta_bytes;
            variant_begins.push_back(begin);
        }
        for (u32 i = 0; i < rip_site_count; ++i) {
            const JitRipSite& site = rip_sites[i];
            if (std::find(variant_begins.begin(), variant_begins.end(),
                          site.host_begin) != variant_begins.end()) {
                continue;
            }
            jit_map_record(static_cast<const u8*>(mem) + site.host_begin,
                           site.host_end - site.host_begin, site.guest_rip, 0, true,
                           finalize_site_opcode(m_memory, block, site));
        }
    }
}

CompiledBlock* JitCompiler::publish_compiled_block(
    const BasicBlock& block, const JitCompileMemo::CompiledKey* compiled_key,
    const FinalizePlacement& placed, bool metadata_published,
    u32 rip_site_count) {
    void* const mem = placed.mem;
    const usize code_size = placed.code_size;
    const usize cold_size = placed.cold_size;
    const u64 chunk_generation = placed.chunk_generation;
    const bool split = placed.split;
    const u32 split_bytes = placed.split_bytes;
    const u32 cold_delta_bytes = placed.cold_delta_bytes;
    std::vector<JitRipSite>& rip_sites = m_rip_sites_scratch;

    m_compiled_blocks.push_back(CompiledBlock{
        mem,
        static_cast<u32>(code_size),
        block.start_addr,
        block.byte_length,
        chunk_generation
    });
    const bool has_delegate = !m_delegate_sites.empty();
    m_compiled_blocks.back().has_delegate = has_delegate;
    m_compiled_blocks.back().shared_entry = placed.shared_entry;
    m_compiled_blocks.back().link_code_offset =
        static_cast<u32>(m_link_entry_pos * sizeof(u32));
    // No landing pad: the u32 sentinel (code_size would name the first word
    // of the cold part, where a dispatcher-framed block's pad may be).
    const u32 call_code_offset =
        m_call_entry_pos == std::numeric_limits<u32>::max()
            ? std::numeric_limits<u32>::max()
            : static_cast<u32>(m_call_entry_pos * sizeof(u32));
    m_compiled_blocks.back().call_code_offset = call_code_offset;
    m_compiled_blocks.back().requires_protection_lease =
        m_stack_entry_load_proof;
    const u16 cold_offset =
        split ? static_cast<u16>(split_bytes + cold_delta_bytes) : 0;
    m_compiled_blocks.back().cold_offset = cold_offset;
    m_compiled_blocks.back().cold_size = static_cast<u16>(cold_size);
    m_compiled_blocks.back().pin_layout = m_pin_layout;

    ++m_blocks_compiled;
    m_bytes_generated += code_size + cold_size;

    // Diagnostic ownership must precede shared visibility: a cold adopter
    // may execute immediately after memo publication without another hook.
    symbol_map::record_provenance(m_compiled_blocks.back());

    // Publish into the process-wide memo so other threads can
    // skip re-compiling this guest VA.  If another thread raced and
    // already inserted, keep theirs (their arena bytes are equivalent).
    if (compiled_key != nullptr &&
        JitCompileMemo::s_compiled_memo_enabled.load(std::memory_order_acquire)) {
        // A retirement purges the memo by generation, so a record for a chunk
        // retired while this block was being emitted must not be inserted
        // after that purge ran; publish_record re-checks under the lock.
        const bool inserted = JitCompileMemo::publish_record(
            *compiled_key, mem, chunk_generation,
            [&](JitCompileMemo::CompiledRecord& record) {
                record.code = mem;
                record.code_size = static_cast<u32>(code_size);
                record.arena_generation = chunk_generation;
                record.native_insns = m_block_native_insns;
                record.has_delegate = has_delegate;
                record.terminal_opcode = m_block_terminal_opcode;
                record.link_code_offset =
                    static_cast<u32>(m_link_entry_pos * sizeof(u32));
                record.call_code_offset = call_code_offset;
                record.requires_protection_lease =
                    m_stack_entry_load_proof;
                record.cold_offset = cold_offset;
                record.cold_size = static_cast<u16>(cold_size);
                record.links = m_emit_links;
                // Decoded shape for cold-path adopters that never decode.
                record.instruction_count = block.instruction_count;
                record.ends_with_branch = block.ends_with_branch;
                record.memory = &m_memory;
            });
        if (inserted) note_memo_publish(has_delegate);
        if (memo_stats_enabled()) {
            memo_stats_arm_atexit();
        }
    }

    if (!m_emit_links.empty()) {
        m_direct_links[block.start_addr] = m_emit_links;
        if (placed.transfer_guard_offset) {
            // One owner registers the shared site. Private memo and
            // stored emissions do not enter the island.
            const u32 gen = placed.transfer_guard_offset + m_link_entry_pos * 4;
            m_direct_links[block.start_addr].push_back({gen + 20, gen, m_emit_links.front().target});
        }
    }

    symbol_map::record(m_compiled_blocks.back());
    if (symbol_map::enabled()) {
        symbol_map::record_ir_verdict(
            m_compiled_blocks.back(),
            m_ir_emit_active ? (m_mixed_active ? "mixed" : "accepted")
            : m_tier_stencil ? "tier0"
                             : ir::decline_reason_name(m_ir_result.reason),
            m_ir_result.insn_index,
            opcode_name(static_cast<Opcode>(m_ir_result.blocking_opcode)));
    }
    if (metadata_published && symbol_map::wants_sites(block.start_addr)) {
        for (u32 i = 0; i < rip_site_count; ++i) {
            symbol_map::record_site(rip_sites[i].host_begin,
                                    rip_sites[i].host_end,
                                    finalize_site_opcode(m_memory, block,
                                                         rip_sites[i]));
        }
    }
    return &m_compiled_blocks.back();
}

CompiledBlock* JitCompiler::finalize_code(const BasicBlock& block,
                                          const JitCompileMemo::CompiledKey* compiled_key) {
    reserve_delegate_records();
    // A deferred branch that could not reach its target was patched with a
    // placeholder displacement (cold_branch_disp): the words are not this
    // block, so it is declined -- permanently, not deferred -- and the
    // interpreter runs it.
    if (m_branch_reach_exceeded) {
        report_branch_reach_decline(block);
        return nullptr;
    }
    bind_cold_counters(block.start_addr);
    bind_tier_counter(block.start_addr, block.is_64bit);

    FinalizePlacement placed;
    if (!place_block_code(block, placed)) return nullptr;
    prefetch_link_entries(block.start_addr, {placed.mem, placed.chunk_generation}, m_emit_links);
    write_placed_code(block, placed);

    u32 rip_site_count = 0;
    bool needs_metadata = false;
    const bool metadata_published =
        publish_block_rip_map(block, placed.mem, placed.code_size, placed.split,
                              placed.split_bytes, placed.cold_delta_bytes,
                              placed.cold_size, rip_site_count, needs_metadata);
    if (needs_metadata && !metadata_published) {
        report_rip_map_failure(block, placed.mem, placed.code_size,
                               rip_site_count);
    }

    record_native_pc_maps(block, placed, metadata_published, rip_site_count);
    return publish_compiled_block(block, compiled_key, placed,
                                  metadata_published, rip_site_count);
}

} // namespace vitreo::cpu::jit
