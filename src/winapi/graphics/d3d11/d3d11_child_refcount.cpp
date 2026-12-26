// SPDX-License-Identifier: LGPL-2.1-only
/// @file d3d11_child_refcount.cpp
/// @brief Reference counts of device children: visit_child, retain and release
///        of objects and of their parents, the retain_child / release_child
///        instantiations, and the per-kind release functions. Split out of
///        d3d11.cpp as verbatim code motion.
#include "winapi/graphics/d3d11/d3d11.hpp"
#include "winapi/core/guest_com.hpp"
#include "winapi/graphics/d3d11/d3d11_caps_log.hpp"
#include "winapi/graphics/d3d11/d3d11_in_chain.hpp"
#include "winapi/graphics/d3d11/d3d11_internal.hpp"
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

// -----------------------------------------------------------------------------
// Reference counts of device children (see retain_object in d3d11.hpp)
// -----------------------------------------------------------------------------

template <typename F>
bool D3D11Manager::visit_child(GuestAddr address, F&& f) {
    if (address == 0) return false;
    const auto visit = [&](auto& objects) {
        auto* record = objects.find_live(address);
        if (record == nullptr) return false;
        f(*record);
        return true;
    };
    // One slot lookup names the kind; the walk below only runs for addresses
    // the slot index does not name directly.
    using d3d11::ObjectKind;
    switch (m_object_table.kind_of(address)) {
    case ObjectKind::Buffer: return visit(m_buffers);
    case ObjectKind::Texture: return visit(m_textures);
    case ObjectKind::ShaderResourceView: return visit(m_shader_resource_views);
    case ObjectKind::UnorderedAccessView:
        return visit(m_unordered_access_views);
    case ObjectKind::RenderTargetView: return visit(m_render_target_views);
    case ObjectKind::DepthStencilView: return visit(m_depth_stencil_views);
    case ObjectKind::VertexShader: return visit(m_vertex_shaders);
    case ObjectKind::PixelShader: return visit(m_pixel_shaders);
    case ObjectKind::ComputeShader: return visit(m_compute_shaders);
    case ObjectKind::GeometryShader: return visit(m_geometry_shaders);
    case ObjectKind::HullShader: return visit(m_hull_shaders);
    case ObjectKind::DomainShader: return visit(m_domain_shaders);
    case ObjectKind::InputLayout: return visit(m_input_layouts);
    case ObjectKind::BlendState: return visit(m_blend_states);
    case ObjectKind::RasterizerState: return visit(m_rasterizer_states);
    case ObjectKind::DepthStencilState: return visit(m_depth_stencil_states);
    case ObjectKind::SamplerState: return visit(m_sampler_states);
    case ObjectKind::Query: return visit(m_queries);
    case ObjectKind::CommandList: return visit(m_command_lists);
    case ObjectKind::Fence: return visit(m_fences);
    case ObjectKind::DeviceContextState: return visit(m_device_context_states);
    case ObjectKind::ClassLinkage: return visit(m_class_linkages);
    case ObjectKind::ClassInstance: return visit(m_class_instances);
    // Not device children counted here (their own paths count them).
    case ObjectKind::SwapChain:
    case ObjectKind::SubresourceSurface:
    case ObjectKind::DeferredContext:
        return false;
    case ObjectKind::None:
    case ObjectKind::Count:
        break;
    }
    // An overflow key (a hidden shader inside another object's slot), or
    // no record: ask every child kind, as the walk always did.
    return visit(m_buffers) || visit(m_textures) ||
           visit(m_shader_resource_views) ||
           visit(m_unordered_access_views) || visit(m_render_target_views) ||
           visit(m_depth_stencil_views) || visit(m_vertex_shaders) ||
           visit(m_pixel_shaders) || visit(m_compute_shaders) ||
           visit(m_geometry_shaders) || visit(m_hull_shaders) ||
           visit(m_domain_shaders) || visit(m_input_layouts) ||
           visit(m_blend_states) || visit(m_rasterizer_states) ||
           visit(m_depth_stencil_states) || visit(m_sampler_states) ||
           visit(m_queries) || visit(m_command_lists) || visit(m_fences) ||
           visit(m_device_context_states) || visit(m_class_linkages) ||
           visit(m_class_instances);
}

