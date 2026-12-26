// SPDX-License-Identifier: LGPL-2.1-only
/// @file d3d11_descriptor_tables.cpp
/// @brief Descriptor-table binding (D3D11Manager::sync_descriptor_tables).
///        Split out of d3d11_pipeline.cpp as verbatim code motion.

#include "winapi/graphics/d3d11/d3d11.hpp"
#include "winapi/graphics/d3d11/d3d11_pipeline_internal.hpp"
#include "winapi/graphics/d3d11/d3d11_state_census.hpp"
#include "winapi/graphics/d3d11/d3d11_stdcall.hpp"
#include "winapi/graphics/d3d11/d3d11_vertex_formats.hpp"
#include "winapi/graphics/dxgi/dxgi.hpp"

#include "graphics/contracts/backend_device.hpp"
#include "graphics/contracts/delta_record.hpp"
#include "winapi/graphics/d3d11/d3d11_draw_memo.hpp"
#include "graphics/shaders/dxbc_parser.hpp"
#include "winapi/graphics/common/live_diag.hpp"
#include "graphics/shaders/dxbc_to_spirv.hpp"
#include "winapi/graphics/common/d3d_sampler.hpp"
#include "graphics/shaders/spirv_to_msl.hpp"
#include "graphics/shaders/gs_passthrough.hpp"
#include "core/memory/guest_memory.hpp"
#include "winapi/core/marshaler.hpp"

#include <vitreo/diagnostics.hpp>

#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <cstring>
#include <atomic>
#include <algorithm>
#include <cmath>
#include <chrono>
#include <limits>
#include <map>
#include <tuple>
#include <mutex>
#include <vector>
#include <cctype>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <unistd.h>
#include <mach/mach_time.h>

