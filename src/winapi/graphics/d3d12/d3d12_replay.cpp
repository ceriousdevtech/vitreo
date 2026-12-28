// SPDX-License-Identifier: LGPL-2.1-only

/// @file d3d12_replay.cpp
/// @brief ExecuteCommandLists: a closed list's recording translated into
/// backend work, with root signatures and descriptor tables resolved now.
///
/// For each draw or dispatch, the bound root signature, the root arguments and
/// the descriptor heaps are resolved into the backend's descriptor tables --
/// one per register class (set 0 = b#, 1 = t#, 2 = s#, 3 = u#; slot =
/// register), sized to what the pipeline's shaders declare. A
/// descriptor is read here, when the list executes, never when it was
/// recorded: D3D12 lets an application write a descriptor after recording the
/// draw that reads it (the 1.0 default, and DESCRIPTORS_VOLATILE).
///
/// Each list starts from the default state (Learn, "Command list state"): no
/// pipeline, root signatures, heaps or bindings; a bundle runs with the state
/// of the list that executes it.

#include "graphics/shaders/indirect_count.hpp"
#include "winapi/graphics/d3d12/d3d12_internal.hpp"
#include "winapi/graphics/d3d12/d3d12_replay_internal.hpp"
#include "winapi/graphics/d3d12/d3d12_switches.hpp"
#include "winapi/graphics/common/d3d_sampler.hpp"
#include "winapi/graphics/common/gpu_event_signaler.hpp"
#include "winapi/graphics/d3d11/d3d11_format_caps.hpp"
#include "winapi/graphics/d3d11/d3d11_texel_encode.hpp"
#include "graphics/contracts/format_converter.hpp"
#include "graphics/shaders/dxbc_to_spirv.hpp"
#include "core/memory/guest_memory.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <thread>

