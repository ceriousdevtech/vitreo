// SPDX-License-Identifier: LGPL-2.1-only
/// @file d3d11_swapchain_present.cpp
/// @brief IDXGISwapChain::Present and IDXGISwapChain1::Present1: frame
///        presentation, present-parameter validation and the
///        VITREO_D3D11_DUMP_PRESENT source dump.
///        Split out of d3d11_swapchain.cpp as verbatim code motion.
#include "winapi/graphics/d3d11/d3d11.hpp"
#include "core/sync/wait_attrib.hpp"
#include "winapi/graphics/d3d11/d3d11_switches.hpp"
#include "graphics/common/present_rate.hpp"
#include "graphics/contracts/present_pacing.hpp"
#include "winapi/graphics/common/graphics_locks.hpp"
#include "winapi/core/guest_com.hpp"
#include "winapi/graphics/d3d11/d3d11_caps_log.hpp"
#include "winapi/graphics/d3d11/d3d11_in_chain.hpp"
#include "winapi/graphics/d3d11/d3d11_internal.hpp"
#include "winapi/graphics/d3d11/d3d11_swapchain_internal.hpp"
#include "winapi/graphics/d3d11/d3d11_state_census.hpp"
#include "winapi/graphics/d3d11/d3d11_stdcall.hpp"
#include "winapi/graphics/common/gpu_event_signaler.hpp"
#include "winapi/graphics/common/shared_keyed_mutex.hpp"
#include "winapi/common/virtual_display_modes.hpp"

#include "graphics/contracts/backend_device.hpp"
#include "graphics/common/diagnostic_path.hpp"
#include "core/memory/guest_memory.hpp"
#include "winapi/graphics/dxgi/dxgi.hpp"
#include "winapi/core/marshaler.hpp"
#include <vitreo/diagnostics.hpp>
#include <vitreo/virtual_tsc.hpp>

#include <algorithm>
#include <cmath>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <unistd.h>
#include <cstring>
#include <limits>
#include <map>
#include <mutex>
#include <string>
#include <optional>
#include <unordered_map>
#include <thread>
#include <utility>
#include <vector>

