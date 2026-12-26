// SPDX-License-Identifier: LGPL-2.1-only
#include "winapi/graphics/vulkan/vulkan.hpp"
#include "winapi/graphics/vulkan/refusal_log.hpp"

#include "graphics/contracts/backend_bindings.hpp"
#include "graphics/contracts/backend_buffer.hpp"
#include "graphics/contracts/backend_device.hpp"
#include "graphics/contracts/backend_memory.hpp"
#include "graphics/contracts/backend_texture_2d.hpp"
#include "graphics/contracts/backend_texture_3d.hpp"
#include "core/memory/guest_memory.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/graphics/vulkan/chain.hpp"
#include "winapi/graphics/vulkan/formats.hpp"
#include "winapi/graphics/vulkan/guest_records.hpp"
#include "winapi/graphics/vulkan/instance_layout.hpp"
#include "winapi/graphics/vulkan/vulkan_switches.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <iterator>
#include <cstdio>
#include <cstring>
#include <limits>
#include <mutex>
#include <shared_mutex>
#include <ranges>
#include <span>
#include <type_traits>
#include <utility>

/// @file descriptors.cpp
/// @brief Descriptor set layouts, pools, sets, updates, templates, buffer views.
///
/// Contract: Vulkan spec "Resource Descriptors". A VkDescriptorSet is one Metal
/// argument buffer: a shared-backend BackendDescriptorTable whose ids follow
/// the set layout (MslVulkanSet): bindings in ascending order, each a dense run
/// of `descriptorCount` ids (a combined image sampler a texture run then a
/// sampler run), then one id holding the address of the set's buffer-size
/// array, which OpArrayLength reads. Pipelines compile against the same ids,
/// so a write lands where every shader over the layout reads it.

namespace vitreo::winapi::inline vulkan {
namespace {
namespace l = vulkan_instance_layout;
namespace vf = vulkan_formats;
using vulkan_args::guest_bytes;

struct DescriptorInput {
    Marshaler& m;
    GuestAddr base;
    bool wide;
    bool ok{true};

    u32 word(l::Offset member) {
        const auto value = m.memory().read_u32(base + member(wide));
        ok &= value.is_ok();
        return value.value_or(0);
    }

    u64 handle(l::Offset member) {
        const auto value = m.memory().read_u64(base + member(wide));
        ok &= value.is_ok();
        return value.value_or(0);
    }

    GuestAddr pointer(l::Offset member) {
        auto value = m.read_ptr(base + member(wide));
        ok &= value.is_ok();
        return value.value_or(0);
    }
};

/// The members of one guest structure in host memory (guest_bytes).
template <bool Wide>
struct DescriptorRecord {
    const Byte* base;