namespace vitreo::winapi::inline d3d12 {

void Replayer::set_root_signature(ReplayState& st,
                                  const cmd::SetRootSignature& c) {
    const u32 bind_point = c.compute ? 1u : 0u;
    std::shared_ptr<const RootLayout> layout;
    if (c.root != 0) {
        RootSignature* root =
            f.find_serial<RootSignature>(c.root, c.serial, Kind::RootSignature);
        if (root != nullptr) layout = root->layout;
    }
    // Learn ("Root signature" / SetGraphicsRootSignature): changing the
    // root signature leaves every root argument undefined; setting the same
    // one keeps them.
    if (layout != st.roots[bind_point]) {
        st.roots[bind_point] = layout;
        st.args[bind_point].assign(layout ? layout->parameters.size() : 0u,
                                   ReplayState::RootArg{});
    }
}

void Replayer::execute_indirect(ReplayState& st, const cmd::ExecuteIndirect& c) {
    CommandSignature* signature = f.find_serial<CommandSignature>(
        c.signature, c.signature_serial, Kind::CommandSignature);
    Resource* args = resource(c.args, c.args_serial);
    if (signature == nullptr || args == nullptr || args->buffer() == nullptr ||
        c.max_count == 0) {
        return;
    }
    const u32 action = signature->arguments.back().type;
    const u32 stride = signature->byte_stride;
    // A bare draw / dispatch signature with no count buffer: each command
    // is the backend's indirect draw or dispatch, read by the GPU.
    const u64 last = args->offset + c.args_offset +
                     static_cast<u64>(c.max_count - 1) * stride;
    // The same with a count buffer: vitreo_indirect_count copies the blocks
    // into scratch on the GPU timeline, zeroing those at or past the
    // count (indirect_count.hpp), and every block is issued from there.
    // The CPU never reads the count.
    Resource* count_resource =
        c.count != 0 ? resource(c.count, c.count_serial) : nullptr;
    if (signature->arguments.size() == 1 && c.count != 0 &&
        count_resource != nullptr && count_resource->buffer() != nullptr &&
        last <= 0xFFFFFFFFull && (stride % 4u) == 0 &&
        static_cast<u64>(c.max_count) * 20u <= 0xFFFFFFFFull) {
        // D3D12_DISPATCH_ARGUMENTS and D3D12_DISPATCH_MESH_ARGUMENTS are
        // three UINTs.
        const u32 words = action == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH ||
                                  action == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH
                              ? 3u
                          : action == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED
                              ? 5u
                              : 4u;
        ::vitreo::graphics::BackendComputePipeline* kernel = f.indirect_count_kernel();
        ::vitreo::graphics::BackendBufferDesc desc{};
        desc.byte_width = static_cast<usize>(c.max_count) * words * 4u;
        desc.shader_resource = true;
        desc.unordered_access = true;
        auto scratch = f.m_backend.create_buffer(desc, nullptr);
        if (kernel == nullptr || !scratch || !scratch->valid()) {
            unimplemented("ExecuteCommandLists",
                          "ExecuteIndirect with a count buffer: the count "
                          "kernel or its scratch buffer is unavailable");
            return;
        }
        ::vitreo::graphics::IndirectCountParams params{};
        params.stride_words = stride / 4u;
        params.command_words = words;
        params.max_count = c.max_count;
        params.has_count = 1;
        ::vitreo::graphics::BackendDispatchCall call{};
        call.pipeline = kernel;
        call.threads_per_group_x = ::vitreo::graphics::INDIRECT_COUNT_THREADS;
        call.threads_per_group_y = call.threads_per_group_z = 1;
        call.group_count_x = (c.max_count + ::vitreo::graphics::INDIRECT_COUNT_THREADS - 1u) /
                             ::vitreo::graphics::INDIRECT_COUNT_THREADS;
        call.group_count_y = call.group_count_z = 1;
        call.constants = &params;
        call.constants_size = sizeof(params);
        call.buffers[::vitreo::graphics::INDIRECT_COUNT_SOURCE_INDEX] = args->buffer();
        call.buffer_offsets[::vitreo::graphics::INDIRECT_COUNT_SOURCE_INDEX] =
            args->offset + c.args_offset;
        call.buffers[::vitreo::graphics::INDIRECT_COUNT_COUNT_INDEX] =
            count_resource->buffer();
        call.buffer_offsets[::vitreo::graphics::INDIRECT_COUNT_COUNT_INDEX] =
            count_resource->offset + c.count_offset;
        call.buffers[::vitreo::graphics::INDIRECT_COUNT_DEST_INDEX] = scratch.get();
        ::vitreo::graphics::GpuWriteMark* const written = ::vitreo::graphics::next_gpu_write_mark();
        const auto access = new_access();
        access->write(written);
        call.access = access;
        if (!f.m_backend.dispatch(call)) {
            d3d12_dropped("ExecuteIndirect: the count kernel was refused");
            return;
        }
        indirect_marks_ = std::span(&written, 1);
        for (u32 index = 0; index < c.max_count; ++index) {
            ::vitreo::graphics::BackendIndirectArgs indirect{};
            indirect.buffer = scratch.get();
            indirect.offset = index * words * 4u;
            if (action == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH) {
                dispatch(st, cmd::Dispatch{1, 1, 1}, &indirect);
            } else if (action == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH) {
                dispatch_mesh(st, cmd::DispatchMesh{1, 1, 1}, &indirect);
            } else {
                draw(st, action == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED,
                     cmd::DrawIndexed{}, &indirect);
            }
        }
        indirect_marks_.reset();
        // The backend retains the scratch for the work recorded from it
        // (as draw_lowered's transient buffers).
        return;
    }
    if (signature->arguments.size() == 1 && c.count == 0 &&
        action != D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_RAYS &&
        last <= 0xFFFFFFFFull) {
        if (args->writes_marked) indirect_marks_ = std::span(args->write_marks);
        for (u32 index = 0; index < c.max_count; ++index) {
            ::vitreo::graphics::BackendIndirectArgs indirect{};
            indirect.buffer = args->buffer();
            indirect.offset = static_cast<unsigned>(
                args->offset + c.args_offset + static_cast<u64>(index) * stride);
            if (action == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH) {
                dispatch(st, cmd::Dispatch{1, 1, 1}, &indirect);
            } else if (action == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH) {
                dispatch_mesh(st, cmd::DispatchMesh{1, 1, 1}, &indirect);
            } else {
                draw(st, action == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED,
                     cmd::DrawIndexed{}, &indirect);
            }
        }
        indirect_marks_.reset();
        return;
    }
    // Otherwise the commands also set root arguments or buffer views, or
    // their number is in a count buffer: read them once the GPU has written
    // them, and run each as the direct calls it stands for.
    u32 count = c.max_count;
    if (c.count != 0) {
        Resource* count_buffer = resource(c.count, c.count_serial);
        u32 value = 0;
        if (count_buffer == nullptr ||
            !gpu_read(*count_buffer, c.count_offset, &value, 4)) {
            d3d12_dropped("ExecuteIndirect: the count buffer could not be read");
            return;
        }
        count = std::min(count, value);
    }
    if (count == 0) return;
    const u64 total = static_cast<u64>(count - 1) * stride + signature->command_bytes;
    if (c.args_offset > args->desc.width ||
        total > args->desc.width - c.args_offset) {
        d3d12_dropped("ExecuteIndirect: the commands run past the argument buffer");
        return;
    }
    std::vector<u8> data(static_cast<usize>(total));
    if (!gpu_read(*args, c.args_offset, data.data(), data.size())) {
        d3d12_dropped("ExecuteIndirect: the argument buffer could not be read");
        return;
    }
    const bool compute = action == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH ||
                         action == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_RAYS;
    const u32 bind_point = compute ? 1u : 0u;
    // Learn (ExecuteIndirect): what the commands set is not left behind for
    // the calls after it; restore the bindings they change.
    const auto saved_args = st.args[bind_point];
    const auto saved_vbs = st.vbs;
    const auto saved_ib = st.ib;
    const auto u32_at = [&](usize at) {
        u32 v = 0;
        std::memcpy(&v, data.data() + at, 4);
        return v;
    };
    const auto u64_at = [&](usize at) {
        u64 v = 0;
        std::memcpy(&v, data.data() + at, 8);
        return v;
    };
    for (u32 index = 0; index < count; ++index) {
        usize at = static_cast<usize>(index) * stride;
        for (const auto& argument : signature->arguments) {
            switch (argument.type) {
            case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT: {
                auto& list = st.args[bind_point];
                if (argument.root_index < list.size() && st.roots[bind_point]) {
                    const u32 total_values = st.roots[bind_point]
                                                 ->parameters[argument.root_index]
                                                 .num_32bit_values;
                    auto& values = list[argument.root_index].constants;
                    if (values.size() < total_values) values.resize(total_values, 0u);
                    for (u32 v = 0; v < argument.num_values; ++v) {
                        if (argument.dest_offset + v < values.size()) {
                            values[argument.dest_offset + v] = u32_at(at + v * 4u);
                        }
                    }
                    list[argument.root_index].set = true;
                }
                at += argument.num_values * 4u;
                break;
            }
            case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW:
            case D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW:
            case D3D12_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW: {
                auto& list = st.args[bind_point];
                if (argument.root_index < list.size()) {
                    list[argument.root_index].set = true;
                    list[argument.root_index].va = u64_at(at);
                }
                at += 8;
                break;
            }
            case D3D12_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW:
                if (argument.slot < st.vbs.size()) {
                    st.vbs[argument.slot] =
                        VertexBufferView{u64_at(at), u32_at(at + 8), u32_at(at + 12)};
                }
                at += 16;
                break;
            case D3D12_INDIRECT_ARGUMENT_TYPE_INDEX_BUFFER_VIEW:
                st.ib = cmd::SetIndexBuffer{u64_at(at), u32_at(at + 8),
                                            u32_at(at + 12)};
                at += 16;
                break;
            case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW:
                draw(st, false,
                     cmd::DrawIndexed{u32_at(at), u32_at(at + 4), u32_at(at + 8),
                                      0, u32_at(at + 12)});
                at += 16;
                break;
            case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED:
                draw(st, true,
                     cmd::DrawIndexed{u32_at(at), u32_at(at + 4), u32_at(at + 8),
                                      static_cast<i32>(u32_at(at + 12)),
                                      u32_at(at + 16)});
                at += 20;
                break;
            case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH:
                dispatch(st, cmd::Dispatch{u32_at(at), u32_at(at + 4),
                                           u32_at(at + 8)});
                at += 12;
                break;
            case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH:
                dispatch_mesh(st, cmd::DispatchMesh{u32_at(at), u32_at(at + 4),
                                                    u32_at(at + 8)});
                at += 12;
                break;
            case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_RAYS: {
                // D3D12_DISPATCH_RAYS_DESC, as the GPU left it (Raytracing.md,
                // ExecuteIndirect: tier 1.1).
                const auto& l = layout::D3D12_DISPATCH_RAYS_DESC[1];
                cmd::DispatchRays r{};
                r.raygen = u64_at(at + l.RayGenerationShaderRecord_StartAddress);
                r.raygen_size = u64_at(at + l.RayGenerationShaderRecord_SizeInBytes);
                r.miss = u64_at(at + l.MissShaderTable_StartAddress);
                r.miss_size = u64_at(at + l.MissShaderTable_SizeInBytes);
                r.miss_stride = u64_at(at + l.MissShaderTable_StrideInBytes);
                r.hit = u64_at(at + l.HitGroupTable_StartAddress);
                r.hit_size = u64_at(at + l.HitGroupTable_SizeInBytes);
                r.hit_stride = u64_at(at + l.HitGroupTable_StrideInBytes);
                r.callable = u64_at(at + l.CallableShaderTable_StartAddress);
                r.callable_size = u64_at(at + l.CallableShaderTable_SizeInBytes);
                r.callable_stride = u64_at(at + l.CallableShaderTable_StrideInBytes);
                r.width = u32_at(at + l.Width);
                r.height = u32_at(at + l.Height);
                r.depth = u32_at(at + l.Depth);
                dispatch_rays(st, r);
                at += l.size;
                break;
            }
            default:
                break;
            }
        }
    }
    st.args[bind_point] = saved_args;
    st.vbs = saved_vbs;
    st.ib = saved_ib;
}

void Replayer::write_immediate(const cmd::WriteImmediate& c) {
    // WriteBufferImmediate: each value lands in order with the GPU work
    // around it -- a GPU copy from upload space, never a CPU store into a
    // buffer the GPU may still be reading.
    ::vitreo::graphics::BackendBuffer* staging = nullptr;
    u64 staging_offset = 0;
    u8* host = nullptr;
    if (!reserve(c.writes.size() * 4u, staging, staging_offset, host)) {
        d3d12_dropped("WriteBufferImmediate: no upload space");
        return;
    }
    for (usize index = 0; index < c.writes.size(); ++index) {
        const auto& [va, value] = c.writes[index];
        std::memcpy(host + index * 4u, &value, 4u);
        ::vitreo::graphics::BackendBuffer* target = nullptr;
        u64 offset = 0;
        const bool resolved = f.resolve_va(va, 4, target, offset);
        if (resolved) f.order_after_resolves(target);
        if (!resolved ||
            !f.m_backend.copy_buffer_region(target, offset, staging,
                                            staging_offset + index * 4u, 4)) {
            d3d12_dropped("WriteBufferImmediate: the backend refused the copy");
        }
    }
}

void Frontend::end_execute_batch() {
    // The local copy lives only until the matching resume in this call.
    if (m_replay) m_replay->suspended = {};
}

// Copy the viewed subresource. A base-level single-slice texture uses
// the whole-resource copy; anything else copies that mip and those
// slices. False when the backend cannot, which fails the suspend
// loudly rather than claiming the local copy was kept.
bool Replayer::copy_surface(::vitreo::graphics::BackendTexture2D* dst,
                            ::vitreo::graphics::BackendTexture2D* src,
                            const cmd::RenderPassSurface& surface) {
    if (dst == nullptr || src == nullptr || !dst->valid() || !src->valid()) {
        return false;
    }
    const auto& desc = src->desc();
    if (surface.mip >= desc.mip_levels) return false;
    const u32 slices = std::max(1u, surface.array_size);
    if (surface.slice > desc.array_size ||
        slices > desc.array_size - surface.slice) {
        return false;
    }
    const bool base = surface.mip == 0 && surface.slice == 0 &&
                      slices == 1 && desc.mip_levels <= 1 &&
                      desc.array_size <= 1;
    if (base) return f.m_backend.copy_texture_2d(dst, src);
    const u32 width = std::max(1u, desc.width >> surface.mip);
    const u32 height = std::max(1u, desc.height >> surface.mip);
    for (u32 index = 0; index < slices; ++index) {
        const unsigned slice = surface.slice + index;
        if (!f.m_backend.copy_texture_2d_region(
                dst, 0, 0, src, 0, 0, width, height, surface.mip, slice,
                surface.mip, slice)) {
            return false;
        }
    }
    return true;
}

// One mip, and the W slices the view names (Learn, D3D12_TEX3D_RTV:
// MipSlice, FirstWSlice, WSize). Tier 0 keeps that box with an ordinary
// copy (Learn, D3D12_RENDER_PASS_TIER_0; BeginRenderPass
// SUSPENDING_PASS / RESUMING_PASS). False when the backend cannot.
bool Replayer::copy_volume(::vitreo::graphics::BackendTexture3D* dst,
                           ::vitreo::graphics::BackendTexture3D* src,
                           const cmd::RenderPassSurface& surface) {
    if (dst == nullptr || src == nullptr || !dst->valid() ||
        !src->valid()) {
        return false;
    }
    const auto& desc = src->desc();
    if (surface.mip >= desc.mip_levels || surface.array_size == 0) {
        return false;
    }
    const u32 level_depth = std::max(1u, desc.depth >> surface.mip);
    if (surface.slice >= level_depth ||
        surface.array_size > level_depth - surface.slice) {
        return false;
    }
    const u32 width = std::max(1u, desc.width >> surface.mip);
    const u32 height = std::max(1u, desc.height >> surface.mip);
    ::vitreo::graphics::BackendTextureLocation to{};
    ::vitreo::graphics::BackendTextureLocation from{};
    to.texture_3d = dst;
    to.mip = surface.mip;
    to.z = surface.slice;
    from.texture_3d = src;
    from.mip = surface.mip;
    from.z = surface.slice;
    return f.m_backend.copy_texture_elements(
        to, from, width, height, surface.array_size);
}

void Replayer::take_local(const cmd::RenderPassSuspend& c) {
    const AttachmentCopies ordered(f.m_backend);
    ReplayResources::SuspendedPass next{};
    next.surfaces = c.surfaces;
    next.allow_uav = c.allow_uav;
    next.locals.reserve(c.surfaces.size());
    for (const cmd::RenderPassSurface& surface : c.surfaces) {
        Resource* r = resource(surface.resource, surface.serial);
        if (r == nullptr ||
            (r->texture == nullptr && r->texture3d == nullptr)) {
            unimplemented("ID3D12GraphicsCommandList4::BeginRenderPass",
                          "SUSPENDING_PASS local render-target copy");
            rr.suspended = {};
            return;
        }
        if (r->texture3d) {
            ::vitreo::graphics::BackendTexture3DDesc desc = r->texture3d->desc();
            // The local copy is not another placement of the guest heap.
            desc.heap = nullptr;
            desc.heap_offset = 0;
            desc.shareable = false;
            desc.shared_metadata.clear();
            auto copy = f.m_backend.create_texture_3d(desc, nullptr, 0, 0);
            if (!copy || !copy->valid() ||
                !copy_volume(copy.get(), r->texture3d.get(), surface)) {
                unimplemented("ID3D12GraphicsCommandList4::BeginRenderPass",
                              "SUSPENDING_PASS local render-target copy");
                rr.suspended = {};
                return;
            }
            ReplayResources::SuspendedPass::Local local;
            local.volume = std::move(copy);
            local.surface = surface;
            next.locals.push_back(std::move(local));
            continue;
        }
        auto copy = f.m_backend.create_texture_2d(r->texture->desc(),
                                                  nullptr, 0);
        if (!copy || !copy->valid() ||
            !copy_surface(copy.get(), r->texture.get(), surface)) {
            unimplemented("ID3D12GraphicsCommandList4::BeginRenderPass",
                          "SUSPENDING_PASS local render-target copy");
            rr.suspended = {};
            return;
        }
        next.locals.push_back(
            {std::move(copy), surface});
    }
    next.active = true;
    rr.suspended = std::move(next);
}

void Replayer::resume_local(ReplayState& st, const cmd::RenderPassResume& c) {
    auto& suspended = rr.suspended;
    if (!suspended.active ||
        !cmd::same_render_pass(suspended.surfaces, suspended.allow_uav,
                               c.surfaces, c.allow_uav)) {
        unimplemented(
            "ID3D12GraphicsCommandList4::BeginRenderPass",
            suspended.active
                ? "RESUMING_PASS does not match the suspended pass"
                : "RESUMING_PASS without a suspended pass");
        suspended = {};
        return;
    }
    // Put the suspending segment's contents back. A UAV write (or any
    // other write) to these surfaces since the suspend lands in the
    // resource and is then overwritten: that is the hazard of writing
    // across the suspend instead of inside the pass.
    const AttachmentCopies ordered(f.m_backend);
    for (const auto& local : suspended.locals) {
        Resource* r = resource(local.surface.resource, local.surface.serial);
        if (r != nullptr && r->texture3d) {
            if (local.volume &&
                copy_volume(r->texture3d.get(), local.volume.get(),
                            local.surface)) {
                continue;
            }
            unimplemented("ID3D12GraphicsCommandList4::BeginRenderPass",
                          "RESUMING_PASS local render-target restore");
            suspended = {};
            return;
        }
        if (r == nullptr || r->texture == nullptr ||
            !copy_surface(r->texture.get(), local.copy.get(),
                          local.surface)) {
            unimplemented("ID3D12GraphicsCommandList4::BeginRenderPass",
                          "RESUMING_PASS local render-target restore");
            suspended = {};
            return;
        }
    }
    st.skip_pass_clears = c.clear_count;
    suspended = {};
}

/// The commands that only set replay state: run() and hoist_window apply
/// them alike. ClearState and SetStreamOutput are not among them (they also
/// reset the frontend's stream-output targets).
bool Replayer::apply_state(const Command& command, ReplayState& st) {
    return std::visit(
        [&](const auto& c) -> bool {
            using T = std::decay_t<decltype(c)>;
            if constexpr (std::is_same_v<T, cmd::SetPipelineState>) {
                st.pso = f.find_serial<PipelineState>(c.pso, c.serial,
                                                      Kind::PipelineState);
                return true;
            } else if constexpr (std::is_same_v<T, cmd::SetRootSignature>) {
                set_root_signature(st, c);
                return true;
            } else if constexpr (std::is_same_v<T,
                                                cmd::SetDescriptorHeaps>) {
                for (u32 i = 0; i < 2; ++i) {
                    st.heaps[i] = c.heaps[i] != 0
                                      ? f.find_serial<DescriptorHeap>(
                                            c.heaps[i], c.serials[i],
                                            Kind::DescriptorHeap)
                                      : nullptr;
                }
                return true;
            } else if constexpr (std::is_same_v<T, cmd::SetRootTable>) {
                auto& args = st.args[c.compute ? 1 : 0];
                if (c.index < args.size()) {
                    args[c.index].set = true;
                    args[c.index].table = c.handle;
                }
                return true;
            } else if constexpr (std::is_same_v<T, cmd::SetRootConstants>) {
                const u32 bp = c.compute ? 1u : 0u;
                auto& args = st.args[bp];
                if (c.index < args.size() && st.roots[bp]) {
                    const u32 total =
                        st.roots[bp]->parameters[c.index].num_32bit_values;
                    auto& values = args[c.index].constants;
                    if (values.size() < total) values.resize(total, 0u);
                    for (usize i = 0; i < c.values.size(); ++i) {
                        if (c.offset + i < values.size()) {
                            values[c.offset + i] = c.values[i];
                        }
                    }
                    args[c.index].set = true;
                }
                return true;
            } else if constexpr (std::is_same_v<T, cmd::SetRootView>) {
                auto& args = st.args[c.compute ? 1 : 0];
                if (c.index < args.size()) {
                    args[c.index].set = true;
                    args[c.index].va = c.va;
                }
                return true;
            } else if constexpr (std::is_same_v<T, cmd::SetTopology>) {
                st.topology = c.topology;
                return true;
            } else if constexpr (std::is_same_v<T, cmd::SetVertexBuffers>) {
                for (usize i = 0; i < c.views.size(); ++i) {
                    if (c.start + i < st.vbs.size()) {
                        st.vbs[c.start + i] = c.views[i];
                    }
                }
                return true;
            } else if constexpr (std::is_same_v<T, cmd::SetIndexBuffer>) {
                st.ib = c;
                return true;
            } else if constexpr (std::is_same_v<T, cmd::SetViewports>) {
                st.viewports = c.viewports;
                return true;
            } else if constexpr (std::is_same_v<T, cmd::SetScissors>) {
                st.scissors = c.rects;
                return true;
            } else if constexpr (std::is_same_v<T, cmd::BindRenderTargets>) {
                st.targets = *c.targets;
                return true;
            } else if constexpr (std::is_same_v<T, cmd::SetBlendFactor>) {
                st.blend_factor = c.factor;
                return true;
            } else if constexpr (std::is_same_v<T, cmd::SetStencilRef>) {
                st.stencil_ref = c.front;
                return true;
            } else if constexpr (std::is_same_v<T, cmd::SetViewInstanceMask>) {
                st.view_mask = c.mask;
                return true;
            } else if constexpr (std::is_same_v<T, cmd::SetDepthBounds>) {
                // Depth-bounds testing is reported unsupported; no PSO
                // enabling it can be created, so the bounds are inert.
                return true;
            } else {
                return false;
            }
        },
        command);
}

void Replayer::run_list(const Recording& recording, ReplayState& st, u64* early_flush_ns) {
    using Backend = ::vitreo::graphics::GraphicsBackendDevice;
    constexpr u32 kGraphics = Backend::kStageVertex | Backend::kStageFragment;
    const bool stages = switches::d3d12::d3d12_stage_barriers.enabled();
    common_orders_ = !recording.graphics_writes && !recording.vertex_textures;
    // The barriers of the lists before this one may have left out the stages
    // it reads or writes from (cmd::Barrier::common), and theirs after it
    // leave out the ones it writes from.
    if (stages && recording.graphics_writes) {
        f.m_backend.stage_barrier(Backend::kStagesAll, kGraphics);
    } else if (stages && recording.vertex_textures) {
        f.m_backend.stage_barrier(Backend::kStageFragment | Backend::kStageCompute,
                                  Backend::kStageVertex);
    }
    run(recording.commands, st, recording.compute_binding_plans, early_flush_ns);
    if (stages && recording.graphics_writes) {
        f.m_backend.stage_barrier(kGraphics, Backend::kStagesAll);
    }
}

void Replayer::run(const CommandStore& commands, ReplayState& st,
                   std::span<const ClosedComputeBindingPlan> compute_bindings,
                   u64* early_flush_ns) {
    namespace fp = ::vitreo::graphics::frame_profile;
    u32 stream_minimum = early_flush_ns != nullptr
        ? switches::d3d12::d3d12_stream_list.value_u32() : 0;
    if (stream_minimum && (commands.size() / 2 < stream_minimum ||
        std::any_of(commands.begin(), commands.end(), [](const Command& command) {
            const auto* debug = std::get_if<cmd::Event>(&command);
            return (debug != nullptr && debug->kind != 0) ||
                   std::holds_alternative<cmd::ExecuteBundle>(command) ||
                   std::holds_alternative<cmd::BuildAccelerationStructure>(command) ||
                   std::holds_alternative<cmd::CopyAccelerationStructure>(command);
        }))) {
        stream_minimum = 0;
    }
    // Recording forbids the copy and dispatch commands in an explicit
    // render pass. Keep the same guest replay state and Execute boundary
    // across the native submission.
    const auto maybe_stream = [&](usize index) {
        if (!stream_minimum || index + 1 < stream_minimum ||
            commands.size() - (index + 1) < stream_minimum ||
            rr.suspended.active || st.skip_pass_clears != 0 ||
            st.occlusion || !st.statistics.empty() ||
            !hoisted_.empty() || !prepared_instance_culls_.empty() ||
            instance_cull_barrier_pending_ ||
            std::any_of(f.m_so_targets.begin(), f.m_so_targets.end(),
                        [](const auto& target) { return target.bound; }) ||
            !f.m_backend.wants_early_submit()) {
            return;
        }
        const bool profile = fp::enabled();
        const u64 began = profile ? fp::now_ns() : 0;
        f.m_backend.flush();
        stream_minimum = 0;
        if (profile) {
            *early_flush_ns += fp::now_ns() - began;
            fp::note_internal("d3d12-stream-list-submit");
        }
    };
    const bool instance_prepass = switches::d3d12::d3d12_instance_prepass.enabled() ||
        switches::d3d12::d3d12_indirect_instance_cull.enabled();
    usize instance_window_end = 0;
    const auto prepare_instance = [&](usize index, const cmd::DrawIndexed& counts) {
        if (instance_prepass && index >= instance_window_end && instance_cull_eligible(st, counts)) {
            instance_window_end = prepare_instance_cull_window(commands, index, st);
        }
    };
    for (usize index = 0; index < commands.size(); ++index) {
        // A parallel worker that met a readback stops here: the call is
        // replayed again serially (t_parallel_replay_abort).
        if (t_parallel_replay_abort != nullptr && *t_parallel_replay_abort) return;
        const Command& command = commands[index];
        current_command_ = &command;
        if (apply_state(command, st)) continue;
        std::visit(
            [&](const auto& c) {
                using T = std::decay_t<decltype(c)>;
                if constexpr (std::is_same_v<T, cmd::ClearState>) {
                    PipelineState* pso =
                        c.pso != 0 ? f.find_serial<PipelineState>(
                                         c.pso, c.serial, Kind::PipelineState)
                                   : nullptr;
                    st = ReplayState{};
                    st.pso = pso;
                    f.m_so_targets = {};
                } else if constexpr (std::is_same_v<T, cmd::SetStreamOutput>) {
                    for (u32 index = 0; index < c.views.size(); ++index) {
                        const u32 slot = c.start + index;
                        if (slot >= f.m_so_targets.size()) break;
                        const auto& view = c.views[index];
                        f.m_so_targets[slot] = {view.bound, view.data_va,
                                                view.size, view.filled_va};
                    }
                } else if constexpr (std::is_same_v<T, cmd::Draw>) {
                    if (st.predicated_off) return;
                    if (!hoisted_.contains(&command) && lowered_hoistable(st, false)) {
                        hoist_window(commands, index, st);
                    }
                    const cmd::DrawIndexed counts{c.vertex_count, c.instance_count,
                                                   c.start_vertex, 0, c.start_instance};
                    prepare_instance(index, counts);
                    draw(st, false, counts);
                    hoisted_.erase(&command);
                    if (instance_prepass) prepared_instance_culls_.erase(&command);
                } else if constexpr (std::is_same_v<T, cmd::DrawIndexed>) {
                    if (st.predicated_off) return;
                    if (!hoisted_.contains(&command) && lowered_hoistable(st, true)) {
                        hoist_window(commands, index, st);
                    }
                    prepare_instance(index, c);
                    draw(st, true, c);
                    if (instance_prepass) prepared_instance_culls_.erase(&command);
                    // A prepared draw that did not reach its pass C (its
                    // path refused it) leaves nothing behind.
                    hoisted_.erase(&command);
                } else if constexpr (std::is_same_v<T, cmd::Dispatch>) {
                    if (st.predicated_off) return;
                    const auto* plan = c.binding_plan < compute_bindings.size()
                                           ? &compute_bindings[c.binding_plan]
                                           : nullptr;
                    if (dispatch(st, c, nullptr, plan)) maybe_stream(index);
                } else if constexpr (std::is_same_v<T, cmd::DispatchMesh>) {
                    if (st.predicated_off) return;
                    dispatch_mesh(st, c);
                } else if constexpr (std::is_same_v<T, cmd::CopyBufferRegion>) {
                    if (st.predicated_off) return;
                    Resource* dst = resource(c.dst, c.dst_serial);
                    Resource* src = resource(c.src, c.src_serial);
                    if (dst == nullptr || src == nullptr || c.bytes == 0) return;
                    if (!order_readback_write(dst, c.dst_serial)) return;
                    const WritesOnly writes(dst);
                    if (!f.m_backend.copy_buffer_region(
                            dst->buffer(), dst->offset + c.dst_offset,
                            src->buffer(), src->offset + c.src_offset, c.bytes)) {
                        d3d12_dropped("CopyBufferRegion: backend refused");
                        return;
                    }
                    maybe_stream(index);
                } else if constexpr (std::is_same_v<T,
                                                    cmd::CopyTextureRegion>) {
                    if (st.predicated_off) return;
                    if (!order_readback_write(resource(c.dst.resource, c.dst.serial),
                                              c.dst.serial)) {
                        return;
                    }
                    const WritesOnly writes(resource(c.dst.resource, c.dst.serial));
                    copy_texture_region(c);
                } else if constexpr (std::is_same_v<T, cmd::CopyResource>) {
                    if (st.predicated_off) return;
                    if (!order_readback_write(resource(c.dst, c.dst_serial), c.dst_serial)) return;
                    const WritesOnly writes(resource(c.dst, c.dst_serial));
                    copy_resource(c);
                } else if constexpr (std::is_same_v<T, cmd::CopyTiles>) {
                    if (st.predicated_off) return;
                    if (!c.to_tiled &&
                        !order_readback_write(resource(c.buffer, c.buffer_serial),
                                              c.buffer_serial)) {
                        return;
                    }
                    f.replay_copy_tiles(c);
                } else if constexpr (std::is_same_v<T,
                                                    cmd::ResolveSubresource>) {
                    if (st.predicated_off) return;
                    Resource* dst = resource(c.dst, c.dst_serial);
                    Resource* src = resource(c.src, c.src_serial);
                    if (dst != nullptr && src != nullptr &&
                        (dst->feedback_map || src->feedback_map)) {
                        transcode_feedback(*dst, *src, c);
                    } else if (dst != nullptr && src != nullptr && dst->texture &&
                        src->texture) {
                        resolve(*dst, *src, c);
                    }
                } else if constexpr (std::is_same_v<T, cmd::ClearRenderTarget>) {
                    if (st.skip_pass_clears > 0) {
                        --st.skip_pass_clears;
                        return;
                    }
                    if (st.predicated_off) return;
                    const WritesOnly writes(resource(c.rtv.resource, c.rtv.resource_serial));
                    clear_render_target(c);
                } else if constexpr (std::is_same_v<T, cmd::ClearDepthStencil>) {
                    if (st.skip_pass_clears > 0) {
                        --st.skip_pass_clears;
                        return;
                    }
                    if (st.predicated_off) return;
                    const WritesOnly writes(resource(c.dsv.resource, c.dsv.resource_serial));
                    clear_depth_stencil(c);
                } else if constexpr (std::is_same_v<T,
                                                    cmd::ClearUnorderedAccess>) {
                    if (st.predicated_off) return;
                    const WritesOnly writes(resource(c.uav.resource, c.uav.resource_serial));
                    clear_unordered_access(c);
                } else if constexpr (std::is_same_v<T, cmd::DiscardResource>) {
                    // Skipping a discard keeps the contents, a defined
                    // outcome, so a predicated-off one is simply dropped.
                    if (st.predicated_off) return;
                    const WritesOnly writes(resource(c.resource, c.serial));
                    discard_resource(c);
                } else if constexpr (std::is_same_v<T, cmd::Event>) {
                    if (c.kind == 0) {
                        f.m_backend.insert_debug_signpost(c.label);
                    } else if (c.kind == 1) {
                        f.m_backend.push_debug_group(c.label);
                    } else {
                        f.m_backend.pop_debug_group();
                    }
                } else if constexpr (std::is_same_v<T, cmd::ExecuteBundle>) {
                    // A bundle runs on the caller's state (Learn, "Bundles":
                    // descriptor heaps and root arguments are inherited);
                    // its pipeline starts as its own initial state.
                    PipelineState* saved = st.pso;
                    st.pso = c.bundle->initial_pso != 0
                                 ? f.find_serial<PipelineState>(
                                       c.bundle->initial_pso,
                                       c.bundle->initial_pso_serial,
                                       Kind::PipelineState)
                                 : nullptr;
                    // DirectX-Specs "View Instancing": a bundle starts with
                    // the default mask 0, and what it sets leaks back out.
                    st.view_mask = 0;
                    run(c.bundle->commands, st);
                    if (st.pso == nullptr) st.pso = saved;
                } else if constexpr (std::is_same_v<T, cmd::WriteImmediate>) {
                    write_immediate(c);
                } else if constexpr (std::is_same_v<T, cmd::Barrier>) {
                    // What later draws reach is their own: the passes before
                    // need not wait for it.
                    st.pass_memo.access.reset();
                    // Ordering is the backend's hazard tracking (see
                    // d3d12_command_list.cpp, ResourceBarrier), except for
                    // attachments and alias activation: an encoder that kept rendering to a
                    // target would hold its texels in tile memory, unseen
                    // by a texture read the backend cannot see (a heap
                    // window's), so the open pass ends here.
                    if (c.attachments) {
                        // Transitions are scoped to what they name
                        // (attachment_transition); aliasing barriers to the
                        // memory their endpoints share (attachment_barrier).
                        const auto scoped = [&](const auto& textures,
                                                bool transition) {
                            for (const auto& weak : textures) {
                                const auto texture = weak.lock();
                                if (!texture) {
                                    f.m_backend.attachment_barrier();
                                    return false;
                                }
                                if (transition)
                                    f.m_backend.attachment_transition(texture.get());
                                else
                                    f.m_backend.attachment_barrier(texture.get());
                            }
                            return true;
                        };
                        if ((c.attachment_textures.empty() && c.alias_textures.empty()) ||
                            (c.enhanced && !f.m_backend.precise_attachment_transitions())) {
                            f.m_backend.attachment_barrier();
                        } else if (scoped(c.attachment_textures, true)) {
                            (void)scoped(c.alias_textures, false);
                        }
                    }
                    // Every barrier orders what the heap windows and the
                    // textures placed in heaps reach, which no backend hazard
                    // tracking sees (BackendHeapDesc::stage_ordering,
                    // BackendDescriptorTableDesc::explicit_ordering).
                    if (switches::d3d12::d3d12_stage_barriers.enabled()) {
                        (common_orders_ ? c.common : c.order).record(f.m_backend);
                    } else if (c.fragment_consumers) {
                        f.m_backend.ordering_barrier_fragment();
                    } else {
                        f.m_backend.ordering_barrier();
                    }
                } else if constexpr (std::is_same_v<T, cmd::Query>) {
                    query(st, c);
                } else if constexpr (std::is_same_v<T, cmd::ResolveQuery>) {
                    resolve_query(c);
                } else if constexpr (std::is_same_v<T, cmd::SetPredication>) {
                    set_predication(st, c);
                } else if constexpr (std::is_same_v<T, cmd::ExecuteIndirect>) {
                    if (st.predicated_off) return;
                    execute_indirect(st, c);
                } else if constexpr (std::is_same_v<T, cmd::RenderPassSuspend>) {
                    take_local(c);
                } else if constexpr (std::is_same_v<T, cmd::RenderPassResume>) {
                    resume_local(st, c);
                } else if constexpr (std::is_same_v<T,
                                                    cmd::BuildAccelerationStructure>) {
                    build_acceleration_structure(c);
                } else if constexpr (std::is_same_v<T,
                                                    cmd::CopyAccelerationStructure>) {
                    copy_acceleration_structure(c);
                } else if constexpr (std::is_same_v<
                                         T, cmd::EmitAccelerationStructurePostbuild>) {
                    emit_postbuild(c.dest, c.type, c.sources);
                } else if constexpr (std::is_same_v<T, cmd::SetPipelineState1>) {
                    st.state_object = c.object;
                    st.state_object_serial = c.serial;
                } else if constexpr (std::is_same_v<T, cmd::DispatchRays>) {
                    if (st.predicated_off) return;
                    dispatch_rays(st, c);
                }
            },
            command);
    }
}

void Frontend::replay_list_parallel(ReplayResources& resources, u64 generation,
                                    const Recording& recording) {
    ReplayState state{};
    if (recording.initial_pso != 0) {
        state.pso = find_serial<PipelineState>(recording.initial_pso,
                                               recording.initial_pso_serial,
                                               Kind::PipelineState);
    }
    Replayer replayer(*this, resources, generation);
    replayer.run_list(recording, state);
}

void Frontend::replay_list_close(CloseTranslation& translation, const Recording& recording) {
    ReplayState state{};
    if (recording.initial_pso != 0) {
        state.pso = find_serial<PipelineState>(recording.initial_pso,
                                               recording.initial_pso_serial,
                                               Kind::PipelineState);
    }
    Replayer replayer(*this, *translation.resources, translation);
    replayer.run_list(recording, state);
}

void Frontend::replay_list(CommandQueue& queue, const Recording& recording,
                           u64* early_flush_ns) {
    (void)queue;
    if (!m_replay) m_replay = std::make_shared<ReplayResources>();
    m_so_targets = {};
    ReplayState state{};
    if (recording.initial_pso != 0) {
        state.pso = find_serial<PipelineState>(recording.initial_pso,
                                               recording.initial_pso_serial,
                                               Kind::PipelineState);
    }
    // Scratch textures of earlier executions the GPU has finished with.
    std::erase_if(m_replay->scratch_textures, [this](const auto& scratch) {
        return scratch.generation != 0 &&
               m_backend.generation_complete(scratch.generation);
    });
    std::erase_if(m_replay->scratch_heaps, [this](const auto& scratch) {
        return scratch.generation != 0 &&
               m_backend.generation_complete(scratch.generation);
    });
    std::erase_if(m_replay->transient_heaps, [this](const auto& transient) {
        return m_backend.generation_complete(transient.generation);
    });
    Replayer replayer(*this, *m_replay);
    replayer.run_list(recording, state, early_flush_ns);
}

}  // namespace vitreo::winapi::d3d12
