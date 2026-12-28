// SPDX-License-Identifier: LGPL-2.1-only

/// @file metal_submit_queue_present.mm
/// @brief Present: recording, the per-chain staging textures and the
///        drawable blit.

#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <CoreFoundation/CoreFoundation.h>
#import <pthread.h>

#include <cmath>
#include "graphics/metal/graphics_metal_switches.hpp"
#include "graphics/metal/metal_gpu_watch.hpp"
#include "core/base/profile_switches.hpp"
#include "graphics/metal/metal_submit_queue.hpp"
#include "graphics/metal/metal_submit_queue_internal.hpp"
#include "graphics/metal/metal_tiled.hpp"
#include "graphics/metal/metal_shared_resource.hpp"
#include "graphics/metal/metal_command.hpp"
#include "graphics/metal/metal_device.hpp"
#include "graphics/metal/metal_frame_pacer.hpp"
#include "graphics/metal/metal_swapchain.hpp"
#include "graphics/metal/metal_texture.hpp"

#include <vitreo/present_cpu.hpp>
#include <vitreo/ab_cycle.hpp>
#include "graphics/common/gpu_busy.hpp"
#include "graphics/common/present_rate.hpp"
#include "graphics/shaders/compile_profile.hpp"
#include "graphics/shaders/minmax_reduction.hpp"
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

void MetalSubmitQueue::record_present(MetalSwapchain* swapchain,
                                      void* src_texture, u32 width, u32 height,
                                      u32 sync_interval, u32 src_x,
                                      u32 src_y) {
    Op op{};
    op.kind = OpKind::Present;
    op.swapchain = swapchain;
    op.present_src = src_texture;
    op.present_src_x = src_x;
    op.present_src_y = src_y;
    op.width = width;
    op.height = height;
    op.vsync = sync_interval != 0;
    op.sync_interval = sync_interval;
    // VITREO_PRESENT_RATE also counts ATTEMPTS here. Completed presents alone
    // cannot tell "the guest only asked for 15 fps" from "the guest asked for
    // 60 and we dropped three quarters of them" -- and the drawable mailbox
    // does skip a frame when CoreAnimation has not recycled one. The ratio is
    // the answer.
    static const bool rate_on = switches::profile::present_rate.enabled();
    if (rate_on) {
        // [present-cpu]: CPU per frame of the presenting thread (this one --
        // the guest's own, the render thread) and of every named guest
        // thread, per [ab-cycle] arm (vitreo/present_cpu.hpp).
        diagnostics::present_cpu::note_present();
        static std::mutex amu;
        static u64 attempts = 0;
        static double last = 0.0;
        const double now = std::chrono::duration<double>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        std::lock_guard<std::mutex> lock(amu);
        ++attempts;
        if (last == 0.0) last = now;
        if (now - last >= 1.0) {
            std::fprintf(stderr, "[present-attempts] %.1f/s\n",
                         attempts / (now - last));
            attempts = 0;
            last = now;
        }
    }
    retain(op.present_src);
    append(std::move(op));
}

void MetalSubmitQueue::forget_swapchain(const MetalSwapchain* swapchain) {
    if (swapchain == nullptr) return;
    // Drain first: the worker may still be encoding a present that reads this
    // chain's staging textures.
    wait_until_present_idle();
    std::lock_guard<std::mutex> lock(m_mu);
    for (MetalSubmitQueue* queue : {this, m_independent}) {
        if (queue == nullptr) continue;
        const auto it = queue->m_staging_by_chain.find(swapchain);
        if (it == queue->m_staging_by_chain.end()) continue;
        if (&it->second == queue->m_staging_current) queue->m_staging_current = nullptr;
        queue->m_staging_by_chain.erase(it);
    }
}

bool MetalSubmitQueue::ensure_staging(const MetalSwapchain* chain, void* src,
                                     u32 width, u32 height) {
    if (chain == nullptr || src == nullptr || width == 0 || height == 0) {
        return false;
    }
    id<MTLTexture> source = (__bridge id<MTLTexture>)src;
    if (source == nil) {
        return false;
    }
    const u32 format = static_cast<u32>(source.pixelFormat);

    // DXGI: the back buffers belong to the SWAP CHAIN (IDXGISwapChain
    // BufferCount), not to whatever presents them. Keying this cache on the
    // chain is that contract; keying it on the last presented size, as it used
    // to be, is what made a compositing UI reallocate two private MTLTextures
    // on nearly every present -- ~37 hosted child windows at different sizes
    // all funnel through this one queue, so consecutive presents rarely
    // matched.
    PresentStaging& staging = m_staging_by_chain[chain];
    m_staging_current = &staging;

    if (staging.textures[0] && staging.textures[1] &&
        staging.textures[0]->handle() != nullptr &&
        staging.textures[1]->handle() != nullptr &&
        staging.width == width && staging.height == height &&
        staging.format == format) {
        return true;
    }
    TextureDesc desc{};
    desc.width = width;
    desc.height = height;
    desc.pixel_format = format;
    desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    desc.storage_mode = MTLStorageModePrivate;
    void* device = MetalDevice::instance().device_ptr();
    for (auto& texture : staging.textures) {
        texture = std::make_unique<MetalTexture>(device, desc);
        if (!texture || texture->handle() == nullptr) {
            staging.textures[0].reset();
            staging.textures[1].reset();
            return false;
        }
    }
    staging.width = width;
    staging.height = height;
    staging.format = format;
    staging.slot = 0;
    return true;
}