namespace {

/// A swap chain's buffer counts on its chain, every other child on the device.
template <typename T>
[[nodiscard]] GuestAddr swap_chain_parent_of(const T& object) {
    if constexpr (requires { object.swap_chain_owner; }) {
        return object.swap_chain_owner;
    } else {
        return 0;
    }
}

} // namespace

void D3D11Manager::acquire_parent(GuestAddr device_owner,
                                  GuestAddr swap_chain) {
    if (swap_chain != 0) {
        if (auto chain = m_swap_chains.find_live(swap_chain);
            chain != nullptr) {
            (void)chain->ref_count.retain();
        }
        return;
    }
    if (auto device = m_devices.find(device_owner);
        device != m_devices.end()) {
        (void)add_ref(device->second.device_interface);
    }
}

void D3D11Manager::release_parent(GuestAddr device_owner,
                                  GuestAddr swap_chain) {
    if (swap_chain != 0) {
        (void)release_swap_chain(swap_chain);
        return;
    }
    release_device_reference(device_owner);
}

u32 D3D11Manager::retain_object(GuestAddr address) {
    if (address == 0) return 0;
    u32 count = 0;
    bool first = false;
    GuestAddr device_owner = 0;
    GuestAddr swap_chain = 0;
    const bool child = visit_child(address, [&](auto& object) {
        (void)object.ref_count.retain();
        count = object.public_refs.retain();
        first = count == 1;
        device_owner = object.device_owner;
        swap_chain = swap_chain_parent_of(object);
    });
    if (!child) return add_ref(address);
    // The application holds the object again: it holds its parent again.
    if (first) acquire_parent(device_owner, swap_chain);
    return count;
}

u32 D3D11Manager::release_object(GuestAddr address) {
    if (address == 0) return 0;
    u32 count = 0;
    bool owned = false;
    GuestAddr device_owner = 0;
    GuestAddr swap_chain = 0;
    const bool child = visit_child(address, [&](auto& object) {
        // A Release past the application's last reference is its bug; it
        // must not take one the runtime holds (a binding, a view).
        const std::optional<u32> released =
            object.public_refs.release_if_held();
        if (!released) return;
        owned = true;
        count = *released;
        device_owner = object.device_owner;
        swap_chain = swap_chain_parent_of(object);
    });
    if (!child) return release(address);
    if (!owned) return 0;
    release_internal(address);
    // Last: this can destroy the device (or the chain).
    if (count == 0) release_parent(device_owner, swap_chain);
    return count;
}

template <typename T>
u32 D3D11Manager::retain_child(T& object) {
    // retain_object's child branch, without visit_child's walk of the maps.
    (void)object.ref_count.retain();
    const u32 count = object.public_refs.retain();
    const bool first = count == 1;
    // The application holds the object again: it holds its parent again.
    if (first) acquire_parent(object.device_owner, swap_chain_parent_of(object));
    return count;
}

template <typename T>
u32 D3D11Manager::release_child(GuestAddr address, T& object,
                                u32 (D3D11Manager::*release_kind)(GuestAddr)) {
    // release_object's child branch. A Release past the application's last
    // reference is its bug; it must not take one the runtime holds.
    const std::optional<u32> released = object.public_refs.release_if_held();
    if (!released) return 0;
    const u32 count = *released;
    // Copied first: the release below can destroy the object.
    const GuestAddr device_owner = object.device_owner;
    const GuestAddr swap_chain = swap_chain_parent_of(object);
    (void)(this->*release_kind)(address);
    // Last: this can destroy the device (or the chain).
    if (count == 0) release_parent(device_owner, swap_chain);
    return count;
}

template u32 D3D11Manager::retain_child(Buffer&);
template u32 D3D11Manager::retain_child(ShaderResourceView&);
template u32 D3D11Manager::release_child(
    GuestAddr, Buffer&, u32 (D3D11Manager::*)(GuestAddr));
template u32 D3D11Manager::release_child(
    GuestAddr, ShaderResourceView&, u32 (D3D11Manager::*)(GuestAddr));

