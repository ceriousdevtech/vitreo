// SPDX-License-Identifier: LGPL-2.1-only
#include "winapi/graphics/vulkan/vulkan.hpp"
#include "winapi/graphics/vulkan/refusal_log.hpp"
#include "winapi/graphics/vulkan/vulkan_switches.hpp"

#include "core/memory/guest_memory.hpp"
#include "graphics/contracts/backend_bindings.hpp"
#include "graphics/contracts/backend_device.hpp"
#include "graphics/shaders/glsl_to_spirv.hpp"
#include "graphics/shaders/spirv_depth_bounds.hpp"
#include "graphics/shaders/spirv_dispatch_base.hpp"
#include "graphics/shaders/spirv_robust_access.hpp"
#include "graphics/shaders/spirv_specialize.hpp"
#include "graphics/shaders/spirv_to_msl.hpp"
#include "graphics/shaders/spirv_vertex_pull.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/graphics/vulkan/chain.hpp"
#include "winapi/graphics/vulkan/formats.hpp"
#include "winapi/graphics/vulkan/handle_args.hpp"
#include "winapi/graphics/vulkan/instance_layout.hpp"
#include "winapi/graphics/vulkan/warn_once.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <bitset>
#include <cstdio>
#include <unistd.h>
#include <cstdlib>
#include <atomic>
#include <functional>
#include <mutex>
#include <set>
#include <optional>
#include <string>
#include <unordered_set>

/// @file pipelines.cpp
/// @brief Compute and graphics pipeline creation and binding.
///
/// Contract: Vulkan spec "Pipelines" (VkComputePipelineCreateInfo,
/// VkGraphicsPipelineCreateInfo and every fixed-function state structure it
/// points at, "Specialization Constants", "Pipeline Derivatives"),
/// "Fixed-Function Vertex Processing", "Rasterization", "Fragment
/// Operations", "The Framebuffer" (blending) and vkCmdBindPipeline.
///
/// A graphics pipeline compiles its vertex shader with its vertex input
/// pulled from buffers (spirv_vertex_pull.hpp: the pull table binds at
/// BACKEND_VERTEX_BUFFER_BASE) and its y flipped into Metal clip space; its
/// fragment shader writes only the subpass's colour attachments. Every
/// fixed-function value the backend takes per draw is kept here, with the
/// mask of states the pipeline leaves dynamic.