const MetalSubmitQueue::Op* MetalSubmitQueue::present_of(const OpList& ops) {
    const Op* present = nullptr;
    for (const Op& op : ops) {
        if (op.kind == OpKind::Present) {
            present = &op;
        }
    }
    if (present == nullptr || present->swapchain == nullptr ||
        present->present_src == nullptr) {
        return nullptr;
    }
    return present;
}

namespace {

[[nodiscard]] bool gamma_wanted() {
    auto& metal = MetalDevice::instance();
    return metal.present_gamma_active() && metal.present_gamma_lut() != nullptr &&
           metal.present_gamma_compute_pso() != nullptr;
}

}  // namespace

void MetalSubmitQueue::encode_present_gamma(void* from, void* to, u32 width, u32 height) {
    auto& metal = MetalDevice::instance();
    m_recorder->ensure_begun();
    const MarkedWrites host_only_texture(*this, nothing_marked());
    m_recorder->begin_compute();
    m_recorder->set_compute_pipeline(metal.present_gamma_compute_pso());
    m_recorder->set_compute_texture(from, 0);
    m_recorder->set_compute_texture(to, 1);
    m_recorder->set_compute_texture(metal.present_gamma_lut(), 2);
    constexpr u32 kTx = 16;
    constexpr u32 kTy = 16;
    const u32 gx = (width + kTx - 1u) / kTx;
    const u32 gy = (height + kTy - 1u) / kTy;
    m_recorder->dispatch(gx, gy, 1, kTx, kTy, 1);
    m_recorder->end_compute();
}

void MetalSubmitQueue::copy_present_source(const Op& present, void* to) {
    m_recorder->ensure_begun();
    const MarkedWrites host_only_texture(*this, nothing_marked());
    m_recorder->blit_copy_texture_region(
        present.present_src, present.present_src_x, present.present_src_y, to,
        0, 0, present.width, present.height, 0, 0, 0, 0);
}

void MetalSubmitQueue::stage_present(const Op& present) {
    m_present_paced = false;
    if (present.present_src == nullptr) return;
    if (present.swapchain != nullptr && present.width != 0 && present.height != 0) {
        const u32 format =
            static_cast<u32>(((__bridge id<MTLTexture>)present.present_src).pixelFormat);
        if (const auto pacer = present.swapchain->frame_pacer(format)) {
            m_present_paced = true;
            stage_for_pacer(*pacer, present);
            return;
        }
    }
    if (!ensure_staging(present.swapchain, present.present_src, present.width, present.height)) {
        return;
    }
    if (present.swapchain != nullptr) {
        present.swapchain->claim_staging(
            &m_staging_current->held[m_staging_current->slot]);
    }
    copy_present_source(present, m_staging_current->textures[m_staging_current->slot]->handle());
}

void MetalSubmitQueue::stage_for_pacer(MetalFramePacer& pacer, const Op& present) {
    const bool gamma = gamma_wanted();
    void* const texture =
        pacer.claim(present.width, present.height, present.vsync ? present.sync_interval : 0, gamma);
    if (texture == nullptr) return;  // not shown
    void* copy = texture;
    if (gamma) {
        // The ramp reads one texture and writes another.
        if (!ensure_staging(present.swapchain, present.present_src, present.width, present.height)) {
            return;
        }
        copy = m_staging_current->textures[m_staging_current->slot]->handle();
    } else if (m_staging_by_chain.erase(present.swapchain) != 0) {
        m_staging_current = nullptr;  // the pacer has its own
    }
    copy_present_source(present, copy);
    if (gamma) encode_present_gamma(copy, texture, present.width, present.height);
    pacer.submit(m_recorder->command_buffer());
}

