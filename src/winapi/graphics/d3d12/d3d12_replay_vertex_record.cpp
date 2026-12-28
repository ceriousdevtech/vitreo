// SPDX-License-Identifier: LGPL-2.1-only

/// @file d3d12_replay_vertex_record.cpp
/// @brief The record a draw's vertex program reads its streams and typed
/// buffer views through (graphics::DxbcTranslationOptions::vertex_direct):
/// which draws have one, and filling it.
///
/// Only the slots of the views are in the record. What a slot holds the GPU
/// reads from the heap's window when it runs, so a view written after the list
/// was translated is read as D3D12 has it (DESCRIPTORS_VOLATILE).

#include "winapi/graphics/d3d12/d3d12_replay_internal.hpp"

#include "graphics/shaders/dxbc_to_spirv.hpp"

#include <algorithm>

namespace vitreo::winapi::inline d3d12 {

bool Replayer::vertex_record_fits(ReplayState& st, const CompiledShader& vs,
                                  const VertexRecord& reads) {
    for (const VertexRecord::Stream& stream : reads.streams) {
        const VertexBufferView& view = st.vbs[stream.slot];
        if (view.va != 0 && (((view.va + stream.offset) | view.stride) & 3u) != 0) return false;
    }
    m_record_slots.clear();
    if (reads.views.empty()) return true;
    DescriptorHeap* heap = st.heaps[0];
    // A window made for a stage capture has no typed textures.
    if (heap == nullptr || f.m_stage_capturing) return false;
    const u32 limit = static_cast<u32>(heap->records.size());
    u32 segment = ~0u;
    u64 base = 0;
    for (const VertexRecord::View& view : reads.views) {
        if (view.segment != segment) {
            segment = view.segment;
            base = window_segment_base(vs.heap_window.segments[segment], *st.roots[0], STAGE_VERTEX,
                                       st.args[0], heap, false);
        }
        // Outside the heap: the window's null sentinel, as heap_window_params
        // has it.
        const u32 slot = base < limit && view.element < limit - base
                             ? static_cast<u32>(base) + view.element
                             : limit;
        if (heap->untextured_at(slot, view.class_index)) return false;
        m_record_slots.push_back(slot);
    }
    return true;
}

PipelineState* Replayer::vertex_program(ReplayState& st, PipelineState& pso,
                                        const VertexRecord& reads, const VertexRecord*& record) {
    namespace fp = ::vitreo::graphics::frame_profile;
    record = nullptr;
    if (reads.empty()) return &pso;
    if (vertex_record_fits(st, pso.vs, reads)) {
        record = &reads;
        if (fp::enabled()) [[unlikely]] fp::note_internal("vertex-record");
        return &pso;
    }
    if (fp::enabled()) [[unlikely]] fp::note_internal("vertex-general");
    PipelineState* const general = f.general_vertex_pipeline(pso);
    if (general != nullptr && !general->used.exchange(true, std::memory_order_relaxed)) {
        f.m_drawn_pipelines->note(general->cache_digest);
    }
    return general;
}

bool Replayer::bind_vertex_record(ReplayState& st, ::vitreo::graphics::BackendDrawCall& call,
                                  const VertexRecord& record) {
    namespace gfx = ::vitreo::graphics;
    // Behind its words the zeros of an element with no index inside its view.
    constexpr usize kZeros = 4;
    const usize words =
        record.streams.size() * gfx::VERTEX_RECORD_STREAM_WORDS + record.views.size();
    gfx::BackendBuffer* buffer = nullptr;
    u64 offset = 0;
    u8* host = nullptr;
    if (!reserve((words + kZeros) * sizeof(u32), buffer, offset, host)) return false;
    auto* out = reinterpret_cast<u32*>(host);
    std::fill_n(out + words, kZeros, 0u);
    for (const VertexRecord::Stream& stream : record.streams) {
        // D3D11.3 8.12: an element that does not lie inside its view reads 0,
        // as each does of an unbound slot.
        const VertexBufferView& view = st.vbs[stream.slot];
        const u64 end = static_cast<u64>(stream.offset) + stream.bytes;
        u64 address = buffer->device_address() + offset + words * sizeof(u32);
        u32 stride = 0;
        u32 last = ~0u;
        gfx::BackendBuffer* source = nullptr;
        u64 start = 0;
        if (view.va != 0 && view.size >= end &&
            resolve_va_range(f, st.vb_memo[stream.slot], view.va, source, start) &&
            source != nullptr && source->device_address() != 0) {
            address = source->device_address() + start + stream.offset;
            stride = view.stride / 4u;
            if (stride != 0) last = static_cast<u32>((view.size - end) / view.stride);
            // Resident through the slot.
            call.vertex_buffers[stream.slot] = source;
        }
        out[0] = static_cast<u32>(address);
        out[1] = static_cast<u32>(address >> 32);
        out[2] = stride;
        out[3] = last;
        out += gfx::VERTEX_RECORD_STREAM_WORDS;
    }
    if (!record.streams.empty() && call.vertex_pull_table == nullptr) {
        // The mark of a draw that fetches its streams itself.
        call.vertex_pull_table = buffer;
        call.vertex_pull_table_offset = offset;
    }
    call.vertex_srv_buffers[gfx::BACKEND_VERTEX_RECORD_SRV_SLOT] = buffer;
    call.vertex_srv_buffer_offsets[gfx::BACKEND_VERTEX_RECORD_SRV_SLOT] = offset;
    if (record.views.empty()) return true;
    // The shader takes a typed view's texture and its words by one index, the
    // texture's in the window's table, whose auxiliary region starts at
    // `textures`. The words are stored from slot 0 on, so the buffer is bound
    // `textures` entries before them, which still lies inside the side records
    // in front of them.
    const DescriptorHeap* const heap = st.heaps[0];
    const u32 limit = static_cast<u32>(heap->records.size());
    const u32 textures = limit + gfx::kDescriptorHeapWindowExtraSlots;
    std::transform(m_record_slots.begin(), m_record_slots.end(), out,
                   [&](u32 slot) { return slot + textures; });
    call.vertex_srv_buffers[gfx::BACKEND_TYPED_VIEWS_SRV_SLOT] = m_window_side;
    static_assert(gfx::kDescriptorHeapWindowSideWords >=
                  gfx::kDescriptorHeapWindowExtraSlots * gfx::kTypedViewWords);
    call.vertex_srv_buffer_offsets[gfx::BACKEND_TYPED_VIEWS_SRV_SLOT] =
        HeapWindowMirror::typed_views_offset(limit) -
        static_cast<u64>(textures) * gfx::kTypedViewWords * sizeof(u32);
    if (translation_ != nullptr) {
        // The stage's own bindings noted the window.
        for (auto& window : translation_->windows) {
            if (window.heap != heap->address || window.serial != heap->serial) continue;
            for (usize k = 0; k < record.views.size(); ++k) {
                window.textured.push_back(m_record_slots[k] * 4u + record.views[k].class_index);
            }
            break;
        }
    }
    return m_window_side != nullptr;
}

}  // namespace vitreo::winapi::inline d3d12
