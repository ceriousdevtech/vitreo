// SPDX-License-Identifier: LGPL-2.1-only

/// @file metal_submit_queue_pass_merge.mm
/// @brief The encoder's pass-merge rules and their diagnostics.

#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <CoreFoundation/CoreFoundation.h>
#import <objc/runtime.h>
#import <pthread.h>

#include <cmath>
#include "graphics/metal/graphics_metal_switches.hpp"
#include "core/base/graphics_shared_switches.hpp"
#include "graphics/common/frame_profile.hpp"
#include "graphics/metal/metal_submit_queue.hpp"
#include "graphics/metal/metal_submit_queue_internal.hpp"
#include "graphics/metal/metal_tiled.hpp"
#include "graphics/metal/metal_shared_resource.hpp"
#include "graphics/metal/metal_command.hpp"
#include "graphics/metal/metal_device.hpp"
#include "graphics/metal/metal_swapchain.hpp"
#include "graphics/metal/metal_texture.hpp"

#include <vitreo/present_cpu.hpp>
#include <vitreo/ab_cycle.hpp>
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

/// set_pass_merge_for_test: 0 the environment, 1 merge, 2 do not.
std::atomic<int> g_pass_merge_for_test{0};
}  // namespace

bool pass_merge_enabled() {
    const int pinned = g_pass_merge_for_test.load(std::memory_order_relaxed);
    if (pinned != 0) return pinned == 1;
    const bool on = switches::graphics_metal::metal_pass_merge.enabled();
    return on;
}

/// VITREO_GPU_WATCH_SPLIT=1: every pass (and dispatch) ends its command
/// buffer, so a stuck buffer names one pass's draws. No pass merges then.
bool gpu_watch_split() {
    const bool split = switches::graphics_metal::gpu_watch_split.enabled();
    return split;
}