    template <class T>
    [[nodiscard]] T at(unsigned offset) const {
        T value;
        std::memcpy(&value, base + offset, sizeof(T));
        return value;
    }
    [[nodiscard]] u32 word(l::Offset member) const { return at<u32>(member(Wide)); }
    [[nodiscard]] u64 handle(l::Offset member) const { return at<u64>(member(Wide)); }
    [[nodiscard]] GuestAddr pointer(l::Offset member) const {
        if constexpr (Wide) return at<u64>(member(true));
        else return at<u32>(member(false));
    }
};

u64 descriptor_handle(Marshaler& m, usize& index) {
    if (m.cpu_is_64bit()) return m.arg(index++);
    const u64 lo = m.arg32(index++);
    return lo | (u64{m.arg32(index++)} << 32);
}

constexpr bool uniform_descriptor(u32 type) {
    return type == l::descriptor_uniform_buffer || type == l::descriptor_uniform_buffer_dynamic;
}
constexpr bool buffer_descriptor(u32 type) {
    return uniform_descriptor(type) || type == l::descriptor_storage_buffer ||
           type == l::descriptor_storage_buffer_dynamic;
}
constexpr bool dynamic_descriptor(u32 type) {
    return type == l::descriptor_uniform_buffer_dynamic || type == l::descriptor_storage_buffer_dynamic;
}
constexpr bool texel_descriptor(u32 type) {
    return type == l::descriptor_uniform_texel_buffer || type == l::descriptor_storage_texel_buffer;
}
constexpr bool known_descriptor(u32 type) { return type < VulkanManager::kDescriptorTypeCount; }

bool readable_array(Marshaler& m, GuestAddr address, u32 count, usize stride) {
    if (count == 0) return true;
    const u64 limit = m.cpu_is_64bit() ? std::numeric_limits<u64>::max() : std::numeric_limits<u32>::max();
    const u64 bytes = u64{count} * stride;
    return address && address <= limit && bytes - 1 <= limit - address &&
           m.memory().is_mapped(address, static_cast<usize>(bytes));
}

/// Invalid usage refused by a void command: traced (VITREO_TRACE), never fatal.
void descriptor_refusal(const char* api, const char* what) {
    VITREO_TRACE("[vulkan] %s: refused %s\n", api, what);
}

void descriptor_warning(const char* api, const char* what) {
    std::fprintf(stderr, "[vitreo] UNIMPLEMENTED vulkan-1!%s: %s\n", api, what);
}

/// Ids a layout can hold in one argument buffer (VkPhysicalDeviceLimits
/// maxDescriptorSet*: the Tier 2 argument-buffer budget reported by the device).
constexpr u32 kMaxSetSlots = 1u << 20;

/// Image layouts a shader may read a sampled / input-attachment view in
/// (VUID-VkWriteDescriptorSet-descriptorType-04149/04150/04151; DEPTH_ and
/// STENCIL_READ_ONLY_OPTIMAL with separateDepthStencilLayouts, which is
/// reported).
bool readable_layout(u32 layout) {
    return layout == l::layout_general || layout == l::layout_shader_read || layout == l::layout_depth_read_only ||
           layout == l::layout_depth_ro_stencil_att || layout == l::layout_depth_att_stencil_ro ||
           layout == l::layout_depth_only_read || layout == l::layout_stencil_read ||
           layout == l::layout_present;
}

/// Builds a layout's bindings and argument-buffer ids, or nullopt when invalid.
/// `unsupported` reports a valid request this device does not implement.
using DescriptorBindings = VulkanManager::DescriptorBindings;
using DescriptorBindingLayout = VulkanManager::DescriptorBindingLayout;
using Descriptor = VulkanManager::Descriptor;
using DescriptorInfo = VulkanManager::DescriptorInfo;
using SetLayout = VulkanManager::SetLayout;

/// Reads the descriptor info or buffer view a write of `type` names.
template <bool Wide>
DescriptorInfo read_descriptor(u32 type, const Byte* at) {
    const DescriptorRecord<Wide> info{at};
    DescriptorInfo value;
    if (texel_descriptor(type)) {
        value.buffer_view = info.template at<u64>(0);
    } else if (buffer_descriptor(type)) {
        value.buffer = info.handle(l::DescriptorBufferInfo_buffer);
        value.offset = info.handle(l::DescriptorBufferInfo_offset);
        value.range = info.handle(l::DescriptorBufferInfo_range);
    } else {
        value.sampler = info.handle(l::DescriptorImageInfo_sampler);
        value.image_view = info.handle(l::DescriptorImageInfo_imageView);
        value.image_layout = info.word(l::DescriptorImageInfo_imageLayout);
    }
    return value;
}
/// What a set keeps of a valid one.
Descriptor stored_descriptor(u32 type, const DescriptorInfo& info) {
    Descriptor value;
    value.buffer = info.buffer;
    value.offset = info.offset;
    value.range = buffer_descriptor(type) ? static_cast<u32>(info.range) : 0;
    value.written = true;
    value.whole_size = info.whole_size;
    return value;
}
/// The bytes read_descriptor reads.
constexpr usize descriptor_info_size(u32 type, bool wide) {
    if (texel_descriptor(type)) return sizeof(u64);
    return buffer_descriptor(type) ? l::DescriptorBufferInfo_size(wide) : l::DescriptorImageInfo_size(wide);
}
/// Where VkWriteDescriptorSet has the pointer to its infos, and how long each
/// is, by VkDescriptorType.
struct WriteInfos {
    unsigned member, size;
};
template <bool Wide>
constexpr auto kWriteInfos = [] {
    std::array<WriteInfos, VulkanManager::kDescriptorTypeCount> infos{};
    for (u32 type = 0; type < infos.size(); ++type) {
        infos[type] = {texel_descriptor(type)    ? l::WriteDescriptorSet_pTexelBufferView(Wide)
                       : buffer_descriptor(type) ? l::WriteDescriptorSet_pBufferInfo(Wide)
                                                 : l::WriteDescriptorSet_pImageInfo(Wide),
                       static_cast<unsigned>(descriptor_info_size(type, Wide))};
    }
    return infos;
}();

/// Visits `count` descriptors from element `array` of `binding` on, as visit(
/// binding, element, index of the update). Consecutive binding updates
/// (Vulkan spec, "Descriptor Set Updates"): past a binding's end they continue
/// at the next one, which must have the same type and stages. False when the
/// layout has no such descriptors, or as soon as a visit returns false.
template <typename Visit>
bool for_descriptors(const SetLayout& set, const SetLayout::Binding* binding, u32 array, u32 count,
                     const Visit& visit) {
    const u32 type = binding->type, stages = binding->stages;
    u32 done = 0;
    for (const auto* at = binding; at != set.end() && done < count; ++at) {
        if (at != binding && at->number != at[-1].number + 1) break;
        if (!at->count) continue;
        if (at->type != type || at->stages != stages || array > at->count) break;
        for (; array < at->count && done < count; ++array, ++done) {
            if (!visit(*at, array, done)) return false;
        }
        array = 0;
    }
    return done == count;
}

/// Memory a call needs only while it runs, kept from call to call: an app
/// makes thousands of these calls a frame.
struct DescriptorScratch {
    std::vector<Byte> structures, infos, chained;
};
DescriptorScratch& descriptor_scratch() {
    static thread_local DescriptorScratch scratch;
    return scratch;
}

} // namespace

/// The guest pages a call last read from, translated once: an app fills in the
/// structures of an update and what they point at next to each other, most often
/// on its stack.
class VulkanManager::GuestPages {
public:
    explicit GuestPages(Marshaler& m) : m_marshaler(m) {}
    /// guest_bytes().
    [[nodiscard]] const Byte* read(GuestAddr at, u64 bytes, std::vector<Byte>& copy) {
        if (bytes == 0) return nullptr;
        if (at - m_begin < m_size && bytes <= m_size - (at - m_begin)) return m_host + (at - m_begin);
        constexpr u64 kPage = 0x1000, kMost = 16 * kPage;
        const u64 limit = m_marshaler.cpu_is_64bit() ? std::numeric_limits<u64>::max() : std::numeric_limits<u32>::max();
        if (at != 0 && bytes <= kMost && at < limit - 2 * kMost) {
            const GuestAddr begin = at & ~(kPage - 1), end = (at + bytes + kPage - 1) & ~(kPage - 1);
            if (const Byte* host = m_marshaler.memory().host_ptr(begin, static_cast<usize>(end - begin))) {
                m_begin = begin;
                m_size = end - begin;
                m_host = host;
                return host + (at - begin);
            }
        }
        return guest_bytes(m_marshaler, at, bytes, copy);
    }

private:
    Marshaler& m_marshaler;
    GuestAddr m_begin{0};
    u64 m_size{0};
    const Byte* m_host{nullptr};
};

void VulkanManager::track_submission(const QueueWork& work, bool pending) {
    // A set's memory stays a set's (StableHandleTable), and the recordings are
    // the submission's own.
    for (const auto& recording : work.recordings) {
        for (const auto& use : recording->sets) {
            if (pending) {
                use.set->pending_commands.fetch_add(1, std::memory_order_relaxed);
            } else {
                use.set->pending_commands.fetch_sub(1, std::memory_order_release);
            }
        }
    }
}

namespace {

/// Reads VkDescriptorSetLayoutCreateInfo. Returns false with `unsupported`
/// set for a valid layout this device cannot build.
template <typename SamplerExists>
bool build_layout(Marshaler& m, GuestAddr info, SamplerExists sampler_exists, DescriptorBindings& out, bool& unsupported,
                  u32& flags_out) {
    const bool wide = m.cpu_is_64bit();
    DescriptorInput input{m, info, wide};
    const auto type = input.word(l::DescriptorSetLayoutCreateInfo_sType);
    const auto next = input.pointer(l::DescriptorSetLayoutCreateInfo_pNext);
    const auto flags = input.word(l::DescriptorSetLayoutCreateInfo_flags);
    const auto count = input.word(l::DescriptorSetLayoutCreateInfo_bindingCount);
    const auto bindings = input.pointer(l::DescriptorSetLayoutCreateInfo_pBindings);
    const auto stride = l::DescriptorSetLayoutBinding_size(wide);
    if (!input.ok || type != l::DescriptorSetLayoutCreateInfo_type || !readable_array(m, bindings, count, stride)) {
        return false;
    }
    // VkDescriptorSetLayoutCreateFlagBits: UPDATE_AFTER_BIND_POOL is core 1.2
    // and needs no feature (its VUIDs constrain only binding flags, which are
    // all 0 here). PUSH_DESCRIPTOR (VK_KHR_push_descriptor), HOST_ONLY_POOL
    // (VK_EXT_mutable_descriptor_type) and every other bit belong to
    // extensions this device does not expose: invalid usage
    // (VUID-VkDescriptorSetLayoutCreateInfo-flags-parameter).
    if (flags & ~l::layout_update_after_bind_pool) return false;
    flags_out = flags;
    // Spec "Valid Usage for Structure Pointer Chains": the 1.2 binding-flags
    // structure is read; structures of unexposed extensions
    // (VkMutableDescriptorTypeCreateInfoEXT) are skipped.
    const bool chain_ok = vulkan_chain::walk(m, next, [&](u32 kind, GuestAddr node) {
        if (kind != l::DescriptorSetLayoutBindingFlagsCreateInfo_type) return true;
        DescriptorInput chain{m, node, wide};
        const auto flag_count = chain.word(l::DescriptorSetLayoutBindingFlagsCreateInfo_bindingCount);
        const auto list = chain.pointer(l::DescriptorSetLayoutBindingFlagsCreateInfo_pBindingFlags);
        // VUID-VkDescriptorSetLayoutBindingFlagsCreateInfo-bindingCount-03002.
        if (!chain.ok || (flag_count && flag_count != count) || !readable_array(m, list, flag_count, 4)) return false;
        for (u32 f = 0; f < flag_count; ++f) {
            const auto value = m.memory().read_u32(list + f * 4u);
            // Every VkDescriptorBindingFlagBits bit needs a descriptor-indexing
            // feature this device does not report (VUIDs -03005..-03015).
            if (!value || value.value()) return false;
        }
        return true;
    });
    if (!chain_ok) return false;
    for (u32 i = 0; i < count; ++i) {
        DescriptorInput binding{m, bindings + u64{i} * stride, wide};
        const auto slot = binding.word(l::DescriptorSetLayoutBinding_binding);
        const auto descriptor_type = binding.word(l::DescriptorSetLayoutBinding_descriptorType);
        const auto length = binding.word(l::DescriptorSetLayoutBinding_descriptorCount);
        const auto stages = binding.word(l::DescriptorSetLayoutBinding_stageFlags);
        const auto immutable = binding.pointer(l::DescriptorSetLayoutBinding_pImmutableSamplers);
        // VUID-VkDescriptorSetLayoutCreateInfo-binding-00279: unique bindings.
        if (!binding.ok || out.contains(slot)) return false;
        if (!known_descriptor(descriptor_type)) {
            unsupported = true;
            return false;
        }
        DescriptorBindingLayout layout{descriptor_type, length, stages};
        // VUID-VkDescriptorSetLayoutBinding-descriptorType-00282: immutable
        // samplers only for SAMPLER / COMBINED_IMAGE_SAMPLER.
        if (length && immutable && (descriptor_type == l::descriptor_sampler ||
                                    descriptor_type == l::descriptor_combined_image_sampler)) {
            if (!readable_array(m, immutable, length, sizeof(u64))) return false;
            for (u32 j = 0; j < length; ++j) {
                const auto handle = m.memory().read_u64(immutable + u64{j} * sizeof(u64));
                if (!handle || !sampler_exists(handle.value())) return false;
                layout.immutable_samplers.push_back(handle.value());
            }
        }
        // VUID-VkDescriptorSetLayoutBinding-descriptorType-01510: input
        // attachments are fragment-only.
        if (length && descriptor_type == l::descriptor_input_attachment && (stages & ~l::shader_stage_fragment)) {
            return false;
        }
        out.emplace(slot, std::move(layout));
    }
    // Ids in ascending binding order; descriptors likewise.
    u64 next_slot = 0;
    u32 descriptors = 0;
    for (auto& [slot, layout] : out) {
        const bool combined = layout.type == l::descriptor_combined_image_sampler;
        if (next_slot + u64{layout.count} * (combined ? 2 : 1) > kMaxSetSlots) {
            unsupported = true;
            return false;
        }
        layout.first = static_cast<u32>(next_slot);
        layout.descriptor_first = descriptors;
        if (combined) layout.sampler_first = layout.first + layout.count;
        descriptors += layout.count;
        next_slot += u64{layout.count} * (combined ? 2 : 1);
    }
    return true;
}

/// Everything of a SetLayout that follows from its bindings alone.
void describe_layout(SetLayout& layout) {
    u32 slots = 0;
    for (const auto& [number, binding] : layout.bindings) {
        layout.order.push_back({number, binding.type, binding.count, binding.stages, binding.first, binding.sampler_first,
                                binding.descriptor_first,
                                binding.immutable_samplers.empty() ? nullptr : binding.immutable_samplers.data(), &binding});
        if (number < SetLayout::kMostPlaces) {
            layout.places.resize(number + 1);
            layout.places[number] = static_cast<u32>(layout.order.size());
        }
        layout.descriptor_count += binding.count;
        layout.type_counts[binding.type] += binding.count;
        slots += binding.count * (binding.type == l::descriptor_combined_image_sampler ? 2 : 1);
        if (dynamic_descriptor(binding.type)) layout.dynamic_count += binding.count;
        layout.shader_writes |= binding.type == l::descriptor_storage_buffer ||
                                binding.type == l::descriptor_storage_buffer_dynamic ||
                                binding.type == l::descriptor_storage_image ||
                                binding.type == l::descriptor_storage_texel_buffer;
    }
    layout.buffer_size_slot = slots;
    layout.slot_count = slots + 1;
}

} // namespace

VulkanManager::SharedSetLayout VulkanManager::intern_layout(DescriptorBindings&& bindings) {
    u64 hash = 0xcbf29ce484222325ull;
    const auto mix = [&hash](u64 value) { hash = (hash ^ value) * 0x100000001b3ull; };
    for (const auto& [number, binding] : bindings) {
        mix(number);
        mix(binding.type);
        mix(binding.count);
        mix(binding.stages);
        for (const auto sampler : binding.immutable_samplers) mix(sampler);
    }
    std::lock_guard lock(m_layouts_mutex);
    auto& bucket = m_interned_layouts[hash];
    std::erase_if(bucket, [](const auto& weak) { return weak.expired(); });
    for (const auto& weak : bucket) {
        if (auto shared = weak.lock(); shared && shared->bindings == bindings) return shared;
    }
    auto layout = std::make_unique<SetLayout>();
    layout->bindings = std::move(bindings);
    describe_layout(*layout);
    // Immutable samplers are part of the set from allocation on, and outlive
    // the layout and its sets (vkCreateDescriptorSetLayout).
    for (const auto& [number, binding] : layout->bindings) {
        const u32 first = binding.type == l::descriptor_combined_image_sampler ? binding.sampler_first : binding.first;
        for (u32 e = 0; e < binding.immutable_samplers.size(); ++e) {
            const auto& sampler = m_samplers.at(binding.immutable_samplers[e]);
            layout->immutable_samplers.push_back({first + e, sampler.word, sampler.desc});
        }
    }
    layout->table_slots = static_cast<u32>(
        (layout->bytes() / sizeof(u64) + kTableSlotStep - 1) / kTableSlotStep * kTableSlotStep);
    const u64 shape = u64{layout->table_slots} << 1 | (layout->shader_writes ? 1 : 0);
    layout->shape = m_layout_shapes.try_emplace(shape, static_cast<u32>(m_layout_shapes.size())).first->second;
    {
        std::lock_guard numbers(m_layout_numbers->mutex);
        if (m_layout_numbers->free.empty()) {
            layout->number = m_layout_numbers->next++;
        } else {
            layout->number = m_layout_numbers->free.back();
            m_layout_numbers->free.pop_back();
        }
    }
    const SharedSetLayout shared(layout.release(), [numbers = m_layout_numbers](const SetLayout* last) {
        {
            std::lock_guard give_back(numbers->mutex);
            numbers->free.push_back(last->number);
        }
        delete last;
    });
    bucket.push_back(shared);
    return shared;
}

void VulkanManager::impl_vkCreateDescriptorSetLayout(Marshaler& m) {
    const auto device = m.arg_ptr(0);
    const auto info = m.arg_ptr(1);
    const auto output = m.arg_ptr(3);
    m.set_return(l::validation_failed);
    if (!info || !output) return;
    std::shared_lock lock(m_queue_mutex);
    if (!m_devices.contains(device)) return;
    // pAllocator: host memory is the implementation's own; the callbacks are
    // accepted and not called (spec "Memory Allocation").
    DescriptorBindings bindings;
    bool unsupported = false;
    u32 flags = 0;
    const auto exists = [&](u64 sampler) {
        const auto it = m_samplers.find(sampler);
        return it != m_samplers.end() && it->second.device == device;
    };
    if (!build_layout(m, info, exists, bindings, unsupported, flags)) {
        if (unsupported) {
            descriptor_warning("vkCreateDescriptorSetLayout", "descriptor type or argument-buffer size");
            m.set_return(l::unknown_error);
        }
        return;
    }
    auto* layout = m_descriptor_layouts.take();
    if (layout == nullptr) {
        m.set_return(static_cast<u32>(VK_ERROR_OUT_OF_HOST_MEMORY));
        return;
    }
    layout->device = device;
    layout->layout = intern_layout(std::move(bindings));
    layout->flags = flags;
    if (m.write_u64(output, m_descriptor_layouts.open(*layout)).is_err()) {
        destroy_descriptor_layout(*layout);
        return;
    }
    m.set_return(VK_SUCCESS);
}

void VulkanManager::destroy_descriptor_layout(DescriptorSetLayoutState& layout) {
    m_descriptor_layouts.close(layout);
    layout = {};
    m_layouts_destroyed.fetch_add(1, std::memory_order_relaxed);
    m_descriptor_layouts.put_back(&layout);
}

void VulkanManager::impl_vkGetDescriptorSetLayoutSupport(Marshaler& m) {
    // void vkGetDescriptorSetLayoutSupport(VkDevice, const
    //     VkDescriptorSetLayoutCreateInfo*, VkDescriptorSetLayoutSupport*)
    const auto device = m.arg_ptr(0);
    const auto info = m.arg_ptr(1);
    const auto output = m.arg_ptr(2);
    if (!info || !output) return;
    const bool wide = m.cpu_is_64bit();
    std::shared_lock lock(m_queue_mutex);
    DescriptorBindings bindings;
    bool unsupported = false;
    u32 flags = 0;
    const auto exists = [&](u64 sampler) {
        const auto it = m_samplers.find(sampler);
        return it != m_samplers.end() && it->second.device == device;
    };
    const bool supported = m_devices.contains(device) && build_layout(m, info, exists, bindings, unsupported, flags);
    (void)m.write_u32(output + l::DescriptorSetLayoutSupport_supported(wide), supported ? 1u : 0u);
    // Output chain: VkDescriptorSetVariableDescriptorCountLayoutSupport (core
    // 1.2) reports the largest variable count, 0 when the layout has no
    // VARIABLE_DESCRIPTOR_COUNT binding -- which no layout here can have
    // (descriptorBindingVariableDescriptorCount is not reported). Other
    // structures are skipped.
    const auto chain = m.read_ptr(output + l::DescriptorSetLayoutSupport_pNext(wide));
    if (!chain) return;
    (void)vulkan_chain::walk(m, chain.value(), [&](u32 kind, GuestAddr node) {
        if (kind == l::DescriptorSetVariableDescriptorCountLayoutSupport_type) {
            (void)m.write_u32(
                node + l::DescriptorSetVariableDescriptorCountLayoutSupport_maxVariableDescriptorCount(wide), 0);
        }
        return true;
    });
}

void VulkanManager::impl_vkDestroyDescriptorSetLayout(Marshaler& m) {
    usize index = 1;
    auto* layout = m_descriptor_layouts.find(descriptor_handle(m, index));
    if (layout != nullptr && layout->device == m.arg_ptr(0)) destroy_descriptor_layout(*layout);
}

void VulkanManager::impl_vkCreateDescriptorPool(Marshaler& m) {
    const auto device = m.arg_ptr(0);
    const auto info = m.arg_ptr(1);
    const auto output = m.arg_ptr(3);
    const bool wide = m.cpu_is_64bit();
    m.set_return(l::validation_failed);
    if (!info || !output) return;

    DescriptorInput input{m, info, wide};
    const auto type = input.word(l::DescriptorPoolCreateInfo_sType);
    const auto next = input.pointer(l::DescriptorPoolCreateInfo_pNext);
    const auto flags = input.word(l::DescriptorPoolCreateInfo_flags);
    const auto max_sets = input.word(l::DescriptorPoolCreateInfo_maxSets);
    const auto count = input.word(l::DescriptorPoolCreateInfo_poolSizeCount);
    const auto sizes = input.pointer(l::DescriptorPoolCreateInfo_pPoolSizes);
    const auto stride = l::DescriptorPoolSize_size(wide);
    if (!input.ok || type != l::DescriptorPoolCreateInfo_type || !max_sets ||
        !readable_array(m, sizes, count, stride)) return;
    // VkDescriptorPoolCreateFlagBits: FREE_DESCRIPTOR_SET (1.0) and
    // UPDATE_AFTER_BIND (core 1.2, no feature gate; exclusive only with
    // HOST_ONLY, VUID-VkDescriptorPoolCreateInfo-flags-04607). HOST_ONLY and
    // the NV overallocation bits belong to extensions this device does not
    // expose (VUID-VkDescriptorPoolCreateInfo-flags-parameter).
    if (flags & ~(l::descriptor_pool_free_set | l::descriptor_pool_update_after_bind)) return;
    // Every structure that may extend VkDescriptorPoolCreateInfo
    // (InlineUniformBlock, MutableDescriptorType, DataGraphProcessingEngine)
    // belongs to an unexposed extension: skipped (spec "Valid Usage for
    // Structure Pointer Chains").
    if (!vulkan_chain::walk(m, next, [](u32, GuestAddr) { return true; })) return;
    std::array<u32, kDescriptorTypeCount> capacity{};
    for (u32 i = 0; i < count; ++i) {
        DescriptorInput size{m, sizes + u64{i} * stride, wide};
        const auto descriptor_type = size.word(l::DescriptorPoolSize_type);
        const auto length = size.word(l::DescriptorPoolSize_descriptorCount);
        if (!size.ok || !length || !known_descriptor(descriptor_type)) return;
        auto& total = capacity[descriptor_type];
        if (length > std::numeric_limits<u32>::max() - total) return;
        total += length;
    }
    {
        std::shared_lock lock(m_queue_mutex);
        if (!m_devices.contains(device)) return;
    }
    auto* pool = m_descriptor_pools.take();
    if (pool == nullptr) {
        m.set_return(static_cast<u32>(VK_ERROR_OUT_OF_HOST_MEMORY));
        return;
    }
    pool->device = device;
    pool->flags = flags;
    pool->max_sets = max_sets;
    pool->capacity = pool->remaining = capacity;
    if (m.write_u64(output, m_descriptor_pools.open(*pool)).is_err()) {
        discard_pool(*pool);
        return;
    }
    m.set_return(VK_SUCCESS);
}

void VulkanManager::impl_vkDestroyDescriptorPool(Marshaler& m) {
    usize index = 1;
    auto* pool = m_descriptor_pools.find(descriptor_handle(m, index));
    if (pool == nullptr || pool->device != m.arg_ptr(0)) return;
    // VUID-vkDestroyDescriptorPool-descriptorPool-00303.
    if (std::ranges::any_of(pool->live, [](const auto* set) { return set->in_use(); })) return;
    discard_pool(*pool);
}

void VulkanManager::discard_pool(DescriptorPoolState& pool) {
    m_descriptor_pools.close(pool);
    for (auto* set : pool.live) {
        m_descriptor_sets.close(*set);
        discard_set(pool, *set);
    }
    hand_on_spares(pool);
    release_size_slices(pool);
    pool = {};
    m_descriptor_pools.put_back(&pool);
}

void VulkanManager::impl_vkResetDescriptorPool(Marshaler& m) {
    usize index = 1;
    const u64 handle = descriptor_handle(m, index);
    m.set_return(l::validation_failed);
    if (m.arg32(index)) return;
    auto* pool = m_descriptor_pools.find(handle);
    if (pool == nullptr || pool->device != m.arg_ptr(0)) return;
    // VUID-vkResetDescriptorPool-descriptorPool-00313. The first look at each
    // set since the frame that used it: they come from memory, several at once.
    const auto& live = pool->live;
    for (usize i = 0; i < live.size(); ++i) {
        constexpr usize kAhead = 8;
        if (i + kAhead < live.size()) __builtin_prefetch(live[i + kAhead], 1);
        if (live[i]->in_use()) return;
        if (live[i]->names_textures) __builtin_prefetch(live[i]->table.get(), 1);
    }
    // The last is the next one taken: the app allocates them again in the
    // order it did, which is the order they lie in memory.
    for (auto* set : std::views::reverse(pool->live)) shelve_set(*pool, *set);
    pool->live.clear();
    hand_on_spares(*pool);
    pool->remaining = pool->capacity;
    forget_layouts(*pool);
    m.set_return(VK_SUCCESS);
}

void VulkanManager::clear_descriptor(DescriptorSetState& set, const DescriptorBindingLayout& binding, u32 element) {
    auto* table = set.table.get();
    if (!table) return;
    // An immutable sampler stays in its slot; everything else is emptied.
    const bool immutable = !binding.immutable_samplers.empty();
    if (binding.type != l::descriptor_sampler || !immutable) table->clear_slot(binding.first + element);
    if (binding.type == l::descriptor_combined_image_sampler && !immutable) {
        table->clear_slot(binding.sampler_first + element);
    }
    if (buffer_descriptor(binding.type)) set.size_entries[binding.first + element] = 0;
}

namespace {

/// A stencil view's component mapping for the backend. Its stencil-plane view
/// holds the value in GREEN (0, S, 0, 1), as DXGI's X24_TYPELESS_G8_UINT does;
/// in Vulkan it is the RED component, with 0, 0, 1 for the others (spec,
/// "Conversion to RGBA").
u16 stencil_component_mapping(u16 mapping) {
    u16 out = 1u << 12;
    for (u32 i = 0; i < 4; ++i) {
        u32 source = mapping ? (mapping >> (3 * i)) & 7u : i;
        if (source == 0) source = 1;       // red: the stencil value
        else if (source == 1) source = 0;  // green: zero
        out = static_cast<u16>(out | (source << (3 * i)));
    }
    return out;
}

} // namespace

std::optional<::vitreo::graphics::BackendTextureViewDesc> VulkanManager::shader_view_desc(const ImageViewState& view,
                                                                                         const ImageState& image) {
    ::vitreo::graphics::BackendTextureViewDesc desc{};
    using Dimension = ::vitreo::graphics::BackendTextureViewDimension;
    const bool multisample = image.samples > 1;
    switch (view.view_type) {
    case l::image_view_type_1d:
    case l::image_view_type_2d:
        desc.dimension = multisample ? Dimension::Texture2DMS : Dimension::Texture2D;
        break;
    case l::image_view_type_1d_array:
    case l::image_view_type_2d_array:
        desc.dimension = multisample ? Dimension::Texture2DMSArray : Dimension::Texture2DArray;
        break;
    case l::image_view_type_cube:
        desc.dimension = Dimension::TextureCube;
        break;
    case l::image_view_type_cube_array:
        desc.dimension = Dimension::TextureCubeArray;
        break;
    default:
        return std::nullopt;
    }
    // A depth/stencil image read through its stencil aspect samples the
    // stencil plane (Metal X32_Stencil8 view of Depth32Float_Stencil8).
    ::vitreo::graphics::PixelFormat format = view.pixel_format;
    desc.component_mapping = view.component_mapping;
    if (view.aspect == l::aspect_stencil && image.format && vf::has_depth(*image.format)) {
        format = ::vitreo::graphics::PixelFormat::X32_Stencil8;
        desc.component_mapping = stencil_component_mapping(view.component_mapping);
    }
    desc.pixel_format = format == image.pixel_format ? ::vitreo::graphics::PixelFormat::Unknown : format;
    desc.most_detailed_mip = view.base_mip;
    desc.mip_levels = view.mip_count;
    desc.first_array_slice = view.base_layer;
    desc.array_size = view.layer_count;
    return desc;
}

::vitreo::graphics::BackendTexture3D* VulkanManager::shader_volume(const ImageViewState& view,
                                                                   const ImageState& image) {
    auto* const volume = image.texture3d.get();
    const bool whole = view.base_mip == 0 && view.mip_count == image.mip_levels &&
                       view.pixel_format == image.pixel_format && !view.component_mapping;
    if (volume == nullptr || whole) return volume;
    return volume->view(view.pixel_format, view.base_mip, view.mip_count, view.component_mapping);
}

bool VulkanManager::encode_descriptor(DescriptorSetState& set, const DescriptorBindingLayout& binding, u32 element,
                                      const Descriptor& value) {
    auto* table = set.table.get();
    if (!table) return false;
    const u32 slot = binding.first + element;
    const auto put_sampler = [&](u32 at, u64 handle) {
        const auto sampler = m_samplers.find(handle);
        return sampler != m_samplers.end() && table->set_sampler(at, sampler->second.desc);
    };
    if (buffer_descriptor(binding.type)) {
        const auto buffer = m_buffers.find(value.buffer);
        if (buffer == m_buffers.end()) return false;
        const auto memory = m_allocations.find(buffer->second.bound_memory);
        if (memory == m_allocations.end() || !memory->second.heap) return false;
        if (!table->set_buffer(slot, memory->second.heap->buffer(), buffer->second.bound_offset + value.offset)) {
            return false;
        }
        set.size_entries[slot] = static_cast<u32>(value.range);
        return true;
    }
    if (texel_descriptor(binding.type)) {
        const auto view = m_buffer_views.find(value.buffer_view);
        return view != m_buffer_views.end() && has_buffer(view->second) &&
               table->set_texture_buffer(slot, view->second.view.get());
    }
    if (binding.type == l::descriptor_sampler) {
        // An immutable sampler was written at allocation and stays.
        if (!binding.immutable_samplers.empty()) return true;
        return put_sampler(slot, value.sampler);
    }
    // Image descriptors (and the image half of a combined image sampler).
    const auto view_it = m_image_views.find(value.image_view);
    if (view_it == m_image_views.end()) return false;
    const auto& view = view_it->second;
    const auto image_it = m_images.find(view.image);
    if (image_it == m_images.end()) return false;
    const auto& image = image_it->second;
    set.linear_shadow |= image.linear_shadow;
    set.names_textures = true;
    bool ok = false;
    if (image.image_type == l::image_type_3d) {
        auto* const target = shader_volume(view, image);
        ok = target && table->set_texture_3d(slot, target);
    } else {
        if (!image.texture) return false;
        if (view.prepared && view.prepared_from == image.texture.get() &&
            view.prepared_storage == image.texture->storage_generation() &&
            table->set_prepared_texture(slot, image.texture.get(), view.prepared)) {
            ok = true;
        } else {
            const auto desc = shader_view_desc(view, image);
            ok = desc && table->set_texture(slot, image.texture.get(), *desc);
        }
    }
    if (!ok) return false;
    if (binding.type == l::descriptor_combined_image_sampler) {
        const u32 at = binding.sampler_first + element;
        if (!binding.immutable_samplers.empty()) return true;
        return put_sampler(at, value.sampler);
    }
    return true;
}

namespace {
/// VK_ERROR_OUT_OF_POOL_MEMORY is a result the app acts on, but an app that
/// did not expect it is hard to find: the first of each kind is named.
void report_pool_full(u32 kind, u32 needed, u32 left, u32 capacity) {
    static std::atomic<u32> reported{0};
    if (reported.fetch_or(1u << kind) & (1u << kind)) return;
    if (kind == VulkanManager::kDescriptorTypeCount) {
        std::fprintf(stderr, "[vulkan] vkAllocateDescriptorSets OUT_OF_POOL_MEMORY: maxSets=%u left=%u request=%u\n",
                     capacity, left, needed);
    } else {
        std::fprintf(stderr,
                     "[vulkan] vkAllocateDescriptorSets OUT_OF_POOL_MEMORY: type=%u need=%u remaining=%u "
                     "capacity=%u\n",
                     kind, needed, left, capacity);
    }
}
}  // namespace

void VulkanManager::impl_vkAllocateDescriptorSets(Marshaler& m) {
    const auto device = m.arg_ptr(0);
    const auto info = m.arg_ptr(1);
    const auto output = m.arg_ptr(2);
    m.set_return(l::validation_failed);
    if (!info || !output) return;
    m.set_return(m.cpu_is_64bit() ? allocate_descriptor_sets<true>(m, device, info, output)
                                  : allocate_descriptor_sets<false>(m, device, info, output));
}

template <bool Wide>
u32 VulkanManager::allocate_descriptor_sets(Marshaler& m, u64 device, GuestAddr info, GuestAddr output) {
    auto& scratch = descriptor_scratch();
    GuestPages pages(m);
    const Byte* const members = pages.read(
        info, l::DescriptorSetAllocateInfo_pSetLayouts(Wide) + (Wide ? 8 : 4), scratch.structures);
    if (members == nullptr) return l::validation_failed;
    const DescriptorRecord<Wide> input{members};
    const u32 type = input.word(l::DescriptorSetAllocateInfo_sType);
    const auto next = input.pointer(l::DescriptorSetAllocateInfo_pNext);
    auto* const pool = m_descriptor_pools.find(input.handle(l::DescriptorSetAllocateInfo_descriptorPool));
    const u32 count = input.word(l::DescriptorSetAllocateInfo_descriptorSetCount);
    const Byte* const layouts = pages.read(input.pointer(l::DescriptorSetAllocateInfo_pSetLayouts),
                                           u64{count} * sizeof(u64), scratch.infos);
    if (type != l::DescriptorSetAllocateInfo_type || layouts == nullptr || pool == nullptr ||
        pool->device != device || !m_backend) return l::validation_failed;
    // VkDescriptorSetVariableDescriptorCountAllocateInfo (core 1.2): its counts
    // apply only to a layout's VARIABLE_DESCRIPTOR_COUNT binding, which no
    // layout here has (binding flags are 0), so each is ignored (spec
    // "Allocation of Descriptor Sets"); only
    // VUID-VkDescriptorSetVariableDescriptorCountAllocateInfo-descriptorSetCount-03045
    // is checked. Other structures are skipped.
    if (next && !vulkan_chain::walk(m, next, [&](u32 kind, GuestAddr node) {
            if (kind != l::DescriptorSetVariableDescriptorCountAllocateInfo_type) return true;
            const auto sets = m.memory().read_u32(
                node + l::DescriptorSetVariableDescriptorCountAllocateInfo_descriptorSetCount(Wide));
            return sets && (sets.value() == 0 || sets.value() == count);
        })) return l::validation_failed;

    // Most calls want one set, or a few.
    constexpr u32 kFew = 16;
    std::array<DescriptorSetState*, kFew> few_sets;
    std::array<u64, kFew> few_handles;
    DescriptorSetState** sets = few_sets.data();
    u64* handles = few_handles.data();
    if (count > kFew) {
        static thread_local std::vector<DescriptorSetState*> many_sets;
        static thread_local std::vector<u64> many_handles;
        many_sets.resize(count);
        many_handles.resize(count);
        sets = many_sets.data();
        handles = many_handles.data();
    }
    u32 taken = 0;
    // "If the creation of any of those descriptor sets fails, then the
    // implementation must ... set all entries of the pDescriptorSets array to
    // VK_NULL_HANDLE and return the error."
    const auto fail = [&](u32 result) {
        for (u32 i = 0; i < taken; ++i) shelve_set(*pool, *sets[i]);
        std::fill_n(handles, count, 0);
        const auto wrote = m.memory().write_bytes(output, reinterpret_cast<const Byte*>(handles),
                                                  usize{count} * sizeof(u64));
        return wrote.is_ok() ? result : u32{l::validation_failed};
    };
    // Spec vkAllocateDescriptorSets: exceeding maxSets or any type's
    // summed descriptorCount returns VK_ERROR_OUT_OF_POOL_MEMORY.
    const u32 room = pool->max_sets - static_cast<u32>(pool->live.size());
    if (count > room) {
        report_pool_full(kDescriptorTypeCount, count, room, pool->max_sets);
        return fail(l::descriptor_out_of_pool_memory);
    }
    auto remaining = pool->remaining;
    for (u32 i = 0; i < count; ++i) {
        u64 handle = 0;
        std::memcpy(&handle, layouts + usize{i} * sizeof(u64), sizeof(handle));
        const auto* const layout = m_descriptor_layouts.find(handle);
        // VUID-VkDescriptorSetAllocateInfo-pSetLayouts-03044.
        if (layout == nullptr || layout->device != device ||
            ((layout->flags & l::layout_update_after_bind_pool) &&
             !(pool->flags & l::descriptor_pool_update_after_bind))) return fail(l::validation_failed);
        const auto& needed = layout->layout->type_counts;
        u32 lacking = 0;
        for (u32 t = 0; t < kDescriptorTypeCount; ++t) lacking |= needed[t] > remaining[t] ? 1 : 0;
        if (lacking != 0) {
            u32 t = 0;
            while (needed[t] <= remaining[t]) ++t;
            report_pool_full(t, needed[t], remaining[t], pool->capacity[t]);
            return fail(l::descriptor_out_of_pool_memory);
        }
        for (u32 t = 0; t < kDescriptorTypeCount; ++t) remaining[t] -= needed[t];
        auto* const set = take_set(*pool, layout->layout);
        if (set == nullptr) return fail(l::out_of_device_memory);
        sets[taken++] = set;
    }
    for (u32 i = 0; i < count; ++i) handles[i] = m_descriptor_sets.open(*sets[i]);
    const auto wrote = count == 1 ? m.memory().write_u64(output, handles[0])
                                  : m.memory().write_bytes(output, reinterpret_cast<const Byte*>(handles),
                                                           usize{count} * sizeof(u64));
    if (wrote.is_err()) return fail(l::validation_failed);
    for (u32 i = 0; i < count; ++i) {
        sets[i]->live_index = static_cast<u32>(pool->live.size());
        pool->live.push_back(sets[i]);
    }
    pool->remaining = remaining;
    return VK_SUCCESS;
}

VulkanManager::DescriptorSetState* VulkanManager::take_set(DescriptorPoolState& pool, const SharedSetLayout& shared) {
    const SetLayout& layout = *shared;
    if (layout.number >= pool.layouts.size()) pool.layouts.resize(layout.number + 1);
    if (auto& held = pool.layouts[layout.number]; held == nullptr) held = shared;
    if (layout.shape >= pool.spares.size()) pool.spares.resize(layout.shape + 1);
    auto& shelf = pool.spares[layout.shape];
    if (shelf.empty()) {
        std::lock_guard spares(m_spare_sets_mutex);
        if (layout.shape < m_spare_sets.size()) {
            auto& shared_shelf = m_spare_sets[layout.shape];
            const usize batch = std::min(shared_shelf.size(), kSpareSetBatch);
            shelf.assign(shared_shelf.end() - static_cast<std::ptrdiff_t>(batch), shared_shelf.end());
            shared_shelf.resize(shared_shelf.size() - batch);
            m_spare_set_count -= batch;
            pool.spare_count += batch;
        }
    }
    DescriptorSetState* set = nullptr;
    if (!shelf.empty()) {
        set = shelf.back();
        shelf.pop_back();
        --pool.spare_count;
        // The next one, too, was last used a few frames ago: its memory is on its
        // way here by the time it is taken, and where that of the one after is.
        if (!shelf.empty()) {
            const auto* const next = reinterpret_cast<const Byte*>(shelf.back()->words);
            for (u64 at = 0; at < std::min<u64>(layout.bytes(), 1024); at += 128) __builtin_prefetch(next + at, 1);
            if (shelf.size() > 1) __builtin_prefetch(shelf[shelf.size() - 2], 1);
        }
        __builtin_prefetch(set->table.get());  // a draw is next
        set->pool = &pool;
        set->device = pool.device;
    } else {
        set = build_set(pool, layout);
        if (set == nullptr) return nullptr;
    }
    set->layout = &layout;
    if (!empty_set(*set, layout)) {
        shelve_set(pool, *set);
        return nullptr;
    }
    return set;
}

bool VulkanManager::empty_set(DescriptorSetState& set, const SetLayout& layout) {
    set.generation = 1;
    set.linear_shadow = false;
    const u32 used = layout.buffer_size_slot;
    if (set.words != nullptr) {
        // Where the sizes and the descriptors start is the layout's to say.
        auto* const memory = reinterpret_cast<Byte*>(set.words);
        set.size_entries = reinterpret_cast<u32*>(memory + layout.sizes_offset());
        set.descriptors = DescriptorList(reinterpret_cast<Descriptor*>(memory + layout.descriptors_offset()));
        std::memset(memory, 0, layout.sizes_offset() + u64{layout.slot_count} * sizeof(u32));
        set.words[used] = set.address + layout.sizes_offset();
    } else {
        auto& own = *set.apart;
        if (own.descriptors.size() < layout.descriptor_count) own.descriptors.resize(layout.descriptor_count);
        set.descriptors = DescriptorList(own.descriptors.data());
        if (!set.table->set_buffer(used, own.sizes.block->buffer(), own.sizes.offset)) return false;
        std::memset(set.size_entries, 0, u64{layout.slot_count} * sizeof(u32));
    }
    for (const auto& sampler : layout.immutable_samplers) {
        if (set.words != nullptr && sampler.word) {
            set.words[sampler.slot] = sampler.word;  // never a texture's slot
        } else if (!set.table->set_sampler(sampler.slot, sampler.desc)) {
            return false;
        }
    }
    return true;
}

VulkanManager::DescriptorSetState* VulkanManager::build_set(DescriptorPoolState& pool, const SetLayout& layout) {
    auto* const set = m_descriptor_sets.take();
    if (set == nullptr) return nullptr;
    set->pool = &pool;
    set->device = pool.device;
    // A set holding storage descriptors is written through by shaders:
    // its resources are declared written wherever it is bound.
    ::vitreo::graphics::BackendDescriptorTableDesc desc{layout.table_slots,
                                                        ::vitreo::graphics::BackendDescriptorClass::Buffer};
    desc.shader_writes = layout.shader_writes;
    desc.held_by_frontend = true;
    set->table = m_backend->create_descriptor_table(desc);
    if (!set->table || !set->table->valid()) {
        discard_set(pool, *set);
        return nullptr;
    }
    set->address = set->table->words_address();
    set->words = set->address != 0 ? set->table->words() : nullptr;
    if (set->words != nullptr) return set;
    set->apart = std::make_unique<DescriptorSetState::Apart>();
    set->apart->slot_count = layout.table_slots;
    set->apart->sizes = take_size_slice(pool, layout.table_slots);
    set->size_entries = set->apart->sizes.host();
    if (!set->size_entries) {
        discard_set(pool, *set);
        return nullptr;
    }
    return set;
}

void VulkanManager::shelve_set(DescriptorPoolState& pool, DescriptorSetState& set) {
    StableHandleTable<DescriptorSetState>::close(set);
    if (set.names_textures || set.words == nullptr) set.table->recycle(set.layout->buffer_size_slot + 1);
    set.names_textures = false;
    pool.spares[set.layout->shape].push_back(&set);
    ++pool.spare_count;
    set.layout = nullptr;
}

void VulkanManager::hand_on_spares(DescriptorPoolState& pool) {
    if (pool.spare_count == 0) return;
    {
        std::lock_guard spares(m_spare_sets_mutex);
        if (m_spare_sets.size() < pool.spares.size()) m_spare_sets.resize(pool.spares.size());
        for (usize shape = 0; shape < pool.spares.size(); ++shape) {
            auto& own = pool.spares[shape];
            const usize taken = std::min(own.size(), kSpareSets - m_spare_set_count);
            // The end of `own` is what is taken next.
            const auto first = own.end() - static_cast<std::ptrdiff_t>(taken);
            m_spare_sets[shape].insert(m_spare_sets[shape].end(), first, own.end());
            own.erase(first, own.end());
            m_spare_set_count += taken;
            pool.spare_count -= taken;
        }
    }
    for (auto& own : pool.spares) {
        for (auto* set : own) discard_set(pool, *set);
        pool.spare_count -= own.size();
        own.clear();
    }
}

void VulkanManager::discard_set(DescriptorPoolState& pool, DescriptorSetState& set) {
    if (set.apart && set.apart->sizes.block) {
        pool.spare_sizes[size_slice_bytes(set.apart->slot_count)].push_back(std::move(set.apart->sizes));
    }
    set.apart.reset();
    set.size_entries = nullptr;
    set.words = nullptr;
    set.address = 0;
    set.table.reset();
    set.descriptors = {};
    set.names_textures = false;
    set.layout = nullptr;
    set.pool = nullptr;
    m_descriptor_sets.put_back(&set);
}

void VulkanManager::forget_layouts(DescriptorPoolState& pool) {
    const u64 destroyed = m_layouts_destroyed.load(std::memory_order_relaxed);
    if (!pool.live.empty() || pool.layouts_seen == destroyed) return;
    pool.layouts_seen = destroyed;
    pool.layouts.clear();
}

VulkanManager::SizeSlice VulkanManager::take_size_slice(DescriptorPoolState& pool, u32 slot_count) {
    const u64 bytes = size_slice_bytes(slot_count);
    auto& own = pool.spare_sizes[bytes];
    if (own.empty()) {
        std::lock_guard spares(m_spare_heaps_mutex);
        auto& spare = m_spare_size_slices[bytes];
        if (spare.empty()) {
            ::vitreo::graphics::BackendHeapDesc desc{};
            desc.size = std::max(bytes, kSizeBlockBytes);
            desc.cpu_visible = desc.buffers_only = desc.gpu_read_only = desc.always_resident = true;
            std::shared_ptr<::vitreo::graphics::BackendHeap> block = m_backend->create_heap(desc);
            if (!block || !block->host_pointer() || !block->buffer()) return {};
            // Handed out from the back: lowest offset first.
            for (u64 at = desc.size / bytes; at-- > 0;) spare.push_back({block, at * bytes});
        }
        const auto batch = static_cast<std::ptrdiff_t>(std::min(spare.size(), kSizeSliceBatch));
        own.assign(std::make_move_iterator(spare.end() - batch), std::make_move_iterator(spare.end()));
        spare.erase(spare.end() - batch, spare.end());
    }
    SizeSlice slice = std::move(own.back());
    own.pop_back();
    return slice;
}

void VulkanManager::release_size_slices(DescriptorPoolState& pool) {
    std::lock_guard spares(m_spare_heaps_mutex);
    for (auto& [bytes, own] : pool.spare_sizes) {
        auto& spare = m_spare_size_slices[bytes];
        const usize room = kSpareSizeSlicesPerSize - std::min(spare.size(), kSpareSizeSlicesPerSize);
        const auto kept = static_cast<std::ptrdiff_t>(std::min(own.size(), room));
        spare.insert(spare.end(), std::make_move_iterator(own.begin()), std::make_move_iterator(own.begin() + kept));
    }
    pool.spare_sizes.clear();
}

const void* VulkanManager::descriptor_size_heap_for_test(u64 set) {
    const auto* found = m_descriptor_sets.find(set);
    return found == nullptr ? nullptr : found->size_entries;
}

const ::vitreo::graphics::BackendDescriptorTable* VulkanManager::descriptor_table_for_test(u64 set) {
    const auto* found = m_descriptor_sets.find(set);
    return found == nullptr ? nullptr : found->table.get();
}

void VulkanManager::impl_vkFreeDescriptorSets(Marshaler& m) {
    usize index = 1;
    const u64 pool_handle = descriptor_handle(m, index);
    const u32 count = m.arg32(index++);
    const auto handles = m.arg_ptr(index);
    m.set_return(l::validation_failed);
    const Byte* const list = guest_bytes(m, handles, u64{count} * sizeof(u64), descriptor_scratch().structures);
    if (count && list == nullptr) return;
    auto* const pool = m_descriptor_pools.find(pool_handle);
    if (pool == nullptr || pool->device != m.arg_ptr(0) || !(pool->flags & l::descriptor_pool_free_set)) return;
    static thread_local std::vector<DescriptorSetState*> sets;
    sets.clear();
    bool valid = true;
    for (u32 i = 0; i < count && valid; ++i) {
        u64 handle = 0;
        std::memcpy(&handle, list + usize{i} * sizeof(u64), sizeof(handle));
        if (!handle) continue;
        auto* const set = m_descriptor_sets.find(handle);
        // VUID-vkFreeDescriptorSets-pDescriptorSets-00309/-00310, -parent; and
        // each set only once.
        valid = set != nullptr && set->pool == pool && !set->in_use() && !set->being_freed;
        if (!valid) break;
        set->being_freed = true;
        sets.push_back(set);
    }
    for (auto* set : sets) set->being_freed = false;
    if (!valid) return;
    for (auto* set : sets) {
        for (u32 t = 0; t < kDescriptorTypeCount; ++t) pool->remaining[t] += set->layout->type_counts[t];
        auto* const last = pool->live.back();
        pool->live[set->live_index] = last;
        last->live_index = set->live_index;
        pool->live.pop_back();
        shelve_set(*pool, *set);
    }
    if (pool->spare_count > 8 * kSpareSetBatch) hand_on_spares(*pool);
    forget_layouts(*pool);
    m.set_return(VK_SUCCESS);
}

void VulkanManager::set_backend(::vitreo::graphics::GraphicsBackendDevice& backend) noexcept {
    m_backend = &backend;
    const u64 limit = std::min<u64>(backend.max_buffer_length(), std::numeric_limits<u32>::max());
    m_storage_descriptor_range = std::max(kMaxStorageDescriptorRange, limit);
}

// =============================================================================
// What updates need of an object (ShaderResource)
// =============================================================================

namespace {
constexpr u32 type_bit(u32 type) { return 1u << type; }
}  // namespace

void VulkanManager::describe_buffer(const BufferState& buffer) {
    auto& record = *buffer.record;
    record.word = buffer.address;
    record.extent = buffer.size;
    record.types |= kBoundBuffer;
    record.heap = buffer.heap->buffer;
    record.heap_offset = buffer.bound_offset;
    if (buffer.usage & l::buffer_vertex_usage) record.types |= kVertexBuffer;
    if (buffer.usage & l::buffer_index_usage) record.types |= kIndexBuffer;
    if (buffer.usage & l::buffer_uniform_usage) {
        record.types |= type_bit(l::descriptor_uniform_buffer) | type_bit(l::descriptor_uniform_buffer_dynamic);
    }
    if (buffer.usage & l::buffer_storage_usage) {
        record.types |= type_bit(l::descriptor_storage_buffer) | type_bit(l::descriptor_storage_buffer_dynamic);
    }
}

std::optional<u64> VulkanManager::buffer_size(u64 handle) const {
    const auto* const record = m_shader_resources.find(handle);
    if (record != nullptr && (record->types & kBoundBuffer)) [[likely]] return record->extent;
    // Unbound, or its memory was freed.
    const auto buffer = m_buffers.find(handle);
    return buffer == m_buffers.end() ? std::nullopt : std::optional(buffer->second.size);
}

namespace {
constexpr bool overlap(u64 a_begin, u64 a_end, u64 b_begin, u64 b_end) {
    return a_begin < b_end && b_begin < a_end;
}
}  // namespace

void VulkanManager::mark_shader_visible(ShaderResource& record) const {
    std::lock_guard lock(m_bound_buffers_lock);
    for (const auto& results : m_result_buffers) {
        if (overlap(record.word, record.word + record.extent, results->begin, results->end)) results->reachable.set();
    }
    // Last: who finds it set need not look.
    record.shader_visible.set();
}

void VulkanManager::note_bound_image(MemoryAllocation& memory, u64 begin, u64 end) {
    std::lock_guard lock(m_bound_buffers_lock);
    memory.has_images = true;
    if (m_result_buffers.empty()) return;
    const u64 base = memory.heap->buffer() ? memory.heap->buffer()->device_address() : 0;
    for (const auto& results : m_result_buffers) {
        if (overlap(base + begin, base + end, results->begin, results->end)) results->reachable.set();
    }
}

std::shared_ptr<const VulkanManager::ResultBuffer> VulkanManager::result_buffer(MemoryAllocation& memory,
                                                                                BufferState& buffer) {
    const u64 handle = buffer.record.handle();
    std::lock_guard lock(m_bound_buffers_lock);
    if (const auto known = std::ranges::find(m_result_buffers, handle, &ResultBuffer::buffer);
        known != m_result_buffers.end()) return *known;
    // One whose buffer is gone and that no copy names is of no more use.
    std::erase_if(m_result_buffers, [this](const std::shared_ptr<ResultBuffer>& results) {
        return results.use_count() == 1 && m_shader_resources.find(results->buffer) == nullptr;
    });
    auto results = std::make_shared<ResultBuffer>();
    results->buffer = handle;
    results->begin = buffer.address;
    results->end = buffer.address + buffer.size;
    // Without an address nothing says what shares its bytes.
    if (buffer.address == 0 || memory.has_images) results->reachable.set();
    buffer.may_hold_results.set();
    for (const u64 other : memory.buffers) {
        const auto* const record = m_shader_resources.find(other);
        if (record == nullptr || !overlap(record->word, record->word + record->extent, results->begin, results->end)) {
            continue;
        }
        if (record->shader_visible.is_set()) results->reachable.set();
        if (const auto alias = m_buffers.find(other); alias != m_buffers.end()) alias->second.may_hold_results.set();
    }
    m_result_buffers.push_back(results);
    return results;
}

void VulkanManager::note_bound_buffer(MemoryAllocation& memory, BufferState& buffer) {
    std::lock_guard lock(m_bound_buffers_lock);
    for (const auto& results : m_result_buffers) {
        if (overlap(buffer.address, buffer.address + buffer.size, results->begin, results->end)) {
            buffer.may_hold_results.set();
        }
    }
    // Memory can outlive any number of buffers.
    auto& buffers = memory.buffers;
    if (buffers.size() == buffers.capacity()) {
        std::erase_if(buffers, [this](u64 handle) { return m_shader_resources.find(handle) == nullptr; });
    }
    buffers.push_back(buffer.record.handle());
}

void VulkanManager::close_bound_buffers(const MemoryAllocation& memory) {
    for (const u64 handle : memory.buffers) {
        if (auto* const record = m_shader_resources.find(handle)) ShaderResources::close(*record);
    }
}

void VulkanManager::describe_view(const ImageViewState& view, const ImageState& image) {
    // A set with an image that has a linear shadow says so
    // (DescriptorSetState::linear_shadow): encode_descriptor's.
    if (image.linear_shadow) return;
    constexpr u32 attachment = l::image_color_attachment | l::image_depth_attachment | l::image_input_attachment;
    const bool named = !image.bound_memory || image.linear_tiling || ((image.usage | image.stencil_usage) & attachment);
    auto& record = *view.record;
    if (image.image_type == l::image_type_3d) {
        // A 2D view of it is no descriptor.
        if (named || view.view_type != l::image_view_type_3d) return;
        const auto* const volume = shader_volume(view, image);
        record.word = volume == nullptr ? 0 : volume->gpu_resource_id();
    } else {
        record.word = view.prepared ? view.prepared.gpu_resource_id : 0;
    }
    if (record.word == 0) return;
    if (named) {
        record.texture = view.prepared_from;
        record.view = view.prepared.texture;
        record.extent = view.prepared_storage;
    }
    // validate_descriptor's rules.
    if (std::popcount(view.aspect) == 1) {
        if (view.usage & l::image_sampled) {
            record.types |= type_bit(l::descriptor_sampled_image) | type_bit(l::descriptor_combined_image_sampler);
        }
        if (view.usage & l::image_storage) record.types |= type_bit(l::descriptor_storage_image);
    }
    if (view.usage & l::image_input_attachment) record.types |= type_bit(l::descriptor_input_attachment);
}

void VulkanManager::erase_images(std::span<const u64> handles) {
    for (const u64 handle : handles) {
        const auto image = m_images.find(handle);
        if (image == m_images.end()) continue;
        for (const u64 name : image->second.views) {
            if (const auto view = m_image_views.find(name); view != m_image_views.end()) view->second.record.close();
        }
        m_images.erase(handle);
    }
}

bool VulkanManager::has_buffer(const BufferViewState& view) const {
    const auto buffer = m_buffers.find(view.buffer);
    return buffer != m_buffers.end() && m_allocations.contains(buffer->second.bound_memory);
}

bool VulkanManager::validate_descriptor(u64 device, u32 type, DescriptorInfo& value) {
    if (buffer_descriptor(type)) {
        const bool uniform = uniform_descriptor(type);
        const auto usage = uniform ? l::buffer_uniform_usage : l::buffer_storage_usage;
        const auto limit = uniform ? kMaxUniformDescriptorRange : storage_descriptor_range();
        const auto resource = m_buffers.find(value.buffer);
        if (resource == m_buffers.end() || resource->second.device != device || !resource->second.bound ||
            !m_allocations.contains(resource->second.bound_memory) || !(resource->second.usage & usage) ||
            value.offset >= resource->second.size || value.offset % kDescriptorBufferOffsetAlignment) return false;
        const auto available = resource->second.size - value.offset;
        value.whole_size = value.range == std::numeric_limits<u64>::max();
        if (value.whole_size) value.range = available;
        // VUID-VkDescriptorBufferInfo-range-00341/00342, maxUniform/StorageBufferRange.
        if (!value.range || value.range > available || value.range > limit) return false;
        note_shader_visible(*resource->second.record);
        return true;
    }
    if (texel_descriptor(type)) {
        const auto view = m_buffer_views.find(value.buffer_view);
        if (view == m_buffer_views.end() || view->second.device != device || !has_buffer(view->second)) return false;
        const auto needed = type == l::descriptor_uniform_texel_buffer ? l::buffer_uniform_texel_usage
                                                                         : l::buffer_storage_texel_usage;
        return (m_buffers.find(view->second.buffer)->second.usage & needed) != 0;
    }
    if (type == l::descriptor_sampler) {
        const auto sampler = m_samplers.find(value.sampler);
        return sampler != m_samplers.end() && sampler->second.device == device;
    }
    const auto view = m_image_views.find(value.image_view);
    if (view == m_image_views.end() || view->second.device != device) return false;
    // VUID-VkWriteDescriptorSet-descriptorType-00337/00339/00338.
    const u32 usage = view->second.usage;
    if (type == l::descriptor_storage_image) {
        if (!(usage & l::image_storage) || value.image_layout != l::layout_general) return false;
    } else if (type == l::descriptor_input_attachment) {
        if (!(usage & l::image_input_attachment) || !readable_layout(value.image_layout)) return false;
    } else if (!(usage & l::image_sampled) || !readable_layout(value.image_layout)) {
        return false;
    }
    // A 2D or 2D_ARRAY view of a 3D image (VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT,
    // for attachments) is no descriptor: image2DViewOf3D and
    // sampler2DViewOf3D (VK_EXT_image_2d_view_of_3d) are not exposed
    // (VUID-VkDescriptorImageInfo-descriptorType-06713/06714, -imageView-07795/07796).
    if (const auto image = m_images.find(view->second.image);
        image == m_images.end() ||
        (image->second.image_type == l::image_type_3d && view->second.view_type != l::image_view_type_3d)) {
        return false;
    }
    // A sampled depth/stencil view names one aspect
    // (VUID-VkDescriptorImageInfo-imageView-01976).
    if (type != l::descriptor_input_attachment && std::popcount(view->second.aspect) != 1) return false;
    return true;
}

/// What a write of one does, by VkDescriptorType.
enum class VulkanManager::DescriptorKind : u8 { Buffer, Texels, Sampler, Image, ImageAndSampler };

enum class VulkanManager::WriteResult : u8 {
    Written,
    Refused,  ///< The layout has no such descriptors.
    Unknown,  ///< One is invalid, or needs validate_descriptor and encode_descriptor.
};

/// Writes descriptors of one kind from the records of what they name
/// (ShaderResource): without a search, and without the lock unless a texture is
/// named to draws. An engine makes thousands of updates a frame of one
/// descriptor each, so that one goes from the info to the set in registers.
template <bool Wide, VulkanManager::DescriptorKind Kind>
class VulkanManager::DescriptorWriter {
public:
    DescriptorWriter(const VulkanManager& vulkan, DescriptorSetState& set, const DescriptorWrite& write,
                     std::shared_lock<StripedRwLock>& lock)
        : m_vulkan(vulkan), m_set(set), m_write(write), m_lock(lock) {}

