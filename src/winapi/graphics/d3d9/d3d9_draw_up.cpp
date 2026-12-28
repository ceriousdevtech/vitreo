// SPDX-License-Identifier: LGPL-2.1-only
/// @file d3d9_draw_up.cpp
/// @brief D3D9 user-pointer draws (DrawPrimitiveUP / DrawIndexedPrimitiveUP)
///        and the transient buffers they feed.

#include "winapi/graphics/d3d9/d3d9_draw_internal.hpp"
#include "winapi/graphics/d3d9/d3d9_state.hpp"

#include "core/memory/guest_memory.hpp"
#include "winapi/core/marshaler.hpp"

#include <algorithm>
#include <utility>
#include <vector>

namespace vitreo::winapi::inline d3d9 {

using namespace d3d9_draw_detail;

// =============================================================================
// Draw
// =============================================================================

namespace {

/// Sizes of the device's transient buffers. Larger data gets a buffer of its
/// own size.
constexpr u32 kTransientVertexBytes = 4u << 20;
constexpr u32 kTransientIndexBytes = 1u << 20;
/// Enough for any vertex component or index a draw starts at.
constexpr u32 kTransientAlignment = 16;

} // namespace

u32 D3D9Manager::append_transient(u32 device, DeviceState& state,
                                  bool index_buffer, u32 index_format,
                                  const void* data, u32 length, u32& offset) {
    if (length == 0 || data == nullptr || m_backend == nullptr ||
        !m_backend->available()) {
        return 0;
    }
    DeviceState::TransientBuffer& transient =
        index_buffer ? state.transient_indices : state.transient_vertices;
    ComObject* entry =
        transient.object != 0 ? find_any(transient.object) : nullptr;
    const u64 start = (static_cast<u64>(transient.used) + kTransientAlignment -
                       1) / kTransientAlignment * kTransientAlignment;
    if (entry == nullptr || start + length > entry->buffer->length) {
        ::vitreo::graphics::BackendBufferDesc desc{};
        desc.byte_width = std::max(
            length, index_buffer ? kTransientIndexBytes : kTransientVertexBytes);
        desc.vertex_buffer = !index_buffer;
        desc.index_buffer = index_buffer;
        desc.cpu_writable = true;
        auto backend_buffer = m_backend->create_buffer(desc, nullptr);
        if (!backend_buffer || !backend_buffer->valid()) return 0;
        const u32 object = alloc_com_object(
            index_buffer ? D3D9InterfaceId::IndexBuffer
                         : D3D9InterfaceId::VertexBuffer,
            device);
        if (object == 0) return 0;
        entry = find_any(object);
        entry->buffer = std::make_unique<BufferState>();
        entry->buffer->index_buffer = index_buffer;
        entry->buffer->length = static_cast<u32>(desc.byte_width);
        entry->buffer->pool = D3DPOOL_DEFAULT;
        entry->buffer->backend = std::move(backend_buffer);
        const u32 full = std::exchange(transient.object, object);
        transient.used = 0;
        if (full != 0) (void)release(full);
        offset = 0;
    } else {
        offset = static_cast<u32>(start);
    }
    if (!entry->buffer->backend->update(
            offset, data, length, ::vitreo::graphics::BufferWrite::NoOverwrite)) {
        return 0;
    }
    transient.used = offset + length;
    // The format of the indices the next draw reads.
    if (index_buffer) entry->buffer->fvf_or_format = index_format;
    return transient.object;
}

void D3D9Manager::draw_primitive_up(Marshaler& m, u32 self, bool indexed) {
    // Learn: DrawPrimitiveUP / DrawIndexedPrimitiveUP -- copy user memory into
    // the transient buffers, enqueue like Draw*, then reset stream 0 (and
    // indices). Snapshot `retained` keeps the buffers alive until the worker
    // finishes.
    ComObject* entry = find(self, D3D9InterfaceId::Device);
    if (entry == nullptr || !entry->device_state) {
        m.set_return(D3DERR_INVALIDCALL);
        return;
    }
    DeviceState& state = *entry->device_state;
    if (state.lost) {
        m.set_return(D3DERR_DEVICELOST);
        return;
    }
    if (!state.in_scene) {
        m.set_return(D3DERR_INVALIDCALL);
        return;
    }

    const u32 primitive_type = static_cast<u32>(m.arg(1));
    u32 primitive_count = 0;
    u32 num_vertices = 0;
    u32 min_vertex_index = 0;
    GuestAddr vertex_data = 0;
    u32 stride = 0;
    GuestAddr index_data = 0;
    u32 index_format = 0;
    if (indexed) {
        min_vertex_index = static_cast<u32>(m.arg(2));
        num_vertices = static_cast<u32>(m.arg(3));
        primitive_count = static_cast<u32>(m.arg(4));
        index_data = m.arg_ptr(5);
        index_format = static_cast<u32>(m.arg(6));
        vertex_data = m.arg_ptr(7);
        stride = static_cast<u32>(m.arg(8));
        if (num_vertices == 0 || index_data == 0 ||
            (index_format != D3DFMT_INDEX16 && index_format != D3DFMT_INDEX32)) {
            m.set_return(D3DERR_INVALIDCALL);
            return;
        }
    } else {
        primitive_count = static_cast<u32>(m.arg(2));
        vertex_data = m.arg_ptr(3);
        stride = static_cast<u32>(m.arg(4));
        num_vertices = vertices_for_primitives(primitive_type, primitive_count);
    }

    if (primitive_count == 0 || vertex_data == 0 || stride == 0 ||
        num_vertices == 0) {
        m.set_return(D3DERR_INVALIDCALL);
        return;
    }

    const u64 vertex_bytes = static_cast<u64>(num_vertices) * stride;
    if (vertex_bytes > 0xFFFFFFFFull) {
        m.set_return(D3DERR_INVALIDCALL);
        return;
    }
    state.up_vertex_bytes.resize(static_cast<usize>(vertex_bytes));
    u32 vertex_offset = 0;
    const u32 vertices =
        m.memory()
                .read_bytes(vertex_data, state.up_vertex_bytes.data(),
                            state.up_vertex_bytes.size())
                .is_err()
            ? 0u
            : append_transient(self, state, false, 0,
                               state.up_vertex_bytes.data(),
                               static_cast<u32>(vertex_bytes), vertex_offset);
    if (vertices == 0) {
        m.set_return(D3DERR_INVALIDCALL);
        return;
    }

    u32 indices = 0;
    u32 index_offset = 0;
    const u32 index_stride = index_format == D3DFMT_INDEX32 ? 4u : 2u;
    if (indexed) {
        const u64 index_bytes =
            static_cast<u64>(vertices_for_primitives(primitive_type,
                                                     primitive_count)) *
            index_stride;
        if (index_bytes == 0 || index_bytes > 0xFFFFFFFFull) {
            m.set_return(D3DERR_INVALIDCALL);
            return;
        }
        state.up_index_bytes.resize(static_cast<usize>(index_bytes));
        indices = m.memory()
                          .read_bytes(index_data, state.up_index_bytes.data(),
                                      state.up_index_bytes.size())
                          .is_err()
                      ? 0u
                      : append_transient(self, state, true, index_format,
                                         state.up_index_bytes.data(),
                                         static_cast<u32>(index_bytes),
                                         index_offset);
        if (indices == 0) {
            m.set_return(D3DERR_INVALIDCALL);
            return;
        }
    }

    // Replace stream 0 (and indices for indexed UP) for the draw.
    if (state.streams[0].buffer != 0) {
        (void)release(state.streams[0].buffer);
    }
    state.streams[0] =
        DeviceState::StreamSource{vertices, vertex_offset, stride, 1};
    (void)add_ref(vertices);
    if (indexed) {
        if (state.indices != 0) (void)release(state.indices);
        state.indices = indices;
        (void)add_ref(indices);
    }

    DeviceState::UpDrawOverride up{};
    up.primitive_type = primitive_type;
    up.primitive_count = primitive_count;
    up.first_vertex = 0;
    up.index_start = index_offset / index_stride;
    // pVertexData[0] is vertex MinVertexIndex, so indices need that bias.
    up.base_vertex = indexed ? -static_cast<i32>(min_vertex_index) : 0;
    up.indices = indexed ? state.up_index_bytes.data() : nullptr;
    state.up_override = up;

    draw_primitive(m, self, indexed);
    state.up_override.reset();

    // Learn: after Draw*UP, stream 0 is NULL; indexed UP also clears indices.
    if (state.streams[0].buffer != 0) {
        (void)release(state.streams[0].buffer);
    }
    state.streams[0] = {};
    if (indexed) {
        if (state.indices != 0) (void)release(state.indices);
        state.indices = 0;
    }
}

} // namespace vitreo::winapi::d3d9
