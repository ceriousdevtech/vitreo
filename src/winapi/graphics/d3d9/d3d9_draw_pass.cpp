// SPDX-License-Identifier: LGPL-2.1-only
/// @file d3d9_draw_pass.cpp
/// @brief D3D9 render-pass and attachment management, plus the command-stream
///        flush/drain helpers the frontend calls around draws.

#include "winapi/graphics/d3d9/d3d9_state.hpp"
#include "winapi/graphics/d3d9/d3d9_cs.hpp"

#include <vitreo/diagnostics.hpp>

#include <algorithm>
#include <array>

namespace vitreo::winapi::inline d3d9 {

::vitreo::graphics::BackendTexture2D*
D3D9Manager::resolve_render_target_color(u32 surface_id,
                                         u32 back_buffer_surface) {
    if (surface_id == 0 || surface_id == back_buffer_surface) {
        return nullptr;
    }
    ComObject* surface_entry =
        find(surface_id, D3D9InterfaceId::Surface);
    if (surface_entry == nullptr || !surface_entry->surface) {
        return nullptr;
    }
    const SurfaceState& surface = *surface_entry->surface;
    // Standalone CreateRenderTarget surfaces own a colour backend.
    if (surface.backend && surface.backend->valid() &&
        surface.backend->desc().render_target) {
        return surface.backend.get();
    }
    if (surface.kind != SurfaceState::Kind::TextureLevel ||
        surface.container == 0 || surface.level != 0) {
        // mip>0 RT texture levels need a per-level view the shared core does
        // not expose yet.
        return nullptr;
    }
    ComObject* texture_entry =
        find(surface.container, D3D9InterfaceId::Texture);
    if (texture_entry == nullptr) {
        texture_entry =
            find(surface.container, D3D9InterfaceId::CubeTexture);
    }
    if (texture_entry == nullptr || !texture_entry->texture ||
        !texture_entry->texture->backend ||
        !texture_entry->texture->backend->valid()) {
        return nullptr;
    }
    if (!texture_entry->texture->backend->desc().render_target) {
        return nullptr;
    }
    return texture_entry->texture->backend.get();
}

D3D9Manager::DepthAttachment D3D9Manager::depth_attachment(
    const DeviceState& state) {
    DepthAttachment out;
    if (state.depth_stencil_surface == 0) return out;
    ComObject* entry = find(state.depth_stencil_surface, D3D9InterfaceId::Surface);
    if (entry == nullptr || !entry->surface) return out;
    const SurfaceState& surface = *entry->surface;
    ::vitreo::graphics::BackendTexture2D* texture =
        surface.swap_chain_depth != nullptr ? surface.swap_chain_depth
                                            : surface.backend.get();
    if (texture == nullptr && surface.kind == SurfaceState::Kind::TextureLevel &&
        surface.container != 0) {
        ComObject* parent = find(surface.container, D3D9InterfaceId::Texture);
        if (parent == nullptr) {
            parent = find(surface.container, D3D9InterfaceId::CubeTexture);
        }
        if (parent != nullptr && parent->texture) {
            texture = parent->texture->backend.get();
            out.level = surface.level;
            out.slice = surface.face;
        }
    }
    if (texture == nullptr || !texture->valid() || !texture->desc().depth_stencil) {
        return {};
    }
    out.texture = texture;
    out.width = surface.width;
    out.height = surface.height;
    out.has_stencil = d3d9_format_has_stencil(surface.format);
    return out;
}

void D3D9Manager::d3d9_cs_flush() {
    auto& queue = D3d9SubmitQueue::instance();
    queue.flush();
    for (u32 id : queue.take_completed_retains()) {
        (void)release(id);
    }
}

void D3D9Manager::d3d9_cs_drain(bool clear_pipelines) {
    auto& queue = D3d9SubmitQueue::instance();
    queue.drain();
    for (u32 id : queue.take_completed_retains()) {
        (void)release(id);
    }
    if (clear_pipelines) {
        queue.clear_pipeline_cache();
    }
}

bool D3D9Manager::ensure_draw_render_pass(DeviceState& state,
                                         D3d9DrawSnapshot& snap) {
    if (state.render_pass && state.render_pass->valid()) {
        snap.render_pass = state.render_pass.get();
        return true;
    }
    // Clear/ColorFill transfer the open pass to the worker. begin_render_pass
    // / create_render_pass_standalone wait_encoded -- that wait stays on T1,
    // after the worker has recorded EndPass and the GPU clear.
    d3d9_cs_flush();
    if (snap.to_back_buffer) {
        if (!state.swap_chain) {
            return false;
        }
        std::array<::vitreo::graphics::BackendTexture2D*,
                   ::vitreo::graphics::BACKEND_MAX_RENDER_TARGETS>
            color_targets{};
        std::copy(snap.rt_colors.begin(), snap.rt_colors.end(),
                  color_targets.begin());
        state.render_pass = std::make_unique<D3d9RenderPass>(
            [swap_chain = state.swap_chain.get(), color_targets](
                ::vitreo::graphics::GpuOcclusionCounter* interval) {
                return swap_chain->begin_render_pass_counted(
                    true, false, 1.0f, color_targets, interval);
            },
            state.occlusion_interval);
        state.render_pass_color = nullptr;
    } else {
        ::vitreo::graphics::BackendRenderPassDesc pass_desc{};
        for (u32 slot = 0; slot < snap.rt_colors.size(); ++slot) {
            pass_desc.color_targets[slot] = snap.rt_colors[slot];
            pass_desc.color_slices[slot] = snap.rt_color_slices[slot];
            pass_desc.color_array_sizes[slot] = 1;
        }
        pass_desc.preserve_color_contents = true;
        // It may be larger than the colour targets (Learn,
        // SetDepthStencilSurface); Metal renders to the common area.
        pass_desc.depth_stencil_target = snap.rt_depth;
        pass_desc.depth_level = snap.rt_depth_level;
        pass_desc.depth_slice = snap.rt_depth_slice;
        state.render_pass = std::make_unique<D3d9RenderPass>(
            [backend = m_backend, pass_desc](
                ::vitreo::graphics::GpuOcclusionCounter* interval) mutable {
                pass_desc.occlusion_counter = interval;
                return backend->create_render_pass_standalone(pass_desc);
            },
            state.occlusion_interval);
        state.render_pass_color = snap.rt_color;
    }
    if (!state.render_pass || !state.render_pass->valid()) {
        state.render_pass.reset();
        state.render_pass_color = nullptr;
        return false;
    }
    snap.render_pass = state.render_pass.get();
    return true;
}

void D3D9Manager::flush_render_pass(DeviceState& state) {
    d3d9_cs_flush();
    if (!state.render_pass) return;
    (void)state.render_pass->end();
    state.render_pass.reset();
    state.render_pass_color = nullptr;
    submit_early(state);
}

void D3D9Manager::submit_early(DeviceState& state) {
    // At the end of a pass, where a submission splits nothing, and not for a
    // handful of draws: each one is a command buffer.
    constexpr u32 kEarlySubmitDraws = 64;
    if (state.draws_since_submit < kEarlySubmitDraws || m_backend == nullptr ||
        !m_backend->wants_early_submit()) {
        return;
    }
    state.draws_since_submit = 0;
    m_backend->flush();
}

} // namespace vitreo::winapi::d3d9
