// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file jit_direct_link.cpp
/// @brief Direct block linking and patching
///
/// Split out of jit_compiler.cpp by pure code motion; see that file for
/// the JIT register convention.

#include "jit_crash_breadcrumbs.hpp"

#include "jit_compiler.hpp"
#include "core/cpu/jit/core_jit_switches.hpp"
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
#include "../../memory/mem_watch.hpp"
#include "core/memory/write_watch_traps.hpp"
#include "core/math/host_fenv.hpp"
#include "core/base/parted_map.hpp"
#include "core/base/perf_window.hpp"
#include "core/cpu/decode/opcodes.hpp"  // inlinable perf_window_active_fast()
#include <vitreo/diagnostics.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <deque>
#include <unordered_map>
#include <vector>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <string_view>
#include <thread>
#include <sys/mman.h>
#include <pthread.h>
#include <unistd.h>

#include "core/cpu/jit/translation_store_stats.hpp"
#include <libkern/OSCacheControl.h>
#include <malloc/malloc.h>
#include "jit_compile_internal.hpp"

namespace vitreo::cpu::jit {

namespace {
/// VITREO_JIT_IR_LINK_MISS_PARTS (probe): which parts of
/// VITREO_JIT_IR_JCC_LINK_MISS_FLAGS apply. 1 JMP, 2 Jcc, 4 cold arm.
[[maybe_unused]] unsigned link_miss_parts() {
    static const unsigned parts = [] {
        const char* s = switches::core_jit::jit_ir_link_miss_parts.c_str();
        return (s != nullptr && *s != '\0')
            ? static_cast<unsigned>(std::strtoul(s, nullptr, 0)) : 7u;
    }();
    return parts;
}
}  // namespace

using namespace jit_detail;

namespace {

// DIAGNOSTIC: direct-link bookkeeping over time. `touch
// /tmp/vitreo-jit-link-stats` before launch and every JIT process prints its
// cumulative counters to stderr every 2 s. A marker file, not an environment
// variable: a store-launched guest does not reliably inherit the environment.
// Off (no marker) it costs one predictable branch per patch walk.
std::atomic<u64> g_patch_walks{0};
std::atomic<u64> g_patch_site_visits{0};
std::atomic<u64> g_patch_skip_current{0};
std::atomic<u64> g_patch_sites_recorded{0};
// Sites a walk could not patch, by reason: pin layout, dead source chunk,
// no entry, and target out of the B/BL imm26 (+-128 MiB) range.
std::array<std::atomic<u64>, 4> g_patch_rejects{};
std::atomic<u64> g_far_veneers{0};
std::array<std::atomic<u64>, 8> g_link_gen_bumps{};
// Precise unlinking (unlink_direct_links_overlapping): calls, sites failed
// closed, and patches that failed their own site closed as possibly stale.
std::atomic<u64> g_unlink_calls{0};
std::atomic<u64> g_unlinked_sites{0};
std::atomic<u64> g_patch_self_poisoned{0};

bool link_stats_on() noexcept {
    static const bool on = switches::core_jit::jit_link_stats_marker.present();
    return on;
}

void start_link_stats_sampler() noexcept {
    if (!link_stats_on()) return;
    std::thread([] {
        const auto t0 = std::chrono::steady_clock::now();
        for (;;) {
            std::this_thread::sleep_for(std::chrono::seconds(2));
            const double t = std::chrono::duration<double>(
                std::chrono::steady_clock::now() - t0).count();
            const JitCompileMemo::CompileMemoStats m =
                JitCompileMemo::compile_memo_stats();
            const auto ld = [](const std::atomic<u64>& a) {
                return static_cast<unsigned long long>(
                    a.load(std::memory_order_relaxed));
            };
            std::fprintf(
                stderr,
                "[jit-link-stats] pid=%d t=%.0f mask=%u patches=%llu walks=%llu "
                "visits=%llu skip_current=%llu gen=%u retire_seq=%llu "
                "fresh=%llu adopt=%llu memo_hits=%llu smc_purges=%llu "
                "bumps=%llu/%llu/%llu/%llu/%llu/%llu/%llu/%llu "
                "sites=%llu heap_mb=%.0f arena_mb=%.0f "
                "rejects=%llu/%llu/%llu/%llu far_veneers=%llu "
                "unlinks=%llu unlinked_sites=%llu self_poisoned=%llu\n",
                static_cast<int>(::getpid()), t, JitCompiler::link_edge_mask(),
                static_cast<unsigned long long>(stats::link_patches_performed()),
                ld(g_patch_walks), ld(g_patch_site_visits),
                ld(g_patch_skip_current),
                JitCompiler::link_generation_for_test(),
                static_cast<unsigned long long>(
                    JitCodeArena::s_arena_retire_seq.load(
                        std::memory_order_relaxed)),
                static_cast<unsigned long long>(m.fresh_emits),
                static_cast<unsigned long long>(m.cold_adoptions),
                static_cast<unsigned long long>(m.compile_hits),
                static_cast<unsigned long long>(m.smc_purges),
                ld(g_link_gen_bumps[0]), ld(g_link_gen_bumps[1]),
                ld(g_link_gen_bumps[2]), ld(g_link_gen_bumps[3]),
                ld(g_link_gen_bumps[4]), ld(g_link_gen_bumps[5]),
                ld(g_link_gen_bumps[6]), ld(g_link_gen_bumps[7]),
                ld(g_patch_sites_recorded),
                [] {
                    malloc_statistics_t heap{};
                    malloc_zone_statistics(nullptr, &heap);
                    return static_cast<double>(heap.size_in_use) / 1048576.0;
                }(),
                static_cast<double>(JitCodeArena::arena_bytes_used()) /
                    1048576.0,
                ld(g_patch_rejects[0]), ld(g_patch_rejects[1]),
                ld(g_patch_rejects[2]), ld(g_patch_rejects[3]),
                ld(g_far_veneers), ld(g_unlink_calls), ld(g_unlinked_sites),
                ld(g_patch_self_poisoned));
            // The translation store's own counters (warm mode counts them;
            // printing them through its env-gated log would re-key the store).
            namespace ts = tstats;
            const ts::Totals tt = ts::totals();
            const auto ev = [](ts::Event e) {
                return static_cast<unsigned long long>(ts::count(e));
            };
            std::fprintf(
                stderr,
                "[jit-store-stats] pid=%d t=%.0f compiles none=%llu memo=%llu "
                "store=%llu verified=%llu fresh=%llu fresh_ms=%.0f store_ms=%.0f "
                "decodes=%llu decode_ms=%.0f lookup=%llu hit=%llu miss=%llu "
                "miss_index_not_ready=%llu rej_mac=%llu rej_bytes=%llu "
                "rej_decode=%llu rej_shape=%llu rej_reloc=%llu rej_stub=%llu "
                "skip_not_image=%llu skip_seen=%llu skip_full=%llu "
                "fast_adopt=%llu fast_miss=%llu produced=%llu\n",
                static_cast<int>(::getpid()), t,
                static_cast<unsigned long long>(tt.compiles[0]),
                static_cast<unsigned long long>(tt.compiles[1]),
                static_cast<unsigned long long>(tt.compiles[2]),
                static_cast<unsigned long long>(tt.compiles[3]),
                static_cast<unsigned long long>(tt.compiles[4]),
                static_cast<double>(tt.compile_ns[4]) / 1e6,
                static_cast<double>(tt.compile_ns[2]) / 1e6,
                static_cast<unsigned long long>(tt.decodes),
                static_cast<double>(tt.decode_ns) / 1e6,
                ev(ts::Event::Lookup), ev(ts::Event::Hit),
                ev(ts::Event::MissNoRecord), ev(ts::Event::MissIndexNotReady),
                ev(ts::Event::RejectMac), ev(ts::Event::RejectBytes),
                ev(ts::Event::RejectDecode), ev(ts::Event::RejectShape),
                ev(ts::Event::RejectReloc), ev(ts::Event::RejectStub),
                ev(ts::Event::SkipNotImage), ev(ts::Event::SkipSeen),
                ev(ts::Event::SkipFull), ev(ts::Event::FastAdopt),
                ev(ts::Event::FastMiss), ev(ts::Event::Produced));
        }
    }).detach();
}
} // namespace

u32 JitCompiler::link_edge_mask() noexcept {
    static const u32 mask = [] {
        const char* env = switches::core_jit::jit_link_edges.c_str();
        if (env == nullptr || *env == '\0') return kDefaultLinkEdges;
        char* end = nullptr;
        const unsigned long parsed = std::strtoul(env, &end, 0);
        if (end == env || *end != '\0') return kDefaultLinkEdges;
        return static_cast<u32>(parsed);
    }();
    // First use of the mask is the first link decision in this process, so
    // the DIAGNOSTIC sampler (marker-gated, see start_link_stats_sampler)
    // starts here and reports the mask the process really runs with.
    static const bool sampler_started = [] {
        start_link_stats_sampler();
        return true;
    }();
    (void)sampler_started;
    return mask;
}

bool JitCompiler::backward_link_enabled() noexcept {
    static const bool on = switches::core_jit::jit_link_backward.enabled();
    return on;
}

bool JitCompiler::slot_edge_enabled(LinkEdge edge) noexcept {
    return link_edge_enabled(edge) ||
           (edge == LinkEdge::CallRel && image_emit_thread() &&
            switches::core_jit::jit_image_call_link.read_now());
}

bool JitCompiler::l1_always_present() noexcept {
    return switches::core_jit::jit_l1_always_present.read_now();
}

bool JitCompiler::hop_cap_tbnz() const noexcept {
    // Arena code reaches its cold part with TBNZ already (the linear64
    // guards), so a block whose cold part is out of TBNZ reach is declined
    // either way; the hop budget's TBNZ adds no new layout constraint.
    if (image_emit_thread()) {
        return switches::core_jit::jit_image_hop_cap_tbnz.read_now();
    }
    return switches::core_jit::jit_hop_cap_tbnz.read_now();
}

usize JitCompiler::emit_hop_cap_test(bool tbnz) {
    static_assert(kMaxLinkedHops == (1u << 12), "hop-cap bit 12 must match the limit");
    emit(arm64::add_w_imm(REG_LOOP_CTR, REG_LOOP_CTR, 1));
    if (!tbnz) emit(kHopCapTestWord);  // UBFX W4, W22, #12, #1
    const usize pos = m_code_buf.size();
    emit(0);  // TBNZ W22, #12 / CBNZ W4
    return pos;
}

u32 JitCompiler::hop_cap_branch(bool tbnz, usize pos, usize dest) {
    if (tbnz) {
        return arm64::tbnz(REG_LOOP_CTR, 12, cold_branch_disp(pos, dest, 14, "hop budget"));
    }
    return arm64::cbnz_w(4, static_cast<i32>(static_cast<i64>(dest) - static_cast<i64>(pos)) * 4);
}

bool JitCompiler::image_cold_link_fallback() const noexcept {
    return image_emit_thread() && !m_link_miss_flags.armed &&
           switches::core_jit::jit_image_cold_link_fallback.read_now() &&
           cold_arm_deferrable();
}

bool JitCompiler::arena_cold_link_fallback() const noexcept {
    // The image form's cold fallback, for the patched generation form: once
    // an edge is linked nothing after its B runs, yet the RIP publication and
    // the probe-tail branch (or a whole inline probe) after it sat in the hot
    // lines of every block, 4-16 words per direct edge. Failing a slot closed
    // rewrites its MOVZ, never its B, and the patcher reads only the B's
    // opcode, so where the fallback lives is free. A slot whose link-miss
    // flag store must run before the fallback keeps it inline, as images do.
    // VITREO_JIT_IR_JCC_LINK_MISS_FLAGS: an armed link-miss record store
    // moves into the cold arm with the rest of the fallback
    // (emit_linked_tail_continue), so it no longer pins the fallback inline.
    static const bool miss_cold =
        switches::core_jit::jit_ir_jcc_link_miss_flags.enabled() &&
        (link_miss_parts() & 4u) != 0;
    // An armed slot takes the cold arm even with VITREO_JIT_COLD_LINK_FALLBACK
    // set to 0: kept inline, the fallback would carry a copy of the
    // record store after the B of BOTH Jcc exits, so moving the record off
    // the executed path grew the hot lines by a word per block on net
    // (bigskew +0.47% hot bytes, +0.47% time).
    if (image_emit_thread() || !cold_arm_deferrable()) return false;
    if (m_link_miss_flags.armed) return miss_cold;
    if (switches::core_jit::jit_cold_link_fallback.read_now()) return true;

    // Short generated functions often have a direct call every few
    // instructions. Keep the generation guard and patchable B adjacent to
    // the body, but put the unlinked RIP publication and probe out of line.
    // Clean images retain their existing layout and store policy.
    if (!m_memory.is_linear() || !split_cold_for_block(m_block_is_64bit) ||
        !switches::core_jit::jit_generated_cold_link_fallback.read_now()) {
        return false;
    }
    GuestImageIdentity image{};
    return !m_memory.images().lookup_clean(m_block_start_addr, 1, image);
}

void JitCompiler::emit_image_link_slot(u64 target, bool backward_edge,
                                       std::vector<ColdArmEntry>& cold_fallback) {
    AttrScope attr_scope(*this, EmitAttribution::ExitLink);
    // Translation images (translation_image.hpp): image code is never
    // patched after build_image_payload, so a slot there is valid exactly
    // while the process-wide image token is (current_link_token: nonzero
    // until any image is withdrawn, then 0 for good). One CBZ on the token
    // replaces the generation MOVZ/EOR/CBNZ, and everything a failed or
    // unpatched slot runs -- RIP publication and the L1 probe -- is the
    // caller's cold arm. Patched steady state: LDR + CBZ(not taken) + B.
    // Flag-neutral, like the generation form.
    emit(arm64::ldr_w_uoff(17, REG_JIT_CTX, JIT_CTX_OFF_IMAGE_LINK_TOKEN >> 2));
    const usize token_miss = m_code_buf.size();
    // gen_offset names the CBZ, so build_image_payload sees the token LDR
    // just before it and knows the slot needs no guard rewrite.
    const u32 gen_offset = static_cast<u32>(token_miss * sizeof(u32));
    emit(0);  // CBZ W17, fallback
    cold_fallback.push_back({token_miss, [this, token_miss](i32 disp) {
        const usize to = token_miss + static_cast<usize>(disp / 4);
        return arm64::cbz_w(17, cold_branch_disp(token_miss, to, 19,
                                                 "image link token fallback"));
    }});
    if (backward_edge) {
        // The same counted hop budget as the generation form.
        const bool tbnz = hop_cap_tbnz();
        const usize hop_cap = emit_hop_cap_test(tbnz);
        cold_fallback.push_back({hop_cap, [this, hop_cap, tbnz](i32 disp) {
            const usize to = hop_cap + static_cast<usize>(disp / 4);
            return tbnz ? hop_cap_branch(true, hop_cap, to)
                        : arm64::cbnz_w(4, cold_branch_disp(hop_cap, to, 19,
                                                            "image link hop budget"));
        }});
    }
    const usize patch = m_code_buf.size();
    emit(0);  // B target once build_image_payload links it, else B fallback
    cold_fallback.push_back({patch, [this, patch](i32 disp) {
        const usize to = patch + static_cast<usize>(disp / 4);
        return arm64::b_imm(cold_branch_disp(patch, to, 26, "image link fallback"));
    }});
    m_emit_links.push_back(JitCompileMemo::DirectLinkMeta{
        static_cast<u32>(patch * sizeof(u32)), gen_offset, target});
}

bool JitCompiler::emit_direct_link_slot(u64 target, LinkEdge edge,
                                        std::vector<ColdArmEntry>* cold_fallback) {
    AttrScope attr_scope(*this, EmitAttribution::ExitLink);
    if (m_stack_entry_load_proof) return false;
    if (!s_jit_link_enabled.load(std::memory_order_acquire)) return false;
    if (!slot_edge_enabled(edge)) return false;

    // FORWARD EDGES ONLY, and no hop budget -- those two facts are one fact.
    // A patched chain built solely from forward edges has strictly increasing
    // block-start RIPs, so it terminates without a counted budget; every guest
    // cycle contains at least one edge with target <= source start, and that
    // edge keeps the counted L1 probe, which is what returns the chain to
    // execute() for thread control and bounds JitCodeArena::ArenaReadLease holds.
    //
    // Do NOT "fix" this by counting forward hops here as 5be713ad tried:
    // counting forward hops was measured not to be what restored presents.
    //
    // The other half of that warning -- that a budget's CMP clobbers NZCV, and
    // this slot is emitted on Carried edges whose whole purpose is to carry
    // live PSTATE into the successor's Jcc -- is no longer true of the budget
    // itself. emit_cont_tail_stub_body replaced its CMP with
    // LDR/ADD/STR/EOR #0xFFF/CBZ, every one of which is flag-neutral, and has
    // used it on the backward L1-probe tail since. So a BACKWARD edge can now
    // carry a slot: it pays the same counted budget the probe pays, in the
    // same five flag-neutral instructions, and skips the ~20-instruction hash
    // probe around it.
    //
    // This matters because a backward edge is the hot one. A loop's closing
    // Jcc is backward by definition, so before this every iteration of every
    // guest loop that crossed a block boundary paid the full probe, no matter
    // which LinkEdge classes were enabled -- which is why the class mask
    // measured flat on tools/stress branchy.
    const bool backward_edge = (target <= m_block_start_addr);
    if (backward_edge && !backward_link_enabled()) return false;

    if (cold_fallback != nullptr && image_cold_link_fallback()) {
        emit_image_link_slot(target, backward_edge, *cold_fallback);
        if (stats::report_enabled()) stats::record_link_slot(static_cast<u32>(edge));
        return false;
    }

    // Until patched -- and again after any SMC / arena generation bump -- the
    // guard falls through to whatever the caller emits next (RIP publication
    // and the L1 probe tail). Patched steady state: LDR + MOVZ + EOR +
    // CBNZ(not taken) + B target, entering the successor's linked entry with
    // pins and (when carry == Carried) live PSTATE intact.
    //
    // MOVZ deliberately limits direct publication to generations <= 65535.
    // The runtime comparison remains full-width, so after the process crosses
    // that horizon old sites fail closed and new sites stay unpatched. Like
    // the preceding full-u32 design, link generations assume the process does
    // not survive 2^32 invalidation events and wrap back to an old identity.
    //
    // Flag-neutral by construction: EOR and CBNZ neither write nor read NZCV,
    // so nothing in this sequence disturbs a Carried edge.
    // Counted hop budget, backward edges only. Forward-only chains have
    // strictly increasing block-start RIPs and cannot cycle, so they still
    // need no counter; every guest cycle contains at least one backward edge,
    // and this is now where that edge is counted. Same register, same cap as
    // the probe tail, so the two paths cannot disagree about how close a
    // chain is to returning to execute().
    //
    // It goes ahead of the guard: the guard, MOVZ, EOR, CBNZ and B are then
    // the forward slot's five words, and try_patch_direct_link turns the
    // first into `B target` (VITREO_JIT_LINK_HEAD_PATCH). A linked loop edge
    // runs ADD; TBNZ; B, not seven words, and still counts every hop. The
    // fallback takes the count back first (the return value asks the caller
    // to): its probe tail counts the same hop.
    // shared_body::place_transfer matches the guard-first form, word by word.
    usize hop_cap_pos = static_cast<usize>(-1);
    const bool hop_tbnz = hop_cap_tbnz();
    const bool budget_first = backward_edge && !m_guard_first_slot;
    if (budget_first) hop_cap_pos = emit_hop_cap_test(hop_tbnz);

    constexpr u32 gen_off =
        static_cast<u32>(offsetof(JitContext, link_generation));
    static_assert((gen_off & 3) == 0);
    static_assert((gen_off >> 2) < 4096);
    emit(arm64::ldr_w_uoff(17, REG_JIT_CTX, gen_off >> 2));

    const u32 gen_offset = static_cast<u32>(m_code_buf.size() * sizeof(u32));
    emit(arm64::movz_w(3, 0));
    emit(arm64::eor_w(3, 3, 17));
    const usize gen_miss = m_code_buf.size();
    emit(0);  // CBNZ W3, fallthrough
    if (backward_edge && !budget_first) hop_cap_pos = emit_hop_cap_test(hop_tbnz);

    const u32 patch_offset = static_cast<u32>(m_code_buf.size() * sizeof(u32));
    emit(0);  // Atomically patched B target, initially B fallthrough

    m_emit_links.push_back(JitCompileMemo::DirectLinkMeta{patch_offset, gen_offset, target});
    if (stats::report_enabled()) stats::record_link_slot(static_cast<u32>(edge));
    if (cold_fallback != nullptr && arena_cold_link_fallback()) {
        // Every fallback branch goes to the caller's cold arm.
        cold_fallback->push_back({gen_miss, [this, gen_miss](i32 disp) {
            const usize to = gen_miss + static_cast<usize>(disp / 4);
            return arm64::cbnz_w(3, cold_branch_disp(gen_miss, to, 19,
                                                     "direct-link generation fallback"));
        }});
        if (hop_cap_pos != static_cast<usize>(-1)) {
            cold_fallback->push_back({hop_cap_pos, [this, hop_cap_pos, hop_tbnz](i32 disp) {
                const usize to = hop_cap_pos + static_cast<usize>(disp / 4);
                return hop_tbnz ? hop_cap_branch(true, hop_cap_pos, to)
                                : arm64::cbnz_w(4, cold_branch_disp(hop_cap_pos, to, 19,
                                                                    "direct-link hop budget"));
            }});
        }
        const usize patch = patch_offset / sizeof(u32);
        cold_fallback->push_back({patch, [this, patch](i32 disp) {
            const usize to = patch + static_cast<usize>(disp / 4);
            return arm64::b_imm(cold_branch_disp(patch, to, 26,
                                                 "direct-link initial fallback"));
        }});
        return budget_first;
    }

    const usize fallthrough = m_code_buf.size();
    m_code_buf[gen_miss] = arm64::cbnz_w(
        3, cold_branch_disp(gen_miss, fallthrough, 19,
                            "direct-link generation fallback"));
    if (hop_cap_pos != static_cast<usize>(-1)) {
        m_code_buf[hop_cap_pos] =
            hop_tbnz ? hop_cap_branch(true, hop_cap_pos, fallthrough)
                     : arm64::cbnz_w(4, cold_branch_disp(hop_cap_pos, fallthrough, 19,
                                                         "direct-link hop budget"));
    }
    m_code_buf[patch_offset / sizeof(u32)] = arm64::b_imm(
        cold_branch_disp(patch_offset / sizeof(u32), fallthrough, 26,
                         "direct-link initial fallback"));
    return budget_first;
}

void restore_all_link_heads_for_bump() noexcept;
void fail_inline_conts_for_bump() noexcept;

void JitCompiler::bump_link_generation(u32 reason) noexcept {
    s_link_generation.fetch_add(1, std::memory_order_acq_rel);
    // A patched head bypasses the generation compare: put every one back.
    restore_all_link_heads_for_bump();
    // So does an inline CALL continuation (it has no guard at all): a bump
    // means guest code may have changed anywhere.
    fail_inline_conts_for_bump();
    s_predictor_epoch.fetch_add(1, std::memory_order_acq_rel);
    // Every slot just failed closed; a retargeted B.cond has no guard of its
    // own, so it goes back to its slot before anything else runs here.
    undo_jcc_retargets(nullptr);
    if (link_stats_on()) {
        g_link_gen_bumps[reason & 7].fetch_add(1, std::memory_order_relaxed);
    }
}

bool JitCompiler::reset_links_for_lost_writes(u64 unpurged_generation) noexcept {
    // Threads that slept through the same burst wake together: the first one
    // resets for all of them, and the rest see that here.
    static std::mutex resetting;
    std::lock_guard<std::mutex> lock(resetting);
    if (m_memory.links_failed_through() >= unpurged_generation) return false;
    const u64 through = m_memory.executable_generation();
    bump_link_generation(4);
    m_memory.note_links_failed_through(through);
    return true;
}

void JitCompiler::remember_patched_target(GuestAddr lo, GuestAddr hi) {
    auto& targets = m_patched_targets_since_sync;
    targets.emplace_back(lo, hi);
    if (targets.size() < m_compact_patched_targets_at) return;
    merge_targets_into_pages(targets);
    m_compact_patched_targets_at =
        std::max(kCompactPatchedTargetsAt, targets.size() * 2);
}

void JitCompiler::merge_targets_into_pages(
    std::vector<std::pair<GuestAddr, GuestAddr>>& targets) {
    if (targets.empty()) return;
    constexpr GuestAddr kPage = 0x1000;
    for (auto& [from, to] : targets) {
        from &= ~(kPage - 1);
        to = (to + kPage - 1) & ~(kPage - 1);
    }
    std::ranges::sort(targets);
    usize kept = 0;
    for (usize i = 1; i < targets.size(); ++i) {
        if (targets[i].first <= targets[kept].second) {
            targets[kept].second = std::max(targets[kept].second, targets[i].second);
        } else {
            targets[++kept] = targets[i];
        }
    }
    targets.resize(kept + 1);
}

namespace {

// ---- Precise unlinking on guest code writes -------------------------------
// Every patched direct-link site, filed under each 4 KiB guest page its
// TARGET translated. A guest write fails closed exactly the sites whose
// target bytes it overlaps (unlink_direct_links_overlapping), where it used
// to bump the process-wide link generation and fail every site closed.
//
// The race this has to close: a writer's observer unlinks BEFORE GuestMemory
// publishes the write event, so a thread that has not consumed the event yet
// may still hold the stale translation in its cache and patch an edge into
// it after the unlink ran. Every unlink therefore also enters a short ring,
// stamped with a sequence number, and a patch checks the ring for an unlink
// after its thread's last sync that overlaps its target, failing its own
// site closed if it finds one (or if the ring wrapped past that sync).
struct LinkedSite {
    u32* gen_site{nullptr};
    u32* branch_site{nullptr};
    u32 branch_word{0};
    u64 source_generation{0};
    GuestAddr target_lo{0};
    GuestAddr target_hi{0};  // exclusive
    const void* target_code{nullptr};
    /// Word written at gen_site to fail the site closed; 0 = MOVZ W3,#0 (a
    /// link guard). VITREO_JIT_CALL_CONT_INLINE sites: B to the ordinary
    /// continuation, written over the continuation's first word.
    u32 fail_word{0};
};
struct UnlinkRecord {
    u64 seq{0};
    GuestAddr lo{0};
    GuestAddr hi{0};  // exclusive
};
constexpr usize kUnlinkRing = 512;  // power of two
constexpr GuestAddr kLinkPage = 0x1000;
JitLeafLock g_linked_mu;
// Page -> records. A flat vector, not a node per site: the registry must not
// add an allocation per linked edge (test_jit_memory_footprint.cpp), and a
// page's bucket is short, so the re-patch dedupe scan is cheap next to the
// patch's own W^X flips and icache flushes.
//
// Millions of them are held in a large program, and read only when a page is
// written: a filed record is packed, and a bucket grows by a quarter.
class LinkedBucket {
public:
    [[nodiscard]] usize size() const noexcept { return m_sites.size(); }
    [[nodiscard]] bool empty() const noexcept { return m_sites.empty(); }
    [[nodiscard]] LinkedSite at(GuestAddr page, usize i) const noexcept {
        const Filed& f = m_sites[i];
        const GuestAddr lo = page + static_cast<GuestAddr>(static_cast<i64>(f.lo_from_page));
        return LinkedSite{f.gen_site, f.gen_site + f.branch_words, f.branch_word,
                          unpack_code_generation(f.source_generation), lo, lo + f.target_bytes,
                          f.target_code, f.fail_word};
    }
    void add(GuestAddr page, const LinkedSite& s) {
        if (m_sites.size() == m_sites.capacity()) {
            m_sites.reserve(m_sites.size() + m_sites.size() / 4 + 2);
        }
        m_sites.push_back(Filed{
            s.gen_site, s.target_code, pack_code_generation(s.source_generation), s.branch_word,
            static_cast<i32>(static_cast<i64>(s.target_lo - page)),
            static_cast<u32>(s.target_hi - s.target_lo), s.fail_word,
            static_cast<i32>(s.branch_site - s.gen_site)});
    }
    /// The last one takes its place.
    void drop(usize i) noexcept {
        m_sites[i] = m_sites.back();
        m_sites.pop_back();
    }
    /// Drop the records of retired code, and the room they took.
    void drop_dead() {
        std::erase_if(m_sites, [](const Filed& f) {
            return !JitCodeArena::arena_code_live(
                f.gen_site, unpack_code_generation(f.source_generation));
        });
        if (m_sites.capacity() > m_sites.size() + m_sites.size() / 4 + 2) m_sites.shrink_to_fit();
    }

private:
    struct Filed {
        u32* gen_site;
        const void* target_code;
        u32 source_generation;  ///< pack_code_generation
        u32 branch_word;
        i32 lo_from_page;       ///< negative on a target's later pages
        u32 target_bytes;
        u32 fail_word;
        i32 branch_words;       ///< branch_site, from gen_site
    };
    static_assert(sizeof(Filed) == 40);
    std::vector<Filed> m_sites;
};
PartedMap<GuestAddr, LinkedBucket> g_linked_by_page;
std::array<UnlinkRecord, kUnlinkRing> g_unlink_ring{};
std::atomic<u64> g_unlink_seq{0};  // written under g_linked_mu
/// Every live VITREO_JIT_CALL_CONT_INLINE site, for the bump walk (they are
/// filed in g_linked_by_page as well, for ranged unlinks). Under g_linked_mu.
/// Each holds the "translated code here" mark of the pages its bytes lie in:
/// no block need ever have been compiled there, and a store to an unmarked
/// page tells nobody.
struct InlineContSite {
    LinkedSite site;
    GuestMemory* memory{nullptr};
};
/// A deque: growing it never copies what is already there under the lock.
std::deque<InlineContSite> g_inline_cont_sites;
usize g_inline_cont_sweep{0};

/// Nothing is read on the strength of the answer, so the code word needs no
/// order: it is cold, and an acquire would hold up everything after it.
[[nodiscard]] bool site_record_live(const LinkedSite& s) noexcept {
    return JitCodeArena::arena_code_live(s.gen_site, s.source_generation) &&
           __atomic_load_n(s.branch_site, __ATOMIC_RELAXED) == s.branch_word;
}

template <typename F>
void for_pages_of(GuestAddr lo, GuestAddr hi, F&& f) {
    for (GuestAddr page = lo & ~(kLinkPage - 1); page < hi; page += kLinkPage) f(page);
}

/// Not under g_linked_mu: a page's last release takes the code-page locks.
template <typename Sites>
void release_inline_cont_pages(const Sites& gone) {
    for (const InlineContSite& s : gone) {
        s.memory->release_jit_code_range(s.site.target_lo, s.site.target_hi);
    }
}
std::atomic<u64> g_inline_cont_registered{0};
std::atomic<u64> g_inline_cont_failed_unlink{0};
std::atomic<u64> g_inline_cont_failed_bump{0};
std::atomic<u64> g_inline_cont_failed_stale{0};

[[nodiscard]] bool ranges_overlap(GuestAddr a_lo, GuestAddr a_hi,
                                  GuestAddr b_lo, GuestAddr b_hi) noexcept {
    return a_lo < b_hi && b_lo < a_hi;
}

/// Whether an unlink with sequence > `since` overlapped [lo, hi). A ring
/// that no longer reaches back to `since` answers yes: fail closed.
/// Caller holds g_linked_mu.
[[nodiscard]] bool unlinked_since_locked(u64 since, GuestAddr lo,
                                         GuestAddr hi) noexcept {
    const u64 now = g_unlink_seq.load(std::memory_order_relaxed);
    if (now <= since) return false;
    if (now - since > kUnlinkRing) return true;
    for (u64 s = since + 1; s <= now; ++s) {
        const UnlinkRecord& r = g_unlink_ring[s & (kUnlinkRing - 1)];
        if (ranges_overlap(r.lo, r.hi, lo, hi)) return true;
    }
    return false;
}

/// Where register_linked_site_locked looks next. Under g_linked_mu.
u64 g_linked_sweep{0};

/// File `site` under every page of its target. A re-patch of the same site
/// replaces its record; each new record looks at an old one, and at further
/// ones as long as what it finds is dead: the source code died (retired
/// chunks never write their sites again) or the site has since been patched
/// elsewhere.
void register_linked_site_locked(const LinkedSite& site) {
    for (GuestAddr page = site.target_lo & ~(kLinkPage - 1);
         page < site.target_hi; page += kLinkPage) {
        LinkedBucket& bucket = g_linked_by_page[page];
        // No per-push dedupe: a page of many small blocks makes that scan
        // quadratic in the page's edges (measured on tools/jit_bench cold).
        // A stale duplicate is harmless -- unlinking checks the site still
        // holds the branch it recorded. Nor a sweep of the whole list as it
        // doubles: every look reads a word of cold code memory, 10-30 ms for
        // the page of a popular function, with every thread that links
        // waiting for the lock. Going on after a dead one keeps them at half
        // or less even when every new record kills an old one: with half of
        // them dead a record drops one on average. A page whose records all
        // live, which is a program reaching new code, pays for one look.
        for (int i = 0; i < 8 && bucket.size() >= 64; ++i) {
            g_linked_sweep += 0x9E3779B97F4A7C15ull;
            const usize at = (g_linked_sweep >> 32) % bucket.size();
            if (site_record_live(bucket.at(page, at))) break;
            bucket.drop(at);
        }
        bucket.add(page, site);
    }
}

void write_movz_w(u32* site, u8 reg, u16 value) noexcept {
    site[0] = arm64::movz_w(reg, value);
}

// LDR X16, #8 (LDR literal, 64-bit; Arm ARM C6.2.168): the far-branch
// veneer's first word, loading the entry stored two words later.
constexpr u32 kFarBranchLdrX16 = 0x58000000u | (2u << 5) | 16u;

// An island stub is immutable after publication. Many distinct sources
// in the same chunk call the same host entry. Cache that jump, but keep
// registration, patching and invalidation per source. A chunk gets a new
// generation on every reuse, so a recycled island cannot hit an old key.
struct FarBranchSlot {
    u64 generation;
    const void* target;
    u32* code;
};

FarBranchSlot* far_branch_slot(u64 generation, const void* target) noexcept {
    constexpr usize bits = 12;
    constexpr usize count = usize{1} << bits;
    // Only threads that actually patch out-of-range branches pay for
    // the table. Allocation failure leaves the ordinary island path.
    static thread_local std::unique_ptr<FarBranchSlot[]> slots{
        new (std::nothrow) FarBranchSlot[count]{}};
    if (!slots) return nullptr;
    const u64 key = reinterpret_cast<uintptr_t>(target) >> 4;
    const usize index = (key * 0x9E3779B97F4A7C15ull) >> (64 - bits);
    return &slots[index ^ (generation & (count - 1))];
}

// ---- Mid-block Jcc retarget -------------------------------------------------
// A hot B.cond whose target is a forward slot's guard word -- nothing before
// it: no lazy-flag stub store -- reaches the
// successor's linked entry through four words that, while the slot is
// current, only load, compare and branch. Patching the B.cond itself to that
// entry is the same edge without them. It is valid exactly while the slot
// is: every event that fails the slot closed (a link-generation bump, the
// target's chunk retiring, a residency withdrawal of the target) restores
// the original B.cond, which branches to the guard again.
constexpr u32 kLinkGuardLdr = arm64::ldr_w_uoff(
    17, REG_JIT_CTX, static_cast<u32>(offsetof(JitContext, link_generation)) >> 2);
// The arena restores a patched head (VITREO_JIT_LINK_HEAD_PATCH) to this word
// whenever a site fails closed (MOVZ #0) or its target's chunk retires.
[[maybe_unused]] const bool g_link_guard_head_registered =
    (JitCodeArena::set_link_guard_head(kLinkGuardLdr), true);
bool link_head_patch_on() noexcept {
    static const bool on = switches::core_jit::jit_link_head_patch.enabled();
    return on;
}

// B.cond (Arm ARM C6.2.26): 0101 0100 imm19 0 cond; bit 4 set is BC.cond.
// CBZ/CBNZ (C6.2.47/46): sf 011010 op imm19 Rt. Both keep imm19 in bits
// 23:5 and everything else in bits 31:24 and 4:0.
constexpr bool is_b_cond(u32 w) noexcept {
    return (w & 0xFF000010u) == 0x54000000u || (w & 0x7E000000u) == 0x34000000u;
}
constexpr i64 b_cond_bytes(u32 w) noexcept {
    return static_cast<i64>(static_cast<i32>(w << 8) >> 13) * 4;
}
constexpr u32 b_cond_to(u32 w, i64 bytes) noexcept {
    return (w & 0xFF00001Fu) | ((static_cast<u32>(bytes >> 2) & 0x7FFFFu) << 5);
}
constexpr bool b_cond_reaches(i64 bytes) noexcept {
    return (bytes & 3) == 0 && bytes >= -(i64{1} << 20) && bytes < (i64{1} << 20);
}

/// What reaches one slot, whose generation word is the key it is filed under.
/// A slot has at most a few B.cond words reaching it (the Carried path has
/// one); extras stay unpatched. All are in the slot's own block. Kept small:
/// a large program has hundreds of thousands.
struct JccRetargetSlot {
    struct Branch {
        i32 at{0};      ///< words from the key to the B.cond; 0 = none
        i32 target{0};  ///< words from the B.cond to the code it was patched to; 0 = unpatched
    };
    u32 generation{0};  ///< pack_code_generation of the block's chunk
    std::array<Branch, 2> c{};

