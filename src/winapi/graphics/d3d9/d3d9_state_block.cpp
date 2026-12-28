// SPDX-License-Identifier: LGPL-2.1-only
/// @file d3d9_state_block.cpp
/// @brief State-block recording and the IDirect3DStateBlock9 interface.
///
/// Vtable slots 59-61 of IDirect3DDevice9, routed here from
/// `D3D9Manager::dispatch_device` in d3d9_device_dispatch.cpp, and the
/// IDirect3DStateBlock9 vtable.
///
/// Sources: Microsoft Learn, "State Blocks Save and Restore State" and the
/// pages of the methods and of D3DSTATEBLOCKTYPE. What they leave open was
/// measured: tools/oracle_probe/d3d9_state_block_contract_probe.

#include "winapi/graphics/d3d9/d3d9_state.hpp"
#include "winapi/graphics/d3d9/d3d9_state_block_types.hpp"
#include "winapi/graphics/d3d9/d3d9_switches.hpp"

#include "core/memory/guest_memory.hpp"
#include "winapi/core/marshaler.hpp"
#include <vitreo/diagnostics.hpp>

#include <algorithm>
#include <array>
#include <cstdio>
#include <memory>
#include <utility>

namespace vitreo::winapi::inline d3d9 {

namespace {

using Block = D3D9Manager::StateBlockState;
using DeviceState = D3D9Manager::DeviceState;

// D3DSTATEBLOCKTYPE.
constexpr u32 D3DSBT_ALL = 1;
constexpr u32 D3DSBT_PIXELSTATE = 2;
constexpr u32 D3DSBT_VERTEXSTATE = 3;

constexpr u32 kZEnable = 7;  // D3DRS_ZENABLE

template <typename States, usize Count>
void include_states(States& block, const u32 (&states)[Count]) {
    for (const u32 state : states) (void)block.set(state, 0);
}

/// Capture: every state @p block holds takes the device's present value, or
/// @p default_of(state) if the device never set it.
template <typename States, typename Default>
void capture_states(States& block, const States& device, Default&& default_of) {
    block.for_each([&](u32 key, u32) {
        const u32* const now = device.find(key);
        (void)block.set(key, now != nullptr ? *now : default_of(key));
    });
}

/// Apply: the device takes every state @p block holds.
template <typename States>
void apply_states(const States& block, States& device) {
    block.for_each([&](u32 key, u32 value) { (void)device.set(key, value); });
}

template <usize Registers, typename T, usize Values>
void copy_registers(const std::bitset<Registers>& included,
                    const std::array<T, Values>& from,
                    std::array<T, Values>& to) {
    constexpr usize components = Values / Registers;
    if (included.none()) return;
    if (included.all()) {
        to = from;
        return;
    }
    for (usize reg = 0; reg < Registers; ++reg) {
        if (!included[reg]) continue;
        std::copy_n(from.data() + reg * components, components,
                    to.data() + reg * components);
    }
}

/// Put the states of D3DSTATEBLOCKTYPE @p type into the empty @p block; their
/// values come from the capture that follows. Type 0 is accepted and holds
/// nothing (measured).
void include_type(Block& block, const DeviceState& state, u32 type) {
    if (type == D3DSBT_ALL) {
        block.whole_tables = true;
        block.texture_included.set();
        block.vertex_texture_included.set();
        block.stream_included.set();
        block.frequency_included.set();
        block.indices.emplace();
        block.material.emplace();
        block.clip_plane_included.set();
        block.viewport.emplace();
        block.scissor.emplace();
        block.texture_palette.emplace();
    } else if (type == D3DSBT_PIXELSTATE) {
        include_states(block.render_states, kPixelRenderStates);
        for (auto& stage : block.stage_states) {
            include_states(stage, kPixelStageStates);
        }
        for (auto& sampler : block.sampler_states) {
            include_states(sampler, kPixelSamplerStates);
        }
        for (auto& sampler : block.vertex_sampler_states) {
            include_states(sampler, kPixelSamplerStates);
        }
    } else if (type == D3DSBT_VERTEXSTATE) {
        include_states(block.render_states, kVertexRenderStates);
        for (auto& stage : block.stage_states) {
            include_states(stage, kVertexStageStates);
        }
        for (auto& sampler : block.sampler_states) {
            include_states(sampler, kVertexSamplerStates);
        }
        for (auto& sampler : block.vertex_sampler_states) {
            include_states(sampler, kVertexSamplerStates);
        }
    }
    if (type == D3DSBT_ALL || type == D3DSBT_PIXELSTATE) {
        block.pixel_shader.emplace();
        block.ps_const_f.included.set();
        block.ps_const_i.included.set();
        block.ps_const_b.included.set();
    }
    if (type == D3DSBT_ALL || type == D3DSBT_VERTEXSTATE) {
        block.vertex_format.emplace();
        block.vertex_shader.emplace();
        block.vs_const_f.included.set();
        block.vs_const_i.included.set();
        block.vs_const_b.included.set();
        block.npatch_mode.emplace();
        for (const auto& [index, light] : state.lights) {
            block.lights[index] = {light, state.light_enabled.at(index)};
        }
    }
}

void diagnose_state_block(const char* operation, const Block& block) {
    if (!switches::d3d9::d3d9_stateblock_diag.enabled()) return;
    std::fprintf(stderr,
                 "[d3d9-stateblock-diag] %s block=%p whole=%u rs=%zu tex=%zu "
                 "streams=%zu xform=%zu lights=%zu format=%u vs=%u ps=%u "
                 "vsc=%zu psc=%zu vp=%u scissor=%u\n",
                 operation, static_cast<const void*>(&block),
                 block.whole_tables ? 1u : 0u, block.render_states.size(),
                 block.texture_included.count(), block.stream_included.count(),
                 block.transforms.size(), block.lights.size(),
                 block.vertex_format ? 1u : 0u, block.vertex_shader ? 1u : 0u,
                 block.pixel_shader ? 1u : 0u,
                 block.vs_const_f.included.count(),
                 block.ps_const_f.included.count(), block.viewport ? 1u : 0u,
                 block.scissor ? 1u : 0u);
    block.render_states.for_each([](u32 state, u32 value) {
        std::fprintf(stderr, "[d3d9-stateblock-diag]   rs[%u]=0x%08x\n", state,
                     value);
    });
    for (u32 stage = 0; stage < D3D9_MAX_SAMPLERS; ++stage) {
        if (block.texture_included[stage]) {
            std::fprintf(stderr, "[d3d9-stateblock-diag]   tex[%u]=0x%08x\n",
                         stage, block.textures[stage]);
        }
        block.sampler_states[stage].for_each([&](u32 state, u32 value) {
            std::fprintf(stderr,
                         "[d3d9-stateblock-diag]   samp[%u,%u]=0x%08x\n",
                         stage, state, value);
        });
    }
    for (u32 stage = 0; stage < D3D9_MAX_TEXTURE_STAGES; ++stage) {
        block.stage_states[stage].for_each([&](u32 state, u32 value) {
            std::fprintf(stderr,
                         "[d3d9-stateblock-diag]   tss[%u,%u]=0x%08x\n", stage,
                         state, value);
        });
    }
}

} // namespace

void D3D9Manager::capture_state_block(StateBlockState& block,
                                      const DeviceState& state) {
    const auto default_render_state = [&](u32 key) {
        return d3d9_default_render_state(
            key, state.present_field(PP_ENABLE_AUTO_DEPTH_STENCIL) != 0);
    };
    if (block.whole_tables) {
        block.render_states = state.render_states;
        // The one default that a later Reset can change.
        if (block.render_states.find(kZEnable) == nullptr) {
            (void)block.render_states.set(kZEnable,
                                          default_render_state(kZEnable));
        }
        block.stage_states = state.stage_states;
        block.sampler_states = state.sampler_states;
        block.vertex_sampler_states = state.vertex_sampler_states;
        block.transforms = state.transforms;
    } else {
        capture_states(block.render_states, state.render_states,
                       default_render_state);
        for (u32 stage = 0; stage < D3D9_MAX_TEXTURE_STAGES; ++stage) {
            capture_states(block.stage_states[stage], state.stage_states[stage],
                           [stage](u32 key) {
                               return d3d9_default_texture_stage_state(stage,
                                                                       key);
                           });
        }
        for (u32 sampler = 0; sampler < D3D9_MAX_SAMPLERS; ++sampler) {
            capture_states(block.sampler_states[sampler],
                           state.sampler_states[sampler],
                           d3d9_default_sampler_state);
        }
        for (u32 sampler = 0; sampler < D3D9_VERTEX_TEXTURE_SAMPLER_COUNT;
             ++sampler) {
            capture_states(block.vertex_sampler_states[sampler],
                           state.vertex_sampler_states[sampler],
                           d3d9_default_sampler_state);
        }
        for (auto& [key, matrix] : block.transforms) {
            const auto found = state.transforms.find(key);
            matrix = found != state.transforms.end() ? found->second
                                                     : kD3d9IdentityMatrix;
        }
    }

    for (u32 stage = 0; stage < D3D9_MAX_SAMPLERS; ++stage) {
        if (block.texture_included[stage]) {
            set_reference(block.textures[stage], state.textures[stage]);
        }
    }
    for (u32 stage = 0; stage < D3D9_VERTEX_TEXTURE_SAMPLER_COUNT; ++stage) {
        if (block.vertex_texture_included[stage]) {
            set_reference(block.vertex_textures[stage],
                          state.vertex_textures[stage]);
        }
    }
    for (u32 stream = 0; stream < D3D9_MAX_STREAMS; ++stream) {
        const D3d9StreamSource& now = state.streams[stream];
        if (block.stream_included[stream]) {
            // Measured: Capture leaves the block's offset as it was.
            set_reference(block.streams[stream].buffer, now.buffer);
            block.streams[stream].stride = now.stride;
        }
        if (block.frequency_included[stream]) {
            block.streams[stream].frequency = now.frequency;
        }
    }
    if (block.indices) set_reference(*block.indices, state.indices);
    if (block.vertex_format) {
        block.vertex_format->fvf = state.fvf;
        set_reference(block.vertex_format->declaration,
                      state.vertex_declaration);
    }
    if (block.vertex_shader) {
        set_reference(*block.vertex_shader, state.vertex_shader);
    }
    if (block.pixel_shader) {
        set_reference(*block.pixel_shader, state.pixel_shader);
    }
    const auto constants = [](auto& bank, const auto& device) {
        copy_registers(bank.included, device, bank.values);
    };
    constants(block.vs_const_f, state.vs_const_f);
    constants(block.ps_const_f, state.ps_const_f);
    constants(block.vs_const_i, state.vs_const_i);
    constants(block.ps_const_i, state.ps_const_i);
    constants(block.vs_const_b, state.vs_const_b);
    constants(block.ps_const_b, state.ps_const_b);

    if (block.material) block.material = state.material;
    // Learn (Capture): a light the block does not hold is not added to it.
    for (auto& [index, light] : block.lights) {
        const auto now = state.lights.find(index);
        if (now == state.lights.end()) continue;
        if (light.properties) light.properties = now->second;
        if (light.enabled) light.enabled = state.light_enabled.at(index);
    }
    for (u32 plane = 0; plane < D3D9_MAX_CLIP_PLANES; ++plane) {
        if (block.clip_plane_included[plane]) {
            block.clip_planes[plane] = state.clip_planes[plane];
        }
    }
    if (block.npatch_mode) block.npatch_mode = state.npatch_mode;
    if (block.viewport) block.viewport = state.viewport;
    if (block.scissor) block.scissor = state.scissor;
    if (block.texture_palette) {
        block.texture_palette = state.current_texture_palette;
    }
}

void D3D9Manager::apply_state_block(const StateBlockState& block,
                                    DeviceState& state) {
    if (block.whole_tables) {
        state.render_states = block.render_states;
        state.stage_states = block.stage_states;
        state.sampler_states = block.sampler_states;
        state.vertex_sampler_states = block.vertex_sampler_states;
        state.transforms = block.transforms;
    } else {
        apply_states(block.render_states, state.render_states);
        for (u32 stage = 0; stage < D3D9_MAX_TEXTURE_STAGES; ++stage) {
            apply_states(block.stage_states[stage], state.stage_states[stage]);
        }
        for (u32 sampler = 0; sampler < D3D9_MAX_SAMPLERS; ++sampler) {
            apply_states(block.sampler_states[sampler],
                         state.sampler_states[sampler]);
        }
        for (u32 sampler = 0; sampler < D3D9_VERTEX_TEXTURE_SAMPLER_COUNT;
             ++sampler) {
            apply_states(block.vertex_sampler_states[sampler],
                         state.vertex_sampler_states[sampler]);
        }
        for (const auto& [key, matrix] : block.transforms) {
            state.transforms[key] = matrix;
        }
    }

    // A null texture, shader or buffer is applied as well: it unsets the
    // device's. Only a null declaration is not (measured).
    bool textures_changed = false;
    const auto bind_texture = [&](u32& bound, u32 texture) {
        textures_changed |= bound != texture;
        set_reference(bound, texture);
    };
    for (u32 stage = 0; stage < D3D9_MAX_SAMPLERS; ++stage) {
        if (block.texture_included[stage]) {
            bind_texture(state.textures[stage], block.textures[stage]);
        }
    }
    for (u32 stage = 0; stage < D3D9_VERTEX_TEXTURE_SAMPLER_COUNT; ++stage) {
        if (block.vertex_texture_included[stage]) {
            bind_texture(state.vertex_textures[stage],
                         block.vertex_textures[stage]);
        }
    }
    for (u32 stream = 0; stream < D3D9_MAX_STREAMS; ++stream) {
        const D3d9StreamSource& source = block.streams[stream];
        if (block.stream_included[stream]) {
            set_stream(state.streams[stream], source.buffer, source.offset,
                       source.stride);
        }
        if (block.frequency_included[stream]) {
            state.streams[stream].frequency = source.frequency;
        }
    }
    if (block.indices) set_reference(state.indices, *block.indices);
    if (const auto& format = block.vertex_format;
        format && (format->declaration != 0 || format->fvf != 0)) {
        set_reference(state.vertex_declaration, format->declaration);
        state.fvf = format->declaration != 0 ? 0 : format->fvf;
    }
    if (block.vertex_shader) {
        set_reference(state.vertex_shader, *block.vertex_shader);
    }
    if (block.pixel_shader) {
        set_reference(state.pixel_shader, *block.pixel_shader);
    }
    const auto constants = [](const auto& bank, auto& device) {
        copy_registers(bank.included, bank.values, device);
    };
    constants(block.vs_const_f, state.vs_const_f);
    constants(block.ps_const_f, state.ps_const_f);
    constants(block.vs_const_i, state.vs_const_i);
    constants(block.ps_const_i, state.ps_const_i);
    constants(block.vs_const_b, state.vs_const_b);
    constants(block.ps_const_b, state.ps_const_b);

    if (block.material) state.material = *block.material;
    for (const auto& [index, light] : block.lights) {
        state.ensure_light(index);
        if (light.properties) state.lights[index] = *light.properties;
        if (light.enabled) state.light_enabled[index] = *light.enabled;
    }
    for (u32 plane = 0; plane < D3D9_MAX_CLIP_PLANES; ++plane) {
        if (block.clip_plane_included[plane]) {
            state.clip_planes[plane] = block.clip_planes[plane];
        }
    }
    if (block.npatch_mode) state.npatch_mode = *block.npatch_mode;
    if (block.viewport) {
        const std::array<u32, 6>& viewport = *block.viewport;
        draw_capture_note("V block %u %u %u %u\n", viewport[0], viewport[1],
                          viewport[2], viewport[3]);
        state.viewport = viewport;
    }
    if (block.scissor) state.scissor = *block.scissor;
    const bool palette_changed =
        block.texture_palette &&
        *block.texture_palette != state.current_texture_palette;
    if (palette_changed) {
        state.current_texture_palette = *block.texture_palette;
        ++state.texture_palette_serial;
    }
    if (palette_changed || textures_changed) {
        sync_bound_palettized_textures(state);
    }
    state.invalidate_draw_pipeline_reuse();
    state.vs_const_dirty = true;
    state.ps_const_dirty = true;
    state.ff_uniform_dirty = true;
}

void D3D9Manager::release_state_block(StateBlockState& block) {
    block.for_each_object([this](u32& object) { set_reference(object, 0); });
}

void D3D9Manager::return_state_block(Marshaler& m, u32 self, GuestAddr out,
                                     std::unique_ptr<StateBlockState> block) {
    const u32 object = alloc_com_object(D3D9InterfaceId::StateBlock, self);
    if (object == 0) {
        release_state_block(*block);
        m.set_return(E_OUTOFMEMORY_D3D);
        return;
    }
    find(object, D3D9InterfaceId::StateBlock)->state_block = std::move(block);
    if (m.write_ptr(out, object).is_err()) {
        destroy_object(object);
        m.set_return(E_POINTER_D3D);
        return;
    }
    m.set_return(D3D_OK);
}

/// IDirect3DDevice9 vtable slots: CreateStateBlock, BeginStateBlock and
/// EndStateBlock.
void D3D9Manager::dispatch_device_state_blocks(Marshaler& m, usize slot,
                                               u32 self,
                                               DeviceState& state) {
    switch (slot) {
    case 59: { // CreateStateBlock
        const u32 type = static_cast<u32>(m.arg(1));
        const GuestAddr out = m.arg_ptr(2);
        // Measured: refused while recording, *ppSB is left alone; for a type
        // that does not exist, it is set to null.
        if (out == 0 || state.recording) {
            m.set_return(D3DERR_INVALIDCALL);
            return;
        }
        if (type > D3DSBT_VERTEXSTATE) {
            (void)m.write_ptr(out, 0);
            m.set_return(D3DERR_INVALIDCALL);
            return;
        }
        auto block = std::make_unique<StateBlockState>();
        include_type(*block, state, type);
        capture_state_block(*block, state);
        for (u32 stream = 0; stream < D3D9_MAX_STREAMS; ++stream) {
            block->streams[stream].offset = state.streams[stream].offset;
        }
        diagnose_state_block("create", *block);
        return_state_block(m, self, out, std::move(block));
        VITREO_TRACE("[d3d9] CreateStateBlock type=%u\n", type);
        return;
    }
    case 60: // BeginStateBlock
        if (state.recording) {
            m.set_return(D3DERR_INVALIDCALL);
            return;
        }
        state.recording = std::make_unique<StateBlockState>();
        m.set_return(D3D_OK);
        return;
    case 61: { // EndStateBlock
        const GuestAddr out = m.arg_ptr(1);
        if (!state.recording) {
            m.set_return(D3DERR_INVALIDCALL);
            return;
        }
        // The recording is over in any case (measured).
        auto block = std::move(state.recording);
        if (out == 0) {
            release_state_block(*block);
            m.set_return(D3DERR_INVALIDCALL);
            return;
        }
        diagnose_state_block("end", *block);
        return_state_block(m, self, out, std::move(block));
        return;
    }
    }
}

void D3D9Manager::dispatch_state_block(Marshaler& m, usize slot, u32 self) {
    if (dispatch_unknown(m, slot, self, D3D9InterfaceId::StateBlock)) return;

    ComObject* entry = find(self, D3D9InterfaceId::StateBlock);
    if (entry == nullptr || !entry->state_block) {
        m.set_return(D3DERR_INVALIDCALL);
        return;
    }
    StateBlockState& block = *entry->state_block;
    ComObject* device_entry = find(entry->device, D3D9InterfaceId::Device);
    if (device_entry == nullptr || !device_entry->device_state) {
        m.set_return(D3DERR_INVALIDCALL);
        return;
    }
    DeviceState& state = *device_entry->device_state;

    switch (slot) {
    case 3: { // GetDevice
        const GuestAddr out = m.arg_ptr(1);
        if (out == 0) {
            m.set_return(D3DERR_INVALIDCALL);
            return;
        }
        (void)add_ref(entry->device);
        if (m.write_ptr(out, entry->device).is_err()) {
            (void)release(entry->device);
            m.set_return(D3DERR_INVALIDCALL);
            return;
        }
        m.set_return(D3D_OK);
        return;
    }
    case 4: // Capture
    case 5: // Apply
        if (state.recording) {
            m.set_return(D3DERR_INVALIDCALL);
            return;
        }
        if (slot == 4) {
            capture_state_block(block, state);
            diagnose_state_block("capture", block);
        } else {
            diagnose_state_block("apply", block);
            apply_state_block(block, state);
        }
        m.set_return(D3D_OK);
        return;
    default:
        m.set_return(E_NOTIMPL_D3D);
        return;
    }
}

} // namespace vitreo::winapi::d3d9
