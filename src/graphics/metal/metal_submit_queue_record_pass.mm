// SPDX-License-Identifier: LGPL-2.1-only

/// @file metal_submit_queue_record_pass.mm
/// @brief Render-pass and draw recording, with pass-fold at record time.

#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <CoreFoundation/CoreFoundation.h>
#import <pthread.h>

#include <cmath>
#include "graphics/metal/graphics_metal_switches.hpp"
#include "graphics/metal/metal_submit_queue.hpp"
#include "graphics/metal/metal_submit_queue_internal.hpp"
#include "graphics/metal/metal_tiled.hpp"
#include "graphics/metal/metal_shared_resource.hpp"
#include "graphics/metal/metal_command.hpp"
#include "graphics/metal/metal_device.hpp"
#include "graphics/metal/metal_swapchain.hpp"
#include "graphics/metal/metal_texture.hpp"

#include <vitreo/present_cpu.hpp>
#include "graphics/contracts/delta_record.hpp"
#include "graphics/contracts/slim_record.hpp"

#include <algorithm>
#include <string>
#include <vector>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <utility>

namespace vitreo::graphics {

namespace {
void retain_begin_attachments(CsBeginPass& pass) {
    if (pass.resources) return;
    for (u32 i = 0; i < pass.color_count && i < pass.colors.size(); ++i) {
        if (pass.colors[i] != nullptr) CFRetain(pass.colors[i]);
    }
    if (pass.depth != nullptr) CFRetain(pass.depth);
    if (pass.resolve != nullptr) CFRetain(pass.resolve);
    if (pass.visibility_buffer != nullptr) CFRetain(pass.visibility_buffer);
}
void release_begin_attachments(const CsBeginPass& pass) {
    if (pass.resources) return;
    for (u32 i = 0; i < pass.color_count && i < pass.colors.size(); ++i) {
        if (pass.colors[i] != nullptr) CFRelease(pass.colors[i]);
    }
    if (pass.depth != nullptr) CFRelease(pass.depth);
    if (pass.resolve != nullptr) CFRelease(pass.resolve);
    if (pass.visibility_buffer != nullptr) CFRelease(pass.visibility_buffer);
}

/// A pass that clears every colour attachment it has and holds nothing else;
/// one with no draw is ClearRenderTargetView, vkCmdClearColorImage and so on.
bool clears_only_colours(const CsBeginPass& pass) {
    if (pass.color_count == 0 || pass.color_count > pass.colors.size() || pass.depth != nullptr ||
        pass.resolve != nullptr || pass.visibility_buffer != nullptr || pass.stencil || pass.clear_depth ||
        pass.clear_stencil || pass.center_samples || pass.default_width != 0 || pass.discard_only) {
        return false;
    }
    for (u32 i = 0; i < pass.color_count; ++i) {
        if (pass.colors[i] == nullptr || (!pass.clear_color && ((pass.color_clear_mask >> i) & 1u) == 0)) {
            return false;
        }
    }
    return true;
}

const std::array<float, 4>& clear_value(const CsBeginPass& pass, u32 i) {
    return pass.clear_color ? pass.color_clear : pass.color_clears[i];
}

bool same_attachment(const CsBeginPass& a, u32 i, const CsBeginPass& b, u32 j) {
    return a.colors[i] == b.colors[j] && a.color_levels[i] == b.color_levels[j] &&
           a.color_slices[i] == b.color_slices[j] && a.color_depth_planes[i] == b.color_depth_planes[j];
}

/// Whether one encoder may clear both attachments: they share no memory, so
/// no order between the clears shows, and Metal takes them side by side.
/// Both passes have the same renderTargetArrayLength.
bool clears_side_by_side(const CsBeginPass& a, u32 i, const CsBeginPass& b, u32 j) {
    id<MTLTexture> first = (__bridge id<MTLTexture>)a.colors[i];
    id<MTLTexture> second = (__bridge id<MTLTexture>)b.colors[j];
    const auto extent = [](NSUInteger size, u32 level) { return std::max<NSUInteger>(size >> level, 1u); };
    if (first.sampleCount != 1 || second.sampleCount != 1 ||
        extent(first.width, a.color_levels[i]) != extent(second.width, b.color_levels[j]) ||
        extent(first.height, a.color_levels[i]) != extent(second.height, b.color_levels[j])) {
        return false;
    }
    if (first == second) {
        const auto apart = [length = std::max(a.render_target_array_length, 1u)](u32 x, u32 y) {
            return (x < y ? y - x : x - y) >= length;
        };
        return a.color_levels[i] != b.color_levels[j] || apart(a.color_slices[i], b.color_slices[j]) ||
               apart(a.color_depth_planes[i], b.color_depth_planes[j]);
    }
    void* const root = texture_root(a.colors[i]);
    void* const other = texture_root(b.colors[j]);
    return root != nullptr && other != nullptr && root != other &&
           !attachment_may_alias_scope(a.colors[i], other);
}

/// An upper bound for what a pixel of the attachment takes in tile memory.
u32 tile_bytes(void* color) {
    switch (((__bridge id<MTLTexture>)color).pixelFormat) {
    case MTLPixelFormatRGBA32Uint:
    case MTLPixelFormatRGBA32Sint:
    case MTLPixelFormatRGBA32Float: return 16;
    default: return 8;
    }
}
/// Metal feature set tables, "Maximum total render target size, per pixel":
/// 512 bits from Apple family 4 on.
constexpr u32 kMaxTileBytes = 64;
}  // namespace

u64 MetalSubmitQueue::begin_pass_locked(CsBeginPass&& pass, bool retained) {
    // @p retained: the pass already holds its attachments (a spliced
    // BeginPass); folded, it gives them back, as a folded pass holds none.
    const usize recorded = m_recording.size();
    // pass-continue: an owed EndPass is the candidate's, after a draw
    // (record_end_pass defers no other), so the trailing clears below
    // see a draw at the tail either way and fold nothing.
    fold_trailing_clears_locked(pass);
    // Folded clears were the tail, the candidate among them.
    if (m_recording.size() != recorded) fold_reset_locked();
    // pass-fold: the encoder would carry this pass on in the encoder of
    // the pass recorded last, so reopen that one instead. Its EndPass is
    // dropped; this pass's attachments are that pass's, which its own
    // BeginPass holds.
    const CsBeginPass* const open = m_fold.begin;
    if (m_fold.pass_id != 0 && m_fold.ended &&
        open != nullptr && pass.visibility_buffer == nullptr &&
        open->visibility_buffer == nullptr && pass_merge_enabled() &&
        !gpu_watch_split() && descriptors_continue(*open, pass) &&
        (m_fold.end_pending ||
         (!m_recording.empty() &&
          m_recording.back().kind == OpKind::EndPass &&
          m_recording.back().pass_id == m_fold.pass_id)) &&
        slim_record::active(slim_record::Part::PassFold)) {
        if (m_fold.end_pending) {
            // pass-continue: the EndPass was never recorded.
            m_fold.end_pending = false;
            if (delta_record::count_tick(++m_ends_elided)) {
                std::fprintf(stderr,
                             "[r3] pass-continue ends-elided=%llu "
                             "materialized=%llu\n",
                             static_cast<unsigned long long>(m_ends_elided),
                             static_cast<unsigned long long>(
                                 m_ends_materialized));
            }
        } else {
            m_recording.pop_back();  // an EndPass holds no reference
        }
        if (!m_fold.reopened) {
            fold_note_roots_locked();
        }
        m_fold.reopened = true;
        m_fold.ended = false;
        if (retained) release_begin_attachments(pass);
        m_fold.replaced = std::move(pass);
        // Its draws join the open encoder. A split begins it again after
        // some of them, and they must be loaded.
        m_fold.replaced.loads_what_was_drawn();
        const u64 folded = ++m_passes_folded;
        if (m_lane) {
            instance().m_lane_passes_folded.fetch_add(
                1, std::memory_order_relaxed);
        }
        if (slim_record::count_tick(folded)) {
            std::fprintf(stderr, "[wpr2] pass-fold folded=%llu split=%llu\n",
                         static_cast<unsigned long long>(folded),
                         static_cast<unsigned long long>(m_folds_split));
        }
        return m_fold.pass_id;
    }
    materialize_end_locked();
    // Retained under m_mu, unlike before pass-fold: whether to retain is
    // only known here, and retaining after unlocking would race a submit
    // on another thread handing the op to the encoder, which releases
    // it. A folded pass takes no retain at all; an unfolded one holds
    // the lock for its 1-6 CFRetains.
    if (!retained) retain_begin_attachments(pass);
    const u64 pass_id = next_record_pass_id();
    Op& op = m_recording.emplace_back();
    op.kind = OpKind::BeginPass;
    op.begin = std::move(pass);
    op.pass_id = pass_id;
    // The new candidate. A pass reopened before it needs no split: this
    // BeginPass ends that pass's encoder in the folded and the unfolded
    // stream alike (a pass that has not ended is never continued).
    fold_reset_locked();
    m_fold.pass_id = pass_id;
    m_fold.begin = &*op.begin;
    m_fold.color_dirty = !pass.preserve || pass.clear_color ||
                         pass.color_clear_mask != 0 || pass.color_undefined != 0;
    return pass_id;
}

u64 MetalSubmitQueue::record_begin_pass(CsBeginPass pass) {
    if (appends_in_place()) {
        std::lock_guard<std::mutex> lock(m_mu);
        note_recorded_locked();
        return begin_pass_locked(std::move(pass), false);
    }
    // Query visibility storage is replaced by reopen_pass: it must keep its
    // independent ownership. Ordinary captures have no relocated arena token.
    const bool reuse_attachments = switches::graphics_metal::metal_capture_pass_reuse.enabled();
    if (reuse_attachments && pass.visibility_buffer == nullptr) {
        pass.resources = capture_draw_resources();
        if (pass.resources) {
            for (u32 i = 0; i < pass.color_count && i < pass.colors.size(); ++i) {
                pass.resources->retain(pass.colors[i]);
            }
            pass.resources->retain(pass.depth);
            pass.resources->retain(pass.resolve);
        }
    }
    retain_begin_attachments(pass);
    if (t_capture != nullptr && t_capture_relocs == nullptr) {
        const u64 captured = next_record_pass_id();
        Op& op = t_capture->emplace_back();
        op.kind = OpKind::BeginPass;
        op.begin = std::move(pass);
        op.pass_id = captured;
        t_recorded_generation = 0;  // runs when the list is executed
        return captured;
    }
    Op op{};
    op.kind = OpKind::BeginPass;
    op.begin = std::move(pass);
    // No m_mu: a capturing thread must not wait behind a splice.
    const u64 pass_id = next_record_pass_id();
    op.pass_id = pass_id;
    append(std::move(op));
    return pass_id;
}

bool MetalSubmitQueue::reads_no_target(OpKind kind) noexcept {
    switch (kind) {
    case OpKind::Timestamp:
    case OpKind::DebugMarker:
    case OpKind::AttachmentBarrier:
    case OpKind::OrderingBarrier:
    case OpKind::StageBarrier: return true;
    default: return false;
    }
}

void MetalSubmitQueue::fold_trailing_clears_locked(CsBeginPass& next) {
    // ClearRenderTargetView records a pass of its own (clear, store, no
    // draws), and the pass that then renders to that view loads it straight
    // back: on a tile GPU, a full store and a full load of the target for
    // nothing. One frame spent ~1 ms of GPU per 1440p frame in clear-only
    // passes. When the clear's EndPass is the last op recorded, nothing --
    // no draw, dispatch, copy, readback or present -- can observe the target
    // between the two, so clearing it as this pass's load action is the same
    // result. A run of such clears folds back to front; when one view was
    // cleared twice, the later clear is the one that reaches this pass.
    // Barriers, timestamps and debug markers may lie between: they read no
    // target, they only order or date the work around them. An explicit API
    // has some after nearly every clear, and Unreal Engine's five G-buffer
    // targets were cleared, stored and loaded back every frame.
    // VITREO_METAL_NO_CLEAR_FOLD=1 records them as separate passes again.
    const bool off = switches::graphics_metal::metal_no_clear_fold.enabled();
    // A discard marker is never encoded: a clear folded into it is lost.
    if (off || next.clear_color || !next.preserve || next.discard_only) return;
    for (;;) {
        usize after = m_recording.size();
        while (after != 0 && reads_no_target(m_recording[after - 1].kind)) --after;
        if (after < 2) return;
        Op& end = m_recording[after - 1];
        Op& begin = m_recording[after - 2];
        const auto drop_clear = [&] {
            release_op(end);
            release_op(begin);
            const auto at = m_recording.begin() + static_cast<std::ptrdiff_t>(after);
            m_recording.erase(at - 2, at);
            m_clears_folded.fetch_add(1, std::memory_order_relaxed);
        };
        if (end.kind != OpKind::EndPass || begin.kind != OpKind::BeginPass ||
            !begin.begin || end.pass_id != begin.pass_id) {
            return;
        }
        const CsBeginPass& clear = *begin.begin;
        // ClearDepthStencilView the same way: a depth-stencil-only pass that
        // clears depth, stencil or both and draws nothing becomes this
        // pass's load action for those planes, when this pass attaches the
        // same view (and its stencil plane, for a stencil clear). The plane
        // it does not clear it only loads and stores back unchanged. A plane
        // this pass clears itself takes this pass's value, the later clear.
        if (clear.color_count == 0 && clear.depth != nullptr &&
            (clear.clear_depth || clear.clear_stencil)) {
            if (clear.resolve != nullptr || clear.visibility_buffer != nullptr ||
                clear.center_samples || clear.default_width != 0 ||
                !clear.preserve || next.depth != clear.depth ||
                next.depth_level != clear.depth_level ||
                next.depth_slice != clear.depth_slice ||
                (clear.clear_stencil && !next.stencil) ||
                clear.render_target_array_length != next.render_target_array_length) {
                return;
            }
            if (clear.clear_depth && !next.clear_depth) {
                next.clear_depth = true;
                next.depth_clear = clear.depth_clear;
            }
            if (clear.clear_stencil && !next.clear_stencil) {
                next.clear_stencil = true;
                next.stencil_clear = clear.stencil_clear;
            }
            drop_clear();
            continue;
        }
        if (!clears_only_colours(clear) ||
            clear.render_target_array_length != next.render_target_array_length) {
            return;
        }
        // A clear of several views (merge_clear_locked) gives up those this
        // pass attaches and keeps the rest: they share no memory.
        CsBeginPass left = clear;
        left.color_count = 0;
        left.color_clear_mask = 0;
        std::array<void*, 8> taken{};
        u32 taken_count = 0;
        for (u32 i = 0; i < clear.color_count; ++i) {
            u32 slot = 0;
            while (slot < next.color_count && slot < next.colors.size() &&
                   !same_attachment(next, slot, clear, i)) {
                ++slot;
            }
            if (slot >= next.color_count || slot >= next.colors.size()) {
                const u32 at = left.color_count++;
                left.colors[at] = clear.colors[i];
                left.color_levels[at] = clear.color_levels[i];
                left.color_slices[at] = clear.color_slices[i];
                left.color_depth_planes[at] = clear.color_depth_planes[i];
                left.color_clears[at] = clear_value(clear, i);
                left.color_clear_mask |= static_cast<u8>(1u << at);
                continue;
            }
            taken[taken_count++] = clear.colors[i];
            const u8 bit = static_cast<u8>(1u << slot);
            if ((next.color_clear_mask & bit) == 0) {
                next.color_clear_mask |= bit;
                next.color_clears[slot] = clear_value(clear, i);
            }
        }
        if (taken_count == 0) return;
        if (left.color_count != 0) {
            for (u32 i = left.color_count; i < left.colors.size(); ++i) left.colors[i] = nullptr;
            left.clear_color = false;
            if (!left.resources) {
                for (u32 i = 0; i < taken_count; ++i) CFRelease(taken[i]);
            }
            *begin.begin = std::move(left);
            return;
        }
        drop_clear();
    }
}

bool MetalSubmitQueue::merge_clear_locked(u64 pass_id) {
    // Programs clear their targets, or the layers of one, in a row before the
    // work that uses them. Each clear was a render encoder of its own: ~8 us
    // of kernel time in the submission besides encoding it, for nothing the
    // GPU has to do apart from the others.
    const usize count = m_recording.size();
    if (count < 3 || switches::graphics_metal::metal_no_clear_fold.enabled() || gpu_watch_split()) {
        return false;
    }
    Op& last = m_recording[count - 1];
    const Op& end = m_recording[count - 2];
    Op& first = m_recording[count - 3];
    if (last.kind != OpKind::BeginPass || !last.begin || last.pass_id != pass_id ||
        end.kind != OpKind::EndPass || first.kind != OpKind::BeginPass || !first.begin ||
        first.pass_id != end.pass_id) {
        return false;
    }
    CsBeginPass& into = *first.begin;
    const CsBeginPass& from = *last.begin;
    if (!clears_only_colours(from) || !clears_only_colours(into) ||
        into.render_target_array_length != from.render_target_array_length) {
        return false;
    }
    u32 bytes = 0;
    for (u32 j = 0; j < into.color_count; ++j) bytes += tile_bytes(into.colors[j]);
    std::array<u32, 8> slots{};
    u32 colors = into.color_count;
    for (u32 i = 0; i < from.color_count; ++i) {
        u32 slot = 0;
        while (slot < into.color_count && !same_attachment(into, slot, from, i)) ++slot;
        if (slot == into.color_count) {
            for (u32 j = 0; j < into.color_count; ++j) {
                if (!clears_side_by_side(into, j, from, i)) return false;
            }
            bytes += tile_bytes(from.colors[i]);
            if (colors == into.colors.size() || bytes > kMaxTileBytes) return false;
            slot = colors++;
        }
        slots[i] = slot;
    }
    const bool shares_owner = into.resources != nullptr && into.resources == from.resources;
    if (into.resources && !shares_owner) {
        // Its references are its command list's; from here it has its own.
        const std::shared_ptr<MetalDrawResources> owner = std::move(into.resources);
        into.resources.reset();
        retain_begin_attachments(into);
    }
    if (into.clear_color) {
        for (u32 j = 0; j < into.color_count; ++j) into.color_clears[j] = into.color_clear;
        into.clear_color = false;
    }
    for (u32 i = 0; i < from.color_count; ++i) {
        const u32 slot = slots[i];
        // The later clear of one view is the one that stays.
        into.color_clears[slot] = clear_value(from, i);
        if (slot < into.color_count) continue;
        into.colors[slot] = from.colors[i];
        into.color_levels[slot] = from.color_levels[i];
        into.color_slices[slot] = from.color_slices[i];
        into.color_depth_planes[slot] = from.color_depth_planes[i];
        if (!shares_owner) CFRetain(from.colors[i]);
    }
    into.color_count = colors;
    into.color_clear_mask = static_cast<u8>((1u << colors) - 1u);
    release_op(last);
    m_recording.pop_back();
    fold_reset_locked();  // the candidate was the dropped pass
    m_clears_folded.fetch_add(1, std::memory_order_relaxed);
    return true;
}

bool MetalSubmitQueue::appends_in_place() const noexcept {
    // What append() would do for these kinds, minus the stack Op: no capture
    // to divert to, and no shared resource for note_shared_access to note
    // (it returns at once when the registry is empty).
    return !immediate_on_this_thread() && t_capture == nullptr && MetalSharedRegistry::instance().empty();
}

void MetalSubmitQueue::materialize_end_locked() {
    if (!m_fold.end_pending) return;
    m_fold.end_pending = false;
    Op& end = m_recording.emplace_back();
    end.kind = OpKind::EndPass;
    end.pass_id = m_fold.pass_id;
    ++m_ends_materialized;
}

void MetalSubmitQueue::fold_reset_locked() noexcept {
    // Callers record an owed EndPass first (materialize_end_locked); only a
    // recording dropped unencoded (shutdown) still has one here.
    m_fold.end_pending = false;
    m_fold.pass_id = 0;
    m_fold.begin = nullptr;
    m_fold.ended = false;
    m_fold.wrote = false;
    m_fold.reopened = false;
    m_fold.root_count = 0;
    m_fold.color_dirty = false;
    // It may hold everything its command list used.
    m_fold.replaced.resources.reset();
}

void MetalSubmitQueue::fold_note_roots_locked() {
    const CsBeginPass& open = *m_fold.begin;
    m_fold.root_count = 0;
    const auto add = [&](void* texture) {
        if (texture == nullptr) return;
        m_fold.roots[m_fold.root_count++] = texture;
        void* const root = texture_root(texture);
        if (root != texture) m_fold.roots[m_fold.root_count++] = root;
    };
    for (u32 i = 0; i < open.color_count && i < open.colors.size(); ++i) {
        add(open.colors[i]);
    }
    add(open.depth);
}

void MetalSubmitQueue::resume_pass_locked(u64 pass_id) {
    // begin_pass_locked's fold, for a pass known to continue the candidate:
    // its descriptor is the candidate's own.
    if (m_fold.pass_id != pass_id || m_fold.begin == nullptr) return;
    if (!m_fold.reopened) {
        fold_note_roots_locked();
        m_fold.replaced = *m_fold.begin;
        // Clears and undefined contents are the candidate's load actions,
        // the folded ones included.
        m_fold.replaced.loads_what_was_drawn();
        m_fold.reopened = true;
    }
    ++m_passes_folded;
    if (m_lane) {
        instance().m_lane_passes_folded.fetch_add(1, std::memory_order_relaxed);
    }
}

void MetalSubmitQueue::fold_split_locked(bool end_first) {
    if (end_first) {
        Op& end = m_recording.emplace_back();
        end.kind = OpKind::EndPass;
        end.pass_id = m_fold.pass_id;
    }
    // The BeginPass the fold left out, under the pass's id: the encoder
    // continues it exactly as it would have continued the original.
    CsBeginPass again = m_fold.replaced;
    retain_begin_attachments(again);
    Op& begin = m_recording.emplace_back();
    begin.kind = OpKind::BeginPass;
    begin.begin = std::move(again);
    begin.pass_id = m_fold.pass_id;
    m_fold.begin = &*begin.begin;
    m_fold.ended = false;
    m_fold.wrote = false;
    m_fold.reopened = false;
    // The new encoder loads what the previous one stored, so colour memory
    // matches the attachment again until a later draw writes it.
    m_fold.color_dirty = false;
    ++m_folds_split;
}

void MetalSubmitQueue::fold_settle_locked() {
    materialize_end_locked();
    if (m_fold.pass_id != 0 && m_fold.reopened && !m_fold.ended) {
        fold_split_locked(/*end_first=*/true);
    }
    fold_reset_locked();
}

void MetalSubmitQueue::draw_locked(OpPayload<CsDraw>&& payload, u64 pass_id) {
    const CsDraw& draw = *payload;
    if (m_fold.pass_id != 0 && pass_id == m_fold.pass_id) {
        if (m_fold.ended) {
            // A draw after its pass ended (a pass object refuses one, so
            // no frontend records this; kept exact regardless). Unfolded,
            // the encoder would meet it after the folded pass's EndPass:
            // in the continued encoder, ended. So when a pass was folded
            // in, record its BeginPass before the draw and an EndPass
            // after it; the encoder then continues, draws (restarting if
            // its own rule says so) and ends exactly as it would have.
            const bool reopened = m_fold.reopened;
            if (reopened) fold_split_locked(/*end_first=*/false);
            const bool writes = draw_writes(draw);
            const bool writes_color = draw.writes_color;
            Op& op = m_recording.emplace_back();
            op.kind = OpKind::Draw;
            op.draw = std::move(payload);
            op.pass_id = pass_id;
            if (!reopened) {
                fold_reset_locked();  // the tail is no longer the pass's
                return;
            }
            Op& end = m_recording.emplace_back();
            end.kind = OpKind::EndPass;
            end.pass_id = pass_id;
            // Still the candidate: BeginPass, a draw, EndPass.
            m_fold.ended = true;
            m_fold.wrote = writes;
            if (writes_color) m_fold.color_dirty = true;
            return;
        } else {
            if (m_fold.reopened && fold_draw_needs_split_locked(draw)) {
                fold_split_locked(/*end_first=*/true);
            }
            if (draw_writes(draw)) m_fold.wrote = true;
            if (draw.writes_color) m_fold.color_dirty = true;
        }
    } else {
        fold_settle_locked();
    }
    Op& op = m_recording.emplace_back();
    op.kind = OpKind::Draw;
    op.draw = std::move(payload);
    op.pass_id = pass_id;
}

void MetalSubmitQueue::record_draw(OpPayload<CsDraw>&& payload, u64 pass_id) {
    CsDraw& draw = *payload;
    // ---- state census (VITREO_D3D11_STATE_CENSUS=1, DIAGNOSTIC).
    if (g_draw_census) [[unlikely]] census_record_draw(draw);
    // ---- end state census
    // Build the op in its destination instead of moving a stack op in.
    if (appends_in_place()) {
        std::lock_guard<std::mutex> lock(m_mu);
        note_recorded_locked();
        materialize_end_locked();
        break_delta_chain_locked();
        settle_push_locked(draw);
        draw_locked(std::move(payload), pass_id);
        return;
    }
    // A captured list is replayed after this recording's arena is gone, and
    // the shared-resource path appends without it: the list's arena or the
    // draw owns its bytes.
    if (!immediate_on_this_thread()) {
        if (t_capture_arena != nullptr) {
            settle_push_capture(draw, *t_capture_arena);
        } else {
            settle_push_into_vectors(draw);
        }
    }
    if (t_capture != nullptr && t_capture_relocs == nullptr) {
        Op& op = t_capture->emplace_back();
        op.kind = OpKind::Draw;
        op.draw = std::move(payload);
        op.pass_id = pass_id;
        t_recorded_generation = 0;
        return;
    }
    Op op{};
    op.kind = OpKind::Draw;
    op.draw = std::move(payload);
    op.pass_id = pass_id;
    append(std::move(op));
}

bool MetalSubmitQueue::capture_can_resume(u64 pass_id) noexcept {
    if (t_capture == nullptr || t_capture_relocs != nullptr || t_capture->size() < 2) return false;
    const Op& end = t_capture->back();
    const Op& draw = (*t_capture)[t_capture->size() - 2];
    return end.kind == OpKind::EndPass && end.pass_id == pass_id &&
           draw.kind == OpKind::Draw && draw.pass_id == pass_id;
}

bool MetalSubmitQueue::passes_may_join() noexcept {
    return pass_merge_enabled() && !gpu_watch_split() &&
           slim_record::active(slim_record::Part::PassFold);
}

bool MetalSubmitQueue::record_resumed_draw(OpPayload<CsDraw>&& payload, u64 pass_id) {
    if (!capture_can_resume(pass_id)) return false;
    if (g_draw_census) [[unlikely]] census_record_draw(*payload);
    if (t_capture_arena != nullptr) settle_push_capture(*payload, *t_capture_arena);
    else settle_push_into_vectors(*payload);
    // The EndPass becomes the draw, and one follows it again.
    Op& op = t_capture->back();
    op.kind = OpKind::Draw;
    op.draw = std::move(payload);
    op.resumed = true;
    Op& end = t_capture->emplace_back();
    end.kind = OpKind::EndPass;
    end.pass_id = pass_id;
    t_recorded_generation = 0;
    return true;
}

bool MetalSubmitQueue::end_pass_locked(u64 pass_id) {
    // False: the EndPass is owed (pass-continue), not recorded.
    materialize_end_locked();
    if (m_fold.pass_id != 0 && pass_id == m_fold.pass_id &&
        !m_fold.ended) {
        m_fold.ended = true;
        // pass-continue: owe the EndPass of a pass that drew, so the
        // next pass can fold into it without recording and dropping it.
        // A pass with no draw keeps its EndPass in place: the trailing
        // clears fold reads it.
        const Op* tail = m_recording.empty() ? nullptr : &m_recording.back();
        if (tail != nullptr &&
            (tail->kind == OpKind::Draw || tail->kind == OpKind::DrawRun) &&
            tail->pass_id == pass_id &&
            delta_record::active(delta_record::Part::PassContinue)) {
            // Owed, not recorded: last_recorded_generation stays
            // that of the op this thread recorded last.
            m_fold.end_pending = true;
            return false;
        }
        if (tail != nullptr && tail->kind == OpKind::BeginPass && merge_clear_locked(pass_id)) return true;
    } else {
        fold_settle_locked();
    }
    Op& op = m_recording.emplace_back();
    op.kind = OpKind::EndPass;
    op.pass_id = pass_id;
    return true;
}

void MetalSubmitQueue::record_end_pass(u64 pass_id) {
    if (appends_in_place()) {
        std::lock_guard<std::mutex> lock(m_mu);
        if (end_pass_locked(pass_id)) note_recorded_locked();
        return;
    }
    if (t_capture != nullptr && t_capture_relocs == nullptr) {
        Op& end = t_capture->emplace_back();
        end.kind = OpKind::EndPass;
        end.pass_id = pass_id;
        t_recorded_generation = 0;
        return;
    }
    Op op{};
    op.kind = OpKind::EndPass;
    op.pass_id = pass_id;
    append(std::move(op));
}

} // namespace vitreo::graphics
