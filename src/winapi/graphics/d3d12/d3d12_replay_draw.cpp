// SPDX-License-Identifier: LGPL-2.1-only
/// @file d3d12_replay_draw.cpp
/// @brief Draws and dispatches translated into backend calls.
///        Split out of d3d12_replay.cpp as verbatim code motion.

#include "winapi/graphics/d3d12/d3d12_replay_internal.hpp"
#include "winapi/graphics/d3d11/d3d11_vertex_formats.hpp"
#include "winapi/graphics/d3d12/d3d12_switches.hpp"
#include "graphics/contracts/format_converter.hpp"
#include "graphics/shaders/dxbc_to_spirv.hpp"
#include "graphics/shaders/gs_passthrough.hpp"
#include "graphics/shaders/ia_resolve.hpp"
#include "graphics/shaders/raster_emulation.hpp"
#include "graphics/shaders/stream_out_repack.hpp"
#include "graphics/shaders/tessellator.hpp"

#include <algorithm>
#include <cstring>
#include <memory>

namespace vitreo::winapi::inline d3d12 {

namespace {

[[nodiscard]] bool topology_of(u32 topology,
                               ::vitreo::graphics::BackendPrimitiveTopology& out) {
    using T = ::vitreo::graphics::BackendPrimitiveTopology;
    switch (topology) {
    case D3D_PRIMITIVE_TOPOLOGY_POINTLIST: out = T::PointList; return true;
    case D3D_PRIMITIVE_TOPOLOGY_LINELIST: out = T::LineList; return true;
    case D3D_PRIMITIVE_TOPOLOGY_LINESTRIP: out = T::LineStrip; return true;
    case D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST: out = T::TriangleList; return true;
    case D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP:
        out = T::TriangleStrip;
        return true;
    default:
        return false;
    }
}

[[nodiscard]] u32 topology_vertices(u32 topology) {
    switch (topology) {
    case D3D_PRIMITIVE_TOPOLOGY_POINTLIST: return 1;
    case D3D_PRIMITIVE_TOPOLOGY_LINELIST:
    case D3D_PRIMITIVE_TOPOLOGY_LINESTRIP: return 2;
    case D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST:
    case D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP: return 3;
    case D3D_PRIMITIVE_TOPOLOGY_LINELIST_ADJ:
    case D3D_PRIMITIVE_TOPOLOGY_LINESTRIP_ADJ: return 4;
    case D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST_ADJ:
    case D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ: return 6;
    default: return 0;
    }
}

[[nodiscard]] ::vitreo::graphics::PrimitiveAssembly assembly_of(u32 topology) {
    if (topology == D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ) {
        return ::vitreo::graphics::PrimitiveAssembly::StripAdjacency;
    }
    if (topology == D3D_PRIMITIVE_TOPOLOGY_LINESTRIP ||
        topology == D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP ||
        topology == D3D_PRIMITIVE_TOPOLOGY_LINESTRIP_ADJ) {
        return ::vitreo::graphics::PrimitiveAssembly::Strip;
    }
    return ::vitreo::graphics::PrimitiveAssembly::List;
}

[[nodiscard]] ::vitreo::graphics::BackendPrimitiveTopology list_topology(u32 output) {
    if (output == 1u) return ::vitreo::graphics::BackendPrimitiveTopology::PointList;
    if (output == 3u) return ::vitreo::graphics::BackendPrimitiveTopology::LineList;
    return ::vitreo::graphics::BackendPrimitiveTopology::TriangleList;
}

[[nodiscard]] ::vitreo::graphics::BackendCompare compare_of(u32 v) {
    using C = ::vitreo::graphics::BackendCompare;
    switch (v) {
    case D3D12_COMPARISON_FUNC_NEVER: return C::Never;
    case D3D12_COMPARISON_FUNC_LESS: return C::Less;
    case D3D12_COMPARISON_FUNC_EQUAL: return C::Equal;
    case D3D12_COMPARISON_FUNC_LESS_EQUAL: return C::LessEqual;
    case D3D12_COMPARISON_FUNC_GREATER: return C::Greater;
    case D3D12_COMPARISON_FUNC_NOT_EQUAL: return C::NotEqual;
    case D3D12_COMPARISON_FUNC_GREATER_EQUAL: return C::GreaterEqual;
    default: return C::Always;
    }
}

[[nodiscard]] ::vitreo::graphics::BackendStencilOperation stencil_op_of(u32 v) {
    using O = ::vitreo::graphics::BackendStencilOperation;
    switch (v) {
    case D3D12_STENCIL_OP_ZERO: return O::Zero;
    case D3D12_STENCIL_OP_REPLACE: return O::Replace;
    case D3D12_STENCIL_OP_INCR_SAT: return O::IncrementClamp;
    case D3D12_STENCIL_OP_DECR_SAT: return O::DecrementClamp;
    case D3D12_STENCIL_OP_INVERT: return O::Invert;
    case D3D12_STENCIL_OP_INCR: return O::IncrementWrap;
    case D3D12_STENCIL_OP_DECR: return O::DecrementWrap;
    default: return O::Keep;
    }
}

/// Shader model 5.1, or a resource the flat constant-buffer window cannot
/// hold. Matches needs_descriptor_tables in the pipeline.
[[nodiscard]] bool uses_lowered_tables(const CompiledShader& shader) {
    if (shader.table_mode) return true;
    for (const auto& declaration : shader.declarations) {
        if (declaration.space != 0 || declaration.unbounded()) return true;
        if (declaration.register_class ==
                ::vitreo::graphics::DxbcRegisterClass::Sampler ||
            declaration.opcode == 88u || declaration.opcode == 156u) {
            return true;
        }
        if (declaration.register_class !=
            ::vitreo::graphics::DxbcRegisterClass::ConstantBuffer) {
            return true;
        }
        if (declaration.upper >= ::vitreo::graphics::BACKEND_MAX_CONSTANT_BUFFER_SLOTS) {
            return true;
        }
    }
    return false;
}

/// VITREO_D3D12_PROFILE: which binding path a draw's stage takes. A stage
/// with any heap-window register is a window stage (its other registers
/// still go through the per-slot loop and count in ViewSlotsLowered /
/// SamplerSlotsLowered); a stage of constant buffers alone is flat.
void note_stage_path(const CompiledShader& shader) noexcept {
    namespace fp = ::vitreo::graphics::frame_profile;
    if (!shader.present) return;
    fp::add(!uses_lowered_tables(shader) ? fp::Counter::StageFlatDraws
            : shader.heap_window.present ? fp::Counter::StageWindowDraws
                                         : fp::Counter::StageLoweredDraws);
}

/// Learn: D3D12_GPU_VIRTUAL_ADDRESS is a UINT64. Metal's setBuffer:offset:
/// is pointer-width, so on arm64 every 64-bit byte index fits. A narrower
/// offset cannot name the byte.
[[nodiscard]] bool offset_fits_backend(u64 offset) noexcept {
    if constexpr (sizeof(usize) >= sizeof(u64)) {
        (void)offset;
        return true;
    } else {
        return offset <= static_cast<u64>(~usize{0});
    }
}

/// A sum of two byte offsets that does not fit in 64 bits must not wrap and
/// must not be reported as offset 0.
[[nodiscard]] bool add_byte_offset(u64 base, u64 extra, u64& out) noexcept {
    if (base > ~u64{0} - extra) return false;
    out = base + extra;
    return true;
}

/// Learn (CreateUnorderedAccessView, D3D12_BUFFER_UAV): the counter is the
/// descriptor's counter resource at CounterOffsetInBytes, not a buffer the
/// runtime invents. A descriptor with no counter resource fails the call.
/// The byte offset is the resource's placement plus CounterOffsetInBytes,
/// for a compute dispatch and for a pixel-shader draw alike.
template <typename RecordOf>
[[nodiscard]] bool bind_uav_counters(
    Frontend& f, const RecordOf& record_of, const ReplayState& st, u32 bind_point,
    u32 visibility, bool every_parameter, const CompiledShader& shader,
    std::array<const ::vitreo::graphics::BackendBuffer*,
               ::vitreo::graphics::BACKEND_MAX_UAV_COUNTER_BINDINGS>& buffers,
    std::array<u64, ::vitreo::graphics::BACKEND_MAX_UAV_COUNTER_BINDINGS>& offsets) {
    buffers.fill(nullptr);
    offsets.fill(0);
    if (shader.uav_counter_registers.empty()) return true;
    const RootLayout* root = st.roots[bind_point].get();
    if (root == nullptr) return false;
    const auto& args = st.args[bind_point];
    const auto visible = [&](u32 vis) {
        if (every_parameter) return true;
        return vis == D3D12_SHADER_VISIBILITY_ALL || vis == visibility;
    };
    for (u32 k = 0; k < shader.uav_counter_registers.size(); ++k) {
        if (k >= ::vitreo::graphics::BACKEND_MAX_UAV_COUNTER_BINDINGS) {
            unimplemented("ExecuteCommandLists",
                          "more UAV counters than the stage can bind");
            return false;
        }
        const u32 reg = shader.uav_counter_registers[k];
        const u32 space = k < shader.uav_counter_spaces.size()
                              ? shader.uav_counter_spaces[k]
                              : 0u;
        const Descriptor* view = nullptr;
        bool root_descriptor = false;
        for (u32 index = 0; index < root->parameters.size(); ++index) {
            const BindingParameter& parameter = root->parameters[index];
            if (!visible(parameter.visibility)) continue;
            const ReplayState::RootArg* arg =
                index < args.size() ? &args[index] : nullptr;
            if (parameter.type == D3D12_ROOT_PARAMETER_TYPE_UAV &&
                parameter.space == space && parameter.shader_register == reg) {
                root_descriptor = true;
                view = nullptr;
            }
            if (parameter.type != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE ||
                arg == nullptr || !arg->set) {
                continue;
            }
            u32 base = 0;
            DescriptorHeap* heap = f.gpu_descriptor(arg->table, base);
            if (heap == nullptr) continue;
            for (const BindingRange& range : parameter.ranges) {
                if (range.type != D3D12_DESCRIPTOR_RANGE_TYPE_UAV ||
                    range.space != space || reg < range.base_register) {
                    continue;
                }
                const u64 available =
                    heap->records.size() >
                            static_cast<u64>(base) + range.table_offset
                        ? heap->records.size() - base - range.table_offset
                        : 0u;
                const u64 count = range.count == 0xFFFFFFFFu
                                      ? available
                                      : std::min<u64>(range.count, available);
                if (reg - range.base_register >= count) continue;
                const u64 at = static_cast<u64>(base) + range.table_offset +
                               (reg - range.base_register);
                if (at >= heap->records.size()) continue;
                view = record_of(*heap, at);
                root_descriptor = false;
            }
        }
        if (root_descriptor || view == nullptr ||
            view->type != DescriptorType::Uav || view->counter == 0) {
            unimplemented("ExecuteCommandLists",
                          "a UAV counter whose descriptor has no counter "
                          "resource");
            return false;
        }
        Resource* counter = f.find_serial<Resource>(
            view->counter, view->counter_serial, Kind::Resource);
        ::vitreo::graphics::BackendBuffer* buffer =
            counter != nullptr ? counter->buffer() : nullptr;
        if (buffer == nullptr || counter == nullptr) {
            unimplemented("ExecuteCommandLists",
                          "a UAV counter whose counter resource is not a "
                          "buffer");
            return false;
        }
        // The byte offset is the counter resource's placement plus
        // CounterOffsetInBytes (UINT). A sum that does not fit in 64 bits
        // must not wrap onto a low address, including 0.
        u64 byte = 0;
        if (!add_byte_offset(counter->offset, view->counter_offset, byte)) {
            unimplemented("ExecuteCommandLists",
                          "a UAV counter whose byte offset does not fit in "
                          "64 bits");
            return false;
        }
        if (!offset_fits_backend(byte)) {
            unimplemented("ExecuteCommandLists",
                          "a UAV counter whose counter resource is not a "
                          "buffer");
            return false;
        }
        buffers[k] = buffer;
        offsets[k] = byte;
    }
    return true;
}

struct SoSlotView {
    ::vitreo::graphics::BackendBuffer* data{nullptr};
    u64 data_offset{0};
    u64 size{0};
    ::vitreo::graphics::BackendBuffer* filled{nullptr};
    u64 filled_offset{0};
    bool bound{false};
};

[[nodiscard]] bool so_kernels(Frontend& f) {
    const auto build =
        [&](std::unique_ptr<::vitreo::graphics::BackendComputePipeline>& slot,
            const char* entry, u64 key) {
            if (slot && slot->valid()) return true;
            ::vitreo::graphics::BackendComputePipelineDesc desc{};
            desc.compute_entry_point = entry;
            desc.compute_shader_msl = ::vitreo::graphics::stream_out_repack_msl();
            desc.cache_key = key;
            slot = f.m_backend.create_compute_pipeline(desc);
            return slot && slot->valid();
        };
    if (!build(f.m_so_prepare, ::vitreo::graphics::kStreamOutPrepareEntryPoint,
               0xD31250B1ull) ||
        !build(f.m_so_repack, ::vitreo::graphics::kStreamOutRepackEntryPoint,
               0xD31250A2ull) ||
        !build(f.m_so_compact, ::vitreo::graphics::kStreamOutCompactEntryPoint,
               0xD31250A3ull)) {
        return false;
    }
    if (!f.m_so_stats) {
        ::vitreo::graphics::BackendBufferDesc desc{};
        desc.byte_width = ::vitreo::graphics::SO_STATS_WORDS * sizeof(u32);
        desc.shader_resource = true;
        desc.unordered_access = true;
        const std::array<u32, ::vitreo::graphics::SO_STATS_WORDS> zero{};
        f.m_so_stats = f.m_backend.create_buffer(desc, zero.data());
    }
    return f.m_so_stats && f.m_so_stats->valid();
}

[[nodiscard]] bool so_slot(Frontend& f, u32 slot, SoSlotView& out) {
    out = {};
    if (slot >= f.m_so_targets.size() || !f.m_so_targets[slot].bound) {
        return true;
    }
    const auto& target = f.m_so_targets[slot];
    ::vitreo::graphics::BackendBuffer* data = nullptr;
    ::vitreo::graphics::BackendBuffer* filled = nullptr;
    u64 data_at = 0;
    u64 filled_at = 0;
    if (!f.resolve_va(target.data_va, target.size, data, data_at) ||
        !f.resolve_va(target.filled_va, 4, filled, filled_at)) {
        return false;
    }
    // BufferLocation and BufferFilledSizeLocation are GPU virtual addresses
    // (UINT64). A backend whose offset is narrower than the byte cannot
    // name it; the stream is not recorded at a truncated offset.
    if (!offset_fits_backend(data_at) || !offset_fits_backend(filled_at)) {
        unimplemented("ExecuteCommandLists",
                      "stream output could not be recorded");
        return false;
    }
    out.bound = true;
    out.data = data;
    out.data_offset = data_at;
    out.size = target.size;
    out.filled = filled;
    out.filled_offset = filled_at;
    return true;
}

/// One stream: vitreo_so_prepare, then vitreo_so_repack. A slot this stream
/// declares with nothing bound writes nothing for the stream; the others
/// are separate calls. @p stats receives the stream's {needed, written}
/// counts (SO_STATISTICS); null adds them to scratch nobody reads.
[[nodiscard]] bool dispatch_stream(
    Frontend& f, u32 stream, u32 slot_mask,
    const std::array<u32, ::vitreo::graphics::BACKEND_MAX_STREAM_OUT_TARGETS>& strides,
    const std::vector<::vitreo::graphics::StreamOutRepackEntry>& entries,
    ::vitreo::graphics::BackendBuffer* records, u32 records_offset, u32 record_vec4s,
    ::vitreo::graphics::StreamOutIndexMode index_mode, u32 first, i32 base_vertex,
    bool strip, u32 vertices_per_primitive, u32 primitives,
    ::vitreo::graphics::BackendBuffer* count, u32 count_offset, u32 count_mode,
    u32 max_vertices, ::vitreo::graphics::BackendBuffer* indices, u32 indices_offset,
    std::vector<std::unique_ptr<::vitreo::graphics::BackendBuffer>>& kept,
    ::vitreo::graphics::BackendBuffer* stats) {
    if (!so_kernels(f)) return false;
    std::array<SoSlotView, ::vitreo::graphics::BACKEND_MAX_STREAM_OUT_TARGETS> slots{};
    bool any = false;
    bool missing = false;
    for (u32 slot = 0; slot < slots.size(); ++slot) {
        if (!so_slot(f, slot, slots[slot])) return false;
        any = any || slots[slot].bound;
        if ((slot_mask & (1u << slot)) != 0 && !slots[slot].bound) missing = true;
    }
    const bool write_nothing = !any || missing;
    const u32 mask = write_nothing ? 0u : slot_mask;

    ::vitreo::graphics::SoPrepareParams params{};
    params.primitives = primitives;
    params.count_mode = count_mode;
    params.vertices_per_primitive = vertices_per_primitive;
    params.stream = stream;
    params.slot_mask = mask;
    params.write_nothing = write_nothing ? 1u : 0u;
    params.strides = strides;
    ::vitreo::graphics::BackendBufferDesc op_desc{};
    op_desc.byte_width = ::vitreo::graphics::SO_OP_WORDS * sizeof(u32);
    op_desc.shader_resource = true;
    op_desc.unordered_access = true;
    auto op = f.m_backend.create_buffer(op_desc, nullptr);
    if (!op || !op->valid()) return false;
    ::vitreo::graphics::BackendBuffer* op_buffer = op.get();
    kept.push_back(std::move(op));

    ::vitreo::graphics::BackendDispatchCall prepare{};
    prepare.pipeline = f.m_so_prepare.get();
    prepare.group_count_x = prepare.group_count_y = prepare.group_count_z = 1;
    prepare.buffers[::vitreo::graphics::SO_PREPARE_COUNT_INDEX] =
        count != nullptr ? count : op_buffer;
    prepare.buffer_offsets[::vitreo::graphics::SO_PREPARE_COUNT_INDEX] =
        count != nullptr ? count_offset : 0u;
    for (u32 slot = 0; slot < slots.size(); ++slot) {
        ::vitreo::graphics::BackendBuffer* word = op_buffer;
        u64 word_offset = 0;
        if ((mask & (1u << slot)) != 0) {
            // SizeInBytes is a UINT64 capacity (d3d12.h). The prepare
            // constants hold that width; the filled-size word stays a UINT.
            params.sizes[slot] = slots[slot].size;
            word = slots[slot].filled;
            word_offset = slots[slot].filled_offset;
        }
        prepare.buffers[::vitreo::graphics::SO_PREPARE_FILLED_BASE + slot] = word;
        prepare.buffer_offsets[::vitreo::graphics::SO_PREPARE_FILLED_BASE + slot] =
            word_offset;
    }
    prepare.buffers[::vitreo::graphics::SO_PREPARE_OP_INDEX] = op_buffer;
    // The open SO_STATISTICS interval, or scratch nobody reads.
    prepare.buffers[::vitreo::graphics::SO_PREPARE_STATS_INDEX] =
        stats != nullptr ? stats : f.m_so_stats.get();
    prepare.constants = &params;
    prepare.constants_size = sizeof(params);
    if (!f.m_backend.dispatch(prepare)) return false;
    if (write_nothing || max_vertices == 0 || entries.empty()) return true;

    ::vitreo::graphics::StreamOutRepackDesc desc{};
    desc.index_mode = index_mode;
    desc.first = first;
    desc.base_vertex = base_vertex;
    desc.vertices_per_primitive = vertices_per_primitive;
    desc.strip = strip;
    desc.record_vec4s = record_vec4s;
    desc.entries = entries;
    desc.strides = strides;
    const auto words = ::vitreo::graphics::build_stream_out_control(desc);
    ::vitreo::graphics::BackendBufferDesc control_desc{};
    control_desc.byte_width = words.size() * sizeof(u32);
    control_desc.shader_resource = true;
    auto control = f.m_backend.create_buffer(control_desc, words.data());
    if (!control || !control->valid()) return false;
    ::vitreo::graphics::BackendBuffer* control_buffer = control.get();
    kept.push_back(std::move(control));

    ::vitreo::graphics::BackendDispatchCall call{};
    call.pipeline = f.m_so_repack.get();
    call.threads_per_group_x = ::vitreo::graphics::SO_REPACK_THREADS_PER_GROUP;
    call.group_count_x =
        (max_vertices + ::vitreo::graphics::SO_REPACK_THREADS_PER_GROUP - 1) /
        ::vitreo::graphics::SO_REPACK_THREADS_PER_GROUP;
    call.group_count_y = call.group_count_z = 1;
    call.buffers[::vitreo::graphics::SO_REPACK_CAPTURE_INDEX] = records;
    call.buffer_offsets[::vitreo::graphics::SO_REPACK_CAPTURE_INDEX] = records_offset;
    call.buffers[::vitreo::graphics::SO_REPACK_CONTROL_INDEX] = control_buffer;
    call.buffers[::vitreo::graphics::SO_REPACK_INDICES_INDEX] =
        indices != nullptr ? indices : control_buffer;
    call.buffer_offsets[::vitreo::graphics::SO_REPACK_INDICES_INDEX] =
        indices != nullptr ? indices_offset : 0u;
    call.buffers[::vitreo::graphics::SO_REPACK_OP_INDEX] = op_buffer;
    for (u32 slot = 0; slot < slots.size(); ++slot) {
        ::vitreo::graphics::BackendBuffer* target = control_buffer;
        u64 target_offset = 0;
        if ((mask & (1u << slot)) != 0) {
            target = slots[slot].data;
            // BufferLocation's byte offset is a UINT64. Narrowing it would
            // write the stream at a low address.
            target_offset = slots[slot].data_offset;
        }
        call.buffers[::vitreo::graphics::SO_REPACK_TARGET_BASE + slot] = target;
        call.buffer_offsets[::vitreo::graphics::SO_REPACK_TARGET_BASE + slot] =
            target_offset;
    }
    return f.m_backend.dispatch(call);
}

[[nodiscard]] std::vector<::vitreo::graphics::StreamOutRepackEntry> so_entries(
    const StreamOutput& so, u32 stream) {
    std::vector<::vitreo::graphics::StreamOutRepackEntry> entries;
    for (const auto& entry : so.entries) {
        if (entry.stream != stream) continue;
        ::vitreo::graphics::StreamOutRepackEntry out{};
        out.slot = entry.slot;
        out.dst_dword = entry.dst_dword;
        out.start_component = entry.start_component;
        out.component_count = entry.component_count;
        out.src_record = ::vitreo::graphics::STREAM_OUT_GAP;
        if (!entry.gap) {
            const auto found = std::find(so.registers.begin(), so.registers.end(),
                                         entry.output_register);
            if (found == so.registers.end()) continue;
            out.src_record =
                static_cast<u32>(found - so.registers.begin());
        }
        entries.push_back(out);
    }
    return entries;
}

/// Geometry-shader streams, one at a time. The expansion buffer is already
/// in D3D's emission order; vitreo_so_compact turns each stream's written
/// slots into the index list the repack walks. One stream filling up does
/// not stop the others (a separate prepare per stream).
[[nodiscard]] bool geometry_stream_out(
    Frontend& f, const PipelineState& pso, ::vitreo::graphics::BackendBuffer* expanded,
    ::vitreo::graphics::BackendBuffer* counter, u32 invocations, u32 vertices_per_invocation,
    std::vector<std::unique_ptr<::vitreo::graphics::BackendBuffer>>& kept,
    ::vitreo::graphics::BackendBuffer* stats) {
    if (!pso.stream_output.active || expanded == nullptr || counter == nullptr ||
        invocations == 0 || vertices_per_invocation == 0) {
        return true;
    }
    if (!so_kernels(f)) return false;
    const u32 output = pso.geometry.output_topology;
    const u32 vpp = output == 1u ? 1u : output == 3u ? 2u : output == 5u ? 3u : 0u;
    if (vpp == 0) {
        unimplemented("ExecuteCommandLists",
                      "stream output of this geometry-shader output topology");
        return false;
    }
    const u32 record_vec4s = static_cast<u32>(
        std::max<usize>(pso.stream_output.registers.size(), 1));
    for (u32 stream = 0; stream < D3D12_SO_STREAM_COUNT; ++stream) {
        bool declared = false;
        for (const auto& entry : pso.stream_output.entries) {
            declared = declared || entry.stream == stream;
        }
        if (!declared) continue;
        const u64 max_vertices =
            static_cast<u64>(invocations) * vertices_per_invocation;
        if (max_vertices > 0xFFFFFFFFull) return false;
        ::vitreo::graphics::BackendBufferDesc desc{};
        desc.shader_resource = true;
        desc.unordered_access = true;
        desc.byte_width =
            static_cast<usize>(std::max<u64>(max_vertices, 1) * sizeof(u32));
        auto order = f.m_backend.create_buffer(desc, nullptr);
        desc.byte_width = 16;
        auto total = f.m_backend.create_buffer(desc, nullptr);
        if (!order || !total) return false;
        ::vitreo::graphics::BackendBuffer* order_buffer = order.get();
        ::vitreo::graphics::BackendBuffer* total_buffer = total.get();
        kept.push_back(std::move(order));
        kept.push_back(std::move(total));

        ::vitreo::graphics::SoCompactParams compact{};
        compact.invocations = invocations;
        compact.capacity = vertices_per_invocation;
        compact.region_base =
            stream * invocations * vertices_per_invocation;
        ::vitreo::graphics::BackendDispatchCall call{};
        call.pipeline = f.m_so_compact.get();
        call.group_count_x = call.group_count_y = call.group_count_z = 1;
        call.threads_per_group_x = ::vitreo::graphics::SO_COMPACT_THREADS;
        call.constants = &compact;
        call.constants_size = sizeof(compact);
        call.buffers[::vitreo::graphics::SO_COMPACT_COUNT_INDEX] = total_buffer;
        call.buffers[::vitreo::graphics::SO_COMPACT_COUNTS_INDEX] = counter;
        call.buffer_offsets[::vitreo::graphics::SO_COMPACT_COUNTS_INDEX] =
            (::vitreo::graphics::kGsInvocationCountBase + stream * invocations) *
            sizeof(u32);
        call.buffers[::vitreo::graphics::SO_COMPACT_ORDER_INDEX] = order_buffer;
        call.buffers[::vitreo::graphics::SO_COMPACT_TOTAL_INDEX] = total_buffer;
        if (!f.m_backend.dispatch(call)) return false;
        if (!dispatch_stream(
                f, stream, pso.stream_output.stream_slots[stream],
                pso.stream_output.strides, so_entries(pso.stream_output, stream),
                expanded, 0, record_vec4s, ::vitreo::graphics::StreamOutIndexMode::Uint32,
                0, 0, false, vpp, 0, total_buffer, 0, 2,
                static_cast<u32>(max_vertices), order_buffer, 0, kept, stats)) {
            return false;
        }
    }
    return true;
}

/// Domain-shader stream output, the "NULL GS" of CreateGeometryShaderWithStreamOutput
/// (Learn): the domain shader's outputs are the vertices written, one per
/// tessellated point, in the tessellator's list order. The repack already
/// walks a point, line, or triangle list. Any other tessellator output stays
/// unimplemented rather than becoming a guessed vertex list.
[[nodiscard]] bool domain_stream_out(
    Frontend& f, const PipelineState& pso, u32 output_primitive,
    ::vitreo::graphics::BackendBuffer* records, u32 record_vec4s,
    ::vitreo::graphics::BackendBuffer* indices, ::vitreo::graphics::BackendBuffer* block,
    u32 max_vertices,
    std::vector<std::unique_ptr<::vitreo::graphics::BackendBuffer>>& kept,
    ::vitreo::graphics::BackendBuffer* stats) {
    if (!pso.stream_output.active) return true;
    const u32 vpp = output_primitive == 1u   ? 1u
                    : output_primitive == 2u ? 2u
                    : (output_primitive == 3u || output_primitive == 4u) ? 3u
                                                                         : 0u;
    if (vpp == 0) {
        unimplemented("ExecuteCommandLists",
                      "stream output of this tessellator output topology");
        return false;
    }
    if (records == nullptr || indices == nullptr || block == nullptr) {
        return false;
    }
    if (max_vertices == 0) return true;
    return dispatch_stream(
        f, 0, pso.stream_output.stream_slots[0], pso.stream_output.strides,
        so_entries(pso.stream_output, 0), records, 0, record_vec4s,
        ::vitreo::graphics::StreamOutIndexMode::Uint32, 0, 0, false, vpp, 0, block,
        ::vitreo::graphics::tess::TESS_BLOCK_PRIMITIVES * static_cast<u32>(sizeof(u32)),
        1, max_vertices, indices, 0, kept, stats);
}

}  // namespace

bool Replayer::bind_vertex_streams(ReplayState& st,
                                   ::vitreo::graphics::BackendDrawCall& call,
                                   bool per_instance_capture, u32 start,
                                   u32 instance, const CornerFetch* corner, bool force_pull) {
    const GraphicsState& gs = st.pso->graphics;
    const auto zeros = [&]() -> ::vitreo::graphics::BackendBuffer* {
        if (!rr.zeros) {
            ::vitreo::graphics::BackendHeapDesc desc{};
            desc.size = 64u * 1024u;
            desc.cpu_visible = true;
            desc.buffers_only = true;
            rr.zeros = f.m_backend.create_heap(desc);
        }
        return rr.zeros ? rr.zeros->buffer() : nullptr;
    };
    if (gs.vertex_pulling || corner != nullptr || force_pull) {
        // Learn (D3D12_VERTEX_BUFFER_VIEW): SizeInBytes bytes from
        // BufferLocation; the shader reads 0 past them, and an unbound slot
        // is size 0.
        std::array<u32, ::vitreo::graphics::VERTEX_PULL_TABLE_ENTRIES *
                            ::vitreo::graphics::VERTEX_PULL_TABLE_ENTRY_WORDS>
            table{};
        if (per_instance_capture) {
            // The capture draws first instance start + instance alone.
            u32* header = &table[::vitreo::graphics::VERTEX_PULL_TABLE_HEADER *
                                 ::vitreo::graphics::VERTEX_PULL_TABLE_ENTRY_WORDS];
            header[0] = 1;
            header[1] = start;
            header[2] = instance;
        }
        for (u32 slot = 0; slot < ::vitreo::graphics::VERTEX_PULL_TABLE_SLOTS; ++slot) {
            const VertexBufferView& view = st.vbs[slot];
            ::vitreo::graphics::BackendBuffer* buffer = nullptr;
            u64 offset = 0;
            if (view.va == 0 || view.size == 0 ||
                !resolve_va_range(f, st.vb_memo[slot], view.va, buffer, offset) ||
                buffer == nullptr || buffer->device_address() == 0) {
                continue;
            }
            const u64 address = buffer->device_address() + offset;
            u32* entry = &table[slot * ::vitreo::graphics::VERTEX_PULL_TABLE_ENTRY_WORDS];
            entry[0] = static_cast<u32>(address);
            entry[1] = static_cast<u32>(address >> 32);
            entry[2] = view.stride;
            entry[3] = view.size;
            call.vertex_buffers[slot] = buffer;
        }
        if (corner != nullptr) {
            if (corner->share_peers) {
                // Physical lanes may be assigned nonconsecutive vertices.
                // A token makes peer identity exact even across separate
                // draws with identical vertex and instance indices. Each
                // replay worker uploads its own table with this fresh token.
                static std::atomic<u64> next_draw_id{1};
                const u64 id = next_draw_id.fetch_add(1, std::memory_order_relaxed);
                if (id <= UINT32_MAX) {
                    table[::vitreo::graphics::VERTEX_PULL_TABLE_HEADER *
                          ::vitreo::graphics::VERTEX_PULL_TABLE_ENTRY_WORDS + 3] =
                        static_cast<u32>(id);
                }
            }
            u32* ia = &table[::vitreo::graphics::VERTEX_PULL_TABLE_INDEX_BUFFER *
                             ::vitreo::graphics::VERTEX_PULL_TABLE_ENTRY_WORDS];
            u32* draw = &table[::vitreo::graphics::VERTEX_PULL_TABLE_DRAW *
                               ::vitreo::graphics::VERTEX_PULL_TABLE_ENTRY_WORDS];
            if (corner->index_buffer != nullptr) {
                if (corner->index_buffer->device_address() == 0) return false;
                // Resident through a slot this draw leaves unbound.
                u32 free_slot = ::vitreo::graphics::BACKEND_MAX_VERTEX_BUFFERS;
                for (u32 slot = ::vitreo::graphics::BACKEND_MAX_VERTEX_BUFFERS; slot-- > 0;) {
                    if (call.vertex_buffers[slot] == nullptr) {
                        free_slot = slot;
                        break;
                    }
                }
                if (free_slot == ::vitreo::graphics::BACKEND_MAX_VERTEX_BUFFERS) {
                    return false;
                }
                call.vertex_buffers[free_slot] = corner->index_buffer;
                const u64 address =
                    corner->index_buffer->device_address() + corner->index_offset;
                ia[0] = static_cast<u32>(address);
                ia[1] = static_cast<u32>(address >> 32);
                ia[2] = corner->index_size;
                ia[3] = corner->index_bytes;
            }
            draw[0] = corner->start;
            draw[1] = corner->base_vertex;
            draw[2] = corner->triangles;
            draw[3] = corner->modulus;
        }
        ::vitreo::graphics::BackendBuffer* buffer = nullptr;
        u64 offset = 0;
        if (corner != nullptr && !corner->instance_starts.empty()) {
            const auto starts = corner->instance_starts;
            u8* mapped = nullptr;
            if (!reserve(sizeof(table) + starts.size_bytes(), buffer, offset, mapped)) return false;
            std::memcpy(mapped, table.data(), sizeof(table));
            std::memcpy(mapped + sizeof(table), starts.data(), starts.size_bytes());
        } else if (!upload(table.data(), sizeof(table), buffer, offset)) {
            return false;
        }
        call.vertex_pull_table = buffer;
        call.vertex_pull_table_offset = offset;
        call.vertex_buffer = nullptr;
        call.vertex_buffer_offset = 0;
        return true;
    }
    for (u32 stream = 0; stream < gs.stream_count; ++stream) {
        const u32 vb_slot = gs.stream_slot[stream];
        const VertexBufferView& view = st.vbs[vb_slot];
        ::vitreo::graphics::BackendBuffer* buffer = nullptr;
        u64 offset = 0;
        if (view.va == 0 || !resolve_va_range(f, st.vb_memo[vb_slot], view.va, buffer, offset)) {
            // Nothing bound: the stream reads zeros (Learn, IASetVertexBuffers).
            buffer = zeros();
            offset = 0;
        }
        call.vertex_buffers[stream] = buffer;
        call.vertex_buffer_offsets[stream] = offset;
    }
    call.vertex_buffer = call.vertex_buffers[0];
    call.vertex_buffer_offset = call.vertex_buffer_offsets[0];
    return true;
}

/// View instancing by draw-level looping (DirectX-Specs "View Instancing";
/// ViewInstancingTier 2): each enabled view is the whole draw again, with
/// that view's pipeline (its shaders see SV_ViewID == view) and its
/// D3D12_VIEW_INSTANCE_LOCATION added to the viewport and render-target
/// array indices the shaders select -- "if the result of the add is out of
/// range it clamps to 0". Views run in order, so primitive p of view v
/// reaches the rasterizer before primitive p' > p of the same view.
void Replayer::draw(ReplayState& st, bool indexed, const cmd::DrawIndexed& d,
                    const ::vitreo::graphics::BackendIndirectArgs* indirect) {
    if (::vitreo::graphics::frame_profile::enabled()) [[unlikely]] {
        ::vitreo::graphics::frame_profile::add(::vitreo::graphics::frame_profile::Counter::Draws);
    }
    PipelineState* pso = st.pso;
    if (f.m_stage_capturing && pso != nullptr) [[unlikely]] {
        const GraphicsState& g = pso->graphics;
        const RenderTargetBlend& b = g.blend[0];
        char line[400];
        std::snprintf(line, sizeof(line),
                      "exec %u pso %llx digest %llx rt%u fmt0 %u dsv %u | blend %d %u/%u op%u "
                      "a %u/%u wm %x | depth %d func %u write %u | stencil %d func %u/%u "
                      "pass %u ref %u rmask %x | cull %u topo %u | idx %u inst %u%s%s",
                      f.m_stage_executes + 1, static_cast<unsigned long long>(pso->address),
                      static_cast<unsigned long long>(pso->cache_digest), g.num_render_targets,
                      g.rtv_formats[0], g.dsv_format, b.blend_enable, b.src_blend, b.dest_blend,
                      b.blend_op, b.src_blend_alpha, b.dest_blend_alpha, b.write_mask,
                      g.depth_enable, g.depth_func, g.depth_write_mask, g.stencil_enable,
                      g.front.func, g.back.func, g.front.pass, st.stencil_ref,
                      g.stencil_read_mask, g.cull_mode, g.topology_type, d.index_count,
                      d.instance_count, indexed ? " indexed" : "",
                      st.predicated_off ? " PREDICATED-OFF" : "");
        f.m_stage_draws.emplace_back(line);
        if (f.m_stage_msl.size() < 2000 && !f.m_stage_msl.contains(pso->cache_digest)) {
            f.m_stage_msl[pso->cache_digest] =
                std::array<std::string, 3>{pso->vs->msl.str(), pso->ps->msl.str(), std::string()};
        }
        if ((b.blend_enable || f.m_stage_filter.width != 0) && st.targets.count != 0 &&
            st.targets.rtvs[0].resource != 0) {
            char label[48];
            std::snprintf(label, sizeof(label), "draw-%llx",
                          static_cast<unsigned long long>(pso->cache_digest & 0xFFFFFFFF));
            f.stage_snapshot(label, st.targets.rtvs[0].resource);
        }
    }
    // A vertex shader that writes SV_RenderTargetArrayIndex and reaches the
    // rasterizer itself (no geometry or tessellation emulation) applies
    // D3D11.3 17.18 in its epilogue: an index past the bound views' slices
    // selects slice 0 (Metal clamps to the last one). The slice count is the
    // smallest bound view's.
    // So does the pass-through vertex shader of an emulated geometry or
    // domain shader that writes it (push member 14 either way).
    const bool shader_layer =
        pso != nullptr && !pso->compute &&
        (pso->geometry.active ? pso->geometry.kernel->writes_layer
         : pso->tessellation.active ? pso->tessellation.domain_stage->writes_layer
                                    : pso->vs->writes_layer);
    u32 slices = ~0u;
    const auto view_slices = [](const Descriptor& v) {
        return v.array_size == 0xFFFFFFFFu ? 1u : std::max(1u, v.array_size);
    };
    for (u32 index = 0; index < st.targets.count && index < 8; ++index) {
        if (st.targets.rtvs[index].resource != 0) {
            slices = std::min(slices, view_slices(st.targets.rtvs[index]));
        }
    }
    if (st.targets.has_dsv) slices = std::min(slices, view_slices(st.targets.dsv));
    st.layer_limit = shader_layer && slices != ~0u ? (::vitreo::graphics::kLayerLimitKnown | slices) : 0u;
    st.layer_addend = 0;
    if (pso != nullptr && !pso->compute && pso->view_instance_count > 1 &&
        pso->vi_first != kViLoop) {
        // ViewInstancingTier 3: the stages before the first one reading
        // SV_ViewID run once; draw_lowered loops the views from there.
        st.vi_deferred = true;
        st.vi_shader_layer = shader_layer;
        draw_view(st, indexed, d, indirect);
        st.vi_deferred = false;
        st.vi_view = 0;
        return;
    }
    for_each_view(st, shader_layer,
                  [&]() { draw_view(st, indexed, d, indirect); });
}

void Replayer::for_each_view(ReplayState& st, bool shader_layer,
                             const std::function<void()>& one) {
    PipelineState* pso = st.pso;
    if (pso == nullptr || pso->compute || pso->view_instance_count == 0) {
        one();
        return;
    }
    const bool masking = (pso->view_instancing_flags &
                          D3D12_VIEW_INSTANCING_FLAG_ENABLE_VIEW_INSTANCE_MASKING) != 0;
    const std::vector<Viewport> viewports = st.viewports;
    const std::vector<Rect> scissors = st.scissors;
    const cmd::SetRenderTargets targets = st.targets;
    const u32 skip = st.statistics_skip;
    bool first = true;
    for (u32 v = 0; v < pso->view_instance_count; ++v) {
        if (masking && (st.view_mask & (1u << v)) == 0) continue;
        PipelineState* view = v == 0 ? pso : pso->views[v].get();
        if (view == nullptr) continue;
        st.vi_view = v;
        // Tier 3: the input assembler (and, in a deferred draw, every stage
        // before the loop) is counted once ("For the stages that come before
        // X, view instances do not increase those stages' pipeline
        // statistics"); the draw-level loop of a vertex shader reading
        // SV_ViewID counts its input assembly with the first view only.
        st.statistics_skip =
            skip | (first || st.vi_deferred
                        ? 0u
                        : (1u << ::vitreo::graphics::STAT_IA_VERTICES) |
                              (1u << ::vitreo::graphics::STAT_IA_PRIMITIVES));
        first = false;
        const auto [viewport_offset, slice_offset] = pso->view_locations[v];
        // Viewport (and its scissor) i of the view is the list's viewport
        // i + offset. A sum past the pipeline's 16 viewports is out of
        // range and clamps to 0; one below 16 that RSSetViewports did not
        // set is a disabled viewport (Learn, RSSetViewports: "Any viewports
        // not defined by the call are disabled"), which draws nothing --
        // measured, d3d12_a40_viewinst_probe "one viewport, location vp 1".
        if (!viewports.empty() && viewport_offset != 0) {
            std::vector<Rect> paired = scissors;
            while (!paired.empty() && paired.size() < viewports.size()) {
                paired.push_back(paired.back());
            }
            st.viewports.assign(D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE,
                                viewports[0]);
            st.scissors.assign(D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE,
                               paired.empty() ? Rect{} : paired[0]);
            for (u32 i = 0; i < D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE; ++i) {
                const u64 at = static_cast<u64>(i) + viewport_offset;
                if (at >= D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE) continue;
                if (at < viewports.size()) {
                    st.viewports[i] = viewports[static_cast<usize>(at)];
                    if (!paired.empty()) st.scissors[i] = paired[static_cast<usize>(at)];
                } else {
                    st.scissors[i] = Rect{};  // disabled: an empty scissor
                }
            }
            if (paired.empty()) st.scissors.clear();
        } else {
            st.viewports = viewports;
            st.scissors = scissors;
        }
        // Render-target array index i of the view is slice i + offset of
        // each bound view, or slice 0 when that is out of the view's range.
        st.targets = targets;
        if (shader_layer) {
            // The shader adds the location and applies the range rule.
            st.layer_addend = slice_offset;
            st.pso = view;
            one();
            continue;
        }
        const auto slice = [&](Descriptor& view_desc) {
            const u32 size = view_desc.array_size == 0xFFFFFFFFu
                                 ? 1u
                                 : std::max(1u, view_desc.array_size);
            if (slice_offset < size) {
                view_desc.first_slice += slice_offset;
                if (view_desc.array_size != 0xFFFFFFFFu) {
                    view_desc.array_size = size - slice_offset;
                }
            }
        };
        for (u32 index = 0; index < st.targets.count && index < 8; ++index) {
            slice(st.targets.rtvs[index]);
        }
        if (st.targets.has_dsv) slice(st.targets.dsv);
        st.pso = view;
        one();
    }
    st.pso = pso;
    st.viewports = viewports;
    st.scissors = scissors;
    st.targets = targets;
    st.statistics_skip = skip;
    st.vi_view = 0;
}

/// draw_view: the counts of an indirect draw a CPU-sized pass needs, read
/// from its argument buffer (false: nothing is drawn).
bool Replayer::view_read_indirect_counts(bool indexed,
                                         const ::vitreo::graphics::BackendIndirectArgs*& indirect,
                                         cmd::DrawIndexed& counts) {
    if (indirect != nullptr) {
        const usize bytes = indexed ? 20u : 16u;
        u32 words[5]{};
        const auto readable = [&]() -> bool {
            if (indirect->buffer == nullptr || !indirect->buffer->valid()) {
                return false;
            }
            const u64 width = indirect->buffer->desc().byte_width;
            const u64 at = indirect->offset;
            if (at > width || static_cast<u64>(bytes) > width - at) {
                return false;
            }
            ::vitreo::graphics::BackendBuffer* staging = nullptr;
            u64 staging_offset = 0;
            u8* host = nullptr;
            if (!reserve(bytes, staging, staging_offset, host)) return false;
            if (!f.m_backend.copy_buffer_region(
                    staging, staging_offset, indirect->buffer, at, bytes)) {
                return false;
            }
            g_replay_cpu_waits.fetch_add(1, std::memory_order_relaxed);
            ::vitreo::graphics::frame_profile::WaitScope profile_wait("replay:indirect-args-read");
            if (auto completion = replay_flush_completion(f.m_backend)) {
                if (!completion->wait()) return false;
            } else if (!replay_wait_idle(f.m_backend)) {
                return false;
            }
            std::memcpy(words, host, bytes);
            return true;
        };
        if (!readable()) {
            unimplemented("ExecuteCommandLists",
                          "an indirect draw whose argument buffer cannot "
                          "be read");
            return false;
        }
        counts.index_count = words[0];
        counts.instance_count = words[1];
        counts.start_index = words[2];
        if (indexed) {
            counts.base_vertex = static_cast<i32>(words[3]);
            counts.start_instance = words[4];
        } else {
            counts.base_vertex = 0;
            counts.start_instance = words[3];
        }
        indirect = nullptr;
    }
    return true;
}

/// draw_view: a geometry or tessellation draw with known counts sent
/// through the GPU-assembled path; true when it was drawn there.
bool Replayer::view_draw_gpu_assembled(ReplayState& st, bool indexed, PipelineState* pso,
                                       const cmd::DrawIndexed& counts,
                                       const ::vitreo::graphics::BackendIndirectArgs* indirect) {
    // An indexed geometry, tessellation or cull-distance (vertex shader
    // SV_CullDistance, pass C through the ids) draw whose index buffer the
    // CPU cannot read (a DEFAULT heap) would copy the indexes out and wait
    // for the GPU, every draw. Its counts are known here, so it takes the
    // GPU-assembled path ExecuteIndirect uses instead (assemble_on_gpu):
    // the same argument block, written to the upload ring, read by the
    // resolve kernel on the GPU timeline. VITREO_D3D12_GS_GPU_ASSEMBLY=0
    // keeps the CPU read (A/B).
    if (hoist_prepare_ == nullptr && indirect == nullptr && current_command_ != nullptr &&
        !hoisted_.empty()) {
        const auto found = hoisted_.find(current_command_);
        if (found != hoisted_.end()) {
            HoistedDraw prepared = std::move(found->second);
            hoisted_.erase(found);
            for (HoistedSlice& slice : prepared.slices) {
                hoist_consume_ = &slice;
                draw_lowered(st, indexed, slice.part, &slice.args);
            }
            hoist_consume_ = nullptr;
            return true;
        }
    }
    // A draw that prepares and records its passes now: nothing prepared is
    // waiting on the scratch, so it starts again from the beginning.
    if (hoist_prepare_ == nullptr) lowered_scratch_rewind();
    const bool gpu_assembly =
        switches::d3d12::d3d12_gs_gpu_assembly.enabled();
    if (gpu_assembly && indirect == nullptr &&
        (pso->geometry.active || pso->tessellation.active ||
         (pso->vertex_cull.active && !pso->raster.active && pso->per_vertex_msl.empty())) &&
        counts.instance_count != 0 && counts.index_count != 0) {
        // The GPU-assembled path serves every instance in one capture,
        // one expansion and one draw; the CPU path below runs those
        // passes once per instance (3N encoders for a layered volume of
        // N instances, the GS choosing SV_RenderTargetArrayIndex). It is
        // taken when the draw's own counts bound what the resolve can
        // produce, so the passes are sized exactly and nothing is
        // dropped:
        //  - non-indexed: the keys are the draw-relative vertex
        //    (SV_VertexID - StartVertexLocation, ia_resolve.hpp), so
        //    VertexCountPerInstance records and at most as many
        //    primitives an instance;
        //  - indexed, 16-bit: keyed by index value, D3D's at most 0xFFFF,
        //    so 0x10000 records an instance and no more primitives than
        //    indexes. Taken when the buffer is a DEFAULT heap (the CPU
        //    path would copy the indexes out and wait for the GPU) or the
        //    draw is instanced.
        //  - indexed, 32-bit: bounded by the bound vertex buffers (below).
        const bool index32 = indexed && st.ib.format == DXGI_FORMAT_R32_UINT;
        // An index addresses vertex index + BaseVertexLocation of the
        // per-vertex streams, so the keys an instance needs stay below the
        // largest bound per-vertex view's vertex count less
        // BaseVertexLocation. An index past every view (which D3D fetches
        // as zeros) makes the resolve refuse the draw whole
        // (IA_RESOLVED_OVERFLOW), never draw part of it. 0: no per-vertex
        // stream bounds the keys.
        const auto view_keys = [&]() -> u64 {
            u64 vertices = 0;
            for (const InputElement& element : pso->graphics.input_layout) {
                if (element.slot_class != D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA ||
                    element.input_slot >= st.vbs.size()) {
                    continue;
                }
                const VertexBufferView& view = st.vbs[element.input_slot];
                if (view.va == 0 || view.stride == 0) continue;
                vertices = std::max<u64>(vertices, view.size / view.stride);
            }
            const i64 keys = static_cast<i64>(vertices) - counts.base_vertex;
            return vertices != 0 && keys > 0 ? static_cast<u64>(keys) : 0u;
        };
        bool eligible = false;
        // The keys (vertex records) one instance can need.
        u64 instance_records = 0;
        // A list translated at Close never reads the indexes on the CPU: the
        // application may write them until it executes the list.
        const bool cpu_indexes = translation_ == nullptr;
        if (!indexed) {
            // One prepared ahead of its pass (hoist_window) with others.
            eligible = counts.instance_count > 1 ||
                       (hoist_prepare_ != nullptr && pso->geometry.active);
            instance_records = counts.index_count;
        } else if (st.ib.va != 0 && !index32) {
            //  - indexed, 16-bit: index values are at most 0xFFFF.
            u8 probe = 0;
            const bool cpu_readable = cpu_indexes && f.read_buffer_va(
                st.ib.va + static_cast<u64>(counts.start_index) * 2u, &probe, 1);
            eligible = !cpu_readable || counts.instance_count > 1;
            instance_records = 0x10000;
        } else if (st.ib.va != 0) {
            //  - indexed, 32-bit: bounded by the bound per-vertex views; a
            //    layout with no per-vertex stream has no bound: CPU path.
            u8 probe = 0;
            const bool cpu_readable = cpu_indexes && f.read_buffer_va(
                st.ib.va + static_cast<u64>(counts.start_index) * 4u, &probe, 1);
            instance_records = view_keys();
            if (instance_records != 0) {
                eligible = !cpu_readable || counts.instance_count > 1;
            }
        }
        // A patch takes its control points (lowered_input_topology checks the
        // topology is that patch list); every other bound counts an index as
        // a primitive, which strips approach.
        const u64 instance_primitives =
            pso->tessellation.active
                ? std::max<u64>(counts.index_count /
                                    std::max(pso->tessellation.input_control_points, 1u), 1u)
                : counts.index_count;
        const bool cull_only = !pso->geometry.active && !pso->tessellation.active;
        const u64 record_bytes = u64{std::max<usize>(pso->capture->capture_registers.size(), 1)} * 16u;
        if (cull_only && indexed && !index32) {
            // A cull-distance draw's 16-bit keys are also bounded by the
            // per-vertex views, as 32-bit ones are: sized for the mesh,
            // not for 65,536 vertices an instance.
            const u64 keys = view_keys();
            if (keys != 0) instance_records = std::min<u64>(keys, instance_records);
        }
        const u64 record_bound = instance_records * counts.instance_count;
        const u64 primitive_bound = instance_primitives * counts.instance_count;
        // A cull-distance draw's passes are sized from its own bounds
        // (assemble_on_gpu), limited only by the bytes one pass may take
        // (m_lowered_pass_bytes): its records, and three ids and one
        // 16-byte record a primitive. One that needs more runs as slices of
        // its instances, each a pass within that limit: the capture of a
        // slice draws first instance StartInstanceLocation + its first
        // instance, and SV_InstanceID, SV_StartInstanceLocation and pulled
        // per-instance elements take that bias back (kInstanceIdBiasOffset,
        // VERTEX_PULL_TABLE_HEADER), so every instance sees its own number.
        // Metal's own per-instance fetch steps from the first instance at
        // the step rate, which a slice matches only at rate 1: a layout
        // with another rate is not sliced. Geometry and tessellation draws
        // keep the shared capacity (their passes are larger per primitive).
        u32 slice = counts.instance_count;
        bool bounded = false;
        if (cull_only) {
            const u64 pass_bytes = std::max<u64>(
                f.m_lowered_pass_bytes, ::vitreo::graphics::CAPTURE_HEADER_BYTES + record_bytes);
            const u64 record_limit =
                (pass_bytes - ::vitreo::graphics::CAPTURE_HEADER_BYTES) / record_bytes;
            const u64 primitive_limit = pass_bytes / 16u;
            bool steps_by_one = true;
            if (!pso->graphics.vertex_pulling) {
                for (const InputElement& element : pso->graphics.input_layout) {
                    if (element.slot_class == D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA &&
                        element.step_rate != 1) {
                        steps_by_one = false;
                    }
                }
            }
            if (record_bound <= record_limit && primitive_bound <= primitive_limit) {
                bounded = true;
            } else if (steps_by_one && instance_records != 0 &&
                       instance_records <= record_limit &&
                       instance_primitives <= primitive_limit) {
                slice = static_cast<u32>(std::min<u64>(
                    {counts.instance_count, record_limit / instance_records,
                     primitive_limit / instance_primitives}));
                bounded = true;
            }
        } else {
            bounded = record_bound <= f.m_lowered_record_capacity &&
                      primitive_bound <= 0xFFFFFFFFull;
        }
        if (!eligible || !bounded || slice == 0) return false;
        // D3D12_DRAW_INDEXED_ARGUMENTS / D3D12_DRAW_ARGUMENTS of every
        // slice, reserved before any is drawn: the draw runs whole or takes
        // the CPU path below.
        const usize block_bytes = indexed ? 20u : 16u;
        const u32 slices = (counts.instance_count + slice - 1) / slice;
        std::vector<::vitreo::graphics::BackendIndirectArgs> blocks(slices);
        for (u32 n = 0; n < slices; ++n) {
            const u32 first = n * slice;
            const u32 instances = std::min(slice, counts.instance_count - first);
            u8* host = nullptr;
            ::vitreo::graphics::BackendBuffer* block = nullptr;
            u64 block_offset = 0;
            if (!reserve(block_bytes, block, block_offset, host)) return false;
            blocks[n].buffer = block;
            blocks[n].offset = block_offset;
            const u32 indexed_words[5] = {
                counts.index_count, instances, counts.start_index,
                static_cast<u32>(counts.base_vertex), counts.start_instance + first};
            const u32 draw_words[4] = {counts.index_count, instances, counts.start_index,
                                       counts.start_instance + first};
            std::memcpy(host, indexed ? static_cast<const void*>(indexed_words)
                                      : static_cast<const void*>(draw_words),
                        block_bytes);
        }
        for (u32 n = 0; n < slices; ++n) {
            const u32 first = n * slice;
            const u32 instances = std::min(slice, counts.instance_count - first);
            cmd::DrawIndexed part = counts;
            part.instance_count = instances;
            part.start_instance = counts.start_instance + first;
            lowered_primitive_bound_ = static_cast<u32>(instance_primitives * instances);
            lowered_record_bound_ = static_cast<u32>(instance_records * instances);
            lowered_sliced_ = slices > 1;
            lowered_known_ = !indexed && slices == 1 && pso->geometry.active &&
                             !pso->tessellation.active && !pipeline_statistics_open(st);
            lowered_instance_start_ = counts.start_instance;
            lowered_instance_bias_ = first;
            draw_lowered(st, indexed, part, &blocks[n]);
        }
        if (hoist_prepare_ != nullptr) {
            hoist_prepare_->complete = hoist_prepare_->slices.size() == slices;
        }
        lowered_primitive_bound_ = 0;
        lowered_record_bound_ = 0;
        lowered_sliced_ = false;
        lowered_known_ = false;
        lowered_instance_start_ = 0;
        lowered_instance_bias_ = 0;
        return true;
    }
    return false;
}

u32 Replayer::cull_in_draw_vertices(const ReplayState& st) const {
    const PipelineState* pso = st.pso;
    if (pso == nullptr || pso->compute || !pso->vertex_cull.active ||
        pso->vertex_cull.corner_refused || pso->raster.active ||
        !pso->per_vertex_msl.empty() || pso->geometry.active ||
        pso->tessellation.active || pso->stream_output.active ||
        pso->view_instance_count > 1 || pipeline_statistics_open(st) || !cull_in_draw_) {
        return 0;
    }
    switch (st.topology) {
    case D3D_PRIMITIVE_TOPOLOGY_POINTLIST: return 1;
    case D3D_PRIMITIVE_TOPOLOGY_LINELIST: return 2;
    case D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST: return 3;
    default: return 0;  // strips (cuts, alternating order) and adjacency
    }
}

namespace {

/// The geometry kernel writes through a view the draw binds (a UAV, or the
/// counter of one). Its own output buffers are not declared in the shader.
bool geometry_writes_memory(const PipelineState& pso) {
    return pso.geometry.kernel->declared.any_uav;
}

}  // namespace

bool Replayer::lowered_hoistable(const ReplayState& st, bool indexed) {
    // What view_draw_gpu_assembled takes for one of these draws, reached
    // by draw() -> draw_view with nothing recorded before it: one view, no
    // statistics query to count it, no stage dump watching it.
    const PipelineState* pso = st.pso;
    if (cull_in_draw_vertices(st) != 0) return false;  // nothing to prepare
    if (pso == nullptr || pso->compute ||
        !(pso->vertex_cull.active || pso->tessellation.active || pso->geometry.active) ||
        pso->raster.active || !pso->per_vertex_msl.empty() ||
        (pso->geometry.active && (pso->tessellation.active || geometry_writes_memory(*pso))) ||
        pso->stream_output.active || pso->view_instance_count > 1 ||
        !st.roots[0] || st.predicated_off || f.m_stage_capturing ||
        pipeline_statistics_open(st) ||
        !switches::d3d12::d3d12_gs_gpu_assembly.enabled()) {
        return false;
    }
    if (indexed && st.ib.va == 0) return false;
    switch (st.topology) {
    case D3D_PRIMITIVE_TOPOLOGY_LINELIST_ADJ:
    case D3D_PRIMITIVE_TOPOLOGY_LINESTRIP_ADJ:
    case D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST_ADJ:
    case D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ:
        return false;
    default:
        return true;
    }
}

namespace {

/// A draw writes memory a later draw's vertex inputs could read only
/// through a UAV (u#) one of its shaders declares, or stream output. DXIL is
/// lowered to SM 5.1 first, so every shader has its declarations.
bool draw_writes_memory(const PipelineState* pso) {
    if (pso == nullptr) return true;
    if (pso->stream_output.active) return true;
    for (const CompiledShader* shader :
         {&*pso->vs, &*pso->ps, &*pso->tessellation.hull, &*pso->tessellation.domain_stage}) {
        if (shader->declared.any_uav) return true;
    }
    return pso->geometry.active && geometry_writes_memory(*pso);
}

/// A new BackendDispatchCall::independent_group. Unlike the last one of any
/// list recorded before.
u32 next_independent_group() {
    static std::atomic<u32> last{0};
    u32 group = 0;
    while (group == 0) group = last.fetch_add(1, std::memory_order_relaxed) + 1u;
    return group;
}

/// Scratch the prepared draws of one window may hold at once.
constexpr u64 kHoistWindowBytes = u64{256} << 20;

/// What lowered_tessellate allocates for a direct tessellated draw's patches.
u64 tessellation_bytes(const PipelineState& pso, const cmd::DrawIndexed& counts) {
    const auto& program = pso.tessellation;
    const ::vitreo::graphics::tess::TessPatchBound bound{program.patch_points,
                                                         program.patch_indices};
    const u64 patches = u64{counts.index_count / std::max(program.input_control_points, 1u)} *
                        counts.instance_count;
    const u64 point = 16u + std::max<usize>(program.domain_records.size(), 1) * 16u;
    return patches * (u64{bound.points} * point + u64{bound.indices} * 8u +
                      (u64{program.output_control_points} * program.cp_record_vec4s +
                       program.pc_record_vec4s) * 16u);
}

}  // namespace

bool Replayer::instance_cull_eligible(const ReplayState& st,
                                      const cmd::DrawIndexed& counts) const {
    return counts.instance_count != 0 && counts.instance_count <= 65'536 &&
           counts.index_count >= 1536 && !st.predicated_off && st.roots[0] &&
           !st.occlusion && !f.m_stage_capturing && cull_in_draw_vertices(st) == 3 &&
           st.pso->vertex_cull.instance_invariant.load(std::memory_order_relaxed) &&
           !switches::d3d12::use_cull_index(true);
}

usize Replayer::prepare_instance_cull_window(const CommandStore& commands, usize first,
                                            const ReplayState& st) {
    // RT and depth writes are ordered by the passes and the guest's
    // barriers. Any command that can alter vertex inputs ends the window.
    // Use the same hazard rule as lowered cull capture. All consumers keep
    // the original draw order and a distinct scratch slice.
    ReplayState sim = st;
    std::vector<usize> eligible;
    constexpr u64 max_scratch_bytes = u64{32} << 20u;
    u64 scratch_bytes = 0;
    usize end = first;
    const auto arguments = [](const Command& command) -> std::optional<cmd::DrawIndexed> {
        if (const auto* indexed = std::get_if<cmd::DrawIndexed>(&command)) return *indexed;
        if (const auto* draw = std::get_if<cmd::Draw>(&command)) {
            return cmd::DrawIndexed{draw->vertex_count, draw->instance_count,
                                   draw->start_vertex, 0, draw->start_instance};
        }
        return std::nullopt;
    };
    const auto finish_producers = [&] {
        if (instance_cull_indirect_pending_) {
            // Indirect arguments must exist before the Metal pass begins.
            // Runtime scratch is tracked and explicitly bound in both passes.
            f.m_backend.attachment_barrier();
            instance_cull_indirect_pending_ = false;
            instance_cull_barrier_pending_ = false;
        } else if (!prepared_instance_culls_.empty()) {
            instance_cull_barrier_pending_ = true;
        }
        current_command_ = &commands[first];
    };
    if (switches::d3d12::d3d12_indirect_instance_cull.enabled() &&
        switches::d3d12::d3d12_batch_indirect_instance_cull.enabled() && !draw_writes_memory(st.pso)) {
        const auto* initial = std::get_if<cmd::DrawIndexed>(&commands[first]);
        if (initial && initial->instance_count <= 2u && instance_cull_eligible(st, *initial)) {
            std::vector<u32> starts;
            constexpr usize kMaxRows = 4096;
            for (usize next = first; next < commands.size() && starts.size() < kMaxRows; ++next) {
                const auto* draw = std::get_if<cmd::DrawIndexed>(&commands[next]);
                if (!draw || draw->index_count != initial->index_count ||
                    draw->instance_count != initial->instance_count ||
                    draw->start_index != initial->start_index || draw->base_vertex != initial->base_vertex ||
                    static_cast<u64>(draw->start_instance) + draw->instance_count > (u64{1} << 32)) {
                    break;
                }
                starts.push_back(draw->start_instance);
            }
            if (starts.size() >= 2) {
                const InstanceCullArgsBatch batch{commands, first, starts};
                instance_cull_args_batch_ = &batch;
                preparing_instance_cull_ = true;
                current_command_ = &commands[first];
                draw_view(sim, true, *initial, nullptr);
                preparing_instance_cull_ = false;
                instance_cull_args_batch_ = nullptr;
                if (instance_cull_indirect_pending_) {
                    finish_producers();
                    return first + starts.size();
                }
                sim = st;
            }
        }
    }
    for (; end < commands.size(); ++end) {
        const Command& command = commands[end];
        if (apply_state(command, sim) || std::holds_alternative<cmd::Event>(command)) continue;
        const auto counts = arguments(command);
        if (!counts || draw_writes_memory(sim.pso)) break;
        if (!instance_cull_eligible(sim, *counts)) continue;
        const u64 bytes = (static_cast<u64>(counts->instance_count) * sizeof(u32) + 255u) & ~u64{255};
        if (scratch_bytes + bytes > max_scratch_bytes) break;
        scratch_bytes += bytes;
        eligible.push_back(end);
    }
    if (eligible.size() < 2) return end;

    sim = st;
    usize next = 0;
    preparing_instance_cull_ = true;
    for (usize index = first; next < eligible.size(); ++index) {
        const Command& command = commands[index];
        if (apply_state(command, sim) || index != eligible[next]) continue;
        current_command_ = &command;
        draw_view(sim, std::holds_alternative<cmd::DrawIndexed>(command),
                  *arguments(command), nullptr);
        ++next;
    }
    preparing_instance_cull_ = false;
    finish_producers();
    return end;
}

void Replayer::hoist_window(const CommandStore& commands, usize first,
                            const ReplayState& st) {
    // The commands from `first` on are applied to a copy of the state, and
    // every hoistable draw among them has its resolve and capture recorded
    // now, before the render pass the draws share opens (a geometry or
    // tessellated one its expansion too).
    // That is the same work in an earlier place, so it reads the same
    // inputs only while nothing between here and the draw can write them:
    // the run ends at the first command that is not a state change or a
    // draw (copies, dispatches, clears, barriers, queries, predication,
    // bundles, ClearState and SetStreamOutput among them) and at a draw
    // that writes memory (draw_writes_memory). Render-target writes are
    // not inputs: a vertex shader reading a target needs a barrier first.
    // Every earlier prepared draw has recorded its pass C: the scratch they
    // used is free for this window (Frontend::lowered_scratch_rewind).
    lowered_scratch_rewind();
    ReplayState sim = st;
    u64 bytes = 0;
    std::vector<std::pair<const Command*, ReplayState>> expanded;
    hoist_replications_.clear();
    const u32 resolves = next_independent_group();
    for (usize index = first; index < commands.size(); ++index) {
        const Command& command = commands[index];
        if (apply_state(command, sim)) continue;
        if (std::holds_alternative<cmd::Event>(command)) continue;
        const auto* draw_args = std::get_if<cmd::Draw>(&command);
        const auto* indexed_args = std::get_if<cmd::DrawIndexed>(&command);
        if (draw_args == nullptr && indexed_args == nullptr) break;
        const bool indexed = indexed_args != nullptr;
        if (!hoisted_.contains(&command) && lowered_hoistable(sim, indexed)) {
            if (bytes >= kHoistWindowBytes) break;
            const cmd::DrawIndexed counts =
                indexed ? *indexed_args
                        : cmd::DrawIndexed{draw_args->vertex_count, draw_args->instance_count,
                                           draw_args->start_vertex, 0,
                                           draw_args->start_instance};
            const u64 expansion =
                sim.pso->tessellation.active ? tessellation_bytes(*sim.pso, counts) : 0;
            if (bytes != 0 && bytes + expansion > kHoistWindowBytes) break;
            HoistedDraw prepared;
            hoist_prepare_ = &prepared;
            independent_group_ = resolves;
            const usize replications = hoist_replications_.size();
            current_command_ = &command;
            const bool taken = view_draw_gpu_assembled(sim, indexed, sim.pso, counts, nullptr);
            hoist_prepare_ = nullptr;
            independent_group_ = 0;
            if (!taken || !prepared.complete) hoist_replications_.resize(replications);
            if (taken && prepared.complete) {
                bytes += prepared.bytes + expansion;
                hoisted_.emplace(&command, std::move(prepared));
                if (sim.pso->tessellation.active || sim.pso->geometry.active) {
                    expanded.emplace_back(&command, sim);
                }
            }
            // Otherwise the draw takes its own path when it runs.
            if (draw_writes_memory(sim.pso)) break;
            continue;
        }
        if (draw_writes_memory(sim.pso)) break;
    }
    if (!expanded.empty()) hoist_expansions(expanded);
    current_command_ = &commands[first];
}

/// draw_view: vertex-shader stream output of @p draw.
bool Replayer::view_stream_vertex_output(ReplayState& st, bool indexed, PipelineState* pso,
                                         const cmd::DrawIndexed& draw) {
    // Vertex-shader stream output is stream 0. The capture draw writes
    // every output register; vitreo_so_prepare / vitreo_so_repack then
    // append whole primitives and advance BufferFilledSize.
    const StreamOutput& so = pso->stream_output;
    u32 vpp = 0;
    bool strip = false;
    switch (st.topology) {
    case D3D_PRIMITIVE_TOPOLOGY_POINTLIST: vpp = 1; break;
    case D3D_PRIMITIVE_TOPOLOGY_LINELIST: vpp = 2; break;
    case D3D_PRIMITIVE_TOPOLOGY_LINESTRIP:
        vpp = 2;
        strip = true;
        break;
    case D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST: vpp = 3; break;
    case D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP:
        vpp = 3;
        strip = true;
        break;
    default:
        unimplemented("ExecuteCommandLists",
                      "stream output of an adjacency or patch topology");
        return false;
    }
    if (draw.instance_count == 0 || draw.index_count == 0) return true;
    std::vector<u32> indices;
    std::vector<u32> assembled;
    ::vitreo::graphics::IndexCut cut{};
    if (!indexed) {
        indices.resize(draw.index_count);
        for (u32 i = 0; i < draw.index_count; ++i) {
            indices[i] = draw.start_index + i;
        }
    } else {
        if (st.ib.va == 0) {
            d3d12_dropped("indexed stream output with no index buffer");
            return false;
        }
        const bool index32 = st.ib.format == DXGI_FORMAT_R32_UINT;
        const u32 element = index32 ? 4u : 2u;
        const u64 bytes = static_cast<u64>(draw.index_count) * element;
        const u64 start = static_cast<u64>(draw.start_index) * element;
        std::vector<u8> raw(static_cast<usize>(bytes));
        bool got = f.read_buffer_va(st.ib.va + start, raw.data(), raw.size());
        if (!got) {
            ::vitreo::graphics::BackendBuffer* source = nullptr;
            u64 source_offset = 0;
            ::vitreo::graphics::BackendBuffer* staging = nullptr;
            u64 staging_offset = 0;
            u8* host = nullptr;
            got = f.resolve_va(st.ib.va + start, bytes, source, source_offset) &&
                  bytes <= 0xFFFFFFFFull &&
                  reserve(static_cast<usize>(bytes), staging, staging_offset,
                          host) &&
                  f.m_backend.copy_buffer_region(staging, staging_offset,
                                                 source, source_offset,
                                                 bytes);
            if (got) {
                g_replay_cpu_waits.fetch_add(1, std::memory_order_relaxed);
                ::vitreo::graphics::frame_profile::WaitScope profile_wait("replay:stream-out-index-read");
                if (auto completion = replay_flush_completion(f.m_backend)) {
                    got = completion->wait();
                } else {
                    got = replay_wait_idle(f.m_backend);
                }
            }
            if (got && host != nullptr) std::memcpy(raw.data(), host, raw.size());
        }
        if (!got) {
            unimplemented("ExecuteCommandLists",
                          "a stream-output draw whose index buffer is not "
                          "readable");
            return false;
        }
        indices.resize(draw.index_count);
        if (index32) {
            std::memcpy(indices.data(), raw.data(), raw.size());
        } else {
            for (u32 i = 0; i < draw.index_count; ++i) {
                indices[i] = raw[i * 2u] |
                             (static_cast<u32>(raw[i * 2u + 1u]) << 8);
            }
        }
        cut = strip_cut_of(pso->graphics);
        assembled = ::vitreo::graphics::assemble_primitive_vertices(
            indices, cut.active, cut.value, draw.base_vertex, vpp,
            strip ? ::vitreo::graphics::PrimitiveAssembly::Strip
                  : ::vitreo::graphics::PrimitiveAssembly::List);
    }
    u32 primitives = indexed
                         ? static_cast<u32>(assembled.size() / vpp)
                         : ::vitreo::graphics::stream_out_primitive_count(
                               vpp, strip, draw.index_count);
    u64 max_vertex = 0;
    if (!indexed) {
        max_vertex = static_cast<u64>(draw.start_index) + draw.index_count - 1u;
    } else if (!assembled.empty()) {
        for (const u32 id : assembled) {
            max_vertex = std::max(max_vertex, static_cast<u64>(id));
        }
    }
    const u32 record_vec4s =
        static_cast<u32>(std::max<usize>(so.registers.size(), 1));
    const u64 record_bytes = (max_vertex + 1u) * record_vec4s * 16u;
    constexpr u64 kMaxBytes = 256ull << 20;
    if (record_bytes == 0 ||
        record_bytes * draw.instance_count > kMaxBytes) {
        unimplemented("ExecuteCommandLists",
                      "a stream-output capture that exceeds the size limit");
        return false;
    }
    std::vector<std::unique_ptr<::vitreo::graphics::BackendBuffer>> kept;
    const auto make = [&](u64 bytes, const void* data,
                          bool as_index) -> ::vitreo::graphics::BackendBuffer* {
        ::vitreo::graphics::BackendBufferDesc desc{};
        desc.byte_width = static_cast<usize>(std::max<u64>(bytes, 16u));
        desc.shader_resource = true;
        desc.unordered_access = true;
        desc.index_buffer = as_index;
        auto created = f.m_backend.create_buffer(desc, data);
        if (!created || !created->valid()) return nullptr;
        kept.push_back(std::move(created));
        return kept.back().get();
    };
    std::vector<u32> capture_indices;
    ::vitreo::graphics::BackendBuffer* capture_ib = nullptr;
    ::vitreo::graphics::BackendBuffer* assembled_ids = nullptr;
    if (indexed) {
        for (const u32 index : indices) {
            if (!(cut.active && index == cut.value)) {
                capture_indices.push_back(index);
            }
        }
        if (capture_indices.empty()) return true;
        capture_ib = make(capture_indices.size() * sizeof(u32),
                          capture_indices.data(), true);
        assembled_ids =
            make(std::max<usize>(assembled.size(), 1) * sizeof(u32),
                 assembled.empty() ? nullptr : assembled.data(), false);
        if (capture_ib == nullptr || assembled_ids == nullptr) return false;
    }
    ::vitreo::graphics::BackendBuffer* records =
        make(record_bytes * draw.instance_count, nullptr, false);
    ::vitreo::graphics::BackendTexture2D* target = f.capture_target();
    const GraphicsState& state = pso->graphics;
    std::array<u32, ::vitreo::graphics::BACKEND_MAX_VERTEX_BUFFERS> strides{};
    for (u32 stream = 0; stream < state.stream_count; ++stream) {
        strides[stream] = st.vbs[state.stream_slot[stream]].stride;
    }
    ::vitreo::graphics::BackendPipeline* capture = f.capture_variant(*pso, strides);
    if (records == nullptr || target == nullptr || capture == nullptr) {
        unimplemented("ExecuteCommandLists",
                      "the vertex shader cannot be captured for stream "
                      "output");
        return false;
    }
    const auto entries = so_entries(so, 0);
    for (u32 instance = 0; instance < draw.instance_count; ++instance) {
        ::vitreo::graphics::BackendDrawCall capture_draw{};
        capture_draw.binds_samplers = capture_draw.binds_textures = false;  // they are in the tables
        capture_draw.pipeline = capture;
        capture_draw.topology = ::vitreo::graphics::BackendPrimitiveTopology::PointList;
        capture_draw.vertex_capture_buffer = records;
        capture_draw.vertex_capture_buffer_offset = record_bytes * instance;
        if (!bind_vertex_streams(st, capture_draw, true, draw.start_instance,
                                 instance)) {
            return false;
        }
        if (indexed) {
            capture_draw.index_buffer = capture_ib;
            capture_draw.index_32bit = true;
            capture_draw.index_count =
                static_cast<u32>(capture_indices.size());
            capture_draw.base_vertex = draw.base_vertex;
        } else {
            capture_draw.vertex_count = draw.index_count;
            capture_draw.first_vertex = draw.start_index;
        }
        capture_draw.instance_count = 1;
        capture_draw.first_instance = draw.start_instance + instance;
        std::vector<u32> vertex_push;
        if (uses_lowered_tables(pso->vs)) {
            if (!bind_stage(st, STAGE_VERTEX, pso->vs,
                            capture_draw.vertex_descriptor_tables,
                            vertex_push)) {
                return false;
            }
        } else if (!bind_flat_constants(
                       st, D3D12_SHADER_VISIBILITY_VERTEX, pso->vs,
                       capture_draw.vertex_constant_buffers,
                       capture_draw.vertex_constant_buffer_offsets,
                       vertex_push)) {
            return false;
        }
        // The capture draws instance `instance` alone (first instance start +
        // instance): SV_InstanceID adds it back (kInstanceIdBiasOffset), and
        // SV_StartInstanceLocation subtracts it from the base instance.
        if (vertex_push.size() * 4 < ::vitreo::graphics::kPushBlockBytes) {
            vertex_push.resize(::vitreo::graphics::kPushBlockBytes / 4, 0u);
        }
        vertex_push[::vitreo::graphics::kInstanceIdBiasOffset / 4] = instance;
        capture_draw.vertex_constants = vertex_push.data();
        capture_draw.vertex_constants_size = vertex_push.size() * sizeof(u32);
        ::vitreo::graphics::BackendRenderPassDesc pass{};
        pass.color_targets[0] = target;
        pass.preserve_color_contents = true;
        auto render_pass = f.m_backend.create_render_pass_standalone(pass);
        if (!render_pass || !render_pass->valid() ||
            !render_pass->draw(capture_draw) || !render_pass->end()) {
            unimplemented("ExecuteCommandLists",
                          "the stream-output capture was not submitted");
            return false;
        }
        if (!dispatch_stream(
                f, 0, so.stream_slots[0], so.strides, entries, records,
                static_cast<u32>(record_bytes * instance), record_vec4s,
                indexed ? ::vitreo::graphics::StreamOutIndexMode::Uint32
                        : ::vitreo::graphics::StreamOutIndexMode::None,
                indexed ? 0u : draw.start_index, 0, indexed ? false : strip,
                vpp, primitives, nullptr, 0, 0, primitives * vpp,
                assembled_ids, 0, kept, so_statistics_record(st))) {
            unimplemented("ExecuteCommandLists",
                          "stream output could not be recorded");
            return false;
        }
    }
    return true;
}

/// draw_view: a flat-bound stage's constant buffers published as its
/// CBV table.
bool Replayer::view_publish_flat_cbv(
    u32 stage, const CompiledShader& shader,
    std::array<const ::vitreo::graphics::BackendBuffer*,
               ::vitreo::graphics::BACKEND_MAX_CONSTANT_BUFFER_SLOTS>& buffers,
    std::array<u64, ::vitreo::graphics::BACKEND_MAX_CONSTANT_BUFFER_SLOTS>& offsets,
    std::array<const ::vitreo::graphics::BackendDescriptorTable*,
               ::vitreo::graphics::BACKEND_MAX_DESCRIPTOR_SETS>& tables,
    std::vector<u32>& push) {
    if (shader.table_mode) return true;
    const u32 slots = std::min(shader.registers.cbv_slots,
                               ::vitreo::graphics::BACKEND_MAX_CONSTANT_BUFFER_SLOTS);
    if (slots == 0) return true;
    // table() lives in the bindings file with internal linkage.
    auto& entry = rr.tables[stage][SET_CBV];
    if (!entry || entry->slot_count() < slots) {
        ::vitreo::graphics::BackendDescriptorTableDesc desc{};
        desc.slot_count = std::max(slots, entry ? entry->slot_count() : 0u);
        desc.slot_class = ::vitreo::graphics::BackendDescriptorClass::Buffer;
        entry = f.m_backend.create_descriptor_table(desc);
    }
    ::vitreo::graphics::BackendDescriptorTable* cbv = entry.get();
    if (cbv == nullptr) return false;
    cbv->set_capture_reach(slots);
    for (u32 slot = 0; slot < slots; ++slot) {
        const ::vitreo::graphics::BackendBuffer* buffer = buffers[slot];
        const u64 offset = offsets[slot];
        if (buffer == nullptr) {
            cbv->clear_slot(slot);
            continue;
        }
        if (!cbv->set_buffer(slot, buffer, offset)) {
            // Learn: D3D12_GPU_VIRTUAL_ADDRESS is a UINT64. An offset
            // the argument buffer cannot name is not truncated.
            unimplemented("ExecuteCommandLists",
                          "a buffer view more than 4 GiB into its heap");
            cbv->clear_slot(slot);
            if (slot < ::vitreo::graphics::kConstantBufferLimitSlots &&
                ::vitreo::graphics::kConstantBufferLimitOffset / 4 + slot <
                    push.size()) {
                push[::vitreo::graphics::kConstantBufferLimitOffset / 4 + slot] =
                    ::vitreo::graphics::kConstantBufferLimitKnown;
            }
        }
    }
    tables[SET_CBV] = cbv;
    buffers.fill(nullptr);
    offsets.fill(0);
    return true;
}

void Replayer::draw_view(ReplayState& st, bool indexed, const cmd::DrawIndexed& d,
                         const ::vitreo::graphics::BackendIndirectArgs* indirect) {
    PipelineState* pso = st.pso;
    if (pso == nullptr || pso->compute) {
        d3d12_dropped("draw without a graphics pipeline state: skipped");
        return;
    }
    // Stream output and a lowered geometry or tessellation stage both need
    // the draw's counts on the CPU. A bare ExecuteIndirect leaves them in
    // the argument buffer; the same ordered copy and wait the rest of
    // replay uses makes them visible. A buffer that cannot be read stays
    // unimplemented: the counts are not invented.
    cmd::DrawIndexed counts = d;
    if (indirect != nullptr &&
        (pso->geometry.active || pso->tessellation.active)) {
        // GPU-sourced counts through a lowered stage: assembled on the GPU
        // timeline (assemble_on_gpu); nothing is read back. A raster-
        // emulated geometry or domain output runs pass C there too.
        if (!st.roots[0]) {
            d3d12_dropped("draw without a graphics root signature: skipped");
            return;
        }
        draw_lowered(st, indexed, d, indirect);
        return;
    }
    // Stream output alone, and raster emulation of the vertex shader's own
    // triangles (pass C is sized by a CPU primitive count), read the counts.
    // An adjacency topology with no geometry or tessellation stage draws
    // through the vertex capture (Frontend::ensure_vertex_replay).
    const bool adjacency = !pso->geometry.active && !pso->tessellation.active &&
                           (st.topology == D3D_PRIMITIVE_TOPOLOGY_LINELIST_ADJ ||
                            st.topology == D3D_PRIMITIVE_TOPOLOGY_LINESTRIP_ADJ ||
                            st.topology == D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST_ADJ ||
                            st.topology == D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ);
    if (adjacency && !pso->stream_output.active && !pso->raster.active &&
        f.ensure_vertex_replay(*pso) != S_OK) {
        unimplemented("ExecuteCommandLists",
                      "an adjacency topology with no geometry shader whose vertex shader "
                      "cannot be captured");
        return;
    }
    if (indirect != nullptr &&
        (pso->stream_output.active || pso->raster.active ||
         pso->vertex_cull.active || !pso->per_vertex_msl.empty() || adjacency)) {
        if (!view_read_indirect_counts(indexed, indirect, counts)) return;
    }
    // Raster emulation or GetAttributeAtVertex over the vertex shader's own
    // primitives: drawn by draw_lowered after any vertex-shader stream
    // output below.
    // A cull-distance vertex shader over a list culls in the draw itself
    // (cull_in_draw_vertices): no capture, no pass C.
    u32 corner = adjacency ? 0u : cull_in_draw_vertices(st);
    const bool vertex_lowered =
        !pso->geometry.active && !pso->tessellation.active &&
        (pso->raster.active || !pso->per_vertex_msl.empty() || adjacency ||
         (pso->vertex_cull.active && corner == 0));
    if (pso->geometry.active || pso->tessellation.active ||
        (vertex_lowered && !pso->stream_output.active)) {
        if (!st.roots[0]) {
            d3d12_dropped("draw without a graphics root signature: skipped");
            return;
        }
        if (view_draw_gpu_assembled(st, indexed, pso, counts, indirect)) return;
        draw_lowered(st, indexed, counts);
        return;
    }
    // The input assembler's primitives reach the clipper unless stream
    // output rasterizes no stream or D3D11.3 15.2 disables rasterization.
    const bool rasterized =
        !(pso->stream_output.active &&
          pso->stream_output.rasterized_stream != 0) &&
        !rasterization_disabled(st);
    if (pso->stream_output.active) {
        if (!st.roots[0]) {
            d3d12_dropped("draw without a graphics root signature: skipped");
            return;
        }
        if (!view_stream_vertex_output(st, indexed, pso, counts)) return;
        // RasterizedStream 0 is the vertex shader's only stream.
        // D3D12_SO_NO_RASTERIZED_STREAM and any other index do not rasterize.
        if (pso->stream_output.rasterized_stream != 0) {
            StatisticsDraw unrasterized{};
            count_draw(st, indexed, counts, nullptr, false, unrasterized);
            return;
        }
        if (vertex_lowered) {
            draw_lowered(st, indexed, counts);
            return;
        }
    }
    ::vitreo::graphics::BackendPrimitiveTopology topology{};
    if (!topology_of(st.topology, topology)) {
        unimplemented("ExecuteCommandLists",
                      "an undefined, adjacency or patch topology");
        return;
    }
    if (!st.roots[0]) {
        d3d12_dropped("draw without a graphics root signature: skipped");
        return;
    }
    const GraphicsState& gs = pso->graphics;
    std::array<u32, ::vitreo::graphics::BACKEND_MAX_VERTEX_BUFFERS> strides{};
    for (u32 stream = 0; stream < gs.stream_count; ++stream) {
        strides[stream] = st.vbs[gs.stream_slot[stream]].stride;
    }
    // A PIPELINE_STATISTICS query open: the variant whose vertex shader
    // captures its outputs and whose pixel shader counts its invocations,
    // both into this interval's buffers.
    const std::shared_ptr<::vitreo::graphics::BackendBuffer> statistics =
        statistics_record(st);
    ::vitreo::graphics::BackendPipeline* pipeline = nullptr;
    ::vitreo::graphics::BackendPipeline* instance_producer = nullptr;
    ::vitreo::graphics::BackendBuffer* instance_flags = nullptr;
    u64 instance_flags_offset = 0;
    bool produce_indirect = false;
    bool consume_indirect = false;
    bool native_instance_cull = false;
    u32 padded_corners = 0;
    constexpr u32 kIndexedArgsBytes = 5u * sizeof(u32);
    std::span<const u32> starts;
    ::vitreo::graphics::BackendBuffer* native_index_buffer = nullptr;
    u64 native_index_offset = 0;
    const bool native_index16 = st.ib.format == DXGI_FORMAT_R16_UINT && counts.base_vertex >= 0;
    const bool native_index32 = st.ib.format == DXGI_FORMAT_R32_UINT &&
        counts.base_vertex >= 0 && counts.index_count % 3u == 0;
    // What the vertex program of `pipeline` reads through a record.
    const VertexRecord* record = nullptr;
    // The pipeline that pipeline_variant forms with the vertex program this
    // draw can run. @p reads becomes what that program reads through a record.
    const auto plain_pipeline = [&](const VertexRecord*& reads) {
        ::vitreo::graphics::BackendPipeline* const made =
            pipeline_variant_memo(f, st, *pso, strides, statistics != nullptr);
        if (made == nullptr) return made;
        PipelineState* const program = vertex_program(
            st, *pso,
            pso->converted_vs_msl.empty() ? pso->vs->vertex_record : pso->converted_vs_record, reads);
        if (program == pso) return made;
        return program == nullptr
                   ? nullptr
                   : pipeline_variant_memo(f, st, *program, strides, statistics != nullptr);
    };
    const auto resolve_native_indices = [&] {
        const u32 width = native_index32 ? 4u : 2u;
        const u64 bytes = (static_cast<u64>(counts.start_index) + counts.index_count) * width;
        return bytes <= st.ib.size &&
            f.resolve_va(st.ib.va, bytes, native_index_buffer, native_index_offset) &&
            (native_index_offset & (width - 1u)) == 0u;
    };
    if (preparing_instance_cull_) {
        if (switches::d3d12::d3d12_indirect_instance_cull.enabled() &&
            indexed && indirect == nullptr && !statistics && !draw_writes_memory(pso) &&
            counts.instance_count <= 2u && counts.index_count % 3u == 0u &&
            static_cast<u64>(counts.start_instance) + counts.instance_count <= (u64{1} << 32) &&
            (native_index16 || (native_index32 && switches::d3d12::d3d12_native_instance_cull_r32.enabled())) &&
            !strip_cut_of(gs).active && resolve_native_indices()) {
            std::tie(instance_producer, pipeline) = f.instance_cull_variants(*pso, true);
            produce_indirect = instance_producer != nullptr;
        }
        if (produce_indirect) {
            starts = instance_cull_args_batch_ != nullptr
                ? instance_cull_args_batch_->starts
                : std::span<const u32>(&counts.start_instance, 1);
        } else {
            if (instance_cull_args_batch_ != nullptr) return;
            if (!switches::d3d12::d3d12_instance_prepass.enabled()) return;
            std::tie(instance_producer, pipeline) = f.instance_cull_variants(*pso);
        }
        const u64 bytes = produce_indirect ? starts.size() * kIndexedArgsBytes
                                           : counts.instance_count * sizeof(u32);
        if (instance_producer == nullptr ||
            !cull_index_scratch(bytes, instance_flags, instance_flags_offset)) return;
    } else if (const auto prepared = prepared_instance_culls_.find(current_command_);
               prepared != prepared_instance_culls_.end()) {
        pipeline = prepared->second.pipeline;
        instance_flags = prepared->second.flags;
        instance_flags_offset = prepared->second.offset;
        if (prepared->second.index_buffer != nullptr) {
            native_index_buffer = prepared->second.index_buffer;
            native_index_offset = prepared->second.index_offset;
            consume_indirect = true;
            native_instance_cull = true;
            corner = 0;
        }
    }
    // Triangle lists have no native restart. The native base addition and
    // the robust corner pull both produce a 32-bit vertex ID.
    if (pipeline == nullptr && corner == 3 && indexed && indirect == nullptr && counts.instance_count != 0 &&
        switches::d3d12::use_native_instance_cull() &&
        (native_index16 || (native_index32 && switches::d3d12::d3d12_native_instance_cull_r32.enabled())) &&
        pso->vertex_cull.instance_invariant.load(std::memory_order_relaxed) &&
        !strip_cut_of(gs).active && !switches::d3d12::use_cull_index(true) &&
        !f.m_stage_capturing) {
        // Native indexed fetching must stay within this view. Vertex inputs
        // are still pulled so each uses the original view's own bounds.
        if (resolve_native_indices()) {
            pipeline = f.native_instance_cull_variant(*pso);
            if (pipeline != nullptr) {
                PipelineState* const program = vertex_program(
                    st, *pso, pso->vertex_cull.native_instance_record, record);
                if (program != pso) {
                    pipeline = program != nullptr ? f.native_instance_cull_variant(*program) : nullptr;
                }
            }
            if (pipeline != nullptr) {
                native_instance_cull = true;
                corner = 0;
            }
        }
    }
    bool share_peers = false;
    if (pipeline == nullptr && corner == 3 && !f.m_stage_capturing &&
        f.caps().simd_width == 32 &&
        !switches::d3d12::use_cull_index(counts.instance_count > 1) &&
        switches::d3d12::use_cull_peers(counts.index_count, indexed && indirect == nullptr)) {
        if (indirect == nullptr && counts.instance_count > 0 &&
            switches::d3d12::d3d12_vertex_cull_pad_peers.enabled()) {
            const u32 padded = ::vitreo::graphics::padded_cull_corner_count(counts.index_count);
            if (padded != 0) {
                pipeline = f.corner_variant(*pso, corner, true, true);
                if (pipeline != nullptr) padded_corners = padded;
            }
        }
        if (pipeline == nullptr) pipeline = f.corner_variant(*pso, corner, true);
        share_peers = pipeline != nullptr && (padded_corners != 0 ||
            !pso->vertex_cull.instance_invariant.load(std::memory_order_relaxed));
    }
    if (pipeline == nullptr) {
        pipeline = corner != 0 ? f.corner_variant(*pso, corner, false) : plain_pipeline(record);
    }
    // A one-instance triangle list: an index pass culls its triangles and
    // the pipeline's ordinary indexed draw shades each vertex once
    // (DxbcTranslationOptions::vertex_cull_index_pass), instead of every
    // corner shading its vertex.
    ::vitreo::graphics::BackendPipeline* index_pipeline = nullptr;
    ::vitreo::graphics::BackendPipeline* indexed_pipeline = nullptr;
    const VertexRecord* indexed_record = nullptr;
    // An instanced list: the index pass culls each instance's triangles and
    // writes instance * M + index; the decode draw, one instance drawn over
    // those indexes, takes the instance and the index apart again
    // (DxbcTranslationOptions::vertex_cull_decode_draw). M covers every
    // index that fetches a vertex in bounds of each per-vertex element
    // (D3D11.3 8.12: an element read past its buffer is 0), plus one that
    // stands for every index past them.
    ::vitreo::graphics::BackendPipeline* decode_pipeline = nullptr;
    u32 cull_modulus = 0;
    if (pipeline != nullptr && corner == 3 && counts.instance_count > 1 &&
        switches::d3d12::use_cull_index(true)) {
        const u64 first = indexed ? static_cast<u64>(static_cast<i64>(counts.base_vertex))
                                  : counts.start_index;
        u64 count = 0;
        bool any_vertex_element = false;
        bool bounded = true;
        for (const InputElement& element : pso->graphics.input_layout) {
            if (element.slot_class != D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA) continue;
            if (element.input_slot >= st.vbs.size()) {
                bounded = false;
                break;
            }
            any_vertex_element = true;
            const VertexBufferView& view = st.vbs[element.input_slot];
            const u64 bytes = d3d11::vertex_format_stride_from_dxgi(element.format);
            if (view.stride == 0) {
                bounded = false;  // every index reads the same element
                break;
            }
            if (view.size >= element.aligned_offset + bytes) {
                count = std::max<u64>(
                    count, (view.size - element.aligned_offset - bytes) / view.stride + 1u);
            }
        }
        // 16-bit indexes need no bound: every index less its base is below
        // 65,536 (a shader that fetches its vertices itself by SV_VertexID,
        // with no per-vertex element, reads the index as it is).
        const bool short_indexes = indexed && st.ib.format == DXGI_FORMAT_R16_UINT;
        u64 modulus = bounded && any_vertex_element && count > first ? count - first + 1u : 0u;
        if (short_indexes) modulus = modulus != 0 ? std::min<u64>(modulus, 0x10000u) : 0x10000u;
        if (short_indexes) bounded = any_vertex_element = true;
        if (bounded && any_vertex_element && modulus != 0 &&
            modulus * counts.instance_count < 0xFFFFFFFFull) {
            cull_modulus = static_cast<u32>(modulus);
            index_pipeline = f.cull_index_variant(*pso);
            if (index_pipeline != nullptr) decode_pipeline = f.cull_decode_variant(*pso);
            if (decode_pipeline == nullptr) index_pipeline = nullptr;
        }
        if (index_pipeline == nullptr && ::vitreo::graphics::frame_profile::enabled()) [[unlikely]] {
            ::vitreo::graphics::frame_profile::note_internal(
                !bounded || !any_vertex_element ? "cull-index-skip:instanced-unbounded"
                : modulus == 0                  ? "cull-index-skip:instanced-empty"
                                                : "cull-index-skip:instanced-refused");
        }
    }
    if (pipeline != nullptr && corner == 3 && counts.instance_count == 1 &&
        switches::d3d12::use_cull_index(false) &&
        (!pso->vertex_cull.instance_invariant.load(std::memory_order_relaxed) ||
         switches::d3d12::d3d12_cull_index.c_str() != nullptr)) {
        index_pipeline = f.cull_index_variant(*pso);
        if (index_pipeline != nullptr) {
            indexed_pipeline = plain_pipeline(indexed_record);
        }
        if (indexed_pipeline == nullptr) index_pipeline = nullptr;
    }
    // The list, its indexes and its inputs, which a per-corner draw's
    // vertex shader fetches itself (CornerFetch).
    CornerFetch corner_fetch{};
    if (pipeline != nullptr && corner != 0) {
        corner_fetch.start = counts.start_index;
        corner_fetch.share_peers = share_peers;
        if (produce_indirect) {
            corner_fetch.triangles = counts.index_count;
            corner_fetch.modulus = counts.instance_count;
            corner_fetch.instance_starts = starts;
        }
        if (indexed) {
            ::vitreo::graphics::BackendBuffer* buffer = nullptr;
            u64 offset = 0;
            if (st.ib.va == 0 || !resolve_va_range(f, st.ib_memo, st.ib.va, buffer, offset)) {
                d3d12_dropped("indexed draw with no index buffer: skipped");
                return;
            }
            corner_fetch.index_buffer = buffer;
            corner_fetch.index_offset = offset;
            corner_fetch.index_size = st.ib.size;
            corner_fetch.index_bytes = st.ib.format == DXGI_FORMAT_R32_UINT ? 4u : 2u;
            corner_fetch.base_vertex = static_cast<u32>(counts.base_vertex);
        }
    }
    ::vitreo::graphics::BackendDrawCall call{};
    call.binds_samplers = call.binds_textures = false;  // they are in the tables
    if (pipeline != nullptr) {
        call.pipeline = pipeline;
        call.topology = topology;
        call.vertex_buffer_strides = strides;  // a dynamic-stride pipeline's
        // The capture of a statistics query pulls through the table.
        const bool pulls_by_record =
            record != nullptr && !record->streams.empty() && statistics == nullptr;
        if (!pulls_by_record &&
            !bind_vertex_streams(st, call, consume_indirect, counts.start_instance, 0,
                                 corner != 0 ? &corner_fetch : nullptr,
                                 native_instance_cull)) {
            if (preparing_instance_cull_) return;
            if (corner == 0) {
                d3d12_dropped("draw: the vertex-pull table could not be uploaded");
                return;
            }
            pipeline = nullptr;  // no free slot for the index buffer
        }
    }
    if (pipeline == nullptr) {
        if (corner == 0) return;
        // The per-corner variant was refused: the capture + pass C path.
        if (view_draw_gpu_assembled(st, indexed, pso, counts, indirect)) return;
        draw_lowered(st, indexed, counts);
        return;
    }
    if (corner != 0) {
        // Drawn non-indexed over the list's vertices; the shader reads the
        // indexes (VERTEX_PULL_TABLE_INDEX_BUFFER).
        call.vertex_count = padded_corners != 0 ? padded_corners : counts.index_count;
        call.first_vertex = 0;
        if (!preparing_instance_cull_) f.m_cull_in_draw_draws.fetch_add(1, std::memory_order_relaxed);
        if (!preparing_instance_cull_ && ::vitreo::graphics::frame_profile::enabled()) [[unlikely]] {
            ::vitreo::graphics::frame_profile::note_internal("cull-in-draw");
            if (padded_corners != 0) {
                ::vitreo::graphics::frame_profile::note_internal("cull-in-draw-padded-peers");
            }
        }
    } else if (indexed) {
        ::vitreo::graphics::BackendBuffer* buffer = native_index_buffer;
        u64 offset = native_index_offset;
        if (!native_instance_cull &&
            (st.ib.va == 0 || !resolve_va_range(f, st.ib_memo, st.ib.va, buffer, offset))) {
            d3d12_dropped("indexed draw with no index buffer: skipped");
            return;
        }
        call.index_buffer = buffer;
        call.index_32bit = st.ib.format == DXGI_FORMAT_R32_UINT;
        // A direct draw folds StartIndexLocation into the buffer offset (the
        // backend's first_vertex is not an index start); an indirect one
        // must not, its argument block carries it (as D3D11's draw does).
        const u64 start =
            indirect != nullptr
                ? 0u
                : static_cast<u64>(counts.start_index) *
                      (call.index_32bit ? 4u : 2u);
        // StartIndexLocation is folded into the byte offset. The sum is a
        // UINT64 GPU virtual address difference; wrapping it would read the
        // wrong indexes, including index 0.
        u64 combined = 0;
        if (!add_byte_offset(offset, start, combined)) {
            unimplemented("ExecuteCommandLists",
                          "a buffer view whose byte offset does not fit in "
                          "64 bits");
            return;
        }
        call.index_buffer_offset = combined;
        call.index_count = counts.index_count;
        call.base_vertex = counts.base_vertex;
        call.first_vertex = 0;
    } else {
        call.vertex_count = counts.index_count;
        call.first_vertex = counts.start_index;
    }
    call.instance_count = counts.instance_count;
    call.first_instance = counts.start_instance;
    if (indirect != nullptr && corner == 0) {
        call.indirect = *indirect;
    } else if (call.instance_count == 0 ||
               (indexed && corner == 0 ? call.index_count == 0
                                       : call.vertex_count == 0)) {
        return;  // an empty draw draws nothing
    }
    std::vector<std::unique_ptr<::vitreo::graphics::BackendBuffer>> cut_kept;
    if (indexed && corner == 0 &&
        !apply_strip_cut(st, counts, indirect, call, cut_kept)) {
        return;
    }

    struct PushBlocks {
        std::array<std::vector<u32>, 2>& kept;
        std::array<std::vector<u32>, 2> blocks{std::move(kept)};
        ~PushBlocks() { kept = std::move(blocks); }
    } push_blocks{m_draw_push};
    std::vector<u32>& vs_push = push_blocks.blocks[0];
    std::vector<u32>& ps_push = push_blocks.blocks[1];
    vs_push.clear();
    ps_push.clear();
    const bool reuse_draw_payloads = switches::d3d12::d3d12_reuse_graphics_cbv_payloads.enabled() &&
        indirect == nullptr && !statistics && pso->view_instance_count <= 1 &&
        !parallel_ && !f.m_stage_capturing && current_command_ != nullptr &&
        (std::holds_alternative<cmd::Draw>(*current_command_) ||
         std::holds_alternative<cmd::DrawIndexed>(*current_command_));
    if (::vitreo::graphics::frame_profile::enabled()) [[unlikely]] {
        note_stage_path(pso->vs);
        if (!preparing_instance_cull_) note_stage_path(pso->ps);
    }
    // The bindings say all that the draw reaches, unless its vertex shader
    // writes or another draw prepares what it reads. A cull index pass does,
    // but the draw comes right after it, behind a barrier between the two.
    const bool reach_known = !f.m_stage_capturing && !statistics && !preparing_instance_cull_ &&
        instance_flags == nullptr &&
        !pso->vs->declared.any_uav && !pso->vs->heap_window.writes;
    const std::shared_ptr<::vitreo::graphics::GpuAccess> access =
        reach_known ? pass_access(st) : nullptr;
    const NoteReach reach(*this, access, reach_known ? st.pass_memo.unread_targets : nullptr);
    if (reach_known) reach_input(st, indexed, indirect != nullptr);
    const bool vs_bound =
        uses_lowered_tables(pso->vs)
            ? bind_stage(st, STAGE_VERTEX, pso->vs, call.vertex_descriptor_tables,
                         vs_push, nullptr, reuse_draw_payloads)
            : bind_flat_constants(st, D3D12_SHADER_VISIBILITY_VERTEX, pso->vs,
                                  call.vertex_constant_buffers,
                                  call.vertex_constant_buffer_offsets, vs_push);
    const bool ps_bound =
        preparing_instance_cull_ || !pso->ps->present ||
        (uses_lowered_tables(pso->ps)
             ? bind_stage(st, STAGE_PIXEL, pso->ps, call.fragment_descriptor_tables,
                          ps_push, nullptr, reuse_draw_payloads)
             : bind_flat_constants(st, D3D12_SHADER_VISIBILITY_PIXEL, pso->ps,
                                   call.fragment_constant_buffers,
                                   call.fragment_constant_buffer_offsets, ps_push));
    if (!vs_bound || !ps_bound ||
        (record != nullptr && !bind_vertex_record(st, call, *record))) {
        d3d12_dropped("draw: bindings could not be resolved: skipped");
        return;
    }
    // A D3D12 stage is compiled as an argument buffer even for one b#
    // register (buffer index 2 holds `constant T* cb0`, not the bytes).
    // The flat arrays name the buffer and its UINT64 byte offset; the
    // table's set_buffer stores gpuAddress + that offset, which is what
    // the shader loads. A raw setFragmentBuffer at the same index is the
    // wrong shape, so those slots stay empty once the table is published.
    if (!uses_lowered_tables(pso->vs) &&
        !view_publish_flat_cbv(STAGE_VERTEX, pso->vs, call.vertex_constant_buffers,
                               call.vertex_constant_buffer_offsets,
                               call.vertex_descriptor_tables, vs_push)) {
        d3d12_dropped("draw: the vertex constant-buffer table was not bound");
        return;
    }
    if (pso->ps->present && !uses_lowered_tables(pso->ps) &&
        !view_publish_flat_cbv(STAGE_PIXEL, pso->ps, call.fragment_constant_buffers,
                               call.fragment_constant_buffer_offsets,
                               call.fragment_descriptor_tables, ps_push)) {
        d3d12_dropped("draw: the pixel constant-buffer table was not bound");
        return;
    }
    if (vs_push.size() >= ::vitreo::graphics::kPushBlockBytes / 4) {
        vs_push[::vitreo::graphics::kLayerStateOffset / 4] = st.layer_limit;
        vs_push[::vitreo::graphics::kLayerStateOffset / 4 + 1] = st.layer_addend;
    }
    call.vertex_constants = vs_push.data();
    call.vertex_constants_size = vs_push.size() * 4;
    call.fragment_constants = ps_push.data();
    call.fragment_constants_size = ps_push.size() * 4;
    StatisticsDraw plan{};
    if (statistics) {
        count_draw(st, indexed, counts, indirect, rasterized, plan);
        if (!f.m_stats_null_capture) {
            ::vitreo::graphics::BackendBufferDesc desc{};
            desc.byte_width = ::vitreo::graphics::CAPTURE_HEADER_BYTES;
            desc.shader_resource = true;
            desc.unordered_access = true;
            const std::array<u32, 4> zero{};
            f.m_stats_null_capture = f.m_backend.create_buffer(desc, zero.data());
        }
        call.vertex_capture_buffer =
            plan.capture ? plan.capture.get() : f.m_stats_null_capture.get();
        call.vertex_capture_buffer_offset = 0;
        call.fragment_statistics_buffer = statistics.get();
        if (pso->ps->present && rasterized && !pso->statistics_pixels) {
            statistics_unmeasured(st, 1u << ::vitreo::graphics::STAT_PS_INVOCATIONS,
                                  "PSInvocations of a pixel shader the "
                                  "counting translation cannot express");
        }
    }
    if (instance_producer != nullptr) {
        call.pipeline = instance_producer;
        call.topology = ::vitreo::graphics::BackendPrimitiveTopology::PointList;
        call.vertex_count = 1;
        if (produce_indirect) {
            call.vertex_count = static_cast<u32>(starts.size());
            call.instance_count = 1;
            call.first_instance = 0;
        }
        call.vertex_capture_buffer = instance_flags;
        call.vertex_capture_buffer_offset = instance_flags_offset;
        call.fragment_constants = nullptr;
        call.fragment_constants_size = 0;
        if (submit_draw(st, call)) {
            const auto add_prepared = [&](const Command* command, u64 offset) {
                prepared_instance_culls_.emplace(command, PreparedInstanceCull{
                    pipeline, instance_flags, offset,
                    produce_indirect ? native_index_buffer : nullptr, native_index_offset});
                if (::vitreo::graphics::frame_profile::enabled()) {
                    ::vitreo::graphics::frame_profile::note_internal(produce_indirect
                        ? "cull-instance-args" : "cull-instance-prepass");
                }
            };
            if (instance_cull_args_batch_ != nullptr) {
                const InstanceCullArgsBatch& batch = *instance_cull_args_batch_;
                for (usize row = 0; row < batch.starts.size(); ++row) {
                    add_prepared(&batch.commands[batch.first + row], instance_flags_offset);
                    instance_flags_offset += kIndexedArgsBytes;
                }
                if (::vitreo::graphics::frame_profile::enabled()) {
                    ::vitreo::graphics::frame_profile::note_internal("cull-instance-args-batch");
                }
            } else {
                add_prepared(current_command_, instance_flags_offset);
            }
            instance_cull_indirect_pending_ |= produce_indirect;
        }
        return;
    }
    if (consume_indirect) {
        call.indirect = {instance_flags, instance_flags_offset};
        call.indirect_index_span_proven = true;
        if (submit_draw(st, call) && ::vitreo::graphics::frame_profile::enabled()) {
            ::vitreo::graphics::frame_profile::note_internal("cull-instance-survivor");
        }
        return;
    }
    if (instance_flags != nullptr) {
        call.vertex_capture_buffer = instance_flags;
        call.vertex_capture_buffer_offset = instance_flags_offset;
        call.barrier_before_vertex = instance_cull_barrier_pending_;
        if (submit_draw(st, call)) {
            if (::vitreo::graphics::frame_profile::enabled()) {
                ::vitreo::graphics::frame_profile::note_internal("cull-instance-consume");
                if (instance_cull_barrier_pending_) {
                    ::vitreo::graphics::frame_profile::note_internal("cull-instance-barrier");
                }
            }
            instance_cull_barrier_pending_ = false;
        }
        return;
    }
    if (index_pipeline != nullptr && decode_pipeline != nullptr) {
        const u32 triangles = counts.index_count / 3u;
        const u64 indexes = static_cast<u64>(triangles) * 3u * counts.instance_count;
        ::vitreo::graphics::BackendBuffer* scratch = nullptr;
        u64 scratch_offset = 0;
        if (triangles != 0 && indexes <= 0xFFFFFFFFull &&
            cull_index_scratch(indexes * 4u, scratch, scratch_offset)) {
            // The index pass: one vertex invocation per triangle of every
            // instance, nothing rasterized.
            CornerFetch instanced = corner_fetch;
            instanced.share_peers = false;
            instanced.triangles = triangles;
            instanced.modulus = cull_modulus;
            ::vitreo::graphics::BackendDrawCall pass = call;
            pass.vertex_pull_table = nullptr;
            pass.vertex_pull_table_offset = 0;
            pass.vertex_buffers = {};
            pass.vertex_buffer_offsets = {};
            pass.vertex_buffer = nullptr;
            pass.vertex_buffer_offset = 0;
            if (!bind_vertex_streams(st, pass, false, 0, 0, &instanced)) return;
            pass.pipeline = index_pipeline;
            pass.topology = ::vitreo::graphics::BackendPrimitiveTopology::PointList;
            pass.vertex_count = triangles;
            pass.first_vertex = 0;
            pass.vertex_capture_buffer = scratch;
            pass.vertex_capture_buffer_offset = scratch_offset;
            if (!submit_draw(st, pass, access)) return;
            // The draw: one instance, the encoded indexes, the same table.
            ::vitreo::graphics::BackendDrawCall decoded = pass;
            decoded.pipeline = decode_pipeline;
            decoded.topology = call.topology;
            decoded.vertex_capture_buffer = nullptr;
            decoded.vertex_capture_buffer_offset = 0;
            decoded.index_buffer = scratch;
            decoded.index_32bit = true;
            decoded.index_buffer_offset = scratch_offset;
            decoded.index_count = static_cast<u32>(indexes);
            decoded.base_vertex = 0;
            decoded.vertex_count = 0;
            decoded.first_vertex = 0;
            decoded.instance_count = 1;
            decoded.barrier_before_vertex = true;
            if (submit_draw(st, decoded, access)) {
                f.m_cull_index_draws.fetch_add(1, std::memory_order_relaxed);
                if (::vitreo::graphics::frame_profile::enabled()) [[unlikely]] {
                    ::vitreo::graphics::frame_profile::note_internal("cull-index-instanced");
                }
            }
            return;
        }
    }
    if (index_pipeline != nullptr && decode_pipeline == nullptr) {
        const u32 triangles = counts.index_count / 3u;
        ::vitreo::graphics::BackendBuffer* scratch = nullptr;
        u64 scratch_offset = 0;
        if (triangles != 0 &&
            cull_index_scratch(static_cast<u64>(triangles) * 12u, scratch, scratch_offset)) {
            // The index pass: one vertex invocation per triangle, nothing
            // rasterized, the indexes written to the capture binding.
            ::vitreo::graphics::BackendDrawCall pass = call;
            pass.pipeline = index_pipeline;
            pass.topology = ::vitreo::graphics::BackendPrimitiveTopology::PointList;
            pass.vertex_count = triangles;
            pass.first_vertex = 0;
            pass.vertex_capture_buffer = scratch;
            pass.vertex_capture_buffer_offset = scratch_offset;
            if (!submit_draw(st, pass, access)) return;
            // The draw: the list's own vertex streams, the indexes written.
            ::vitreo::graphics::BackendDrawCall indexed_call = call;
            indexed_call.pipeline = indexed_pipeline;
            indexed_call.vertex_pull_table = nullptr;
            indexed_call.vertex_pull_table_offset = 0;
            indexed_call.vertex_buffers = {};
            indexed_call.vertex_buffer_offsets = {};
            indexed_call.vertex_buffer = nullptr;
            indexed_call.vertex_buffer_offset = 0;
            if (!bind_vertex_streams(st, indexed_call, false, 0, 0, nullptr) ||
                (indexed_record != nullptr &&
                 !bind_vertex_record(st, indexed_call, *indexed_record))) {
                d3d12_dropped("draw: the vertex streams could not be bound: skipped");
                return;
            }
            indexed_call.index_buffer = scratch;
            indexed_call.index_32bit = true;
            indexed_call.index_buffer_offset = scratch_offset;
            indexed_call.index_count = triangles * 3u;
            indexed_call.base_vertex = indexed ? counts.base_vertex : 0;
            indexed_call.vertex_count = 0;
            indexed_call.first_vertex = 0;
            indexed_call.barrier_before_vertex = true;
            if (submit_draw(st, indexed_call, access)) {
                f.m_cull_index_draws.fetch_add(1, std::memory_order_relaxed);
                if (::vitreo::graphics::frame_profile::enabled()) [[unlikely]] {
                    ::vitreo::graphics::frame_profile::note_internal("cull-index");
                }
            }
            return;
        }
    }
    if (submit_draw(st, call, access)) finish_statistics_draw(plan);
}

bool Replayer::cull_index_scratch(u64 bytes, ::vitreo::graphics::BackendBuffer*& buffer,
                                  u64& offset) {
    constexpr u64 kChunkBytes = u64{8} << 20;
    constexpr u64 kFirstCloseChunkBytes = u64{256} << 10;
    constexpr u64 kAlign = 256;
    const u64 generation = this->generation();
    if (generation == 0 || bytes == 0) return false;
    bytes = (bytes + kAlign - 1) & ~(kAlign - 1);
    auto& current = rr.cull_index_current;
    const u64 current_size = current.heap ? current.heap->size() : 0;
    if (!current.heap || current.used + bytes > current_size) {
        if (current.heap) {
            current.retire_generation = generation;
            rr.cull_index_retired.push_back(std::move(current));
            current = {};
        }
        for (auto it = rr.cull_index_retired.begin(); it != rr.cull_index_retired.end(); ++it) {
            if (it->heap->size() >= bytes &&
                f.m_backend.generation_complete(it->retire_generation)) {
                current = std::move(*it);
                current.used = 0;
                rr.cull_index_retired.erase(it);
                break;
            }
        }
        u64 size = std::max(kChunkBytes, (bytes + 0xFFFFFu) & ~u64{0xFFFFF});
        if (!current.heap && translation_ != nullptr) {
            // Closed lists hold theirs from Close until the GPU has run them,
            // and a program closes hundreds ahead: each has what it needs.
            size = std::max(std::clamp(current_size * 2u, kFirstCloseChunkBytes, kChunkBytes),
                            std::bit_ceil(bytes));
            auto& pool = *translation_->pool;
            current = pool.take_chunk(f.m_backend, pool.scratch, size);
        }
        if (!current.heap) {
            ::vitreo::graphics::BackendHeapDesc desc{};
            desc.size = size;
            desc.cpu_visible = false;
            desc.buffers_only = true;
            current.heap = f.m_backend.create_heap(desc);
            if (!current.heap || current.heap->buffer() == nullptr) {
                current = {};
                return false;
            }
        }
    }
    buffer = current.heap->buffer();
    offset = current.used;
    current.used += bytes;
    // A chunk this draw wrote is reused only after its generation.
    current.retire_generation = generation;
    return true;
}

/// View instancing applies to a mesh pipeline as to any other (DirectX-
/// Specs "View Instancing": SV_ViewID is an input of the amplification and
/// mesh shaders): each enabled view dispatches again with its pipeline,
/// whose shaders were translated with that SV_ViewID, and its location.
/// The mesh stage does not apply the render-target array index rule
/// itself, so the views are re-sliced (shader_layer false).
void Replayer::dispatch_mesh(ReplayState& st, const cmd::DispatchMesh& d,
                             const ::vitreo::graphics::BackendIndirectArgs* indirect) {
    st.layer_limit = 0;
    st.layer_addend = 0;
    const PipelineState* pso = st.pso;
    if (pso != nullptr && !pso->compute && pso->mesh.active && pso->view_instance_count > 1 &&
        (pso->vi_first == kViMeshRaster || (pso->vi_first == kViMesh && pso->mesh.as->present))) {
        // ViewInstancingTier 3: the amplification shader (and a mesh shader
        // not reading SV_ViewID) runs once.
        if (pso->mesh.ms_layout->device_staging || pso->mesh.ms_layout->raster_capture) {
            // The view-instancing records hold threadgroup-staged outputs;
            // a device-staged or raster-captured mesh stage has neither.
            unimplemented("ExecuteCommandLists",
                          "view instancing (tier 3) of a mesh pipeline staged in "
                          "device memory or drawn through raster emulation");
            return;
        }
        st.vi_deferred = true;
        dispatch_mesh_views(st, d, indirect);
        st.vi_deferred = false;
        st.vi_view = 0;
        return;
    }
    for_each_view(st, false, [&]() { dispatch_mesh_view(st, d, indirect); });
}

void Replayer::dispatch_mesh_view(ReplayState& st, const cmd::DispatchMesh& d,
                                  const ::vitreo::graphics::BackendIndirectArgs* indirect) {
    PipelineState* pso = st.pso;
    if (pso == nullptr || pso->compute || !pso->mesh.active ||
        !pso->mesh.pipeline) {
        d3d12_dropped("DispatchMesh without a mesh pipeline state: skipped");
        return;
    }
    if (!st.roots[0]) {
        d3d12_dropped("DispatchMesh without a graphics root signature: skipped");
        return;
    }
    const bool capture = pso->mesh.ms_layout->raster_capture;
    const bool staged = pso->mesh.ms_layout->device_staging;
    if (indirect != nullptr && (capture || (staged && pso->mesh.as->present))) {
        // Sized by the grid on the CPU (a raster capture's records, an
        // amplified staging scratch of kMeshSlotsPerObjectGroup slots per
        // object group): the counts are read with the ordered copy and wait
        // the vertex route's raster emulation uses.
        u32 words[3]{};
        if (!read_indirect_words(*indirect, words, sizeof(words))) {
            unimplemented("ExecuteCommandLists",
                          "an indirect DispatchMesh whose argument buffer cannot be read");
            return;
        }
        // DirectX-Specs "Mesh Shader": each count below 64k, product at
        // most 2^22.
        const u64 product = u64{words[0]} * words[1] * words[2];
        if (words[0] >= 65536u || words[1] >= 65536u || words[2] >= 65536u ||
            product > (1ull << 22)) {
            d3d12_dropped("indirect DispatchMesh past the ThreadGroupCount limits: skipped");
            return;
        }
        dispatch_mesh_view(st, cmd::DispatchMesh{words[0], words[1], words[2]}, nullptr);
        return;
    }
    // A zero ThreadGroupCount launches nothing.
    if (indirect == nullptr && (d.x == 0 || d.y == 0 || d.z == 0)) return;
    ::vitreo::graphics::BackendDrawCall call{};
    call.binds_samplers = call.binds_textures = false;  // they are in the tables
    ::vitreo::graphics::BackendMeshDraw mesh{};
    call.mesh = &mesh;
    call.pipeline = pso->mesh.pipeline.get();
    const std::shared_ptr<::vitreo::graphics::BackendBuffer> mesh_record =
        mesh_statistics(st, call.pipeline);
    mesh.statistics = mesh_record.get();
    std::shared_ptr<::vitreo::graphics::BackendBuffer> pixel_record;
    // A raster capture draws no pixel: pass C counts PSInvocations.
    if (mesh_record && pso->ps->present && !capture) {
        pixel_record = statistics_record(st);
        call.fragment_statistics_buffer = pixel_record.get();
    }
    const ::vitreo::graphics::DxbcMeshState& ms = pso->mesh.ms_layout->state;
    const ::vitreo::graphics::DxbcMeshState& as = pso->mesh.as_layout->state;
    for (u32 k = 0; k < 3; ++k) {
        mesh.mesh_threads[k] = ms.threads[k];
        if (pso->mesh.as->present) mesh.object_threads[k] = as.threads[k];
    }
    if (indirect != nullptr) {
        mesh.indirect = indirect->buffer;
        mesh.indirect_offset = indirect->offset;
    } else {
        mesh.grid = {d.x, d.y, d.z};
    }
    // Device staging (MeshStageLayout::device_staging): every threadgroup
    // the grid launches has a slot of the scratch (an amplified one, a
    // slot among its object group's kMeshSlotsPerObjectGroup). A grid
    // whose slots exceed kScratchBytes draws in chunks, boxes of the grid
    // whose origin is added to SV_GroupID, each ordered after the last.
    std::unique_ptr<::vitreo::graphics::BackendBuffer> scratch;
    std::vector<std::pair<std::array<u32, 3>, std::array<u32, 3>>> chunks;  // origin, size
    if (staged && indirect == nullptr) {
        constexpr u64 kScratchBytes = 64ull << 20;
        const u64 slot_bytes = u64{pso->mesh.ms_layout->device_staging_words()} * 4u;
        const u64 unit = slot_bytes * (pso->mesh.as->present ? ::vitreo::graphics::kMeshSlotsPerObjectGroup : 1u);
        const u64 per_chunk = std::max<u64>(1, kScratchBytes / unit);
        const u32 g[3] = {d.x, d.y, d.z};
        std::array<u32, 3> box{d.x, d.y, d.z};
        // Whole z-slabs, else rows of one slab, else runs of one row.
        if (u64{d.x} * d.y > per_chunk) {
            box[2] = 1;
            if (d.x > per_chunk) {
                box[1] = 1;
                box[0] = static_cast<u32>(per_chunk);
            } else {
                box[1] = static_cast<u32>(per_chunk / d.x);
            }
        } else {
            box[2] = static_cast<u32>(std::min<u64>(d.z, per_chunk / (u64{d.x} * d.y)));
        }
        for (u32 z = 0; z < g[2]; z += box[2]) {
            for (u32 y = 0; y < g[1]; y += box[1]) {
                for (u32 x = 0; x < g[0]; x += box[0]) {
                    chunks.push_back({{x, y, z},
                                      {std::min(box[0], g[0] - x), std::min(box[1], g[1] - y),
                                       std::min(box[2], g[2] - z)}});
                }
            }
        }
        ::vitreo::graphics::BackendBufferDesc desc{};
        // Behind an amplification shader, one slot counter per chunk past
        // the slots (mesh_stage_device_staging), zeroed in order with the
        // draws; group_origin.w carries 2 + the first one's word.
        const u64 slots_bytes = unit * box[0] * box[1] * box[2];
        const u64 counter_bytes =
            pso->mesh.as->present ? (u64{chunks.size()} * 4u + 15u) / 16u * 16u : 0u;
        desc.byte_width = static_cast<usize>(slots_bytes + counter_bytes);
        desc.shader_resource = true;
        desc.unordered_access = true;
        scratch = f.m_backend.create_buffer(desc, nullptr);
        if (!scratch || !scratch->valid() ||
            (counter_bytes != 0 &&
             !f.m_backend.fill_buffer_region(scratch.get(), slots_bytes, counter_bytes, 0))) {
            d3d12_dropped("DispatchMesh: no mesh staging scratch of %llu bytes: skipped",
                       static_cast<unsigned long long>(desc.byte_width));
            return;
        }
        mesh.scratch = scratch.get();
        if (counter_bytes != 0) mesh.group_origin[3] = static_cast<u32>(2u + slots_bytes / 4u);
    }
    std::vector<u32> ms_push;
    std::vector<u32> as_push;
    std::vector<u32> ps_push;
    const bool bound =
        bind_stage(st, STAGE_MESH, pso->mesh.ms, call.vertex_descriptor_tables,
                   ms_push) &&
        (!pso->mesh.as->present ||
         bind_stage(st, STAGE_AMPLIFICATION, pso->mesh.as,
                    mesh.object_descriptor_tables, as_push)) &&
        (!pso->ps->present ||
         bind_stage(st, STAGE_PIXEL, pso->ps, call.fragment_descriptor_tables,
                    ps_push));
    if (!bound) {
        d3d12_dropped("DispatchMesh: bindings could not be resolved: skipped");
        return;
    }
    call.vertex_constants = ms_push.data();
    call.vertex_constants_size = ms_push.size() * 4;
    mesh.object_constants = as_push.data();
    mesh.object_constants_size = as_push.size() * 4;
    call.fragment_constants = ps_push.data();
    call.fragment_constants_size = ps_push.size() * 4;
    if (capture) {
        (void)submit_mesh_raster(st, call, chunks);
        return;
    }
    if (staged && indirect != nullptr) {
        (void)submit_mesh_indirect_chunks(st, call, *indirect);
        return;
    }
    if (chunks.empty()) {
        (void)submit_draw(st, call);
        return;
    }
    for (usize k = 0; k < chunks.size(); ++k) {
        // Each chunk its own out-of-line mesh dispatch (the backend reads
        // it during the draw only).
        ::vitreo::graphics::BackendDrawCall part = call;
        ::vitreo::graphics::BackendMeshDraw part_mesh = mesh;
        part.mesh = &part_mesh;
        part_mesh.grid = {chunks[k].second[0], chunks[k].second[1], chunks[k].second[2]};
        part_mesh.group_origin = {chunks[k].first[0], chunks[k].first[1], chunks[k].first[2],
                                  mesh.group_origin[3] != 0
                                      ? mesh.group_origin[3] + static_cast<u32>(k)
                                      : 0u};
        part_mesh.serialize = k != 0;
        if (!submit_draw(st, part)) return;
    }
}

bool Replayer::apply_strip_cut(
    ReplayState& st, const cmd::DrawIndexed& counts,
    const ::vitreo::graphics::BackendIndirectArgs* indirect,
    ::vitreo::graphics::BackendDrawCall& call,
    std::vector<std::unique_ptr<::vitreo::graphics::BackendBuffer>>& kept) {
    const u32 topology = st.topology;
    const bool strip = topology == D3D_PRIMITIVE_TOPOLOGY_LINESTRIP ||
                       topology == D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP;
    const u32 vpp = topology_vertices(topology);
    const bool index32 = call.index_32bit;
    const ::vitreo::graphics::IndexCut cut = strip_cut_of(st.pso->graphics);
    const ::vitreo::graphics::IaCutPlan plan = ::vitreo::graphics::ia_cut_plan(strip, index32, cut);
    if (plan.rewrite == ::vitreo::graphics::IaCutRewrite::Native || vpp == 0 || vpp > 3) {
        return true;
    }
    ::vitreo::graphics::frame_profile::note_internal("strip-cut");
    const u32 element = index32 ? 4u : 2u;
    const auto list_topology = [&]() {
        using T = ::vitreo::graphics::BackendPrimitiveTopology;
        return vpp == 1 ? T::PointList : vpp == 2 ? T::LineList : T::TriangleList;
    };
    const auto make = [&](usize bytes, const void* data, bool as_index)
        -> ::vitreo::graphics::BackendBuffer* {
        ::vitreo::graphics::BackendBufferDesc desc{};
        desc.byte_width = std::max<usize>(bytes, 16u);
        desc.shader_resource = true;
        desc.unordered_access = true;
        desc.index_buffer = as_index;
        auto created = f.m_backend.create_buffer(desc, data);
        if (!created || !created->valid()) return nullptr;
        kept.push_back(std::move(created));
        return kept.back().get();
    };
    // An UPLOAD heap holds what the GPU will read: checked and rewritten on
    // the CPU, so a draw without the values is drawn as it is.
    if (indirect == nullptr) {
        const u64 start = static_cast<u64>(counts.start_index) * element;
        std::vector<u8> raw(static_cast<usize>(counts.index_count) * element);
        if ((st.ib.size == 0 || start + raw.size() <= st.ib.size) &&
            f.read_upload_va(st.ib.va + start, raw.data(), raw.size())) {
            std::vector<u32> indices(counts.index_count);
            for (u32 i = 0; i < counts.index_count; ++i) {
                u32 v = 0;
                std::memcpy(&v, raw.data() + static_cast<usize>(i) * element,
                            element);
                indices[i] = v;
            }
            if (!::vitreo::graphics::ia_cut_needed(plan, indices)) return true;
            const std::vector<u32> stream =
                ::vitreo::graphics::ia_cut_rewrite_indices(plan, cut, strip, vpp, indices);
            if (stream.empty()) return false;  // no complete primitive
            ::vitreo::graphics::BackendBuffer* out =
                make(stream.size() * sizeof(u32), stream.data(), true);
            if (out == nullptr) {
                d3d12_dropped("strip cut: the index stream could not be allocated");
                return false;
            }
            call.index_buffer = out;
            call.index_32bit = true;
            call.index_buffer_offset = 0;
            call.index_count = static_cast<u32>(stream.size());
            if (plan.rewrite != ::vitreo::graphics::IaCutRewrite::Widen) {
                call.topology = list_topology();
            }
            return true;
        }
    }
    // Otherwise on the GPU timeline (vitreo_ia_cut_rewrite), drawn through
    // the argument block it writes.
    ::vitreo::graphics::BackendComputePipeline* kernel = f.ia_cut_kernel();
    const u64 view_elements = st.ib.size / element;
    // A direct draw's StartIndexLocation is already in the offset.
    const u64 folded = indirect == nullptr ? counts.start_index : 0u;
    const u64 elements = view_elements > folded ? view_elements - folded : 0u;
    const u64 capacity = ::vitreo::graphics::ia_cut_capacity(
        plan.rewrite, vpp, indirect == nullptr ? counts.index_count : elements);
    constexpr u64 kMaxIndices = u64{1} << 26;  // 256 MiB of 32-bit indices
    if (kernel == nullptr || capacity > kMaxIndices) {
        unimplemented("ExecuteCommandLists",
                      kernel == nullptr
                          ? "an IBStripCutValue Metal's restart cannot express "
                            "(the rewrite kernel could not be built)"
                          : "an IBStripCutValue rewrite of more than 2^26 "
                            "indices");
        return false;
    }
    const ::vitreo::graphics::BackendBuffer* args = nullptr;
    u64 args_offset = 0;
    if (indirect != nullptr) {
        args = indirect->buffer;
        args_offset = indirect->offset;
    } else {
        const std::array<u32, 5> words{
            counts.index_count, counts.instance_count, 0u,
            static_cast<u32>(counts.base_vertex), counts.start_instance};
        args = make(sizeof(words), words.data(), false);
    }
    ::vitreo::graphics::BackendBuffer* out =
        make(static_cast<usize>(std::max<u64>(capacity, 1u)) * sizeof(u32),
             nullptr, true);
    ::vitreo::graphics::BackendBuffer* draw_args = make(32, nullptr, false);
    if (args == nullptr || out == nullptr || draw_args == nullptr) {
        d3d12_dropped("strip cut: the rewrite buffers could not be allocated");
        return false;
    }
    ::vitreo::graphics::IaCutParams params{};
    params.index_32bit = index32 ? 1u : 0u;
    // The kernel reads 32-bit words: bind the word holding the first index.
    const u64 binding = call.index_buffer_offset & ~u64{3};
    params.index_first =
        static_cast<u32>((call.index_buffer_offset - binding) / element);
    params.index_elements =
        static_cast<u32>(std::min<u64>(elements, 0xFFFFFFFFu));
    params.vertices_per_primitive = vpp;
    params.strip = strip ? 1u : 0u;
    params.rewrite = static_cast<u32>(plan.rewrite);
    params.cut_active = cut.active ? 1u : 0u;
    params.cut_value = cut.value;
    params.capacity = static_cast<u32>(capacity);
    ::vitreo::graphics::BackendDispatchCall rewrite{};
    rewrite.pipeline = kernel;
    rewrite.group_count_x = rewrite.group_count_y = rewrite.group_count_z = 1;
    rewrite.threads_per_group_x = ::vitreo::graphics::IA_CUT_THREADS;
    rewrite.threads_per_group_y = rewrite.threads_per_group_z = 1;
    rewrite.constants = &params;
    rewrite.constants_size = sizeof(params);
    rewrite.buffers[::vitreo::graphics::IA_CUT_ARGS_INDEX] = args;
    rewrite.buffer_offsets[::vitreo::graphics::IA_CUT_ARGS_INDEX] = args_offset;
    rewrite.buffers[::vitreo::graphics::IA_CUT_INDICES_INDEX] = call.index_buffer;
    rewrite.buffer_offsets[::vitreo::graphics::IA_CUT_INDICES_INDEX] = binding;
    rewrite.buffers[::vitreo::graphics::IA_CUT_OUT_INDEX] = out;
    rewrite.buffers[::vitreo::graphics::IA_CUT_DRAW_INDEX] = draw_args;
    if (!f.m_backend.dispatch(rewrite)) {
        unimplemented("ExecuteCommandLists",
                      "an IBStripCutValue rewrite the backend refused");
        return false;
    }
    call.index_buffer = out;
    call.index_32bit = true;
    call.index_buffer_offset = 0;
    call.indirect.buffer = draw_args;
    call.indirect.offset = 0;
    // The rewrite emits start 0 and at most capacity indices into out.
    call.indirect_index_span_proven = true;
    if (plan.rewrite != ::vitreo::graphics::IaCutRewrite::Widen) {
        call.topology = list_topology();
    }
    return true;
}

/// The render targets the list bound, rebuilt only when a view field it reads
/// changed since the last draw.
void Replayer::update_pass_memo(ReplayState& st) {
    ReplayState::PassMemo& memo = st.pass_memo;
    const u32 count = std::min<u32>(st.targets.count, 8u);
    const auto key_of = [](const Descriptor& view) {
        return ReplayState::PassTargetKey{view.resource, view.resource_serial, view.format,
                                          view.most_detailed_mip, view.first_slice,
                                          view.array_size, view.flags};
    };
    bool same = memo.valid && memo.count == count && memo.has_dsv == st.targets.has_dsv;
    for (u32 index = 0; same && index < count; ++index) {
        same = memo.keys[index] == key_of(st.targets.rtvs[index]);
    }
    if (same && st.targets.has_dsv) same = memo.keys[8] == key_of(st.targets.dsv);
    if (!same) {
        memo = ReplayState::PassMemo{};
        memo.count = count;
        memo.has_dsv = st.targets.has_dsv;
        for (u32 index = 0; index < count; ++index) {
            memo.keys[index] = key_of(st.targets.rtvs[index]);
        }
        if (st.targets.has_dsv) memo.keys[8] = key_of(st.targets.dsv);
        ::vitreo::graphics::BackendRenderPassDesc& built = memo.pass;
        built.preserve_color_contents = true;
        for (u32 index = 0; index < count; ++index) {
            const Descriptor& rtv = st.targets.rtvs[index];
            Resource* r = resource(rtv.resource, rtv.resource_serial);
            if (r == nullptr) continue;
            if (r->texture3d) {
                built.color_targets_3d[index] = r->texture3d.get();
                built.color_levels[index] = rtv.most_detailed_mip;
                built.color_depth_planes[index] = rtv.first_slice;
                built.color_array_sizes[index] =
                    rtv.array_size == 0xFFFFFFFFu ? 1u : rtv.array_size;
            } else if (r->texture) {
                built.color_targets[index] = r->texture.get();
                const auto format = ::vitreo::graphics::pixel_format_from_dxgi(rtv.format);
                built.color_formats[index] =
                    format != r->texture->desc().pixel_format
                        ? format
                        : ::vitreo::graphics::PixelFormat::Unknown;
                built.color_levels[index] = rtv.most_detailed_mip;
                built.color_slices[index] = rtv.first_slice;
                built.color_array_sizes[index] = std::max(1u, rtv.array_size);
            } else {
                continue;
            }
            memo.any_target = true;
        }
        if (st.targets.has_dsv) {
            const Descriptor& dsv = st.targets.dsv;
            Resource* r = resource(dsv.resource, dsv.resource_serial);
            if (r != nullptr && r->texture) {
                built.depth_stencil_target = r->texture.get();
                built.depth_level = dsv.most_detailed_mip;
                built.depth_slice = dsv.first_slice;
                built.depth_array_size = std::max(1u, dsv.array_size);
                memo.depth_read_only = (dsv.flags & D3D12_DSV_FLAG_READ_ONLY_DEPTH) != 0;
                memo.stencil_read_only =
                    (dsv.flags & D3D12_DSV_FLAG_READ_ONLY_STENCIL) != 0;
                memo.any_target = true;
            }
        }
        memo.valid = true;
    }
}

bool Replayer::submit_draw(ReplayState& st, ::vitreo::graphics::BackendDrawCall& call,
                           std::shared_ptr<const ::vitreo::graphics::GpuAccess> access) {

    const GraphicsState& gs = st.pso->graphics;
    // Rasterizer.
    std::vector<std::array<float, 6>> viewports;
    std::vector<std::array<int, 4>> scissors;
    if (!st.viewports.empty()) {
        const Viewport& v = st.viewports.front();
        call.viewport = {v.x, v.y, v.width, v.height, v.min_depth, v.max_depth};
    }
    call.scissor_enabled = !st.scissors.empty();
    if (!st.scissors.empty()) {
        const Rect& r = st.scissors.front();
        call.scissor = {r.left, r.top, r.right, r.bottom};
    }
    // The inline fields cover the usual single viewport. Build the arrays
    // only for multiple viewports, avoiding two heap allocations per draw.
    if (st.viewports.size() > 1) {
        viewports.reserve(st.viewports.size());
        scissors.reserve(std::max(st.scissors.size(), st.viewports.size()));
        for (const Viewport& v : st.viewports) {
            viewports.push_back(
                {v.x, v.y, v.width, v.height, v.min_depth, v.max_depth});
        }
        for (const Rect& r : st.scissors) {
            scissors.push_back({r.left, r.top, r.right, r.bottom});
        }
        while (scissors.size() < viewports.size()) {
            scissors.push_back(scissors.empty()
                                   ? std::array<int, 4>{0, 0, 0, 0}
                                   : scissors.back());
        }
        call.viewports = viewports.data();
        call.scissors = scissors.data();
        call.viewport_count = static_cast<unsigned>(viewports.size());
    }
    call.cull_mode = gs.cull_mode == D3D12_CULL_MODE_FRONT
                         ? ::vitreo::graphics::BackendCullMode::Front
                     : gs.cull_mode == D3D12_CULL_MODE_BACK
                         ? ::vitreo::graphics::BackendCullMode::Back
                         : ::vitreo::graphics::BackendCullMode::None;
    call.fill_mode = gs.fill_mode == D3D12_FILL_MODE_WIREFRAME
                         ? ::vitreo::graphics::BackendFillMode::Lines
                         : ::vitreo::graphics::BackendFillMode::Fill;
    // Pass C of a raster-emulated line or point draws its region as
    // triangles: "cull modes do not apply to points" (D3D11.3 3.4.6) nor to
    // lines, and "line and point primitives reaching the rasterizer are not
    // affected at all" by the fill mode (3.5.6.4).
    if (st.pso->raster.active &&
        st.pso->raster.primitive != ::vitreo::graphics::RasterPrimitive::Triangle &&
        call.topology == ::vitreo::graphics::BackendPrimitiveTopology::TriangleList) {
        call.cull_mode = ::vitreo::graphics::BackendCullMode::None;
        call.fill_mode = ::vitreo::graphics::BackendFillMode::Fill;
    }
    call.front_counter_clockwise = gs.front_ccw;
    // A raster-emulated pass C clips 0 <= z/w <= 1 in its pixel shader
    // (raster_emulation.hpp): Metal must not cut its grown regions.
    call.depth_clip_enabled = gs.depth_clip && !st.pso->raster.active;
    call.depth_bias = static_cast<float>(gs.depth_bias);
    call.depth_bias_slope_scale = gs.slope_scaled_depth_bias;
    call.depth_bias_clamp = gs.depth_bias_clamp;
    call.blend_color = st.blend_factor;
    update_pass_memo(st);
    const ReplayState::PassMemo& memo = st.pass_memo;
    ::vitreo::graphics::BackendRenderPassDesc pass = memo.pass;
    pass.occlusion_counter = st.occlusion.get();
    if (access == nullptr && ::vitreo::graphics::frame_profile::enabled()) [[unlikely]] {
        ::vitreo::graphics::frame_profile::note_internal("gpu-reach:undeclared-draw");
    }
    pass.access = std::move(access);
    const bool any_target = memo.any_target;
    const bool depth_read_only = memo.depth_read_only;
    const bool stencil_read_only = memo.stencil_read_only;
    if (!any_target) {
        // No render target and no depth: the pixel shader's UAV writes are
        // its only output. The rasterizer takes its extent from the viewport.
        pass.attachmentless_width = static_cast<unsigned>(
            std::max(1.0f, call.viewport[0] + call.viewport[2]));
        pass.attachmentless_height = static_cast<unsigned>(
            std::max(1.0f, call.viewport[1] + call.viewport[3]));
        // A raster-emulated pass C rasterizes one sample; its pixel shader
        // tests the pattern (raster_emulation.hpp).
        pass.attachmentless_samples =
            st.pso->raster.active ? 1u : std::max(1u, gs.sample_count);
    }
    std::array<const ::vitreo::graphics::BackendBuffer*,
               ::vitreo::graphics::BACKEND_MAX_UAV_COUNTER_BINDINGS>
        counters{};
    std::array<u64, ::vitreo::graphics::BACKEND_MAX_UAV_COUNTER_BINDINGS>
        counter_offsets{};
    if (!bind_uav_counters(f, table_records(), st, 0, D3D12_SHADER_VISIBILITY_PIXEL, false,
                           st.pso->ps, counters, counter_offsets)) {
        d3d12_dropped("draw: a UAV counter could not be bound: skipped");
        return false;
    }
    call.fragment_uav_counters = counters;
    call.fragment_uav_counter_offsets = counter_offsets;
    // Depth-stencil state.
    call.depth_test_enabled = gs.depth_enable && pass.depth_stencil_target;
    call.depth_write_enabled =
        call.depth_test_enabled &&
        gs.depth_write_mask == D3D12_DEPTH_WRITE_MASK_ALL && !depth_read_only;
    call.depth_compare = compare_of(gs.depth_func);
    call.stencil_test_enabled = gs.stencil_enable && pass.depth_stencil_target;
    call.stencil_read_mask = gs.stencil_read_mask;
    call.stencil_write_mask = stencil_read_only ? 0 : gs.stencil_write_mask;
    call.stencil_reference = st.stencil_ref;
    const auto face = [](const GraphicsState::StencilFace& s) {
        ::vitreo::graphics::BackendStencilFaceDesc out{};
        out.stencil_fail = stencil_op_of(s.fail);
        out.depth_fail = stencil_op_of(s.depth_fail);
        out.pass = stencil_op_of(s.pass);
        out.compare = compare_of(s.func);
        return out;
    };
    call.front_stencil = face(gs.front);
    call.back_stencil = face(gs.back);

    auto render_pass = f.m_backend.create_render_pass_standalone(pass);
    if (!render_pass || !render_pass->valid()) {
        d3d12_dropped("draw: the backend refused the render pass");
        return false;
    }
    const bool drew = render_pass->draw(call);
    const bool ended = render_pass->end();
    if (!drew || !ended) d3d12_dropped("draw: the backend refused the draw");
    return drew && ended;
}

bool Replayer::bind_flat_constants(
    ReplayState& st, u32 visibility, const CompiledShader& shader,
    std::array<const ::vitreo::graphics::BackendBuffer*,
               ::vitreo::graphics::BACKEND_MAX_CONSTANT_BUFFER_SLOTS>& buffers,
    std::array<u64, ::vitreo::graphics::BACKEND_MAX_CONSTANT_BUFFER_SLOTS>& offsets,
    std::vector<u32>& push) {
    buffers.fill(nullptr);
    offsets.fill(0);
    push.assign(::vitreo::graphics::kPushBlockBytes / 4, 0u);
    const u32 slots = std::min(shader.registers.cbv_slots,
                               ::vitreo::graphics::BACKEND_MAX_CONSTANT_BUFFER_SLOTS);
    for (u32 slot = 0; slot < slots && slot < ::vitreo::graphics::kConstantBufferLimitSlots;
         ++slot) {
        push[::vitreo::graphics::kConstantBufferLimitOffset / 4 + slot] =
            ::vitreo::graphics::kConstantBufferLimitKnown;
    }
    if (slots == 0) return true;
    const RootLayout* root = st.roots[0].get();
    if (root == nullptr) return false;
    const auto& args = st.args[0];
    const auto visible = [&](u32 vis) {
        return vis == D3D12_SHADER_VISIBILITY_ALL || vis == visibility;
    };
    // Constants are all that this stage reads, and it writes nothing.
    const bool noted = reach_ != nullptr && visibility == D3D12_SHADER_VISIBILITY_VERTEX;
    const auto note = [&](u32 slot, ::vitreo::graphics::BackendBuffer* buffer,
                          u64 offset, u32 vectors) {
        if (slot >= slots || buffer == nullptr) return;
        buffers[slot] = buffer;
        offsets[slot] = offset;
        if (slot < ::vitreo::graphics::kConstantBufferLimitSlots) {
            push[::vitreo::graphics::kConstantBufferLimitOffset / 4 + slot] =
                vectors | ::vitreo::graphics::kConstantBufferLimitKnown;
        }
    };
    for (u32 index = 0; index < root->parameters.size(); ++index) {
        const BindingParameter& parameter = root->parameters[index];
        if (!visible(parameter.visibility)) continue;
        const ReplayState::RootArg* arg =
            index < args.size() ? &args[index] : nullptr;
        switch (parameter.type) {
        case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS: {
            if (parameter.space != 0 || parameter.shader_register >= slots ||
                arg == nullptr) {
                break;
            }
            const auto& values = arg->constants;
            ::vitreo::graphics::BackendBuffer* buffer = nullptr;
            u64 offset = 0;
            const u32 zero = 0;
            if (!upload(values.empty() ? static_cast<const void*>(&zero)
                                       : values.data(),
                        values.empty() ? 4u : values.size() * 4u, buffer,
                        offset)) {
                return false;
            }
            // The upload's byte offset is a UINT64. It is stored whole; a
            // backend that cannot name it leaves the slot empty.
            note(parameter.shader_register, buffer, offset,
                 values.empty() ? 0u
                                : static_cast<u32>((values.size() + 3u) / 4u));
            break;
        }
        case D3D12_ROOT_PARAMETER_TYPE_CBV: {
            if (parameter.space != 0 || parameter.shader_register >= slots ||
                arg == nullptr || !arg->set) {
                break;
            }
            ::vitreo::graphics::BackendBuffer* buffer = nullptr;
            u64 offset = 0;
            // BufferLocation is a D3D12_GPU_VIRTUAL_ADDRESS (UINT64). The
            // byte offset into the buffer is stored whole.
            if (!f.resolve_va(arg->va, 0, buffer, offset)) {
                break;
            }
            if (noted) reach_va(arg->va, false);
            note(parameter.shader_register, buffer, offset,
                 f.buffer_words_from_va(arg->va) / 4u);
            break;
        }
        case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE: {
            if (arg == nullptr || !arg->set) break;
            u32 base = 0;
            DescriptorHeap* heap = f.gpu_descriptor(arg->table, base);
            if (heap == nullptr) break;
            for (const BindingRange& range : parameter.ranges) {
                if (range.type != D3D12_DESCRIPTOR_RANGE_TYPE_CBV ||
                    range.space != 0) {
                    continue;
                }
                const u64 available =
                    heap->records.size() > static_cast<u64>(base) + range.table_offset
                        ? heap->records.size() - base - range.table_offset
                        : 0u;
                const u64 count = range.count == 0xFFFFFFFFu
                                      ? available
                                      : std::min<u64>(range.count, available);
                for (u32 reg = range.base_register;
                     reg < slots && reg - range.base_register < count; ++reg) {
                    const Descriptor& descriptor =
                        *table_record(*heap, static_cast<u64>(base) + range.table_offset +
                                                 (reg - range.base_register));
                    ::vitreo::graphics::BackendBuffer* buffer = nullptr;
                    u64 offset = 0;
                    if (descriptor.type != DescriptorType::Cbv ||
                        !f.resolve_va(descriptor.first_element,
                                      descriptor.num_elements, buffer, offset)) {
                        continue;
                    }
                    if (noted) reach_view(descriptor, {.type = DescriptorType::Cbv});
                    note(reg, buffer, offset, descriptor.num_elements / 16u);
                }
            }
            break;
        }
        default:
            break;
        }
    }
    if (!rr.zeros) {
        ::vitreo::graphics::BackendHeapDesc desc{};
        desc.size = 64u * 1024u;
        desc.cpu_visible = true;
        desc.buffers_only = true;
        rr.zeros = f.m_backend.create_heap(desc);
    }
    if (rr.zeros && rr.zeros->buffer() != nullptr) {
        for (u32 slot = 0; slot < slots; ++slot) {
            if (buffers[slot] == nullptr) buffers[slot] = rr.zeros->buffer();
        }
    }
    return true;
}

namespace {
/// Threads of a vitreo_ia_replicate threadgroup.
constexpr u32 kReplicateThreads = 256;
}  // namespace

bool Replayer::assemble_on_gpu(
    ReplayState& st, bool indexed, const ::vitreo::graphics::BackendIndirectArgs& indirect,
    u32 group, ::vitreo::graphics::PrimitiveAssembly assembly, bool tess,
    u32 record_vec4s,
    const std::array<u32, ::vitreo::graphics::BACKEND_MAX_VERTEX_BUFFERS>& strides,
    std::vector<std::unique_ptr<::vitreo::graphics::BackendBuffer>>& kept,
    u32& primitives, ::vitreo::graphics::BackendBuffer*& records,
    ::vitreo::graphics::BackendBuffer*& ids,
    std::shared_ptr<::vitreo::graphics::BackendBuffer>& resolved) {
    constexpr u64 kMaxBytes = 256ull << 20;
    PipelineState* pso = st.pso;
    f.poll_lowered_feedback();
    // What one primitive needs in the passes after the capture bounds how
    // many the draw is sized for (the CPU path's size limit, per pass).
    u64 per_primitive = 16;
    if (tess) {
        const auto& program = pso->tessellation;
        const ::vitreo::graphics::tess::TessPatchBound bound{program.patch_points,
                                                         program.patch_indices};
        const u64 ds_vec4s =
            std::max<usize>(program.domain_records.size(), 1);
        per_primitive = std::max<u64>(
            {u64{program.output_control_points} * program.cp_record_vec4s * 16u,
             u64{program.pc_record_vec4s} * 16u,
             u64{std::max(bound.points, 1u)} * ds_vec4s * 16u,
             (u64{std::max(bound.indices, 1u)} * 2u + 1u) * 4u});
    } else {
        const auto& program = pso->geometry;
        u32 streams = 0;
        for (u32 stream = 0; stream < 4; ++stream) {
            if ((program.stream_mask & (1u << stream)) != 0) streams = stream + 1;
        }
        per_primitive = u64{std::max(program.instance_count, 1u)} *
                        std::max(program.vertices_per_invocation, 1u) *
                        std::max(streams, 1u) *
                        std::max(program.output_record_vec4s, 1u) * 16u;
    }
    const u64 record_size = u64{record_vec4s} * 16u;
    const u32 record_capacity = static_cast<u32>(std::min<u64>(
        f.m_lowered_record_capacity,
        (kMaxBytes - ::vitreo::graphics::CAPTURE_HEADER_BYTES) / record_size));
    u32 primitive_capacity = static_cast<u32>(std::min<u64>(
        {u64{record_capacity}, kMaxBytes / (4u * u64{group}),
         kMaxBytes / std::max<u64>(per_primitive, 1u)}));
    u32 records_sized = record_capacity;
    // A direct draw's own counts bound what it can produce: sized exactly,
    // within the bytes a pass may take (not the shared capacity, which
    // grows only for draws whose counts are on the GPU).
    const u64 record_byte_limit =
        (kMaxBytes - ::vitreo::graphics::CAPTURE_HEADER_BYTES) / record_size;
    const u64 primitive_byte_limit = std::min<u64>(
        kMaxBytes / (4u * u64{group}), kMaxBytes / std::max<u64>(per_primitive, 1u));
    if (lowered_primitive_bound_ != 0 &&
        lowered_primitive_bound_ <= primitive_byte_limit &&
        lowered_record_bound_ != 0 && lowered_record_bound_ <= record_byte_limit) {
        // A direct draw: its counts bound what it can produce.
        primitive_capacity = lowered_primitive_bound_;
        records_sized = lowered_record_bound_;
    }
    ::vitreo::graphics::BackendComputePipeline* kernel = f.ia_resolve_kernel();
    ::vitreo::graphics::BackendTexture2D* target = f.capture_target();
    ::vitreo::graphics::BackendPipeline* capture = f.capture_variant(*pso, strides, true);
    if (record_capacity == 0 || primitive_capacity == 0 || kernel == nullptr ||
        target == nullptr || capture == nullptr) {
        unimplemented("ExecuteCommandLists",
                      "an indirect geometry / tessellation draw whose GPU "
                      "assembly cannot be recorded");
        return false;
    }
    ::vitreo::graphics::BackendBufferDesc desc{};
    desc.shader_resource = true;
    desc.unordered_access = true;
    desc.byte_width = ::vitreo::graphics::IA_RESOLVED_WORDS * sizeof(u32);
    resolved = f.m_backend.create_buffer(desc, nullptr);
    const u64 id_bytes = u64{primitive_capacity} * group * 4u;
    const u64 record_bytes_total =
        ::vitreo::graphics::CAPTURE_HEADER_BYTES + u64{records_sized} * record_size;
    // A cull-distance draw's ids and records come from the frontend's
    // scratch (Frontend::lowered_scratch), and a tessellated draw's when its
    // passes take offsets (tessellation_pooled); the others, whose later
    // passes bind them at offset 0, keep buffers of their own.
    std::unique_ptr<::vitreo::graphics::BackendBuffer> id_storage;
    std::unique_ptr<::vitreo::graphics::BackendBuffer> record_storage;
    ::vitreo::graphics::BackendBuffer* id_target = nullptr;
    ::vitreo::graphics::BackendBuffer* record_target = nullptr;
    u64 id_offset = 0;
    u64 record_offset = 0;
    const bool pooled = (tess ? tessellation_pooled(st) : !pso->geometry.active) &&
                        lowered_scratch(id_bytes, id_target, id_offset) &&
                        lowered_scratch(record_bytes_total, record_target, record_offset);
    if (!pooled) {
        id_offset = 0;
        record_offset = 0;
        desc.byte_width = static_cast<usize>(id_bytes);
        id_storage = f.m_backend.create_buffer(desc, nullptr);
        desc.byte_width = static_cast<usize>(record_bytes_total);
        record_storage = f.m_backend.create_buffer(desc, nullptr);
        id_target = id_storage.get();
        record_target = record_storage.get();
    }
    lowered_ids_offset_ = id_offset;
    lowered_records_offset_ = record_offset;
    lowered_scratch_bytes_ = id_bytes + record_bytes_total;
    if (!resolved || id_target == nullptr || record_target == nullptr) {
        d3d12_dropped("indirect geometry / tessellation draw: the resolve "
                   "buffers could not be allocated");
        return false;
    }
    ::vitreo::graphics::IaResolveParams params{};
    params.indexed = indexed ? 1u : 0u;
    params.vertices_per_primitive = group;
    params.assembly = assembly == ::vitreo::graphics::PrimitiveAssembly::StripAdjacency ? 2u
                      : assembly == ::vitreo::graphics::PrimitiveAssembly::Strip      ? 1u
                                                                            : 0u;
    params.record_capacity = records_sized;
    params.primitive_capacity = primitive_capacity;
    ::vitreo::graphics::BackendBuffer* index_buffer = nullptr;
    u64 index_offset = 0;
    u64 index_binding = 0;
    const bool index32 = st.ib.format == DXGI_FORMAT_R32_UINT;
    if (indexed) {
        if (st.ib.va == 0 ||
            !resolve_va_range(f, st.ib_memo, st.ib.va, index_buffer, index_offset)) {
            d3d12_dropped("indexed draw with no index buffer: skipped");
            return false;
        }
        const u32 index_size = index32 ? 4u : 2u;
        // The kernel reads 32-bit words: bind the word holding the view's
        // first index, and start that many indices into it.
        index_binding = index_offset & ~u64{3};
        params.index_32bit = index32 ? 1u : 0u;
        params.index_first =
            static_cast<u32>((index_offset - index_binding) / index_size);
        params.index_elements = st.ib.size / index_size;
        params.cut_mode = ::vitreo::graphics::ia_cut_mode(strip_cut_of(pso->graphics));
    }
    // The resolve is one threadgroup (its index walk is shared); the ids of
    // every instance past the first are written by vitreo_ia_replicate over
    // as many threadgroups as the draw can need (an instanced foliage draw:
    // millions of ids), not by those 256 threads.
    ::vitreo::graphics::BackendComputePipeline* replicate = f.ia_replicate_kernel();
    params.split_instances = replicate != nullptr ? 1u : 0u;
    ::vitreo::graphics::BackendDispatchCall resolve{};
    resolve.pipeline = kernel;
    resolve.group_count_x = resolve.group_count_y = resolve.group_count_z = 1;
    resolve.threads_per_group_x = ::vitreo::graphics::IA_RESOLVE_THREADS;
    resolve.threads_per_group_y = resolve.threads_per_group_z = 1;
    resolve.constants = &params;
    resolve.constants_size = sizeof(params);
    resolve.buffers[::vitreo::graphics::IA_RESOLVE_ARGS_INDEX] = indirect.buffer;
    resolve.buffer_offsets[::vitreo::graphics::IA_RESOLVE_ARGS_INDEX] = indirect.offset;
    resolve.buffers[::vitreo::graphics::IA_RESOLVE_INDICES_INDEX] =
        indexed ? index_buffer : resolved.get();
    resolve.buffer_offsets[::vitreo::graphics::IA_RESOLVE_INDICES_INDEX] = index_binding;
    resolve.buffers[::vitreo::graphics::IA_RESOLVE_IDS_INDEX] = id_target;
    resolve.buffer_offsets[::vitreo::graphics::IA_RESOLVE_IDS_INDEX] = id_offset;
    resolve.buffers[::vitreo::graphics::IA_RESOLVE_OUT_INDEX] = resolved.get();
    resolve.buffers[::vitreo::graphics::IA_RESOLVE_CAPTURE_INDEX] = record_target;
    resolve.buffer_offsets[::vitreo::graphics::IA_RESOLVE_CAPTURE_INDEX] = record_offset;
    resolve.independent_group = independent_group_;
    if (!f.m_backend.dispatch(resolve)) {
        d3d12_dropped("indirect geometry / tessellation draw: the resolve was "
                   "refused");
        return false;
    }
    if (replicate != nullptr) {
        const IdReplication rest{
            replicate, id_target, id_offset, resolved.get(), group,
            static_cast<u32>(std::clamp<u64>(
                (u64{primitive_capacity} + kReplicateThreads - 1) / kReplicateThreads, 1, 1024))};
        if (hoist_prepare_ != nullptr && tess) {
            // After the resolves of the whole run (hoist_expansions).
            hoist_replications_.push_back(rest);
        } else if (!replicate_ids(rest, 0)) {
            return false;
        }
    }
    if (translation_ != nullptr) {
        translation_->lowered_feedback.push_back(resolved);
    } else {
        f.add_lowered_feedback(resolved, generation());
    }

    // PIPELINE_STATISTICS: the input assembly of the same argument block,
    // counted on the GPU (vitreo_ia_resolve + vitreo_stats_vertices).
    if (pipeline_statistics_open(st)) {
        StatisticsDraw plan{};
        // HSInvocations too: vitreo_stats_vertices adds the resolved patch
        // count (count_draw, STATS_FLAG_ADD_HS_INVOCATIONS).
        count_draw(st, indexed, cmd::DrawIndexed{}, &indirect, false, plan);
        finish_statistics_draw(plan);
    }

    // A tessellated draw hoist_window prepares: the captures of the whole run
    // follow its resolves (hoist_expansions).
    if (!(hoist_prepare_ != nullptr && tess) &&
        !capture_on_gpu(st, indexed, strides, record_target, record_offset, resolved.get())) {
        return false;
    }
    primitives = primitive_capacity;
    ids = id_target;
    records = record_target;
    if (id_storage) kept.push_back(std::move(id_storage));
    if (record_storage) kept.push_back(std::move(record_storage));
    return true;
}

/// assemble_on_gpu: the primitive ids of every instance past the first.
bool Replayer::replicate_ids(const IdReplication& r, u32 independent_group) {
    ::vitreo::graphics::BackendDispatchCall call{};
    call.pipeline = r.kernel;
    call.threads_per_group_x = kReplicateThreads;
    call.threads_per_group_y = call.threads_per_group_z = 1;
    call.group_count_x = r.groups;
    call.group_count_y = call.group_count_z = 1;
    call.constants = &r.vertices_per_primitive;
    call.constants_size = sizeof(r.vertices_per_primitive);
    call.buffers[::vitreo::graphics::IA_REPLICATE_IDS_INDEX] = r.ids;
    call.buffer_offsets[::vitreo::graphics::IA_REPLICATE_IDS_INDEX] = r.ids_offset;
    call.buffers[::vitreo::graphics::IA_REPLICATE_OUT_INDEX] = r.resolved;
    call.independent_group = independent_group;
    if (f.m_backend.dispatch(call)) return true;
    d3d12_dropped("indirect geometry / tessellation draw: the instance "
               "replication was refused");
    return false;
}

bool Replayer::tessellation_pooled(const ReplayState& st) const {
    const PipelineState* pso = st.pso;
    return pso->tessellation.active && !pso->geometry.active && !pso->stream_output.active &&
           !pso->raster.active && !pipeline_statistics_open(st);
}

/// assemble_on_gpu: the vertex capture.
bool Replayer::capture_on_gpu(
    ReplayState& st, bool indexed,
    const std::array<u32, ::vitreo::graphics::BACKEND_MAX_VERTEX_BUFFERS>& strides,
    ::vitreo::graphics::BackendBuffer* records, u64 record_offset,
    ::vitreo::graphics::BackendBuffer* resolved, const cmd::DrawIndexed* known) {
    PipelineState* pso = st.pso;
    ::vitreo::graphics::BackendTexture2D* target = f.capture_target();
    ::vitreo::graphics::BackendPipeline* capture = f.capture_variant(*pso, strides, true);
    if (target == nullptr || capture == nullptr) return false;
    // The capture: every instance in one draw, keyed draw-relative, with
    // the argument block the resolve copied (instances 0 when dropped), or
    // the counts of `known` (assemble_known: never indexed).
    ::vitreo::graphics::BackendDrawCall call{};
    call.binds_samplers = call.binds_textures = false;  // they are in the tables
    call.pipeline = capture;
    call.topology = ::vitreo::graphics::BackendPrimitiveTopology::PointList;
    call.vertex_capture_buffer = records;
    call.vertex_capture_buffer_offset = record_offset;
    // A slice of a direct draw's instances (view_draw_gpu_assembled):
    // pulled per-instance elements step from the draw's real
    // StartInstanceLocation plus the slice's first instance.
    if (!bind_vertex_streams(st, call, lowered_sliced_, lowered_instance_start_,
                             lowered_instance_bias_)) {
        return false;
    }
    if (indexed) {
        ::vitreo::graphics::BackendBuffer* index_buffer = nullptr;
        u64 index_offset = 0;
        if (st.ib.va == 0 ||
            !resolve_va_range(f, st.ib_memo, st.ib.va, index_buffer, index_offset)) {
            return false;
        }
        call.index_buffer = index_buffer;
        call.index_32bit = st.ib.format == DXGI_FORMAT_R32_UINT;
        call.index_buffer_offset = index_offset;
    }
    if (known != nullptr) {
        call.vertex_count = known->index_count;
        call.first_vertex = known->start_index;
        call.instance_count = known->instance_count;
        call.first_instance = known->start_instance;
    } else {
        call.instance_count = 1;
        call.indirect.buffer = resolved;
        call.indirect.offset =
            ::vitreo::graphics::IA_RESOLVED_CAPTURE_ARGS * static_cast<unsigned>(sizeof(u32));
    }
    std::vector<u32> vertex_push;
    if (uses_lowered_tables(pso->vs)) {
        if (!bind_stage(st, STAGE_VERTEX, pso->vs, call.vertex_descriptor_tables,
                        vertex_push)) {
            return false;
        }
    } else if (!bind_flat_constants(st, D3D12_SHADER_VISIBILITY_VERTEX, pso->vs,
                                    call.vertex_constant_buffers,
                                    call.vertex_constant_buffer_offsets,
                                    vertex_push)) {
        return false;
    }
    if (lowered_sliced_) {
        // SV_InstanceID adds the slice's first instance back
        // (kInstanceIdBiasOffset); SV_StartInstanceLocation subtracts it.
        if (vertex_push.size() * 4 < ::vitreo::graphics::kPushBlockBytes) {
            vertex_push.resize(::vitreo::graphics::kPushBlockBytes / 4, 0u);
        }
        vertex_push[::vitreo::graphics::kInstanceIdBiasOffset / 4] = lowered_instance_bias_;
    }
    call.vertex_constants = vertex_push.data();
    call.vertex_constants_size = vertex_push.size() * sizeof(u32);
    ::vitreo::graphics::BackendRenderPassDesc pass{};
    pass.color_targets[0] = target;
    pass.preserve_color_contents = true;
    auto render_pass = f.m_backend.create_render_pass_standalone(pass);
    if (!render_pass || !render_pass->valid() || !render_pass->draw(call) ||
        !render_pass->end()) {
        d3d12_dropped("indirect geometry / tessellation draw: the capture was "
                   "not submitted");
        return false;
    }
    return true;
}

/// draw_lowered's state, shared by its phases below. `pso` is the
/// pipeline of the view lowered_at_stage is running (`base` otherwise).
struct Replayer::LoweredDraw {
    ReplayState& st;
    const bool indexed;
    const cmd::DrawIndexed& d;
    const ::vitreo::graphics::BackendIndirectArgs* const indirect;
    PipelineState* pso;
    PipelineState* const base;
    std::array<u32, ::vitreo::graphics::BACKEND_MAX_VERTEX_BUFFERS> strides{};
    bool tess{false};
    u32 group{0};
    ::vitreo::graphics::PrimitiveAssembly assembly{::vitreo::graphics::PrimitiveAssembly::List};
    std::vector<std::unique_ptr<::vitreo::graphics::BackendBuffer>> kept{};
    LoweredSmallBlocks small{};
    u32 record_vec4s{0};
    u32 primitives{0};
    u64 record_bytes{0};
    u32 records_base{0};
    /// Where the primitive ids start in id_buffer (pooled scratch).
    u64 id_offset{0};
    u32 loop_instances{0};
    ::vitreo::graphics::BackendBuffer* records{nullptr};
    ::vitreo::graphics::BackendBuffer* id_buffer{nullptr};
    ::vitreo::graphics::BackendBuffer* capture_ib{nullptr};
    std::vector<u32> capture_indices{};
    ::vitreo::graphics::BackendTexture2D* target{nullptr};
    ::vitreo::graphics::BackendPipeline* capture{nullptr};
    std::shared_ptr<::vitreo::graphics::BackendBuffer> resolved{};
    /// assemble_known: the primitives of one instance (0: not counted by it).
    u32 known_per_instance{0};
};

// ViewInstancingTier 3 (Replayer::draw, st.vi_deferred): @p body runs
// once per view when the pipeline's views start at @p stage
// (PipelineState::vi_first), with `pso` the view's pipeline and the
// view's location applied; once otherwise. Each view's work is that of
// its own pipeline (translated with its SV_ViewID); the stages before
// ran once with view 0's, as "the implementation of view instancing
// always occurs at the first shader stage that references SV_ViewID".
template <typename Body>
bool Replayer::lowered_at_stage(LoweredDraw& s, u32 stage, const Body& body) {
    if (!s.st.vi_deferred || s.base->vi_first != stage) return body();
    bool ok = true;
    s.st.pso = s.base;
    for_each_view(s.st, s.st.vi_shader_layer, [&]() {
        s.pso = s.st.pso;
        if (ok && !body()) ok = false;
    });
    s.pso = s.base;
    s.st.pso = s.base;
    return ok;
}

/// draw_lowered: the primitive group and assembly of the input topology
/// (false: the draw is skipped).
bool Replayer::lowered_input_topology(LoweredDraw& s) {
    ReplayState& st = s.st;
    PipelineState*& pso = s.pso;
    const bool tess = s.tess;
    u32& group = s.group;
    ::vitreo::graphics::PrimitiveAssembly& assembly = s.assembly;
    if (tess) {
        if (st.topology < D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST ||
            st.topology > D3D_PRIMITIVE_TOPOLOGY_32_CONTROL_POINT_PATCHLIST) {
            d3d12_dropped("tessellated draw: not a patch-list topology");
            return false;
        }
        group = st.topology -
                (D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST - 1u);
        if (group != pso->tessellation.input_control_points) {
            d3d12_dropped("tessellated draw: the patch size differs from the hull "
                       "shader");
            return false;
        }
    } else if (!pso->geometry.active && pso->vertex_cull.active) {
        // A vertex shader's cull distances: the input assembler's
        // primitives, as lists, each culled whole by pass C.
        group = topology_vertices(st.topology);
        assembly = assembly_of(st.topology);
        if (group == 0 || group > 3) {
            unimplemented("ExecuteCommandLists",
                          "SV_CullDistance of a vertex shader drawn with an "
                          "adjacency or patch topology");
            return false;
        }
    } else if (!pso->geometry.active) {
        // Raster emulation with no geometry shader: the input assembler's
        // triangles, each drawn by pass C. GetAttributeAtVertex: its
        // points, lines or triangles, each drawn by the pass-through.
        const bool lists_or_strips =
            st.topology == D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST ||
            st.topology == D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP ||
            st.topology == D3D_PRIMITIVE_TOPOLOGY_POINTLIST ||
            st.topology == D3D_PRIMITIVE_TOPOLOGY_LINELIST ||
            st.topology == D3D_PRIMITIVE_TOPOLOGY_LINESTRIP;
        // An adjacency topology draws its primitives without the adjacent
        // vertices (ensure_vertex_replay): assembled whole, then compacted.
        if (!lists_or_strips && topology_vertices(st.topology) < 4) {
            d3d12_dropped("lowered draw: an undefined or patch topology");
            return false;
        }
        group = lists_or_strips ? topology_vertices(st.topology)
                                : topology_vertices(st.topology) / 2u;
        const u32 expected =
            pso->raster.active
                ? (pso->graphics.topology_type == D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT  ? 1u
                   : pso->graphics.topology_type == D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE ? 2u
                                                                                       : 3u)
                : pso->per_vertex_primitive;
        if (group != expected) {
            d3d12_dropped("lowered draw: the topology does not match the "
                       "pipeline's primitive topology type");
            return false;
        }
        if (!lists_or_strips) group = topology_vertices(st.topology);
        assembly = assembly_of(st.topology);
    } else {
        group = topology_vertices(st.topology);
        assembly = assembly_of(st.topology);
        if (group == 0 || group != pso->geometry.input_primitive) {
            d3d12_dropped("geometry shader draw: the input-assembler topology "
                       "does not match the geometry shader");
            return false;
        }
    }
    return true;
}

void Replayer::lowered_note_uncounted_pixels(LoweredDraw& s) {
    ReplayState& st = s.st;
    PipelineState*& pso = s.pso;
    if (pso->ps->present && !pso->statistics_pixels) {
        statistics_unmeasured(st, 1u << ::vitreo::graphics::STAT_PS_INVOCATIONS,
                              "PSInvocations of a pixel shader the "
                              "counting translation cannot express");
    }
}

::vitreo::graphics::BackendBuffer* Replayer::lowered_make(LoweredDraw& s, u64 bytes,
                                                const void* data, bool index) {
    std::vector<std::unique_ptr<::vitreo::graphics::BackendBuffer>>& kept = s.kept;
    ::vitreo::graphics::BackendBufferDesc desc{};
    desc.byte_width = static_cast<usize>(std::max<u64>(bytes, 16u));
    desc.shader_resource = true;
    desc.unordered_access = true;
    desc.index_buffer = index;
    auto created = f.m_backend.create_buffer(desc, data);
    if (!created || !created->valid()) return nullptr;
    kept.push_back(std::move(created));
    return kept.back().get();
}

::vitreo::graphics::BackendBuffer* Replayer::lowered_make_small(LoweredDraw& s,
                                                              const void* data, usize bytes) {
    auto block = f.take_lowered_small(data, bytes);
    if (!block) return nullptr;
    if (translation_ != nullptr) {
        // They serve another list once this one has run.
        translation_->once = true;
        return translation_->lowered_small.emplace_back(std::move(block)).get();
    }
    return s.small.keep(f, std::move(block));
}

bool Replayer::lowered_scratch(u64 bytes, ::vitreo::graphics::BackendBuffer*& buffer,
                               u64& offset) {
    if (translation_ == nullptr) return f.lowered_scratch(bytes, buffer, offset);
    if (!f.translated_scratch(scratch_, bytes, buffer, offset)) return false;
    translation_->shared_scratch = true;
    return true;
}

void Replayer::lowered_scratch_rewind() {
    if (!hoisted_.empty()) return;
    if (translation_ != nullptr) {
        scratch_ = {};
    } else if (!parallel_) {
        // A parallel-replay worker never rewinds the shared scratch: another
        // worker's draws of this generation may still be reading it.
        f.lowered_scratch_rewind();
    }
}

/// assemble_on_gpu for a draw without an index buffer whose counts the CPU
/// knows: vitreo_ia_resolve's own model (ia_resolve_model) gives the ids, the
/// key stride and the counts here, so nothing is resolved, replicated or
/// copied on the GPU before the expansion. A small draw only: past
/// kKnownBytes the ids would cost the CPU more than the kernels cost the GPU.
bool Replayer::assemble_known(LoweredDraw& s) {
    constexpr u64 kKnownBytes = u64{64} << 10;
    const cmd::DrawIndexed& d = s.d;
    ::vitreo::graphics::IaResolveParams params{};
    params.vertices_per_primitive = s.group;
    params.assembly = s.assembly == ::vitreo::graphics::PrimitiveAssembly::StripAdjacency ? 2u
                      : s.assembly == ::vitreo::graphics::PrimitiveAssembly::Strip        ? 1u
                                                                                         : 0u;
    const u32 per_instance =
        ::vitreo::graphics::ia_primitives(params.assembly, s.group, d.index_count);
    const u64 primitives = u64{per_instance} * d.instance_count;
    const u64 keys = u64{d.index_count} * d.instance_count;
    const u64 record_bytes =
        ::vitreo::graphics::CAPTURE_HEADER_BYTES + keys * s.record_vec4s * 16u;
    if (primitives == 0 || primitives * s.group * 4u > kKnownBytes ||
        record_bytes > kKnownBytes) {
        return false;
    }
    params.record_capacity = static_cast<u32>(keys);
    params.primitive_capacity = static_cast<u32>(primitives);
    std::vector<u32> ids;
    (void)::vitreo::graphics::ia_resolve_model(
        params, {d.index_count, d.instance_count, d.start_index, d.start_instance, 0u}, {}, ids);
    // The capture's header: the keys of an instance and the records it holds.
    std::vector<u32> records(static_cast<usize>(record_bytes / 4u), 0u);
    records[0] = d.index_count;
    records[1] = params.record_capacity;
    s.id_buffer = lowered_make(s, ids.size() * sizeof(u32), ids.data(), false);
    s.records = lowered_make(s, record_bytes, records.data(), false);
    if (s.id_buffer == nullptr || s.records == nullptr ||
        !capture_on_gpu(s.st, false, s.strides, s.records, 0, nullptr, &d)) {
        return false;
    }
    lowered_ids_offset_ = 0;
    lowered_records_offset_ = 0;
    s.primitives = static_cast<u32>(primitives);
    s.known_per_instance = per_instance;
    return true;
}

/// draw_lowered, a draw whose counts the CPU knows: primitive assembly
/// and the vertex capture's resources (false: nothing is drawn).
bool Replayer::lowered_assemble_cpu(LoweredDraw& s) {
    constexpr u64 kMaxBytes = 256ull << 20;
    ReplayState& st = s.st;
    const bool indexed = s.indexed;
    const cmd::DrawIndexed& d = s.d;
    PipelineState*& pso = s.pso;
    const bool tess = s.tess;
    u32& group = s.group;
    const ::vitreo::graphics::PrimitiveAssembly assembly = s.assembly;
    const u32 record_vec4s = s.record_vec4s;
    u32& primitives = s.primitives;
    u64& record_bytes = s.record_bytes;
    ::vitreo::graphics::BackendBuffer*& records = s.records;
    ::vitreo::graphics::BackendBuffer*& id_buffer = s.id_buffer;
    ::vitreo::graphics::BackendBuffer*& capture_ib = s.capture_ib;
    std::vector<u32>& capture_indices = s.capture_indices;
    ::vitreo::graphics::BackendTexture2D*& target = s.target;
    ::vitreo::graphics::BackendPipeline*& capture = s.capture;
    std::array<u32, ::vitreo::graphics::BACKEND_MAX_VERTEX_BUFFERS>& strides = s.strides;
    std::vector<u32> indices;
    ::vitreo::graphics::IndexCut cut{};
    if (!indexed) {
        indices.resize(d.index_count);
        for (u32 i = 0; i < d.index_count; ++i) indices[i] = d.start_index + i;
    } else {
        if (st.ib.va == 0) {
            d3d12_dropped("indexed draw with no index buffer: skipped");
            return false;
        }
        if (translation_ != nullptr) {
            // The application may write the indexes until it executes the
            // list (view_draw_gpu_assembled): replayed then.
            translation_->refusal = "close-fallback:index-read";
            if (t_parallel_replay_abort != nullptr) *t_parallel_replay_abort = true;
            return false;
        }
        const bool index32 = st.ib.format == DXGI_FORMAT_R32_UINT;
        const u32 element = index32 ? 4u : 2u;
        const u64 bytes = static_cast<u64>(d.index_count) * element;
        const u64 start = static_cast<u64>(d.start_index) * element;
        if (st.ib.size != 0 && start + bytes > st.ib.size) {
            d3d12_dropped("indexed draw: the index range is outside the view");
            return false;
        }
        std::vector<u8> raw(static_cast<usize>(bytes));
        // Learn (DrawIndexedInstanced): IndexCountPerInstance indexes are
        // read from the index-buffer view at StartIndexLocation, in the
        // view's format, from whatever heap holds the buffer. A DEFAULT
        // heap has no CPU mapping. Geometry and tessellation draws both
        // assemble here, so when the mapping cannot be read the bytes are
        // copied out with the same ordered copy and wait ExecuteIndirect
        // uses (gpu_read). A copy or wait that fails stays unimplemented:
        // the indexes are not invented.
        const auto read_indexes = [&]() -> bool {
            if (f.read_buffer_va(st.ib.va + start, raw.data(), raw.size())) {
                return true;
            }
            ::vitreo::graphics::BackendBuffer* source = nullptr;
            u64 source_offset = 0;
            if (!f.resolve_va(st.ib.va + start, bytes, source, source_offset)) {
                return false;
            }
            ::vitreo::graphics::BackendBuffer* staging = nullptr;
            u64 staging_offset = 0;
            u8* host = nullptr;
            std::unique_ptr<::vitreo::graphics::BackendHeap> large;
            if (bytes <= CONSTANT_CHUNK_BYTES / 4) {
                if (!reserve(static_cast<usize>(bytes), staging, staging_offset,
                             host)) {
                    return false;
                }
            } else {
                ::vitreo::graphics::BackendHeapDesc desc{};
                desc.size = (bytes + 0xFFFFu) & ~u64{0xFFFFu};
                desc.cpu_visible = true;
                desc.buffers_only = true;
                large = f.m_backend.create_heap(desc);
                if (!large || large->buffer() == nullptr ||
                    large->host_pointer() == nullptr) {
                    return false;
                }
                staging = large->buffer();
                host = static_cast<u8*>(large->host_pointer());
            }
            if (staging == nullptr || host == nullptr ||
                !f.m_backend.copy_buffer_region(staging, staging_offset, source,
                                                source_offset, bytes)) {
                return false;
            }
            g_replay_cpu_waits.fetch_add(1, std::memory_order_relaxed);
            ::vitreo::graphics::frame_profile::WaitScope profile_wait("replay:lowered-stage-readback");
            if (auto completion = replay_flush_completion(f.m_backend)) {
                if (!completion->wait()) return false;
            } else if (!replay_wait_idle(f.m_backend)) {
                return false;
            }
            std::memcpy(raw.data(), host, raw.size());
            return true;
        };
        if (!read_indexes()) {
            unimplemented("ExecuteCommandLists",
                          "a geometry or tessellation draw whose index buffer "
                          "is not CPU-readable");
            return false;
        }
        indices.resize(d.index_count);
        if (index32) {
            std::memcpy(indices.data(), raw.data(), raw.size());
        } else {
            for (u32 i = 0; i < d.index_count; ++i) {
                indices[i] = raw[i * 2u] | (static_cast<u32>(raw[i * 2u + 1u]) << 8);
            }
        }
        cut = strip_cut_of(pso->graphics);
    }
    std::vector<u32> ids = ::vitreo::graphics::assemble_primitive_vertices(
        indices, indexed && cut.active, cut.value, indexed ? d.base_vertex : 0,
        group, assembly);
    primitives = static_cast<u32>(ids.size() / group);
    if (primitives == 0) return false;
    // PIPELINE_STATISTICS: the input assembly the CPU just did, for every
    // instance (each assembles alike).
    count_lowered_input(st, ids, group, d.index_count, d.instance_count, tess);
    if (!tess && !pso->geometry.active && group >= 4) {
        // Adjacency with no geometry shader: a line is vertices 1, 2 of
        // its four, a triangle 0, 2, 4 of its six (D3D11.3 primitive
        // topologies; measured, d3d12_a66_c6_probe "adj *": the provoking
        // vertex is the first of those).
        std::vector<u32> drawn;
        drawn.reserve(ids.size() / 2);
        for (usize p = 0; p + group <= ids.size(); p += group) {
            if (group == 4) {
                drawn.push_back(ids[p + 1]);
                drawn.push_back(ids[p + 2]);
            } else {
                drawn.push_back(ids[p + 0]);
                drawn.push_back(ids[p + 2]);
                drawn.push_back(ids[p + 4]);
            }
        }
        group /= 2;
        ids = std::move(drawn);
    }

    u64 max_vertex = 0;
    if (!indexed) {
        max_vertex = static_cast<u64>(d.start_index) + d.index_count - 1u;
    } else {
        for (const u32 id : ids) {
            max_vertex = std::max(max_vertex, static_cast<u64>(id));
        }
    }
    record_bytes = (max_vertex + 1u) * record_vec4s * 16u;
    if (record_bytes == 0 ||
        record_bytes * d.instance_count > kMaxBytes) {
        d3d12_dropped("the vertex capture would exceed the size limit");
        return false;
    }

    if (indexed) {
        for (const u32 index : indices) {
            if (!(cut.active && index == cut.value)) {
                capture_indices.push_back(index);
            }
        }
        if (capture_indices.empty()) return false;
        capture_ib = lowered_make(s, capture_indices.size() * sizeof(u32),
                          capture_indices.data(), true);
        if (capture_ib == nullptr) return false;
    }
    records = lowered_make(s, record_bytes * d.instance_count, nullptr, false);
    id_buffer = lowered_make(s, ids.size() * sizeof(u32), ids.data(), false);
    target = f.capture_target();
    capture = f.capture_variant(*pso, strides);
    if (records == nullptr || id_buffer == nullptr || target == nullptr ||
        capture == nullptr) {
        d3d12_dropped("geometry / tessellation draw: capture resources failed");
        return false;
    }
    return true;
}

bool Replayer::lowered_bind_cbs(ReplayState& st, ::vitreo::graphics::BackendDispatchCall& call,
                                u32 visibility, const CompiledShader& shader,
                                std::vector<u32>& push) {
    if (uses_lowered_tables(shader)) {
        // bind_stage knows vertex and pixel visibility. A geometry, hull
        // or domain parameter is marked all for that call and every other
        // parameter PIXEL, which bind_stage skips on the vertex stage.
        if (!st.roots[0]) return false;
        auto filtered = std::make_shared<RootLayout>(*st.roots[0]);
        const auto keep = [&](u32 vis) {
            return vis == D3D12_SHADER_VISIBILITY_ALL || vis == visibility;
        };
        for (BindingParameter& parameter : filtered->parameters) {
            parameter.visibility = keep(parameter.visibility)
                                       ? D3D12_SHADER_VISIBILITY_ALL
                                       : D3D12_SHADER_VISIBILITY_PIXEL;
        }
        for (BindingSampler& sampler : filtered->static_samplers) {
            sampler.visibility = keep(sampler.visibility)
                                     ? D3D12_SHADER_VISIBILITY_ALL
                                     : D3D12_SHADER_VISIBILITY_PIXEL;
        }
        const auto saved = st.roots[0];
        st.roots[0] = filtered;
        const bool bound = bind_stage(st, STAGE_VERTEX, shader,
                                      call.descriptor_tables, push);
        st.roots[0] = saved;
        if (!bound) return false;
    } else {
        std::array<const ::vitreo::graphics::BackendBuffer*,
                   ::vitreo::graphics::BACKEND_MAX_CONSTANT_BUFFER_SLOTS>
            buffers{};
        std::array<u64, ::vitreo::graphics::BACKEND_MAX_CONSTANT_BUFFER_SLOTS>
            offsets{};
        if (!bind_flat_constants(st, visibility, shader, buffers, offsets,
                                 push)) {
            return false;
        }
        for (u32 slot = 0; slot < buffers.size(); ++slot) {
            if (buffers[slot] == nullptr) continue;
            const unsigned index =
                ::vitreo::graphics::BACKEND_CONSTANT_BUFFER_BASE + slot;
            call.buffers[index] = buffers[slot];
            call.buffer_offsets[index] = offsets[slot];
        }
    }
    call.constants = push.data();
    call.constants_size = push.size() * sizeof(u32);
    return true;
}

bool Replayer::lowered_attach_counters(ReplayState& st,
                                       ::vitreo::graphics::BackendDispatchCall& call,
                                       u32 visibility, const CompiledShader& shader) {
    std::array<const ::vitreo::graphics::BackendBuffer*,
               ::vitreo::graphics::BACKEND_MAX_UAV_COUNTER_BINDINGS>
        counters{};
    std::array<u64, ::vitreo::graphics::BACKEND_MAX_UAV_COUNTER_BINDINGS>
        counter_offsets{};
    if (!bind_uav_counters(f, table_records(), st, 0, visibility, false, shader, counters,
                           counter_offsets)) {
        return false;
    }
    for (u32 k = 0; k < counters.size(); ++k) {
        if (counters[k] == nullptr) continue;
        const unsigned index =
            ::vitreo::graphics::BACKEND_UAV_COUNTER_BUFFER_BASE + k;
        if (index >= call.buffers.size() || call.buffers[index] != nullptr) {
            unimplemented("ExecuteCommandLists",
                          "a UAV counter overlaps a geometry-expansion "
                          "buffer");
            return false;
        }
        call.buffers[index] = counters[k];
        call.buffer_offsets[index] = counter_offsets[k];
    }
    return true;
}

::vitreo::graphics::BackendComputePipeline* Replayer::lowered_ensure(
    PipelineState& pso, std::shared_ptr<::vitreo::graphics::BackendComputePipeline>& slot,
    const CompiledShader& shader) {
    // Translate workers draw with one pipeline at once.
    std::lock_guard<std::recursive_mutex> hold(f.variant_mutex(pso));
    if (!slot) {
        ::vitreo::graphics::BackendComputePipelineDesc desc{};
        desc.compute_shader_msl = shader.msl;
        desc.compute_entry_point = "main0";
        desc.math_mode = shader.math_mode;
        desc.cache_key = std::hash<std::string>{}(shader.msl);
        auto created = f.m_backend.create_compute_pipeline(desc);
        if (created && created->valid()) slot = std::move(created);
    }
    return slot && slot->valid() ? slot.get() : nullptr;
}

// Target-independent / conservative rasterization (raster_emulation.hpp):
// pass C over `primitives` triangles of `records` -- through record ids,
// per-invocation counts or a tessellator index list at `ids` -- up to
// the GPU's count at `limit` word `limit_word` when there is one.
bool Replayer::lowered_raster_pass(ReplayState& st, const SharedText& msl,
                                   std::unique_ptr<::vitreo::graphics::BackendPipeline>& slot,
                                   ::vitreo::graphics::BackendBuffer* records, u64 records_offset,
                                   ::vitreo::graphics::BackendBuffer* ids, u64 primitives,
                                   ::vitreo::graphics::BackendBuffer* limit, u32 limit_word) {
    return raster_pass_c(st, msl, slot, records, records_offset, ids,
                         primitives, limit, 0, limit_word);
}

// GetAttributeAtVertex with no lowered stage: the captured vertex records
// drawn as a triangle list through the assembled record ids at t1
// (pso->per_vertex_msl), the push block as for the other pass-throughs.
bool Replayer::lowered_per_vertex_pass(LoweredDraw& s, ::vitreo::graphics::BackendBuffer* records,
                                       u64 records_offset, ::vitreo::graphics::BackendBuffer* ids,
                                       u64 primitives) {
    ReplayState& st = s.st;
    PipelineState*& pso = s.pso;
    const u32 n = pso->per_vertex_primitive;
    if (primitives == 0) return true;
    if (primitives * n > 0xFFFFFFFFull) return false;
    // PIPELINE_STATISTICS: the input assembly and vertex shader were
    // counted with the capture (count_lowered_input), the clipper by
    // count_clip; the counting pixel shader counts this pass's pixels.
    const std::shared_ptr<::vitreo::graphics::BackendBuffer> statistics =
        statistics_record(st);
    const bool own = !pso->per_vertex_msl.empty();
    const SharedText& msl = own ? pso->per_vertex_msl : pso->adjacency_msl;
    const ::vitreo::graphics::BackendPrimitiveTopology topology =
        n == 1u   ? ::vitreo::graphics::BackendPrimitiveTopology::PointList
        : n == 2u ? ::vitreo::graphics::BackendPrimitiveTopology::LineList
                  : ::vitreo::graphics::BackendPrimitiveTopology::TriangleList;
    ::vitreo::graphics::BackendPipeline* pipeline =
        statistics ? f.passthrough_variant(*pso, msl,
                                           own ? pso->per_vertex_statistics_pipeline
                                               : pso->adjacency_statistics_pipeline,
                                           topology, true)
                   : f.passthrough_variant(*pso, msl,
                                           own ? pso->per_vertex_pipeline
                                               : pso->adjacency_pipeline,
                                           topology);
    if (pipeline == nullptr) return false;
    ::vitreo::graphics::BackendDrawCall draw{};
    draw.binds_samplers = draw.binds_textures = false;  // they are in the tables
    draw.pipeline = pipeline;
    draw.topology = topology;
    draw.vertex_count = static_cast<u32>(primitives * n);
    draw.instance_count = 1;
    draw.vertex_srv_buffers[0] = records;
    draw.vertex_srv_buffer_offsets[0] = records_offset;
    draw.vertex_srv_buffers[1] = ids;
    std::vector<u32> passthrough_push(::vitreo::graphics::kPushBlockBytes / 4, 0u);
    passthrough_push[::vitreo::graphics::kLayerStateOffset / 4] = st.layer_limit;
    passthrough_push[::vitreo::graphics::kLayerStateOffset / 4 + 1] = st.layer_addend;
    draw.vertex_constants = passthrough_push.data();
    draw.vertex_constants_size = passthrough_push.size() * sizeof(u32);
    std::vector<u32> pixel_push;
    if (!bind_stage(st, STAGE_PIXEL, pso->ps, draw.fragment_descriptor_tables,
                    pixel_push)) {
        return false;
    }
    draw.fragment_constants = pixel_push.data();
    draw.fragment_constants_size = pixel_push.size() * sizeof(u32);
    if (statistics) {
        draw.fragment_statistics_buffer = statistics.get();
        lowered_note_uncounted_pixels(s);
    }
    submit_draw(st, draw);
    return true;
}

// B + C for one instance's captured records: a geometry expansion, or the
// hull kernel, software tessellator and domain kernel (then a geometry
// shader, when one follows the domain shader).
bool Replayer::lowered_draw_produced(LoweredDraw& s, ::vitreo::graphics::BackendBuffer* produced,
                                     u32 produced_offset,
                                     ::vitreo::graphics::BackendBuffer* produced_ids,
                                     u32 vertices_per_primitive, u32 count,
                                     ::vitreo::graphics::BackendBuffer* gpu_count,
                                     u32 gpu_count_offset, bool primitive_ids,
                                     u32 primitive_id_offset) {
    constexpr u64 kMaxBytes = 256ull << 20;
    constexpr u32 kLoweredCounters = (1u << ::vitreo::graphics::STAT_GS_INVOCATIONS) |
                                     (1u << ::vitreo::graphics::STAT_GS_PRIMITIVES) |
                                     (1u << ::vitreo::graphics::STAT_C_INVOCATIONS) |
                                     (1u << ::vitreo::graphics::STAT_C_PRIMITIVES);
    ReplayState& st = s.st;
    PipelineState*& pso = s.pso;
    std::shared_ptr<::vitreo::graphics::BackendBuffer>& resolved = s.resolved;
    std::vector<std::unique_ptr<::vitreo::graphics::BackendBuffer>>& kept = s.kept;
    if (!pso->geometry.active) return true;
    const PipelineState::GeometryProgram& program = pso->geometry;
    ::vitreo::graphics::BackendComputePipeline* kernel =
        lowered_ensure(*pso, pso->geometry.pipeline, program.kernel);
    if (kernel == nullptr) return false;
    u32 streams = 0;
    for (u32 stream = 0; stream < 4; ++stream) {
        if ((program.stream_mask & (1u << stream)) != 0) streams = stream + 1;
    }
    const u64 invocations =
        static_cast<u64>(count) * std::max(program.instance_count, 1u);
    if (invocations == 0) return true;
    const u64 expanded_bytes = invocations * program.vertices_per_invocation *
                               std::max(streams, 1u) *
                               std::max(program.output_record_vec4s, 1u) * 16u;
    const u64 counter_bytes =
        (static_cast<u64>(::vitreo::graphics::kGsInvocationCountBase) +
         invocations * std::max(streams, 1u)) *
        sizeof(u32);
    if (expanded_bytes > kMaxBytes || counter_bytes > kMaxBytes) return false;
    std::vector<u32> control(
        static_cast<usize>(::vitreo::graphics::kGsInvocationCountBase +
                           invocations * std::max(streams, 1u)),
        0u);
    // Fed by vitreo_ia_resolve: SV_PrimitiveID is the primitive's index
    // within its instance, the resolved per-instance count.
    const bool resolved_ids =
        resolved && gpu_count == resolved.get() && !primitive_ids;
    const bool known_ids = s.known_per_instance != 0 && !primitive_ids;
    control[::vitreo::graphics::kGsControlFlags] =
        (gpu_count != nullptr ? ::vitreo::graphics::kGsFlagInvocationLimit : 0u) |
        (primitive_ids ? ::vitreo::graphics::kGsFlagPrimitiveIdTable : 0u) |
        (resolved_ids || known_ids ? ::vitreo::graphics::kGsFlagPrimitiveIdModulo : 0u);
    control[1] = 2u;
    control[4] = vertices_per_primitive;
    control[::vitreo::graphics::kGsControlInvocationLimit] = count;
    control[::vitreo::graphics::kGsControlStreamStride] = static_cast<u32>(invocations);
    control[::vitreo::graphics::kGsControlPrimitiveIdTable] = primitive_id_offset;
    if (known_ids) {
        control[::vitreo::graphics::kGsControlPrimitivesPerInstance] = s.known_per_instance;
    }
    ::vitreo::graphics::BackendBuffer* expanded = lowered_make(s, expanded_bytes, nullptr, false);
    ::vitreo::graphics::BackendBuffer* counter =
        lowered_make(s, counter_bytes, control.data(), false);
    if (expanded == nullptr || counter == nullptr) return false;
    // The kernel counts on from the control words written here.
    if (translation_ != nullptr) translation_->once = true;
    if (gpu_count != nullptr &&
        !f.m_backend.copy_buffer_region(
            counter, ::vitreo::graphics::kGsControlInvocationLimit * sizeof(u32),
            gpu_count, gpu_count_offset, sizeof(u32))) {
        return false;
    }
    if (resolved_ids &&
        !f.m_backend.copy_buffer_region(
            counter,
            ::vitreo::graphics::kGsControlPrimitivesPerInstance * sizeof(u32),
            resolved.get(),
            ::vitreo::graphics::IA_RESOLVED_PRIMITIVES_PER_INSTANCE * sizeof(u32),
            sizeof(u32))) {
        return false;
    }
    ::vitreo::graphics::BackendDispatchCall dispatch{};
    dispatch.pipeline = kernel;
    dispatch.group_count_x = static_cast<u32>(invocations);
    dispatch.group_count_y = dispatch.group_count_z = 1;
    dispatch.threads_per_group_x = program.kernel->threads_x;
    dispatch.threads_per_group_y = program.kernel->threads_y;
    dispatch.threads_per_group_z = program.kernel->threads_z;
    std::vector<u32> push;
    if (!lowered_bind_cbs(st, dispatch, D3D12_SHADER_VISIBILITY_GEOMETRY, program.kernel,
                  push)) {
        return false;
    }
    constexpr unsigned base = ::vitreo::graphics::BACKEND_GS_EXPANSION_BUFFER_BASE;
    dispatch.buffers[base + 0] = produced;
    dispatch.buffer_offsets[base + 0] = produced_offset;
    dispatch.buffers[base + 1] = expanded;
    dispatch.buffers[base + 2] = counter;
    dispatch.buffers[base + 3] = produced_ids;
    if (!lowered_attach_counters(st, dispatch, D3D12_SHADER_VISIBILITY_GEOMETRY,
                         program.kernel)) {
        return false;
    }
    if (!f.m_backend.dispatch(dispatch)) return false;
    if (pso->stream_output.active) {
        if (invocations > 0xFFFFFFFFull ||
            !geometry_stream_out(
                f, *pso, expanded, counter, static_cast<u32>(invocations),
                program.vertices_per_invocation, kept,
                so_statistics_record(st))) {
            d3d12_dropped("geometry stream output was not recorded");
            return false;
        }
    }
    const u32 raster_stream = pso->stream_output.active
                                  ? pso->stream_output.rasterized_stream
                                  : 0u;
    const bool rasterize =
        raster_stream != D3D12_SO_NO_RASTERIZED_STREAM &&
        !program.passthrough_msl.empty() &&
        raster_stream < D3D12_SO_STREAM_COUNT &&
        (program.stream_mask & (1u << raster_stream)) != 0;
    // GSInvocations, GSPrimitives of every stream, and the rasterized
    // stream's clipper counts.
    if (invocations <= 0xFFFFFFFFull) {
        count_geometry(st, static_cast<u32>(invocations), counter, expanded,
                       rasterize && !rasterization_disabled(st));
    } else {
        statistics_unmeasured(st, kLoweredCounters,
                              "a geometry expansion of more than 2^32 "
                              "invocations");
    }
    const GeometryExpansion expansion{expanded, counter, invocations, rasterize};
    if (hoist_geometry_ != nullptr) {
        // hoist_expansions: the draw itself records the rest.
        *hoist_geometry_ = expansion;
        return true;
    }
    return lowered_geometry_raster(s, expansion);
}

/// lowered_draw_produced: the draw of what the geometry kernel wrote.
bool Replayer::lowered_geometry_raster(LoweredDraw& s, const GeometryExpansion& expansion) {
    if (!expansion.rasterize) return true;
    ReplayState& st = s.st;
    PipelineState*& pso = s.pso;
    ::vitreo::graphics::BackendBuffer* const expanded = expansion.expanded;
    ::vitreo::graphics::BackendBuffer* const counter = expansion.counter;
    const u64 invocations = expansion.invocations;
    // Tier 3 with no stage before the rasterizer reading SV_ViewID: the
    // expansion ran once, each view draws it.
    return lowered_at_stage(s, kViRaster, [&]() -> bool {
    const PipelineState::GeometryProgram& gprogram = pso->geometry;
    if (pso->raster.active) {
        // Whole output primitives of 1, 2 or 3 vertices per region.
        const u32 per_primitive = gprogram.output_topology == 1u   ? 1u
                                  : gprogram.output_topology == 3u ? 2u
                                                                   : 3u;
        return lowered_raster_pass(st, gprogram.passthrough_msl, pso->geometry.passthrough,
                           expanded, 0, counter,
                           invocations * gprogram.vertices_per_invocation /
                               per_primitive,
                           nullptr, 0);
    }
    const std::shared_ptr<::vitreo::graphics::BackendBuffer> statistics =
        statistics_record(st);
    const ::vitreo::graphics::BackendPrimitiveTopology topology =
        list_topology(gprogram.output_topology);
    ::vitreo::graphics::BackendPipeline* pipeline =
        statistics ? f.passthrough_variant(
                         *pso, gprogram.passthrough_msl,
                         pso->geometry_statistics_passthrough, topology, true)
                   : f.passthrough_variant(*pso, gprogram.passthrough_msl,
                                           pso->geometry.passthrough, topology);
    if (pipeline == nullptr) return false;
    ::vitreo::graphics::BackendDrawCall draw{};
    draw.binds_samplers = draw.binds_textures = false;  // they are in the tables
    draw.pipeline = pipeline;
    draw.topology = topology;
    draw.vertex_count = static_cast<u32>(invocations *
                                         gprogram.vertices_per_invocation);
    draw.instance_count = 1;
    draw.vertex_srv_buffers[0] = expanded;
    draw.vertex_srv_buffers[1] = counter;
    // The pass-through's push block: its depth offset (0) and the
    // render-target array index rule (kLayerStateOffset).
    std::vector<u32> passthrough_push(::vitreo::graphics::kPushBlockBytes / 4, 0u);
    passthrough_push[::vitreo::graphics::kLayerStateOffset / 4] = st.layer_limit;
    passthrough_push[::vitreo::graphics::kLayerStateOffset / 4 + 1] = st.layer_addend;
    draw.vertex_constants = passthrough_push.data();
    draw.vertex_constants_size = passthrough_push.size() * sizeof(u32);
    std::vector<u32> pixel_push;
    if (!bind_stage(st, STAGE_PIXEL, pso->ps, draw.fragment_descriptor_tables,
                    pixel_push)) {
        return false;
    }
    draw.fragment_constants = pixel_push.data();
    draw.fragment_constants_size = pixel_push.size() * sizeof(u32);
    if (statistics) {
        draw.fragment_statistics_buffer = statistics.get();
        lowered_note_uncounted_pixels(s);
    }
    submit_draw(st, draw);
    return true;
    });
}

/// draw_lowered: the vertex capture of instance @p instance of a draw the
/// CPU assembled (false: the draw stops).
bool Replayer::lowered_capture_instance(LoweredDraw& s, u32 instance) {
    ReplayState& st = s.st;
    const bool indexed = s.indexed;
    const cmd::DrawIndexed& d = s.d;
    PipelineState*& pso = s.pso;
    ::vitreo::graphics::BackendPipeline* const capture = s.capture;
    ::vitreo::graphics::BackendBuffer* const records = s.records;
    const u64 record_bytes = s.record_bytes;
    ::vitreo::graphics::BackendBuffer* const capture_ib = s.capture_ib;
    const std::vector<u32>& capture_indices = s.capture_indices;
    ::vitreo::graphics::BackendTexture2D* const target = s.target;
    const auto bind_vertices = [&](::vitreo::graphics::BackendDrawCall& call,
                                   u32 instance) {
        return bind_vertex_streams(st, call, true, d.start_instance, instance);
    };
    ::vitreo::graphics::BackendDrawCall capture_draw{};
    capture_draw.binds_samplers = capture_draw.binds_textures = false;  // they are in the tables
    capture_draw.pipeline = capture;
    // A capture runs every vertex once. Metal drops the tail of an
    // incomplete primitive, and adjacency has no topology here; the
    // expansion assembles primitives from the id list (as D3D11's
    // capture does).
    capture_draw.topology = ::vitreo::graphics::BackendPrimitiveTopology::PointList;
    capture_draw.vertex_capture_buffer = records;
    capture_draw.vertex_capture_buffer_offset = record_bytes * instance;
    if (!bind_vertices(capture_draw, instance)) return false;
    if (indexed) {
        capture_draw.index_buffer = capture_ib;
        capture_draw.index_32bit = true;
        capture_draw.index_count = static_cast<u32>(capture_indices.size());
        capture_draw.base_vertex = d.base_vertex;
    } else {
        capture_draw.vertex_count = d.index_count;
        capture_draw.first_vertex = d.start_index;
    }
    capture_draw.instance_count = 1;
    capture_draw.first_instance = d.start_instance + instance;
    std::vector<u32> vertex_push;
    if (uses_lowered_tables(pso->vs)) {
        if (!bind_stage(st, STAGE_VERTEX, pso->vs,
                        capture_draw.vertex_descriptor_tables,
                        vertex_push)) {
            return false;
        }
    } else if (!bind_flat_constants(
                   st, D3D12_SHADER_VISIBILITY_VERTEX, pso->vs,
                   capture_draw.vertex_constant_buffers,
                   capture_draw.vertex_constant_buffer_offsets,
                   vertex_push)) {
        return false;
    }
    // The capture draws instance `instance` alone (first instance start +
    // instance): SV_InstanceID adds it back (kInstanceIdBiasOffset), and
    // SV_StartInstanceLocation subtracts it from the base instance.
    if (vertex_push.size() * 4 < ::vitreo::graphics::kPushBlockBytes) {
        vertex_push.resize(::vitreo::graphics::kPushBlockBytes / 4, 0u);
    }
    vertex_push[::vitreo::graphics::kInstanceIdBiasOffset / 4] = instance;
    capture_draw.vertex_constants = vertex_push.data();
    capture_draw.vertex_constants_size = vertex_push.size() * sizeof(u32);
    ::vitreo::graphics::BackendRenderPassDesc pass{};
    pass.color_targets[0] = target;
    pass.preserve_color_contents = true;
    auto render_pass = f.m_backend.create_render_pass_standalone(pass);
    if (!render_pass || !render_pass->valid() ||
        !render_pass->draw(capture_draw) || !render_pass->end()) {
        d3d12_dropped("geometry / tessellation draw: the capture was not "
                   "submitted");
        return false;
    }
    return true;
}

/// draw_lowered: a vertex shader's cull-distance pass C over one
/// instance's primitives (false: the draw stops).
bool Replayer::lowered_vertex_cull_pass(LoweredDraw& s, u32 record_offset) {
    ReplayState& st = s.st;
    PipelineState*& pso = s.pso;
    const u32 group = s.group;
    const u32 primitives = s.primitives;
    ::vitreo::graphics::BackendBuffer* const records = s.records;
    ::vitreo::graphics::BackendBuffer* const id_buffer = s.id_buffer;
    // Pass C over this instance's primitives: vertex v draws record
    // ids[v], and a primitive with one cull distance negative at all
    // its vertices is moved outside the clip volume.
    if (pipeline_statistics_open(st)) {
        statistics_unmeasured(
            st, (1u << ::vitreo::graphics::STAT_C_INVOCATIONS) |
                    (1u << ::vitreo::graphics::STAT_C_PRIMITIVES) |
                    (1u << ::vitreo::graphics::STAT_PS_INVOCATIONS),
            "the clipper and pixel counts of a vertex shader's "
            "cull-distance pass");
    }
    const ::vitreo::graphics::BackendPrimitiveTopology topology =
        group == 1u   ? ::vitreo::graphics::BackendPrimitiveTopology::PointList
        : group == 2u ? ::vitreo::graphics::BackendPrimitiveTopology::LineList
                      : ::vitreo::graphics::BackendPrimitiveTopology::TriangleList;
    ::vitreo::graphics::BackendPipeline* pipeline = f.passthrough_variant(
        *pso, pso->vertex_cull.vertex_msl, pso->vertex_cull.pipeline,
        topology);
    if (pipeline == nullptr) return false;
    ::vitreo::graphics::BackendDrawCall draw{};
    draw.binds_samplers = draw.binds_textures = false;  // they are in the tables
    draw.pipeline = pipeline;
    draw.topology = topology;
    draw.vertex_count = primitives * group;
    draw.instance_count = 1;
    if (s.resolved) {
        // GPU-assembled: the ids buffer holds the primitives the resolve
        // counted, not `primitives` (its capacity); draw only those.
        draw.indirect.buffer = s.resolved.get();
        draw.indirect.offset = ::vitreo::graphics::IA_RESOLVED_PASS_ARGS *
                               static_cast<unsigned>(sizeof(u32));
    }
    draw.vertex_srv_buffers[0] = records;
    draw.vertex_srv_buffer_offsets[0] = record_offset;
    draw.vertex_srv_buffers[1] = id_buffer;
    draw.vertex_srv_buffer_offsets[1] = s.id_offset;
    // The pass-through's push block (see the geometry pass-through).
    std::vector<u32> passthrough_push(::vitreo::graphics::kPushBlockBytes / 4, 0u);
    passthrough_push[::vitreo::graphics::kLayerStateOffset / 4] = st.layer_limit;
    passthrough_push[::vitreo::graphics::kLayerStateOffset / 4 + 1] = st.layer_addend;
    draw.vertex_constants = passthrough_push.data();
    draw.vertex_constants_size = passthrough_push.size() * sizeof(u32);
    std::vector<u32> pixel_push;
    if (pso->ps->present &&
        !bind_stage(st, STAGE_PIXEL, pso->ps,
                    draw.fragment_descriptor_tables, pixel_push)) {
        return false;
    }
    draw.fragment_constants = pixel_push.data();
    draw.fragment_constants_size = pixel_push.size() * sizeof(u32);
    submit_draw(st, draw);
    return true;
}

/// lowered_tessellate: the memory of one instance's patches and the control
/// words of their hull kernel.
bool Replayer::lowered_tess_begin(LoweredDraw& s, LoweredTess& t, u32& hull_runs) {
    constexpr u64 kMaxBytes = 256ull << 20;
    ReplayState& st = s.st;
    PipelineState*& pso = s.pso;
    const u32 primitives = s.primitives;
    // A hull kernel run for a view after the first: "For the stages X
    // and later, view instances increase those stages' pipeline
    // statistics" (count_lowered_input counted the first).
    if (hull_runs++ > 0 && !s.resolved) {
        add_statistic(st, ::vitreo::graphics::STAT_HS_INVOCATIONS, primitives);
    }
    const PipelineState::TessellationProgram& program = pso->tessellation;
    t.hull = lowered_ensure(*pso, pso->tessellation.hull_pipeline, program.hull);
    ::vitreo::graphics::BackendComputePipeline* domain_kernel =
        lowered_ensure(*pso, pso->tessellation.domain_pipeline, program.domain_stage);
    if (t.hull == nullptr || domain_kernel == nullptr ||
        !f.tessellator_kernels(t.patch, t.scan)) {
        d3d12_dropped("tessellated draw: a kernel is unavailable");
        return false;
    }
    const u64 cp_bytes = static_cast<u64>(primitives) *
                         program.output_control_points * program.cp_record_vec4s *
                         16u;
    const u64 pc_bytes =
        static_cast<u64>(primitives) * program.pc_record_vec4s * 16u;
    const u64 factor_bytes =
        static_cast<u64>(primitives) * ::vitreo::graphics::kTessFactorWords * 4u;
    if (cp_bytes > kMaxBytes || pc_bytes > kMaxBytes) {
        d3d12_dropped("tessellated draw: a pass would exceed the size limit");
        return false;
    }
    const ::vitreo::graphics::tess::TessPatchBound bound{program.patch_points,
                                                         program.patch_indices};
    t.out_vertices = program.output_primitive == 1u   ? 1u
                             : program.output_primitive == 2u ? 2u
                                                              : 3u;
    t.ds_vec4s =
        static_cast<u32>(std::max<usize>(program.domain_records.size(), 1));
    t.point_capacity =
        primitives * std::max(bound.points, 1u);
    t.index_capacity =
        primitives * std::max(bound.indices, 1u);
    const u64 point_bytes = static_cast<u64>(t.point_capacity) * 16u;
    const u64 index_bytes =
        (static_cast<u64>(t.index_capacity) + t.index_capacity / t.out_vertices + 1u) *
        4u;
    const u64 domain_bytes =
        static_cast<u64>(t.point_capacity) * t.ds_vec4s * 16u;
    if (point_bytes > kMaxBytes || index_bytes > kMaxBytes ||
        domain_bytes > kMaxBytes) {
        d3d12_dropped("tessellated draw: a pass would exceed the size limit");
        return false;
    }
    std::array<u32, ::vitreo::graphics::kHullControlWords> hull_control{};
    hull_control[1] = 2u;
    hull_control[4] = s.group;
    hull_control[5] = program.cp_record_vec4s;
    hull_control[6] = program.pc_record_vec4s;
    if (s.resolved) {
        // GPU-counted patches: those past [9] return, SV_PrimitiveID is
        // the patch modulo [10] (both copied from the resolve below).
        hull_control[::vitreo::graphics::kHullControlFlags] = 3u;
    }
    // What the kernels write and the draw reads is sized for the most the
    // patches can make: tens of megabytes a draw. The scratch is reused by
    // every draw (new memory costs the GPU a mapping, over 1 ms a draw).
    const bool pooled = tessellation_pooled(st);
    const auto storage = [&](u64 bytes, u64& offset) -> ::vitreo::graphics::BackendBuffer* {
        ::vitreo::graphics::BackendBuffer* buffer = nullptr;
        bytes = std::max<u64>(bytes, 16u);
        if (pooled && lowered_scratch(bytes, buffer, offset)) return buffer;
        offset = 0;
        return lowered_make(s, bytes, nullptr, false);
    };
    t.cp_out = storage(cp_bytes, t.cp_offset);
    t.pc_out = storage(pc_bytes, t.pc_offset);
    t.factors = storage(factor_bytes, t.factors_offset);
    t.hull_words = lowered_make_small(s, hull_control.data(), sizeof(hull_control));
    t.counts = storage(static_cast<u64>(primitives) * 8u, t.counts_offset);
    t.points = storage(point_bytes, t.points_offset);
    t.connectivity = storage(index_bytes, t.connectivity_offset);
    t.domain_records = storage(domain_bytes, t.domain_offset);
    std::array<u32, ::vitreo::graphics::tess::TESS_BLOCK_WORDS> block_init{};
    block_init[::vitreo::graphics::kDomainControlCpStride] = program.cp_record_vec4s;
    block_init[::vitreo::graphics::kDomainControlPcStride] = program.pc_record_vec4s;
    t.block = lowered_make_small(s, block_init.data(), sizeof(block_init));
    t.args = lowered_make_small(s, nullptr, 0);
    static_assert(sizeof(hull_control) <= Frontend::kLoweredSmallBytes &&
                  sizeof(block_init) <= Frontend::kLoweredSmallBytes &&
                  ::vitreo::graphics::tess::TESS_ARGS_WORDS * sizeof(u32) <=
                      Frontend::kLoweredSmallBytes);
    if (t.cp_out == nullptr || t.pc_out == nullptr || t.factors == nullptr ||
        t.hull_words == nullptr || t.counts == nullptr || t.points == nullptr ||
        t.connectivity == nullptr || t.domain_records == nullptr || t.block == nullptr ||
        t.args == nullptr) {
        return false;
    }
    // {all patches, patches of an instance}: neighbours in both blocks.
    static_assert(::vitreo::graphics::IA_RESOLVED_PRIMITIVES_PER_INSTANCE ==
                      ::vitreo::graphics::IA_RESOLVED_PRIMITIVES + 1 &&
                  ::vitreo::graphics::kHullControlPatchesPerInstance ==
                      ::vitreo::graphics::kHullControlPatchLimit + 1);
    return !s.resolved ||
           f.m_backend.copy_buffer_region(
               t.hull_words, ::vitreo::graphics::kHullControlPatchLimit * 4u,
               s.resolved.get(), ::vitreo::graphics::IA_RESOLVED_PRIMITIVES * 4u, 8u);
}

/// lowered_tessellate: the control points, patch constants and factors.
bool Replayer::lowered_tess_hull(LoweredDraw& s, const LoweredTess& t, u32 record_offset) {
    ReplayState& st = s.st;
    const PipelineState::TessellationProgram& program = s.pso->tessellation;
    ::vitreo::graphics::BackendDispatchCall hull_call{};
    hull_call.pipeline = t.hull;
    hull_call.group_count_x = s.primitives;
    hull_call.group_count_y = hull_call.group_count_z = 1;
    hull_call.threads_per_group_x = program.hull->threads_x;
    hull_call.threads_per_group_y = program.hull->threads_y;
    hull_call.threads_per_group_z = program.hull->threads_z;
    std::vector<u32> hull_push;
    if (!lowered_bind_cbs(st, hull_call, D3D12_SHADER_VISIBILITY_HULL, program.hull,
                  hull_push)) {
        return false;
    }
    constexpr unsigned base = ::vitreo::graphics::BACKEND_GS_EXPANSION_BUFFER_BASE;
    hull_call.buffers[base + 0] = s.records;
    hull_call.buffer_offsets[base + 0] = record_offset;
    hull_call.buffers[base + 1] = t.cp_out;
    hull_call.buffer_offsets[base + 1] = t.cp_offset;
    hull_call.buffers[base + 2] = t.hull_words;
    hull_call.buffers[base + 3] = s.id_buffer;
    hull_call.buffer_offsets[base + 3] = s.id_offset;
    hull_call.buffers[base + 4] = t.pc_out;
    hull_call.buffer_offsets[base + 4] = t.pc_offset;
    hull_call.buffers[base + 5] = t.factors;
    hull_call.buffer_offsets[base + 5] = t.factors_offset;
    if (!lowered_attach_counters(st, hull_call, D3D12_SHADER_VISIBILITY_HULL,
                         program.hull)) {
        return false;
    }
    hull_call.independent_group = independent_group_;
    return f.m_backend.dispatch(hull_call);
}

/// lowered_tessellate: the tessellator over every patch: its counts (mode 0),
/// or its points and indices where the scan put them (mode 1).
bool Replayer::lowered_tess_patches(LoweredDraw& s, const LoweredTess& t, u32 mode) {
    const PipelineState::TessellationProgram& program = s.pso->tessellation;
    ::vitreo::graphics::BackendBuffer* const resolved = s.resolved.get();
    ::vitreo::graphics::tess::TessPatchParams params{};
    params.mode = mode;
    params.domain = program.tess_domain;
    params.partitioning = program.partitioning;
    params.output_primitive = program.output_primitive;
    params.patches = s.primitives;
    params.patches_per_instance = s.primitives;
    // GPU-counted: patches past the resolved count are empty, and the
    // per-instance count comes from the same block ({all, per instance}
    // are its first two words).
    params.count_mode = resolved != nullptr ? 1u : 0u;
    params.write_primitive_ids = s.pso->geometry.active ? 1u : 0u;
    params.factor_words = ::vitreo::graphics::kTessFactorWords;
    params.point_capacity = t.point_capacity;
    params.index_capacity = t.index_capacity;
    ::vitreo::graphics::BackendDispatchCall call{};
    call.pipeline = t.patch;
    call.threads_per_group_x = 32;
    call.group_count_x = (s.primitives + 31u) / 32u;
    call.group_count_y = call.group_count_z = 1;
    call.constants = &params;
    call.constants_size = sizeof(params);
    const auto bind = [&](unsigned index, ::vitreo::graphics::BackendBuffer* buffer, u64 offset) {
        call.buffers[index] = buffer;
        call.buffer_offsets[index] = offset;
    };
    bind(::vitreo::graphics::tess::TESS_FACTORS_INDEX, t.factors, t.factors_offset);
    bind(::vitreo::graphics::tess::TESS_COUNTS_INDEX, t.counts, t.counts_offset);
    bind(::vitreo::graphics::tess::TESS_POINTS_INDEX, t.points, t.points_offset);
    bind(::vitreo::graphics::tess::TESS_INDICES_INDEX, t.connectivity, t.connectivity_offset);
    bind(::vitreo::graphics::tess::TESS_PRIMITIVE_IDS_INDEX, t.connectivity,
         t.connectivity_offset + u64{t.index_capacity} * 4u);
    static_assert(::vitreo::graphics::IA_RESOLVED_PRIMITIVES == 0 &&
                  ::vitreo::graphics::IA_RESOLVED_PRIMITIVES_PER_INSTANCE == 1);
    bind(::vitreo::graphics::tess::TESS_PATCH_COUNT_INDEX, resolved != nullptr ? resolved : t.counts,
         resolved != nullptr ? 0u : t.counts_offset);
    call.independent_group = independent_group_;
    return f.m_backend.dispatch(call);
}

/// lowered_tessellate: where each patch's points and indices start, and the
/// arguments of the draw.
bool Replayer::lowered_tess_scan(LoweredDraw& s, const LoweredTess& t) {
    ::vitreo::graphics::tess::TessScanParams params{};
    params.patches = s.primitives;
    params.vertices_per_primitive = t.out_vertices;
    params.point_capacity = t.point_capacity;
    params.index_capacity = t.index_capacity;
    ::vitreo::graphics::BackendDispatchCall call{};
    call.pipeline = t.scan;
    call.threads_per_group_x = ::vitreo::graphics::tess::TESS_SCAN_THREADS;
    call.group_count_x = call.group_count_y = call.group_count_z = 1;
    call.constants = &params;
    call.constants_size = sizeof(params);
    call.buffers[::vitreo::graphics::tess::TESS_SCAN_COUNTS_INDEX] = t.counts;
    call.buffer_offsets[::vitreo::graphics::tess::TESS_SCAN_COUNTS_INDEX] = t.counts_offset;
    call.buffers[::vitreo::graphics::tess::TESS_SCAN_BLOCK_INDEX] = t.block;
    call.buffers[::vitreo::graphics::tess::TESS_SCAN_ARGS_INDEX] = t.args;
    call.independent_group = independent_group_;
    return f.m_backend.dispatch(call);
}

/// draw_lowered: the hull kernel and the software tessellator over one
/// instance's patches, then lowered_domain (per view at kViDomain).
bool Replayer::lowered_tessellate(LoweredDraw& s, u32 record_offset, u32& hull_runs) {
    LoweredTess t{};
    return lowered_tess_begin(s, t, hull_runs) && lowered_tess_hull(s, t, record_offset) &&
           lowered_tess_patches(s, t, 0) && lowered_tess_scan(s, t) &&
           lowered_tess_patches(s, t, 1) &&
           lowered_at_stage(s, kViDomain, [&]() -> bool { return lowered_domain(s, t); });
}

/// lowered_tessellate: the domain kernel of a view and what follows it.
bool Replayer::lowered_domain(LoweredDraw& s, const LoweredTess& t) {
    constexpr unsigned base = ::vitreo::graphics::BACKEND_GS_EXPANSION_BUFFER_BASE;
    ReplayState& st = s.st;
    PipelineState*& pso = s.pso;
    std::vector<std::unique_ptr<::vitreo::graphics::BackendBuffer>>& kept = s.kept;
    const u32 point_capacity = t.point_capacity;
    const u32 index_capacity = t.index_capacity;
    const u32 out_vertices = t.out_vertices;
    const u32 ds_vec4s = t.ds_vec4s;
    ::vitreo::graphics::BackendBuffer* const cp_out = t.cp_out;
    ::vitreo::graphics::BackendBuffer* const pc_out = t.pc_out;
    ::vitreo::graphics::BackendBuffer* const points = t.points;
    ::vitreo::graphics::BackendBuffer* const connectivity = t.connectivity;
    ::vitreo::graphics::BackendBuffer* const domain_records = t.domain_records;
    ::vitreo::graphics::BackendBuffer* const block = t.block;
    ::vitreo::graphics::BackendBuffer* const args = t.args;
    // The view's domain kernel (translated with its SV_ViewID).
    const PipelineState::TessellationProgram& vprogram = pso->tessellation;
    ::vitreo::graphics::BackendComputePipeline* vdomain =
        lowered_ensure(*pso, pso->tessellation.domain_pipeline, vprogram.domain_stage);
    if (vdomain == nullptr) return false;
            ::vitreo::graphics::BackendDispatchCall domain_call{};
            domain_call.pipeline = vdomain;
            domain_call.threads_per_group_x = ::vitreo::graphics::kDomainComputeThreads;
            domain_call.group_count_x =
                (point_capacity + ::vitreo::graphics::kDomainComputeThreads - 1u) /
                ::vitreo::graphics::kDomainComputeThreads;
            domain_call.group_count_y = domain_call.group_count_z = 1;
            std::vector<u32> domain_push;
            if (!lowered_bind_cbs(st, domain_call, D3D12_SHADER_VISIBILITY_DOMAIN,
                          vprogram.domain_stage,
                          domain_push)) {
                return false;
            }
            domain_call.buffers[base + 0] = points;
            domain_call.buffer_offsets[base + 0] = t.points_offset;
            domain_call.buffers[base + 1] = cp_out;
            domain_call.buffer_offsets[base + 1] = t.cp_offset;
            domain_call.buffers[base + 2] = block;
            domain_call.buffers[base + 3] = domain_records;
            domain_call.buffer_offsets[base + 3] = t.domain_offset;
            domain_call.buffers[base + 4] = pc_out;
            domain_call.buffer_offsets[base + 4] = t.pc_offset;
            if (!lowered_attach_counters(st, domain_call, D3D12_SHADER_VISIBILITY_DOMAIN,
                                 vprogram.domain_stage)) {
                return false;
            }
            domain_call.independent_group = independent_group_;
            if (!f.m_backend.dispatch(domain_call)) return false;
            // hoist_expansions: the draw itself records the rest.
            if (hoist_tess_) return true;
            // DSInvocations, and the clipper counts when the domain shader's
            // vertices are what the rasterizer gets.
            count_tessellation(
                st, out_vertices, index_capacity, block, connectivity,
                domain_records, ds_vec4s,
                !pso->geometry.active &&
                    !(pso->stream_output.active &&
                      pso->stream_output.rasterized_stream != 0) &&
                    !rasterization_disabled(st));

            if (pso->stream_output.active && !pso->geometry.active) {
                if (!domain_stream_out(f, *pso, vprogram.output_primitive,
                                       domain_records, ds_vec4s, connectivity, block,
                                       index_capacity, kept,
                                       so_statistics_record(st))) {
                    d3d12_dropped("domain stream output was not recorded");
                    return false;
                }
            }

            if (pso->geometry.active) {
                if (!lowered_at_stage(s, kViGeometry, [&]() {
                        return lowered_draw_produced(s, 
                            domain_records, 0, connectivity, out_vertices,
                            index_capacity / out_vertices, block,
                            ::vitreo::graphics::tess::TESS_BLOCK_PRIMITIVES * sizeof(u32),
                            true, index_capacity);
                    })) {
                    d3d12_dropped("tessellated draw: the geometry expansion was not "
                               "submitted");
                    return false;
                }
                return true;
            }
            // RasterizedStream 0 is the domain shader's only stream. The draw
            // uses the passthrough built with the pipeline. Every other index,
            // including D3D12_SO_NO_RASTERIZED_STREAM, stops after the repack.
            if (pso->stream_output.active &&
                pso->stream_output.rasterized_stream != 0) {
                return true;
            }
            return lowered_tess_raster(s, t);
}

bool Replayer::lowered_tess_raster(LoweredDraw& s, const LoweredTess& t) {
    ReplayState& st = s.st;
    PipelineState*& pso = s.pso;
    const u32 index_capacity = t.index_capacity;
    const u32 out_vertices = t.out_vertices;
    ::vitreo::graphics::BackendBuffer* const connectivity = t.connectivity;
    ::vitreo::graphics::BackendBuffer* const domain_records = t.domain_records;
    ::vitreo::graphics::BackendBuffer* const block = t.block;
    ::vitreo::graphics::BackendBuffer* const args = t.args;
            // Tier 3, no stage reading SV_ViewID before the rasterizer:
            // each view draws the domain shader's vertices.
            const auto tess_raster = [&]() -> bool {
            const PipelineState::TessellationProgram& rprogram = pso->tessellation;
            if (pso->raster.active) {
                if (!lowered_raster_pass(st, rprogram.passthrough_msl,
                                 pso->tessellation.passthrough, domain_records, 0,
                                 connectivity, index_capacity / out_vertices, block,
                                 ::vitreo::graphics::tess::TESS_BLOCK_PRIMITIVES)) {
                    d3d12_dropped("raster-emulated tessellated draw: pass C was not "
                               "submitted");
                }
                return true;
            }
            const std::shared_ptr<::vitreo::graphics::BackendBuffer> statistics =
                statistics_record(st);
            const ::vitreo::graphics::BackendPrimitiveTopology topology =
                out_vertices == 1u   ? ::vitreo::graphics::BackendPrimitiveTopology::PointList
                : out_vertices == 2u ? ::vitreo::graphics::BackendPrimitiveTopology::LineList
                                     : ::vitreo::graphics::BackendPrimitiveTopology::TriangleList;
            ::vitreo::graphics::BackendPipeline* pipeline =
                statistics ? f.passthrough_variant(
                                 *pso, rprogram.passthrough_msl,
                                 pso->domain_statistics_passthrough, topology, true)
                           : f.passthrough_variant(*pso, rprogram.passthrough_msl,
                                                   pso->tessellation.passthrough,
                                                   topology);
            if (pipeline == nullptr) return false;
            ::vitreo::graphics::BackendDrawCall raster{};
            raster.binds_samplers = raster.binds_textures = false;  // they are in the tables
            raster.pipeline = pipeline;
            raster.topology = topology;
            raster.vertex_srv_buffers[0] = domain_records;
            raster.vertex_srv_buffer_offsets[0] = t.domain_offset;
            raster.instance_count = 1;
            if (rprogram.passthrough_through_index_list) {
                // Cull distances: one vertex per index-list entry, the list at
                // t1. The indexed argument block {count, 1, 0, 0, 0} reads as
                // the non-indexed {count, 1, 0, 0}.
                raster.vertex_srv_buffers[1] = connectivity;
                raster.vertex_srv_buffer_offsets[1] = t.connectivity_offset;
                raster.vertex_count = index_capacity;
            } else {
                raster.vertex_srv_buffers[1] = domain_records;
                raster.vertex_srv_buffer_offsets[1] = t.domain_offset;
                raster.index_buffer = connectivity;
                raster.index_buffer_offset = t.connectivity_offset;
                raster.index_32bit = true;
                raster.index_count = index_capacity;
                // The scan emits start 0 and bounds its count by index_capacity.
                raster.indirect_index_span_proven = true;
            }
            raster.indirect.buffer = args;
            raster.indirect.offset =
                ::vitreo::graphics::tess::TESS_ARGS_DRAW * static_cast<unsigned>(sizeof(u32));
            // The pass-through's push block (see the geometry pass-through).
            std::vector<u32> passthrough_push(::vitreo::graphics::kPushBlockBytes / 4, 0u);
            passthrough_push[::vitreo::graphics::kLayerStateOffset / 4] = st.layer_limit;
            passthrough_push[::vitreo::graphics::kLayerStateOffset / 4 + 1] = st.layer_addend;
            raster.vertex_constants = passthrough_push.data();
            raster.vertex_constants_size = passthrough_push.size() * sizeof(u32);
            std::vector<u32> pixel_push;
            if (!bind_stage(st, STAGE_PIXEL, pso->ps, raster.fragment_descriptor_tables,
                            pixel_push)) {
                return false;
            }
            raster.fragment_constants = pixel_push.data();
            raster.fragment_constants_size = pixel_push.size() * sizeof(u32);
            if (statistics) {
                raster.fragment_statistics_buffer = statistics.get();
                lowered_note_uncounted_pixels(s);
            }
            submit_draw(st, raster);
            return true;
            };
            return lowered_at_stage(s, kViRaster, tess_raster);
}

void Replayer::hoist_expansions(
    std::vector<std::pair<const Command*, ReplayState>>& drawn) {
    // Resolves first (hoist_window, which captures a geometry-shader draw
    // too), then every capture, then every expansion: the draws of a run
    // read nothing of one another, so their steps may trade places. Each
    // step of the tessellated ones runs for all of them at once and shares
    // its encoder, with one barrier before the next step.
    const auto prepared = [&](const Command* command) -> HoistedDraw* {
        const auto found = hoisted_.find(command);
        return found != hoisted_.end() ? &found->second : nullptr;
    };
    const auto lowered = [](ReplayState& st, const Command* command, const HoistedSlice& slice) {
        LoweredDraw s{st, std::holds_alternative<cmd::DrawIndexed>(*command), slice.part,
                      &slice.args, st.pso, st.pso};
        const GraphicsState& gs = st.pso->graphics;
        for (u32 stream = 0; stream < gs.stream_count; ++stream) {
            s.strides[stream] = st.vbs[gs.stream_slot[stream]].stride;
        }
        return s;
    };
    const u32 replications = next_independent_group();
    bool replicated = true;
    for (const IdReplication& ids : hoist_replications_) {
        replicated = replicate_ids(ids, replications) && replicated;
    }
    hoist_replications_.clear();
    for (auto& [command, st] : drawn) {
        if (st.pso->geometry.active) continue;
        HoistedDraw* const draw = prepared(command);
        current_command_ = command;
        draw->complete = replicated;
        for (HoistedSlice& slice : draw->slices) {
            const LoweredDraw s = lowered(st, command, slice);
            if (!capture_on_gpu(st, s.indexed, s.strides, slice.records,
                                slice.records_base - ::vitreo::graphics::CAPTURE_HEADER_BYTES,
                                slice.resolved.get())) {
                draw->complete = false;
            }
        }
        if (!draw->complete) hoisted_.erase(command);
    }
    const auto take = [](LoweredDraw& s, HoistedSlice& slice) {
        s.primitives = slice.primitives;
        s.records = slice.records;
        s.id_buffer = slice.id_buffer;
        s.id_offset = slice.id_offset;
        s.resolved = slice.resolved;
        s.kept = std::move(slice.kept);
        s.small = std::move(slice.small);
        s.known_per_instance = slice.known_per_instance;
    };
    const auto give = [](LoweredDraw& s, HoistedSlice& slice) {
        slice.kept = std::move(s.kept);
        slice.small = std::move(s.small);
    };
    // The slices of the tessellated draws, in the order of the draws.
    struct Expansion {
        const Command* command;
        HoistedDraw* draw;
        HoistedSlice* slice;
        LoweredDraw s;
        LoweredTess t{};
        u32 hull_runs{0};
    };
    std::vector<Expansion> run;
    for (auto& [command, st] : drawn) {
        HoistedDraw* const draw = prepared(command);
        if (draw == nullptr) continue;
        current_command_ = command;
        for (HoistedSlice& slice : draw->slices) {
            LoweredDraw s = lowered(st, command, slice);
            s.tess = st.pso->tessellation.active;
            if (!lowered_input_topology(s)) {
                draw->complete = false;
                break;
            }
            take(s, slice);
            if (s.tess) {
                run.push_back({command, draw, &slice, std::move(s)});
                continue;
            }
            GeometryExpansion expanded{};
            hoist_geometry_ = &expanded;
            const bool recorded = lowered_draw_produced(
                s, s.records, slice.records_base, s.id_buffer, s.group, s.primitives,
                s.resolved.get(), ::vitreo::graphics::IA_RESOLVED_PRIMITIVES * 4u, false, 0);
            hoist_geometry_ = nullptr;
            if (recorded) slice.geometry = expanded;
            give(s, slice);
            if (!recorded) draw->complete = false;
        }
    }
    const auto step = [&](const auto& body) {
        independent_group_ = next_independent_group();
        for (Expansion& e : run) {
            if (!e.draw->complete) continue;
            current_command_ = e.command;
            if (!body(e)) e.draw->complete = false;
        }
        independent_group_ = 0;
    };
    if (!run.empty()) {
        step([&](Expansion& e) { return lowered_tess_begin(e.s, e.t, e.hull_runs); });
        step([&](Expansion& e) { return lowered_tess_hull(e.s, e.t, e.slice->records_base); });
        step([&](Expansion& e) { return lowered_tess_patches(e.s, e.t, 0); });
        step([&](Expansion& e) { return lowered_tess_scan(e.s, e.t); });
        step([&](Expansion& e) { return lowered_tess_patches(e.s, e.t, 1); });
        hoist_tess_ = true;
        step([&](Expansion& e) { return lowered_domain(e.s, e.t); });
        hoist_tess_ = false;
    }
    for (Expansion& e : run) {
        e.slice->tess = e.t;
        give(e.s, *e.slice);
    }
    for (auto& [command, st] : drawn) {
        const HoistedDraw* const draw = prepared(command);
        if (draw != nullptr && !draw->complete) hoisted_.erase(command);
    }
}

void Replayer::draw_lowered(ReplayState& st, bool indexed,
                            const cmd::DrawIndexed& d,
                            const ::vitreo::graphics::BackendIndirectArgs* indirect) {
    // A draw hoist_window prepares is counted when it records pass C.
    if (hoist_prepare_ == nullptr && ::vitreo::graphics::frame_profile::enabled()) [[unlikely]] {
        const PipelineState* lowered = st.pso;
        ::vitreo::graphics::frame_profile::note_internal(
            lowered == nullptr                    ? "lowered:none"
            : lowered->tessellation.active        ? "lowered:tessellation"
            : lowered->geometry.active            ? "lowered:geometry"
            : lowered->raster.active              ? "lowered:raster"
            : lowered->vertex_cull.active         ? "lowered:vertex-cull"
            : !lowered->per_vertex_msl.empty()    ? "lowered:per-vertex"
                                                  : "lowered:adjacency");
    }
    if (indirect == nullptr && (d.instance_count == 0 || d.index_count == 0)) {
        return;
    }
    LoweredDraw s{st, indexed, d, indirect, st.pso, st.pso};
    PipelineState*& pso = s.pso;
    const GraphicsState& gs = pso->graphics;
    for (u32 stream = 0; stream < gs.stream_count; ++stream) {
        s.strides[stream] = st.vbs[gs.stream_slot[stream]].stride;
    }

    s.tess = pso->tessellation.active;
    const bool tess = s.tess;
    if (!lowered_input_topology(s)) return;

    s.record_vec4s =
        static_cast<u32>(std::max<usize>(pso->capture->capture_registers.size(), 1));
    // What the passes below read: the captured records (from
    // `records_offset` for instance 0, `record_bytes` apart), the primitive
    // keys, and how many primitives the passes are sized for. A GPU-
    // assembled draw (ExecuteIndirect) runs them once over every instance,
    // sized for `primitives` and stopped at the count `resolved` holds.
    s.loop_instances = d.instance_count;
    if (indirect != nullptr) {
        if (hoist_consume_ != nullptr) {
            // Prepared ahead of the render pass (hoist_window): the resolve
            // and capture already ran; only pass C is recorded here.
            HoistedSlice& slice = *hoist_consume_;
            s.primitives = slice.primitives;
            s.records = slice.records;
            s.id_buffer = slice.id_buffer;
            s.resolved = std::move(slice.resolved);
            s.kept = std::move(slice.kept);
            s.small = std::move(slice.small);
            if (slice.tess) {
                (void)lowered_tess_raster(s, *slice.tess);
                return;
            }
            if (slice.geometry) {
                if (!lowered_geometry_raster(s, *slice.geometry)) {
                    d3d12_dropped("geometry shader draw: the expansion was not drawn");
                }
                return;
            }
        } else if (lowered_known_ && assemble_known(s)) {
            // Counted here: nothing resolved, records and ids in place.
        } else if (!assemble_on_gpu(st, indexed, *indirect, s.group, s.assembly, tess,
                                    s.record_vec4s, s.strides, s.kept, s.primitives,
                                    s.records, s.id_buffer, s.resolved)) {
            return;
        }
        if (hoist_consume_ != nullptr) {
            s.records_base = hoist_consume_->records_base;
            s.id_offset = hoist_consume_->id_offset;
        } else {
            s.records_base = static_cast<u32>(lowered_records_offset_) +
                             ::vitreo::graphics::CAPTURE_HEADER_BYTES;
            s.id_offset = lowered_ids_offset_;
        }
        if (hoist_prepare_ != nullptr) {
            HoistedSlice slice;
            slice.part = d;
            slice.args = *indirect;
            slice.primitives = s.primitives;
            slice.records = s.records;
            slice.id_buffer = s.id_buffer;
            slice.records_base = s.records_base;
            slice.id_offset = s.id_offset;
            slice.resolved = std::move(s.resolved);
            slice.known_per_instance = s.known_per_instance;
            hoist_prepare_->bytes += slice.known_per_instance != 0 ? 0 : lowered_scratch_bytes_;
            slice.kept = std::move(s.kept);
            slice.small = std::move(s.small);
            hoist_prepare_->slices.push_back(std::move(slice));
            return;
        }
        s.loop_instances = 1;
    } else if (!lowered_assemble_cpu(s)) {
        return;
    }

    for (u32 instance = 0; instance < s.loop_instances; ++instance) {
        if (indirect == nullptr && !lowered_capture_instance(s, instance)) return;

        const u32 record_offset =
            s.records_base + static_cast<u32>(s.record_bytes * instance);
        if (!tess && !pso->geometry.active && pso->vertex_cull.active &&
            !pso->raster.active) {
            if (!lowered_vertex_cull_pass(s, record_offset)) return;
            continue;
        }
        if (!tess && !pso->geometry.active && !pso->raster.active) {
            // GetAttributeAtVertex over the vertex shader's own primitives,
            // or a tier-3 view-instanced vertex shader that does not read
            // SV_ViewID: list vertices through their record ids. The
            // clipper runs before the first view-dependent stage: once.
            count_clip(st, s.records, record_offset, s.id_buffer, s.primitives);
            if (!lowered_at_stage(s, kViRaster, [&]() {
                    return lowered_per_vertex_pass(s, s.records, record_offset, s.id_buffer,
                                           s.primitives);
                })) {
                d3d12_dropped("GetAttributeAtVertex draw: the pass-through was "
                           "not submitted");
                return;
            }
            continue;
        }
        if (!tess && !pso->geometry.active) {
            // Raster emulation of the vertex shader's own triangles (never
            // GPU-assembled: draw reads an indirect draw's counts first).
            // The clipper counts run over the captured records (the
            // geometry and domain paths count theirs in count_geometry /
            // count_tessellation).
            if (!rasterization_disabled(st)) {
                count_raster_clipper(st, s.primitives, s.id_buffer, s.records,
                                     record_offset, s.record_vec4s);
            }
            if (!lowered_at_stage(s, kViRaster, [&]() {
                    return lowered_raster_pass(st, pso->raster.vertex_msl, pso->raster.pipeline,
                                       s.records, record_offset, s.id_buffer,
                                       s.primitives, nullptr, 0);
                })) {
                d3d12_dropped("raster-emulated draw: pass C was not submitted");
                return;
            }
            continue;
        }
        if (!tess) {
            // A GPU-assembled draw: the kernel stops at the resolved
            // primitive count, and SV_PrimitiveID restarts with every
            // instance (D3D11.3 8.17) at the resolved per-instance count.
            if (!lowered_at_stage(s, kViGeometry, [&]() {
                    return lowered_draw_produced(s, s.records, record_offset, s.id_buffer, s.group,
                                         s.primitives, s.resolved.get(),
                                         ::vitreo::graphics::IA_RESOLVED_PRIMITIVES * 4u,
                                         false, 0);
                })) {
                d3d12_dropped("geometry shader draw: the expansion was not "
                           "submitted");
                return;
            }
            continue;
        }

        // Tessellation: the hull kernel and the software tessellator (T),
        // then the domain kernel and what follows it (D). Tier 3 loops the
        // views around T + D (a hull shader reading SV_ViewID), D (a domain
        // shader reading it) or the stages after (at_stage).
        u32 hull_runs = 0;
        const auto tessellate = [&]() -> bool {
            return lowered_tessellate(s, record_offset, hull_runs);
        };
        if (!lowered_at_stage(s, kViHull, tessellate)) return;
    }
}

bool Replayer::dispatch(ReplayState& st, const cmd::Dispatch& d,
                        const ::vitreo::graphics::BackendIndirectArgs* indirect,
                        const ClosedComputeBindingPlan* compute_bindings) {
    namespace fp = ::vitreo::graphics::frame_profile;
    const bool profiling = fp::enabled();
    if (profiling) [[unlikely]] {
        fp::add(fp::Counter::Dispatches);
    }
    PipelineState* pso = st.pso;
    if (f.m_stage_capturing && pso != nullptr) [[unlikely]] {
        char line[200];
        std::snprintf(line, sizeof(line), "exec %u DISPATCH digest %llx groups %ux%ux%u threads %ux%ux%u%s%s",
                      f.m_stage_executes + 1, static_cast<unsigned long long>(pso->cache_digest),
                      d.x, d.y, d.z, pso->cs->threads_x, pso->cs->threads_y, pso->cs->threads_z,
                      indirect != nullptr ? " indirect" : "",
                      st.predicated_off ? " PREDICATED-OFF" : "");
        f.m_stage_draws.emplace_back(line);
        if (f.m_stage_msl.size() < 2000 && !f.m_stage_msl.contains(pso->cache_digest)) {
            f.m_stage_msl[pso->cache_digest] =
                std::array<std::string, 3>{std::string(), std::string(), pso->cs->msl.str()};
        }
        char label[48];
        std::snprintf(label, sizeof(label), "disp-%llx",
                      static_cast<unsigned long long>(pso->cache_digest & 0xFFFFFFFF));
        f.stage_snapshot(label);
    }
    if (pso != nullptr && pso->compute) f.ensure_backend_built(*pso);
    if (pso == nullptr || !pso->compute || !pso->compute_pipeline) {
        d3d12_dropped("dispatch without a compute pipeline state: skipped");
        return false;
    }
    if (indirect == nullptr && (d.x == 0 || d.y == 0 || d.z == 0)) return false;
    if (compute_bindings != nullptr &&
        (f.m_stage_capturing || compute_bindings->pso_serial != pso->serial ||
         compute_bindings->root != st.roots[1])) {
        compute_bindings = nullptr;
    }
    ::vitreo::graphics::BackendDispatchCall call{};
    call.pipeline = pso->compute_pipeline.get();
    call.group_count_x = d.x;
    call.group_count_y = d.y;
    call.group_count_z = d.z;
    call.threads_per_group_x = pso->cs->threads_x;
    call.threads_per_group_y = pso->cs->threads_y;
    call.threads_per_group_z = pso->cs->threads_z;
    // The backend copies the constants into its queued dispatch before
    // returning, so the next direct dispatch can reuse this storage.
    std::vector<u32> local_push;
    auto& push = compute_bindings != nullptr ? m_closed_compute_push : local_push;
    // CPU-expanded ExecuteIndirect also calls dispatch without Metal indirect
    // arguments. Attribute only a recorded Dispatch to this timer.
    m_time_dispatch_uploads =
        profiling && current_command_ != nullptr &&
        std::holds_alternative<cmd::Dispatch>(*current_command_);
    const auto access = new_access();
    call.access = access;
    const bool bound = [&] {
        const NoteReach reach(*this, access);
        return bind_stage(st, STAGE_COMPUTE, pso->cs, call.descriptor_tables, push,
                          compute_bindings);
    }();
    m_time_dispatch_uploads = false;
    if (!bound) {
        d3d12_dropped("dispatch without a compute root signature: skipped");
        return false;
    }
    call.constants = push.data();
    call.constants_size = push.size() * 4;
    std::array<const ::vitreo::graphics::BackendBuffer*,
               ::vitreo::graphics::BACKEND_MAX_UAV_COUNTER_BINDINGS>
        counters{};
    std::array<u64, ::vitreo::graphics::BACKEND_MAX_UAV_COUNTER_BINDINGS>
        counter_offsets{};
    if (!bind_uav_counters(f, table_records(), st, 1, D3D12_SHADER_VISIBILITY_ALL, true, pso->cs,
                           counters, counter_offsets)) {
        d3d12_dropped("dispatch: a UAV counter could not be bound: skipped");
        return false;
    }
    call.flat_uav_counter_span = 0;
    for (u32 k = 0; k < counters.size(); ++k) {
        if (counters[k] == nullptr) continue;
        const unsigned index = ::vitreo::graphics::BACKEND_UAV_COUNTER_BUFFER_BASE + k;
        call.buffers[index] = counters[k];
        call.buffer_offsets[index] = counter_offsets[k];
        call.flat_uav_counter_span = k + 1;
    }
    if (indirect != nullptr) call.indirect = *indirect;
    // Learn ("Using resource barriers"): two dispatches with no barrier
    // between them may run at once; every UAV, transition and aliasing
    // barrier, and each ExecuteCommandLists boundary, reaches the backend
    // as an order between stages (Replayer::run, CommandQueue execute). A
    // list's first dispatch waits for the dispatches before the list.
    if (!st.dispatched) {
        f.order_dispatches();
        st.dispatched = true;
    }
    call.explicit_ordering = true;
    // Learn (ExecuteIndirect): the argument buffer is in the state
    // INDIRECT_ARGUMENT, so a barrier follows whatever wrote it. The copies
    // vitreo_indirect_count makes come from a dispatch without
    // explicit_ordering, which the next one waits for.
    call.indirect_ordered_by_barriers = true;
    if (!f.m_backend.dispatch(call)) {
        d3d12_dropped("dispatch: the backend refused it");
        return false;
    }
    count_dispatch(st, d, indirect);
    return true;
}

}  // namespace vitreo::winapi::d3d12