    /// The write, whose binding has its type. Nothing is written unless all is.
    [[nodiscard]] WriteResult run() const {
        const auto& binding = *m_write.binding;
        if (m_write.count != 1 || m_write.array >= binding.count) return several(m_vulkan, m_set, m_write, m_lock);
        Resolved one;
        if (!resolve(binding, m_write.array, m_write.infos, one)) return WriteResult::Unknown;
        store(binding, m_write.array, one);
        ++m_set.generation;
        return WriteResult::Written;
    }

private:
    static constexpr bool kHasImage = Kind == DescriptorKind::Image || Kind == DescriptorKind::ImageAndSampler;
    static constexpr bool kHasSampler = Kind == DescriptorKind::Sampler || Kind == DescriptorKind::ImageAndSampler;

    /// What one descriptor puts in its set.
    struct Resolved {
        Descriptor value;
        /// For the binding's own slot; 0 for one that keeps its immutable sampler.
        u64 word;
        /// For a combined image sampler's sampler slot; 0 as above.
        u64 sampler_word;
        /// The view, when the table must hold its texture.
        const ShaderResource* texture;
    };

    [[nodiscard]] ShaderResource* usable(u64 handle, u32 as) const {
        auto* const found = m_vulkan.m_shader_resources.find(handle);
        return found != nullptr && found->device == m_set.device && (found->types & type_bit(as)) ? found : nullptr;
    }

