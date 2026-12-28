// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file jit_translation_image.cpp
/// @brief The compiler side of shared translation images (translation_image.hpp):
///        image-mode emission for the builder, and adoption of an image's block on a
///        dispatcher miss without copying or finalizing it.

#include "jit_compiler.hpp"
#include "core_jit_switches.hpp"
#include "jit_code_arena.hpp"
#include "jit_emit_internal.hpp"
#include "jit_helpers.hpp"
#include "jit_split_layout.hpp"
#include "translation_image.hpp"
#include "translation_store.hpp"
#include "jit_host_helpers.hpp"
#include "core/memory/guest_memory.hpp"

#include <vitreo/hash.hpp>

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <limits>

namespace vitreo::cpu::jit {

bool JitCompiler::image_tierup_enabled() noexcept {
    static const bool on = switches::core_jit::jit_image_tierup.enabled();
    return on;
}

std::atomic<u64> JitCompiler::s_image_tierup_bypassed{0};

bool JitCompiler::image_count_first_enabled() noexcept {
    static const bool on = switches::core_jit::jit_image_count_first.enabled();
    return on;
}

std::atomic<u64> JitCompiler::s_image_count_first_bypassed{0};

bool JitCompiler::image_split_enabled() noexcept {
    static const bool on = switches::core_jit::jit_image_split.enabled();
    return on;
}

JitCompiler::RipSiteSource JitCompiler::rip_sites_of(StoredEmission& em, GuestAddr start_addr,
                                                     bool is_64bit,
                                                     std::vector<LeanVariantRange>& lean) {
    lean.clear();
    for (const StoredEmission::LeanRange& r : em.lean_ranges) {
        lean.push_back({static_cast<usize>(r.begin), static_cast<usize>(r.end), r.owner});
    }
    RipSiteSource from;
    from.start_addr = start_addr;
    from.is_64bit = is_64bit;
    from.arm_pos = em.insn_arm_pos;
    from.arm_end = em.insn_arm_end;
    from.rips = em.insn_rips;
    from.flags = em.insn_flag_recovery;
    from.rsp_undo = em.insn_rsp_undo;
    from.plans = em.stencil_flag_recovery;
    from.lean = lean;
    for (u8 guest = 0; guest < 16; ++guest) from.pins.host_reg[guest] = em.pin_arm[guest];
    return from;
}

bool JitCompiler::compile_for_image(const BasicBlock& block, StoredEmission& out) {
    struct ImageScope {
        ImageScope() { JitCompiler::set_image_emit_thread(true); }
        ~ImageScope() { JitCompiler::set_image_emit_thread(false); }
    } scope;
    m_image_captured = false;
    m_image_shareable = false;
    m_compile_source_changed = false;
    m_force_no_omit = false;
    m_retry_no_omit = false;
    m_force_no_elide = false;
    m_retry_no_elide = false;
    m_retry_tier0 = false;
    // compile()'s retries, with "captured" standing for "compiled".
    (void)compile_attempt(block);
    if (!m_image_captured && m_retry_tier0) {
        (void)compile_attempt(block);
        m_retry_tier0 = false;
    }
    if (!m_image_captured && m_retry_no_omit) {
        m_retry_no_omit = false;
        m_force_no_omit = true;
        (void)compile_attempt(block);
        m_force_no_omit = false;
    }
    if (!m_image_captured && m_retry_no_elide) {
        m_retry_no_elide = false;
        m_force_no_elide = true;
        (void)compile_attempt(block);
        m_force_no_elide = false;
    }
    if (!m_image_captured) m_image_decline = 8;
    if (!m_image_captured || !m_image_shareable) return false;
    // A fault in the block must find its instruction, and the image can give
    // the block no other table than its own.
    std::vector<LeanVariantRange> lean;
    std::vector<u8> map;
    const RipSiteSource from =
        rip_sites_of(m_image_capture, block.start_addr, block.is_64bit, lean);
    if (const u32 sites = collect_rip_sites(from, false, 0, 0, m_rip_sites_scratch);
        sites != 0 &&
        !pack_jit_rip_map(static_cast<u32>(m_image_capture.words.size() * sizeof(u32)),
                          m_rip_sites_scratch.data(), sites, from.pins, 0, 0, map)) {
        m_image_decline = 9;
        return false;
    }
    out = m_image_capture;
    return true;
}

void JitCompiler::image_identity(bool is_64bit, u64& cfg_hash, u64& pin_layout,
                                 u32& ir_policy_out, u32& flags) {
    if (m_ts_cfg_hash == 0) m_ts_cfg_hash = TranslationStore::config_hash(m_cfg) | 1;
    cfg_hash = m_ts_cfg_hash;
    BasicBlock probe;
    probe.is_64bit = is_64bit;
    pin_layout = select_pin_layout(probe).id;
    ir_policy_out = ir_policy();
    // The emitter-selecting flags of ts_fill_key.
    u32 f = 0;
    if (is_64bit) f |= StoredKey::Is64;
    if (m_cfg.native_ud2_enabled) f |= StoredKey::NativeUd2;
    if (m_cfg.forward_join_state_enabled) f |= StoredKey::ForwardJoin;
    if (m_cfg.native_callret_enabled) f |= StoredKey::NativeCallRet;
    if (m_cfg.shadow_ret_enabled) f |= StoredKey::ShadowRet;
    if (m_cfg.shadow_call_ind_enabled) f |= StoredKey::ShadowCallInd;
    if (m_cfg.shadow_rspidx_enabled) f |= StoredKey::ShadowRspIdx;
    if (m_cfg.linear64_jit_view) f |= StoredKey::Linear64JitView;
    if (inchain_thunks_codegen()) f |= StoredKey::InchainThunks;
    if (s_jit_link_enabled.load(std::memory_order_acquire)) f |= StoredKey::LinkEnabled;
    if (m_memory.is_linear()) f |= StoredKey::LinearMemory;
    if (switches::core_jit::jit_volatile_metadata.read_now()) f |= StoredKey::VolatileRelax;
    if (switches::core_jit::jit_image_inline_tso.read_now()) f |= timage::kInlineTsoCrossings;
    flags = f;
}

bool JitCompiler::build_image_payload(std::vector<ImageBlockInput>& blocks,
                                      const timage::TableHeader& header_in,
                                      std::vector<u8>& code, std::vector<u8>& tables) {
    code.clear();
    tables.clear();
    if (blocks.empty()) return false;
    // Layout: blocks by guest address, so a function's blocks sit together
    // and intra-image branches stay short. A block whose emission has a cold
    // part is placed split exactly as the arena places it (alloc_split): its
    // hot words grow up from the bottom of a 32 KiB window, its cold words
    // down from the top, so the hot code that runs is packed and every
    // branch between a block's two parts stays within TBZ reach. Without the
    // split the cold paths (memory slow paths, raise stubs, cold exits) sit
    // between consecutive hot paths and spread them over ~1.75x the memory.
    constexpr usize kAlign = JitCodeArena::kCodeAlign;
    constexpr usize kWindow = JitCodeArena::kSplitWindow;
    const auto align = [](usize n) { return (n + kAlign - 1) & ~(kAlign - 1); };
    const bool split_enabled = image_split_enabled();
    std::vector<u32> offset(blocks.size());       // hot (or whole) part
    std::vector<u32> hot_bytes(blocks.size());    // 0: placed whole
    std::vector<u32> cold_offset(blocks.size());  // from offset[i]
    std::vector<std::vector<u32>> placed_words(blocks.size());
    usize used = 0, win_hot = 0, win_cold = 0;    // win_cold 0: no open window
    for (usize i = 0; i < blocks.size(); ++i) {
        const StoredEmission& em = blocks[i].emission;
        const usize total = em.words.size();
        const usize hot = em.hot_end_pos;
        bool split = split_enabled && hot != 0 && hot < total &&
                     em.link_entry_pos < hot &&
                     // A native call entry may be in the cold part (the
                     // landing pad is a cold arm); links are placed.
                     ends_control_flow(em.words[hot - 1]) &&
                     JitCodeArena::split_fits(hot * sizeof(u32), (total - hot) * sizeof(u32)) &&
                     em.cold_lazy.empty();
        for (usize k = 0; split && k < em.insn_arm_pos.size(); ++k) {
            if (em.insn_arm_pos[k] < hot && em.insn_arm_end[k] > hot) split = false;
        }
        for (usize k = 0; split && k < em.lean_ranges.size(); ++k) {
            if (em.lean_ranges[k].begin < hot && em.lean_ranges[k].end > hot) split = false;
        }
        SplitBranchPlan plan;
        if (split) {
            placed_words[i] = em.words;
            split = plan.prepare(placed_words[i].data(), total, hot);
        }
        if (split) {
            const usize h = align(hot * sizeof(u32));
            const usize c = align((total - hot) * sizeof(u32));
            if (win_cold == 0 || win_hot + h + c > win_cold) {
                win_hot = used;
                win_cold = used + kWindow;
                used += kWindow;
            }
            const usize hot_at = win_hot;
            const usize cold_at = win_cold - c;
            const i64 delta_words = static_cast<i64>((cold_at - hot_at) / sizeof(u32)) -
                                    static_cast<i64>(hot);
            if (plan.relocate(delta_words)) {
                win_hot += h;
                win_cold = cold_at;
                offset[i] = static_cast<u32>(hot_at);
                hot_bytes[i] = static_cast<u32>(hot * sizeof(u32));
                cold_offset[i] = static_cast<u32>(cold_at - hot_at);
            } else {
                split = false;  // cannot happen inside one window; place whole
            }
        }
        if (!split) {
            placed_words[i].clear();
            const usize size = align(total * sizeof(u32));
            if (win_cold != 0 && win_hot + size <= win_cold) {
                offset[i] = static_cast<u32>(win_hot);
                win_hot += size;
            } else {
                offset[i] = static_cast<u32>(used);
                used += size;
            }
        }
        if (used > (u64{1} << 31)) return false;
    }
    std::vector<u32> words(used / 4, 0xD4200000u);  // BRK #0 between blocks
    for (usize i = 0; i < blocks.size(); ++i) {
        const auto& w = hot_bytes[i] != 0 ? placed_words[i] : blocks[i].emission.words;
        if (hot_bytes[i] == 0) {
            std::memcpy(words.data() + offset[i] / 4, w.data(), w.size() * sizeof(u32));
            continue;
        }
        const usize hot = hot_bytes[i] / sizeof(u32);
        std::memcpy(words.data() + offset[i] / 4, w.data(), hot * sizeof(u32));
        std::memcpy(words.data() + (offset[i] + cold_offset[i]) / 4, w.data() + hot,
                    (w.size() - hot) * sizeof(u32));
    }
    // Byte offset of logical emission offset @p at of block @p i in the code.
    const auto placed = [&](usize i, u32 at) -> usize {
        if (hot_bytes[i] == 0 || at < hot_bytes[i]) return offset[i] + at;
        return offset[i] + cold_offset[i] + (at - hot_bytes[i]);
    };
    const auto index_of = [&](u64 addr) -> isize {
        usize lo = 0, hi = blocks.size();
        while (lo < hi) {
            const usize mid = (lo + hi) / 2;
            if (blocks[mid].addr < addr) lo = mid + 1; else hi = mid;
        }
        return lo < blocks.size() && blocks[lo].addr == addr ? static_cast<isize>(lo) : -1;
    };
    // Intra-image direct links (emit_direct_link_slot's site):
    //   gen-4: LDR W17,[X20,#link_generation]   ->  LDR W17,[X20,#image_link_token]
    //   gen:   MOVZ W3,#0                        ->  MOVZ W3,#kImageLinkTokenValid
    //   patch: (unpatched)                       ->  B / BL target entry
    // so the edge holds in every process until an image is withdrawn. The
    // image form (emit_image_link_slot) already guards on the token:
    //   gen-4: LDR W17,[X20,#image_link_token]
    //   gen:   CBZ W17, fallback
    //   patch: B fallback                        ->  B / BL target entry
    const u32 ldr_gen = arm64::ldr_w_uoff(
        17, REG_JIT_CTX, static_cast<u32>(offsetof(JitContext, link_generation)) >> 2);
    const u32 ldr_token = arm64::ldr_w_uoff(17, REG_JIT_CTX, JIT_CTX_OFF_IMAGE_LINK_TOKEN >> 2);
    const u32 movz_zero = arm64::movz_w(3, 0);
    // successors[i]: blocks a patched intra-image link of block i enters
    // without the dispatcher.
    std::vector<std::vector<u32>> successors(blocks.size());
    for (usize i = 0; i < blocks.size(); ++i) {
        for (const auto& link : blocks[i].emission.links) {
            const isize t = index_of(link.target);
            if (t < 0) continue;  // leaves the image: stays on the dispatcher
            const StoredEmission& target = blocks[static_cast<usize>(t)].emission;
            if (target.stack_entry_load_proof) continue;  // needs its lease
            if (link.gen_offset < 4 || link.gen_offset % 4 != 0 || link.patch_offset % 4 != 0) {
                continue;
            }
            u32* gen = words.data() + placed(i, link.gen_offset) / 4;
            u32* site = words.data() + placed(i, link.patch_offset) / 4;
            const bool token_slot =
                gen[-1] == ldr_token && (gen[0] & 0xFF00001Fu) == (0x34000000u | 17u);
            if (!token_slot && (gen[-1] != ldr_gen || gen[0] != movz_zero)) continue;
            const bool call_site = (site[0] & 0xFC000000u) == 0x94000000u;
            u32 entry_words = call_site ? target.call_entry_pos : target.link_entry_pos;
            if (call_site && target.call_entry_pos == std::numeric_limits<u32>::max()) continue;
            const i64 from = static_cast<i64>(placed(i, link.patch_offset));
            // A native call entry (landing pad) may sit in the callee's cold
            // part (emit_native_call_landing_pad), so place it like any
            // logical offset; a linked entry is in the hot part either way.
            const i64 to = static_cast<i64>(
                placed(static_cast<usize>(t), entry_words * 4));
            const i64 disp = to - from;
            if (disp < -(i64{1} << 27) || disp >= (i64{1} << 27)) continue;
            if (!token_slot) {
                gen[-1] = ldr_token;
                gen[0] = arm64::movz_w(3, timage::kImageLinkTokenValid);
            }
            site[0] = call_site ? arm64::bl_imm(disp) : arm64::b_imm(disp);
            successors[i].push_back(static_cast<u32>(t));
        }
    }
    // A block entered through an intra-image link is never adopted in the
    // process that runs it, so nothing publishes the process-wide stubs and
    // memory helpers its words call through JitContext (adopt_from_image's
    // ts_publish_stubs): the slot reads null and the BLR jumps to 0. Each
    // block therefore carries the prerequisites of every block it can reach
    // through such links, and adopting the entry block publishes them all.
    // Worklist over the reverse edges: a block's set grows only by a union,
    // so this reaches the fixed point with each growth revisiting only the
    // blocks that link to it.
    {
        std::vector<StoredMemHelper> helper_ids;
        const auto helper_id = [&](const StoredMemHelper& h) {
            for (usize k = 0; k < helper_ids.size(); ++k) {
                if (helper_ids[k] == h) return k;
            }
            helper_ids.push_back(h);
            return helper_ids.size() - 1;
        };
        std::vector<std::vector<u32>> helpers(blocks.size());
        for (usize i = 0; i < blocks.size(); ++i) {
            for (const StoredMemHelper& h : blocks[i].emission.mem_helpers) {
                helpers[i].push_back(static_cast<u32>(helper_id(h)));
            }
            std::sort(helpers[i].begin(), helpers[i].end());
        }
        std::vector<std::vector<u32>> predecessors(blocks.size());
        for (usize i = 0; i < blocks.size(); ++i) {
            for (const u32 t : successors[i]) predecessors[t].push_back(static_cast<u32>(i));
        }
        std::vector<u32> worklist;
        std::vector<u8> queued(blocks.size(), 1);
        worklist.reserve(blocks.size());
        for (usize i = blocks.size(); i-- > 0;) worklist.push_back(static_cast<u32>(i));
        while (!worklist.empty()) {
            const u32 t = worklist.back();
            worklist.pop_back();
            queued[t] = 0;
            const u32 stubs = blocks[t].emission.process_stubs;
            for (const u32 from : predecessors[t]) {
                bool grew = false;
                u32& from_stubs = blocks[from].emission.process_stubs;
                if ((from_stubs | stubs) != from_stubs) {
                    from_stubs |= stubs;
                    grew = true;
                }
                std::vector<u32>& mine = helpers[from];
                for (const u32 id : helpers[t]) {
                    const auto at = std::lower_bound(mine.begin(), mine.end(), id);
                    if (at == mine.end() || *at != id) {
                        mine.insert(at, id);
                        grew = true;
                    }
                }
                if (grew && !queued[from]) {
                    queued[from] = 1;
                    worklist.push_back(from);
                }
            }
        }
        for (usize i = 0; i < blocks.size(); ++i) {
            if (helpers[i].size() == blocks[i].emission.mem_helpers.size()) continue;
            auto& list = blocks[i].emission.mem_helpers;
            list.clear();
            for (const u32 id : helpers[i]) list.push_back(helper_ids[id]);
        }
    }
    code.resize(words.size() * sizeof(u32));
    std::memcpy(code.data(), words.data(), code.size());

    timage::TableHeader header = header_in;
    header.count = static_cast<u32>(blocks.size());
    const usize entries_at = sizeof header;
    std::vector<timage::BlockEntry> entries(blocks.size());
    const usize ranges_at = entries_at + entries.size() * sizeof(timage::BlockEntry);
    std::vector<timage::CodeRange> ranges;
    ranges.reserve(blocks.size() * 2);
    for (usize i = 0; i < blocks.size(); ++i) {
        ranges.push_back({offset[i], static_cast<u32>(i)});
        if (hot_bytes[i] != 0) {
            ranges.push_back({offset[i] + cold_offset[i], static_cast<u32>(i)});
        }
    }
    std::sort(ranges.begin(), ranges.end(),
              [](const timage::CodeRange& a, const timage::CodeRange& b) {
                  return a.begin < b.begin;
              });
    header.code_range_count = static_cast<u32>(ranges.size());
    header.code_ranges_offset = static_cast<u32>(ranges_at);
    std::vector<u8> blob;
    const usize blob_at = ranges_at + ranges.size() * sizeof(timage::CodeRange);
    static_assert(sizeof(timage::TableHeader) % 8 == 0 && sizeof(timage::BlockEntry) % 8 == 0 &&
                  sizeof(timage::CodeRange) == 8);
    std::vector<JitRipSite> sites;
    std::vector<LeanVariantRange> lean;
    std::vector<u8> meta;
    for (usize i = 0; i < blocks.size(); ++i) {
        timage::BlockEntry& e = entries[i];
        e.guest_addr = blocks[i].addr;
        e.guest_size = static_cast<u32>(blocks[i].guest_bytes.size());
        e.code_offset = offset[i];
        const u32 total_bytes = static_cast<u32>(blocks[i].emission.words.size() * sizeof(u32));
        e.code_size = hot_bytes[i] != 0 ? hot_bytes[i] : total_bytes;
        if (hot_bytes[i] != 0) {
            e.cold_offset = static_cast<u16>(cold_offset[i]);
            e.cold_size = static_cast<u16>(total_bytes - hot_bytes[i]);
        }
        e.guest_bytes_offset = static_cast<u32>(blob_at + blob.size());
        blob.insert(blob.end(), blocks[i].guest_bytes.begin(), blocks[i].guest_bytes.end());
        StoredEmission bare = blocks[i].emission;
        const u32 split_at = hot_bytes[i];
        const RipSiteSource from =
            rip_sites_of(bare, blocks[i].addr, header.is_64bit != 0, lean);
        const u32 site_count = collect_rip_sites(
            from, split_at != 0, split_at, split_at != 0 ? cold_offset[i] - split_at : 0, sites);
        if (site_count != 0) {
            blob.resize((blob.size() + 7) & ~usize{7});
            const usize at = blob.size();
            // compile_for_image takes no block whose sites cannot be packed.
            if (!pack_jit_rip_map(e.code_size, sites.data(), site_count, from.pins,
                                  e.cold_offset, e.cold_size, blob)) {
                return false;
            }
            e.rip_map_offset = static_cast<u32>(blob_at + at);
        }
        bare.words.clear();
        bare.insn_pos_count = 0;
        bare.insn_arm_pos.clear();
        bare.insn_arm_end.clear();
        bare.insn_rips.clear();
        bare.insn_flag_recovery.clear();
        bare.insn_rsp_undo.clear();
        bare.stencil_flag_recovery.clear();
        bare.lean_ranges.clear();
        meta.clear();
        encode_stored_emission(bare, meta);
        e.meta_offset = static_cast<u32>(blob_at + blob.size());
        e.meta_len = static_cast<u32>(meta.size());
        blob.insert(blob.end(), meta.begin(), meta.end());
    }
    tables.resize(blob_at + blob.size());
    // Stamped with the helper ID list the code calls through
    // (load_image refuses an image of another list or helper ABI).
    timage::TableHeader stamped = header;
    stamped.helper_list_hash = host_helper_list_hash();
    std::memcpy(tables.data(), &stamped, sizeof stamped);
    std::memcpy(tables.data() + entries_at, entries.data(),
                entries.size() * sizeof(timage::BlockEntry));
    std::memcpy(tables.data() + ranges_at, ranges.data(),
                ranges.size() * sizeof(timage::CodeRange));
    std::memcpy(tables.data() + blob_at, blob.data(), blob.size());
    return true;
}

void JitCompiler::withdraw_image_links(GuestAddr base, usize size, bool last) noexcept {
    (void)unlink_direct_links_overlapping(base, size);
    if (last) {
        bump_predictor_epoch();
        // The images stay mapped but every adopted entry is now dead.
        // Wake the same dispatch and hostcall safepoints that remove
        // retired arena entries, including on threads outside this range.
        JitCodeArena::s_arena_retire_seq.fetch_add(1, std::memory_order_acq_rel);
    }
}

CompiledBlock* JitCompiler::adopt_from_image(GuestAddr addr, bool is_64bit, BasicBlock& out) {
    const timage::LoadedImage* img = timage::image_for(addr, is_64bit);
    if (img == nullptr) return nullptr;
    const timage::BlockEntry* e = img->find(addr);
    if (e == nullptr) return nullptr;

    // The image must have been emitted for exactly this compiler's state.
    u64 cfg_hash = 0, pin_layout = 0;
    u32 policy = 0, flags = 0;
    image_identity(is_64bit, cfg_hash, pin_layout, policy, flags);
    const timage::TableHeader& h = img->header;
    if (h.cfg_hash != cfg_hash || h.pin_layout != pin_layout || h.ir_policy != policy ||
        h.flags != flags || h.thunk_lo != m_jit_ctx.thunk_region_lo ||
        h.thunk_hi != m_jit_ctx.thunk_region_hi) {
        return nullptr;
    }
    // Clean image bytes, byte for byte the ones the image was built from
    // (the translation store's adoption rule).
    GuestImageIdentity image{};
    if (!m_memory.images().lookup_clean(addr, e->guest_size, image) ||
        image.base != h.image_base || image.id != h.image_id) {
        return nullptr;
    }
    const u8* now = reinterpret_cast<const u8*>(m_memory.fetch_ptr(addr, e->guest_size));
    if (now == nullptr ||
        std::memcmp(now, img->tables.data() + e->guest_bytes_offset, e->guest_size) != 0) {
        return nullptr;
    }
    // VITREO_JIT_IMAGE_TIERUP: image code is immutable and counts nothing,
    // so adopting it for an identity this process already asked to tier up
    // pins that block at the image's tier 0 for the rest of the run (the
    // tier-up's own withdrawal, or an arena reclaim, re-misses into the
    // image). Leave such a miss to the compile path, which selects tier 1.
    if (image_tierup_enabled() && ir_tier_threshold() > 1) {
        const u64 hash = fnv1a64_bytes(now, e->guest_size);
        if (tier_hot(addr, hash) && !tier_declined(addr, hash)) {
            s_image_tierup_bypassed.fetch_add(1, std::memory_order_relaxed);
            if (s_tier_diag) tier_diag_add(kDiagImgBypassTierup);
            return nullptr;
        }
    }
    // VITREO_JIT_IMAGE_COUNT_FIRST: an uncounted tier-0 image block never
    // reaches tier 1, however hot. Where a private compile would carry the
    // counter, let the miss take that path (store copy or compile) instead.
    if (image_count_first_enabled()) {
        BasicBlock probe;
        probe.start_addr = addr;
        probe.byte_length = e->guest_size;
        probe.is_64bit = is_64bit;
        const auto* words =
            reinterpret_cast<const u32*>(img->map->code() + e->code_offset);
        // The site sits at the body start, a few words past the entry.
        const usize scan = std::min<usize>(e->code_size / sizeof(u32), 96);
        if (has_unbound_tier_site(words, scan) && tier_decision_pending(probe)) {
            s_image_count_first_bypassed.fetch_add(1, std::memory_order_relaxed);
            if (s_tier_diag) tier_diag_add(kDiagImgBypassCountFirst);
            return nullptr;
        }
    }
    StoredEmission& meta = m_ts_record;
    if (!decode_stored_emission(img->tables.data() + e->meta_offset, e->meta_len, meta) ||
        !meta.words.empty() || !ts_publish_stubs(meta)) {
        return nullptr;
    }

    BasicBlock block;
    block.start_addr = addr;
    block.byte_length = e->guest_size;
    block.instruction_count = meta.instruction_count;
    block.is_64bit = is_64bit;
    block.ends_with_branch = meta.ends_with_branch;
    block.decode_complete = true;
    block.instructions_released = true;
    if (!restore_emission(block, meta)) return nullptr;

    void* code = const_cast<u8*>(img->map->code()) + e->code_offset;
    m_compiled_blocks.push_back(CompiledBlock{code, e->code_size, addr, e->guest_size,
                                              kImageCodeGeneration, {}});
    CompiledBlock& compiled = m_compiled_blocks.back();
    compiled.native_insns = meta.native_insns;
    compiled.terminal_opcode = meta.terminal_opcode;
    compiled.link_code_offset = meta.link_entry_pos * static_cast<u32>(sizeof(u32));
    compiled.call_code_offset = meta.call_entry_pos == std::numeric_limits<u32>::max()
                                    ? std::numeric_limits<u32>::max()
                                    : meta.call_entry_pos * static_cast<u32>(sizeof(u32));
    compiled.requires_protection_lease = meta.stack_entry_load_proof;
    compiled.pin_layout = h.pin_layout;
    compiled.cold_offset = e->cold_offset;
    compiled.cold_size = e->cold_size;
    if (s_tier_diag) {
        const auto* words = static_cast<const u32*>(code);
        const usize scan = std::min<usize>(e->code_size / sizeof(u32), 96);
        tier_diag_add(has_unbound_tier_site(words, scan) ? kDiagImgAdoptUncounted
                                                         : kDiagImgAdoptOther);
    }
    // Image code carries no patchable site of its own: no direct links are
    // staged, so nothing ever writes into it.
    out = std::move(block);
    return &compiled;
}

}  // namespace vitreo::cpu::jit
