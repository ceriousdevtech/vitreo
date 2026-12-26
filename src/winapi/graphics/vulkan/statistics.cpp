// SPDX-License-Identifier: LGPL-2.1-only
#include "winapi/graphics/vulkan/vulkan.hpp"

#include "graphics/contracts/backend_device.hpp"
#include "graphics/shaders/shader_types.hpp"
#include "graphics/shaders/spirv_dispatch_base.hpp"
#include "graphics/shaders/spirv_to_msl.hpp"
#include "winapi/graphics/vulkan/instance_layout.hpp"

#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <set>
#include <string>

/// @file statistics.cpp
/// @brief VK_QUERY_TYPE_PIPELINE_STATISTICS counting.
///
/// Contract: Vulkan 1.2 spec "Pipeline Statistics Queries"
/// (VkQueryPipelineStatisticFlagBits), "Drawing Commands", "Dispatching
/// Commands", "Primitive Topologies" and "Programmable Primitive Shading"
/// (vertex reuse). Metal has no pipeline-statistics counters on Apple GPUs,
/// so every counter is Vitreo's own:
///
///  - Input assembly vertices / primitives: from the draw's counts and
///    topology. A primitive-restart draw's index data, and an indirect draw's
///    command, are copied where the command executes and read when the
///    submission retires. A restart index is no vertex and ends the strip or
///    fan ("restarting the primitive topology has no effect on the count");
///    the vertices of an incomplete primitive are counted ("may contribute"),
///    an incomplete primitive is not ("may be counted").
///  - Vertex shader invocations: one per vertex the input assembler
///    processes. The spec lets an implementation reuse the shading of a
///    repeated index but does not require it; this counts no reuse
///    (implementation-defined, and exact for a non-indexed draw).
///  - Clipping invocations: every assembled primitive, culled or degenerate
///    ones too (clipping precedes culling); none when rasterizer discard is
///    on ("may not be incremented"). Clipping primitives: the same count --
///    each primitive leaves the clipper as one primitive (guard-band
///    clipping), within the spec's "one or more" / "zero or more" bounds.
///  - Fragment shader invocations: counted on the GPU. A draw inside the
///    query uses a variant of its pipeline whose fragment shader adds its
///    subgroup's non-helper invocations on entry
///    (graphics::apply_fragment_invocation_count) to the query's record. A
///    pipeline without a fragment shader, or one that discards
///    rasterization, invokes none.
///  - Geometry shader invocations / primitives: counted on the GPU. Pass B
///    of the emulation (geometry.cpp) adds one invocation per input
///    primitive and Invocations index, and each list primitive an
///    invocation completes ("restarting primitive topology using
///    EndPrimitive does not affect" the count) to the query's record; with a
///    geometry shader the clipping counts are its primitives, when they are
///    rasterized. The kernel runs for a query even when nothing is.
///  - Tessellation control patches and evaluation invocations: the control
///    kernel (spirv_tessellation_stage.hpp) adds each patch and the points
///    its levels make the tessellator generate, each once ("once for each
///    unique coordinate" is what the spec asks for; an implementation may
///    count more). Without a geometry shader the clipping counts are the
///    tessellator's primitives. A geometry shader after tessellation adds
///    to the same record (tessellation_record).
///  - Compute shader invocations: workgroups x the pipeline's local size
///    (an indirect dispatch's VkDispatchIndirectCommand is copied).
///
/// Nothing here runs unless a statistics query is active in the command
/// buffer: a draw or dispatch outside one does exactly what it did before.