    /// Sets every member of `out` that store() reads.
    [[nodiscard, gnu::always_inline]] bool resolve(const SetLayout::Binding& at, u32 element, const Byte* info,
                                                   Resolved& out) const {
        const DescriptorRecord<Wide> in{info};
        const u32 type = m_write.type;
        out.value.range = 0;
        out.value.written = true;
        out.value.whole_size = false;
        if constexpr (Kind == DescriptorKind::Buffer) {
            out.value.buffer = in.handle(l::DescriptorBufferInfo_buffer);
            const u64 offset = in.handle(l::DescriptorBufferInfo_offset), asked = in.handle(l::DescriptorBufferInfo_range);
            auto* const buffer = usable(out.value.buffer, type);
            if (buffer == nullptr || offset >= buffer->extent || offset % kDescriptorBufferOffsetAlignment) return false;
            const u64 available = buffer->extent - offset;
            const bool whole = asked == std::numeric_limits<u64>::max();
            const u64 range = whole ? available : asked;
            // VUID-VkDescriptorBufferInfo-range-00341/00342, maxUniform/StorageBufferRange.
            if (!range || range > available ||
                range > (uniform_descriptor(type) ? kMaxUniformDescriptorRange : m_vulkan.storage_descriptor_range())) {
                return false;
            }
            m_vulkan.note_shader_visible(*buffer);
            out.value.offset = offset;
            out.value.range = static_cast<u32>(range);
            out.value.whole_size = whole;
            out.word = buffer->word + offset;
        }
        if constexpr (Kind == DescriptorKind::Texels) {
            out.value.buffer_view = in.template at<u64>(0);
            out.value.offset = 0;
            const auto* const view = usable(out.value.buffer_view, type);
            // The view may outlive its buffer and that its memory, which close
            // the buffer's record.
            if (view == nullptr || m_vulkan.m_shader_resources.find(view->extent) == nullptr) return false;
            out.word = view->word;
        }
        if constexpr (kHasImage) {
            out.value.image_view = in.handle(l::DescriptorImageInfo_imageView);
            const u32 image_layout = in.word(l::DescriptorImageInfo_imageLayout);
            const auto* const view = usable(out.value.image_view, type);
            if (view == nullptr) return false;
            // VUID-VkWriteDescriptorSet-descriptorType-04149..04152.
            if (type == l::descriptor_storage_image ? image_layout != l::layout_general : !readable_layout(image_layout)) {
                return false;
            }
            out.word = view->word;
            out.texture = nullptr;
            if (view->texture != nullptr) {
                if (!m_lock.owns_lock()) {
                    m_lock.lock();
                    if (view->handle() != out.value.image_view) return false;
                }
                if (view->texture->storage_generation() != view->extent) return false;
                out.texture = view;
            }
        } else {
            if constexpr (Kind == DescriptorKind::Sampler) out.value.image_view = 0;
        }
        if constexpr (kHasSampler) {
            u64& word = Kind == DescriptorKind::Sampler ? out.word : out.sampler_word;
            if (at.immutable_samplers != nullptr) {
                // It was written at allocation and stays; the one named is ignored.
                word = 0;
                out.value.sampler = at.immutable_samplers[element];
                return true;
            }
            if (info == nullptr) return false;  // written past a binding of immutable ones
            out.value.sampler = in.handle(l::DescriptorImageInfo_sampler);
            const auto* const sampler = usable(out.value.sampler, l::descriptor_sampler);
            if (sampler == nullptr) return false;
            word = sampler->word;
        } else if constexpr (kHasImage) {
            out.value.sampler = 0;
        }
        return true;
    }