void D3D11Manager::release_internal(GuestAddr address) {
    if (address == 0) return;
    // One slot lookup names the kind, as visit_child does: every recorded
    // call's references come back through here, and the walk below costs up
    // to 23 map lookups. An address the slot does not name (an overflow key)
    // still takes the walk.
    using d3d11::ObjectKind;
    const auto release_as = [&](auto& objects, auto release_kind) {
        if (!objects.contains(address)) return false;
        (void)(this->*release_kind)(address);
        return true;
    };
    switch (m_object_table.kind_of(address)) {
    case ObjectKind::Buffer:
        if (release_as(m_buffers, &D3D11Manager::release_buffer)) return;
        break;
    case ObjectKind::Texture:
        if (release_as(m_textures, &D3D11Manager::release_texture)) return;
        break;
    case ObjectKind::ShaderResourceView:
        if (release_as(m_shader_resource_views,
                       &D3D11Manager::release_shader_resource_view)) {
            return;
        }
        break;
    case ObjectKind::RenderTargetView:
        if (release_as(m_render_target_views,
                       &D3D11Manager::release_render_target_view)) {
            return;
        }
        break;
    case ObjectKind::DepthStencilView:
        if (release_as(m_depth_stencil_views,
                       &D3D11Manager::release_depth_stencil_view)) {
            return;
        }
        break;
    case ObjectKind::UnorderedAccessView:
        if (release_as(m_unordered_access_views,
                       &D3D11Manager::release_unordered_access_view)) {
            return;
        }
        break;
    case ObjectKind::VertexShader:
        if (release_as(m_vertex_shaders, &D3D11Manager::release_vertex_shader)) return;
        break;
    case ObjectKind::PixelShader:
        if (release_as(m_pixel_shaders, &D3D11Manager::release_pixel_shader)) return;
        break;
    case ObjectKind::ComputeShader:
        if (release_as(m_compute_shaders, &D3D11Manager::release_compute_shader)) return;
        break;
    case ObjectKind::GeometryShader:
        if (release_as(m_geometry_shaders, &D3D11Manager::release_geometry_shader)) return;
        break;
    case ObjectKind::HullShader:
        if (release_as(m_hull_shaders, &D3D11Manager::release_hull_shader)) return;
        break;
    case ObjectKind::DomainShader:
        if (release_as(m_domain_shaders, &D3D11Manager::release_domain_shader)) return;
        break;
    case ObjectKind::InputLayout:
        if (release_as(m_input_layouts, &D3D11Manager::release_input_layout)) return;
        break;
    case ObjectKind::BlendState:
        if (release_as(m_blend_states, &D3D11Manager::release_blend_state)) return;
        break;
    case ObjectKind::RasterizerState:
        if (release_as(m_rasterizer_states, &D3D11Manager::release_rasterizer_state)) return;
        break;
    case ObjectKind::DepthStencilState:
        if (release_as(m_depth_stencil_states, &D3D11Manager::release_depth_stencil_state)) return;
        break;
    case ObjectKind::SamplerState:
        if (release_as(m_sampler_states, &D3D11Manager::release_sampler_state)) return;
        break;
    case ObjectKind::Query:
        if (release_as(m_queries, &D3D11Manager::release_query)) return;
        break;
    case ObjectKind::CommandList:
        if (release_as(m_command_lists, &D3D11Manager::release_command_list)) return;
        break;
    default:
        break;
    }
    if (m_buffers.contains(address)) { (void)release_buffer(address); return; }
    if (m_textures.contains(address)) { (void)release_texture(address); return; }
    if (m_shader_resource_views.contains(address)) {
        (void)release_shader_resource_view(address);
        return;
    }
    if (m_unordered_access_views.contains(address)) {
        (void)release_unordered_access_view(address);
        return;
    }
    if (m_render_target_views.contains(address)) {
        (void)release_render_target_view(address);
        return;
    }
    if (m_depth_stencil_views.contains(address)) {
        (void)release_depth_stencil_view(address);
        return;
    }
    if (m_vertex_shaders.contains(address)) {
        (void)release_vertex_shader(address);
        return;
    }
    if (m_pixel_shaders.contains(address)) {
        (void)release_pixel_shader(address);
        return;
    }
    if (m_compute_shaders.contains(address)) {
        (void)release_compute_shader(address);
        return;
    }
    if (m_geometry_shaders.contains(address)) {
        (void)release_geometry_shader(address);
        return;
    }
    if (m_hull_shaders.contains(address)) {
        (void)release_hull_shader(address);
        return;
    }
    if (m_domain_shaders.contains(address)) {
        (void)release_domain_shader(address);
        return;
    }
    if (m_input_layouts.contains(address)) {
        (void)release_input_layout(address);
        return;
    }
    if (m_blend_states.contains(address)) {
        (void)release_blend_state(address);
        return;
    }
    if (m_rasterizer_states.contains(address)) {
        (void)release_rasterizer_state(address);
        return;
    }
    if (m_depth_stencil_states.contains(address)) {
        (void)release_depth_stencil_state(address);
        return;
    }
    if (m_sampler_states.contains(address)) {
        (void)release_sampler_state(address);
        return;
    }
    if (m_queries.contains(address)) { (void)release_query(address); return; }
    if (m_command_lists.contains(address)) {
        (void)release_command_list(address);
        return;
    }
    if (m_fences.contains(address)) { (void)release_fence(address); return; }
    if (m_device_context_states.contains(address)) {
        (void)release_device_context_state(address);
        return;
    }
    if (m_class_linkages.contains(address)) {
        (void)release_class_linkage(address);
        return;
    }
    if (m_class_instances.contains(address)) {
        (void)release_class_instance(address);
    }
}