namespace vitreo::winapi::inline vulkan {
namespace {
namespace l = vulkan_instance_layout;

void warn_once(const std::string& text) {
    static std::mutex mutex;
    static std::set<std::string> seen;
    std::lock_guard lock(mutex);
    if (seen.insert(text).second) std::fprintf(stderr, "[vitreo] UNIMPLEMENTED vulkan-1!%s\n", text.c_str());
}

constexpr u32 index_of(u32 bit) { return static_cast<u32>(std::countr_zero(bit)); }
constexpr u32 kIaVertices = index_of(l::statistic_ia_vertices);
constexpr u32 kIaPrimitives = index_of(l::statistic_ia_primitives);
constexpr u32 kVsInvocations = index_of(l::statistic_vs_invocations);
constexpr u32 kGsInvocations = index_of(l::statistic_gs_invocations);
constexpr u32 kGsPrimitives = index_of(l::statistic_gs_primitives);
constexpr u32 kClipInvocations = index_of(l::statistic_clipping_invocations);
constexpr u32 kClipPrimitives = index_of(l::statistic_clipping_primitives);
constexpr u32 kFsInvocations = index_of(l::statistic_fs_invocations);
constexpr u32 kCsInvocations = index_of(l::statistic_cs_invocations);
constexpr u32 kGeometryCounters = l::statistic_ia_vertices | l::statistic_ia_primitives |
                                  l::statistic_vs_invocations | l::statistic_clipping_invocations |
                                  l::statistic_clipping_primitives;
static_assert(l::statistic_cs_invocations == 1u << (VulkanManager::kStatisticCounters - 1),
              "Vulkan 1.2 defines eleven pipeline statistics");
/// Index data an indirect primitive-restart draw may read, copied whole.
constexpr u64 kMaxIndexCopy = 256ull << 20;

/// Complete primitives of a run of `n` vertices (spec "Primitive
/// Topologies"); the topologies this device accepts.
[[nodiscard]] u64 primitives_of(u32 topology, u32 patch_control_points, u64 n) {
    switch (topology) {
    case l::topology_patch_list: return n / patch_control_points;
    case l::topology_point_list: return n;
    case l::topology_line_list: return n / 2;
    case l::topology_line_strip: return n >= 2 ? n - 1 : 0;
    case l::topology_triangle_list: return n / 3;
    case l::topology_triangle_strip:
    case l::topology_triangle_fan: return n >= 3 ? n - 2 : 0;
    case l::topology_line_list_adjacency: return n / 4;
    case l::topology_line_strip_adjacency: return n >= 4 ? n - 3 : 0;
    case l::topology_triangle_list_adjacency: return n / 6;
    case l::topology_triangle_strip_adjacency: return n >= 6 ? (n - 4) / 2 : 0;
    default: return 0;
    }
}

void add_geometry(VulkanManager::StatisticValues& v, u64 vertices, u64 primitives, u64 instances, bool clipped) {
    v[kIaVertices] += vertices * instances;
    v[kIaPrimitives] += primitives * instances;
    v[kVsInvocations] += vertices * instances;
    if (clipped) {
        v[kClipInvocations] += primitives * instances;
        v[kClipPrimitives] += primitives * instances;
    }
}

/// One instance of a primitive-restart draw over `count` indices: the
/// vertices that are not the restart value, and each run's primitives.
void assemble_restart(const u8* data, u64 count, bool wide, u32 topology, u64& vertices, u64& primitives) {
    // No patch lists: they are not restarted (primitiveTopologyPatchListRestart).
    const u32 restart = wide ? 0xFFFFFFFFu : 0xFFFFu;
    vertices = primitives = 0;
    u64 run = 0;
    for (u64 i = 0; i < count; ++i) {
        u32 index = 0;
        if (wide) {
            std::memcpy(&index, data + i * 4, 4);
        } else {
            u16 half = 0;
            std::memcpy(&half, data + i * 2, 2);
            index = half;
        }
        if (index == restart) {
            primitives += primitives_of(topology, 1, run);
            run = 0;
            continue;
        }
        ++vertices;
        ++run;
    }
    primitives += primitives_of(topology, 1, run);
}

u32 read_word(const u8* at) {
    u32 word = 0;
    std::memcpy(&word, at, 4);
    return word;
}

} // namespace

void VulkanManager::begin_statistics_query(CommandBufferState_& state, u64 pool, const QueryPoolState& pool_state,
                                           u32 query, u32 flags) {
    // A query in a multiview subpass takes one index per view (spec
    // "Multiview": N consecutive queries).
    u32 views = 1;
    if (state.active_pass) {
        const auto pass = m_render_passes.find(state.pass.pass);
        if (pass != m_render_passes.end() && state.pass.subpass < pass->second.subpasses.size()) {
            views = std::max(1, std::popcount(pass->second.subpasses[state.pass.subpass].view_mask));
        }
    }
    // VUID-vkCmdBeginQuery-query-00802, -queryPool-01922 (one active query of
    // a type), -queryType-00800 (PRECISE is for occlusion pools only),
    // -query-00808 (the views' queries fit the pool).
    if (query >= pool_state.queries.size() || state.statistics.tally || flags ||
        views > pool_state.queries.size() - query) {
        state.recording_failed = true;
        return;
    }
    auto tally = std::make_shared<StatisticsTally>();
    if (pool_state.statistics & l::statistic_fs_invocations) {
        // The fragment shaders' {low, high} sum, zeroed where the query begins
        // on every execution of the buffer.
        ::vitreo::graphics::BackendHeapDesc desc{};
        desc.size = 256;
        desc.cpu_visible = desc.buffers_only = true;
        tally->fragment_record = m_backend->create_heap(desc);
        ::vitreo::graphics::BackendCommandListCapture capture(state.list.get());
        if (!tally->fragment_record || !tally->fragment_record->host_pointer() ||
            !tally->fragment_record->buffer() || !capture.active() ||
            !m_backend->fill_buffer_region(tally->fragment_record->buffer(), 0, 8, 0)) {
            state.recording_failed = true;
            return;
        }
    }
    if (pool_state.statistics & (l::statistic_gs_invocations | l::statistic_gs_primitives |
                                 l::statistic_clipping_invocations | l::statistic_clipping_primitives)) {
        // What geometry-shader draws' pass B adds, zeroed where the query
        // begins on every execution of the buffer.
        ::vitreo::graphics::BackendHeapDesc desc{};
        desc.size = 256;
        desc.cpu_visible = desc.buffers_only = true;
        tally->geometry_record = m_backend->create_heap(desc);
        ::vitreo::graphics::BackendCommandListCapture capture(state.list.get());
        if (!tally->geometry_record || !tally->geometry_record->host_pointer() ||
            !tally->geometry_record->buffer() || !tally->geometry_record->buffer()->device_address() ||
            !capture.active() || !m_backend->fill_buffer_region(tally->geometry_record->buffer(), 0, 16, 0)) {
            state.recording_failed = true;
            return;
        }
    }
    state.statistics = {pool, query, pool_state.statistics, views, std::move(tally)};
}

void VulkanManager::end_statistics_query(CommandBufferState_& state) {
    auto active = std::move(state.statistics);
    state.statistics = {};
    state.completion_ops.push_back([this, active] {
        const auto p = m_query_pools.find(active.pool);
        if (p == m_query_pools.end() || active.query + active.views > p->second.queries.size()) return;
        StatisticValues values = active.tally->counted;
        for (const auto& read : active.tally->at_retire) read(values);
        if (const auto& record = active.tally->fragment_record) {
            const auto* words = static_cast<const u8*>(record->host_pointer());
            values[kFsInvocations] += u64{read_word(words)} | (u64{read_word(words + 4)} << 32);
        }
        if (const auto& record = active.tally->geometry_record) {
            const auto* words = static_cast<const u8*>(record->host_pointer());
            values[kGsInvocations] += read_word(words);
            values[kGsPrimitives] += read_word(words + 4);
            values[kClipInvocations] += read_word(words + 8);
            values[kClipPrimitives] += read_word(words + 8);
        }
        // The whole count in the first view's query, zero in the others
        // ("the sum of the results in all the queries must accurately
        // reflect the total").
        p->second.queries[active.query] = {true, 0, values};
        for (u32 view = 1; view < active.views; ++view) p->second.queries[active.query + view] = {true, 0, {}};
    });
}

bool VulkanManager::count_draw_statistics(CommandBufferState_& state, const GraphicsPipelineState& pipeline,
                                          const DrawParams& params) {
    auto& active = state.statistics;
    if (!active.tally || !(active.mask & kGeometryCounters)) return true;
    const std::shared_ptr<StatisticsTally> tally = active.tally;
    // With a geometry shader the clipper sees its primitives (pass B counts
    // them), after a tessellator that one's, not the input assembler's.
    const bool clipped = !pipeline.rasterizer_discard && !pipeline.geometry && !pipeline.tessellation;
    const u32 topology = pipeline.vk_topology;
    const u32 patch = pipeline.patch_control_points;
    const bool restart = params.indexed && pipeline.primitive_restart;
    const bool wide = state.index_type == l::index_type_uint32;
    const u64 index_size = wide ? 4 : 2;
    if (!params.indirect && !restart) {
        add_geometry(tally->counted, params.count, primitives_of(topology, patch, params.count), params.instances, clipped);
        return true;
    }
    // The bound index buffer, for a restart draw's index data.
    const ::vitreo::graphics::BackendBuffer* index_heap = nullptr;
    u64 index_base = 0, index_range = 0;
    if (restart) {
        const auto buffer = m_buffers.find(state.index_buffer);
        if (buffer == m_buffers.end() || !buffer->second.bound) return false;
        const auto memory = m_allocations.find(buffer->second.bound_memory);
        if (memory == m_allocations.end() || !memory->second.heap || !memory->second.heap->buffer()) return false;
        index_heap = memory->second.heap->buffer();
        index_base = buffer->second.bound_offset + state.index_offset;
        index_range = (buffer->second.size - state.index_offset) / index_size * index_size;
    }
    const auto copy = [&](const ::vitreo::graphics::BackendBuffer* source, u64 offset, u64 bytes) -> const u8* {
        const auto span = upload(state, static_cast<usize>(bytes));
        if (!span || !m_backend->copy_buffer_region(span->buffer, span->offset, source, offset, bytes)) return nullptr;
        return span->host;
    };
    if (!params.indirect) {
        // A direct restart draw: its indices, as the draw reads them.
        const u64 bytes = u64{params.count} * index_size;
        const u8* indices = copy(index_heap, index_base + u64{params.first} * index_size, bytes);
        if (!indices) return false;
        tally->at_retire.push_back([indices, count = u64{params.count}, wide, topology,
                                    instances = u64{params.instances}, clipped](StatisticValues& v) {
            u64 vertices = 0, primitives = 0;
            assemble_restart(indices, count, wide, topology, vertices, primitives);
            add_geometry(v, vertices, primitives, instances, clipped);
        });
        return true;
    }
    // An indirect draw: its VkDraw[Indexed]IndirectCommand, and for a restart
    // draw every index the command may name.
    const u32 command_bytes = params.indexed ? l::DrawIndexedIndirectCommand_size(false)
                                             : l::DrawIndirectCommand_size(false);
    const u8* command = copy(params.indirect, params.indirect_offset, command_bytes);
    if (!command) return false;
    const u8* indices = nullptr;
    u64 capacity = 0;
    if (restart) {
        if (index_range > kMaxIndexCopy) {
            warn_once("vkCmdDrawIndexedIndirect*: pipeline statistics of a primitive-restart draw over more than "
                      "256 MiB of index data (input-assembly, vertex and clipping counts left out)");
            return true;
        }
        capacity = index_range / index_size;
        if (capacity) {
            indices = copy(index_heap, index_base, index_range);
            if (!indices) return false;
        }
    }
    const bool indexed = params.indexed;
    tally->at_retire.push_back([command, indexed, restart, indices, capacity, wide, topology, patch,
                                clipped](StatisticValues& v) {
        const u64 count = read_word(command + (indexed ? l::DrawIndexedIndirectCommand_indexCount(false)
                                                       : l::DrawIndirectCommand_vertexCount(false)));
        const u64 instances = read_word(command + (indexed ? l::DrawIndexedIndirectCommand_instanceCount(false)
                                                           : l::DrawIndirectCommand_instanceCount(false)));
        if (!count || !instances) return;
        if (!restart) {
            add_geometry(v, count, primitives_of(topology, patch, count), instances, clipped);
            return;
        }
        if (!indices) return;  // an empty index buffer: nothing in range
        const u64 first = read_word(command + l::DrawIndexedIndirectCommand_firstIndex(false));
        const u64 start = std::min(first, capacity);
        const u64 n = std::min(count, capacity - start);
        u64 vertices = 0, primitives = 0;
        assemble_restart(indices + start * (wide ? 4 : 2), n, wide, topology, vertices, primitives);
        add_geometry(v, vertices, primitives, instances, clipped);
    });
    return true;
}

const ::vitreo::graphics::BackendPipeline* VulkanManager::statistics_fragment_pipeline(GraphicsPipelineState& pipeline) {
    if (pipeline.statistics_pipeline) return pipeline.statistics_pipeline.get();
    if (pipeline.statistics_failed || !pipeline.statistics_source) return nullptr;
    pipeline.statistics_failed = true;
    const auto& source = *pipeline.statistics_source;
    constexpr u32 set = ::vitreo::graphics::SPIRV_VULKAN_FRAGMENT_STATISTICS_DESCRIPTOR_SET;
    const auto counted = ::vitreo::graphics::apply_fragment_invocation_count(source.fragment_words, set);
    if (!counted.valid()) {
        warn_once("vkCmdDraw*: FRAGMENT_SHADER_INVOCATIONS of a fragment shader the counter cannot enter (" +
                  counted.failure + "); its invocations are left out");
        return nullptr;
    }
    auto options = source.fragment_options;
    options.vulkan_fragment_statistics_set = set;
    ::vitreo::graphics::BackendPipelineDesc desc = source.desc;
    const auto fs = ::vitreo::graphics::compile_spirv_to_msl(counted.words.data(), counted.words.size(),
                                                   ::vitreo::graphics::ShaderStage::Fragment, options, source.fragment_entry,
                                                   &desc.fragment_entry_point);
    if (!fs.valid()) {
        warn_once("vkCmdDraw*: FRAGMENT_SHADER_INVOCATIONS: the counting fragment shader did not translate (" +
                  fs.failure + "); its invocations are left out");
        return nullptr;
    }
    desc.fragment_shader_msl = fs.msl_text();
    desc.cache_key ^= std::hash<std::string>{}(desc.fragment_shader_msl) * 0x9E3779B97F4A7C15ull;
    auto built = m_backend->create_pipeline(desc);
    if (!built || !built->valid()) {
        warn_once("vkCmdDraw*: FRAGMENT_SHADER_INVOCATIONS: the counting pipeline did not build; its invocations "
                  "are left out");
        return nullptr;
    }
    pipeline.statistics_failed = false;
    pipeline.statistics_pipeline = std::move(built);
    return pipeline.statistics_pipeline.get();
}

bool VulkanManager::count_dispatch_statistics(CommandBufferState_& state, const std::array<u32, 3>& local,
                                              const std::array<u32, 3>& groups,
                                              const ::vitreo::graphics::BackendBuffer* indirect, u64 indirect_offset) {
    state.has_dispatches = true;
    auto& active = state.statistics;
    if (!active.tally || !(active.mask & l::statistic_cs_invocations)) return true;
    const u64 threads = u64{local[0]} * local[1] * local[2];
    if (!indirect) {
        active.tally->counted[kCsInvocations] += u64{groups[0]} * groups[1] * groups[2] * threads;
        return true;
    }
    // VkDispatchIndirectCommand {x, y, z}, copied where the dispatch runs.
    const u32 bytes = l::DispatchIndirectCommand_size(false);
    const auto span = upload(state, bytes);
    if (!span || !m_backend->copy_buffer_region(span->buffer, span->offset, indirect, indirect_offset, bytes)) {
        return false;
    }
    active.tally->at_retire.push_back([command = static_cast<const u8*>(span->host), threads](StatisticValues& v) {
        v[kCsInvocations] += u64{read_word(command + l::DispatchIndirectCommand_x(false))} *
                             read_word(command + l::DispatchIndirectCommand_y(false)) *
                             read_word(command + l::DispatchIndirectCommand_z(false)) * threads;
    });
    return true;
}

} // namespace vitreo::winapi::vulkan