    [[gnu::always_inline]] void store(const SetLayout::Binding& at, u32 element, const Resolved& in) const {
        const u32 slot = at.first + element;
        m_set.descriptors.put(at.descriptor_first + element, in.value);
        if constexpr (kHasImage) {
            if (in.texture != nullptr) {
                // Replaces what the slot named. It has the slot, and the view is valid.
                m_set.names_textures = true;
                (void)m_set.table->set_prepared_texture(slot, in.texture->texture, {in.texture->view, in.word});
            } else {
                if (m_set.names_textures) m_set.table->clear_slot(slot);
                m_set.words[slot] = in.word;
            }
            if constexpr (kHasSampler) {
                if (in.sampler_word != 0) m_set.words[at.sampler_first + element] = in.sampler_word;
            }
        } else {
            if (!kHasSampler || in.word != 0) m_set.words[slot] = in.word;
            if constexpr (Kind == DescriptorKind::Buffer) m_set.size_entries[slot] = in.value.range;
        }
    }

    /// Apart, and static, so that the way of one descriptor needs no memory of
    /// its own.
    [[nodiscard, gnu::noinline]] static WriteResult several(const VulkanManager& vulkan, DescriptorSetState& set,
                                                            const DescriptorWrite& write,
                                                            std::shared_lock<StripedRwLock>& lock) {
        const DescriptorWriter writer(vulkan, set, write, lock);
        // Not cleared first: resolve() sets what store() reads.
        constexpr u32 kFew = 16;
        alignas(Resolved) Byte few[kFew * sizeof(Resolved)];
        auto* known = reinterpret_cast<Resolved*>(few);
        if (write.count > kFew) {
            static thread_local std::vector<Resolved> many;
            if (many.size() < write.count) many.resize(write.count);
            known = many.data();
        }
        bool found = true;
        if (!for_descriptors(*set.layout, write.binding, write.array, write.count,
                             [&](const auto& at, u32 element, u32 j) {
                                 return found = writer.resolve(at, element, write.infos + j * write.stride, known[j]);
                             })) return found ? WriteResult::Refused : WriteResult::Unknown;
        (void)for_descriptors(*set.layout, write.binding, write.array, write.count,
                              [&](const auto& at, u32 element, u32 j) {
                                  writer.store(at, element, known[j]);
                                  return true;
                              });
        ++set.generation;
        return WriteResult::Written;
    }