void MetalSubmitQueue::log_present_rate(const MetalSwapchain* swapchain) {
    // VITREO_PRESENT_RATE=1: presents actually completed, per second,
    // total and for the busiest chain. This is the number that separates
    // "each surface is correctly capped at the display refresh" from
    // "N surfaces are sharing one refresh between them" -- the two look
    // identical from CPU usage alone, and only the second is a pacing bug.
    static const bool rate_on = switches::profile::present_rate.enabled();
    if (rate_on) {
        static std::mutex rate_mu;
        static std::unordered_map<const MetalSwapchain*, u64> per_chain;
        static std::unordered_map<const MetalSwapchain*, double> chain_last_ms;
        static u64 total = 0;
        static double last = 0.0;
        static double max_gap_ms = 0.0;
        static double max_gap_at_ms = 0.0;
        const double now_ms = diagnostics::present_cpu::host_mono_ms();
        const double now = now_ms / 1000.0;
        std::lock_guard<std::mutex> lock(rate_mu);
        ++per_chain[swapchain];
        ++total;
        // Longest interval between two presents of one chain in this
        // window, and the host time it ended: a long frame to correlate
        // with other meters' t_ms.
        double& chain_last = chain_last_ms[swapchain];
        if (chain_last != 0.0 && now_ms - chain_last > max_gap_ms) {
            max_gap_ms = now_ms - chain_last;
            max_gap_at_ms = now_ms;
        }
        chain_last = now_ms;
        if (last == 0.0) last = now;
        if (now - last >= 1.0) {
            u64 best = 0;
            for (const auto& [chain, n] : per_chain) best = std::max(best, n);
            const double seconds = now - last;
            const double busiest =
                static_cast<double>(best) / seconds;
            const auto gpu = recent_gpu_busy(gpu_busy_clock_s());
            const double gpu_ms = busiest > 0.0 ? gpu.busy_ms / busiest : 0.0;
            const auto shader_counts = compile_profile::snapshot();
            const DisplayWaits waits = display_waits();
            static DisplayWaits waits_before{};
            // Metal command buffers: ~0.1 ms of kernel time each.
            const u64 commits = gpu_watch::commits();
            static u64 commits_before = 0;
            // What frame generation shows; both 0 while it is off.
            const ShownPictures shown = shown_pictures(present_clock_ns());
            std::fprintf(stderr,
                "[present-rate] %.1f/s total over %zu chains, busiest %.1f/s "
                "t_ms=%.1f max_gap_ms=%.2f max_gap_at_ms=%.1f "
                "gpu_ms=%.1f gpu_busy_ms=%.1f minmax=%u "
                "sampler_minmax=%llu static_minmax=%llu border_records=%llu "
                "features=%u non_norm_records=%llu "
                "pso_builds=%llu pso_hits=%llu pso_misses=%llu ab=%s "
                "sampler_buf_hits=%llu sampler_buf_misses=%llu "
                "display_waits=%llu display_wait_ms=%.2f replaced=%llu "
                "commits=%.1f/s shown=%u generated=%u\n",
                static_cast<double>(total) / seconds, per_chain.size(),
                busiest, now_ms, max_gap_ms, max_gap_at_ms, gpu_ms,
                gpu.busy_ms, minmax_reduction_enabled() ? 1u : 0u,
                static_cast<unsigned long long>(shader_counts.samplers[compile_profile::SamplerMinMax]),
                static_cast<unsigned long long>(shader_counts.samplers[compile_profile::StaticSamplerMinMax]),
                static_cast<unsigned long long>(shader_counts.samplers[compile_profile::SamplerRecordBorderTwin]),
                enabled_sampler_features(),
                static_cast<unsigned long long>(shader_counts.samplers[compile_profile::SamplerRecordNonNormalized]),
                static_cast<unsigned long long>(shader_counts.count[compile_profile::MetalRenderState]),
                static_cast<unsigned long long>(shader_counts.cache[compile_profile::MetalRenderHit]),
                static_cast<unsigned long long>(shader_counts.cache[compile_profile::MetalRenderMiss]),
                diagnostics::ab_cycle_arm_name(),
                static_cast<unsigned long long>(shader_counts.cache[compile_profile::SamplerBufferHit]),
                static_cast<unsigned long long>(shader_counts.cache[compile_profile::SamplerBufferMiss]),
                static_cast<unsigned long long>(waits.count - waits_before.count),
                static_cast<double>(waits.ns - waits_before.ns) / 1e6,
                static_cast<unsigned long long>(waits.replaced - waits_before.replaced),
                static_cast<double>(commits - commits_before) / seconds, shown.all, shown.generated);
            waits_before = waits;
            commits_before = commits;
            per_chain.clear();
            if (chain_last_ms.size() > 64) chain_last_ms.clear();
            total = 0;
            last = now;
            max_gap_ms = 0.0;
            max_gap_at_ms = 0.0;
        }
    }
}