namespace {

// parentTexture retains and walks a view chain, and respondsToSelector is
// another message. Both run for every resident resource of every draw.
// The answer does not change for the life of the object, so it is stored on
// the object and the steady-state path is one associated-object load.
// NSNull means the object is not a texture. An NSValue holds the root.
const char kTextureRootKey = 0;

id cached_texture_tag(void* object) {
    if (object == nullptr) return nil;
    return objc_getAssociatedObject((__bridge id)object, &kTextureRootKey);
}

void store_texture_tag(void* object, id tag) {
    objc_setAssociatedObject((__bridge id)object, &kTextureRootKey, tag,
                             OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}

}  // namespace

/// The texture a view was made from, or @p texture itself.
/// A non-texture returns nullptr. Callers that already know they hold a
/// texture still receive that texture or its parent.
void* texture_root(void* texture) {
    if (texture == nullptr) return nullptr;
    id cached = cached_texture_tag(texture);
    if (cached == [NSNull null]) return nullptr;
    if (cached != nil) return [cached pointerValue];
    id obj = (__bridge id)texture;
    if (![obj respondsToSelector:@selector(parentTexture)]) {
        store_texture_tag(texture, [NSNull null]);
        return nullptr;
    }
    id<MTLTexture> t = (id<MTLTexture>)obj;
    while (t.parentTexture != nil) t = t.parentTexture;
    void* root = (__bridge void*)t;
    store_texture_tag(texture, [NSValue valueWithPointer:root]);
    return root;
}

namespace {

/// A view whose format selects the stencil plane of a depth-stencil texture
/// (Metal: the X32_Stencil8 / X24_Stencil8 view formats, or a Stencil8
/// texture itself). Sampling any other format of such a texture reads depth.
bool view_reads_stencil(void* texture) {
    const MTLPixelFormat format = [(__bridge id<MTLTexture>)texture pixelFormat];
    return format == MTLPixelFormatX32_Stencil8 ||
#if TARGET_OS_OSX
           format == MTLPixelFormatX24_Stencil8 ||
#endif
           format == MTLPixelFormatStencil8;
}

bool object_is_texture(void* object) {
    if (object == nullptr) return false;
    id cached = cached_texture_tag(object);
    if (cached == [NSNull null]) return false;
    if (cached != nil) return true;
    return texture_root(object) != nullptr;
}

}  // namespace

void MetalSubmitQueue::set_pass_merge_for_test(
    std::optional<bool> merge) noexcept {
    g_pass_merge_for_test.store(!merge ? 0 : *merge ? 1 : 2,
                                std::memory_order_relaxed);
}

bool MetalSubmitQueue::can_continue_pass(const CsBeginPass& next) const {
    if (!pass_merge_enabled() || m_open_pass == 0 || !m_open_pass_ended ||
        m_open_begin == nullptr) {
        return false;
    }
    return descriptors_continue(*m_open_begin, next);
}

bool MetalSubmitQueue::descriptors_continue(const CsBeginPass& open,
                                            const CsBeginPass& next) {
    // Continuing is equivalent to ending and re-beginning with Load only if
    // nothing happens to the contents at the boundary: no clear, no discard,
    // no resolve.
    if (!next.preserve || next.clear_color || next.color_clear_mask != 0 ||
        next.clear_depth || next.clear_stencil || next.resolve != nullptr ||
        open.resolve != nullptr) {
        return false;
    }
    // A discard marker is not a pass. A pass a discard reached loads that
    // attachment DontCare, and the pass before it may have dropped the
    // store of that view (plan_store_elision): continuing would lose both.
    if (next.discard_only || open.discard_only ||
        next.color_load_discard_mask != 0 || next.depth_load_discard ||
        next.stencil_load_discard) {
        return false;
    }
    if (next.color_count != open.color_count) return false;
    for (u32 i = 0; i < next.color_count && i < next.colors.size(); ++i) {
        if (next.colors[i] != open.colors[i]) return false;
        if (next.colors[i] == nullptr) continue;
        if (next.color_levels[i] != open.color_levels[i] ||
            next.color_slices[i] != open.color_slices[i] ||
            next.color_depth_planes[i] != open.color_depth_planes[i]) {
            return false;
        }
    }
    if (next.depth != open.depth || next.stencil != open.stencil) return false;
    if (next.depth != nullptr && (next.depth_level != open.depth_level ||
                                  next.depth_slice != open.depth_slice)) {
        return false;
    }
    // The visibility buffer is part of the descriptor; the offset is encoder
    // state, set per pass below.
    // A depth-free encoder has no depth view (plan_depth_free).
    if (next.depth_free != open.depth_free) return false;
    return next.render_target_array_length ==
               open.render_target_array_length &&
           next.default_width == open.default_width &&
           next.default_height == open.default_height &&
           next.default_samples == open.default_samples &&
           next.center_samples == open.center_samples &&
           next.visibility_buffer == open.visibility_buffer &&
           next.visibility_accumulate == open.visibility_accumulate;
}

const char* MetalSubmitQueue::pass_break_reason(const CsBeginPass& next) const {
    if (!pass_merge_enabled()) return "merge-disabled";
    if (!m_open_pass_ended) return "open-pass-not-ended";
    if (m_open_begin == nullptr) return "no-open-begin";
    const CsBeginPass& open = *m_open_begin;
    if (!next.preserve) return "next-discards";
    if (next.clear_color || next.color_clear_mask != 0 || next.clear_depth ||
        next.clear_stencil) {
        return "next-clears";
    }
    if (next.discard_only || open.discard_only) return "discard-marker";
    if (next.color_load_discard_mask != 0 || next.depth_load_discard ||
        next.stencil_load_discard) {
        return "next-load-discards";
    }
    if (next.resolve != nullptr || open.resolve != nullptr) return "resolve";
    if (next.color_count != open.color_count) return "color-count";
    for (u32 i = 0; i < next.color_count && i < next.colors.size(); ++i) {
        if (next.colors[i] != open.colors[i]) return "color-target";
        if (next.colors[i] == nullptr) continue;
        if (next.color_levels[i] != open.color_levels[i] ||
            next.color_slices[i] != open.color_slices[i] ||
            next.color_depth_planes[i] != open.color_depth_planes[i]) {
            return "color-subresource";
        }
    }
    if (next.depth != open.depth) return "depth-target";
    if (next.stencil != open.stencil) return "stencil-attachment";
    if (next.depth != nullptr && (next.depth_level != open.depth_level ||
                                  next.depth_slice != open.depth_slice)) {
        return "depth-subresource";
    }
    if (next.render_target_array_length != open.render_target_array_length) {
        return "array-length";
    }
    if (next.default_width != open.default_width ||
        next.default_height != open.default_height ||
        next.default_samples != open.default_samples) {
        return "attachmentless-extent";
    }
    if (next.center_samples != open.center_samples) return "center-samples";
    if (next.depth_free != open.depth_free) return "depth-free";
    if (next.visibility_buffer != open.visibility_buffer) {
        return (next.visibility_buffer == nullptr) !=
                       (open.visibility_buffer == nullptr)
                   ? "visibility-on-off"
                   : "visibility-buffer";
    }
    if (next.visibility_accumulate != open.visibility_accumulate) {
        return "visibility-mode";
    }
    return "continuable";
}

const char* MetalSubmitQueue::attachment_read_label(const CsDraw& draw) const {
    // DIAGNOSTIC: which binding of @p draw matched an attachment of the open
    // pass (the first one draw_needs_own_encoder would find), whether that
    // attachment is the depth or a colour target, and whether the draw names
    // the attachment's own view or another view of the same texture.
    if (m_open_begin == nullptr) return "draw-restart:reads-attachment";
    const CsBeginPass& open = *m_open_begin;
    const auto classify = [&](void* texture) -> int {
        if (texture == nullptr) return 0;
        void* const root = texture_root(texture);
        const auto match = [&](void* attachment) -> int {
            if (attachment == nullptr) return 0;
            if (attachment == texture) return 1;
            return texture_root(attachment) == root ? 2 : 0;
        };
        if (const int m = match(open.depth)) return m;               // depth
        for (u32 i = 0; i < open.color_count && i < open.colors.size(); ++i) {
            if (const int m = match(open.colors[i])) return m + 2;   // colour
        }
        return 0;
    };
    static const char* const kLabels[3][5] = {
        {"", "draw-restart:slot/depth/same-view",
         "draw-restart:slot/depth/other-view",
         "draw-restart:slot/color/same-view",
         "draw-restart:slot/color/other-view"},
        {"", "draw-restart:vs-slot/depth/same-view",
         "draw-restart:vs-slot/depth/other-view",
         "draw-restart:vs-slot/color/same-view",
         "draw-restart:vs-slot/color/other-view"},
        {"", "draw-restart:table/depth/same-view",
         "draw-restart:table/depth/other-view",
         "draw-restart:table/color/same-view",
         "draw-restart:table/color/other-view"},
    };
    for (usize i = 0; i < graphics::BACKEND_UAV_TEXTURE_BASE &&
                      i < draw.textures.size();
         ++i) {
        if (const int k = classify(draw.textures[i])) return kLabels[0][k];
    }
    for (void* texture : draw.vertex_textures) {
        if (const int k = classify(texture)) return kLabels[1][k];
    }
    for (void* resource : draw.residency()) {
        if (resource == nullptr ||
            !object_is_texture(resource)) {
            continue;
        }
        if (const int k = classify(resource)) return kLabels[2][k];
    }
    return "draw-restart:reads-attachment";
}

void MetalSubmitQueue::note_pass_break(const Op& op) {
    // DIAGNOSTIC, worker thread only. The open encoder (m_open_pass) is about
    // to be closed by `op`: a BeginPass that cannot continue it, or any op
    // other than a draw, an EndPass or a debug marker.
    if (m_open_pass == 0) return;
    const char* reason = nullptr;
    switch (op.kind) {
    case OpKind::Draw:
        if (op.draw && op.pass_id == m_open_pass && m_open_pass_merged &&
            draw_needs_own_encoder(*op.draw)) {
            reason = draw_writes(*op.draw) ? "draw-restart:writes-memory"
                                           : attachment_read_label(*op.draw);
            break;
        }
        return;
    case OpKind::EndPass:
    case OpKind::DebugMarker:
    // Ends the pass only when its group already has other encoders; then
    // the BeginPass after it reports the break.
    case OpKind::OrderingBarrier:
    // Keeps an open render pass (MetalCommandRecorder::stage_barrier).
    case OpKind::StageBarrier:
    // A DrawRun is never recorded under this diagnostic (delta_record.hpp).
    case OpKind::DrawRun:
        return;
    case OpKind::BeginPass:
        // A discard marker is never encoded: it ends nothing.
        if (!op.begin || op.begin->discard_only ||
            can_continue_pass(*op.begin)) {
            return;
        }
        reason = pass_break_reason(*op.begin);
        break;
    case OpKind::Resolve: reason = "op:Resolve"; break;
    case OpKind::BlitRegion: reason = "op:BlitRegion"; break;
    case OpKind::CopyBuffer: reason = "op:CopyBuffer"; break;
    case OpKind::FillBuffer: reason = "op:FillBuffer"; break;
    case OpKind::UploadTexture: reason = "op:UploadTexture"; break;
    case OpKind::DownloadTexture: reason = "op:DownloadTexture"; break;
    case OpKind::GenerateMips: reason = "op:GenerateMips"; break;
    case OpKind::Compute: reason = "op:Compute"; break;
    case OpKind::Present: reason = "op:Present"; break;
    case OpKind::SignalFence: reason = "op:SignalFence"; break;
    case OpKind::WaitFence: reason = "op:WaitFence"; break;
    case OpKind::Timestamp:
        // Sampled at an encoder end (metal_timestamp_samples.hpp): it ends
        // nothing, except the rare one that cannot bind.
        if (timestamp_samples::active()) return;
        reason = "op:Timestamp";
        break;
    case OpKind::TileMapping: reason = "op:TileMapping"; break;
    case OpKind::TiledBarrier: reason = "op:TiledBarrier"; break;
    case OpKind::Encode: reason = "op:Encode"; break;
    // Counted where it is resolved (encode_op_attachment_barrier): most are
    // kept inside the pass, and a closing one names why.
    case OpKind::AttachmentBarrier: return;
    case OpKind::Exit: reason = "op:Exit"; break;
    }
    if (reason == nullptr) return;
    note_pass_break_reason(reason, true);
}

void MetalSubmitQueue::note_pass_break_reason(const char* reason, bool ended) {
    if (m_open_pass == 0) return;
    if (ended) frame_profile::note_break(reason);
    static const bool pass_break_diag =
        switches::graphics_shared::metal_pass_break_diag.enabled();
    if (!pass_break_diag) return;
    static std::vector<std::pair<const char*, u64>> counts;
    // The same reasons, for the breaks of a pass with four or more colour
    // targets (a G-buffer): each such break stores and reloads every target.
    static std::vector<std::pair<const char*, u64>> mrt_counts;
    static auto last = std::chrono::steady_clock::now();
    const auto bump = [](std::vector<std::pair<const char*, u64>>& table,
                         const char* label) {
        for (auto& [known, n] : table) {
            if (known == label) {
                ++n;
                return;
            }
        }
        table.emplace_back(label, 1);
    };
    bump(counts, reason);
    if (m_open_begin != nullptr && m_open_begin->color_count >= 4) {
        bump(mrt_counts, reason);
    }
    const auto now = std::chrono::steady_clock::now();
    const double since = std::chrono::duration<double>(now - last).count();
    if (since < 5.0) return;
    std::sort(counts.begin(), counts.end(),
              [](const auto& a, const auto& b) { return a.second > b.second; });
    std::string line;
    for (const auto& [label, n] : counts) {
        char item[96];
        std::snprintf(item, sizeof(item), " %s=%.0f/s", label,
                      static_cast<double>(n) / since);
        line += item;
    }
    std::fprintf(stderr, "[metal-pass-break]%s\n", line.c_str());
    std::sort(mrt_counts.begin(), mrt_counts.end(),
              [](const auto& a, const auto& b) { return a.second > b.second; });
    line.clear();
    for (const auto& [label, n] : mrt_counts) {
        char item[96];
        std::snprintf(item, sizeof(item), " %s=%.0f/s", label,
                      static_cast<double>(n) / since);
        line += item;
    }
    std::fprintf(stderr, "[metal-pass-break-mrt]%s\n", line.c_str());
    mrt_counts.clear();
    counts.clear();
    last = now;
}

void MetalSubmitQueue::clear_attachment_memo() const {
    for (void* resource : m_attachment_memo) release_draw_handle(resource);
    m_attachment_memo.clear();
}

bool MetalSubmitQueue::draw_needs_own_encoder(const CsDraw& draw) const {
    // A UAV or statistics write stays in this encoder. The next draw is
    // ordered with a fragment memory barrier; ending the pass would reload
    // every attachment and hide the tile from hidden-surface removal.
    // Sampling an attachment is ordered without a boundary while nothing in
    // this encoder has changed it: depth (m_open_depth_dirty), stencil
    // (m_open_stencil_dirty) and colour (m_open_color_dirty). A sample then reads the same texels the
    // attachment holds. After a write, the tile and the texture disagree,
    // and the sample needs the store a new encoder performs.
    const bool memo_enabled = switches::graphics_metal::metal_attachment_memo.enabled();
    const bool memo = memo_enabled &&
        !diagnostics::ab_cycle_off("metal-attachment-memo");
    const u8 dirty = static_cast<u8>((m_open_color_dirty ? 1u : 0u) |
                                   (m_open_depth_dirty ? 2u : 0u) |
                                   (m_open_stencil_dirty ? 4u : 0u));
    if (!memo || dirty != m_attachment_memo_dirty) {
        clear_attachment_memo();
        m_attachment_memo_dirty = dirty;
    }
    // Roots from this thread's memo (HandleRootMemo): the same few textures
    // come back draw after draw.
    HandleRootMemo& roots = encode_root_memo();
    void* const depth = m_open_begin != nullptr ? m_open_begin->depth : nullptr;
    void* const depth_root = roots.root_of(depth);
    const auto attached = [&](void* texture) {
        if (texture == nullptr) return false;
        void* const root = roots.root_of(texture);
        if (depth != nullptr && (texture == depth || root == depth_root)) {
            // The plane this view reads: a stencil view reads the stencil
            // plane, every other view of a depth(-stencil) texture the depth
            // plane. Only a write to that plane left the tile ahead of it.
            return view_reads_stencil(texture) ? m_open_stencil_dirty
                                               : m_open_depth_dirty;
        }
        for (u32 i = 0; i < m_open_attachment_root_count; ++i) {
            if (m_open_attachment_roots[i] == texture ||
                m_open_attachment_roots[i] == root) {
                return m_open_color_dirty;
            }
        }
        return false;
    };
    if (!draw.resources_in_tables) {
        for (usize i = 0; i < graphics::BACKEND_UAV_TEXTURE_BASE &&
                          i < draw.textures.size();
             ++i) {
            if (attached(draw.textures[i])) return true;
        }
        for (void* texture : draw.vertex_textures) {
            if (attached(texture)) return true;
        }
    }
    // What a descriptor table reaches, which is where a table-mode shader's
    // t# textures are. The list also holds buffers, which have no parent.
    for (void* resource : draw.residency()) {
        if (resource == nullptr) continue;
        if (memo && m_attachment_memo.contains(resource)) continue;
        if (roots.root_of(resource) != nullptr && attached(resource)) return true;
        // Bound retained memory even for a long-lived encoder. Uncached
        // resources still take the complete check above on every draw.
        if (memo && m_attachment_memo.size() < 4096u &&
            m_attachment_memo.insert(resource).second) retain_draw_handle(resource);
    }
    return false;
}

bool MetalSubmitQueue::fold_draw_needs_split_locked(const CsDraw& draw) const {
    // The record-time form of draw_needs_own_encoder. Colour uses the same
    // dirty bit the draws so far have set, so a sample recorded before any
    // colour write does not split the pass. Depth still splits here: only
    // the encoder knows whether the depth attachment is dirty, and the
    // split hands that decision back to it. A UAV write does not split.
    const CsBeginPass* const open = m_fold.begin;
    void* const depth = open != nullptr ? open->depth : nullptr;
    // A folded pass draws from the same few textures draw after draw, and an
    // uncached root is an associated-object lookup: per bound slot per draw
    // that was 2% of a D3D11 title's render thread, and with a per-fold cache
    // that reset almost every draw, 7.5% of a D3D12 title's replay. Roots do
    // not depend on the fold, so the memo outlives folds; its entries hold
    // their handles, so it is released once a frame.
    const u64 gen = m_submit_gen_published.load(std::memory_order_acquire);
    if (m_fold_roots_present != m_present_count ||
        gen - m_fold_roots_gen >= kFoldRootsLists) {
        m_fold_roots.flush();
        m_fold_roots_present = m_present_count;
        m_fold_roots_gen = gen;
    }
    HandleRootMemo& roots = m_fold_roots;
    void* const depth_root = roots.root_of(depth);
    // Whether a texture whose root is @p root samples an attachment.
    const auto attached = [&](void* texture, void* root) {
        if (depth != nullptr && (texture == depth || root == depth_root)) {
            return true;
        }
        if (!m_fold.color_dirty) return false;
        for (u32 i = 0; i < m_fold.root_count; ++i) {
            if (m_fold.roots[i] == texture || m_fold.roots[i] == root) {
                return true;
            }
        }
        return false;
    };
    const auto splits = [&](void* texture) {
        return texture != nullptr && attached(texture, roots.root_of(texture));
    };
    for (usize i = 0; i < graphics::BACKEND_UAV_TEXTURE_BASE &&
                      i < draw.textures.size();
         ++i) {
        if (splits(draw.textures[i])) return true;
    }
    for (void* texture : draw.vertex_textures) {
        if (splits(texture)) return true;
    }
    // What a descriptor table reaches; the list also holds buffers, which
    // have no root.
    for (void* resource : draw.residency()) {
        if (resource == nullptr) continue;
        void* const root = roots.root_of(resource);
        if (root != nullptr && attached(resource, root)) return true;
    }
    return false;
}

} // namespace vitreo::graphics
