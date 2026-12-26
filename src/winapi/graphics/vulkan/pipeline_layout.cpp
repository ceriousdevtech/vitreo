// SPDX-License-Identifier: LGPL-2.1-only
#include "winapi/graphics/vulkan/vulkan.hpp"

#include "graphics/contracts/backend_bindings.hpp"
#include "core/memory/guest_memory.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/graphics/vulkan/handle_args.hpp"
#include "winapi/graphics/vulkan/instance_layout.hpp"

#include <algorithm>
#include <cstdio>
#include <mutex>

/// @file pipeline_layout.cpp
/// @brief Pipeline layouts, descriptor-set binding and push constants.
///
/// Contract: Vulkan spec "Pipeline Layouts" (VkPipelineLayoutCreateInfo and
/// VkPushConstantRange valid usage, "Pipeline Layout Compatibility"),
/// vkCmdBindDescriptorSets and vkCmdPushConstants. Every pipeline over a layout
/// compiles with msl_options(layout): set n is the argument buffer bound at
/// BACKEND_DESCRIPTOR_TABLE_BUFFER_BASE + n with the ids its set layout
/// assigned, dynamic buffers read their offsets from the buffer at
/// BACKEND_VULKAN_DYNAMIC_OFFSETS_BUFFER_INDEX (vkCmdBindDescriptorSets order: set, binding,
/// element), and the push-constant block binds at index 0 for every stage.