namespace vitreo::winapi::inline d3d11 {

namespace {

// VITREO_D3D11_DUMP_PRESENT=<path> (%p = pid, %u = that call site's present
// count) with optional VITREO_D3D11_DUMP_PRESENT_AFTER=<n> (default 1): one
// binary PPM of the pre-present source per call site, at its first present
// numbered >= n. Read once.
struct PresentSourceDumpConfig {
    bool set{false};
    std::string path;
    unsigned after{1};
};

const PresentSourceDumpConfig& present_source_dump_config() {
    static const PresentSourceDumpConfig config = [] {
        PresentSourceDumpConfig c;
        if (const char* path = std::getenv("VITREO_D3D11_DUMP_PRESENT")) {
            c.set = true;
            c.path = path;
        }
        if (const char* after =
                std::getenv("VITREO_D3D11_DUMP_PRESENT_AFTER")) {
            c.after = static_cast<unsigned>(std::strtoul(after, nullptr, 0));
        }
        return c;
    }();
    return config;
}

// The resolved path when a call site's `count`th present is due its one dump.
std::optional<std::string> due_present_source_dump(unsigned count,
                                                   bool dumped) {
    const PresentSourceDumpConfig& c = present_source_dump_config();
    if (dumped || !c.set || count < c.after) return std::nullopt;
    auto path = ::vitreo::graphics::diagnostic_path(
        c.path, static_cast<unsigned long long>(::getpid()), count);
    if (!path || path->empty()) return std::nullopt;
    return path;
}

void write_present_source_ppm(const std::string& path,
                              const std::vector<u8>& rgba, u32 width,
                              u32 height, const char* what) {
    if (FILE* dump = std::fopen(path.c_str(), "wb")) {
        std::fprintf(dump, "P6\n%u %u\n255\n", width, height);
        for (usize offset = 0;
             offset + 3 < static_cast<usize>(width) * height * 4u;
             offset += 4) {
            std::fwrite(rgba.data() + offset, 3, 1, dump);
        }
        std::fclose(dump);
        d3d11_diag("Dumped %s source %s %ux%u", what, path.c_str(), width,
                   height);
    }
}

}  // namespace

::vitreo::graphics::BackendSwapChain::PresentRegion
D3D11Manager::foreign_composition_region(const SwapChain::CompositionClip& clip,
                                        u32 width, u32 height) {
    if (!clip.valid) return {0, 0, width, height};
    const float left = std::max(0.0f, clip.left);
    const float top = std::max(0.0f, clip.top);
    const float right = std::min(static_cast<float>(width), clip.right);
    const float bottom = std::min(static_cast<float>(height), clip.bottom);
    if (right <= left || bottom <= top) return {};
    const auto clipped_width = static_cast<u32>(right - left);
    const auto clipped_height = static_cast<u32>(bottom - top);
    if (clipped_width == 0 || clipped_height == 0) return {};
    return {static_cast<u32>(left), static_cast<u32>(top),
            clipped_width, clipped_height};
}

bool D3D11Manager::present_swap_chain_frame(GuestAddr address,
                                            u32 sync_interval, u32 flags,
                                            bool rotate) {
    ++m_diag_frame;
    dump_render_targets_if_requested();
    indirect_check_on_present();
    auto swap_chain = m_swap_chains.find_live(address);
    if (swap_chain == nullptr) {
        return false;
    }
    if (!swap_chain->backend) {
        // CreateSwapChainForComposition is intentionally windowless. DXGI
        // does not require IDCompositionVisual::SetContent to precede
        // Present/Present1, so retain the latest valid frame until Commit
        // binds the chain to a composition target.
        if (!swap_chain->composition ||
            swap_chain->desc.output_window != 0) {
            return false;
        }
        swap_chain->pending_sync_interval = sync_interval;
        swap_chain->pending_present_flags = flags;
        swap_chain->pending_present = true;
        d3d11_diag(
            "Queue deferred composition present chain=0x%llx sync=%u "
            "flags=0x%x",
            static_cast<unsigned long long>(address), sync_interval, flags);
        return true;
    }
    ::vitreo::graphics::BackendTexture2D* source = nullptr;
    auto texture = m_textures.find_live(swap_chain->back_buffer);
    if (texture != nullptr && texture->backend &&
        texture->backend->valid()) {
        source = texture->backend.get();
    }
    // A multisampled (bitblt) back buffer is shown through its resolve.
    if (source != nullptr && swap_chain->msaa_resolve) {
        if (!m_backend.resolve_texture_2d(
                swap_chain->msaa_resolve.get(), 0, 0, source, 0, 0,
                source->desc().pixel_format)) {
            d3d11_diag("Present chain=0x%llx MSAA resolve failed",
                       static_cast<unsigned long long>(address));
            return false;
        }
        source = swap_chain->msaa_resolve.get();
    }
    // IDXGISwapChain2::SetSourceSize: only [0, 0, w, h] of the buffer is
    // presented (a zero size presents nothing).
    const u32 source_width = swap_chain->source_width;
    const u32 source_height = swap_chain->source_height;
    if (source_width == 0 || source_height == 0) {
        return !rotate ||
               texture == nullptr ||
               advance_flip_back_buffer((*swap_chain), (*texture));
    }
    const bool source_region =
        source != nullptr && (source_width < source->desc().width ||
                              source_height < source->desc().height);

    // Windows permits a device in one process to present to an HWND owned by
    // another. Vitreo maps guest processes to separate macOS host processes,
    // so a CAMetalLayer created here cannot be attached to the owner's
    // NSWindow. Read back only that foreign-HWND path and deliver the real
    // frame to the owner through the configured process transport.
    const u64 hwnd = swap_chain->desc.output_window;
    if (source != nullptr && m_foreign_window_resolver &&
        m_foreign_window_resolver(hwnd)) {
        // Learn DirectComposition: a composition swap chain becomes visible
        // once it is the content of a visual in a committed target tree, and
        // every later Present publishes the new back buffer regardless of what
        // was drawn into it. Deferral is handled by pending_present until the
        // chain is bound; the frame's content must not gate publication.
        // The owner presents a shared surface only as 32-bit BGRA (its
        // CAMetalLayer format, present_shared_window_surface); any other
        // back-buffer format goes through the pixel transport below.
        const u64 shared_handle =
            source->desc().pixel_format == ::vitreo::graphics::PixelFormat::BGRA8Unorm
                ? source->shared_handle()
                : 0u;
        if (shared_handle != 0 && m_window_surface_presenter) {
            // IDXGISwapChain::Present queues the frame and returns; SyncInterval
            // 0 must not wait (Microsoft Learn). GPU writes still have to finish
            // before the HWND owner reads the IOSurface, so wait_idle runs on a
            // worker. Flip-model interval 0 also discards superseded frames --
            // keep only the latest surface per HWND.
            // With a two-buffer flip chain, buffer N can be recycled only
            // after the owner has consumed buffer N-1. The first call returns
            // immediately; later calls wait only when the finite DXGI ring is
            // full, matching flip-model back-pressure.
            // The owner presents the whole surface unless told otherwise, and
            // a DirectComposition clip is the only thing that scopes a pooled
            // chain to its content; carry it as a source rectangle.
            const u32 frame_width = std::min(source->desc().width, source_width);
            const u32 frame_height = std::min(source->desc().height, source_height);
            const auto& clip = swap_chain->composition_clip;
            const auto region = foreign_composition_region(
                clip, frame_width, frame_height);
            wait_for_foreign_surface_reuse(shared_handle);
            enqueue_foreign_surface_present(
                hwnd, shared_handle, region.width, region.height,
                sync_interval, region.x, region.y);
            // Keep the producer/transport boundary observable without
            // replacing the zero-copy IOSurface path. A capture here answers
            // whether corruption was already present in the composition back
            // buffer or was introduced while the owner process presented it.
            static unsigned shared_present_count = 0;
            static bool shared_source_dumped = false;
            ++shared_present_count;
            if (const auto dump_path = due_present_source_dump(
                    shared_present_count, shared_source_dumped)) {
                std::vector<u8> rgba;
                if (swap_chain->backend->readback_texture_rgba(
                        source, rgba) &&
                    rgba.size() >= static_cast<usize>(source->desc().width) *
                                       source->desc().height * 4u) {
                    shared_source_dumped = true;
                    write_present_source_ppm(*dump_path, rgba,
                                             source->desc().width,
                                             source->desc().height,
                                             "shared pre-handoff");
                }
            }
            // Report the SURFACE extent and the rect actually presented.
            // Logging only the surface size cannot distinguish "this chain
            // had no clip" from "the clip covered the whole surface", which
            // is the exact question a white pooled-popup remainder asks.
            d3d11_diag(
                "Queue foreign surface HWND=0x%llx handle=0x%llx surface=%ux%u "
                "clip=%d present=%ux%u@%u,%u",
                static_cast<unsigned long long>(hwnd),
                static_cast<unsigned long long>(shared_handle),
                source->desc().width, source->desc().height,
                clip.valid ? 1 : 0, region.width, region.height,
                region.x, region.y);
            if (!rotate) return true;
            if (!advance_flip_back_buffer(*swap_chain, *texture)) return false;
            if (swap_chain->composition && !swap_chain->msaa_resolve &&
                dxgi_flip_effect(swap_chain->desc.swap_effect) &&
                swap_chain->desc.buffer_count >= 2) {
                swap_chain->foreign_composition_frame =
                    {shared_handle, frame_width, frame_height};
            }
            return true;
        }
        if (!m_window_pixels_presenter) return false;
        std::vector<u8> rgba;
        if (!swap_chain->backend->readback_texture_rgba(source, rgba)) {
            d3d11_diag(
                "Present foreign HWND=0x%llx readback failed",
                static_cast<unsigned long long>(hwnd));
            return false;
        }
        const u32 width = source->desc().width;
        const u32 height = source->desc().height;
        static const bool d3d11_diag_on = std::getenv("VITREO_D3D11_DIAG") != nullptr;
        if (d3d11_diag_on &&
            rgba.size() >= 4) {
            const std::array<u8, 4> first{
                rgba[0], rgba[1], rgba[2], rgba[3]};
            usize pixels_different = 0;
            for (usize offset = 4; offset + 3 < rgba.size(); offset += 4) {
                pixels_different +=
                    rgba[offset] != first[0] ||
                    rgba[offset + 1] != first[1] ||
                    rgba[offset + 2] != first[2] ||
                    rgba[offset + 3] != first[3];
            }
            d3d11_diag(
                "Present foreign pixels first=(%u,%u,%u,%u) "
                "different=%zu/%zu",
                first[0], first[1], first[2], first[3], pixels_different,
                rgba.size() / 4u);
        }
        // The local Metal swap-chain path owns an equivalent opt-in capture,
        // but foreign HWND presentation bypasses that path. Keep the same
        // diagnostic available here so cross-process compositing can be
        // inspected without changing normal presentation behavior.
        static bool foreign_source_dumped = false;
        static unsigned foreign_present_count = 0;
        ++foreign_present_count;
        if (const auto dump_path = due_present_source_dump(
                foreign_present_count, foreign_source_dumped);
            dump_path &&
            rgba.size() >= static_cast<usize>(width) * height * 4u) {
            foreign_source_dumped = true;
            write_present_source_ppm(*dump_path, rgba, width, height,
                                     "foreign pre-present");
        }
        const bool presented = m_window_pixels_presenter(
            hwnd, rgba, width, height);
        d3d11_diag(
            "Present foreign HWND=0x%llx %ux%u bytes=%zu -> %s",
            static_cast<unsigned long long>(hwnd), width, height, rgba.size(),
            presented ? "ok" : "failed");
        if (presented) {
            return !rotate || advance_flip_back_buffer(
                (*swap_chain), (*texture));
        }
        return false;
    }
    d3d11_diag("Present chain=0x%llx source=%p backbuf=0x%llx %ux%u "
               "samples=%u fmt=%u",
               static_cast<unsigned long long>(m_swap_chains.key_of(*swap_chain)),
               static_cast<const void*>(source),
               static_cast<unsigned long long>(swap_chain->back_buffer),
               source != nullptr ? source->desc().width : 0u,
               source != nullptr ? source->desc().height : 0u,
               source != nullptr ? source->desc().sample_count : 0u,
               source != nullptr
                   ? static_cast<unsigned>(source->desc().pixel_format)
                   : 0u);
    // VITREO_D3D11_PRESENT_TEST_PATTERN: overwrite the back buffer with a
    // solid colour immediately before presenting. Diagnostic only. A black
    // window has two very different causes -- the guest rendered nothing, or
    // what it rendered never reaches the screen -- and this splits them in one
    // run: if the colour appears, presentation works and the content is the
    // problem; if the window stays black, the presentation path is.
    // The switch is a *file*, not an environment variable: a guest launched
    // by a store client is several re-execs removed from the shell, and env
    // vars do not survive that reliably -- which silently turned earlier
    // diagnostic runs into no-ops. A path anyone can touch always arrives.
    const bool present_test_pattern =
        switches::d3d11::d3d11_present_test_pattern.enabled();
    if (source != nullptr && present_test_pattern) {
        auto* mutable_source = const_cast<::vitreo::graphics::BackendTexture2D*>(source);
        const bool cleared = mutable_source->clear_render_target(
            {1.0f, 0.0f, 1.0f, 1.0f});
        swap_chain->pending_damage.full = true;
        d3d11_diag("Present test pattern -> %s",
                   cleared ? "cleared" : "failed");
    }
    // The frame throttle the backend applies: the device's maximum frame
    // latency (Learn IDXGIDevice1::SetMaximumFrameLatency, default 3).
    // While Present waits in it, other threads keep using the device unless
    // the application asked for the device's critical section to cover its
    // calls (ID3D11Multithread protection, or this thread inside Enter).
    bool protected_device = d3d11_multithread_enter_depth() > 0;
    {
        auto device = m_devices.find(swap_chain->device_owner);
        if (device != m_devices.end()) {
            ::vitreo::graphics::set_present_frame_latency(
                device->second.maximum_frame_latency);
            protected_device =
                protected_device || device->second.multithread_protected();
        }
    }
    struct UnlockState {
        DxgiManager* dxgi;
        std::optional<DxgiManager::ApiUnlock> unlocked;
    } unlock_state{&m_dxgi, std::nullopt};
    const ::vitreo::graphics::PresentWaitUnlock wait_unlock{
        [](void* context) {
            auto* state = static_cast<UnlockState*>(context);
            state->unlocked.emplace(*state->dxgi);
        },
        [](void* context) {
            static_cast<UnlockState*>(context)->unlocked.reset();
        },
        &unlock_state};
    const ::vitreo::graphics::ScopedPresentWaitUnlock wait_scope(
        protected_device || !graphics_locks::split_locks() ? nullptr
                                                           : &wait_unlock);
    const bool presented = source_region
        ? swap_chain->backend->present_texture_region(
              source,
              ::vitreo::graphics::BackendSwapChain::PresentRegion{
                  0, 0, source_width, source_height},
              sync_interval, flags)
        : swap_chain->backend->present_texture(
              source, sync_interval, flags);
    // Present submits the immediate context: retired records may age.
    m_object_table.advance_epoch();
    if (presented && texture != nullptr) {
        return !rotate || advance_flip_back_buffer(
            (*swap_chain), (*texture));
    }
    return presented;
}

u32 D3D11Manager::validate_present_parameters(
    const SwapChain& chain, GuestAddr params,
    SwapChain::PresentDamage* damage) const {
    if (damage != nullptr) *damage = SwapChain::PresentDamage{};
    // DXGI_PRESENT_PARAMETERS {UINT DirtyRectsCount; RECT* pDirtyRects;
    // RECT* pScrollRect; POINT* pScrollOffset;}. Windows dereferences a NULL
    // structure (measured: an access violation); here it means what an
    // all-zero one does -- the whole frame, nothing scrolled. A NULL rect
    // array with a count (also a Windows crash) is refused below.
    if (params == 0) return d3d11::S_OK;
    const usize ptr = m_is_64bit ? 8u : 4u;
    const auto count = m_memory.read_u32(params);
    GuestAddr dirty = 0;
    GuestAddr scroll = 0;
    GuestAddr offset = 0;
    if (count.is_err() || !read_pointer(params + ptr, dirty) ||
        !read_pointer(params + 2 * ptr, scroll) ||
        !read_pointer(params + 3 * ptr, offset)) {
        return DXGI_ERROR_INVALID_CALL;
    }
    if (count.value() == 0 && scroll == 0) return d3d11::S_OK;
    // Filled on success only: from here on the frame names its pixels.
    SwapChain::PresentDamage named{.full = false, .rects = {}};
    const auto add_damage = [&named](i32 left, i32 top, i32 right,
                                     i32 bottom) {
        if (right > left && bottom > top) {
            named.rects.push_back({static_cast<u32>(left),
                                   static_cast<u32>(top),
                                   static_cast<u32>(right),
                                   static_cast<u32>(bottom)});
        }
    };
    // Learn DXGI_PRESENT_PARAMETERS: dirty and scroll rectangles are not
    // supported for multisampled chains, scroll not for the bitblt effects;
    // measured, DISCARD and FLIP_DISCARD refuse dirty rectangles too (their
    // buffers are not preserved, so "only these pixels changed" cannot hold).
    if (chain.desc.sample_count > 1 ||
        (count.value() != 0 &&
         !dxgi_sequential_effect(chain.desc.swap_effect)) ||
        (scroll != 0 && !dxgi_flip_effect(chain.desc.swap_effect))) {
        return DXGI_ERROR_INVALID_CALL;
    }
    const auto rect_inside = [&](i32 left, i32 top, i32 right, i32 bottom) {
        return left >= 0 && top >= 0 && left <= right && top <= bottom &&
               static_cast<u32>(right) <= chain.desc.width &&
               static_cast<u32>(bottom) <= chain.desc.height;
    };
    const auto read_rect = [&](GuestAddr at, std::array<i32, 4>& rect) {
        return m_memory.read_bytes(at, reinterpret_cast<Byte*>(rect.data()),
                                   sizeof(rect)).is_ok();
    };
    if (count.value() != 0) {
        if (dirty == 0) return DXGI_ERROR_INVALID_CALL;
        for (u32 i = 0; i < count.value(); ++i) {
            std::array<i32, 4> rect{};
            if (!read_rect(dirty + i * 16u, rect) ||
                !rect_inside(rect[0], rect[1], rect[2], rect[3])) {
                return DXGI_ERROR_INVALID_CALL;
            }
            add_damage(rect[0], rect[1], rect[2], rect[3]);
        }
    }
    if (scroll != 0) {
        // The scroll rectangle is the destination; the source is it moved
        // back by the offset. Both must lie in the buffer (measured: a
        // 16x16 scroll by (4,4) from the origin reads outside it).
        std::array<i32, 4> rect{};
        std::array<i32, 2> delta{};
        if (!read_rect(scroll, rect) ||
            (offset != 0 &&
             m_memory.read_bytes(offset, reinterpret_cast<Byte*>(delta.data()),
                                 sizeof(delta)).is_err())) {
            return DXGI_ERROR_INVALID_CALL;
        }
        if (!rect_inside(rect[0], rect[1], rect[2], rect[3]) ||
            !rect_inside(rect[0] - delta[0], rect[1] - delta[1],
                         rect[2] - delta[0], rect[3] - delta[1])) {
            return DXGI_ERROR_INVALID_CALL;
        }
        // The scrolled destination holds content new to this frame.
        add_damage(rect[0], rect[1], rect[2], rect[3]);
    }
    // The whole back buffer is presented: every pixel outside the dirty
    // rectangles is, by contract, unchanged from the previous frame (the
    // sequential and flip buffers are preserved), and a scrolled region is
    // already in the buffer the app drew.
    if (damage != nullptr) *damage = std::move(named);
    return d3d11::S_OK;
}

u32 D3D11Manager::present_swap_chain(GuestAddr address, u32 sync_interval,
                                     u32 flags, bool present1,
                                     GuestAddr present_parameters) {
    // Each pass validates and presents against the chain as it is now. A pass
    // ends early, with nothing presented or counted, only when the frame must
    // wait for a foreign owner to release a buffer: that wait gives up the
    // API lock, so the next pass re-reads everything (the chain may have been
    // resized, released or gone full-screen meanwhile) -- as if this Present
    // had been called after whatever ran during the wait.
    bool damage_noted = false;
    for (;;) {
        // Present1's parameters are checked first, as before any other
        // effect of the call (a refused Present1 changes nothing).
        {
            auto* checked = m_swap_chains.find_live(address);
            if (checked == nullptr) return DXGI_ERROR_INVALID_CALL;
            SwapChain::PresentDamage damage;
            const u32 params_ok = present1
                ? validate_present_parameters(*checked,
                                              present_parameters, &damage)
                : d3d11::S_OK;
            if (!damage_noted) {
                // Whatever the outcome, the application drew this frame into
                // buffer zero; a refused or unparsed one may have changed any
                // pixel.
                damage_noted = true;
                auto& pending = checked->pending_damage;
                if (params_ok != d3d11::S_OK || damage.full) {
                    pending.full = true;
                    pending.rects.clear();
                } else if (!pending.full) {
                    pending.rects.insert(pending.rects.end(),
                                         damage.rects.begin(),
                                         damage.rects.end());
                    // Frames that never rotate (occluded, DO_NOT_SEQUENCE)
                    // keep adding; past a few dozen the whole frame is the
                    // cheaper carry anyway.
                    if (pending.rects.size() > 32) {
                        pending.full = true;
                        pending.rects.clear();
                    }
                }
            }
            if (params_ok != d3d11::S_OK) return params_ok;
        }
        // Learn (DXGI Overview, Debugging in Full-Screen Mode): "The occlusion
        // check is performed during Present" -- a chain whose application lost
        // focus relinquishes full-screen here.
        relinquish_fullscreen_if_inactive(address);
        auto* found = m_swap_chains.find_live(address);
        if (found == nullptr) return DXGI_ERROR_INVALID_CALL;
        SwapChain& chain = *found;
        const bool flip = dxgi_flip_effect(chain.desc.swap_effect);
        // Validation, measured on both models (dxgi_a11_contracts_probe
        // swapchain.methods, dxgi_a11_swapchain_rules_probe present.combos):
        //  - SyncInterval 0..4 (Learn: "1 through 4" vblanks);
        //  - STEREO_* need a stereo chain (none exist here), RESTRICT_TO_OUTPUT
        //    a restrict-to output, ALLOW_TEARING the chain flag and interval 0;
        //  - bits outside DXGI_PRESENT are ignored by a bitblt chain and refused
        //    by a flip chain, which also refuses TEST with any other flag and
        //    DO_NOT_SEQUENCE with RESTART or DO_NOT_WAIT;
        //  - a chain whose ResizeBuffers failed has no buffers to present.
        if (chain.buffers_lost || sync_interval > 4 ||
            (flags & (kPresentStereoPreferRight | kPresentStereoTemporaryMono)) !=
                0 ||
            ((flags & kPresentRestrictToOutput) != 0 &&
             chain.restrict_output == 0) ||
            ((flags & kPresentAllowTearing) != 0 &&
             ((chain.desc.flags & kSwapChainFlagAllowTearing) == 0 ||
              sync_interval != 0 || chain.exclusive.fullscreen))) {
            // Learn DXGI_PRESENT_ALLOW_TEARING: not in exclusive full-screen
            // (measured a73: INVALID_CALL on a full-screen chain).
            return DXGI_ERROR_INVALID_CALL;
        }
        // Learn SetFullscreenState: after a flip chain's full-screen / windowed
        // transition "you must call ResizeBuffers to ensure that your call to
        // IDXGISwapChain1::Present1 succeeds" (measured a73, both directions,
        // DXGI_PRESENT_TEST included: INVALID_CALL until ResizeBuffers).
        if (flip && chain.exclusive.needs_resize_buffers) {
            return DXGI_ERROR_INVALID_CALL;
        }
        if (flip) {
            if ((flags & ~kPresentFlagsDefined) != 0 ||
                ((flags & kPresentTest) != 0 && flags != kPresentTest) ||
                ((flags & kPresentDoNotSequence) != 0 &&
                 (flags & (kPresentRestart | kPresentDoNotWait)) != 0)) {
                return DXGI_ERROR_INVALID_CALL;
            }
        }
        // A window that did not exist at creation may have appeared since (a
        // peer process publishing its HWND late): attach to it then.
        if (chain.window_missing && window_exists(chain.desc.output_window) &&
            create_swap_chain_backend(chain)) {
            chain.window_missing = false;
        }
        // DXGI_PRESENT_TEST: "Do not present the frame to the output. The status
        // of the swap chain will be tested" -- nothing is shown or counted.
        // A full-screen chain that lost it to another application is occluded
        // until its application is foreground again ("Present ... will inform
        // you if your output window is entirely occluded via
        // DXGI_STATUS_OCCLUDED").
        // Only while it really is: once the host shows the window again (the
        // user came back to the Space) the frame is displayed even before the
        // guest's activation bookkeeping catches up.
        const bool occluded =
            chain.window_missing ||
            (chain.exclusive.occluded_by_focus_loss &&
             (!m_window_services.window_occluded ||
              m_window_services.window_occluded(chain.desc.output_window)));
        if ((flags & kPresentTest) != 0) {
            return occluded ? d3d11::DXGI_STATUS_OCCLUDED : d3d11::S_OK;
        }
        // A present submits the device's work: shared resources it wrote are
        // published like at Flush.
        (void)publish_shared_writes();
        if (occluded) {
            // Nothing can be shown for an HWND that is not a window, but the
            // frame's commands are sent all the same (see the flush below).
            m_backend.flush();
            // Measured with every Present occluded: the flip model still counts
            // the present, the bitblt model does not.
            if (flip) {
                ++chain.present_count;
                chain.last_present_qpc = virtual_qpc_ticks();
            }
            return d3d11::DXGI_STATUS_OCCLUDED;
        }
        // DXGI_PRESENT_DO_NOT_WAIT: WAS_STILL_DRAWING instead of blocking when
        // the present queue is full.
        if ((flags & kPresentDoNotWait) != 0 && chain.backend &&
            chain.backend->present_would_block()) {
            return kDxgiErrorWasStillDrawing;
        }
        // DXGI_PRESENT_DO_NOT_SEQUENCE: "Present a frame from the current buffer
        // to the output", synchronised to the vblank, without sequencing the
        // buffers. The current buffer is the frame already on screen, so nothing
        // new is shown and the ring does not move; on the very first present
        // there is no current buffer and the runtime ignores the call (Learn).
        const bool sequence = (flags & kPresentDoNotSequence) == 0;
        if (!sequence) {
            m_backend.flush();  // the commands queued before it are sent
            if (chain.present_count == 0) return d3d11::S_OK;
            ++chain.present_count;
            chain.last_present_qpc = virtual_qpc_ticks();
            return d3d11::S_OK;
        }
        // DXGI_PRESENT_RESTART discards queued presents; this frontend never
        // holds more than the newest frame per chain (a newer interval-0 frame
        // replaces a queued one), so there is nothing further to discard.
        // DXGI_PRESENT_USE_DURATION applies an IDXGISwapChainMedia present
        // duration, which is never set here, so the frame presents normally.
        // Back-pressure from a foreign owner (finite flip ring) is waited for
        // here, unlocked, before anything of this frame is presented.
        // Learn DXGI_PRESENT_DO_NOT_WAIT: when the present would block, it
        // returns DXGI_ERROR_WAS_STILL_DRAWING instead -- nothing presented,
        // rotated or counted. Waiting for a foreign owner to release a flip
        // buffer is such a block.
        if ((flags & kPresentDoNotWait) != 0 && present_reuse_busy(address)) {
            return kDxgiErrorWasStillDrawing;
        }
        if (wait_for_present_reuse_unlocked(address)) continue;
        if (!present_swap_chain_frame(address, sync_interval, 0, true)) {
            return DXGI_ERROR_INVALID_CALL;
        }
        SwapChain& presented = m_swap_chains.at(address);
        // Learn (ID3D11DeviceContext::Flush): present commands are queued with
        // the rest, and the runtime sends them "whenever [it] determines that
        // they need to be sent"; a Present is such a point -- an application
        // polling an EVENT query with D3D11_ASYNC_GETDATA_DONOTFLUSH ("the
        // commands in the command buffer are not flushed") relies on its frame's
        // Present to send the work the query waits on. A chain with a backend
        // swap chain submitted with its present; a composition chain not yet
        // bound to a visual retains the frame and has sent nothing.
        if (!presented.backend) m_backend.flush();
        ++presented.present_count;
        presented.last_present_qpc = virtual_qpc_ticks();
        {
            const auto owner = m_devices.find(presented.device_owner);
            ::vitreo::graphics::note_present_api(
                owner != m_devices.end() && owner->second.d3d10_active
                    ? ::vitreo::graphics::PresentApi::Direct3D10
                    : ::vitreo::graphics::PresentApi::Direct3D11);
        }
        diagnostics::phase_note_present();
        // Learn Present remarks: a successful flip-model present unbinds back
        // buffer 0 from the pipeline (measured: the immediate context's render
        // target is gone; a bitblt chain's stays bound).
        if (flip) {
            auto device = m_devices.find(presented.device_owner);
            if (device != m_devices.end()) {
                unbind_texture_views(presented.back_buffer,
                                     device->second.context_interface, true);
            }
        }
        // FRAME_LATENCY_WAITABLE_OBJECT: the waitable object gains a frame when
        // this present's GPU work has retired, never beyond the latency.
        if (presented.latency && m_sync_services.release_semaphore) {
            auto latency = presented.latency;
            auto release = m_sync_services.release_semaphore;
            GpuEventSignaler::instance().run_after(
                m_backend.flush_completion(), [latency, release] {
                    std::lock_guard<std::mutex> lock(latency->mutex);
                    if (latency->alive && latency->handle != 0) {
                        const ntsync::wait_attrib::RoleScope role(
                            ntsync::wait_attrib::Role::SwapchainWaitable);
                        release(latency->handle, 1,
                                static_cast<i32>(latency->cap));
                    }
                });
        }
        return d3d11::S_OK;
    }
}

} // namespace vitreo::winapi::d3d11