namespace vitreo::winapi::inline d3d11 {

// =============================================================================
// Descriptor-table binding
// =============================================================================

[[gnu::always_inline]] bool D3D11Manager::sync_constant_buffer_table(
    ::vitreo::graphics::BackendDescriptorTable* table,
    const d3d11::ShaderBindingLayout& layout,
    const std::array<GuestAddr, d3d11::CONSTANT_BUFFER_SLOTS>* cbuffers,
    const std::array<u32, d3d11::CONSTANT_BUFFER_SLOTS>* constant_first) {
    // Slots past this shader's registers keep what an earlier shader
    // bound, which may since have been released.
    table->set_capture_reach(layout.constant_buffer_slots);
    for (u32 slot = 0; slot < layout.constant_buffer_slots; ++slot) {
        const GuestAddr address = (*cbuffers)[slot];
        const auto buffer = m_buffers.find_live(address);
        const ::vitreo::graphics::BackendBuffer* backend =
            buffer != nullptr ? buffer->backend.get()
                                      : nullptr;
        // The *SetConstantBuffers1 window applies in both binding modes: a
        // descriptor is a GPU address, so the offset folds into it.
        const u32 offset = address != 0 && buffer != nullptr
            ? constant_buffer_byte_offset(buffer->desc.byte_width,
                                          (*constant_first)[slot])
            : 0u;
        if (!table->set_buffer(slot, backend, offset)) {
            return false;
        }
    }
    return true;
}

// 1: buffer or typed buffer (must be republished; its storage can
// rename). 0: texture. -1: the table rejected the write.
[[gnu::always_inline]] int D3D11Manager::bind_srv_descriptor(
    ::vitreo::graphics::BackendDescriptorTable* table,
    const d3d11::ShaderBindingLayout& layout,
    const d3d11::SrvSlots* resources, u32 slot) {
    const GuestAddr srv = (*resources)[slot];
    // A texture view already bound under this declared shape: the view the
    // backend prepared for it then (ShaderResourceView::PreparedViews),
    // while no texture's backend object has been replaced since.
    const ShaderResourceView* const record =
        srv != 0 ? find_shader_resource_view(srv) : nullptr;
    const bool texture_view =
        record != nullptr && record->buffer == 0 && record->texture != 0;
    u32 shape = 0;
    u64 backend_gen = 0;
    if (texture_view) {
        if (slot < d3d11::SHADER_RESOURCE_SLOTS) {
            const u64 bit = u64{1} << (slot % 64u);
            shape = ((layout.srv_flat[slot / 64u] & bit) != 0 ? 1u : 0u) |
                    ((layout.srv_arrayed[slot / 64u] & bit) != 0 ? 2u : 0u);
        }
        // Read before anything is resolved: a replacement after this load
        // leaves an entry stored below stamped older, so it is not trusted.
        backend_gen = texture_backend_gen();
        ShaderResourceView::PreparedViews::Entry hit{};
        os_unfair_lock_lock(&record->prepared.lock);
        hit = record->prepared.entries[shape];
        os_unfair_lock_unlock(&record->prepared.lock);
        if (hit.texture != nullptr && hit.backend_gen == backend_gen) {
            if (!table->set_prepared_texture(slot, hit.texture, hit.view)) {
                return -1;
            }
            return 0;
        }
    }
    // A t# register names a texture, a structured/raw buffer, or a typed
    // buffer -- never more than one. Ask the buffer resolver first,
    // because a buffer SRV has no texture to resolve.
    const ::vitreo::graphics::BackendBuffer* srv_buffer = nullptr;
    u64 srv_offset = 0;
    const ::vitreo::graphics::BackendTextureBuffer* typed_buffer = nullptr;
    resolve_buffer_resource(srv, srv_buffer, srv_offset, typed_buffer);
    if (srv_buffer != nullptr) {
        if (!table->set_buffer(slot, srv_buffer, srv_offset)) return -1;
        return 1;
    }
    if (typed_buffer != nullptr) {
        // A typed buffer is a texture-buffer view: the table holds it
        // as the texture it is. Leaving it empty handed every
        // table-mode shader zeros -- UE's heavier GPU-scene vertex
        // shaders lost their per-instance data this way while the
        // flat-bound depth prepass kept it.
        if (!table->set_texture_buffer(slot, typed_buffer)) return -1;
        return 1;
    }
    const ::vitreo::graphics::BackendTexture2D* texture_2d = nullptr;
    const ::vitreo::graphics::BackendTexture3D* texture_3d = nullptr;
    ::vitreo::graphics::BackendTextureViewDesc view{};
    resolve_shader_resource(srv, texture_2d, view, texture_3d);
    if (texture_2d != nullptr &&
        !d3d11::fit_view_to_declaration(layout, false, slot, view)) {
        texture_2d = nullptr;
    }
    if (texture_view && texture_2d != nullptr && texture_3d == nullptr) {
        // The view the table write below would resolve, prepared once
        // (empty for a texture whose native views can change: the normal
        // path then binds it every time).
        const ::vitreo::graphics::BackendPreparedTextureView prepared =
            texture_2d->prepare_shader_view(view, view.mip_levels != 1,
                                            /*capture_gpu_id=*/true);
        if (prepared) {
            os_unfair_lock_lock(&record->prepared.lock);
            record->prepared.entries[shape] = {texture_2d, backend_gen, prepared};
            os_unfair_lock_unlock(&record->prepared.lock);
            if (!table->set_prepared_texture(slot, texture_2d, prepared)) {
                return -1;
            }
            return 0;
        }
    }
    if (texture_3d != nullptr) {
        if (!table->set_texture_3d(slot, texture_3d)) return -1;
    } else if (!table->set_texture(slot, texture_2d, view)) {
        return -1;
    }
    return 0;
}

[[gnu::always_inline]] bool D3D11Manager::sync_srv_table(
    ::vitreo::graphics::BackendDescriptorTable* table,
    const d3d11::ShaderBindingLayout& layout,
    const d3d11::SrvSlots* resources,
    ContextState::DescriptorTableCache& cache, bool srv_stable,
    u64 srv_generation, u64 backend_gen) {
    table->set_capture_reach(layout.srv_slots);
    if (srv_stable) {
        // Textures are unchanged. Buffer views still have to be told the
        // GPU is reading them, or the next Map(DISCARD) overwrites a
        // draw already recorded against this table.
        for (u32 slot = 0; slot < layout.srv_slots; ++slot) {
            const u64 bit = 1ull << (slot & 63u);
            if ((cache.srv_buffers[slot / 64u] & bit) == 0) continue;
            if (bind_srv_descriptor(table, layout, resources, slot) < 0) return false;
        }
    } else {
        // The slots a previous publication wrote are still what the
        // table holds, as long as no view or texture backend changed.
        const bool known =
            cache.valid && cache.srv_generation == srv_generation &&
            cache.texture_backend_gen == backend_gen;
        if (!known) {
            cache.srv_known = 0;
            cache.srv_buffers = {};
        }
        auto& mask = cache.srv_buffers;
        for (u32 slot = 0; slot < layout.srv_slots; ++slot) {
            const u64 bit = 1ull << (slot & 63u);
            const u8 shape = static_cast<u8>(
                ((layout.srv_flat[slot / 64u] & bit) != 0 ? 1u : 0u) |
                ((layout.srv_arrayed[slot / 64u] & bit) != 0 ? 2u : 0u));
            const GuestAddr srv = (*resources)[slot];
            // A texture view fitted to the same declared shape is the
            // descriptor already there. A buffer view is always
            // republished (its storage can rename).
            if (slot < cache.srv_known && cache.srv_bound[slot] == srv &&
                cache.srv_shape[slot] == shape &&
                (mask[slot / 64u] & bit) == 0) {
                continue;
            }
            // Not known until written: a failure below leaves it so.
            cache.srv_bound[slot] = ~GuestAddr{0};
            const int kind = bind_srv_descriptor(table, layout, resources, slot);
            if (kind < 0) return false;
            if (kind == 1) {
                mask[slot / 64u] |= bit;
            } else {
                mask[slot / 64u] &= ~bit;
            }
            cache.srv_bound[slot] = srv;
            cache.srv_shape[slot] = shape;
        }
        cache.srv_known = std::max(cache.srv_known, layout.srv_slots);
        cache.srv_slots = layout.srv_slots;
        cache.srv_flat = layout.srv_flat;
        cache.srv_arrayed = layout.srv_arrayed;
        cache.srv_stamp = resources->stamp();
        cache.srv_generation = srv_generation;
        cache.texture_backend_gen = backend_gen;
    }
    return true;
}

[[gnu::always_inline]] bool D3D11Manager::sync_sampler_table(
    ::vitreo::graphics::BackendDescriptorTable* table,
    const d3d11::ShaderBindingLayout& layout,
    const d3d11::SamplerSlots* samplers,
    ContextState::DescriptorTableCache& cache, u32 border_twins,
    bool samplers_stable) {
    if (!samplers_stable) {
        for (u32 slot = 0; slot < layout.sampler_slots; ++slot) {
            // s# is its own register space: never paired with t# of the same
            // number (resolve_sampler).
            ::vitreo::graphics::BackendSamplerDesc sampler{};
            (void)resolve_sampler((*samplers)[slot], sampler, nullptr);
            if (!table->set_sampler(slot, sampler)) return false;
        }
        for (u32 slot = 0; slot < d3d11::SAMPLER_SLOTS; ++slot) {
            if ((border_twins & (1u << slot)) == 0) continue;
            ::vitreo::graphics::BackendSamplerDesc twin{};
            (void)resolve_sampler((*samplers)[slot], twin, nullptr);
            twin.border_color = 0xFFFFFFFFu;  // opaque white
            if (!table->set_sampler(d3d11::SAMPLER_SLOTS + slot, twin)) {
                return false;
            }
        }
        cache.sampler_stamp = samplers->stamp();
        cache.sampler_slots = layout.sampler_slots;
        cache.border_twins = border_twins;
    }
    return true;
}

[[gnu::always_inline]] bool D3D11Manager::sync_compute_uav_table(
    ::vitreo::graphics::BackendDescriptorTable* table, ContextState& state,
    const d3d11::ShaderBindingLayout& layout) {
    for (u32 slot = 0; slot < d3d11::UAV_SLOTS; ++slot) {
        if (layout.legacy_atomic_uav(slot)) {
            const auto binding = legacy_atomic_uav_binding(
                state.compute_unordered_access_views[slot], layout, slot);
            if (!table->set_buffer(slot, binding.buffer, binding.offset)) return false;
            continue;
        }
        const auto view = m_unordered_access_views.find_live(
            state.compute_unordered_access_views[slot]);
        if (view == nullptr) {
            table->clear_slot(slot);
            continue;
        }
        if (view->texture_buffer != nullptr) {
            // As for a typed t#: a RWBuffer<T> is a writable
            // texture-buffer view over the buffer's own storage. Its
            // element bias travels in the u# size-table entry, which
            // u8 and above do not have.
            if (view->texture_buffer->element_bias() != 0 &&
                slot >= ::vitreo::graphics::kGuardSizeUavSlots) {
                static bool reported = false;
                if (!reported) {
                    reported = true;
                    std::fprintf(stderr,
                                 "[vitreo] UNIMPLEMENTED d3d11!CSSetUnordered"
                                 "AccessViews: a typed buffer UAV at u%u "
                                 "whose FirstElement is not on the "
                                 "backend's texture alignment (u8 and "
                                 "above carry no element bias); not "
                                 "bound\n",
                                 slot);
                }
                table->clear_slot(slot);
                continue;
            }
            if (!table->set_texture_buffer(
                    slot, view->texture_buffer.get())) {
                return false;
            }
            continue;
        }
        if (view->buffer != 0) {
            const auto buffer = m_buffers.find_live(view->buffer);
            const ::vitreo::graphics::BackendBuffer* backend =
                buffer != nullptr ? buffer->backend.get()
                                          : nullptr;
            const unsigned offset =
                view->first_element * view->element_bytes;
            if (!table->set_buffer(slot, backend, offset)) return false;
            continue;
        }
        const auto texture = m_textures.find_live(view->texture);
        if (texture == nullptr) {
            table->clear_slot(slot);
            continue;
        }
        if (texture->volume) {
            // As the flat path (volume_uav_binding).
            ::vitreo::graphics::BackendTexture3D* volume =
                volume_uav_binding((*view), (*texture), slot);
            if (volume == nullptr) {
                table->clear_slot(slot);
                continue;
            }
            ++texture->diag_uav_binds;
            texture->diag_uav_writer = state.compute_shader;
            texture->diag_uav_writer_compute = true;
            if (!table->set_texture_3d(slot, volume)) return false;
            continue;
        }
        texture->diag_uav_writer = state.compute_shader;
        texture->diag_uav_writer_compute = true;
        // The same view the flat path binds: mip, array window, format.
        ::vitreo::graphics::BackendTextureViewDesc view_desc =
            uav_texture_view(view->view_dimension,
                             view->mip_slice,
                             view->first_array_slice,
                             view->array_size,
                             backend_format(view->format),
                             texture->backend->desc().pixel_format);
        if (!d3d11::fit_view_to_declaration(layout, true, slot,
                                            view_desc)) {
            table->clear_slot(slot);
            continue;
        }
        if (!table->set_texture(slot, texture->backend.get(),
                                view_desc)) {
            return false;
        }
    }
    return true;
}

bool D3D11Manager::sync_descriptor_tables(
    ContextState& state, d3d11::StageBindings stage,
    const d3d11::ShaderBindingLayout& layout,
    std::array<const ::vitreo::graphics::BackendDescriptorTable*,
               ::vitreo::graphics::BACKEND_MAX_DESCRIPTOR_SETS>& out,
    u32 border_twins) {
    if (!layout.uses_descriptor_tables) return true;

    // The register spaces this stage binds from. Which array a stage reads is
    // the only thing that differs between them.
    const std::array<GuestAddr, d3d11::CONSTANT_BUFFER_SLOTS>* cbuffers =
        nullptr;
    const std::array<u32, d3d11::CONSTANT_BUFFER_SLOTS>* constant_first =
        nullptr;
    const d3d11::SrvSlots* resources = nullptr;
    const d3d11::SamplerSlots* samplers = nullptr;
    switch (stage) {
    case d3d11::StageBindings::Vertex:
        cbuffers = &state.vertex_constant_buffers;
        constant_first = &state.vertex_constant_first;
        resources = &state.vertex_shader_resources;
        samplers = &state.vertex_samplers;
        break;
    case d3d11::StageBindings::Pixel:
        cbuffers = &state.pixel_constant_buffers;
        constant_first = &state.pixel_constant_first;
        resources = &state.pixel_shader_resources;
        samplers = &state.pixel_samplers;
        break;
    case d3d11::StageBindings::Compute:
        cbuffers = &state.compute_constant_buffers;
        constant_first = &state.compute_constant_first;
        resources = &state.compute_shader_resources;
        samplers = &state.compute_samplers;
        break;
    default:
        return false;
    }

    auto& tables = state.descriptor_tables[static_cast<usize>(stage)];
    auto& cache =
        state.descriptor_table_cache[static_cast<usize>(stage)];
    // A failure leaves the tables half-written. The next draw republishes.
    struct CacheGuard {
        ContextState::DescriptorTableCache& cache;
        bool commit{false};
        ~CacheGuard() {
            if (commit) return;
            cache.valid = false;
            cache.srv_known = 0;
            cache.srv_slots = 0;
            cache.sampler_slots = 0;
        }
    } cache_guard{cache};
    // One acquire load of each generation for the whole sync: a view created
    // or released, or a texture backend replaced, on another thread after
    // these loads leaves the cache stamped older, so the next sync redoes it.
    const u64 srv_generation =
        m_srv_set_generation.load(std::memory_order_acquire);
    const u64 backend_gen = texture_backend_gen();
    const bool srv_stable =
        cache.valid && resources != nullptr && tables[1] != nullptr &&
        resources->stamp() == cache.srv_stamp &&
        cache.srv_generation == srv_generation &&
        cache.texture_backend_gen == backend_gen &&
        layout.srv_flat == cache.srv_flat &&
        layout.srv_arrayed == cache.srv_arrayed &&
        layout.srv_slots <= cache.srv_slots;
    const bool samplers_stable =
        cache.valid && samplers != nullptr &&
        (layout.sampler_slots == 0 || tables[2] != nullptr) &&
        samplers->stamp() == cache.sampler_stamp &&
        border_twins == cache.border_twins &&
        layout.sampler_slots <= cache.sampler_slots;
    // A table is sized to the whole D3D register space, not to this shader's
    // high-water mark: the same table serves every shader this stage binds, and
    // slot N is descriptor N in all of them. The shader's own struct may be
    // shorter, which is fine -- a larger buffer behind a shorter struct is not.
    // Each table's writes below are one run (begin_update): the backend
    // takes its table lock once per sync instead of once per slot. These
    // tables are this context's own; nothing else writes or publishes them
    // while the context's thread syncs.
    struct Updates {
        std::array<::vitreo::graphics::BackendDescriptorTable*,
                   ::vitreo::graphics::BACKEND_MAX_DESCRIPTOR_SETS> open{};
        ~Updates() {
            for (::vitreo::graphics::BackendDescriptorTable* table : open) {
                if (table != nullptr) table->end_update();
            }
        }
    } updates;
    const auto ensure = [&](unsigned set, unsigned slots,
                            ::vitreo::graphics::BackendDescriptorClass klass)
                            -> ::vitreo::graphics::BackendDescriptorTable* {
        if (!tables[set]) {
            tables[set] = m_backend.create_descriptor_table({slots, klass});
            if (!tables[set]) {
                pipeline_diag("descriptor set %u (%u slots) could not be "
                              "created", set, slots);
                return nullptr;
            }
        }
        ::vitreo::graphics::BackendDescriptorTable* const table = tables[set].get();
        if (updates.open[set] == nullptr) {
            table->begin_update();
            updates.open[set] = table;
        }
        return table;
    };

    if (layout.constant_buffer_slots > 0) {
        auto* table = ensure(0, d3d11::CONSTANT_BUFFER_SLOTS,
                             ::vitreo::graphics::BackendDescriptorClass::Buffer);
        if (table == nullptr) return false;
        if (!sync_constant_buffer_table(table, layout, cbuffers,
                                        constant_first)) {
            return false;
        }
        out[0] = table;
    }

    if (layout.srv_slots > 0) {
        auto* table = ensure(1, d3d11::SHADER_RESOURCE_SLOTS,
                             ::vitreo::graphics::BackendDescriptorClass::Texture);
        if (table == nullptr) return false;
        if (!sync_srv_table(table, layout, resources, cache, srv_stable,
                            srv_generation, backend_gen)) {
            return false;
        }
        out[1] = table;
    }

    if (layout.sampler_slots > 0) {
        // The sixteen s#, then each one's border twin at SAMPLER_SLOTS + n
        // (DxbcTranslationOptions::border_twin_binding_base).
        auto* table = ensure(2, 2 * d3d11::SAMPLER_SLOTS,
                             ::vitreo::graphics::BackendDescriptorClass::Sampler);
        if (table == nullptr) return false;
        if (!sync_sampler_table(table, layout, samplers, cache, border_twins,
                                samplers_stable)) {
            return false;
        }
        out[2] = table;
    }

    // u# exists only on the stages that can declare it. A table-mode shader
    // reads its whole u# space from this argument buffer, so leaving it unbound
    // would give the shader nothing to write to -- for a compute shader that is
    // its entire output.
    if (stage == d3d11::StageBindings::Compute) {
        auto* table = ensure(3, d3d11::UAV_SLOTS,
                             ::vitreo::graphics::BackendDescriptorClass::Texture);
        if (table == nullptr) return false;
        if (!sync_compute_uav_table(table, state, layout)) return false;
        out[3] = table;
    }

    cache.valid = true;
    cache_guard.commit = true;
    return true;
}

} // namespace vitreo::winapi::d3d11