    const VulkanManager& m_vulkan;
    DescriptorSetState& m_set;
    const DescriptorWrite& m_write;
    std::shared_lock<StripedRwLock>& m_lock;
};

template <bool Wide>
bool VulkanManager::write_descriptors(DescriptorSetState& set, const DescriptorWrite& write,
                                      std::shared_lock<StripedRwLock>& lock) {
    // A submitted set may not be written (VUID-vkUpdateDescriptorSets-None-03047).
    if (set.in_use() || write.binding == nullptr || write.binding->type != write.type) return false;
    if (set.words != nullptr) {
        auto result = WriteResult::Unknown;
        const auto run = [&]<DescriptorKind Kind>() { result = DescriptorWriter<Wide, Kind>(*this, set, write, lock).run(); };
        switch (write.type) {
        case l::descriptor_sampler:
            run.template operator()<DescriptorKind::Sampler>();
            break;
        case l::descriptor_combined_image_sampler:
            run.template operator()<DescriptorKind::ImageAndSampler>();
            break;
        case l::descriptor_sampled_image:
        case l::descriptor_storage_image:
        case l::descriptor_input_attachment:
            run.template operator()<DescriptorKind::Image>();
            break;
        case l::descriptor_uniform_texel_buffer:
        case l::descriptor_storage_texel_buffer:
            run.template operator()<DescriptorKind::Texels>();
            break;
        default:
            run.template operator()<DescriptorKind::Buffer>();
            break;
        }
        if (result != WriteResult::Unknown) return result == WriteResult::Written;
    }
    if (!lock.owns_lock()) lock.lock();
    return encode_descriptors<Wide>(set, write);
}

template <bool Wide>
bool VulkanManager::encode_descriptors(DescriptorSetState& set, const DescriptorWrite& write) {
    const SetLayout& layout = *set.layout;
    const u32 type = write.type;
    std::vector<Descriptor> values(write.count);
    if (!for_descriptors(layout, write.binding, write.array, write.count, [&](const auto& at, u32 element, u32 j) {
            DescriptorInfo value;
            if (write.infos != nullptr) value = read_descriptor<Wide>(type, write.infos + j * write.stride);
            const bool immutable = at.immutable_samplers != nullptr;
            if (immutable) value.sampler = at.immutable_samplers[element];
            if (type != l::descriptor_sampler || !immutable) {
                if (!validate_descriptor(set.device, type, value)) return false;
                if (type == l::descriptor_combined_image_sampler && !immutable) {
                    const auto sampler = m_samplers.find(value.sampler);
                    if (sampler == m_samplers.end() || sampler->second.device != set.device) return false;
                }
            }
            values[j] = stored_descriptor(type, value);
            return true;
        })) return false;
    const bool encoded = for_descriptors(layout, write.binding, write.array, write.count,
                                         [&](const auto& at, u32 element, u32 j) {
        set.descriptors.put(at.descriptor_first + element, values[j]);
        return encode_descriptor(set, *at.layout, element, values[j]);
    });
    ++set.generation;
    return encoded;
}

bool VulkanManager::copy_descriptors(DescriptorSetState& set, u32 binding, u32 array, u32 type,
                                     std::span<const Descriptor> values) {
    const SetLayout& layout = *set.layout;
    const auto* const first = layout.find(binding);
    const auto count = static_cast<u32>(values.size());
    if (set.in_use() || first == nullptr || first->type != type ||
        !for_descriptors(layout, first, array, count, [](const auto&, u32, u32) { return true; })) return false;
    (void)for_descriptors(layout, first, array, count, [&](const auto& at, u32 element, u32 j) {
        Descriptor stored = values[j];
        // VkCopyDescriptorSet copies the source descriptors as they are: a
        // written one was validated when it was written, and an unwritten one
        // stays unwritten. Neither is validated again.
        const bool immutable = at.immutable_samplers != nullptr;
        if (immutable) stored.sampler = at.immutable_samplers[element];
        if (type == l::descriptor_sampler && immutable) stored.written = true;
        // A resource it names may have been destroyed since, which makes the
        // copy undefined to use, not the copy invalid: nothing to encode.
        if (stored.written && !encode_descriptor(set, *at.layout, element, stored)) stored.written = false;
        if (!stored.written) clear_descriptor(set, *at.layout, element);
        set.descriptors.put(at.descriptor_first + element, stored);
        return true;
    });
    ++set.generation;
    return true;
}

void VulkanManager::impl_vkUpdateDescriptorSets(Marshaler& m) {
    const auto device = m.arg_ptr(0);
    const u32 write_count = m.arg32(1);
    const u32 copy_count = m.arg32(3);
    const bool wide = m.cpu_is_64bit();
    auto& scratch = descriptor_scratch();
    GuestPages pages(m);
    const Byte* const writes = pages.read(m.arg_ptr(2), u64{write_count} * l::WriteDescriptorSet_size(wide),
                                          scratch.structures);
    std::vector<Byte> copied;
    const Byte* const copies = copy_count == 0 ? nullptr
                                               : guest_bytes(m, m.arg_ptr(4),
                                                             u64{copy_count} * l::CopyDescriptorSet_size(wide), copied);
    if ((write_count && !writes) || (copy_count && !copies)) return;

    // The sets are the app's to synchronize; the lock is for the buffers, views
    // and samplers they name, where their records are not enough.
    std::shared_lock lock(m_queue_mutex.objects, std::defer_lock);
    // Writes are applied in order, then copies (Vulkan spec).
    if (wide) apply_descriptor_writes<true>(m, device, writes, write_count, pages, lock);
    else apply_descriptor_writes<false>(m, device, writes, write_count, pages, lock);
    if (copy_count == 0) return;
    if (!lock.owns_lock()) lock.lock();
    if (wide) apply_descriptor_copies<true>(m, device, copies, copy_count);
    else apply_descriptor_copies<false>(m, device, copies, copy_count);
}

template <bool Wide>
void VulkanManager::apply_descriptor_writes(Marshaler& m, u64 device, const Byte* writes, u32 count,
                                            GuestPages& pages, std::shared_lock<StripedRwLock>& lock) {
    auto& scratch = descriptor_scratch();
    // An update most often writes one set.
    u64 last_handle = 0;
    DescriptorSetState* last = nullptr;
    for (u32 i = 0; i < count; ++i) {
        const DescriptorRecord<Wide> write{writes + usize{i} * l::WriteDescriptorSet_size(Wide)};
        const u32 type = write.word(l::WriteDescriptorSet_descriptorType);
        const u32 descriptors = write.word(l::WriteDescriptorSet_descriptorCount);
        const auto next = write.pointer(l::WriteDescriptorSet_pNext);
        const u64 handle = write.handle(l::WriteDescriptorSet_dstSet);
        // An invalid write is invalid usage: it is refused alone, and every
        // valid write and copy of the call is still applied.
        if (write.word(l::WriteDescriptorSet_sType) != l::WriteDescriptorSet_type || !descriptors ||
            !known_descriptor(type)) continue;
        // Every structure that may extend VkWriteDescriptorSet (inline
        // uniform block, acceleration structures, tensors) belongs to an
        // unexposed extension: skipped (spec "Valid Usage for Structure
        // Pointer Chains").
        if (next && !vulkan_chain::walk(m, next, [](u32, GuestAddr) { return true; })) continue;
        if (handle != last_handle) {
            last_handle = handle;
            last = m_descriptor_sets.find(handle);
        }
        if (last == nullptr || last->device != device) continue;
        const auto* const binding = last->layout->find(write.word(l::WriteDescriptorSet_dstBinding));
        // An immutable-sampler SAMPLER binding reads no info at all. Of the
        // others, the type says which array it reads.
        const Byte* infos = nullptr;
        usize stride = 0;
        const bool reads = type != l::descriptor_sampler || binding == nullptr ||
                           binding->immutable_samplers == nullptr;
        // A write longer than the set is refused before its array is looked at.
        bool valid = descriptors <= last->layout->descriptor_count;
        if (valid && reads) {
            const auto [member, size] = kWriteInfos<Wide>[type];
            const GuestAddr array = write.template at<std::conditional_t<Wide, u64, u32>>(member);
            stride = size;
            infos = pages.read(array, u64{descriptors} * stride, scratch.infos);
            valid = infos != nullptr;
        }
        valid = valid && write_descriptors<Wide>(*last, {binding, write.word(l::WriteDescriptorSet_dstArrayElement),
                                                         descriptors, type, infos, stride}, lock);
        if (!valid) descriptor_refusal("vkUpdateDescriptorSets", "an invalid VkWriteDescriptorSet");
    }
}

template <bool Wide>
void VulkanManager::apply_descriptor_copies(Marshaler& m, u64 device, const Byte* copies, u32 count) {
    std::vector<Descriptor> values;
    for (u32 i = 0; i < count; ++i) {
        const DescriptorRecord<Wide> copy{copies + usize{i} * l::CopyDescriptorSet_size(Wide)};
        const auto next = copy.pointer(l::CopyDescriptorSet_pNext);
        const u32 descriptors = copy.word(l::CopyDescriptorSet_descriptorCount);
        if (copy.word(l::CopyDescriptorSet_sType) != l::CopyDescriptorSet_type || !descriptors) continue;
        // VkCopyDescriptorSet has no extending structures in this API version.
        if (next && !vulkan_chain::walk(m, next, [](u32, GuestAddr) { return true; })) continue;
        const auto* const source = m_descriptor_sets.find(copy.handle(l::CopyDescriptorSet_srcSet));
        if (source == nullptr || source->device != device || descriptors > source->layout->descriptor_count) continue;
        const auto* const from = source->layout->find(copy.word(l::CopyDescriptorSet_srcBinding));
        if (from == nullptr) continue;
        // Gather the source descriptors across consecutive bindings.
        values.clear();
        if (!for_descriptors(*source->layout, from, copy.word(l::CopyDescriptorSet_srcArrayElement), descriptors,
                             [&](const auto& at, u32 element, u32) {
                                 values.push_back(source->descriptors[at.descriptor_first + element]);
                                 return true;
                             })) continue;
        auto* const target = m_descriptor_sets.find(copy.handle(l::CopyDescriptorSet_dstSet));
        if (target == nullptr || target->device != device ||
            !copy_descriptors(*target, copy.word(l::CopyDescriptorSet_dstBinding),
                              copy.word(l::CopyDescriptorSet_dstArrayElement), from->type, values)) {
            descriptor_refusal("vkUpdateDescriptorSets", "an invalid VkCopyDescriptorSet");
        }
    }
}

// =============================================================================
// Descriptor update templates
// =============================================================================

void VulkanManager::impl_vkCreateDescriptorUpdateTemplate(Marshaler& m) {
    const auto device = m.arg_ptr(0);
    const auto info = m.arg_ptr(1);
    const auto output = m.arg_ptr(3);
    const bool wide = m.cpu_is_64bit();
    m.set_return(l::validation_failed);
    if (!info || !output) return;
    DescriptorInput input{m, info, wide};
    const auto type = input.word(l::DescriptorUpdateTemplateCreateInfo_sType);
    const auto next = input.pointer(l::DescriptorUpdateTemplateCreateInfo_pNext);
    const auto flags = input.word(l::DescriptorUpdateTemplateCreateInfo_flags);
    const auto count = input.word(l::DescriptorUpdateTemplateCreateInfo_descriptorUpdateEntryCount);
    const auto entries = input.pointer(l::DescriptorUpdateTemplateCreateInfo_pDescriptorUpdateEntries);
    const auto template_type = input.word(l::DescriptorUpdateTemplateCreateInfo_templateType);
    const auto layout = input.handle(l::DescriptorUpdateTemplateCreateInfo_descriptorSetLayout);
    const auto stride = l::DescriptorUpdateTemplateEntry_size(wide);
    if (!input.ok || type != l::DescriptorUpdateTemplateCreateInfo_type || flags || !count ||
        !readable_array(m, entries, count, stride)) return;
    // No structure extends VkDescriptorUpdateTemplateCreateInfo here: skipped.
    if (!vulkan_chain::walk(m, next, [](u32, GuestAddr) { return true; })) return;
    if (template_type != l::template_type_descriptor_set) {
        // Push-descriptor templates need VK_KHR_push_descriptor (not exposed).
        descriptor_warning("vkCreateDescriptorUpdateTemplate", "template type or pAllocator");
        m.set_return(l::unknown_error);
        return;
    }
    const auto* const set_layout = m_descriptor_layouts.find(layout);
    if (set_layout == nullptr || set_layout->device != device) return;
    std::vector<UpdateTemplateEntry> resolved;
    usize begin = std::numeric_limits<usize>::max(), end = 0;
    for (u32 i = 0; i < count; ++i) {
        const GuestAddr at = entries + u64{i} * stride;
        UpdateTemplateEntry entry{};
        const auto binding = m.memory().read_u32(at + l::DescriptorUpdateTemplateEntry_dstBinding(wide)).value_or(~0u);
        entry.array_element = m.memory().read_u32(at + l::DescriptorUpdateTemplateEntry_dstArrayElement(wide)).value_or(0);
        entry.count = m.memory().read_u32(at + l::DescriptorUpdateTemplateEntry_descriptorCount(wide)).value_or(0);
        entry.type = m.memory().read_u32(at + l::DescriptorUpdateTemplateEntry_descriptorType(wide)).value_or(~0u);
        const auto offset = m.read_ptr(at + l::DescriptorUpdateTemplateEntry_offset(wide));
        const auto entry_stride = m.read_ptr(at + l::DescriptorUpdateTemplateEntry_stride(wide));
        if (!offset || !entry_stride) return;
        entry.offset = static_cast<usize>(offset.value());
        entry.stride = static_cast<usize>(entry_stride.value());
        entry.binding = set_layout->layout->find(binding);
        if (entry.binding == nullptr || entry.binding->type != entry.type ||
            entry.count > set_layout->layout->descriptor_count) return;
        if (!entry.count) continue;
        resolved.push_back(entry);
        // An immutable-sampler SAMPLER binding reads no info at all.
        if (entry.type == l::descriptor_sampler && entry.binding->immutable_samplers != nullptr) continue;
        usize span = 0, last = 0;
        if (__builtin_mul_overflow(entry.stride, usize{entry.count - 1}, &span) ||
            __builtin_add_overflow(span, entry.offset, &span) ||
            __builtin_add_overflow(span, descriptor_info_size(entry.type, wide), &last)) return;
        begin = std::min(begin, entry.offset);
        end = std::max(end, last);
    }
    auto* const state = m_update_templates.take();
    if (state == nullptr) {
        m.set_return(static_cast<u32>(VK_ERROR_OUT_OF_HOST_MEMORY));
        return;
    }
    state->device = device;
    state->layout = set_layout->layout;
    state->entries = std::move(resolved);
    state->data_begin = std::min(begin, end);
    state->data_end = end;
    if (m.write_u64(output, m_update_templates.open(*state)).is_err()) {
        destroy_update_template(*state);
        return;
    }
    m.set_return(VK_SUCCESS);
}

void VulkanManager::destroy_update_template(UpdateTemplateState& state) {
    m_update_templates.close(state);
    state = {};
    m_update_templates.put_back(&state);
}

void VulkanManager::impl_vkDestroyDescriptorUpdateTemplate(Marshaler& m) {
    usize index = 1;
    auto* const state = m_update_templates.find(descriptor_handle(m, index));
    if (state != nullptr && state->device == m.arg_ptr(0)) destroy_update_template(*state);
}

void VulkanManager::impl_vkUpdateDescriptorSetWithTemplate(Marshaler& m) {
    // void vkUpdateDescriptorSetWithTemplate(VkDevice, VkDescriptorSet,
    //     VkDescriptorUpdateTemplate, const void* pData)
    usize index = 1;
    auto* const set = m_descriptor_sets.find(descriptor_handle(m, index));
    const auto* const update = m_update_templates.find(descriptor_handle(m, index));
    const GuestAddr data = m.arg_ptr(index);
    if (update == nullptr || set == nullptr || !data || update->device != m.arg_ptr(0) ||
        set->device != m.arg_ptr(0)) return;
    if (m.cpu_is_64bit()) apply_update_template<true>(m, *set, *update, data);
    else apply_update_template<false>(m, *set, *update, data);
}

template <bool Wide>
void VulkanManager::apply_update_template(Marshaler& m, DescriptorSetState& set, const UpdateTemplateState& update,
                                          GuestAddr data) {
    // Everything the entries read, with one translation; entry by entry when
    // that is not one mapping (they may lie far apart).
    const u64 bytes = update.data_end - update.data_begin;
    const Byte* const whole = bytes == 0 ? nullptr : m.memory().host_ptr(data + update.data_begin, bytes);
    auto& scratch = descriptor_scratch();
    std::shared_lock lock(m_queue_mutex.objects, std::defer_lock);  // the buffers, views and samplers
    for (const auto& entry : update.entries) {
        // VUID-vkUpdateDescriptorSetWithTemplate-descriptorSet-parent and the
        // template's layout: the set was allocated with a layout defined
        // identically. Another set's binding is looked up.
        const auto* const binding = set.layout == update.layout.get() ? entry.binding
                                                                      : set.layout->find(entry.binding->number);
        DescriptorWrite write{binding, entry.array_element, entry.count, entry.type, nullptr, 0};
        if (entry.type == l::descriptor_sampler && binding != nullptr && binding->immutable_samplers != nullptr) {
            // It reads no info at all.
        } else if (whole != nullptr) {
            write.infos = whole + (entry.offset - update.data_begin);
            write.stride = entry.stride;
        } else {
            // One after the other. An unreadable info names nothing, which no
            // write accepts.
            write.stride = descriptor_info_size(entry.type, Wide);
            scratch.infos.assign(usize{entry.count} * write.stride, Byte{});
            for (u32 j = 0; j < entry.count; ++j) {
                const Byte* const info = guest_bytes(m, data + entry.offset + usize{j} * entry.stride, write.stride,
                                                     scratch.chained);
                if (info != nullptr) std::memcpy(scratch.infos.data() + j * write.stride, info, write.stride);
            }
            write.infos = scratch.infos.data();
        }
        const bool written = write_descriptors<Wide>(set, write, lock);
        // An invalid entry is refused alone; the other entries still apply.
        if (!written) descriptor_refusal("vkUpdateDescriptorSetWithTemplate", "an invalid descriptor");
    }
}

// =============================================================================
// Buffer views
// =============================================================================

void VulkanManager::impl_vkCreateBufferView(Marshaler& m) {
    const auto device = m.arg_ptr(0);
    const auto info = m.arg_ptr(1);
    const auto output = m.arg_ptr(3);
    const bool wide = m.cpu_is_64bit();
    m.set_return(l::validation_failed);
    if (!info || !output) return;
    (void)m.write_u64(output, 0);
    DescriptorInput input{m, info, wide};
    const auto type = input.word(l::BufferViewCreateInfo_sType);
    const auto next = input.pointer(l::BufferViewCreateInfo_pNext);
    const auto flags = input.word(l::BufferViewCreateInfo_flags);
    const auto buffer = input.handle(l::BufferViewCreateInfo_buffer);
    const auto format = input.word(l::BufferViewCreateInfo_format);
    const auto offset = input.handle(l::BufferViewCreateInfo_offset);
    auto range = input.handle(l::BufferViewCreateInfo_range);
    if (!input.ok || type != l::BufferViewCreateInfo_type || flags) return;
    // VUID-VkBufferViewCreateInfo-pNext-pNext lists only extension structures
    // (VkBufferUsageFlags2CreateInfoKHR, VkExportMetalObjectCreateInfoEXT);
    // none is exposed here, so each is skipped.
    if (!vulkan_chain::walk(m, next, [](u32, GuestAddr) { return true; })) return;
    // pAllocator: host memory is the implementation's own; the callbacks are
    // accepted and not called (spec "Memory Allocation").
    std::shared_lock lock(m_queue_mutex);
    const auto resource = m_buffers.find(buffer);
    const auto* f = vf::find(format);
    if (!m_devices.contains(device) || resource == m_buffers.end() || resource->second.device != device ||
        !resource->second.bound || !f || !m_backend) return;
    const auto& state = resource->second;
    // VUID-VkBufferViewCreateInfo-*: usage and format features agree, the
    // offset is minTexelBufferOffsetAlignment-aligned, the range fits.
    const bool uniform = state.usage & l::buffer_uniform_texel_usage;
    const bool storage = state.usage & l::buffer_storage_texel_usage;
    if ((!uniform && !storage) || (uniform && !(f->buffer & l::ff_uniform_texel)) ||
        (storage && !(f->buffer & l::ff_storage_texel))) {
        m.set_return(static_cast<u32>(VK_ERROR_FORMAT_NOT_SUPPORTED));
        return;
    }
    if (offset >= state.size || offset % kTexelBufferOffsetAlignment) return;
    if (range == std::numeric_limits<u64>::max()) range = (state.size - offset) / f->block_bytes * f->block_bytes;
    if (!range || range % f->block_bytes || range > state.size - offset ||
        range / f->block_bytes > kMaxTexelBufferElements) return;
    const auto memory = m_allocations.find(state.bound_memory);
    if (memory == m_allocations.end() || !memory->second.heap) return;
    const u64 base = state.bound_offset + offset;
    if (base % f->block_bytes) return;
    BufferViewState view{device, buffer, format, offset, range, nullptr};
    std::unique_ptr<::vitreo::graphics::BackendTextureBuffer> created = m_backend->create_texture_buffer(
        *memory->second.heap->buffer(), f->pixel, base / f->block_bytes,
        static_cast<unsigned>(range / f->block_bytes), storage);
    if (!created || !created->valid() || created->element_bias() != 0) {
        m.set_return(l::out_of_device_memory);
        return;
    }
    note_shader_visible(*state.record);
    view.view = std::move(created);
    view.record = {m_shader_resources, device};
    const u64 handle = view.record.handle();
    if (handle == 0) {
        m.set_return(static_cast<u32>(VK_ERROR_OUT_OF_HOST_MEMORY));
        return;
    }
    // Its texture lies in its buffer, which orders and keeps what reads it: a
    // slot has the word, and names nothing to draws.
    view.record->word = view.view->gpu_resource_id();
    if (view.record->word != 0) {
        view.record->extent = buffer;
        if (uniform) view.record->types |= type_bit(l::descriptor_uniform_texel_buffer);
        if (storage) view.record->types |= type_bit(l::descriptor_storage_texel_buffer);
    }
    if (m.write_u64(output, handle).is_err()) return;
    m_buffer_views.add(handle, std::move(view));
    m.set_return(VK_SUCCESS);
}

void VulkanManager::impl_vkDestroyBufferView(Marshaler& m) {
    usize index = 1;
    const u64 handle = descriptor_handle(m, index);
    std::shared_lock lock(m_queue_mutex);
    const auto it = m_buffer_views.find(handle);
    if (it != m_buffer_views.end() && it->second.device == m.arg_ptr(0)) m_buffer_views.bury(handle);
}

} // namespace vitreo::winapi::vulkan