GuestAddr D3D11Manager::device_owner_of(GuestAddr address) {
    GuestAddr owner = 0;
    (void)visit_child(address, [&owner](const auto& object) {
        owner = object.device_owner;
    });
    return owner;
}

bool D3D11Manager::hold_object(GuestAddr address) {
    return visit_child(address, [](auto& object) {
        (void)object.ref_count.retain();
    });
}

void D3D11Manager::unhold_object(GuestAddr address) {
    release_internal(address);
}

void D3D11Manager::release_device_reference(GuestAddr owner) {
    auto device = m_devices.find(owner);
    if (device != m_devices.end()) {
        (void)release(device->second.device_interface);
    }
}

u32 D3D11Manager::release_buffer(GuestAddr address) {
    auto buffer = m_buffers.find_live(address);
    if (buffer == nullptr) return 0;
    const std::optional<u32> released =
        buffer->ref_count.release_if_held();
    if (!released) return 0;
    const u32 count = *released;
    if (count != 0) return count;
    if (buffer->mapped_address != 0) {
        (void)m_memory.unmap_region(
            buffer->mapped_address, buffer->mapped_size);
    }
    // An opening destroyed while it owns the keyed mutex abandons it.
    if (buffer->keyed_mutex) {
        buffer->keyed_mutex->opening_destroyed(
            buffer->keyed_mutex_opening);
    }
    {
        const d3d11::LeafLock::Guard lock(m_buffer_diag_lock);
        BufferTombstone& tomb = m_buffer_tombstones[address];
        tomb.desc = buffer->desc;
        tomb.final_release_caller = t_releasing_caller;
        auto created = m_buffer_create_callers.find(address);
        tomb.create_caller =
            created != m_buffer_create_callers.end() ? created->second : 0;
    }
    m_buffers.erase(m_buffers.key_of(*buffer));
    free_object(address);
    return 0;
}

