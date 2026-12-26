// SPDX-License-Identifier: LGPL-2.1-only
#include "winapi/graphics/vulkan/vulkan.hpp"

#include "graphics/contracts/backend_device.hpp"
#include "graphics/contracts/backend_draw_call.hpp"
#include "winapi/graphics/vulkan/instance_layout.hpp"
#include "winapi/graphics/vulkan/tessellation_kernels.hpp"

#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstring>
#include <set>

/// @file tessellation.cpp
/// @brief Draws of pipelines with tessellation stages.
///
/// Contract: Vulkan spec "Tessellation", "Primitive Topologies" (patch
/// lists: a last patch without all its control points is ignored), and the
/// drawing commands.
///
/// The vertex and control shaders run as compute kernels
/// (spirv_tessellation_stage.hpp). What follows them depends on the
/// pipeline:
///
///  - Triangle and quad patches without point mode or a geometry shader are
///    drawn by Metal's tessellator, the evaluation shader its
///    post-tessellation vertex function. A direct draw's buffers have known
///    sizes and are placed by the CPU: two dispatches and a draw.
///  - Isolines, point mode and geometry shaders go through the compute
///    tessellator (graphics/shaders/tessellator.hpp): its points and
///    indices are drawn as an indexed list, the evaluation shader their
///    vertex shader, or are evaluated by a kernel and handed to the geometry
///    shader's.
///
/// A compute dispatch between two draws ends the render encoder: every
/// attachment is stored and loaded again. So the kernels of a subpass's
/// draws all run where the subpass begins (hoist). That is always legal:
/// nothing a subpass's draws write can be read by a later draw's vertex or
/// tessellation stages in the same subpass, since those stages would have to
/// wait for a framebuffer-space stage (spec "Subpass Self-dependency"), and
/// stores from the stages before it need vertexPipelineStoresAndAtomics,
/// which is not offered. The kernels of different draws read nothing of one
/// another's, so each step runs for all of them at once, with one barrier
/// before the next step.