    [[nodiscard]] static u32* bcond(u32* key, const Branch& b) noexcept { return key + b.at; }
    /// A B.cond reaches 1 MiB, and the code it was sent to starts near the
    /// entry it reaches.
    [[nodiscard]] static const void* target(u32* key, const Branch& b) noexcept {
        return b.target == 0 ? nullptr : key + b.at + b.target;
    }
    [[nodiscard]] bool live(const u32* key) const noexcept {
        return JitCodeArena::arena_code_live(key, unpack_code_generation(generation));
    }
};
static_assert(sizeof(JccRetargetSlot) == 20);
JitLeafLock g_retarget_mu;
PartedMap<u32*, JccRetargetSlot> g_retarget_slots;
/// Slots by the target code a B.cond was patched to, so withdrawing one
/// target visits only its own edges. A slot whose B.cond moved to another
/// target, or was already undone, may stay in a bucket; undo skips it.
PartedMap<const void*, std::vector<u32*>> g_retarget_live;
std::atomic<usize> g_retarget_slot_count{0};
std::atomic<u64> g_retarget_candidates{0};
std::atomic<u64> g_retarget_patches{0};
std::atomic<u64> g_retarget_undos{0};

/// A few slots of dead blocks at a time. Going over all of them whenever their
/// number had doubled held g_retarget_mu for tens of milliseconds.
void prune_dead_retargets_locked() {
    g_retarget_slots.sweep_some(8, [](u32* key, const JccRetargetSlot& slot) {
        return !slot.live(key);
    });
}

/// Undo what sent @p b to @p only (null = to anything). Under g_retarget_mu.
void undo_retarget_locked(u32* key, const JccRetargetSlot& slot,
                          JccRetargetSlot::Branch& b, const void* only) noexcept {
    const void* const target = JccRetargetSlot::target(key, b);
    if (target == nullptr || (only != nullptr && target != only)) return;
    if (slot.live(key)) {
        // Its original target: the slot's guard, the word before the key.
        u32* const at = JccRetargetSlot::bcond(key, b);
        const i64 bytes = reinterpret_cast<intptr_t>(key - 1) - reinterpret_cast<intptr_t>(at);
        if (JitCodeArena::arena_write_word_if_live(at, unpack_code_generation(slot.generation),
                                                   b_cond_to(*at, bytes))) {
            g_retarget_undos.fetch_add(1, std::memory_order_relaxed);
        }
    }
    b.target = 0;
}

} // namespace

void JitCompiler::note_jcc_retarget_candidates(u8* mem, u32 hot_bytes,
                                               u64 chunk_generation) {
    struct Guard { const u32* guard; u32* gen_site; };
    std::array<Guard, 16> guards{};
    usize n_guards = 0;
    for (const JitCompileMemo::DirectLinkMeta& link : m_emit_links) {
        // LDR; MOVZ (gen); EOR; CBNZ; B. A call slot (BL) has another shape. A
        // backward slot has this one behind its hop budget, and no branch
        // reaches its guard past the budget: the scan below files none.
        if (link.gen_offset < 4 || link.patch_offset != link.gen_offset + 12) continue;
        auto* gen_site = reinterpret_cast<u32*>(mem + link.gen_offset);
        const u32 patch = *reinterpret_cast<const u32*>(mem + link.patch_offset);
        if (gen_site[-1] != kLinkGuardLdr || (patch & 0xFC000000u) != 0x14000000u) continue;
        if (n_guards == guards.size()) break;
        guards[n_guards++] = Guard{gen_site - 1, gen_site};
    }
    if (n_guards == 0) return;
    // Found before the lock, which every compiling thread takes: a block that
    // has nothing to file does not need it.
    struct Reach { u32* gen_site; i32 at; };
    std::array<Reach, 32> reaches{};
    usize n_reaches = 0;
    auto* const words = reinterpret_cast<u32*>(mem);
    for (u32 i = 0; i < hot_bytes / sizeof(u32); ++i) {
        const u32 w = words[i];
        if (!is_b_cond(w)) continue;
        const u32* reached = words + i + b_cond_bytes(w) / 4;
        for (usize g = 0; g < n_guards; ++g) {
            if (reached != guards[g].guard || n_reaches == reaches.size()) continue;
            reaches[n_reaches++] = Reach{guards[g].gen_site,
                                         static_cast<i32>(words + i - guards[g].gen_site)};
        }
    }
    if (n_reaches == 0) return;
    std::lock_guard<JitLeafLock> lock(g_retarget_mu);
    for (usize r = 0; r < n_reaches; ++r) g_retarget_slots.prefetch(reaches[r].gen_site);
    for (usize r = 0; r < n_reaches; ++r) {
        JccRetargetSlot& slot = g_retarget_slots[reaches[r].gen_site];
        if (slot.generation != pack_code_generation(chunk_generation)) {
            slot = JccRetargetSlot{};  // a dead block's slot at this address
            slot.generation = pack_code_generation(chunk_generation);
        }
        for (JccRetargetSlot::Branch& b : slot.c) {
            if (b.at != 0) continue;
            b.at = reaches[r].at;
            g_retarget_candidates.fetch_add(1, std::memory_order_relaxed);
            break;
        }
    }
    prune_dead_retargets_locked();
    g_retarget_slot_count.store(g_retarget_slots.size(), std::memory_order_release);
}

void JitCompiler::retarget_jcc_into(u32* gen_site, const void* target_code,
                                    void* entry, u32 gen) noexcept {
    if (g_retarget_slot_count.load(std::memory_order_acquire) == 0 ||
        !jcc_retarget_enabled()) {
        return;
    }
    std::lock_guard<JitLeafLock> lock(g_retarget_mu);
    // A bump between the slot's publication and here already ran (or is
    // waiting on this mutex to run) its undo: never patch a stale slot.
    if (s_link_generation.load(std::memory_order_acquire) != gen) return;
    JccRetargetSlot* const found = g_retarget_slots.find(gen_site);
    if (found == nullptr) return;
    JccRetargetSlot& slot = *found;
    if (!slot.live(gen_site)) return;
    for (JccRetargetSlot::Branch& b : slot.c) {
        if (b.at == 0) continue;
        u32* const at = JccRetargetSlot::bcond(gen_site, b);
        const i64 bytes = reinterpret_cast<intptr_t>(entry) - reinterpret_cast<intptr_t>(at);
        const i64 to_code =
            reinterpret_cast<intptr_t>(target_code) - reinterpret_cast<intptr_t>(at);
        if (!b_cond_reaches(bytes) || (to_code & 3) != 0 || to_code == 0 ||
            to_code != static_cast<i32>(to_code)) {
            continue;
        }
        const u32 want = b_cond_to(*at, bytes);
        const bool same = JccRetargetSlot::target(gen_site, b) == target_code;
        if (*at == want && same) continue;
        jit_set_writable(true);
        __atomic_store_n(at, want, __ATOMIC_RELEASE);
        jit_set_writable(false);
        sys_icache_invalidate(at, sizeof(u32));
        if (!same) g_retarget_live[target_code].push_back(gen_site);
        b.target = static_cast<i32>(to_code / 4);
        // Retiring the target restores the B.cond, as it poisons the slot.
        const i64 guard = reinterpret_cast<intptr_t>(gen_site - 1) - reinterpret_cast<intptr_t>(at);
        JitCodeArena::arena_note_incoming_link(target_code, at,
                                               unpack_code_generation(slot.generation), at,
                                               b_cond_to(want, guard));
        g_retarget_patches.fetch_add(1, std::memory_order_relaxed);
    }
}

void JitCompiler::undo_jcc_retargets(const void* target_code) noexcept {
    if (g_retarget_slot_count.load(std::memory_order_acquire) == 0) return;
    std::lock_guard<JitLeafLock> lock(g_retarget_mu);
    const auto undo_slots = [target_code](const std::vector<u32*>& keys) {
        for (u32* key : keys) {
            JccRetargetSlot* const found = g_retarget_slots.find(key);
            if (found == nullptr) continue;
            for (JccRetargetSlot::Branch& b : found->c) {
                undo_retarget_locked(key, *found, b, target_code);
            }
        }
    };
    if (target_code == nullptr) {
        g_retarget_live.for_each(
            [&](const void*, const std::vector<u32*>& keys) { undo_slots(keys); });
        g_retarget_live.clear();
        return;
    }
    const std::vector<u32*>* const keys = g_retarget_live.find(target_code);
    if (keys == nullptr) return;
    undo_slots(*keys);
    g_retarget_live.erase(target_code);
}

void JitCompiler::unlink_own_direct_sites() noexcept {
    s_predictor_epoch.fetch_add(1, std::memory_order_acq_rel);
    // The B.cond retargets of these slots first: they bypass the guard.
    if (g_retarget_slot_count.load(std::memory_order_acquire) != 0) {
        m_direct_patch_targets.for_each([](GuestAddr, DirectPatchTarget& entry) {
            // Per target: a thread that ran a whole program has hundreds of
            // thousands, and the others publish in the meantime.
            std::lock_guard<JitLeafLock> lock(g_retarget_mu);
            entry.for_each([&](const DirectPatchSite& site) {
                if (site.code == nullptr) return;
                auto* gen_site = reinterpret_cast<u32*>(
                    static_cast<u8*>(site.code) + site.gen_offset);
                JccRetargetSlot* const slot = g_retarget_slots.find(gen_site);
                if (slot == nullptr) return;
                for (JccRetargetSlot::Branch& b : slot->c) {
                    undo_retarget_locked(gen_site, *slot, b, nullptr);
                }
            });
        });
    }
    m_direct_patch_targets.for_each([](GuestAddr, DirectPatchTarget& entry) {
        entry.for_each([](const DirectPatchSite& site) {
            if (site.code == nullptr) return;
            (void)JitCodeArena::arena_write_word_if_live(
                reinterpret_cast<u32*>(static_cast<u8*>(site.code) +
                                       site.gen_offset),
                site.arena_generation, arm64::movz_w(3, 0));
        });
    });
}

void JitCompiler::jcc_retarget_stats(ColdResidencyStats& out) noexcept {
    out.retarget_candidates = g_retarget_candidates.load(std::memory_order_relaxed);
    out.retargets = g_retarget_patches.load(std::memory_order_relaxed);
    out.retarget_undos = g_retarget_undos.load(std::memory_order_relaxed);
}

u64 JitCompiler::unlink_sequence() noexcept {
    return g_unlink_seq.load(std::memory_order_acquire);
}

usize JitCompiler::unlink_direct_links_overlapping(GuestAddr addr, usize size,
                                                   bool writer,
                                                   bool epoch_only_on_hit) noexcept {
    if (writer && !epoch_only_on_hit) {
        s_predictor_epoch.fetch_add(1, std::memory_order_acq_rel);
    }
    if (size == 0) return 0;
    const GuestAddr lo = addr;
    const GuestAddr hi = addr + size < addr ? ~GuestAddr{0} : addr + size;
    std::vector<LinkedSite> hit;
    {
        std::lock_guard<JitLeafLock> lock(g_linked_mu);
        if (writer) {
            const u64 seq = g_unlink_seq.load(std::memory_order_relaxed) + 1;
            g_unlink_ring[seq & (kUnlinkRing - 1)] = UnlinkRecord{seq, lo, hi};
            g_unlink_seq.store(seq, std::memory_order_release);
        }
        if (!g_linked_by_page.empty()) {
            // A target spans at most a few pages and is filed under each of
            // them, so walking the written pages finds every overlapping one.
            for (GuestAddr page = lo & ~(kLinkPage - 1); page < hi;
                 page += kLinkPage) {
                if (LinkedBucket* const found = g_linked_by_page.find(page)) {
                    LinkedBucket& bucket = *found;
                    for (usize i = 0; i < bucket.size();) {
                        const LinkedSite site = bucket.at(page, i);
                        if (ranges_overlap(site.target_lo, site.target_hi, lo, hi)) {
                            hit.push_back(site);
                            bucket.drop(i);
                        } else {
                            ++i;
                        }
                    }
                    if (bucket.empty()) g_linked_by_page.erase(page);
                }
                if (page + kLinkPage < page) break;  // top of the space
            }
        }
    }
    g_unlink_calls.fetch_add(1, std::memory_order_relaxed);
    if (hit.empty()) return 0;
    // A predictor may hold the host entry of a target failed closed here.
    if (writer && epoch_only_on_hit) {
        s_predictor_epoch.fetch_add(1, std::memory_order_acq_rel);
    }
    // Outside the registry lock: arena_write_word_if_live takes the chunk
    // mutex. Failing a site closed is always safe, so a race with a re-patch
    // can only cost that edge a later re-patch; a site whose branch was
    // re-patched to another target meanwhile was validated against this
    // unlink by its own patcher (the ring), so it is left alone.
    for (const LinkedSite& s : hit) {
        if (__atomic_load_n(s.branch_site, __ATOMIC_ACQUIRE) != s.branch_word) {
            continue;
        }
        if (JitCodeArena::arena_write_word_if_live(
                s.gen_site, s.source_generation,
                s.fail_word != 0 ? s.fail_word : arm64::movz_w(3, 0))) {
            if (s.fail_word != 0) {
                g_inline_cont_failed_unlink.fetch_add(1, std::memory_order_relaxed);
            }
            g_unlinked_sites.fetch_add(1, std::memory_order_relaxed);
        }
    }
    // A retargeted mid-block B.cond into one of these targets bypasses the
    // guard entirely; it goes back to its slot now, not at a later bump.
    const void* last = nullptr;
    for (const LinkedSite& s : hit) {
        // Null is a continuation: nothing is retargeted to one, and to
        // undo_jcc_retargets it means every target.
        if (s.target_code == nullptr || s.target_code == last) continue;
        last = s.target_code;
        undo_jcc_retargets(s.target_code);
    }
    return hit.size();
}

void JitCompiler::try_patch_direct_link(const CompiledBlock& block) {
    patch_direct_sites(block, /*all=*/true, {});
}

void JitCompiler::try_patch_direct_link(const CompiledBlock& block,
                                       std::span<const DirectPatchSite> own_sites) {
    patch_direct_sites(block, /*all=*/false, own_sites);
}

void JitCompiler::patch_direct_sites(const CompiledBlock& block, bool all,
                                     std::span<const DirectPatchSite> own_sites) {
    DirectPatchTarget* const found = m_direct_patch_targets.find(block.guest_addr);
    if (found == nullptr || found->empty() || block.code == nullptr ||
        block.requires_protection_lease) {
        return;
    }
    DirectPatchTarget& entry = *found;
    // A target whose guest extent is unknown could not be unlinked by the
    // write that rewrites it (unlink_direct_links_overlapping): leave its
    // edges on the generic tail.
    if (block.guest_size == 0) return;
    // Patching writes arena bytes: hold the lease so neither the source nor
    // the target chunk can be recycled under the write, and validate both
    // under it. A closed gate simply leaves the edge for a later publish.
    JitCodeArena::ArenaReadLease patch_lease;
    if (!patch_lease) return;
    if (!JitCodeArena::arena_code_live(block.code, block.arena_generation)) {
        return;
    }

    void* const target_link = block.link_entry();
    const u32 gen = s_link_generation.load(std::memory_order_relaxed);
    // The compact site embeds its expected generation in one MOVZ. Never
    // truncate: after the 16-bit horizon, leaving the existing full-width
    // guard in place fails closed to the generic L1 path for the remaining
    // non-wrapping lifetime of the generation counter.
    if (gen > std::numeric_limits<u16>::max()) return;
    const bool count_stats = link_stats_on();
    if (count_stats) g_patch_walks.fetch_add(1, std::memory_order_relaxed);
    const auto patch_site = [&](const DirectPatchSite& site) {
        if (count_stats) {
            g_patch_site_visits.fetch_add(1, std::memory_order_relaxed);
        }
        void* const src_code = site.code;
        if (!src_code) return;
        const auto reject = [&](usize reason) {
            if (count_stats) {
                g_patch_rejects[reason].fetch_add(1, std::memory_order_relaxed);
            }
        };
        if (site.expected_pin_layout != block.pin_layout) return reject(0);
        // The source chunk may have been retired since the site was
        // recorded; synchronize_arena_generation() drops such sites at the
        // next dispatcher entry, but this publish can run before it.
        if (!JitCodeArena::arena_code_live(src_code, site.arena_generation)) {
            return reject(1);
        }
        auto* gen_site = reinterpret_cast<u32*>(
            static_cast<u8*>(src_code) + site.gen_offset);
        auto* branch_site = reinterpret_cast<u32*>(
            static_cast<u8*>(src_code) + site.patch_offset);
        // A native guest-CALL site is a BL from the moment it is emitted
        // (emit_linked_call_continue) and enters the callee's landing pad,
        // which pushes the continuation frame its RET returns through; every
        // other site is a B to the linked entry. The opcode is the record:
        // it survives split relocation, memo sharing and re-patching.
        const bool call_site = (branch_site[0] & 0xFC000000u) == 0x94000000u;
        void* const target_entry = call_site ? block.call_entry() : target_link;
        if (target_entry == nullptr) return reject(2);
        const auto bytes_to = [&](const void* to) {
            return static_cast<i64>(reinterpret_cast<intptr_t>(to) -
                                    reinterpret_cast<intptr_t>(branch_site));
        };
        const auto reachable = [](i64 bytes) {  // B/BL imm26: +-128 MiB
            return (bytes & 3) == 0 && bytes >= -(i64{1} << 27) &&
                   bytes < (i64{1} << 27);
        };
        i64 branch_bytes = bytes_to(target_entry);
        if (!reachable(branch_bytes)) {
            // Out of range: branch to a far-branch veneer in the source's own
            // chunk instead, `LDR X16, #8; BR X16; .quad entry`. X16 is what
            // the L1 probe tail enters a linked entry through as well, and
            // neither instruction touches NZCV, X0 or X30 (a BL site's
            // return address), so the target sees exactly a probe hop.
            // Reuse the veneer this site already reaches when it still names
            // this entry, so a re-patch after a generation bump costs no
            // island space.
            const auto matches = [&](const u32* candidate) {
                return JitCodeArena::in_far_branch_island(src_code, candidate) &&
                       candidate[0] == kFarBranchLdrX16 &&
                       candidate[1] == arm64::br(16) &&
                       *reinterpret_cast<void* const*>(candidate + 2) == target_entry;
            };
            const u32 current = branch_site[0];
            u32* veneer = nullptr;
            if ((current & 0x7C000000u) == 0x14000000u) {  // B or BL
                const i64 imm = static_cast<i64>(
                    static_cast<i32>(current << 6) >> 6) * 4;
                auto* const reached = reinterpret_cast<u32*>(
                    reinterpret_cast<u8*>(branch_site) + imm);
                if (matches(reached)) veneer = reached;
            }
            FarBranchSlot* slot = nullptr;
            if (veneer == nullptr) {
                slot = far_branch_slot(site.arena_generation, target_entry);
                if (slot && slot->generation == site.arena_generation &&
                    slot->target == target_entry && matches(slot->code)) {
                    veneer = slot->code;
                }
            }
            if (veneer == nullptr) {
                veneer = static_cast<u32*>(JitCodeArena::alloc_far_branch(
                    src_code, site.arena_generation, 4 * sizeof(u32)));
                if (veneer == nullptr) return reject(3);
                // Complete and visible before any branch can reach it.
                jit_set_writable(true);
                veneer[0] = kFarBranchLdrX16;
                veneer[1] = arm64::br(16);
                *reinterpret_cast<void**>(veneer + 2) = target_entry;
                jit_set_writable(false);
                sys_icache_invalidate(veneer, 4 * sizeof(u32));
                if (slot) *slot = {site.arena_generation, target_entry, veneer};
                if (count_stats) {
                    g_far_veneers.fetch_add(1, std::memory_order_relaxed);
                }
            }
            branch_bytes = bytes_to(veneer);
            if (!reachable(branch_bytes)) return reject(3);
        }
        // Already current: the branch reaches this very entry and the guard
        // admits the current generation. Rewriting it costs two W^X flips,
        // two icache flushes, and a re-registration of the incoming link,
        // per site, on every publish that touches a popular target. That
        // cost is quadratic in a callee's caller count. A browser compile
        // thread spent a quarter of its time here with CALL rel links on.
        const u32 want_branch = call_site
            ? arm64::bl_imm(static_cast<i32>(branch_bytes))
            : arm64::b_imm(static_cast<i32>(branch_bytes));
        if (branch_site[0] == want_branch &&
            gen_site[0] == arm64::movz_w(3, static_cast<u16>(gen))) {
            if (count_stats) {
                g_patch_skip_current.fetch_add(1, std::memory_order_relaxed);
            }
            return;
        }
        // The target's cache entry is not the lifetime of a direct edge. An
        // LRU eviction may drop the cache's final code-page reference while
        // this source and its embedded host branch remain executable. Retain
        // the target pages independently before publishing the patch so any
        // later rewrite still invalidates the link generation. Retained once
        // per target: a second site into the same target, or a re-patch
        // after a generation bump, finds its pages already held and only
        // widens the bound if the target grew.
        const GuestAddr target_end = block.guest_addr + block.guest_size;
        if (block.guest_size > entry.retained_bytes) {
            constexpr GuestAddr kInPage = 0xFFF;
            const GuestAddr first_new =
                entry.retained_bytes == 0
                    ? block.guest_addr & ~kInPage
                    : (block.guest_addr + entry.retained_bytes + kInPage) & ~kInPage;
            for (GuestAddr page = first_new; page < target_end; page += 0x1000) {
                (void)m_memory.retain_jit_code_page(page, 0);
            }
            entry.retained_bytes = block.guest_size;
            m_memory.add_jit_code_lines(block.guest_addr, target_end);
        }
        if (block.delegate_insns) {
            m_retained_target_insns[block.guest_addr] = block.delegate_insns;
        }
        // Publish the single-instruction direct branch first and the matching
        // generation last. The old generation cannot reach a partly-published
        // edge, and a future generation bump fails closed to the generic tail.
        // The branch is flushed before the generation is written; one write
        // window covers both (this thread runs no arena code in between).
        jit_set_writable(true);
        branch_site[0] = want_branch;
        sys_icache_invalidate(branch_site, sizeof(u32));
        write_movz_w(gen_site, 3, static_cast<u16>(gen));
        jit_set_writable(false);
        sys_icache_invalidate(gen_site, sizeof(u32));
        // A later write to the target's guest bytes must fail this site
        // closed: file it, unless an unlink this thread has not consumed yet
        // already covered those bytes, in which case the translation being
        // linked may be the stale one and the site goes back to failing
        // closed right now (see the registry comment above).
        bool stale = false;
        {
            const GuestAddr lo = block.guest_addr;
            const GuestAddr hi = block.guest_addr + block.guest_size;
            std::lock_guard<JitLeafLock> lock(g_linked_mu);
            stale = unlinked_since_locked(m_unlink_seq_at_sync, lo, hi);
            if (!stale) {
                register_linked_site_locked(LinkedSite{
                    gen_site, branch_site, want_branch, site.arena_generation,
                    lo, hi, block.code});
            }
        }
        if (stale) {
            jit_set_writable(true);
            write_movz_w(gen_site, 3, 0);
            jit_set_writable(false);
            sys_icache_invalidate(gen_site, sizeof(u32));
            g_patch_self_poisoned.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        m_patched_since_sync = true;
        remember_patched_target(block.guest_addr,
                                block.guest_addr + block.guest_size);
        // VITREO_JIT_LINK_HEAD_PATCH: a slot (LDR; MOVZ; EOR; CBNZ; B, a
        // backward edge's hop budget ahead of it) whose guard is current
        // becomes `B entry` at its LDR, so the linked edge executes one word
        // instead of five. Valid exactly
        // while the guard would pass: every fail-closed write of the MOVZ
        // (arena_write_word_if_live), a retiring target chunk and a link
        // generation bump put kLinkGuardLdr back first.
        // Retiring the target's chunk must fail this site closed again. Filed
        // before any head patch, so a retirement from here on restores the
        // head; one that already ran is caught by the target check below.
        JitCodeArena::arena_note_incoming_link(block.code, src_code,
                                 site.arena_generation, gen_site);
        const u32 gen_word = arm64::movz_w(3, static_cast<u16>(gen));
        if (!call_site && link_head_patch_on() &&
            site.patch_offset == site.gen_offset + 12 &&
            gen_site[-1] == kLinkGuardLdr) {
            const i64 head_bytes = branch_bytes + 16;
            if (reachable(head_bytes)) {
                (void)JitCodeArena::arena_patch_link_head(
                    gen_site - 1, site.arena_generation,
                    arm64::b_imm(static_cast<i32>(head_bytes)), gen_site,
                    gen_word, block.code, block.arena_generation,
                    s_link_generation, gen);
            }
        }
        // VITREO_JIT_CALL_HEAD_PATCH: the same for a native-CALL slot (LDR;
        // MOVZ; EOR; CBNZ; BL, push already done), except that the head
        // branches to the BL itself: the BL's own return address is what the
        // callee's RET X4 returns to. Restored by the same fail-closed paths.
        if (call_site && JitCompiler::call_head_patch_on() &&
            site.patch_offset == site.gen_offset + 12 &&
            gen_site[-1] == kLinkGuardLdr) {
            (void)JitCodeArena::arena_patch_link_head(
                gen_site - 1, site.arena_generation, arm64::b_imm(16),
                gen_site, gen_word, block.code, block.arena_generation,
                s_link_generation, gen);
        }
        stats::record_link_patch();
        // Only after the slot is current: the B.cond is that slot's edge.
        if (!call_site) retarget_jcc_into(gen_site, block.code, target_link, gen);
    };
    if (all) {
        entry.for_each(patch_site);
    } else {
        for (const DirectPatchSite& site : own_sites) patch_site(site);
    }
}

void JitCompiler::audit_direct_links() noexcept {
    if (m_block_cache == nullptr) return;
    // Current translation (code pointer) of every recorded target.
    std::unordered_map<const void*, int> current;  // code -> tier (unused)
    m_direct_patch_targets.for_each([&](GuestAddr target, DirectPatchTarget&) {
        const BasicBlock* b = m_block_cache->lookup(target);
        if (b != nullptr && b->compiled_code != nullptr) current[b->compiled_code] = 1;
    });
    const u32 gen = s_link_generation.load(std::memory_order_relaxed);
    enum { kLinkedCur, kLinkedCurHead, kLinkedStale, kFailed, kUnpatched, kNoTarget,
           kDeadSrc, kOldSrc, kN };
    u64 n[kN] = {};
    JitCodeArena::ArenaReadLease lease;
    m_direct_patch_targets.for_each([&](GuestAddr target, DirectPatchTarget& entry) {
        const BasicBlock* tb = m_block_cache->lookup(target);
        const void* tlink = tb ? tb->compiled_link_code : nullptr;
        const void* tcall = tb ? tb->compiled_call_code : nullptr;
        entry.for_each([&](const DirectPatchSite& site) {
            if (site.code == nullptr) return;
            if (!lease || !JitCodeArena::arena_code_live(site.code, site.arena_generation)) {
                ++n[kDeadSrc];
                return;
            }
            if (current.find(site.code) == current.end()) {
                ++n[kOldSrc];
                return;
            }
            const auto* gen_site = reinterpret_cast<const u32*>(
                static_cast<const u8*>(site.code) + site.gen_offset);
            const auto* br = reinterpret_cast<const u32*>(
                static_cast<const u8*>(site.code) + site.patch_offset);
            const u32 w = __atomic_load_n(br, __ATOMIC_ACQUIRE);
            const u32 op = w & 0xFC000000u;
            i64 disp = static_cast<i64>(static_cast<i32>(w << 6) >> 6) * 4;
            const u8* dest = reinterpret_cast<const u8*>(br) + disp;
            const u32 g = *gen_site;
            const bool movz = (g & 0xFFE0001Fu) == (arm64::movz_w(3, 0) & 0xFFE0001Fu);
            const u32 imm = (g >> 5) & 0xFFFFu;
            const bool guard_ok = movz && imm != 0 && imm == (gen & 0xFFFFu);
            const bool head = (gen_site[-1] & 0xFC000000u) == 0x14000000u;
            if (tb == nullptr || tlink == nullptr) { ++n[kNoTarget]; return; }
            if (op != 0x14000000u && op != 0x94000000u) { ++n[kUnpatched]; return; }
            const bool to_cur = dest == tlink || dest == tcall;
            if (!guard_ok && !head) {
                ++n[to_cur ? kFailed : kUnpatched];
                return;
            }
            if (to_cur) ++n[head ? kLinkedCurHead : kLinkedCur];
            else ++n[kLinkedStale];
        });
    });
    std::fprintf(stderr,
                 "[jit-link-audit] gen=%u current_blocks=%zu linked_cur=%llu "
                 "linked_cur_head=%llu linked_stale=%llu failed=%llu unpatched=%llu "
                 "no_target=%llu dead_src=%llu old_src=%llu\n",
                 gen, current.size(),
                 (unsigned long long)n[kLinkedCur], (unsigned long long)n[kLinkedCurHead],
                 (unsigned long long)n[kLinkedStale], (unsigned long long)n[kFailed],
                 (unsigned long long)n[kUnpatched], (unsigned long long)n[kNoTarget],
                 (unsigned long long)n[kDeadSrc], (unsigned long long)n[kOldSrc]);
}

usize JitCompiler::direct_patch_site_count_for_test(GuestAddr target) const {
    const DirectPatchTarget* const entry = m_direct_patch_targets.find(target);
    return entry == nullptr ? 0 : entry->size();
}

namespace {
// The pin layouts the program's blocks use: a handful. Appended under the
// lock, read without it; index 0 stands for "no more room".
std::array<std::atomic<u64>, 1024> g_link_pin_layouts{};
std::atomic<u32> g_link_pin_layout_count{1};
JitLeafLock g_link_pin_layouts_mu;
}  // namespace

u16 JitCompiler::link_pin_layout_index(u64 layout) noexcept {
    static thread_local u16 last = 0;
    if (last != 0 && g_link_pin_layouts[last].load(std::memory_order_relaxed) == layout) {
        return last;
    }
    const auto look = [&](u32 from, u32 to) {
        for (u32 i = from; i < to; ++i) {
            if (g_link_pin_layouts[i].load(std::memory_order_relaxed) == layout) return i;
        }
        return 0u;
    };
    u32 count = g_link_pin_layout_count.load(std::memory_order_acquire);
    u32 at = look(1, count);
    if (at == 0) {
        std::lock_guard<JitLeafLock> lock(g_link_pin_layouts_mu);
        const u32 now = g_link_pin_layout_count.load(std::memory_order_relaxed);
        at = look(count, now);
        if (at == 0 && now < g_link_pin_layouts.size()) {
            g_link_pin_layouts[now].store(layout, std::memory_order_relaxed);
            g_link_pin_layout_count.store(now + 1, std::memory_order_release);
            at = now;
        }
    }
    if (at != 0) last = static_cast<u16>(at);
    return static_cast<u16>(at);
}

u64 JitCompiler::link_pin_layout(u16 index) noexcept {
    return g_link_pin_layouts[index].load(std::memory_order_relaxed);
}

void JitCompiler::remember_direct_link(const CompiledBlock& block) {
    const auto it = m_direct_links.find(block.guest_addr);
    if (it == m_direct_links.end() || block.code == nullptr) {
        return;
    }
    // An adopted block is re-linked every time this thread re-adopts it
    // (e.g. after LRU eviction). Recording the same sites again would make
    // the targets' lists grow without bound: every duplicate is walked by
    // every try_patch_direct_link. The same code has the same edges.
    if (!m_recorded_link_sources.insert(
            RecordedSource{block.code, block.arena_generation})) {
        return;
    }
    for (const JitCompileMemo::DirectLinkMeta& meta : it->second) {
        // The last byte of the address space: nothing runs there.
        if (!m_direct_patch_targets.is_key(meta.target)) continue;
        DirectPatchTarget& entry = m_direct_patch_targets[meta.target];
        if (!entry.push(DirectPatchSite{block.code, block.pin_layout,
                                        block.arena_generation, meta.patch_offset,
                                        meta.gen_offset})) {
            continue;  // the edge stays on its probe
        }
        if (link_stats_on()) {
            g_patch_sites_recorded.fetch_add(1, std::memory_order_relaxed);
        }
    }
}

void JitCompiler::release_patch_target_retains(GuestAddr target,
                                               DirectPatchTarget& entry) noexcept {
    if (entry.retained_bytes != 0) {
        for (GuestAddr page = target & ~GuestAddr{0xFFF};
             page < target + entry.retained_bytes; page += 0x1000) {
            m_memory.release_jit_code_page(page);
        }
        entry.retained_bytes = 0;
    }
    if (!m_retained_target_insns.empty()) m_retained_target_insns.erase(target);
}

void JitCompiler::release_direct_link_targets() noexcept {
    m_direct_patch_targets.for_each([this](GuestAddr target, DirectPatchTarget& entry) {
        release_patch_target_retains(target, entry);
    });
}

// VITREO_JIT_LINK_HEAD_PATCH: every patched head is a registered linked site
// (try_patch_direct_link registers before it patches the head).
void restore_all_link_heads_for_bump() noexcept {
    static const bool call_heads =
        switches::core_jit::jit_call_head_patch.enabled();
    if (!link_head_patch_on() && !call_heads) return;
    std::vector<LinkedSite> heads;
    {
        std::lock_guard<JitLeafLock> lock(g_linked_mu);
        g_linked_by_page.for_each([&](GuestAddr page, const LinkedBucket& bucket) {
            for (usize i = 0; i < bucket.size(); ++i) {
                const LinkedSite s = bucket.at(page, i);
                // A continuation has no guard: the word ahead of it belongs to
                // the part ahead, which may end in a B of its own.
                if (s.fail_word != 0) continue;
                if ((__atomic_load_n(s.gen_site - 1, __ATOMIC_ACQUIRE) &
                     0xFC000000u) == 0x14000000u) {
                    heads.push_back(s);
                }
            }
        });
    }
    for (const LinkedSite& s : heads) {
        (void)JitCodeArena::arena_write_word_if_live(
            s.gen_site - 1, s.source_generation, kLinkGuardLdr);
    }
}


u64 JitCompiler::inline_cont_registered_for_test() noexcept {
    return g_inline_cont_registered.load(std::memory_order_relaxed);
}

usize JitCompiler::inline_cont_live_for_test() noexcept {
    std::lock_guard<JitLeafLock> lock(g_linked_mu);
    usize live = 0;
    for (const InlineContSite& s : g_inline_cont_sites) {
        live += site_record_live(s.site);
    }
    return live;
}

usize JitCompiler::link_records_for_test() noexcept {
    usize n = 0;
    {
        std::lock_guard<JitLeafLock> lock(g_linked_mu);
        g_linked_by_page.for_each([&](GuestAddr, LinkedBucket& b) { n += b.size(); });
        n += g_inline_cont_sites.size();
    }
    std::lock_guard<JitLeafLock> lock(g_retarget_mu);
    return n + g_retarget_slots.size() + g_retarget_live.size();
}

void JitCompiler::drop_dead_link_records() {
    constexpr usize kParts = decltype(g_linked_by_page)::kParts;
    for (usize part = 0; part < kParts; ++part) {
        std::lock_guard<JitLeafLock> lock(g_linked_mu);
        g_linked_by_page.trim_part(part, [](LinkedBucket& bucket) {
            bucket.drop_dead();
            return bucket.empty();
        });
    }
    std::vector<InlineContSite> gone;
    for (usize at = 0;;) {
        gone.clear();
        {
            std::lock_guard<JitLeafLock> lock(g_linked_mu);
            for (usize looks = 0; looks < 4096 && at < g_inline_cont_sites.size(); ++looks) {
                InlineContSite& s = g_inline_cont_sites[at];
                if (JitCodeArena::arena_code_live(s.site.gen_site, s.site.source_generation)) {
                    ++at;
                    continue;
                }
                gone.push_back(s);
                s = g_inline_cont_sites.back();
                g_inline_cont_sites.pop_back();
            }
            if (at >= g_inline_cont_sites.size()) g_inline_cont_sites.shrink_to_fit();
        }
        release_inline_cont_pages(gone);
        std::lock_guard<JitLeafLock> lock(g_linked_mu);
        if (at >= g_inline_cont_sites.size()) break;
    }
    for (usize part = 0; part < kParts; ++part) {
        std::lock_guard<JitLeafLock> lock(g_retarget_mu);
        g_retarget_slots.trim_part(part, [](u32* key, const JccRetargetSlot& slot) {
            return !slot.live(key);
        });
        g_retarget_slot_count.store(g_retarget_slots.size(), std::memory_order_release);
    }
    for (usize part = 0; part < kParts; ++part) {
        std::lock_guard<JitLeafLock> lock(g_retarget_mu);
        g_retarget_live.trim_part(part, [](std::vector<u32*>& keys) {
            std::erase_if(keys, [](u32* key) { return g_retarget_slots.find(key) == nullptr; });
            return keys.empty();
        });
    }
}

void forget_inline_cont_sites(const GuestMemory* memory) noexcept {
    std::lock_guard<JitLeafLock> lock(g_linked_mu);
    std::erase_if(g_inline_cont_sites, [memory](const InlineContSite& s) {
        return s.memory == memory;
    });
}

void fail_inline_conts_for_bump() noexcept {
    std::deque<InlineContSite> sites;
    {
        std::lock_guard<JitLeafLock> lock(g_linked_mu);
        sites.swap(g_inline_cont_sites);
    }
    for (const InlineContSite& entry : sites) {
        const LinkedSite& s = entry.site;
        if (__atomic_load_n(s.branch_site, __ATOMIC_ACQUIRE) != s.branch_word) {
            continue;
        }
        if (JitCodeArena::arena_write_word_if_live(s.gen_site,
                                                   s.source_generation,
                                                   s.fail_word)) {
            g_inline_cont_failed_bump.fetch_add(1, std::memory_order_relaxed);
        }
    }
    release_inline_cont_pages(sites);
}

namespace {
// VITREO_JIT_CONT_STATS=1: inline-continuation counters at exit (diagnostic).
struct InlineContStatsAtExit {
    ~InlineContStatsAtExit() {
        const char* e = std::getenv("VITREO_JIT_CONT_STATS");
        if (e == nullptr || e[0] != '1') return;
        std::fprintf(stderr,
                     "[jit] inline CALL continuations: filed %llu, failed by "
                     "write %llu, by bump %llu, stale at filing %llu\n",
                     static_cast<unsigned long long>(g_inline_cont_registered.load()),
                     static_cast<unsigned long long>(g_inline_cont_failed_unlink.load()),
                     static_cast<unsigned long long>(g_inline_cont_failed_bump.load()),
                     static_cast<unsigned long long>(g_inline_cont_failed_stale.load()));
    }
} g_inline_cont_stats_at_exit;
}  // namespace

void JitCompiler::cont_register_sites(u8* mem, bool split, u32 split_bytes,
                                      u32 cold_delta_bytes,
                                      u64 chunk_generation) {
    if (m_inline_conts.empty()) return;
    static std::once_flag teardown_hook_once;
    std::call_once(teardown_hook_once, [] {
        GuestMemory::set_teardown_hook(&JitCompileMemo::forget_guest_memory);
    });
    for (const InlineCont& ic : m_inline_conts) {
        if (ic.stub == static_cast<usize>(-1)) continue;
        const auto place = [&](usize words) -> u32 {
            const u32 bytes = static_cast<u32>(words * sizeof(u32));
            return split ? split_placed_offset(bytes, split_bytes,
                                               cold_delta_bytes)
                         : bytes;
        };
        const u32 first_off = place(ic.first_word);
        const u32 stub_off = place(ic.stub);
        u32* const first = reinterpret_cast<u32*>(mem + first_off);
        const i64 disp = static_cast<i64>(stub_off) - static_cast<i64>(first_off);
        assert(disp > -(i64{1} << 27) && disp < (i64{1} << 27));
        LinkedSite site{first, first, __atomic_load_n(first, __ATOMIC_ACQUIRE),
                        chunk_generation, ic.lo, ic.hi, nullptr};
        site.fail_word = arm64::b_imm(static_cast<i32>(disp));
        bool stale = false;
        std::vector<InlineContSite> gone;
        m_memory.retain_jit_code_range(ic.lo, ic.hi);
        {
            std::lock_guard<JitLeafLock> lock(g_linked_mu);
            stale = unlinked_since_locked(m_cont_unlink_seq, ic.lo, ic.hi) ||
                    s_link_generation.load(std::memory_order_acquire) !=
                        m_cont_link_gen;
            if (!stale) {
                register_linked_site_locked(site);
                // Drop dead sites a few at a time. Going over all of them
                // whenever their number had doubled took 40 ms of a frame
                // with every other compiling thread waiting on the lock.
                for (u32 k = 0; k < 4 && !g_inline_cont_sites.empty(); ++k) {
                    if (g_inline_cont_sweep >= g_inline_cont_sites.size()) {
                        g_inline_cont_sweep = 0;
                    }
                    InlineContSite& old = g_inline_cont_sites[g_inline_cont_sweep];
                    if (site_record_live(old.site)) {
                        ++g_inline_cont_sweep;
                        continue;
                    }
                    gone.push_back(old);
                    old = g_inline_cont_sites.back();
                    g_inline_cont_sites.pop_back();
                }
                g_inline_cont_sites.push_back({site, &m_memory});
                g_inline_cont_registered.fetch_add(1, std::memory_order_relaxed);
            }
        }
        if (stale) gone.push_back({site, &m_memory});
        release_inline_cont_pages(gone);
        if (stale) {
            g_inline_cont_failed_stale.fetch_add(1, std::memory_order_relaxed);
            (void)JitCodeArena::arena_write_word_if_live(first, chunk_generation,
                                                         site.fail_word);
        }
    }
}

} // namespace vitreo::cpu::jit