namespace vitreo::winapi::inline vulkan {
namespace {
/// Image atomics (OpImageTexelPointer) are native in MSL 3.1; below it
/// SPIRV-Cross emulates each atomic image with a companion buffer the Vulkan
/// set layout has no slot for. Shaders that use them translate at 3.1, as the
/// D3D path does for typed UAV atomics (raise_msl_version_for_typed_uav_atomics);
/// their textures carry MTLTextureUsageShaderAtomic (metal_atomic_usage).
void raise_msl_version_for_image_atomics(::vitreo::graphics::MslCompileOptions& options, const std::vector<u32>& words) {
    constexpr u32 op_image_texel_pointer = 60;  // SPIR-V spec, OpImageTexelPointer
    for (usize i = 5; i < words.size();) {
        const u32 count = words[i] >> 16;
        if (count == 0) return;
        if ((words[i] & 0xFFFFu) == op_image_texel_pointer) {
            if (options.msl_version < 30100u) options.msl_version = 30100u;
            return;
        }
        i += count;
    }
}
/// The Metal math mode a compute or fragment module's float contract
/// allows. Relaxed reassociates and contracts, as Vulkan allows an
/// undecorated operation, and still keeps INF and NaN. Vertex stages stay
/// Safe: programs draw one surface with two vertex shaders and test EQUAL.
[[nodiscard]] ::vitreo::graphics::BackendMathMode math_mode_for_spirv(const std::vector<u32>& words) {
    return ::vitreo::graphics::spirv_requires_exact_math(words.data(), words.size())
               ? ::vitreo::graphics::BackendMathMode::Safe
               : ::vitreo::graphics::BackendMathMode::Relaxed;
}
/// VITREO_VULKAN_DIAG: keep a module SPIRV-Cross refused, with the Vulkan
/// set layouts it was given, so the failure can be reproduced offline.
void dump_failed_translation(const std::vector<u32>& words, const ::vitreo::graphics::MslCompileOptions& options) {
    static const bool diag = switches::vulkan::vulkan_diag.enabled();
    if (!diag) return;
    static std::atomic<u32> serial{0};
    const u32 n = serial.fetch_add(1);
    if (n >= 24) return;
    char path[96];
    std::snprintf(path, sizeof(path), "/tmp/vitreo-vk-failed-%d-%u.spv", static_cast<int>(::getpid()), n);
    if (FILE* f = std::fopen(path, "wb")) {
        std::fwrite(words.data(), sizeof(u32), words.size(), f);
        std::fclose(f);
    }
    std::fprintf(stderr, "[vulkan] failed module saved to %s\n", path);
    for (u32 set = 0; set < options.vulkan_sets.size(); ++set) {
        const auto& vk = options.vulkan_sets[set];
        if (!vk.active) continue;
        std::fprintf(stderr, "[vulkan]   set %u: buffer %u slots %u sizes-slot %u\n", set, vk.metal_buffer_index,
                     vk.slot_count, vk.buffer_size_slot);
        for (const auto& b : vk.bindings) {
            std::fprintf(stderr, "[vulkan]     binding %u count %u kind %u first %u sampler_first %u\n", b.binding,
                         b.count, static_cast<u32>(b.kind), b.first, b.sampler_first);
        }
    }
}
namespace l = vulkan_instance_layout;
using ::vitreo::graphics::VertexComponentKind;
using ::vitreo::graphics::VertexPacking;

struct VertexFormatRow {
    u32 vk;
    VertexPacking packing;
    VertexComponentKind kind;
    u8 components;
    u8 bits;
    bool swap_rb;
};
constexpr VertexFormatRow kVertexFormats[] = {
#include "winapi/graphics/vulkan/vertex_format_table.inc"
};

const VertexFormatRow* vertex_format(u32 vk) {
    for (const auto& row : kVertexFormats) {
        if (row.vk == vk) return &row;
    }
    return nullptr;
}

/// Device limits a pipeline is validated against (reported by
/// vkGetPhysicalDeviceProperties).
constexpr u32 kMaxVertexInputAttributeOffset = 2047;
constexpr u32 kMaxVertexInputBindingStride = 2048;

/// Releases the manager lock for a span of pipeline creation and takes it
/// back when the span ends, on every return path. vkCreate*Pipelines may run
/// on many threads at once (only an externally synchronized pipeline cache is
/// serialized by the application), and translating and compiling a pipeline
/// takes milliseconds to seconds; under the lock it also blocked every
/// vkCmd* on every other thread, the render thread included. The objects a
/// creation reads -- device, layout, render pass, shader modules -- must stay
/// valid for the whole call (their vkDestroy* VUIDs), and map references stay
/// valid while other threads insert.
class UnlockedSpan {
public:
    explicit UnlockedSpan(std::unique_lock<StateMutex>& lock) : m_lock(lock) { m_lock.unlock(); }
    ~UnlockedSpan() { m_lock.lock(); }
    UnlockedSpan(const UnlockedSpan&) = delete;
    UnlockedSpan& operator=(const UnlockedSpan&) = delete;

private:
    std::unique_lock<StateMutex>& m_lock;
};

using vulkan_diag::warn_once;

float read_float(Marshaler& m, GuestAddr at) {
    const auto bits = m.memory().read_u32(at);
    return bits ? std::bit_cast<float>(bits.value()) : 0.0f;
}

std::optional<::vitreo::graphics::BackendBlendFactor> blend_factor(u32 value) {
    using F = ::vitreo::graphics::BackendBlendFactor;
    // VkBlendFactor 0..18 (vulkan_core.h).
    static constexpr std::array<F, 19> kFactors{
        F::Zero, F::One, F::SourceColor, F::OneMinusSourceColor, F::DestinationColor,
        F::OneMinusDestinationColor, F::SourceAlpha, F::OneMinusSourceAlpha, F::DestinationAlpha,
        F::OneMinusDestinationAlpha, F::BlendColor, F::OneMinusBlendColor, F::BlendAlpha,
        F::OneMinusBlendAlpha, F::SourceAlphaSaturated, F::Source1Color, F::OneMinusSource1Color,
        F::Source1Alpha, F::OneMinusSource1Alpha};
    static_assert(kFactors.size() == l::blend_one_minus_src1_alpha + 1);
    if (value >= kFactors.size()) return std::nullopt;
    return kFactors[value];
}

bool dual_source_factor(u32 value) { return value >= 15 && value <= l::blend_one_minus_src1_alpha; }

// VkCompareOp, VkStencilOp and VkBlendOp list their values in the backend
// enums' order (vulkan_core.h; backend_render_state.hpp).
static_assert(l::compare_always == static_cast<unsigned>(::vitreo::graphics::BackendCompare::Always));
static_assert(l::stencil_op_decrement_wrap == static_cast<unsigned>(::vitreo::graphics::BackendStencilOperation::DecrementWrap));
static_assert(l::blend_op_max == static_cast<unsigned>(::vitreo::graphics::BackendBlendOperation::Max));

::vitreo::graphics::BackendPrimitiveClass primitive_class(::vitreo::graphics::BackendPrimitiveTopology topology) {
    using C = ::vitreo::graphics::BackendPrimitiveClass;
    using T = ::vitreo::graphics::BackendPrimitiveTopology;
    if (topology == T::PointList) return C::Point;
    if (topology == T::LineList || topology == T::LineStrip) return C::Line;
    return C::Triangle;
}

/// Bytes [first, end) of the push-constant space covered by ranges that
/// include `stage` (VUID-VkGraphicsPipelineCreateInfo-layout-07987).
template <class Range>
bool push_covered(const std::vector<Range>& ranges, u32 stage, usize first, usize end) {
    // Bytes of push-constant space: at least maxPushConstantsSize (256); 4 KiB
    // is Metal's setBytes limit, past anything a layout can name.
    std::bitset<4096> covered;
    for (const auto& range : ranges) {
        if (!(range.stages & stage)) continue;
        for (u32 at = range.offset; at < range.offset + range.size && at < covered.size(); ++at) covered.set(at);
    }
    for (usize at = first; at < end; ++at) {
        if (at >= covered.size() || !covered.test(at)) return false;
    }
    return true;
}

/// Every resource a stage declares is in the layout, visible to the stage
/// (VUID-VkGraphicsPipelineCreateInfo-layout-07988).
template <class Layout>
bool resources_in_layout(const ::vitreo::graphics::CompiledShader& shader, const Layout& layout,
                         u32 stage, u32 own_set = ~0u) {
    for (const auto& binding : shader.bindings) {
        if (binding.set == own_set) continue;  // the vertex-pull buffers this pipeline added
        if (binding.set >= layout.sets.size()) return false;
        const auto* const declaration = layout.sets[binding.set]->find(binding.binding);
        if (declaration == nullptr || !declaration->layout->count || !(declaration->layout->stages & stage)) {
            return false;
        }
    }
    return true;
}

/// A refused create info: VK_ERROR_VALIDATION_FAILED, naming the check
/// under VITREO_TRACE (the guest sees only the code).
u32 refuse(int line) {
    VITREO_TRACE("[vulkan] pipeline create info refused (pipelines.cpp:%d)\n", line);
    // VITREO_VULKAN_DIAG: name the rule once per line, since the guest sees
    // only VK_ERROR_VALIDATION_FAILED.
    {
        static std::mutex mutex;
        static std::set<int> reported;
        std::lock_guard lock(mutex);
        if (reported.insert(line).second) {
            std::fprintf(stderr, "[vulkan] pipeline create info refused by pipelines.cpp:%d\n", line);
        }
    }
    return l::validation_failed;
}
#define VK_REFUSE() refuse(__LINE__)

/// A create-info `pNext` chain this device reads nothing from: every
/// structure that may extend it belongs to an extension (or a later core
/// version) this device does not expose, so the walk skips them (spec "Valid
/// Usage for Structure Pointer Chains"). False when the chain is unreadable
/// or repeats an sType.
bool skip_chain(Marshaler& m, GuestAddr chain) {
    return vulkan_chain::walk(m, chain, [](u32, GuestAddr) { return true; });
}

u64 hash_combine(u64 seed, u64 value) { return seed ^ (value + 0x9e3779b97f4a7c15ull + (seed << 6) + (seed >> 2)); }

} // namespace

u32 VulkanManager::check_pipeline_flags(Marshaler& m, u32 flags, u64 base_handle, i32 base_index, u32 index,
                                        const std::vector<u32>& batch_flags, u64 device) {
    (void)m;
    // VkPipelineCreateFlagBits of core 1.0-1.2. VIEW_INDEX_FROM_DEVICE_INDEX
    // (1.1): ViewIndex reads DeviceIndex, which is 0 on this one-device
    // group (the draw passes 0 for every view). Every other bit belongs to
    // an extension or a later version this device does not expose
    // (VUID-Vk*PipelineCreateInfo-flags-parameter).
    constexpr u32 known = l::pipeline_disable_optimization | l::pipeline_allow_derivatives | l::pipeline_derivative |
                          l::pipeline_dispatch_base | l::pipeline_view_index_from_device_index;
    if (flags & ~known) return VK_REFUSE();
    if (!(flags & l::pipeline_derivative)) return VK_SUCCESS;
    // "Pipeline Derivatives": exactly one of basePipelineHandle and
    // basePipelineIndex names a parent created with ALLOW_DERIVATIVES; an
    // index names an earlier element of the same call.
    if (base_handle && base_index != -1) return VK_REFUSE();
    if (base_handle) {
        const auto parent = m_pipelines.find(base_handle);
        if (parent == m_pipelines.end() || parent->second.device != device) return VK_REFUSE();
        return VK_SUCCESS;
    }
    if (base_index < 0 || static_cast<u32>(base_index) >= index ||
        !(batch_flags[static_cast<u32>(base_index)] & l::pipeline_allow_derivatives)) return VK_REFUSE();
    return VK_SUCCESS;
}

u32 VulkanManager::prepare_stage(Marshaler& m, GuestAddr stage, u64 device, PreparedStage& out) {
    const bool wide = m.cpu_is_64bit();
    const auto type = m.memory().read_u32(stage + l::PipelineShaderStageCreateInfo_sType(wide));
    const auto next = m.read_ptr(stage + l::PipelineShaderStageCreateInfo_pNext(wide));
    const auto flags = m.memory().read_u32(stage + l::PipelineShaderStageCreateInfo_flags(wide));
    const auto stage_bit = m.memory().read_u32(stage + l::PipelineShaderStageCreateInfo_stage(wide));
    const auto module = m.memory().read_u64(stage + l::PipelineShaderStageCreateInfo_module(wide));
    const auto name = m.read_ptr(stage + l::PipelineShaderStageCreateInfo_pName(wide));
    const auto spec = m.read_ptr(stage + l::PipelineShaderStageCreateInfo_pSpecializationInfo(wide));
    if (!type || !next || !flags || !stage_bit || !module || !name || !spec || !name.value() ||
        type.value() != l::PipelineShaderStageCreateInfo_type) return VK_REFUSE();
    // RequiredSubgroupSize, ShaderModuleCreateInfo (maintenance5), debug
    // names, robustness and module identifiers: none exposed, skipped.
    if (!skip_chain(m, next.value())) return VK_REFUSE();
    // Both defined flags need subgroupSizeControl, which this device does
    // not offer (VUID-VkPipelineShaderStageCreateInfo-flags-02784/02785).
    if (flags.value()) return VK_REFUSE();
    if (!std::has_single_bit(stage_bit.value())) return VK_REFUSE();
    const auto module_it = m_shader_modules.find(module.value());
    if (module_it == m_shader_modules.end() || module_it->second.device != device) return VK_REFUSE();
    const auto entry = m.read_ansi_string(name.value());
    if (!entry || entry.value().empty()) return VK_REFUSE();
    out.stage = stage_bit.value();
    out.entry = entry.value();
    out.words.assign(module_it->second.words.get(), module_it->second.words.get() + module_it->second.word_count);

    if (spec.value()) {
        // VkSpecializationInfo: dataSize and VkSpecializationMapEntry::size are size_t.
        const GuestAddr info = spec.value();
        const auto read_size = [&](GuestAddr at) -> std::optional<u64> {
            if (wide) {
                const auto v = m.memory().read_u64(at);
                return v ? std::optional<u64>(v.value()) : std::nullopt;
            }
            const auto v = m.memory().read_u32(at);
            return v ? std::optional<u64>(v.value()) : std::nullopt;
        };
        const auto count = m.memory().read_u32(info + l::SpecializationInfo_mapEntryCount(wide));
        const auto entries = m.read_ptr(info + l::SpecializationInfo_pMapEntries(wide));
        const auto data_size = read_size(info + l::SpecializationInfo_dataSize(wide));
        const auto data = m.read_ptr(info + l::SpecializationInfo_pData(wide));
        if (!count || !entries || !data_size || !data) return VK_REFUSE();
        if ((count.value() && !entries.value()) || (data_size.value() && !data.value())) return VK_REFUSE();
        std::vector<u8> bytes(static_cast<usize>(data_size.value()));
        if (!bytes.empty() &&
            m.memory().read_bytes(data.value(), reinterpret_cast<Byte*>(bytes.data()), bytes.size()).is_err()) {
            return VK_REFUSE();
        }
        std::vector<::vitreo::graphics::Specialization> values;
        std::set<u32> ids;
        const usize stride = l::SpecializationMapEntry_size(wide);
        for (u32 i = 0; i < count.value(); ++i) {
            const GuestAddr at = entries.value() + u64{i} * stride;
            const auto id = m.memory().read_u32(at + l::SpecializationMapEntry_constantID(wide));
            const auto offset = m.memory().read_u32(at + l::SpecializationMapEntry_offset(wide));
            const auto size = read_size(at + l::SpecializationMapEntry_size_member(wide));
            if (!id || !offset || !size) return VK_REFUSE();
            // VUID-VkSpecializationInfo-offset-00773 / -pMapEntries-00774 /
            // -constantID-04911.
            if (u64{offset.value()} + size.value() > bytes.size() || !ids.insert(id.value()).second) {
                return VK_REFUSE();
            }
            values.push_back({id.value(), {bytes.begin() + offset.value(),
                                           bytes.begin() + offset.value() + static_cast<usize>(size.value())}});
        }
        auto specialized = ::vitreo::graphics::apply_specialization(out.words, values);
        if (!specialized.valid()) {
            VITREO_TRACE("[vulkan] specialization refused: %s\n", specialized.failure.c_str());
            return VK_REFUSE();
        }
        out.words = std::move(specialized.words);
    }
    if (m_devices.at(device).robust_buffer_access) {
        auto robust = ::vitreo::graphics::apply_robust_buffer_access(out.words);
        if (!robust.valid()) {
            warn_once("vkCreate*Pipelines: robust buffer access for a shader: " + robust.failure);
            return l::unknown_error;
        }
        out.words = std::move(robust.words);
    }
    return VK_SUCCESS;
}

void VulkanManager::impl_vkCreateComputePipelines(Marshaler& m) {
    const u64 device = m.arg_ptr(0);
    usize arg = 1;
    const u64 cache = vulkan_args::read_handle64(m, arg);
    const auto count = m.arg32(arg++);
    const auto infos = m.arg_ptr(arg++);
    arg++;  // pAllocator: accepted, not called
    const auto output = m.arg_ptr(arg);
    const bool wide = m.cpu_is_64bit();
    const usize stride = l::ComputePipelineCreateInfo_size(wide);
    m.set_return(l::validation_failed);
    if (!count || !infos || !output || !m.memory().is_mapped(infos, u64{count} * stride) ||
        !m.memory().is_mapped(output, u64{count} * sizeof(u64))) { (void)VK_REFUSE(); return; }
    for (u32 i = 0; i < count; ++i) {
        if (m.write_u64(output + u64{i} * sizeof(u64), 0).is_err()) { (void)VK_REFUSE(); return; }
    }
    std::unique_lock lock(m_queue_mutex);
    if (!m_devices.contains(device)) { (void)VK_REFUSE(); return; }
    if (cache) {
        const auto it = m_pipeline_caches.find(cache);
        if (it == m_pipeline_caches.end() || it->second.device != device) { (void)VK_REFUSE(); return; }
    }
    // pAllocator: host memory is the implementation's own; the callbacks are
    // accepted and not called (spec "Memory Allocation").
    std::vector<u32> batch_flags(count, 0);
    for (u32 i = 0; i < count; ++i) {
        batch_flags[i] = m.memory().read_u32(infos + u64{i} * stride + l::ComputePipelineCreateInfo_flags(wide)).value_or(0);
    }

    const auto create = [&](u32 index, GuestAddr info, GuestAddr result) -> u32 {
        const auto type = m.memory().read_u32(info + l::ComputePipelineCreateInfo_sType(wide));
        const auto next = m.read_ptr(info + l::ComputePipelineCreateInfo_pNext(wide));
        const auto layout = m.memory().read_u64(info + l::ComputePipelineCreateInfo_layout(wide));
        // basePipelineHandle / basePipelineIndex follow the layout.
        const GuestAddr base_at = info + l::ComputePipelineCreateInfo_layout(wide) + 8;
        const auto base_handle = m.memory().read_u64(base_at);
        const auto base_index = m.memory().read_u32(base_at + 8);
        if (!type || !next || !layout || !base_handle || !base_index ||
            type.value() != l::ComputePipelineCreateInfo_type) return VK_REFUSE();
        // Creation feedback, robustness, PipelineCreateFlags2, ...: skipped.
        if (!skip_chain(m, next.value())) return VK_REFUSE();
        if (const u32 status = check_pipeline_flags(m, batch_flags[index], base_handle.value(),
                                                    static_cast<i32>(base_index.value()), index, batch_flags, device);
            status != VK_SUCCESS) return status;
        PreparedStage stage;
        if (const u32 status = prepare_stage(m, info + l::ComputePipelineCreateInfo_stage(wide), device, stage);
            status != VK_SUCCESS) return status;
        if (stage.stage != l::shader_stage_compute) return VK_REFUSE();
        const auto layout_it = m_pipeline_layouts.find(layout.value());
        if (layout_it == m_pipeline_layouts.end() || layout_it->second->device != device) return VK_REFUSE();
        const auto& pipeline_layout = layout_it->second;
        // VK_PIPELINE_CREATE_DISPATCH_BASE_BIT: vkCmdDispatchBase may name a
        // non-zero base, carried past the guest's push constants.
        const bool dispatch_base = (batch_flags[index] & l::pipeline_dispatch_base) != 0;
        if (dispatch_base) {
            auto based = ::vitreo::graphics::apply_dispatch_base(stage.words, max_push_constants);
            if (!based.valid()) {
                warn_once("vkCreateComputePipelines: dispatch base for this shader: " + based.failure);
                return l::unknown_error;
            }
            stage.words = std::move(based.words);
        }

        ::vitreo::graphics::BackendComputePipelineDesc desc;
        std::pair<usize, usize> push_span;
        std::optional<UnlockedSpan> unlocked(std::in_place, lock);
        auto options = msl_options(*pipeline_layout);
        raise_msl_version_for_image_atomics(options, stage.words);
        const auto compiled = ::vitreo::graphics::compile_spirv_to_msl(stage.words.data(), stage.words.size(),
                                                             ::vitreo::graphics::ShaderStage::Compute, options, stage.entry,
                                                             &desc.compute_entry_point, &push_span);
        if (!compiled.valid()) {
            std::fprintf(stderr, "[vulkan] compute shader translation failed: %s\n", compiled.failure.c_str());
            dump_failed_translation(stage.words, options);
            return l::unknown_error;
        }
        if (!resources_in_layout(compiled, *pipeline_layout, l::shader_stage_compute)) return VK_REFUSE();
        // The guest's part of the push-constant block lies in compute ranges
        // (the dispatch base past it is this pipeline's own).
        const usize guest_end = dispatch_base ? std::min<usize>(push_span.second, max_push_constants) : push_span.second;
        if (compiled.uses_push_constants && push_span.first < guest_end &&
            !push_covered(pipeline_layout->push_ranges, l::shader_stage_compute, push_span.first, guest_end)) {
            return VK_REFUSE();
        }
        const std::array local{compiled.workgroup_size_x, compiled.workgroup_size_y, compiled.workgroup_size_z};
        for (usize axis = 0; axis < local.size(); ++axis) {
            if (!local[axis] || local[axis] > VulkanManager::kComputeGroupSize[axis]) return VK_REFUSE();
        }
        if (u64{local[0]} * local[1] * local[2] > VulkanManager::kComputeGroupInvocations) return VK_REFUSE();
        desc.compute_shader_msl = compiled.msl_text();
        desc.math_mode = math_mode_for_spirv(stage.words);
        if (!m_backend || !m_backend->available()) return l::unknown_error;
        ::vitreo::graphics::last_pipeline_failure().clear();
        auto pipeline = m_backend->create_compute_pipeline(desc);
        if (!pipeline || !pipeline->valid()) {
            std::fprintf(stderr, "[vulkan] compute pipeline creation failed: %s\n",
                         ::vitreo::graphics::last_pipeline_failure().c_str());
            dump_failed_translation(stage.words, options);
            return l::unknown_error;
        }
        unlocked.reset();
        const u64 handle = allocate_handle();
        if (m.write_u64(result, handle).is_err()) return VK_REFUSE();
        PipelineState state{};
        state.device = device;
        state.compute = std::move(pipeline);
        state.local_size = local;
        state.compute_push = pipeline_layout->compute_push;
        state.uses_push_constants = compiled.uses_push_constants;
        state.layout = pipeline_layout;
        state.dispatch_base = dispatch_base;
        state.entry = desc.compute_entry_point;
        for (const auto& binding : compiled.bindings) {
            if (binding.set < 32) state.used_sets |= 1u << binding.set;
        }
        m_pipelines.emplace(handle, std::move(state));
        return VK_SUCCESS;
    };
    u32 status = VK_SUCCESS;
    for (u32 i = 0; i < count; ++i) {
        const u32 result = create(i, infos + u64{i} * stride, output + u64{i} * sizeof(u64));
        if (result != VK_SUCCESS && status == VK_SUCCESS) status = result;
    }
    m.set_return(status);
}

/// The shader stages: vertex required; geometry (with geometryShader), both
/// tessellation stages (with tessellationShader) and fragment optional.
u32 VulkanManager::read_graphics_stages(Marshaler& m, u64 device, u32 stage_count, GuestAddr stages,
                                        GraphicsPipelineBuild& build) {
    const bool wide = m.cpu_is_64bit();
    if (!stage_count || !stages) return VK_REFUSE();
    std::vector<PreparedStage> all(stage_count);
    for (u32 i = 0; i < stage_count; ++i) {
        const GuestAddr at = stages + u64{i} * l::PipelineShaderStageCreateInfo_size(wide);
        if (const u32 status = prepare_stage(m, at, device, all[i]); status != VK_SUCCESS) return status;
    }
    for (u32 i = 0; i < stage_count; ++i) {
        PreparedStage prepared = all[i];
        if (prepared.stage == l::shader_stage_vertex && build.vertex_stage.stage == 0) {
            build.vertex_stage = std::move(prepared);
        } else if (prepared.stage == l::shader_stage_fragment && !build.has_fragment) {
            build.fragment_stage = std::move(prepared);
            build.has_fragment = true;
        } else if (prepared.stage == l::shader_stage_geometry && !build.has_geometry &&
                   m_devices.at(device).geometry_shader) {
            // VUID-VkPipelineShaderStageCreateInfo-stage-00704: geometryShader enabled.
            build.geometry_stage = std::move(prepared);
            build.has_geometry = true;
        } else if (prepared.stage == l::shader_stage_tess_control && !build.control_stage.stage &&
                   m_devices.at(device).tessellation_shader) {
            // VUID-VkPipelineShaderStageCreateInfo-stage-00705: tessellationShader enabled.
            build.control_stage = std::move(prepared);
        } else if (prepared.stage == l::shader_stage_tess_eval && !build.evaluation_stage.stage &&
                   m_devices.at(device).tessellation_shader) {
            build.evaluation_stage = std::move(prepared);
        } else {
            // Which stage bit was refused (a repeated stage, or geometry or
            // tessellation without its feature).
            {
                static std::mutex mutex;
                static std::set<u32> reported;
                std::lock_guard lock(mutex);
                if (reported.insert(prepared.stage).second) {
                    std::fprintf(stderr,
                                 "[vulkan] graphics stage refused: stage=0x%x has_vs=%u has_fs=%u\n",
                                 prepared.stage, build.vertex_stage.stage != 0, build.has_fragment);
                }
                // VITREO_VULKAN_DIAG: every stage of the pipeline, for offline study.
                static std::atomic<u32> serial{0};
                if (const u32 n = serial.fetch_add(1); n < 32 && switches::vulkan::vulkan_diag.enabled()) {
                    for (const auto& s : all) {
                        char path[112];
                        std::snprintf(path, sizeof(path), "/tmp/vitreo-vk-refused-%d-%u-stage%x.spv",
                                      static_cast<int>(::getpid()), n, s.stage);
                        if (FILE* f = std::fopen(path, "wb")) {
                            std::fwrite(s.words.data(), sizeof(u32), s.words.size(), f);
                            std::fclose(f);
                        }
                    }
                    std::fprintf(stderr, "[vulkan] refused pipeline %u's stages saved to /tmp/vitreo-vk-refused-%d-%u-*\n",
                                 n, static_cast<int>(::getpid()), n);
                }
            }
            return VK_REFUSE();  // a repeated stage, or one whose feature is off
        }
    }
    if (build.vertex_stage.stage == 0) return VK_REFUSE();
    // VUID-VkGraphicsPipelineCreateInfo-pStages-00729 / -00730: both
    // tessellation stages, or neither.
    if ((build.control_stage.stage != 0) != (build.evaluation_stage.stage != 0)) return VK_REFUSE();
    build.has_tessellation = build.control_stage.stage != 0;
    return VK_SUCCESS;
}

/// VkPipelineTessellationStateCreateInfo and its domain origin
/// (VUID-VkGraphicsPipelineCreateInfo-pStages-09022).
u32 VulkanManager::read_graphics_tessellation(Marshaler& m, GuestAddr tessellation_state, GraphicsPipelineState& state,
                                              GraphicsPipelineBuild& build) {
    const bool wide = m.cpu_is_64bit();
    const auto u32_at = [&](GuestAddr at) { return m.memory().read_u32(at); };
    if (!tessellation_state) return VK_REFUSE();
    const auto type = u32_at(tessellation_state + l::PipelineTessellationStateCreateInfo_sType(wide));
    const auto next = m.read_ptr(tessellation_state + l::PipelineTessellationStateCreateInfo_pNext(wide));
    const auto flags = u32_at(tessellation_state + l::PipelineTessellationStateCreateInfo_flags(wide));
    const auto points = u32_at(tessellation_state + l::PipelineTessellationStateCreateInfo_patchControlPoints(wide));
    // VUID-VkPipelineTessellationStateCreateInfo-patchControlPoints-01214.
    if (!type || !next || !flags || !points || type.value() != l::TessellationStateCreateInfo_type || flags.value() ||
        !points.value() || points.value() > kMaxPatchControlPoints) return VK_REFUSE();
    state.patch_control_points = points.value();
    const bool walked = vulkan_chain::walk(m, next.value(), [&](u32 chained, GuestAddr at) {
        if (chained != l::TessellationDomainOriginStateCreateInfo_type) return true;
        const auto origin = u32_at(at + l::PipelineTessellationDomainOriginStateCreateInfo_domainOrigin(wide));
        if (!origin || origin.value() > l::tessellation_domain_origin_lower_left) return false;
        build.lower_left_origin = origin.value() == l::tessellation_domain_origin_lower_left;
        return true;
    });
    return walked ? VK_SUCCESS : VK_REFUSE();
}

/// VkPipelineDynamicStateCreateInfo (VUID-VkPipelineDynamicStateCreateInfo-pDynamicStates-01442).
u32 VulkanManager::read_graphics_dynamic_states(Marshaler& m, GuestAddr dynamic_state, GraphicsPipelineState& state) {
    const bool wide = m.cpu_is_64bit();
    const auto& memory = m.memory();
    const auto u32_at = [&](GuestAddr at) { return memory.read_u32(at); };
    const auto ptr_at = [&](GuestAddr at) { return m.read_ptr(at); };
    const auto field = [&](GuestAddr base, l::Offset offset) { return base + offset(wide); };
    const GuestAddr ds = dynamic_state;
    const auto ds_type = u32_at(field(ds, l::PipelineDynamicStateCreateInfo_sType));
    const auto ds_next = ptr_at(field(ds, l::PipelineDynamicStateCreateInfo_pNext));
    const auto ds_flags = u32_at(field(ds, l::PipelineDynamicStateCreateInfo_flags));
    const auto ds_count = u32_at(field(ds, l::PipelineDynamicStateCreateInfo_dynamicStateCount));
    const auto ds_list = ptr_at(field(ds, l::PipelineDynamicStateCreateInfo_pDynamicStates));
    if (!ds_type || !ds_next || !ds_flags || !ds_count || !ds_list ||
        ds_type.value() != l::DynamicStateCreateInfo_type || !skip_chain(m, ds_next.value()) ||
        ds_flags.value() || (ds_count.value() && !ds_list.value())) return VK_REFUSE();
    for (u32 i = 0; i < ds_count.value(); ++i) {
        const auto value = u32_at(ds_list.value() + u64{i} * 4);
        if (!value) return VK_REFUSE();
        if (value.value() > l::dynamic_stencil_reference) {
            warn_once("vkCreateGraphicsPipelines: dynamic state " + std::to_string(value.value()));
            return l::unknown_error;
        }
        if (state.dynamic_states & (1u << value.value())) return VK_REFUSE();
        state.dynamic_states |= 1u << value.value();
    }
    return VK_SUCCESS;
}

/// VkPipelineRasterizationStateCreateInfo (required).
u32 VulkanManager::read_graphics_rasterization(Marshaler& m, u64 device, GuestAddr raster_state,
                                               GraphicsPipelineState& state) {
    const bool wide = m.cpu_is_64bit();
    const auto& memory = m.memory();
    const auto u32_at = [&](GuestAddr at) { return memory.read_u32(at); };
    const auto ptr_at = [&](GuestAddr at) { return m.read_ptr(at); };
    const auto field = [&](GuestAddr base, l::Offset offset) { return base + offset(wide); };
    const auto dynamic = [&](u32 which) { return (state.dynamic_states & (1u << which)) != 0; };
    if (!raster_state) return VK_REFUSE();
    const GuestAddr rs = raster_state;
    const auto rs_type = u32_at(field(rs, l::PipelineRasterizationStateCreateInfo_sType));
    const auto rs_next = ptr_at(field(rs, l::PipelineRasterizationStateCreateInfo_pNext));
    const auto rs_flags = u32_at(field(rs, l::PipelineRasterizationStateCreateInfo_flags));
    const auto clamp = u32_at(field(rs, l::PipelineRasterizationStateCreateInfo_depthClampEnable));
    const auto discard = u32_at(field(rs, l::PipelineRasterizationStateCreateInfo_rasterizerDiscardEnable));
    const auto polygon = u32_at(field(rs, l::PipelineRasterizationStateCreateInfo_polygonMode));
    const auto cull = u32_at(field(rs, l::PipelineRasterizationStateCreateInfo_cullMode));
    const auto front = u32_at(field(rs, l::PipelineRasterizationStateCreateInfo_frontFace));
    const auto bias = u32_at(field(rs, l::PipelineRasterizationStateCreateInfo_depthBiasEnable));
    if (!rs_type || !rs_next || !rs_flags || !clamp || !discard || !polygon || !cull || !front || !bias ||
        rs_type.value() != l::RasterizationStateCreateInfo_type || rs_flags.value()) return VK_REFUSE();
    if (!skip_chain(m, rs_next.value())) return VK_REFUSE();
    const auto& features = m_devices.at(device);
    // depthClampEnable needs depthClamp; a non-fill mode fillModeNonSolid
    // (VUID-...-depthClampEnable-00782, -polygonMode-01507).
    if ((clamp.value() && !features.depth_clamp) || polygon.value() > l::polygon_point ||
        (polygon.value() != l::polygon_fill && !features.fill_mode_non_solid) ||
        cull.value() > l::cull_both || front.value() > l::front_clockwise) return VK_REFUSE();
    if (polygon.value() == l::polygon_point) {
        warn_once("vkCreateGraphicsPipelines: VK_POLYGON_MODE_POINT");
        return l::unknown_error;
    }
    state.depth_clamp = clamp.value() != 0;
    state.rasterizer_discard = discard.value() != 0;
    state.fill = polygon.value() == l::polygon_line ? ::vitreo::graphics::BackendFillMode::Lines
                                                     : ::vitreo::graphics::BackendFillMode::Fill;
    state.cull = cull.value() == l::cull_front  ? ::vitreo::graphics::BackendCullMode::Front
                  : cull.value() == l::cull_back ? ::vitreo::graphics::BackendCullMode::Back
                                                 : ::vitreo::graphics::BackendCullMode::None;
    state.cull_both = cull.value() == l::cull_both;
    state.front_counter_clockwise = front.value() == l::front_counter_clockwise;
    state.depth_bias = bias.value() != 0;
    state.depth_bias_constant = read_float(m, field(rs, l::PipelineRasterizationStateCreateInfo_depthBiasConstantFactor));
    state.depth_bias_clamp = read_float(m, field(rs, l::PipelineRasterizationStateCreateInfo_depthBiasClamp));
    state.depth_bias_slope = read_float(m, field(rs, l::PipelineRasterizationStateCreateInfo_depthBiasSlopeFactor));
    state.line_width = read_float(m, field(rs, l::PipelineRasterizationStateCreateInfo_lineWidth));
    // lineWidth (VUID-VkGraphicsPipelineCreateInfo-pDynamicStates-00749,
    // wideLines) is checked once the topology is known: it governs only
    // rasterized lines. VUID -00755 (depthBiasClamp) only with depth bias.
    if (state.depth_bias && !dynamic(l::dynamic_depth_bias) && state.depth_bias_clamp != 0.0f &&
        !features.depth_bias_clamp) return VK_REFUSE();
    return VK_SUCCESS;
}

/// VkPipelineVertexInputStateCreateInfo into the pull layout, and
/// VkPipelineInputAssemblyStateCreateInfo.
u32 VulkanManager::read_graphics_vertex_input(Marshaler& m, u64 device, GuestAddr vertex_input,
                                              GuestAddr input_assembly, GuestAddr raster_state,
                                              GraphicsPipelineState& state, ::vitreo::graphics::VertexPullLayout& pull) {
    const bool wide = m.cpu_is_64bit();
    const auto& memory = m.memory();
    const auto u32_at = [&](GuestAddr at) { return memory.read_u32(at); };
    const auto ptr_at = [&](GuestAddr at) { return m.read_ptr(at); };
    const auto field = [&](GuestAddr base, l::Offset offset) { return base + offset(wide); };
    const auto dynamic = [&](u32 which) { return (state.dynamic_states & (1u << which)) != 0; };
    const GuestAddr vi = vertex_input;
    const auto vi_type = u32_at(field(vi, l::PipelineVertexInputStateCreateInfo_sType));
    const auto vi_next = ptr_at(field(vi, l::PipelineVertexInputStateCreateInfo_pNext));
    const auto vi_flags = u32_at(field(vi, l::PipelineVertexInputStateCreateInfo_flags));
    const auto binding_count = u32_at(field(vi, l::PipelineVertexInputStateCreateInfo_vertexBindingDescriptionCount));
    const auto bindings = ptr_at(field(vi, l::PipelineVertexInputStateCreateInfo_pVertexBindingDescriptions));
    const auto attribute_count = u32_at(field(vi, l::PipelineVertexInputStateCreateInfo_vertexAttributeDescriptionCount));
    const auto attributes = ptr_at(field(vi, l::PipelineVertexInputStateCreateInfo_pVertexAttributeDescriptions));
    if (!vi_type || !vi_next || !vi_flags || !binding_count || !bindings || !attribute_count || !attributes ||
        vi_type.value() != l::VertexInputStateCreateInfo_type || vi_flags.value() ||
        binding_count.value() > kMaxVertexBindings || attribute_count.value() > kMaxVertexAttributes ||
        (binding_count.value() && !bindings.value()) || (attribute_count.value() && !attributes.value())) {
        return VK_REFUSE();
    }
    if (!skip_chain(m, vi_next.value())) return VK_REFUSE();
    std::set<u32> seen;
    for (u32 i = 0; i < binding_count.value(); ++i) {
        const GuestAddr at = bindings.value() + u64{i} * l::VertexInputBindingDescription_size(wide);
        const auto binding = u32_at(field(at, l::VertexInputBindingDescription_binding));
        const auto stride = u32_at(field(at, l::VertexInputBindingDescription_stride));
        const auto rate = u32_at(field(at, l::VertexInputBindingDescription_inputRate));
        // VUID-VkVertexInputBindingDescription-binding-00618/stride-00619,
        // VUID-VkPipelineVertexInputStateCreateInfo-pVertexBindingDescriptions-00616.
        if (!binding || !stride || !rate || binding.value() >= kMaxVertexBindings ||
            stride.value() > kMaxVertexInputBindingStride || rate.value() > l::input_rate_instance ||
            !seen.insert(binding.value()).second) return VK_REFUSE();
        pull.bindings.push_back({binding.value(), stride.value(), rate.value() == l::input_rate_instance});
    }
    seen.clear();
    for (u32 i = 0; i < attribute_count.value(); ++i) {
        const GuestAddr at = attributes.value() + u64{i} * l::VertexInputAttributeDescription_size(wide);
        const auto location = u32_at(field(at, l::VertexInputAttributeDescription_location));
        const auto binding = u32_at(field(at, l::VertexInputAttributeDescription_binding));
        const auto format = u32_at(field(at, l::VertexInputAttributeDescription_format));
        const auto offset = u32_at(field(at, l::VertexInputAttributeDescription_offset));
        if (!location || !binding || !format || !offset || location.value() >= kMaxVertexAttributes ||
            offset.value() > kMaxVertexInputAttributeOffset || !seen.insert(location.value()).second ||
            std::ranges::none_of(pull.bindings, [&](const auto& b) { return b.binding == binding.value(); })) {
            return VK_REFUSE();
        }
        // VUID-VkVertexInputAttributeDescription-format-00623: the format
        // supports VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT.
        const auto* row = vertex_format(format.value());
        if (!row) return VK_REFUSE();
        ::vitreo::graphics::VertexAttributeFormat decoded{row->packing, row->kind, row->components, row->bits, row->swap_rb};
        pull.attributes.push_back({location.value(), binding.value(), offset.value(), decoded});
    }

    const GuestAddr ia = input_assembly;
    const auto ia_type = u32_at(field(ia, l::PipelineInputAssemblyStateCreateInfo_sType));
    const auto ia_next = ptr_at(field(ia, l::PipelineInputAssemblyStateCreateInfo_pNext));
    const auto ia_flags = u32_at(field(ia, l::PipelineInputAssemblyStateCreateInfo_flags));
    const auto topology = u32_at(field(ia, l::PipelineInputAssemblyStateCreateInfo_topology));
    const auto restart = u32_at(field(ia, l::PipelineInputAssemblyStateCreateInfo_primitiveRestartEnable));
    if (!ia_type || !ia_next || !ia_flags || !topology || !restart ||
        ia_type.value() != l::InputAssemblyStateCreateInfo_type || !skip_chain(m, ia_next.value()) ||
        ia_flags.value()) {
        return VK_REFUSE();
    }
    // Adjacency topologies need geometryShader
    // (VUID-VkPipelineInputAssemblyStateCreateInfo-topology-00429), patch
    // lists tessellationShader (-00430) and its stages, which take nothing
    // else (VUID-VkGraphicsPipelineCreateInfo-pStages-08888 / -topology-08889).
    const bool adjacency = topology.value() >= l::topology_line_list_adjacency &&
                           topology.value() <= l::topology_triangle_strip_adjacency;
    const bool patches = topology.value() == l::topology_patch_list;
    if (topology.value() > l::topology_patch_list || patches != (state.patch_control_points != 0) ||
        (adjacency && !m_devices.at(device).geometry_shader)) return VK_REFUSE();
    const bool list = topology.value() == l::topology_point_list || topology.value() == l::topology_line_list ||
                      topology.value() == l::topology_triangle_list ||
                      topology.value() == l::topology_line_list_adjacency ||
                      topology.value() == l::topology_triangle_list_adjacency || patches;
    // VUID-VkPipelineInputAssemblyStateCreateInfo-topology-06252 / -06253.
    if (restart.value() && list) return VK_REFUSE();
    using T = ::vitreo::graphics::BackendPrimitiveTopology;
    state.vk_topology = topology.value();
    state.primitive_restart = restart.value() != 0;
    // An adjacency topology rasterizes its main primitives, which the draw
    // assembles into a list (draw_geometry).
    state.topology = topology.value() == l::topology_point_list    ? T::PointList
                      : topology.value() == l::topology_line_list   ? T::LineList
                      : topology.value() == l::topology_line_strip  ? T::LineStrip
                      : topology.value() == l::topology_triangle_strip ? T::TriangleStrip
                      : topology.value() == l::topology_line_list_adjacency ||
                                topology.value() == l::topology_line_strip_adjacency
                          ? T::LineList
                          : T::TriangleList;  // lists, fans, triangle adjacency, patches until their domain is known
    // lineWidth is read only for line rasterization (spec "Line
    // Segments": line topologies, and polygons in POLYGON_MODE_LINE).
    // Drivers ignore it otherwise, and engines leave it at 0 for
    // triangle pipelines, so only a line-rasterizing pipeline is held to
    // VUID-VkGraphicsPipelineCreateInfo-pDynamicStates-00749.
    const bool line_topology =
        topology.value() == l::topology_line_list || topology.value() == l::topology_line_strip ||
        topology.value() == l::topology_line_list_adjacency || topology.value() == l::topology_line_strip_adjacency;
    const bool draws_lines = line_topology || state.fill == ::vitreo::graphics::BackendFillMode::Lines;
    if (patches) return VK_SUCCESS;  // what the stages make decides (create_graphics_pipeline)
    if (raster_state && draws_lines && !dynamic(l::dynamic_line_width) &&
        state.line_width != 1.0f && !m_devices.at(device).wide_lines) {
        return VK_REFUSE();
    }
    if (!draws_lines) state.line_width = 1.0f;
    return VK_SUCCESS;
}

/// VkPipelineViewportStateCreateInfo (rasterizing only).
u32 VulkanManager::read_graphics_viewports(Marshaler& m, u64 device, GuestAddr viewport_state,
                                           GraphicsPipelineState& state) {
    const bool wide = m.cpu_is_64bit();
    const auto& memory = m.memory();
    const auto u32_at = [&](GuestAddr at) { return memory.read_u32(at); };
    const auto ptr_at = [&](GuestAddr at) { return m.read_ptr(at); };
    const auto field = [&](GuestAddr base, l::Offset offset) { return base + offset(wide); };
    const auto dynamic = [&](u32 which) { return (state.dynamic_states & (1u << which)) != 0; };
    if (!viewport_state) return VK_REFUSE();
    const GuestAddr vp = viewport_state;
    const auto vp_type = u32_at(field(vp, l::PipelineViewportStateCreateInfo_sType));
    const auto vp_next = ptr_at(field(vp, l::PipelineViewportStateCreateInfo_pNext));
    const auto vp_flags = u32_at(field(vp, l::PipelineViewportStateCreateInfo_flags));
    const auto viewport_count = u32_at(field(vp, l::PipelineViewportStateCreateInfo_viewportCount));
    const auto viewports = ptr_at(field(vp, l::PipelineViewportStateCreateInfo_pViewports));
    const auto scissor_count = u32_at(field(vp, l::PipelineViewportStateCreateInfo_scissorCount));
    const auto scissors = ptr_at(field(vp, l::PipelineViewportStateCreateInfo_pScissors));
    if (!vp_type || !vp_next || !vp_flags || !viewport_count || !viewports || !scissor_count || !scissors ||
        vp_type.value() != l::ViewportStateCreateInfo_type || vp_flags.value()) return VK_REFUSE();
    if (!skip_chain(m, vp_next.value())) return VK_REFUSE();
    const u32 limit = m_devices.at(device).multi_viewport ? kMaxViewports : 1u;
    // VUID-VkPipelineViewportStateCreateInfo-viewportCount-01216/-01217/-04134.
    if (!viewport_count.value() || viewport_count.value() > limit ||
        scissor_count.value() != viewport_count.value()) return VK_REFUSE();
    state.viewport_count = viewport_count.value();
    if (!dynamic(l::dynamic_viewport)) {
        if (!viewports.value()) return VK_REFUSE();
        for (u32 i = 0; i < state.viewport_count; ++i) {
            const GuestAddr at = viewports.value() + u64{i} * l::Viewport_size(wide);
            state.viewports[i] = {read_float(m, field(at, l::Viewport_x)), read_float(m, field(at, l::Viewport_y)),
                                   read_float(m, field(at, l::Viewport_width)),
                                   read_float(m, field(at, l::Viewport_height)),
                                   read_float(m, field(at, l::Viewport_minDepth)),
                                   read_float(m, field(at, l::Viewport_maxDepth))};
        }
    }
    if (!dynamic(l::dynamic_scissor)) {
        if (!scissors.value()) return VK_REFUSE();
        for (u32 i = 0; i < state.viewport_count; ++i) {
            const GuestAddr at = scissors.value() + u64{i} * 16;
            const auto x = u32_at(at), y = u32_at(at + 4), w = u32_at(at + 8), h = u32_at(at + 12);
            if (!x || !y || !w || !h) return VK_REFUSE();
            // VUID-VkPipelineViewportStateCreateInfo-x-02821: offsets non-negative.
            if (static_cast<i32>(x.value()) < 0 || static_cast<i32>(y.value()) < 0) return VK_REFUSE();
            state.scissors[i] = {static_cast<i32>(x.value()), static_cast<i32>(y.value()),
                                  static_cast<i32>(w.value()), static_cast<i32>(h.value())};
        }
    }
    return VK_SUCCESS;
}

/// VkPipelineMultisampleStateCreateInfo (rasterizing only).
u32 VulkanManager::read_graphics_multisample(Marshaler& m, u64 device, GuestAddr multisample_state,
                                             GraphicsPipelineState& state, GraphicsPipelineBuild& build) {
    const bool wide = m.cpu_is_64bit();
    const auto& memory = m.memory();
    const auto u32_at = [&](GuestAddr at) { return memory.read_u32(at); };
    const auto ptr_at = [&](GuestAddr at) { return m.read_ptr(at); };
    const auto field = [&](GuestAddr base, l::Offset offset) { return base + offset(wide); };
    if (!multisample_state) return VK_REFUSE();
    const GuestAddr ms = multisample_state;
    const auto ms_type = u32_at(field(ms, l::PipelineMultisampleStateCreateInfo_sType));
    const auto ms_next = ptr_at(field(ms, l::PipelineMultisampleStateCreateInfo_pNext));
    const auto ms_flags = u32_at(field(ms, l::PipelineMultisampleStateCreateInfo_flags));
    const auto samples = u32_at(field(ms, l::PipelineMultisampleStateCreateInfo_rasterizationSamples));
    const auto shading = u32_at(field(ms, l::PipelineMultisampleStateCreateInfo_sampleShadingEnable));
    const auto mask = ptr_at(field(ms, l::PipelineMultisampleStateCreateInfo_pSampleMask));
    const auto coverage = u32_at(field(ms, l::PipelineMultisampleStateCreateInfo_alphaToCoverageEnable));
    const auto to_one = u32_at(field(ms, l::PipelineMultisampleStateCreateInfo_alphaToOneEnable));
    if (!ms_type || !ms_next || !ms_flags || !samples || !shading || !mask || !coverage || !to_one ||
        ms_type.value() != l::MultisampleStateCreateInfo_type || ms_flags.value()) return VK_REFUSE();
    if (!skip_chain(m, ms_next.value())) return VK_REFUSE();
    const u32 count = samples.value();
    // Supported counts (framebuffer*SampleCounts): 1, 2, 4, 8.
    if (count != l::sample_1 && count != l::sample_2 && count != l::sample_4 && count != l::sample_8) {
        return VK_REFUSE();
    }
    // VUID-VkGraphicsPipelineCreateInfo-subpass-00757: the attachments' count.
    if (build.attachment_samples && build.attachment_samples != count) return VK_REFUSE();
    const auto& features = m_devices.at(device);
    if ((shading.value() && !features.sample_rate_shading) || (to_one.value() && !features.alpha_to_one)) {
        return VK_REFUSE();
    }
    state.samples = count;
    build.alpha_to_coverage = coverage.value() != 0;
    if (mask.value()) {
        const auto word = u32_at(mask.value());
        if (!word) return VK_REFUSE();
        build.sample_mask = word.value() | ~((count >= 32 ? 0u : (1u << count)) - 1u);
    }
    return VK_SUCCESS;
}

/// VkPipelineDepthStencilStateCreateInfo (rasterizing with a depth/stencil attachment).
u32 VulkanManager::read_graphics_depth_stencil(Marshaler& m, u64 device, GuestAddr depth_stencil_state,
                                               GraphicsPipelineState& state) {
    const bool wide = m.cpu_is_64bit();
    const auto& memory = m.memory();
    const auto u32_at = [&](GuestAddr at) { return memory.read_u32(at); };
    const auto ptr_at = [&](GuestAddr at) { return m.read_ptr(at); };
    const auto field = [&](GuestAddr base, l::Offset offset) { return base + offset(wide); };
    if (!depth_stencil_state) return VK_REFUSE();
    const GuestAddr ds = depth_stencil_state;
    const auto ds_type = u32_at(field(ds, l::PipelineDepthStencilStateCreateInfo_sType));
    const auto ds_next = ptr_at(field(ds, l::PipelineDepthStencilStateCreateInfo_pNext));
    const auto ds_flags = u32_at(field(ds, l::PipelineDepthStencilStateCreateInfo_flags));
    const auto test = u32_at(field(ds, l::PipelineDepthStencilStateCreateInfo_depthTestEnable));
    const auto write = u32_at(field(ds, l::PipelineDepthStencilStateCreateInfo_depthWriteEnable));
    const auto compare = u32_at(field(ds, l::PipelineDepthStencilStateCreateInfo_depthCompareOp));
    const auto bounds = u32_at(field(ds, l::PipelineDepthStencilStateCreateInfo_depthBoundsTestEnable));
    const auto stencil = u32_at(field(ds, l::PipelineDepthStencilStateCreateInfo_stencilTestEnable));
    if (!ds_type || !ds_next || !ds_flags || !test || !write || !compare || !bounds || !stencil ||
        ds_type.value() != l::DepthStencilStateCreateInfo_type || !skip_chain(m, ds_next.value()) ||
        ds_flags.value() || compare.value() > l::compare_always) return VK_REFUSE();
    // VUID-VkPipelineDepthStencilStateCreateInfo-depthBoundsTestEnable-00598.
    if (bounds.value() && !m_devices.at(device).depth_bounds) return VK_REFUSE();
    state.depth_test = test.value() != 0;
    state.depth_write = write.value() != 0;
    state.depth_compare = static_cast<::vitreo::graphics::BackendCompare>(compare.value());
    state.depth_bounds_test = bounds.value() != 0;
    state.min_depth_bounds = read_float(m, field(ds, l::PipelineDepthStencilStateCreateInfo_minDepthBounds));
    state.max_depth_bounds = read_float(m, field(ds, l::PipelineDepthStencilStateCreateInfo_maxDepthBounds));
    state.stencil_test = stencil.value() != 0;
    // With stencilTestEnable off the face's ops are never read (only the
    // dynamic masks and reference, which are plain integers): an
    // unrecognised op there is ignored, as drivers do.
    const bool stencil_read = stencil.value() != 0;
    const auto read_face = [&](GuestAddr at, StencilFace& face) {
        const auto fail = u32_at(field(at, l::StencilOpState_failOp));
        const auto pass_op = u32_at(field(at, l::StencilOpState_passOp));
        const auto depth_fail = u32_at(field(at, l::StencilOpState_depthFailOp));
        const auto face_compare = u32_at(field(at, l::StencilOpState_compareOp));
        const auto compare_mask = u32_at(field(at, l::StencilOpState_compareMask));
        const auto write_mask = u32_at(field(at, l::StencilOpState_writeMask));
        const auto reference = u32_at(field(at, l::StencilOpState_reference));
        if (!fail || !pass_op || !depth_fail || !face_compare || !compare_mask || !write_mask || !reference ||
            fail.value() > l::stencil_op_decrement_wrap || pass_op.value() > l::stencil_op_decrement_wrap ||
            depth_fail.value() > l::stencil_op_decrement_wrap || face_compare.value() > l::compare_always) {
            if (!stencil_read && fail && pass_op && depth_fail && face_compare && compare_mask && write_mask &&
                reference) {
                face.compare_mask = compare_mask.value();
                face.write_mask = write_mask.value();
                face.reference = reference.value();
                return true;
            }
            return false;
        }
        face.ops.stencil_fail = static_cast<::vitreo::graphics::BackendStencilOperation>(fail.value());
        face.ops.pass = static_cast<::vitreo::graphics::BackendStencilOperation>(pass_op.value());
        face.ops.depth_fail = static_cast<::vitreo::graphics::BackendStencilOperation>(depth_fail.value());
        face.ops.compare = static_cast<::vitreo::graphics::BackendCompare>(face_compare.value());
        face.compare_mask = compare_mask.value();
        face.write_mask = write_mask.value();
        face.reference = reference.value();
        return true;
    };
    if (!read_face(field(ds, l::PipelineDepthStencilStateCreateInfo_front), state.front) ||
        !read_face(field(ds, l::PipelineDepthStencilStateCreateInfo_back), state.back)) {
        return VK_REFUSE();
    }
    return VK_SUCCESS;
}

/// VkPipelineColorBlendStateCreateInfo (rasterizing with colour attachments).
u32 VulkanManager::read_graphics_color_blend(Marshaler& m, u64 device, GuestAddr blend_state, const SubpassDesc& sub,
                                             GraphicsPipelineState& state, ::vitreo::graphics::BackendPipelineDesc& desc,
                                             bool& dual_source) {
    const bool wide = m.cpu_is_64bit();
    const auto& memory = m.memory();
    const auto u32_at = [&](GuestAddr at) { return memory.read_u32(at); };
    const auto ptr_at = [&](GuestAddr at) { return m.read_ptr(at); };
    const auto field = [&](GuestAddr base, l::Offset offset) { return base + offset(wide); };
    if (!blend_state) return VK_REFUSE();
    const GuestAddr cb = blend_state;
    const auto cb_type = u32_at(field(cb, l::PipelineColorBlendStateCreateInfo_sType));
    const auto cb_next = ptr_at(field(cb, l::PipelineColorBlendStateCreateInfo_pNext));
    const auto cb_flags = u32_at(field(cb, l::PipelineColorBlendStateCreateInfo_flags));
    const auto logic_enable = u32_at(field(cb, l::PipelineColorBlendStateCreateInfo_logicOpEnable));
    const auto count = u32_at(field(cb, l::PipelineColorBlendStateCreateInfo_attachmentCount));
    const auto attachments = ptr_at(field(cb, l::PipelineColorBlendStateCreateInfo_pAttachments));
    if (!cb_type || !cb_next || !cb_flags || !logic_enable || !count || !attachments ||
        cb_type.value() != l::ColorBlendStateCreateInfo_type || cb_flags.value()) return VK_REFUSE();
    if (!skip_chain(m, cb_next.value())) return VK_REFUSE();
    // VUID-VkPipelineColorBlendStateCreateInfo-logicOpEnable-00606 and
    // VUID-VkGraphicsPipelineCreateInfo-renderPass-07609.
    if ((logic_enable.value() && !m_devices.at(device).logic_op) || count.value() != sub.colors.size() ||
        (count.value() && !attachments.value()) || count.value() > ::vitreo::graphics::BACKEND_MAX_RENDER_TARGETS) {
        return VK_REFUSE();
    }
    const usize stride = l::PipelineColorBlendAttachmentState_size(wide);
    std::vector<u8> first_bytes;
    for (u32 i = 0; i < count.value(); ++i) {
        const GuestAddr at = attachments.value() + u64{i} * stride;
        std::vector<u8> bytes(stride);
        if (memory.read_bytes(at, reinterpret_cast<Byte*>(bytes.data()), stride).is_err()) {
            return VK_REFUSE();
        }
        // VUID-VkPipelineColorBlendStateCreateInfo-pAttachments-00605:
        // without independentBlend every attachment's state is identical.
        if (i == 0) first_bytes = bytes;
        else if (!m_devices.at(device).independent_blend && bytes != first_bytes) return VK_REFUSE();
        const auto enable = u32_at(field(at, l::PipelineColorBlendAttachmentState_blendEnable));
        const auto src = u32_at(field(at, l::PipelineColorBlendAttachmentState_srcColorBlendFactor));
        const auto dst = u32_at(field(at, l::PipelineColorBlendAttachmentState_dstColorBlendFactor));
        const auto op = u32_at(field(at, l::PipelineColorBlendAttachmentState_colorBlendOp));
        const auto src_a = u32_at(field(at, l::PipelineColorBlendAttachmentState_srcAlphaBlendFactor));
        const auto dst_a = u32_at(field(at, l::PipelineColorBlendAttachmentState_dstAlphaBlendFactor));
        const auto op_a = u32_at(field(at, l::PipelineColorBlendAttachmentState_alphaBlendOp));
        const auto write_mask = u32_at(field(at, l::PipelineColorBlendAttachmentState_colorWriteMask));
        if (!enable || !src || !dst || !op || !src_a || !dst_a || !op_a || !write_mask) return VK_REFUSE();
        const auto f_src = blend_factor(src.value()), f_dst = blend_factor(dst.value());
        const auto f_src_a = blend_factor(src_a.value()), f_dst_a = blend_factor(dst_a.value());
        if (!f_src || !f_dst || !f_src_a || !f_dst_a || op.value() > l::blend_op_max ||
            op_a.value() > l::blend_op_max || write_mask.value() > 0xF) {
            if (op.value() > l::blend_op_max || op_a.value() > l::blend_op_max) {
                warn_once("vkCreateGraphicsPipelines: blend op " + std::to_string(std::max(op.value(), op_a.value())));
                return l::unknown_error;
            }
            return VK_REFUSE();
        }
        const bool uses_src1 = enable.value() &&
                               (dual_source_factor(src.value()) || dual_source_factor(dst.value()) ||
                                dual_source_factor(src_a.value()) || dual_source_factor(dst_a.value()));
        if (uses_src1) {
            // VUID-VkPipelineColorBlendAttachmentState-srcColorBlendFactor-00608
            // and maxFragmentDualSrcAttachments = 1.
            if (!m_devices.at(device).dual_src_blend || i != 0) return VK_REFUSE();
            dual_source = true;
        }
        const bool used = sub.colors[i].attachment != l::attachment_unused;
        desc.blend_enabled_targets[i] = used && enable.value() != 0;
        desc.source_blends[i] = *f_src;
        desc.destination_blends[i] = *f_dst;
        desc.blend_operations[i] = static_cast<::vitreo::graphics::BackendBlendOperation>(op.value());
        desc.source_blends_alpha[i] = *f_src_a;
        desc.destination_blends_alpha[i] = *f_dst_a;
        desc.blend_operations_alpha[i] = static_cast<::vitreo::graphics::BackendBlendOperation>(op_a.value());
        desc.color_write_masks[i] = used ? write_mask.value() : 0u;
    }
    for (u32 c = 0; c < 4; ++c) {
        state.blend_constants[c] = read_float(m, field(cb, l::PipelineColorBlendStateCreateInfo_blendConstants) + c * 4);
    }
    desc.independent_blend_enabled = true;
    desc.blend_enabled = desc.blend_enabled_targets[0];
    desc.source_blend = desc.source_blends[0];
    desc.destination_blend = desc.destination_blends[0];
    desc.blend_operation = desc.blend_operations[0];
    desc.source_blend_alpha = desc.source_blends_alpha[0];
    desc.destination_blend_alpha = desc.destination_blends_alpha[0];
    desc.blend_operation_alpha = desc.blend_operations_alpha[0];
    desc.color_write_mask = desc.color_write_masks[0];
    return VK_SUCCESS;
}

/// Multiview and cull distances, applied to the guest's stages.
u32 VulkanManager::apply_graphics_view_index_and_cull(u32 view_mask, GraphicsPipelineBuild& build) {
    if (view_mask) {
        for (auto* stage : {&build.vertex_stage, &build.fragment_stage}) {
            if (stage->words.empty()) continue;
            auto viewed = ::vitreo::graphics::apply_view_index(stage->words, max_push_constants);
            if (!viewed.valid()) {
                warn_once("vkCreateGraphicsPipelines: multiview for this shader: " + viewed.failure);
                return l::unknown_error;
            }
            stage->words = std::move(viewed.words);
        }
    }
    // Cull distances (shaderCullDistance): Metal has none, so the vertex
    // shader writes per-index culled flags past both stages' user Locations
    // and the fragment stage discards a primitive whose every vertex is
    // culled on one index (graphics::apply_cull_distance_vertex).
    build.cull_count = ::vitreo::graphics::cull_distance_count(build.vertex_stage.words);
    if (build.cull_count) {
        build.cull_location = ::vitreo::graphics::interface_location_end(build.vertex_stage.words, true);
        if (build.has_fragment) {
            build.cull_location = std::max(build.cull_location, ::vitreo::graphics::interface_location_end(build.fragment_stage.words, false));
        }
        auto culled = ::vitreo::graphics::apply_cull_distance_vertex(build.vertex_stage.words, build.cull_location);
        if (!culled.valid()) {
            warn_once("vkCreateGraphicsPipelines: cull distances in this vertex shader: " + culled.failure);
            return l::unknown_error;
        }
        build.vertex_stage.words = std::move(culled.words);
        if (build.has_fragment && build.rasterizing) {
            auto discarding = ::vitreo::graphics::apply_cull_distance_fragment(build.fragment_stage.words, build.cull_location, build.cull_count);
            if (!discarding.valid()) {
                warn_once("vkCreateGraphicsPipelines: cull distances for this fragment shader: " + discarding.failure);
                return l::unknown_error;
            }
            build.fragment_stage.words = std::move(discarding.words);
        }
    }
    return VK_SUCCESS;
}

namespace {

/// The buffers of a tessellated draw's shaders (kStageTable* of vulkan.hpp).
::vitreo::graphics::MslVulkanSet stage_table() {
    constexpr u32 first = ::vitreo::graphics::kGsBindingRecordsIn, last = ::vitreo::graphics::kTessBindingPoints;
    ::vitreo::graphics::MslVulkanSet table;
    table.active = true;
    table.metal_buffer_index = ::vitreo::graphics::BACKEND_VERTEX_BUFFER_BASE;
    for (u32 binding = first; binding <= last; ++binding) {
        table.bindings.push_back({binding, 1, ::vitreo::graphics::MslVulkanBindingKind::Buffer, binding - first, 0});
    }
    table.buffer_size_slot = last - first + 1;
    table.slot_count = table.buffer_size_slot + 1;
    return table;
}

/// A table of @p bindings in slots from 0 on, the size slot after them.
::vitreo::graphics::MslVulkanSet dense_table(std::span<const u32> bindings) {
    ::vitreo::graphics::MslVulkanSet table;
    table.active = true;
    table.metal_buffer_index = ::vitreo::graphics::BACKEND_VERTEX_BUFFER_BASE;
    for (u32 slot = 0; slot < bindings.size(); ++slot) {
        table.bindings.push_back({bindings[slot], 1, ::vitreo::graphics::MslVulkanBindingKind::Buffer, slot, 0});
    }
    table.buffer_size_slot = static_cast<u32>(bindings.size());
    table.slot_count = table.buffer_size_slot + 1;
    return table;
}

} // namespace

/// Translates the pulled vertex shader, or what stands in its place after
/// tessellation or geometry stages, into the backend description.
u32 VulkanManager::compile_graphics_vertex(const PipelineLayoutState& pipeline_layout,
                                           const ::vitreo::graphics::VertexPullResult& pulled,
                                           const ::vitreo::graphics::VertexPullLayout& pull,
                                           const GraphicsPipelineBuild& build, GraphicsPipelineState& state,
                                           ::vitreo::graphics::BackendPipelineDesc& desc, u32& used_sets) {
    const usize guest_push_end = max_push_constants;
    const auto& vertex_stage = build.vertex_stage;
    const bool rasterizing = build.rasterizing;
    // The evaluation shader stands here for a tessellated pipeline.
    const bool evaluation = state.tessellation && !state.geometry;
    const u32 stage_bit = evaluation ? l::shader_stage_tess_eval : l::shader_stage_vertex;
    auto vs_options = msl_options(pipeline_layout);
    raise_msl_version_for_image_atomics(vs_options, pulled.words);
    vs_options.flip_vertex_y = true;
    vs_options.point_size = state.topology == ::vitreo::graphics::BackendPrimitiveTopology::PointList;
    vs_options.disable_rasterization = !rasterizing;
    if (state.tessellation) {
        vs_options.vulkan_vertex_pull = stage_table();
        vs_options.vulkan_vertex_pull_set = pull.descriptor_set;
    } else if (state.geometry) {
        // Pass C reads the expanded records through its own table.
        vs_options.vulkan_vertex_pull = dense_table(std::array{::vitreo::graphics::kGsBindingRecordsOut});
        vs_options.vulkan_vertex_pull_set = pull.descriptor_set;
    } else if (!pulled.used_bindings.empty()) {
        auto& table = vs_options.vulkan_vertex_pull;
        table.active = true;
        table.metal_buffer_index = ::vitreo::graphics::BACKEND_VERTEX_BUFFER_BASE;
        vs_options.vulkan_vertex_pull_set = pull.descriptor_set;
        const u32 used = static_cast<u32>(pulled.used_bindings.size());
        table.slot_count = used + 2;
        table.buffer_size_slot = used + 1;
        for (u32 id = 0; id < used; ++id) {
            table.bindings.push_back({pulled.used_bindings[id].binding, 1,
                                      ::vitreo::graphics::MslVulkanBindingKind::Buffer, id, 0});
        }
        table.bindings.push_back({pull.params_binding, 1, ::vitreo::graphics::MslVulkanBindingKind::Buffer, used, 0});
    }
    std::pair<usize, usize> vs_push{};
    const auto vs = ::vitreo::graphics::compile_spirv_to_msl(pulled.words.data(), pulled.words.size(),
                                                   desc.tessellation ? ::vitreo::graphics::ShaderStage::Domain
                                                                     : ::vitreo::graphics::ShaderStage::Vertex,
                                                   vs_options, vertex_stage.entry,
                                                   &desc.vertex_entry_point, &vs_push);
    if (!vs.valid()) {
        std::fprintf(stderr, "[vulkan] %s shader translation failed: %s\n",
                     evaluation ? "tessellation evaluation" : "vertex", vs.failure.c_str());
        dump_failed_translation(pulled.words, vs_options);
        return l::unknown_error;
    }
    if (!resources_in_layout(vs, pipeline_layout, stage_bit, pull.descriptor_set) ||
        (vs.uses_push_constants && vs_push.first < std::min(vs_push.second, guest_push_end) &&
         !push_covered(pipeline_layout.push_ranges, stage_bit, vs_push.first,
                       std::min(vs_push.second, guest_push_end)))) {
        return VK_REFUSE();
    }
    state.vertex_push = vs.uses_push_constants;
    for (const auto& binding : vs.bindings) {
        // The vertex-pull table is this implementation's own set.
        if (binding.set < 32 && binding.set != pull.descriptor_set) used_sets |= 1u << binding.set;
    }
    desc.vertex_shader_msl = vs.msl_text();
    desc.vertex_math_mode = ::vitreo::graphics::BackendMathMode::Safe;
    desc.preserve_invariance = true;
    return VK_SUCCESS;
}

namespace {

/// VUID-VkGraphicsPipelineCreateInfo-pStages-00739: the geometry shader's
/// input primitive is compatible with the input topology (spec "Geometry
/// Shader Input Primitives").
bool input_compatible(::vitreo::graphics::GsInputPrimitive input, u32 topology) {
    using P = ::vitreo::graphics::GsInputPrimitive;
    switch (input) {
    case P::Points: return topology == l::topology_point_list;
    case P::Lines: return topology == l::topology_line_list || topology == l::topology_line_strip;
    case P::LinesAdjacency:
        return topology == l::topology_line_list_adjacency || topology == l::topology_line_strip_adjacency;
    case P::Triangles:
        return topology == l::topology_triangle_list || topology == l::topology_triangle_strip ||
               topology == l::topology_triangle_fan;
    case P::TrianglesAdjacency:
        return topology == l::topology_triangle_list_adjacency || topology == l::topology_triangle_strip_adjacency;
    }
    return false;
}

/// VUID-VkGraphicsPipelineCreateInfo-pStages-00736: ... or with what the
/// tessellator makes.
bool input_compatible(::vitreo::graphics::GsInputPrimitive input, const ::vitreo::graphics::TessellationModes& modes) {
    using P = ::vitreo::graphics::GsInputPrimitive;
    return input == (modes.point_mode                                             ? P::Points
                     : *modes.domain == ::vitreo::graphics::TessDomain::Isolines ? P::Lines
                                                                                  : P::Triangles);
}

} // namespace

u32 VulkanManager::compile_stage_kernel(const PipelineLayoutState& pipeline_layout, const StageKernel& kernel,
                                        GraphicsPipelineBuild& build, u32& used_sets,
                                        std::unique_ptr<::vitreo::graphics::BackendComputePipeline>& place,
                                        bool& uses_push) {
    namespace g = ::vitreo::graphics;
    const auto& [words, entry, stage, set, table] = kernel;
    const char* const name = stage == l::shader_stage_vertex         ? "vertex"
                             : stage == l::shader_stage_tess_control ? "tessellation control"
                             : stage == l::shader_stage_tess_eval    ? "tessellation evaluation"
                                                                     : "geometry";
    auto options = msl_options(pipeline_layout);
    raise_msl_version_for_image_atomics(options, words);
    options.vulkan_vertex_pull = table;
    options.vulkan_vertex_pull_set = set;
    g::BackendComputePipelineDesc desc;
    std::pair<usize, usize> push{};
    const auto compiled = g::compile_spirv_to_msl(words.data(), words.size(), g::ShaderStage::Compute, options, entry,
                                                  &desc.compute_entry_point, &push);
    if (!compiled.valid()) {
        std::fprintf(stderr, "[vulkan] %s kernel translation failed: %s\n", name, compiled.failure.c_str());
        dump_failed_translation(words, options);
        return l::unknown_error;
    }
    // VUID-VkGraphicsPipelineCreateInfo-layout-07988 / -07987.
    const usize push_end = std::min<usize>(push.second, max_push_constants);
    if (!resources_in_layout(compiled, pipeline_layout, stage, set) ||
        (compiled.uses_push_constants && push.first < push_end &&
         !push_covered(pipeline_layout.push_ranges, stage, push.first, push_end))) return VK_REFUSE();
    uses_push = compiled.uses_push_constants;
    for (const auto& binding : compiled.bindings) {
        if (binding.set < 32 && binding.set != set) used_sets |= 1u << binding.set;
    }
    desc.compute_shader_msl = compiled.msl_text();
    desc.math_mode = g::BackendMathMode::Safe;
    // Metal's compiler is nearly all of a pipeline's creation, and compiles
    // several functions at a time. Without a thread for it, the wait in
    // finish_stage_kernels does the work.
    using Made = GraphicsPipelineBuild::Kernel::Made;
    build.kernels.push_back({name, &place, std::async([backend = &*m_backend, desc = std::move(desc)] {
        g::last_pipeline_failure().clear();
        auto pipeline = backend->create_compute_pipeline(desc);
        if (pipeline && !pipeline->valid()) pipeline.reset();
        return Made{std::move(pipeline), g::last_pipeline_failure()};
    })});
    return VK_SUCCESS;
}

u32 VulkanManager::finish_stage_kernels(GraphicsPipelineBuild& build) {
    u32 status = VK_SUCCESS;
    for (auto& kernel : build.kernels) {
        auto made = kernel.made.get();
        if (!made.pipeline) {
            std::fprintf(stderr, "[vulkan] %s kernel creation failed: %s\n", kernel.name, made.failure.c_str());
            status = l::unknown_error;
        }
        *kernel.place = std::move(made.pipeline);
    }
    build.kernels.clear();
    return status;
}

u32 VulkanManager::compile_graphics_tessellation(const PipelineLayoutState& pipeline_layout,
                                                 GraphicsPipelineBuild& build,
                                                 const ::vitreo::graphics::VertexPullLayout& pull,
                                                 GraphicsPipelineState& state,
                                                 ::vitreo::graphics::BackendPipelineDesc& desc, u32& used_sets,
                                                 u32& evaluation_set) {
    namespace g = ::vitreo::graphics;
    const auto& tcs = build.control_stage;
    const auto& tes = build.evaluation_stage;
    std::string failure;
    const auto control = g::reflect_tessellation_stage(tcs.words, tcs.entry, g::TessellationStage::Control, failure);
    const auto evaluation =
        control ? g::reflect_tessellation_stage(tes.words, tes.entry, g::TessellationStage::Evaluation, failure)
                : std::nullopt;
    if (!control || !evaluation) {
        VITREO_TRACE("[vulkan] tessellation shader refused: %s\n", failure.c_str());
        return VK_REFUSE();
    }
    // VUID-VkGraphicsPipelineCreateInfo-pStages-00732 to -00735.
    auto modes = g::merge_tessellation_modes(control->modes, evaluation->modes);
    if (!modes) return VK_REFUSE();
    // Spec "Tessellation Primitive Ordering": a lower-left origin is the
    // other orientation of the same (u, v).
    if (build.lower_left_origin) modes->clockwise = !*modes->clockwise;
    // Metal's tessellator makes triangles of triangles and quads, for a
    // vertex function only; the rest is the compute tessellator's.
    const auto form = build.has_geometry                                                 ? g::TessellationForm::Kernel
                      : modes->point_mode || *modes->domain == g::TessDomain::Isolines ? g::TessellationForm::Vertex
                                                                                       : g::TessellationForm::Patch;
    auto tessellation = std::make_unique<GraphicsPipelineState::TessellationState>();
    tessellation->layout = g::plan_tessellation(*control, *evaluation, *modes, state.patch_control_points, form);
    tessellation->output_locations = evaluation->output_location_end;
    const auto& layout = tessellation->layout;
    const auto table = stage_table();

    // The vertex shader, vertex-pulled, as a kernel in its pull set.
    auto pulled = g::apply_vertex_pull(build.vertex_stage.words, build.vertex_stage.entry, pull);
    if (!pulled.valid()) {
        // VUID-VkGraphicsPipelineCreateInfo-Input-07904.
        VITREO_TRACE("[vulkan] vertex input refused: %s\n", pulled.failure.c_str());
        return VK_REFUSE();
    }
    if (!g::vertex_pull_free_set(build.vertex_stage.words, g::MSL_VULKAN_DESCRIPTOR_SET_COUNT)) {
        warn_once("vkCreateGraphicsPipelines: a vertex shader using all 8 descriptor sets with tessellation shaders");
        return l::unknown_error;
    }
    const auto capture = g::rewrite_vertex_as_capture_kernel(pulled.words, build.vertex_stage.entry,
                                                             pull.descriptor_set, layout.control_inputs);
    if (!capture.valid()) {
        warn_once("vkCreateGraphicsPipelines: vertex shader before a tessellation shader: " + capture.failure);
        return l::unknown_error;
    }
    auto vertex_table = table;
    vertex_table.bindings.push_back({pull.params_binding, 1, g::MslVulkanBindingKind::Buffer, kStageTablePullParams, 0});
    for (u32 i = 0; i < pulled.used_bindings.size(); ++i) {
        vertex_table.bindings.push_back({pulled.used_bindings[i].binding, 1, g::MslVulkanBindingKind::Buffer,
                                         kStageTablePulls + i, 0});
    }
    vertex_table.slot_count = kStageTablePulls + static_cast<u32>(pulled.used_bindings.size());
    if (const u32 status = compile_stage_kernel(
            pipeline_layout,
            {capture.words, build.vertex_stage.entry, l::shader_stage_vertex, pull.descriptor_set, vertex_table}, build,
            used_sets, tessellation->vertex_kernel, tessellation->vertex_push);
        status != VK_SUCCESS) return status;
    tessellation->pull_bindings = pulled.used_bindings;

    // The control and evaluation shaders, each in a set it declares nothing
    // in.
    const auto control_set = g::vertex_pull_free_set(tcs.words, g::MSL_VULKAN_DESCRIPTOR_SET_COUNT);
    const auto free_set = g::vertex_pull_free_set(tes.words, g::MSL_VULKAN_DESCRIPTOR_SET_COUNT);
    if (!control_set || !free_set) {
        warn_once("vkCreateGraphicsPipelines: a tessellation shader using all 8 descriptor sets");
        return l::unknown_error;
    }
    const auto controls = g::rewrite_tessellation_control_as_kernel(tcs.words, tcs.entry, *control_set, layout);
    if (!controls.valid()) {
        warn_once("vkCreateGraphicsPipelines: tessellation control shader: " + controls.failure);
        return l::unknown_error;
    }
    if (const u32 status = compile_stage_kernel(
            pipeline_layout, {controls.words, tcs.entry, l::shader_stage_tess_control, *control_set, table}, build,
            used_sets, tessellation->control_kernel, tessellation->control_push);
        status != VK_SUCCESS) return status;

    using T = g::BackendPrimitiveTopology;
    state.topology = modes->point_mode                              ? T::PointList
                     : *modes->domain == g::TessDomain::Isolines ? T::LineList
                                                                  : T::TriangleList;
    evaluation_set = *free_set;
    if (form == g::TessellationForm::Kernel) {
        const auto geometry = g::reflect_geometry_stage(build.geometry_stage.words, build.geometry_stage.entry, failure);
        if (!geometry) return VK_REFUSE();
        const u32 locations = std::max(evaluation->output_location_end, geometry->location_end);
        const auto evaluated =
            g::rewrite_tessellation_evaluation_as_kernel(tes.words, tes.entry, *free_set, layout, locations);
        if (!evaluated.valid()) {
            warn_once("vkCreateGraphicsPipelines: tessellation evaluation shader before a geometry shader: " +
                      evaluated.failure);
            return l::unknown_error;
        }
        if (const u32 status = compile_stage_kernel(
                pipeline_layout, {evaluated.words, tes.entry, l::shader_stage_tess_eval, *free_set, table}, build,
                used_sets, tessellation->evaluation_kernel, tessellation->evaluation_push);
            status != VK_SUCCESS) return status;
        state.tessellation = std::move(tessellation);
        return VK_SUCCESS;
    }
    // The fragment shader's PrimitiveId is the patch's (spec "PrimitiveId"),
    // delivered flat at a Location neither shader uses.
    std::optional<u32> primitive_id_location;
    if (build.has_fragment) {
        auto& fragment = build.fragment_stage;
        const auto use = g::fragment_primitive_id_use(fragment.words, fragment.entry);
        if (!use) return VK_REFUSE();
        if (use->reads) {
            primitive_id_location = std::max(use->free_location, evaluation->output_location_end);
            auto rewritten = g::rewrite_fragment_primitive_id(fragment.words, fragment.entry, *primitive_id_location);
            if (!rewritten.valid()) {
                warn_once("vkCreateGraphicsPipelines: PrimitiveId after a tessellation shader: " + rewritten.failure);
                return l::unknown_error;
            }
            fragment.words = std::move(rewritten.words);
        }
    }
    auto evaluated =
        g::rewrite_tessellation_evaluation(tes.words, tes.entry, *free_set, layout, primitive_id_location);
    if (!evaluated.valid()) {
        warn_once("vkCreateGraphicsPipelines: tessellation evaluation shader: " + evaluated.failure);
        return l::unknown_error;
    }
    build.vertex_stage.words = std::move(evaluated.words);
    build.vertex_stage.entry = tes.entry;
    if (form == g::TessellationForm::Patch) {
        desc.tessellation = true;
        desc.tessellation_partition = *modes->spacing == g::TessSpacing::Equal ? g::BackendTessellationPartition::Integer
                                      : *modes->spacing == g::TessSpacing::FractionalOdd
                                          ? g::BackendTessellationPartition::FractionalOdd
                                          : g::BackendTessellationPartition::FractionalEven;
        desc.tessellation_clockwise = *modes->clockwise;
        desc.tessellation_max_factor = 64;
    }
    state.tessellation = std::move(tessellation);
    return VK_SUCCESS;
}

u32 VulkanManager::compile_graphics_geometry(const PipelineLayoutState& pipeline_layout, GraphicsPipelineBuild& build,
                                             const ::vitreo::graphics::VertexPullLayout& pull,
                                             GraphicsPipelineState& state, u32& used_sets) {
    namespace g = ::vitreo::graphics;
    auto& gs = build.geometry_stage;
    std::string failure;
    const auto info = g::reflect_geometry_stage(gs.words, gs.entry, failure);
    if (!info) {
        VITREO_TRACE("[vulkan] geometry shader refused: %s\n", failure.c_str());
        return VK_REFUSE();
    }
    const auto* const tessellation = state.tessellation.get();
    if (!(tessellation ? input_compatible(info->input, tessellation->layout.modes)
                       : input_compatible(info->input, state.vk_topology))) return VK_REFUSE();
    const auto vertex_end = tessellation ? std::optional(tessellation->output_locations)
                                         : g::vertex_output_location_end(build.vertex_stage.words,
                                                                         build.vertex_stage.entry, failure);
    if (!vertex_end) {
        warn_once("vkCreateGraphicsPipelines: vertex outputs for a geometry shader: " + failure);
        return l::unknown_error;
    }
    const g::GeometryRecordLayout records{std::max(*vertex_end, info->location_end)};

    auto geometry = std::make_unique<GraphicsPipelineState::GeometryState>();
    geometry->info = *info;
    geometry->records = records;

    // Pass A: the vertex shader, vertex-pulled, as a kernel in its pull set.
    // After tessellation the evaluation kernel stores its records.
    if (!tessellation) {
        auto pulled = g::apply_vertex_pull(build.vertex_stage.words, build.vertex_stage.entry, pull);
        if (!pulled.valid()) {
            // VUID-VkGraphicsPipelineCreateInfo-Input-07904.
            VITREO_TRACE("[vulkan] vertex input refused: %s\n", pulled.failure.c_str());
            return VK_REFUSE();
        }
        if (!g::vertex_pull_free_set(build.vertex_stage.words, g::MSL_VULKAN_DESCRIPTOR_SET_COUNT)) {
            warn_once("vkCreateGraphicsPipelines: a vertex shader using all 8 descriptor sets with a geometry shader");
            return l::unknown_error;
        }
        const auto capture = g::rewrite_vertex_as_capture_kernel(pulled.words, build.vertex_stage.entry,
                                                                 {pull.descriptor_set, records});
        if (!capture.valid()) {
            warn_once("vkCreateGraphicsPipelines: vertex shader before a geometry shader: " + capture.failure);
            return l::unknown_error;
        }
        std::vector<u32> capture_table;
        for (const auto& use : pulled.used_bindings) capture_table.push_back(use.binding);
        capture_table.push_back(pull.params_binding);
        capture_table.insert(capture_table.end(), kCaptureKernelBindings.begin(), kCaptureKernelBindings.end());
        if (const u32 status = compile_stage_kernel(
                pipeline_layout,
                {capture.words, build.vertex_stage.entry, l::shader_stage_vertex, pull.descriptor_set,
                 dense_table(capture_table)},
                build, used_sets, geometry->vertex_kernel, geometry->vertex_push);
            status != VK_SUCCESS) return status;
        geometry->pull_bindings = pulled.used_bindings;
    }

    // Pass B: the geometry shader as a kernel in a set it declares nothing in.
    const auto gs_set = g::vertex_pull_free_set(gs.words, g::MSL_VULKAN_DESCRIPTOR_SET_COUNT);
    if (!gs_set) {
        warn_once("vkCreateGraphicsPipelines: a geometry shader using all 8 descriptor sets");
        return l::unknown_error;
    }
    const auto expansion =
        g::rewrite_geometry_as_kernel(gs.words, gs.entry, {*gs_set, records, tessellation != nullptr});
    if (!expansion.valid()) {
        warn_once("vkCreateGraphicsPipelines: geometry shader: " + expansion.failure);
        return l::unknown_error;
    }
    if (const u32 status = compile_stage_kernel(
            pipeline_layout,
            {expansion.words, gs.entry, l::shader_stage_geometry, *gs_set,
             tessellation ? stage_table() : dense_table(kGeometryKernelBindings)},
            build, used_sets, geometry->geometry_kernel, geometry->geometry_push);
        status != VK_SUCCESS) return status;

    // The fragment shader reads the PrimitiveId the geometry shader wrote
    // (spec "PrimitiveId"), delivered flat at a Location it leaves free.
    std::optional<u32> primitive_id_location;
    if (build.has_fragment) {
        const auto use = g::fragment_primitive_id_use(build.fragment_stage.words, build.fragment_stage.entry);
        if (!use) return VK_REFUSE();
        if (use->reads) {
            // One no output of the geometry shader has either.
            primitive_id_location = std::max(use->free_location, records.locations);
            auto rewritten = g::rewrite_fragment_primitive_id(build.fragment_stage.words, build.fragment_stage.entry,
                                                              *primitive_id_location);
            if (!rewritten.valid()) {
                warn_once("vkCreateGraphicsPipelines: PrimitiveId after a geometry shader: " + rewritten.failure);
                return l::unknown_error;
            }
            build.fragment_stage.words = std::move(rewritten.words);
        }
    }

    // Pass C replaces the vertex stage.
    auto passthrough = g::rewrite_geometry_as_passthrough_vertex(gs.words, gs.entry, {kGeometryPassCSet, records},
                                                                 primitive_id_location);
    if (!passthrough.valid()) {
        warn_once("vkCreateGraphicsPipelines: geometry shader outputs: " + passthrough.failure);
        return l::unknown_error;
    }
    build.vertex_stage.words = std::move(passthrough.words);
    build.vertex_stage.entry = gs.entry;
    using T = g::BackendPrimitiveTopology;
    state.topology = info->output == g::GsOutputPrimitive::Points      ? T::PointList
                     : info->output == g::GsOutputPrimitive::LineStrip ? T::LineList
                                                                       : T::TriangleList;
    state.geometry = std::move(geometry);
    return VK_SUCCESS;
}

/// Translates the fragment shader, or builds the fragment function a
/// depth-only pass needs for cull distances or pSampleMask.
u32 VulkanManager::compile_graphics_fragment(const PipelineLayoutState& pipeline_layout, GraphicsPipelineBuild& build,
                                             GraphicsPipelineState& state, ::vitreo::graphics::BackendPipelineDesc& desc,
                                             u32& used_sets,
                                             std::shared_ptr<GraphicsPipelineState::StatisticsSource>& statistics_source) {
    const usize guest_push_end = max_push_constants;
    if (build.has_fragment && build.rasterizing) {
        auto fs_options = msl_options(pipeline_layout);
        raise_msl_version_for_image_atomics(fs_options, build.fragment_stage.words);
        fs_options.fragment_output_mask = build.color_mask_bits;
        fs_options.single_sample = state.samples <= 1;
        // An output may have fewer components than its attachment; the rest
        // are undefined (spec "Fragment Output Interface"). Metal refuses
        // such a pipeline, so every output has four.
        fs_options.pad_fragment_output = true;
        // Vulkan names the second source with the Index decoration, which
        // SPIRV-Cross emits as [[color(0), index(1)]] itself.
        fs_options.fixed_sample_mask = build.sample_mask;
        std::pair<usize, usize> fs_push{};
        if (build.dual_source) {
            auto second = ::vitreo::graphics::apply_second_blend_source(build.fragment_stage.words);
            if (!second.valid()) {
                warn_once("vkCreateGraphicsPipelines: dual-source blending for this shader: " + second.failure);
                return l::unknown_error;
            }
            build.fragment_stage.words = std::move(second.words);
        }
        u32 bounds_set = ~0u;
        if (build.depth_bounds) {
            // The test in the fragment shader, its copy and bounds in a set
            // the shader declares nothing in (a fragment-stage table only).
            const auto free = ::vitreo::graphics::vertex_pull_free_set(build.fragment_stage.words,
                                                                      ::vitreo::graphics::MSL_VULKAN_DESCRIPTOR_SET_COUNT);
            if (!free) {
                warn_once("vkCreateGraphicsPipelines: depth bounds with a fragment shader using all 8 descriptor sets");
                return l::unknown_error;
            }
            auto bounded = ::vitreo::graphics::apply_depth_bounds_fragment(
                build.fragment_stage.words, build.fragment_stage.entry, *free, state.samples);
            if (!bounded.valid()) {
                warn_once("vkCreateGraphicsPipelines: depth bounds for this fragment shader: " + bounded.failure);
                return l::unknown_error;
            }
            build.fragment_stage.words = std::move(bounded.words);
            bounds_set = *free;
            auto& set = fs_options.vulkan_sets[bounds_set];
            set = {};
            set.active = true;
            set.metal_buffer_index = ::vitreo::graphics::BACKEND_DESCRIPTOR_TABLE_BUFFER_BASE + bounds_set;
            set.slot_count = 3;
            set.buffer_size_slot = 2;
            set.bindings = {{0, 1, ::vitreo::graphics::MslVulkanBindingKind::Texture, 0, 0},
                            {1, 1, ::vitreo::graphics::MslVulkanBindingKind::Buffer, 1, 0}};
            state.depth_bounds_set = bounds_set;
        }
        const auto fs = ::vitreo::graphics::compile_spirv_to_msl(build.fragment_stage.words.data(), build.fragment_stage.words.size(),
                                                       ::vitreo::graphics::ShaderStage::Fragment, fs_options,
                                                       build.fragment_stage.entry, &desc.fragment_entry_point, &fs_push);
        if (!fs.valid()) {
            std::fprintf(stderr, "[vulkan] fragment shader translation failed: %s\n", fs.failure.c_str());
            return l::unknown_error;
        }
        if (!resources_in_layout(fs, pipeline_layout, l::shader_stage_fragment, bounds_set) ||
            (fs.uses_push_constants && fs_push.first < std::min(fs_push.second, guest_push_end) &&
             !push_covered(pipeline_layout.push_ranges, l::shader_stage_fragment, fs_push.first,
                           std::min(fs_push.second, guest_push_end)))) {
            return VK_REFUSE();
        }
        state.fragment_push = fs.uses_push_constants;
        for (const auto& binding : fs.bindings) {
            if (binding.set < 32 && binding.set != bounds_set) used_sets |= 1u << binding.set;
        }
        desc.fragment_shader_msl = fs.msl_text();
        desc.fragment_math_mode = math_mode_for_spirv(build.fragment_stage.words);
        statistics_source = std::make_shared<GraphicsPipelineState::StatisticsSource>();
        statistics_source->fragment_words = std::move(build.fragment_stage.words);
        statistics_source->fragment_options = fs_options;
        statistics_source->fragment_entry = build.fragment_stage.entry;
    } else if (build.rasterizing && build.cull_count) {
        // Cull distances without a fragment shader (a depth-only pass): a
        // fragment function that only discards culled primitives, carrying
        // pSampleMask too (see below). It writes no colour and no depth.
        std::string text = "#include <metal_stdlib>\nusing namespace metal;\nstruct vitreo_cull_in {\n";
        for (u32 i = 0; i < build.cull_count; ++i) {
            text += "    float flag" + std::to_string(i) + " [[user(locn" + std::to_string(build.cull_location + i) +
                    "), center_no_perspective]];\n";
        }
        text += "};\n";
        const bool masked = build.sample_mask != 0xFFFFFFFFu;
        if (masked) text += "struct vitreo_cull_out { uint mask [[sample_mask]]; };\n";
        text += masked ? "fragment vitreo_cull_out" : "fragment void";
        text += " vitreo_cull_main(vitreo_cull_in in [[stage_in]]) {\n    if (";
        for (u32 i = 0; i < build.cull_count; ++i) {
            text += (i ? " || in.flag" : "in.flag") + std::to_string(i) + " > 0.5f";
        }
        text += ") discard_fragment();\n";
        if (masked) {
            char mask[48];
            std::snprintf(mask, sizeof(mask), "    return vitreo_cull_out{0x%08Xu};\n", build.sample_mask);
            text += mask;
        }
        text += "}\n";
        desc.fragment_shader_msl = std::move(text);
        desc.fragment_entry_point = "vitreo_cull_main";
        desc.fragment_math_mode = ::vitreo::graphics::BackendMathMode::Safe;
    } else if (build.rasterizing && build.sample_mask != 0xFFFFFFFFu) {
        // pSampleMask without a fragment shader (a depth-only pass): Metal
        // pipelines have no static sample mask, so a fragment function that
        // only writes [[sample_mask]] carries it (Metal ANDs it with the
        // raster coverage, as Vulkan's sample mask test does). It writes no
        // colour, which Vulkan leaves undefined without a fragment shader,
        // and no depth, so depth and stencil are the rasterizer's.
        char text[320];
        std::snprintf(text, sizeof(text),
                      "#include <metal_stdlib>\nusing namespace metal;\n"
                      "struct vitreo_sample_mask_out { uint mask [[sample_mask]]; };\n"
                      "fragment vitreo_sample_mask_out vitreo_sample_mask_main() {\n"
                      "    return vitreo_sample_mask_out{0x%08Xu};\n}\n",
                      build.sample_mask);
        desc.fragment_shader_msl = text;
        desc.fragment_entry_point = "vitreo_sample_mask_main";
        desc.fragment_math_mode = ::vitreo::graphics::BackendMathMode::Safe;
    }
    return VK_SUCCESS;
}

/// The subpass's render targets and the backend pipeline's cache key.
u32 VulkanManager::describe_graphics_targets(const RenderPassState& pass, const SubpassDesc& sub,
                                             const GraphicsPipelineState& state, const GraphicsPipelineBuild& build,
                                             ::vitreo::graphics::BackendPipelineDesc& desc) {
    for (u32 i = 0; i < sub.colors.size() && i < ::vitreo::graphics::BACKEND_MAX_RENDER_TARGETS; ++i) {
        if (sub.colors[i].attachment == l::attachment_unused) continue;
        const auto* format = vulkan_formats::find(pass.attachments[sub.colors[i].attachment].format);
        if (!format) return VK_REFUSE();
        desc.color_formats[i] = format->pixel;
    }
    desc.color_format = desc.color_formats[0];
    if (state.has_depth_stencil) {
        const auto* format = vulkan_formats::find(pass.attachments[sub.depth.attachment].format);
        if (!format) return VK_REFUSE();
        desc.depth_attachment = true;
        desc.depth_format = format->pixel;
    }
    desc.attachmentless = !build.color_mask_bits && !state.has_depth_stencil;
    desc.sample_count = state.samples;
    desc.alpha_to_coverage = build.alpha_to_coverage;
    desc.rasterization_enabled = build.rasterizing;
    // The class of what is rasterized: a geometry shader's output, an
    // adjacency topology's main primitives.
    desc.input_primitive_class = primitive_class(state.topology);
    desc.synchronous_compile = true;  // vkCreateGraphicsPipelines is the compile point
    u64 key = std::hash<std::string>{}(desc.vertex_shader_msl);
    key = hash_combine(key, std::hash<std::string>{}(desc.fragment_shader_msl));
    for (u32 i = 0; i < ::vitreo::graphics::BACKEND_MAX_RENDER_TARGETS; ++i) {
        key = hash_combine(key, static_cast<u64>(desc.color_formats[i]));
        key = hash_combine(key, desc.color_write_masks[i] | (desc.blend_enabled_targets[i] << 4));
        key = hash_combine(key, (static_cast<u64>(desc.source_blends[i]) << 0) |
                                    (static_cast<u64>(desc.destination_blends[i]) << 8) |
                                    (static_cast<u64>(desc.blend_operations[i]) << 16) |
                                    (static_cast<u64>(desc.source_blends_alpha[i]) << 24) |
                                    (static_cast<u64>(desc.destination_blends_alpha[i]) << 32) |
                                    (static_cast<u64>(desc.blend_operations_alpha[i]) << 40));
    }
    key = hash_combine(key, static_cast<u64>(desc.depth_format) | (u64{desc.depth_attachment} << 16) |
                                (u64{desc.sample_count} << 20) | (u64{desc.alpha_to_coverage} << 28) |
                                (u64{desc.rasterization_enabled} << 29) | (u64{desc.attachmentless} << 30) |
                                (static_cast<u64>(desc.input_primitive_class) << 32) |
                                (u64{desc.tessellation} << 40) |
                                (static_cast<u64>(desc.tessellation_partition) << 41) |
                                (u64{desc.tessellation_clockwise} << 44));
    desc.cache_key = key;
    return VK_SUCCESS;
}

u32 VulkanManager::create_graphics_pipeline(Marshaler& m, u64 device, GuestAddr info, u32 index,
                                            const std::vector<u32>& batch_flags, u64& out_handle,
                                            std::unique_lock<StateMutex>& lock) {
    const bool wide = m.cpu_is_64bit();
    const auto& memory = m.memory();
    const auto u32_at = [&](GuestAddr at) { return memory.read_u32(at); };
    const auto ptr_at = [&](GuestAddr at) { return m.read_ptr(at); };
    const auto field = [&](GuestAddr base, l::Offset offset) { return base + offset(wide); };

    const auto type = u32_at(field(info, l::GraphicsPipelineCreateInfo_sType));
    const auto next = ptr_at(field(info, l::GraphicsPipelineCreateInfo_pNext));
    const auto stage_count = u32_at(field(info, l::GraphicsPipelineCreateInfo_stageCount));
    const auto stages = ptr_at(field(info, l::GraphicsPipelineCreateInfo_pStages));
    const auto vertex_input = ptr_at(field(info, l::GraphicsPipelineCreateInfo_pVertexInputState));
    const auto input_assembly = ptr_at(field(info, l::GraphicsPipelineCreateInfo_pInputAssemblyState));
    const auto tessellation_state = ptr_at(field(info, l::GraphicsPipelineCreateInfo_pTessellationState));
    const auto viewport_state = ptr_at(field(info, l::GraphicsPipelineCreateInfo_pViewportState));
    const auto raster_state = ptr_at(field(info, l::GraphicsPipelineCreateInfo_pRasterizationState));
    const auto multisample_state = ptr_at(field(info, l::GraphicsPipelineCreateInfo_pMultisampleState));
    const auto depth_stencil_state = ptr_at(field(info, l::GraphicsPipelineCreateInfo_pDepthStencilState));
    const auto blend_state = ptr_at(field(info, l::GraphicsPipelineCreateInfo_pColorBlendState));
    const auto dynamic_state = ptr_at(field(info, l::GraphicsPipelineCreateInfo_pDynamicState));
    const auto layout = memory.read_u64(field(info, l::GraphicsPipelineCreateInfo_layout));
    const auto render_pass = memory.read_u64(field(info, l::GraphicsPipelineCreateInfo_renderPass));
    const auto subpass = u32_at(field(info, l::GraphicsPipelineCreateInfo_subpass));
    const auto base_handle = memory.read_u64(field(info, l::GraphicsPipelineCreateInfo_basePipelineHandle));
    const auto base_index = u32_at(field(info, l::GraphicsPipelineCreateInfo_basePipelineIndex));
    if (!type || !next || !stage_count || !stages || !vertex_input || !input_assembly ||
        !tessellation_state || !viewport_state || !raster_state || !multisample_state || !depth_stencil_state || !blend_state || !dynamic_state || !layout ||
        !render_pass || !subpass || !base_handle || !base_index ||
        type.value() != l::GraphicsPipelineCreateInfo_type) return VK_REFUSE();
    // Creation feedback, dynamic rendering, discard rectangles, shading
    // rate, robustness, libraries, ...: skipped.
    if (!skip_chain(m, next.value())) return VK_REFUSE();
    if (const u32 status = check_pipeline_flags(m, batch_flags[index], base_handle.value(),
                                                static_cast<i32>(base_index.value()), index, batch_flags, device);
        status != VK_SUCCESS) return status;
    // VUID-VkGraphicsPipelineCreateInfo-flags-00764: not a compute flag here.
    if (batch_flags[index] & l::pipeline_dispatch_base) return VK_REFUSE();
    const auto layout_it = m_pipeline_layouts.find(layout.value());
    const auto pass_it = m_render_passes.find(render_pass.value());
    if (layout_it == m_pipeline_layouts.end() || layout_it->second->device != device ||
        pass_it == m_render_passes.end() || pass_it->second.device != device ||
        subpass.value() >= pass_it->second.subpasses.size()) return VK_REFUSE();
    // The layout is shared with the pipeline; the iterator is not used once
    // the lock is released (another thread's insert may rehash the map).
    const auto layout_ref = layout_it->second;
    const auto& pipeline_layout = *layout_ref;
    const auto& pass = pass_it->second;
    const auto& sub = pass.subpasses[subpass.value()];

    auto state = std::make_unique<GraphicsPipelineState>();
    state->render_pass = render_pass.value();
    state->subpass = subpass.value();

    GraphicsPipelineBuild build;
    // ---- Stages: vertex required, the others optional.
    if (const u32 status = read_graphics_stages(m, device, stage_count.value(), stages.value(), build);
        status != VK_SUCCESS) return status;

    // ---- Dynamic states (VUID-VkPipelineDynamicStateCreateInfo-pDynamicStates-01442).
    if (dynamic_state.value()) {
        if (const u32 status = read_graphics_dynamic_states(m, dynamic_state.value(), *state); status != VK_SUCCESS) {
            return status;
        }
    }

    // ---- Rasterization (required).
    if (const u32 status = read_graphics_rasterization(m, device, raster_state.value(), *state); status != VK_SUCCESS) {
        return status;
    }
    build.rasterizing = !state->rasterizer_discard;

    // ---- Tessellation (read only with its stages).
    if (build.has_tessellation) {
        if (const u32 status = read_graphics_tessellation(m, tessellation_state.value(), *state, build);
            status != VK_SUCCESS) return status;
    }

    // ---- Vertex input and input assembly (required with a vertex stage).
    if (!vertex_input.value() || !input_assembly.value()) return VK_REFUSE();
    ::vitreo::graphics::VertexPullLayout pull;
    // The pull buffers take a descriptor set the vertex shader declares
    // nothing in: every set of the layout is otherwise an argument buffer at
    // its own table index, and SPIRV-Cross has argument buffers for sets
    // 0..7 only (MSL_VULKAN_DESCRIPTOR_SET_COUNT).
    const auto pull_set = ::vitreo::graphics::vertex_pull_free_set(build.vertex_stage.words, ::vitreo::graphics::MSL_VULKAN_DESCRIPTOR_SET_COUNT);
    pull.descriptor_set = pull_set.value_or(::vitreo::graphics::MSL_VULKAN_DESCRIPTOR_SET_COUNT - 1);
    pull.params_binding = kMaxVertexBindings;
    pull.robust = m_devices.at(device).robust_buffer_access;
    pull.invariant_position = true;
    if (const u32 status = read_graphics_vertex_input(m, device, vertex_input.value(), input_assembly.value(),
                                                      raster_state.value(), *state, pull);
        status != VK_SUCCESS) return status;

    // ---- Attachments of the subpass.
    bool attachment_samples_mixed = false;
    const auto note_samples = [&](u32 attachment) {
        const u32 samples = pass.attachments[attachment].samples;
        if (build.attachment_samples && build.attachment_samples != samples) attachment_samples_mixed = true;
        build.attachment_samples = samples;
    };
    for (u32 i = 0; i < sub.colors.size(); ++i) {
        if (sub.colors[i].attachment == l::attachment_unused) continue;
        note_samples(sub.colors[i].attachment);
        build.color_mask_bits |= 1u << i;
    }
    state->has_depth_stencil = sub.depth.attachment != l::attachment_unused;
    if (state->has_depth_stencil) note_samples(sub.depth.attachment);
    if (attachment_samples_mixed) return VK_REFUSE();

    // ---- Viewports (rasterizing only).
    if (build.rasterizing) {
        if (const u32 status = read_graphics_viewports(m, device, viewport_state.value(), *state); status != VK_SUCCESS) {
            return status;
        }
    }

    // ---- Multisample (rasterizing only).
    if (build.rasterizing) {
        if (const u32 status = read_graphics_multisample(m, device, multisample_state.value(), *state, build);
            status != VK_SUCCESS) return status;
    }

    // ---- Depth/stencil (rasterizing with a depth/stencil attachment).
    if (build.rasterizing && state->has_depth_stencil) {
        if (const u32 status = read_graphics_depth_stencil(m, device, depth_stencil_state.value(), *state);
            status != VK_SUCCESS) return status;
    }

    // ---- Depth bounds (spec "Depth Bounds Test": it applies to a depth
    // aspect only; without one it passes). The fragment stage runs it, so a
    // pipeline without a fragment shader gets an empty one -- which writes
    // no colour and no depth, as none does.
    if (build.rasterizing && state->has_depth_stencil && state->depth_bounds_test) {
        const auto* format = vulkan_formats::find(pass.attachments[sub.depth.attachment].format);
        build.depth_bounds = format && vulkan_formats::has_depth(*format);
        if (build.depth_bounds && !build.has_fragment) {
            ::vitreo::graphics::glsl_compiler_init();
            ::vitreo::graphics::GlslCompileOptions glsl{};
            glsl.vulkan_semantics = true;
            std::vector<u32> words;
            if (!::vitreo::graphics::compile_glsl_to_spirv("#version 450\nvoid main() {}\n",
                                                          ::vitreo::graphics::ShaderStage::Fragment, glsl, words)) {
                return l::unknown_error;
            }
            build.fragment_stage = {l::shader_stage_fragment, std::move(words), "main"};
            build.has_fragment = true;
        }
    }

    // ---- Colour blend (rasterizing with colour attachments).
    ::vitreo::graphics::BackendPipelineDesc desc{};
    if (build.rasterizing && build.color_mask_bits) {
        if (const u32 status = read_graphics_color_blend(m, device, blend_state.value(), sub, *state, desc,
                                                         build.dual_source);
            status != VK_SUCCESS) return status;
    }

    // ---- Shaders.
    // Multiview: ViewIndex reads the per-view value past the guest's push
    // constants (the draw records each view with its index there).
    state->view_mask = sub.view_mask;
    state->view_index_from_device = (batch_flags[index] & l::pipeline_view_index_from_device_index) != 0;
    u32 used_sets = 0;  // sets the shaders statically use
    // Tessellation and geometry stages run as kernels made here; what takes
    // the vertex stage's place after them pulls no vertices.
    const bool expands = build.has_tessellation || build.has_geometry;
    ::vitreo::graphics::VertexPullLayout expanded_pull;
    if (expands) {
        // multiviewTessellationShader and multiviewGeometryShader are not
        // offered (VUID-VkGraphicsPipelineCreateInfo-renderPass-06047 /
        // -06048).
        if (sub.view_mask) return VK_REFUSE();
        if (!m_backend || !m_backend->available()) return l::unknown_error;
        std::optional<UnlockedSpan> unlocked_stages(std::in_place, lock);
        u32 evaluation_set = 0;
        if (build.has_tessellation) {
            if (const u32 status = compile_graphics_tessellation(pipeline_layout, build, pull, *state, desc, used_sets,
                                                                 evaluation_set);
                status != VK_SUCCESS) return status;
        }
        if (build.has_geometry) {
            if (const u32 status = compile_graphics_geometry(pipeline_layout, build, pull, *state, used_sets);
                status != VK_SUCCESS) return status;
        }
        if (build.has_tessellation && !tessellation_kernels_ready(*state)) return l::unknown_error;
        unlocked_stages.reset();
        expanded_pull.descriptor_set = build.has_geometry ? kGeometryPassCSet : evaluation_set;
        expanded_pull.params_binding = kMaxVertexBindings;
        // lineWidth governs the lines they make (wideLines).
        const bool lines = state->topology == ::vitreo::graphics::BackendPrimitiveTopology::LineList ||
                           state->fill == ::vitreo::graphics::BackendFillMode::Lines;
        if (lines && !(state->dynamic_states & (1u << l::dynamic_line_width)) && state->line_width != 1.0f &&
            !m_devices.at(device).wide_lines) return VK_REFUSE();
        if (!lines) state->line_width = 1.0f;
    } else {
        // An adjacency topology without a geometry stage draws its main
        // primitives' list.
        state->adjacency_list = state->vk_topology >= l::topology_line_list_adjacency &&
                                state->vk_topology <= l::topology_triangle_strip_adjacency;
    }
    if (const u32 status = apply_graphics_view_index_and_cull(sub.view_mask, build); status != VK_SUCCESS) {
        return status;
    }
    const auto& vs_words = build.vertex_stage.words;
    const auto& vs_pull = expands ? expanded_pull : pull;
    // A post-tessellation function is no vertex shader and has no inputs.
    auto pulled = desc.tessellation ? ::vitreo::graphics::VertexPullResult{vs_words, {}, {}}
                                    : ::vitreo::graphics::apply_vertex_pull(vs_words, build.vertex_stage.entry, vs_pull);
    if (!pulled.valid()) {
        // VUID-VkGraphicsPipelineCreateInfo-Input-07904: every vertex input
        // has an attribute of a matching numeric type.
        VITREO_TRACE("[vulkan] vertex input refused: %s\n", pulled.failure.c_str());
        return VK_REFUSE();
    }
    state->pull_bindings = pulled.used_bindings;
    if (!pulled.used_bindings.empty() && !pull_set) {
        // A vertex shader that reads vertex inputs and declares resources in
        // all eight descriptor sets leaves the pull table no argument buffer.
        warn_once("vkCreateGraphicsPipelines: vertex inputs in a vertex shader using all 8 descriptor sets");
        return l::unknown_error;
    }
    // Everything from here to the backend pipeline reads only this call's
    // own state and objects the application keeps alive for the call.
    std::optional<UnlockedSpan> unlocked(std::in_place, lock);
    if (const u32 status = compile_graphics_vertex(pipeline_layout, pulled, vs_pull, build, *state, desc, used_sets);
        status != VK_SUCCESS) return status;
    // The guest fragment shader as translated, for the fragment-invocation
    // counting variant a pipeline-statistics query builds (statistics.cpp).
    std::shared_ptr<GraphicsPipelineState::StatisticsSource> statistics_source;
    if (const u32 status = compile_graphics_fragment(pipeline_layout, build, *state, desc, used_sets, statistics_source);
        status != VK_SUCCESS) return status;

    // ---- Render targets.
    if (const u32 status = describe_graphics_targets(pass, sub, *state, build, desc); status != VK_SUCCESS) {
        return status;
    }
    if (statistics_source) {
        statistics_source->desc = desc;
        statistics_source->desc.fragment_shader_msl.clear();  // the variant translates its own
    }

    if (!m_backend || !m_backend->available()) return l::unknown_error;
    ::vitreo::graphics::last_pipeline_failure().clear();
    auto pipeline = m_backend->create_pipeline(desc);
    if (!pipeline || !pipeline->valid()) {
        std::fprintf(stderr, "[vulkan] graphics pipeline creation failed: %s\n",
                     ::vitreo::graphics::last_pipeline_failure().c_str());
        return l::unknown_error;
    }
    if (const u32 status = finish_stage_kernels(build); status != VK_SUCCESS) return status;
    unlocked.reset();
    state->pipeline = std::move(pipeline);
    state->statistics_source = std::move(statistics_source);
    out_handle = allocate_handle();
    PipelineState entry{};
    entry.device = device;
    entry.graphics = std::move(state);
    entry.layout = layout_ref;
    entry.used_sets = used_sets;
    m_pipelines.emplace(out_handle, std::move(entry));
    return VK_SUCCESS;
}

void VulkanManager::impl_vkCreateGraphicsPipelines(Marshaler& m) {
    const u64 device = m.arg_ptr(0);
    usize arg = 1;
    const u64 cache = vulkan_args::read_handle64(m, arg);
    const auto count = m.arg32(arg++);
    const auto infos = m.arg_ptr(arg++);
    arg++;  // pAllocator: accepted, not called
    const auto output = m.arg_ptr(arg);
    const bool wide = m.cpu_is_64bit();
    const usize stride = l::GraphicsPipelineCreateInfo_size(wide);
    m.set_return(l::validation_failed);
    if (!count || !infos || !output || !m.memory().is_mapped(infos, u64{count} * stride) ||
        !m.memory().is_mapped(output, u64{count} * sizeof(u64))) { (void)VK_REFUSE(); return; }
    for (u32 i = 0; i < count; ++i) {
        if (m.write_u64(output + u64{i} * sizeof(u64), 0).is_err()) { (void)VK_REFUSE(); return; }
    }
    std::unique_lock lock(m_queue_mutex);
    if (!m_devices.contains(device)) { (void)VK_REFUSE(); return; }
    if (cache) {
        const auto it = m_pipeline_caches.find(cache);
        if (it == m_pipeline_caches.end() || it->second.device != device) { (void)VK_REFUSE(); return; }
    }
    // pAllocator: host memory is the implementation's own; the callbacks are
    // accepted and not called (spec "Memory Allocation").
    std::vector<u32> batch_flags(count, 0);
    for (u32 i = 0; i < count; ++i) {
        batch_flags[i] =
            m.memory().read_u32(infos + u64{i} * stride + l::GraphicsPipelineCreateInfo_flags(wide)).value_or(0);
    }
    u32 status = VK_SUCCESS;
    for (u32 i = 0; i < count; ++i) {
        u64 handle = 0;
        const u32 result = create_graphics_pipeline(m, device, infos + u64{i} * stride, i, batch_flags, handle, lock);
        if (result == VK_SUCCESS) {
            if (m.write_u64(output + u64{i} * sizeof(u64), handle).is_err()) {
                m_pipelines.erase(handle);
                ++m_object_epoch;
                if (status == VK_SUCCESS) status = VK_REFUSE();
            }
        } else if (status == VK_SUCCESS) {
            status = result;
        }
    }
    m.set_return(status);
}

void VulkanManager::impl_vkCmdBindPipeline(Marshaler& m) {
    std::shared_lock lock(m_queue_mutex.objects);
    const auto command = m_command_buffers.find(m.arg_ptr(0));
    if (command == m_command_buffers.end() || command->second.state != CommandBufferState::Recording ||
        command->second.recording_failed) return;
    auto& state = command->second;
    usize index = 2;
    const auto pipeline = m_pipelines.find(vulkan_args::read_handle64(m, index));
    const u32 bind_point = m.arg32(1);
    if (pipeline == m_pipelines.end() || pipeline->second.device != state.device) {
        state.recording_failed = true;
        return;
    }
    if (bind_point == l::bind_compute && pipeline->second.compute) {
        state.compute_pipeline = pipeline->first;
    } else if (bind_point == l::bind_graphics && pipeline->second.graphics) {
        // VUID-vkCmdBindPipeline-pipelineBindPoint-00779 needs nothing more;
        // render pass compatibility is checked at draw time.
        if (state.graphics_pipeline != pipeline->first) state.draw_changes |= kPipelineChange;
        state.graphics_pipeline = pipeline->first;
    } else {
        state.recording_failed = true;
        return;
    }
    state.recording->use_pipeline(pipeline->first);
}

} // namespace vitreo::winapi::vulkan