namespace vitreo::winapi::inline vulkan {
namespace {

namespace l = vulkan_instance_layout;
namespace g = ::vitreo::graphics;
namespace k = tess_kernels;

bool refuse(int line) {
    VITREO_TRACE("[vulkan] tessellated draw refused at tessellation.cpp:%d\n", line);
    return false;
}

void warn_once(const std::string& text) {
    static std::mutex mutex;
    static std::set<std::string> seen;
    std::lock_guard lock(mutex);
    if (seen.insert(text).second) std::fprintf(stderr, "[vitreo] UNIMPLEMENTED vulkan-1!%s\n", text.c_str());
}

/// A bump block for direct native draws; a larger draw has its own.
constexpr u64 kScratchBlock = u64{4} << 20;
/// The most one draw's records may take, and an arena.
constexpr u64 kMaxBlock = u64{512} << 20;
constexpr u64 kArgsBlock = u64{256} << 10;
/// What the device keeps for the next recordings.
constexpr u64 kMaxSpareBytes = u64{256} << 20;

/// A kernel of tessellation_kernels.hpp over the @p setup of a draw.
template <typename Constants>
g::BackendDispatchCall own_dispatch(const g::BackendComputePipeline* pipeline, u32 threads, const Constants& constants) {
    g::BackendDispatchCall call{};
    call.pipeline = pipeline;
    call.group_count_x = call.group_count_y = call.group_count_z = 1;
    call.threads_per_group_x = threads;
    call.constants = &constants;
    call.constants_size = sizeof(constants);
    return call;
}

} // namespace

struct VulkanManager::HoistedCompute {
    /// The dispatches of the subpass being recorded, by step.
    std::array<std::unique_ptr<g::BackendCommandList>, kHoistSteps> lists;
    u32 used{0};  ///< steps with a dispatch
    /// GPU-only memory of the recording's direct native draws, the last
    /// block filled up to `scratch_used`.
    std::vector<std::shared_ptr<g::BackendHeap>> scratch;
    u64 scratch_used{kScratchBlock};
    /// Argument records, likewise.
    std::vector<std::shared_ptr<g::BackendHeap>> args;
    u64 args_used{kArgsBlock};
    /// What the GPU sizes itself; every subpass uses it from the start.
    std::shared_ptr<g::BackendHeap> arena;
    u64 arena_control{0};
    bool arena_reset{false};  ///< in this subpass
};

// ---- Memory ------------------------------------------------------------------

std::shared_ptr<g::BackendHeap> VulkanManager::take_stage_block(CommandBufferState_& state, u64 bytes, bool shared) {
    {
        std::lock_guard lock(m_spare_uploads_mutex);
        const auto found = std::ranges::find_if(m_spare_stage_blocks, [&](const auto& block) {
            return block->size() == bytes && (block->host_pointer() != nullptr) == shared;
        });
        if (found != m_spare_stage_blocks.end()) {
            auto block = std::move(*found);
            m_spare_stage_blocks.erase(found);
            m_spare_stage_bytes -= bytes;
            return block;
        }
    }
    g::BackendHeapDesc desc{};
    desc.size = bytes;
    desc.cpu_visible = shared;
    desc.buffers_only = desc.stage_ordering = desc.always_resident = true;
    // Every byte is written before it is read.
    desc.caller_zero_fills = true;
    // The backend records its creation: not into this pass.
    const bool capturing = state.list->end_capture();
    std::shared_ptr<g::BackendHeap> heap = m_backend->create_heap(desc);
    if (capturing && !state.list->begin_capture()) return nullptr;
    if (!heap || !heap->buffer() || !heap->buffer()->device_address() || (shared && !heap->host_pointer())) return nullptr;
    return heap;
}

void VulkanManager::release_hoisted(CommandBufferState_& state, bool keep) {
    if (!state.hoisted) return;
    auto& hoisted = *state.hoisted;
    for (auto& list : hoisted.lists) {
        if (list && list->operation_count()) (void)list->reset();
    }
    hoisted.used = 0;
    if (keep) {
        std::lock_guard lock(m_spare_uploads_mutex);
        const auto spare = [&](std::shared_ptr<g::BackendHeap>& block) {
            if (!block || block.use_count() != 1 || m_spare_stage_bytes + block->size() > kMaxSpareBytes) return;
            m_spare_stage_bytes += block->size();
            m_spare_stage_blocks.push_back(std::move(block));
        };
        for (auto& block : hoisted.scratch) spare(block);
        for (auto& block : hoisted.args) spare(block);
        spare(hoisted.arena);
    }
    hoisted.scratch.clear();
    hoisted.args.clear();
    hoisted.arena.reset();
    hoisted.scratch_used = kScratchBlock;
    hoisted.args_used = kArgsBlock;
    hoisted.arena_reset = false;
}

std::optional<VulkanManager::UploadSpan> VulkanManager::take_scratch(CommandBufferState_& state, u64 bytes) {
    auto& hoisted = *state.hoisted;
    bytes = (std::max<u64>(bytes, 16) + 255) & ~u64{255};
    if (bytes > kScratchBlock) {
        auto block = take_stage_block(state, std::bit_ceil(bytes), false);
        if (!block) return std::nullopt;
        UploadSpan span{block->buffer(), 0, block->buffer()->device_address(), nullptr};
        hoisted.scratch.insert(hoisted.scratch.begin(), std::move(block));
        return span;
    }
    if (hoisted.scratch_used + bytes > kScratchBlock) {
        auto block = take_stage_block(state, kScratchBlock, false);
        if (!block) return std::nullopt;
        hoisted.scratch.push_back(std::move(block));
        hoisted.scratch_used = 0;
    }
    auto* const buffer = hoisted.scratch.back()->buffer();
    const u64 offset = hoisted.scratch_used;
    hoisted.scratch_used += bytes;
    return UploadSpan{buffer, offset, buffer->device_address() + offset, nullptr};
}

std::optional<VulkanManager::UploadSpan> VulkanManager::take_stage_args(CommandBufferState_& state) {
    auto& hoisted = *state.hoisted;
    constexpr u64 bytes = k::kArgsWords * sizeof(u32);
    if (hoisted.args_used + bytes > kArgsBlock) {
        auto block = take_stage_block(state, kArgsBlock, true);
        if (!block) return std::nullopt;
        hoisted.args.push_back(std::move(block));
        hoisted.args_used = 0;
    }
    auto& block = *hoisted.args.back();
    const u64 offset = hoisted.args_used;
    hoisted.args_used += bytes;
    return UploadSpan{block.buffer(), offset, block.buffer()->device_address() + offset,
                      static_cast<u8*>(block.host_pointer()) + offset};
}

bool VulkanManager::use_stage_arena(CommandBufferState_& state) {
    auto& hoisted = *state.hoisted;
    if (!hoisted.arena) {
        const auto control = take_stage_args(state);
        hoisted.arena = take_stage_block(state, m_stage_arena_bytes.load(), false);
        if (!control || !hoisted.arena) return refuse(__LINE__);
        std::memset(control->host, 0, k::kControlWords * sizeof(u32));
        hoisted.arena_control = control->address;
        // A draw the arena had no room for drew nothing: the next recordings
        // have a larger one.
        state.completion_ops.push_back([this, block = hoisted.args.back(), bytes = hoisted.arena->size(),
                                        words = reinterpret_cast<u32*>(control->host)] {
            const u64 missing = u64{words[k::kControlMissing]} << 16;
            words[k::kControlMissing] = 0;
            if (!missing) return;
            const u64 wanted = std::min(kMaxBlock, std::bit_ceil(bytes + missing));
            u64 now = m_stage_arena_bytes.load();
            while (now < wanted && !m_stage_arena_bytes.compare_exchange_weak(now, wanted)) {}
            warn_once("vkCmdDraw* with tessellation: a draw past the " + std::to_string(bytes >> 20) +
                      " MiB of a subpass's tessellator output drew nothing; the next recordings have " +
                      std::to_string(wanted >> 20) + " MiB");
        });
    }
    if (hoisted.arena_reset) return true;
    hoisted.arena_reset = true;
    // Nothing taken, past the native draws' factors; `missing` stays.
    static_assert(k::kControlUsed == 0 && k::kControlFactors == 1);
    return fill_stage_words(state, hoisted.arena_control,
                            std::array{static_cast<u32>(hoisted.arena->size() / k::kFactorShare / 16), 0u});
}

bool VulkanManager::fill_stage_words(CommandBufferState_& state, u64 address, std::span<const u32> words) {
    const auto* const kernel = tessellation_kernel(static_cast<u32>(k::Kernel::Fill));
    k::Fill fill{};
    if (!kernel || words.size() > fill.words.size()) return refuse(__LINE__);
    fill.address = address;
    fill.count = static_cast<u32>(words.size());
    std::ranges::copy(words, fill.words.begin());
    auto dispatch = own_dispatch(kernel, 1, fill);
    return hoist(state, HoistStep::Fill, dispatch);
}

const g::BackendComputePipeline* VulkanManager::tessellation_kernel(u32 kernel) {
    std::lock_guard lock(m_helpers_mutex);
    auto& made = m_tessellation_kernels[kernel];
    if (!made) {
        g::BackendComputePipelineDesc desc;
        desc.compute_shader_msl = k::source(static_cast<k::Kernel>(kernel));
        desc.compute_entry_point = k::entry_point(static_cast<k::Kernel>(kernel));
        desc.math_mode = g::BackendMathMode::Safe;
        g::last_pipeline_failure().clear();
        made = m_backend->create_compute_pipeline(desc);
        if (!made || !made->valid()) {
            std::fprintf(stderr, "[vulkan] tessellation kernel %s: %s\n", desc.compute_entry_point.c_str(),
                         g::last_pipeline_failure().c_str());
            made.reset();
        }
    }
    return made.get();
}

bool VulkanManager::tessellation_kernels_ready(const GraphicsPipelineState& state) {
    const bool native = state.tessellation->layout.form == g::TessellationForm::Patch;
    for (const auto kernel : {k::Kernel::Fill, k::Kernel::Resolve, k::Kernel::Patch, k::Kernel::Place}) {
        if (native && kernel >= k::Kernel::Patch) break;
        if (!tessellation_kernel(static_cast<u32>(kernel))) return false;
    }
    return true;
}

// ---- Hoisting ------------------------------------------------------------------

bool VulkanManager::hoist(CommandBufferState_& state, HoistStep step, g::BackendDispatchCall& call) {
    // Ordered by the barriers flush_hoisted records, its arguments too.
    call.explicit_ordering = call.indirect_ordered_by_barriers = true;
    if (!state.hoisted) state.hoisted = std::make_shared<HoistedCompute>();
    auto& list = state.hoisted->lists[static_cast<usize>(step)];
    if (!list) list = m_backend->create_command_list();
    // One list captures a thread at a time.
    if (!list || !state.list->end_capture()) return refuse(__LINE__);
    bool recorded = false;
    if (list->begin_capture()) {
        recorded = m_backend->dispatch(call);
        recorded = list->end_capture() && recorded;
    }
    state.hoisted->used |= 1u << static_cast<u32>(step);
    return (state.list->begin_capture() && recorded) || refuse(__LINE__);
}

bool VulkanManager::flush_hoisted(CommandBufferState_& state) {
    if (!state.hoisted || !state.hoisted->used) return true;
    using Device = g::GraphicsBackendDevice;
    auto& hoisted = *state.hoisted;
    const usize tail = state.list->operation_count();
    {
        g::BackendCommandListCapture capture(state.list.get());
        if (!capture.active()) return refuse(__LINE__);
        // What the subpass's vertex stages wait for, the kernels wait for
        // instead; also a wait for events within the subpass.
        m_backend->stage_barrier(state.subpass_waits ? Device::kStagesAll : Device::kStageVertex, Device::kStageCompute);
        bool first = true;
        for (usize step = 0; step < kHoistSteps; ++step) {
            if (!(hoisted.used & (1u << step))) continue;
            if (!first) m_backend->stage_barrier(Device::kStageCompute, Device::kStageCompute);
            first = false;
            auto& list = hoisted.lists[step];
            if (!list->close() || !m_backend->submit_command_list_once(list.get()) || !list->reset()) {
                return refuse(__LINE__);
            }
        }
        m_backend->stage_barrier(Device::kStageCompute, Device::kStageVertex | Device::kStageCompute);
    }
    hoisted.used = 0;
    hoisted.arena_reset = false;
    return state.list->move_tail(tail, state.subpass_start) || refuse(__LINE__);
}

// ---- Draws ---------------------------------------------------------------------

u64 VulkanManager::tessellation_record(CommandBufferState_& state) {
    auto& tally = *state.statistics.tally;
    if (tally.tessellation_record) return tally.tessellation_record;
    constexpr usize kWords = g::kTessStatisticsEvaluations + 1;
    const auto record = upload(state, kWords * sizeof(u32));
    if (!record || !fill_stage_words(state, record->address, std::array<u32, kWords>{})) return 0;
    tally.tessellation_record = record->address;
    tally.at_retire.push_back([words = reinterpret_cast<const u32*>(record->host)](StatisticValues& values) {
        const auto add = [&](u32 bit, u32 word) { values[static_cast<usize>(std::countr_zero(bit))] += words[word]; };
        add(l::statistic_gs_invocations, 0);
        add(l::statistic_gs_primitives, 1);
        add(l::statistic_clipping_invocations, 2);
        add(l::statistic_clipping_primitives, 2);
        add(l::statistic_tcs_patches, g::kTessStatisticsPatches);
        add(l::statistic_tes_invocations, g::kTessStatisticsEvaluations);
    });
    return tally.tessellation_record;
}

namespace {

/// VITREO_VULKAN_DIAG: that a pipeline's patches are drawn, and how.
void name_first_draw(const g::TessellationLayout& layout, u32 control_points, const char* kind, u32 count,
                     u32 instances) {
    const auto& modes = layout.modes;
    std::fprintf(stderr,
                 "[vulkan] tessellation: first draw of a pipeline: %s, %s spacing, %s%s, patches of %u -> %u points, by "
                 "%s; %s of %u vertices, %u instances\n",
                 *modes.domain == g::TessDomain::Triangles ? "triangles"
                 : *modes.domain == g::TessDomain::Quads   ? "quads"
                                                           : "isolines",
                 *modes.spacing == g::TessSpacing::Equal           ? "equal"
                 : *modes.spacing == g::TessSpacing::FractionalOdd ? "fractional odd"
                                                                   : "fractional even",
                 *modes.clockwise ? "cw" : "ccw", modes.point_mode ? ", point mode" : "", control_points,
                 modes.output_vertices,
                 layout.form == g::TessellationForm::Patch ? "Metal's tessellator" : "the compute tessellator", kind,
                 count, instances);
}

} // namespace

bool VulkanManager::draw_tessellation(CommandBufferState_& state, PipelineState& entry, const DrawParams& params,
                                      const g::BackendRenderPassDesc& pass_desc, g::BackendDrawCall& call,
                                      bool rasterize) {
    const auto& pipeline = *entry.graphics;
    const auto& tess = *pipeline.tessellation;
    const auto& layout = tess.layout;
    const auto& modes = layout.modes;
    const auto* const gs = pipeline.geometry.get();
    const bool direct = params.indirect == nullptr;
    const bool native = layout.form == g::TessellationForm::Patch;
    // Sizes the CPU knows need no arena.
    const bool placed = native && direct;
    const u32 points = pipeline.patch_control_points;
    const u32 per_instance = params.count / points;
    const u64 patches = direct ? u64{per_instance} * params.instances : 0;
    if (direct && !patches) return true;
    static const bool diag = switches::vulkan::vulkan_diag.enabled();
    if (diag && !pipeline.tessellation->named.exchange(true)) {
        name_first_draw(layout, points, direct ? "a draw" : "an indirect draw", params.count, params.instances);
    }
    if (!state.hoisted) state.hoisted = std::make_shared<HoistedCompute>();

    // The bound index buffer.
    u64 index_address = 0, index_elements = 0;
    const bool wide = state.index_type == l::index_type_uint32;
    if (params.indexed) {
        const auto* const place = locate({state.index_buffer, state.index_offset}, state.index_place);
        if (!place || !place->address) return refuse(__LINE__);
        index_address = place->address;
        index_elements = place->bytes / (wide ? 4 : 2);
    }

    // A statistics query counting this draw.
    u64 record = 0;
    u32 counts = 0, after_counts = 0;
    if (state.statistics.tally &&
        (state.statistics.mask & (l::statistic_tcs_patches | l::statistic_tes_invocations | l::statistic_gs_invocations |
                                  l::statistic_gs_primitives | l::statistic_clipping_invocations |
                                  l::statistic_clipping_primitives))) {
        record = tessellation_record(state);
        if (!record) return refuse(__LINE__);
        const u32 clipping = rasterize ? g::kGsStatisticsClipping : 0u;
        counts = g::kGsStatisticsCount | (gs ? 0u : clipping);
        after_counts = g::kGsStatisticsCount | clipping;
    }

    // The draw's words and tables.
    const usize pulls = tess.pull_bindings.size();
    const usize table_words = kStageTablePulls + pulls;
    const usize pull_words = std::max<usize>(g::vertex_pull_param_words(tess.pull_bindings), 2);
    const auto block = upload(state, k::kTable + table_words * sizeof(u64) + pull_words * sizeof(u32));
    if (!block) return refuse(__LINE__);
    auto& draw = *reinterpret_cast<k::DrawBlock*>(block->host);
    std::memset(static_cast<void*>(&draw), 0, sizeof(draw));
    auto* const table = reinterpret_cast<u64*>(block->host + k::kTable);
    auto* const pulled = reinterpret_cast<u32*>(block->host + k::kTable + table_words * sizeof(u64));
    std::memset(pulled, 0, pull_words * sizeof(u32));
    draw.params[g::kGsParamIndexed] = params.indexed ? 1u : 0u;
    draw.params[g::kGsParamIndex32] = wide ? 1u : 0u;
    draw.params[g::kGsParamIndexBias] = static_cast<u32>(index_address & 3);
    draw.params[g::kGsParamDrawIndex] = params.draw_index;
    draw.params[g::kGsParamStatistics] = counts;
    draw.after_params[g::kGsParamStatistics] = after_counts;
    // Slots no shader of this draw reads name the block too.
    const u64 statistics = record ? record : block->address + offsetof(k::DrawBlock, uncounted);
    std::fill_n(table, kStageTableSize + 1, block->address);
    std::ranges::fill(draw.after, block->address);
    table[k::slot_of(g::kGsBindingParams)] = block->address + offsetof(k::DrawBlock, params);
    table[k::slot_of(g::kGsBindingIndexData)] = params.indexed ? index_address & ~u64{3} : block->address;
    table[k::slot_of(g::kGsBindingStatistics)] = statistics;
    draw.after[k::slot_of(g::kGsBindingParams)] = block->address + offsetof(k::DrawBlock, after_params);
    draw.after[k::slot_of(g::kGsBindingStatistics)] = statistics;
    table[kStageTablePullParams] = block->address + k::kTable + table_words * sizeof(u64);
    static_assert(k::kTable >= g::VertexPullSlot::kReadableBytes);
    if (!pull_vertices(state, tess.pull_bindings, table + kStageTablePulls, pulled, block->address, nullptr)) {
        return refuse(__LINE__);
    }

    // The guest's descriptor sets, dynamic offsets and push constants, as
    // the draw has them, and one of the block's tables.
    const auto stage = [&](const g::BackendComputePipeline* kernel, bool push, usize table_offset, u32 threads) {
        g::BackendDispatchCall dispatch{};
        dispatch.pipeline = kernel;
        dispatch.descriptor_tables = call.vertex_descriptor_tables;
        constexpr auto offsets = g::BACKEND_VULKAN_DYNAMIC_OFFSETS_SRV_SLOT;
        dispatch.buffers[g::BACKEND_VULKAN_DYNAMIC_OFFSETS_BUFFER_INDEX] = call.vertex_srv_buffers[offsets];
        dispatch.buffer_offsets[g::BACKEND_VULKAN_DYNAMIC_OFFSETS_BUFFER_INDEX] = call.vertex_srv_buffer_offsets[offsets];
        if (push) {
            dispatch.constants = state.push_constants.data();
            dispatch.constants_size = state.push_constants.size();
        }
        dispatch.buffers[g::BACKEND_VERTEX_BUFFER_BASE] = block->buffer;
        dispatch.buffer_offsets[g::BACKEND_VERTEX_BUFFER_BASE] = block->offset + table_offset;
        dispatch.threads_per_group_x = threads;
        dispatch.group_count_y = dispatch.group_count_z = 1;
        return dispatch;
    };
    const u32 run = layout.patches_per_group();
    auto vertex = stage(tess.vertex_kernel.get(), tess.vertex_push, k::kTable, g::kGsKernelLocalSize);
    auto control = stage(tess.control_kernel.get(), tess.control_push, k::kTable, run * modes.output_vertices);
    call.vertex_pull_table = block->buffer;
    call.vertex_pull_table_offset = block->offset + (gs ? offsetof(k::DrawBlock, after) : k::kTable);
    call.topology = pipeline.topology;
    call.instance_count = 1;
    call.first_instance = 0;
    call.patch_control_points = modes.output_vertices;
    // Everything else a draw's shaders reach is in descriptor sets, unless
    // submit_draw binds a buffer or a copy of the depth attachment.
    call.resources_in_tables = pipeline.depth_bounds_set == ~0u && !state.statistics.tally;

    if (placed) {
        // Metal's tessellator, over patches the CPU has counted. The control
        // kernel's last threadgroup writes whole. The draw names its factors
        // by patch, from the block's start.
        const u64 factor_bytes = layout.factor_words() * sizeof(u32);
        const u64 records_bytes = patches * points * layout.control_inputs.slots() * 16;
        const u64 patches_bytes = (patches + run - 1) / run * run * layout.patch_slots() * 16;
        const u64 bytes = records_bytes + patches_bytes + (patches + 2) * factor_bytes;
        if (patches * points > 0xFFFFFFFFull || bytes > kMaxBlock) {
            warn_once("vkCmdDraw* with tessellation: a draw past the " + std::to_string(kMaxBlock >> 20) +
                      " MiB limit of its patches");
            return refuse(__LINE__);
        }
        const auto memory = take_scratch(state, bytes);
        if (!memory) return refuse(__LINE__);
        const u64 after = memory->offset + records_bytes + patches_bytes;
        const auto patch_start = static_cast<u32>((after + factor_bytes - 1) / factor_bytes);
        const auto threads = static_cast<u32>(patches * points);
        draw.head[g::kGsHeadPositions] = per_instance * points;
        draw.head[g::kGsHeadInstances] = params.instances;
        draw.head[g::kGsHeadFirst] = params.first;
        draw.head[g::kGsHeadVertexOffset] = static_cast<u32>(params.vertex_offset);
        draw.head[g::kGsHeadFirstInstance] = params.first_instance;
        draw.head[g::kTessHeadPatches] = static_cast<u32>(patches);
        draw.head[g::kTessHeadPatchesPerInstance] = per_instance;
        draw.head[g::kTessHeadFirstPatch] = patch_start;
        draw.params[g::kGsParamThreads] = threads;
        table[k::slot_of(g::kGsBindingRecordsIn)] = memory->address;
        table[k::slot_of(g::kTessBindingPatches)] = memory->address + records_bytes;
        table[k::slot_of(g::kTessBindingFactors)] = memory->address - memory->offset + patch_start * factor_bytes;
        vertex.group_count_x = (threads + g::kGsKernelLocalSize - 1) / g::kGsKernelLocalSize;
        control.group_count_x = static_cast<u32>((patches + run - 1) / run);
        if (!hoist(state, HoistStep::Vertex, vertex) || !hoist(state, HoistStep::Control, control)) return false;
        if (!rasterize) return true;
        call.tessellation_factors = memory->buffer;
        call.patch_start = patch_start;
        call.patch_count = static_cast<u32>(patches);
        return submit_draw(state, entry, pass_desc, call);
    }

    // The GPU counts and places everything.
    const auto args = take_stage_args(state);
    if (!args || !use_stage_arena(state)) return refuse(__LINE__);
    auto& hoisted = *state.hoisted;
    auto* const arena = hoisted.arena->buffer();
    if (direct) {
        const u32 last = params.indexed ? static_cast<u32>(params.vertex_offset) : params.first_instance;
        const std::array<u32, 5> command{params.count, params.instances, params.first, last, params.first_instance};
        std::ranges::copy(command, draw.command);
    } else if (params.indirect_offset % 4 || !params.indirect->device_address()) {
        return refuse(__LINE__);
    }
    k::Setup setup{};
    setup.draw = block->address;
    setup.args = args->address;
    setup.control = hoisted.arena_control;
    setup.arena = arena->device_address();
    setup.command = direct ? block->address + offsetof(k::DrawBlock, command)
                           : params.indirect->device_address() + params.indirect_offset;
    setup.arena_slots = static_cast<u32>(hoisted.arena->size() / 16);
    setup.factor_units = static_cast<u32>(hoisted.arena->size() / k::kFactorShare / k::kFactorUnitBytes);
    setup.indexed = params.indexed ? 1u : 0u;
    setup.index_elements = static_cast<u32>(std::min<u64>(index_elements, 0xFFFFFFFFull));
    setup.control_points = points;
    setup.input_slots = layout.control_inputs.slots();
    setup.patch_slots = layout.patch_slots();
    setup.patches_per_group = run;
    setup.factor_words = layout.factor_words();
    setup.form = static_cast<u32>(layout.form);
    setup.domain = *modes.domain == g::TessDomain::Isolines    ? 1u
                   : *modes.domain == g::TessDomain::Triangles ? 2u
                                                               : 3u;
    setup.partitioning = *modes.spacing == g::TessSpacing::Equal           ? 1u
                         : *modes.spacing == g::TessSpacing::FractionalOdd ? 3u
                                                                           : 4u;
    setup.primitive = modes.point_mode                             ? 1u
                      : *modes.domain == g::TessDomain::Isolines ? 2u
                      : *modes.clockwise                         ? 3u
                                                                 : 4u;
    if (gs) {
        setup.evaluated_slots = setup.record_slots = gs->records.slots();
        setup.invocations = gs->info.invocations;
        setup.max_vertices = gs->info.max_vertices;
        setup.indices = gs->info.indices_per_invocation();
        setup.position_slot = gs->records.position_slot();
    }
    // A dispatch of the count `words` into the argument record.
    const auto counted = [&](g::BackendDispatchCall& dispatch, u32 words) {
        dispatch.indirect = {args->buffer, args->offset + words * sizeof(u32)};
    };
    auto resolve = own_dispatch(tessellation_kernel(static_cast<u32>(k::Kernel::Resolve)), 1, setup);
    counted(vertex, k::kArgsVertex);
    counted(control, k::kArgsControl);
    if (!hoist(state, HoistStep::Resolve, resolve) || !hoist(state, HoistStep::Vertex, vertex) ||
        !hoist(state, HoistStep::Control, control)) return false;
    if (native) {
        if (!rasterize) return true;
        call.tessellation_factors = arena;
        call.patch_start = call.patch_count = 0;
        call.indirect = {args->buffer, args->offset + k::kArgsDraw * sizeof(u32)};
        return submit_draw(state, entry, pass_desc, call);
    }
    // Statistics alone: the control kernel has counted all but a geometry
    // shader's.
    if (!rasterize && !gs) return true;
    const auto* const tessellator = tessellation_kernel(static_cast<u32>(k::Kernel::Patch));
    auto count = own_dispatch(tessellator, k::kPatchThreads, setup);
    counted(count, k::kArgsPatches);
    auto place = own_dispatch(tessellation_kernel(static_cast<u32>(k::Kernel::Place)), k::kPlaceThreads, setup);
    k::Setup writing = setup;
    writing.write = 1;
    auto write = own_dispatch(tessellator, k::kPatchThreads, writing);
    counted(write, k::kArgsPatches);
    if (!hoist(state, HoistStep::CountPoints, count) || !hoist(state, HoistStep::Place, place) ||
        !hoist(state, HoistStep::WritePoints, write)) return false;
    if (gs) {
        auto evaluate = stage(tess.evaluation_kernel.get(), tess.evaluation_push, k::kTable, g::kGsKernelLocalSize);
        auto geometry = stage(gs->geometry_kernel.get(), gs->geometry_push, offsetof(k::DrawBlock, after),
                              g::kGsKernelLocalSize);
        counted(evaluate, k::kArgsEvaluate);
        counted(geometry, k::kArgsGeometry);
        if (!hoist(state, HoistStep::Evaluate, evaluate) || !hoist(state, HoistStep::Geometry, geometry)) return false;
        if (!rasterize) return true;
    }
    call.index_buffer = arena;
    call.index_32bit = true;
    call.index_buffer_offset = 0;
    call.index_count = 0;
    call.base_vertex = 0;
    call.indirect = {args->buffer, args->offset + k::kArgsDraw * sizeof(u32)};
    // Every index names a point or record of this draw.
    call.indirect_index_span_proven = true;
    return submit_draw(state, entry, pass_desc, call);
}

} // namespace vitreo::winapi::vulkan