u32 D3D11Manager::release_texture(GuestAddr address) {
    auto texture = m_textures.find_live(address);
    if (texture == nullptr) return 0;
    const std::optional<u32> released =
        texture->ref_count.release_if_held();
    if (!released) return 0;
    const u32 count = *released;
    const GuestAddr swap_chain = texture->swap_chain_owner;
    if (count != 0) {
        if (count == 1 && swap_chain != 0) {
            destroy_swap_chain_if_unreferenced(swap_chain);
        }
        return count;
    }
    for (const auto& storage : texture->subresources) {
        if (storage.mapped_address != 0) {
            (void)m_memory.unmap_region(
                storage.mapped_address, storage.mapped_size);
        }
    }
    // An opening destroyed while it owns the keyed mutex abandons it
    // (measured: the next AcquireSync answers WAIT_ABANDONED).
    if (texture->keyed_mutex) {
        texture->keyed_mutex->opening_destroyed(
            texture->keyed_mutex_opening);
    }
    // The cached media copy sources (internal references, no device one).
    const auto sources = std::move(texture->media_sources);
    m_textures.erase(m_textures.key_of(*texture));
    free_object(address);
    for (const auto& source : sources) (void)release_texture(source.second);
    return 0;
}

u32 D3D11Manager::release_shader_resource_view(GuestAddr address) {
    auto view = m_shader_resource_views.find_live(address);
    if (view == nullptr) return 0;
    const std::optional<u32> released =
        view->ref_count.release_if_held();
    if (!released) return 0;
    const u32 count = *released;
    if (count != 0) return count;
    const GuestAddr texture = view->texture;
    // A buffer view holds a reference on the buffer instead of a texture.
    const GuestAddr buffer = view->buffer;
    m_shader_resource_views.erase(m_shader_resource_views.key_of(*view));
    m_srv_set_generation.fetch_add(1, std::memory_order_acq_rel);
    free_object(address);
    if (buffer != 0) {
        (void)release_buffer(buffer);
        return 0;
    }
    (void)release_texture(texture);
    return 0;
}

u32 D3D11Manager::release_unordered_access_view(GuestAddr address) {
    auto view = m_unordered_access_views.find_live(address);
    if (view == nullptr) return 0;
    const std::optional<u32> released =
        view->ref_count.release_if_held();
    if (!released) return 0;
    const u32 count = *released;
    if (count != 0) return count;
    const GuestAddr texture = view->texture;
    // A buffer view holds a reference on the buffer instead of a texture.
    const GuestAddr buffer = view->buffer;
    m_unordered_access_views.erase(m_unordered_access_views.key_of(*view));
    free_object(address);
    if (buffer != 0) {
        (void)release_buffer(buffer);
        return 0;
    }
    (void)release_texture(texture);
    return 0;
}

u32 D3D11Manager::release_render_target_view(GuestAddr address) {
    auto view = m_render_target_views.find_live(address);
    if (view == nullptr) return 0;
    const std::optional<u32> released =
        view->ref_count.release_if_held();
    if (!released) return 0;
    const u32 count = *released;
    if (count != 0) return count;
    const GuestAddr texture = view->texture;
    // A buffer view holds its reference on the buffer.
    const GuestAddr buffer = view->buffer;
    m_render_target_views.erase(m_render_target_views.key_of(*view));
    // A bound view retains a reference; only the final Release permits reuse.
    free_object(address);
    if (buffer != 0) {
        (void)release_buffer(buffer);
        return 0;
    }
    (void)release_texture(texture);
    return 0;
}

u32 D3D11Manager::release_depth_stencil_view(GuestAddr address) {
    auto view = m_depth_stencil_views.find_live(address);
    if (view == nullptr) return 0;
    const std::optional<u32> released =
        view->ref_count.release_if_held();
    if (!released) return 0;
    const u32 count = *released;
    if (count != 0) return count;
    const GuestAddr texture = view->texture;
    m_depth_stencil_views.erase(m_depth_stencil_views.key_of(*view));
    free_object(address);
    (void)release_texture(texture);
    return 0;
}

u32 D3D11Manager::release_query(GuestAddr address) {
    auto query = m_queries.find_live(address);
    if (query == nullptr) return 0;
    const std::optional<u32> released =
        query->ref_count.release_if_held();
    if (!released) return 0;
    const u32 count = *released;
    if (count != 0) return count;
    // A query released while building leaves the counting list of its
    // context; its occlusion counters return their slots once the GPU has
    // retired the draws that counted into them.
    stop_counting((*query));
    m_queries.erase(m_queries.key_of(*query));
    free_object(address);
    return 0;
}

} // namespace vitreo::winapi::d3d11