namespace vitreo::winapi::inline vulkan {
namespace {
namespace l = vulkan_instance_layout;
using vulkan_args::read_handle64;

bool dynamic_type(u32 type) {
    return type == l::descriptor_uniform_buffer_dynamic || type == l::descriptor_storage_buffer_dynamic;
}

::vitreo::graphics::MslVulkanBindingKind binding_kind(u32 type) {
    using Kind = ::vitreo::graphics::MslVulkanBindingKind;
    if (type == l::descriptor_uniform_buffer || type == l::descriptor_storage_buffer || dynamic_type(type)) {
        return Kind::Buffer;
    }
    if (type == l::descriptor_sampler) return Kind::Sampler;
    if (type == l::descriptor_combined_image_sampler) return Kind::SampledImage;
    return Kind::Texture;
}

/// The stages a pipeline layout may name (graphics stages this device runs,
/// compute, and the all-graphics / all aliases).
constexpr u32 kKnownStages = l::shader_stage_all;

} // namespace

::vitreo::graphics::MslCompileOptions VulkanManager::msl_options(const PipelineLayoutState& layout) {
    ::vitreo::graphics::MslCompileOptions options{};
    options.specialized = true;
    options.argument_buffers = true;
    options.texture_1d_as_2d = true;
    // NoContraction operations as inlined exact operators, not calls the
    // Metal compiler cannot schedule across. Exact in the Safe mode that
    // math_mode_for_spirv gives every module with such an operation.
    options.precise_without_helpers = true;
    options.gpu_division = true;
    options.push_constant_buffer_index = ::vitreo::graphics::BACKEND_INLINE_CONSTANT_BUFFER_INDEX;
    options.dynamic_offsets_buffer_index = ::vitreo::graphics::BACKEND_VULKAN_DYNAMIC_OFFSETS_BUFFER_INDEX;
    // The dynamic-offset buffer holds one offset per dynamic descriptor in
    // vkCmdBindDescriptorSets order (bound_tables): a binding of n
    // descriptors reads n consecutive offsets from its first.
    u32 dynamic_first = 0;
    for (u32 set = 0; set < layout.sets.size() && set < ::vitreo::graphics::MSL_VULKAN_DESCRIPTOR_SET_COUNT; ++set) {
        auto& target = options.vulkan_sets[set];
        target.active = true;
        target.metal_buffer_index = ::vitreo::graphics::BACKEND_DESCRIPTOR_TABLE_BUFFER_BASE + set;
        target.slot_count = layout.sets[set]->slot_count;
        target.buffer_size_slot = layout.sets[set]->buffer_size_slot;
        for (const auto& [number, binding] : layout.sets[set]->bindings) {
            if (!binding.count) continue;
            target.bindings.push_back({number, binding.count, binding_kind(binding.type), binding.first,
                                       binding.sampler_first});
            if (dynamic_type(binding.type)) {
                options.dynamic_buffers.push_back({set, number});
                options.dynamic_buffer_first_offsets.push_back(dynamic_first);
                dynamic_first += binding.count;
            }
        }
    }
    return options;
}

void VulkanManager::intern_prefixes(PipelineLayoutState& layout) {
    if (m_layout_prefixes.size() >= m_layout_prefix_limit) {
        std::erase_if(m_layout_prefixes, [](const auto& entry) { return entry.second.expired(); });
        m_layout_prefix_limit = std::max<usize>(64, 2 * m_layout_prefixes.size());
    }
    // A prefix keeps what its key points at. The key of a dead one may name
    // something else by now: that takes its place.
    const auto intern = [this](LayoutPrefixKey&& key, LayoutPrefix&& prefix) {
        auto& known = m_layout_prefixes[std::move(key)];
        auto living = known.lock();
        if (living == nullptr) known = living = std::make_shared<const LayoutPrefix>(std::move(prefix));
        return living;
    };
    // The order the ranges are given in counts, as it always has.
    std::vector<std::array<u32, 3>> ranges;
    for (const auto& range : layout.push_ranges) ranges.push_back({range.offset, range.size, range.stages});
    auto last = intern({nullptr, nullptr, std::move(ranges)}, {});
    for (usize set = 0; set < layout.sets.size(); ++set) {
        last = layout.prefixes[set] = intern({last.get(), layout.sets[set].get(), {}}, {last, layout.sets[set]});
    }
}

void VulkanManager::impl_vkCreatePipelineLayout(Marshaler& m) {
    // VkResult vkCreatePipelineLayout(VkDevice, const VkPipelineLayoutCreateInfo*,
    //     const VkAllocationCallbacks*, VkPipelineLayout*)
    const u64 device = static_cast<u64>(m.arg_ptr(0));
    const GuestAddr info = m.arg_ptr(1);
    const GuestAddr output = m.arg_ptr(3);
    if (!output || !info) {
        m.set_return(static_cast<u64>(static_cast<u32>(VK_ERROR_OUT_OF_HOST_MEMORY)));
        return;
    }
    (void)m.write_u64(output, 0);
    std::lock_guard lock(m_queue_mutex);
    if (!m_devices.contains(device)) {
        m.set_return(static_cast<u64>(static_cast<u32>(VK_ERROR_INITIALIZATION_FAILED)));
        return;
    }
    const bool wide = m.cpu_is_64bit();
    const auto type = m.memory().read_u32(info + l::PipelineLayoutCreateInfo_sType(wide));
    const auto chain = m.read_ptr(info + l::PipelineLayoutCreateInfo_pNext(wide));
    const auto flags = m.memory().read_u32(info + l::PipelineLayoutCreateInfo_flags(wide));
    const auto sets = m.memory().read_u32(info + l::PipelineLayoutCreateInfo_setLayoutCount(wide));
    const auto ranges = m.memory().read_u32(info + l::PipelineLayoutCreateInfo_pushConstantRangeCount(wide));
    m.set_return(l::validation_failed);
    if (!type || !chain || !flags || !sets || !ranges || type.value() != l::PipelineLayoutCreateInfo_type ||
        chain.value() || flags.value()) {
        return;
    }
    // pAllocator: host memory is the implementation's own; the callbacks are
    // accepted and not called (spec "Memory Allocation").
    // VUID-VkPipelineLayoutCreateInfo-setLayoutCount-00286.
    if (sets.value() > max_bound_descriptor_sets) return;
    auto layout = std::make_shared<PipelineLayoutState>();
    layout->device = device;
    if (sets.value()) {
        const auto handles = m.read_ptr(info + l::PipelineLayoutCreateInfo_pSetLayouts(wide));
        if (!handles || !handles.value()) return;
        for (u32 i = 0; i < sets.value(); ++i) {
            const auto id = m.memory().read_u64(handles.value() + u64{i} * sizeof(u64));
            if (!id) return;
            const auto* const set = m_descriptor_layouts.find(id.value());
            if (set == nullptr || set->device != device) return;
            layout->sets.push_back(set->layout);
        }
    }
    if (ranges.value()) {
        const auto address = m.read_ptr(info + l::PipelineLayoutCreateInfo_pPushConstantRanges(wide));
        if (!address || !address.value()) return;
        u32 seen_stages = 0;
        for (u32 i = 0; i < ranges.value(); ++i) {
            const GuestAddr at = address.value() + u64{i} * l::PushConstantRange_size(wide);
            const auto stages = m.memory().read_u32(at + l::PushConstantRange_stageFlags(wide));
            const auto offset = m.memory().read_u32(at + l::PushConstantRange_offset(wide));
            const auto size = m.memory().read_u32(at + l::PushConstantRange_size_member(wide));
            // VUID-VkPushConstantRange-offset-00294/-size-00296..00298,
            // -stageFlags-requiredbitmask, VUID-VkPipelineLayoutCreateInfo-
            // pPushConstantRanges-00292 (one range per stage).
            if (!stages || !offset || !size || !stages.value() || (stages.value() & ~kKnownStages) ||
                !size.value() || offset.value() % sizeof(u32) || size.value() % sizeof(u32) ||
                offset.value() >= max_push_constants || size.value() > max_push_constants - offset.value() ||
                (stages.value() & seen_stages)) {
                return;
            }
            seen_stages |= stages.value();
            layout->push_ranges.push_back({offset.value(), size.value(), stages.value()});
            if (stages.value() & l::shader_stage_compute) {
                layout->compute_push = {offset.value(), size.value(), stages.value()};
            }
        }
    }
    const u64 handle = allocate_handle();
    if (m.write_u64(output, handle).is_err()) return;
    intern_prefixes(*layout);
    m_pipeline_layouts.emplace(handle, std::move(layout));
    m.set_return(VK_SUCCESS);
}

void VulkanManager::impl_vkCmdBindDescriptorSets(Marshaler& m) {
    // void vkCmdBindDescriptorSets(VkCommandBuffer, VkPipelineBindPoint,
    //     VkPipelineLayout, uint32_t firstSet, uint32_t descriptorSetCount,
    //     const VkDescriptorSet*, uint32_t dynamicOffsetCount, const uint32_t*)
    std::shared_lock lock(m_queue_mutex.objects);
    const auto command = m_command_buffers.find(m.arg_ptr(0));
    if (command == m_command_buffers.end() || command->second.state != CommandBufferState::Recording ||
        command->second.recording_failed) return;
    auto& state = command->second;
    state.recording_failed = true;
    const u32 bind_point = m.arg32(1);
    if (bind_point != l::bind_compute && bind_point != l::bind_graphics) return;
    usize index = 2;
    const auto found = m_pipeline_layouts.find(read_handle64(m, index));
    const auto first = m.arg32(index++);
    const auto count = m.arg32(index++);
    const auto handles = m.arg_ptr(index++);
    const auto offset_count = m.arg32(index++);
    const auto offsets = m.arg_ptr(index);
    if (found == m_pipeline_layouts.end()) return;
    const PipelineLayoutState& layout = *found->second;
    if (layout.device != state.device || first > layout.sets.size() || count > layout.sets.size() - first ||
        (count && !handles) || (offset_count && !offsets)) return;
    // Every set and offset is validated before any binding changes: an
    // invalid call leaves the bound sets as they were (and fails recording).
    std::array<u64, max_bound_descriptor_sets> handle;
    std::array<DescriptorSetState*, max_bound_descriptor_sets> incoming;
    if (count && m.memory().read_bytes(handles, reinterpret_cast<Byte*>(handle.data()),
                                       usize{count} * sizeof(u64)).is_err()) return;
    u32 dynamic_total = 0;
    for (u32 i = 0; i < count; ++i) {
        auto* const set = incoming[i] = m_descriptor_sets.find(handle[i]);
        // VUID-vkCmdBindDescriptorSets-pDescriptorSets-00358: each set matches
        // the layout's set layout at its index (identically defined, so the
        // same interned SetLayout).
        const SetLayout* const set_layout = layout.sets[first + i].get();
        if (set == nullptr || set->device != state.device || set->layout != set_layout) return;
        dynamic_total += set_layout->dynamic_count;
    }
    // VUID-vkCmdBindDescriptorSets-dynamicOffsetCount-00359.
    if (offset_count != dynamic_total) return;
    std::array<u32, 32> few;
    std::vector<u32> many;
    if (dynamic_total > few.size()) many.resize(dynamic_total);
    u32* const values = many.empty() ? few.data() : many.data();
    if (dynamic_total && m.memory().read_bytes(offsets, reinterpret_cast<Byte*>(values),
                                               usize{dynamic_total} * sizeof(u32)).is_err()) return;
    const u32* value = values;
    for (u32 i = 0; i < count; ++i) {
        u32 left = incoming[i]->layout->dynamic_count;
        for (auto entry = incoming[i]->layout->order.begin(); left != 0; ++entry) {
            if (!dynamic_type(entry->type)) continue;
            for (u32 element = 0; element < entry->count; ++element, ++value, --left) {
                // VUID-vkCmdBindDescriptorSets-pDynamicOffsets-01971/01972 and
                // -01979: aligned, and the effective range stays in the buffer.
                if (*value % kDescriptorBufferOffsetAlignment) return;
                const auto& descriptor = incoming[i]->descriptors[entry->descriptor_first + element];
                if (!descriptor.written) continue;
                const auto size = buffer_size(descriptor.buffer);
                if (!size || u64{*value} + descriptor.offset + descriptor.range > *size) return;
            }
        }
    }
    auto& bound = bind_point == l::bind_compute ? state.descriptor_sets : state.graphics_descriptor_sets;
    // Binding a set disturbs earlier sets bound with an incompatible layout,
    // and every later set when this one is incompatible.
    for (u32 earlier = 0; count != 0 && earlier < first; ++earlier) {
        if (bound[earlier].prefix && bound[earlier].prefix != layout.prefixes[earlier]) bound[earlier].clear();
    }
    value = values;
    for (u32 i = 0; i < count; ++i) {
        BoundDescriptorSet& slot = bound[first + i];
        const auto& prefix = layout.prefixes[first + i];
        if (slot.prefix != prefix) {
            if (slot.prefix) {
                for (u32 later = first + i + 1; later < bound.size(); ++later) bound[later].clear();
            }
            slot.prefix = prefix;
        }
        auto* const set = incoming[i];
        slot.generation = state.recording->sets.add(set, handle[i], set->generation);
        slot.set = set;
        slot.handle = handle[i];
        slot.dynamic_offsets.assign(value, value + set->layout->dynamic_count);
        value += set->layout->dynamic_count;
    }
    if (bind_point == l::bind_graphics) state.draw_changes |= kSetsChange;
    state.recording_failed = false;
}

void VulkanManager::impl_vkCmdPushConstants(Marshaler& m) {
    // void vkCmdPushConstants(VkCommandBuffer, VkPipelineLayout,
    //     VkShaderStageFlags, uint32_t offset, uint32_t size, const void*)
    std::shared_lock lock(m_queue_mutex.objects);
    const auto command = m_command_buffers.find(m.arg_ptr(0));
    if (command == m_command_buffers.end() || command->second.state != CommandBufferState::Recording ||
        command->second.recording_failed) return;
    auto& state = command->second;
    state.recording_failed = true;
    usize index = 1;
    const auto layout = m_pipeline_layouts.find(read_handle64(m, index));
    const auto stages = m.arg32(index++);
    const auto offset = m.arg32(index++);
    const auto size = m.arg32(index++);
    const auto data = m.arg_ptr(index);
    if (layout == m_pipeline_layouts.end() || layout->second->device != state.device || !data || !size ||
        !stages || offset % sizeof(u32) || size % sizeof(u32) || offset >= max_push_constants ||
        size > max_push_constants - offset) return;
    const u32 end = offset + size;
    for (const auto& range : layout->second->push_ranges) {
        // VUID-vkCmdPushConstants-offset-01795: a range the update overlaps
        // has all of its stages named.
        const bool overlaps = offset < range.offset + range.size && range.offset < end;
        if (overlaps && (range.stages & ~stages)) return;
    }
    // VUID-vkCmdPushConstants-offset-01796: every named stage has a range
    // holding the whole update.
    for (u32 bit = 1; bit && bit <= stages; bit <<= 1) {
        if (!(stages & bit)) continue;
        const bool covered = std::any_of(layout->second->push_ranges.begin(), layout->second->push_ranges.end(),
                                         [&](const PushConstantRange& range) {
            return (range.stages & bit) && range.offset <= offset && end <= range.offset + range.size;
        });
        if (!covered) return;
    }
    if (m.memory().read_bytes(data, state.push_constants.data() + offset, size).is_err()) return;
    std::fill_n(state.push_layouts.begin() + offset / sizeof(u32), size / sizeof(u32),
                PushConstantRange{offset, size, stages});
    state.recording_failed = false;
}

} // namespace vitreo::winapi::vulkan