void MetalSubmitQueue::show_present(const Op* present) {
    if (m_present_paced) {
        log_present_rate(present->swapchain);
        present->swapchain->request_layer_refit();
        present->swapchain->note_frame(present->width, present->height);
        return;
    }
    @autoreleasepool {
        if (!m_recorder) {
            m_recorder = std::make_unique<MetalCommandRecorder>(native_queue());
        }
        if (!ensure_staging(present->swapchain, present->present_src,
                            present->width, present->height)) {
            return;
        }
        PresentStaging& staging_set = *m_staging_current;
        const u32 written_slot = staging_set.slot;
        void* staging = staging_set.textures[written_slot]->handle();
        void* present_src = staging;
        if (gamma_wanted()) {
            present->swapchain->claim_staging(
                &staging_set.held[written_slot ^ 1u]);
            void* dest = staging_set.textures[written_slot ^ 1u]->handle();
            encode_present_gamma(staging, dest, present->width, present->height);
            present_src = dest;
        }
        const u32 image_slot =
            present_src == staging ? written_slot : (written_slot ^ 1u);
        staging_set.slot = written_slot ^ 1u;
        // Ready Present still refits. INTERVAL_IMMEDIATE must not park this
        // worker in nextDrawable -- that backs up submit() via presents_inflight
        // and turns a vsync-off load loop into a ~1.5 ms Present tax. A missed
        // drawable skips only the layer blit; draws and the staging copy already
        // ran. INTERVAL_ONE still waits. This is not Present-skip (that dropped
        // Draw/Clear for 8 ms and flickered).
        log_present_rate(present->swapchain);
        present->swapchain->request_layer_refit();
        // The submit WORKER never parks in drawable acquisition, whatever
        // interval the guest asked for.
        //
        // `next_drawable_blocking()` waits for CoreAnimation to recycle a
        // drawable, and that recycle is driven by the MAIN run loop at display
        // refresh. Parking the worker there backs up `submit()` through the
        // worker handoff, and `submit()` runs on the GUEST thread -- so a
        // guest that presents from the same thread it loads on gets throttled
        // to refresh rate. Sampling one load: the worker sat in
        // nextDrawable for 9,855 of 9,877 samples and the guest thread sat in
        // submit() for 92% of the window, while the actual translated work is
        // ~1.5 s. Skipping the park took the guest's blocked samples from
        // 9,565 to 434.
        //
        // Dropping the frame is the right thing and not a semantic loss:
        // `ensure_staging` above has ALREADY copied the backbuffer, so the
        // guest's content is safe and only the layer blit is skipped -- the
        // case the code below and `next_drawable()` were written for. A frame
        // that cannot get a drawable is a frame the compositor was never going
        // to display, because drawables are recycled at refresh rate.
        // INTERVAL_ONE promises at most one displayed frame per refresh, which
        // this still honours; what it stops promising is that Present STALLS
        // the caller; the presentation interval governs display cadence.
        //
        // The main-thread path keeps the blocking form: there CFRunLoop can
        // actually drive the recycle, so waiting is productive rather than
        // dead time.
        const bool worker_may_park = switches::graphics_metal::present_blocking.enabled();
        const bool on_main = pthread_main_np() != 0;
        void* drawable = (present->vsync && (on_main || worker_may_park))
            ? present->swapchain->next_drawable_blocking()
            : present->swapchain->next_drawable();
        if (drawable) {
            m_recorder->ensure_begun();
            id<CAMetalDrawable> metal_drawable =
                (__bridge id<CAMetalDrawable>)drawable;
            const u32 dest_w = static_cast<u32>(metal_drawable.texture.width);
            const u32 dest_h = static_cast<u32>(metal_drawable.texture.height);
            const u32 blit_w = std::min(present->width, dest_w);
            const u32 blit_h = std::min(present->height, dest_h);
            if (blit_w > 0 && blit_h > 0) {
                m_recorder->blit_copy_texture(
                    present_src, (__bridge void*)metal_drawable.texture, blit_w,
                    blit_h);
                present->swapchain->present(m_recorder->command_buffer(),
                                            present->sync_interval);
                m_recorder->commit();
            }
        } else if (present_src != nullptr && present->width > 0 &&
                   present->height > 0) {
            // Gamma (when active) is on this recorder. Commit it before the
            // deferred drawable blit so the GPU applies it first.
            if (m_recorder != nullptr && m_recorder->has_command_buffer()) {
                m_recorder->commit();
            }
            // The drawable was not waiting. Hold this staging texture and
            // blit when the acquire completes, instead of dropping the frame.
            // Two held textures is the staging depth: a third synchronized
            // present waits, which is display backpressure, not a missed
            // race. An immediate one replaces the frame that waits.
            while (!present->swapchain->enqueue_layer_blit(
                present_src, present->width, present->height,
                present->sync_interval, &staging_set.held[image_slot], native_queue())) {
                present->swapchain->wait_for_blit_slot();
            }
        }
    }
}

} // namespace vitreo::graphics
