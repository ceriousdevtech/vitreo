// SPDX-License-Identifier: LGPL-2.1-only
#include "winapi/graphics/vulkan/vulkan.hpp"
#include "winapi/graphics/vulkan/refusal_log.hpp"
#include "winapi/graphics/vulkan/vulkan_switches.hpp"
#include "winapi/graphics/vulkan/chain.hpp"

#include "core/memory/guest_memory.hpp"
#include "graphics/contracts/backend_command_stream.hpp"
#include "graphics/contracts/backend_device.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/graphics/vulkan/formats.hpp"
#include "winapi/graphics/vulkan/guest_records.hpp"
#include "winapi/graphics/vulkan/handle_args.hpp"
#include "winapi/graphics/vulkan/instance_layout.hpp"
#include "winapi/graphics/vulkan/warn_once.hpp"
#include "winapi/graphics/vulkan/layer_layout.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <set>
#include <shared_mutex>
#include <span>
#include <string>

/// @file sync.cpp
/// @brief Pipeline barriers, events and queries.
///
/// Contract: Vulkan spec "Synchronization and Cache Control" (vkCmdPipelineBarrier,
/// VkMemoryBarrier / VkBufferMemoryBarrier / VkImageMemoryBarrier valid usage,
/// "Image Layout Transitions", "Queue Family Ownership Transfer"), "Events"
/// (vkCreateEvent .. vkCmdWaitEvents) and "Queries" (occlusion and timestamp
/// query pools, vkCmdBeginQuery / vkCmdEndQuery / vkCmdWriteTimestamp /
/// vkCmdResetQueryPool / vkResetQueryPool, vkGetQueryPoolResults and
/// vkCmdCopyQueryPoolResults; pipeline-statistics pools, whose counting is
/// statistics.cpp).
///
/// Device memory has no hazard tracking of its own (BackendHeapDesc::
/// stage_ordering): a barrier orders the GPU stages it names
/// (GraphicsBackendDevice::stage_barrier), records image layouts (tracked per
/// layer and mip) and an attachment barrier that ends render-target merging. Device-side event operations and
/// query results take effect, in recorded order, when the queue worker
/// retires the submission (CommandBufferState_::completion_ops). Occlusion queries count through the
/// backend's sample counter (BackendRenderPassDesc::occlusion_counter) and
/// timestamps through GraphicsBackendDevice::record_timestamp (nanoseconds:
/// timestampPeriod 1). vkCmdCopyQueryPoolResults writes the results when the
/// submission retires (queue.cpp); a later command of the same submission
/// that reads the destination sees the values from before it.

namespace vitreo::winapi::inline vulkan {
namespace {
namespace l = vulkan_instance_layout;
namespace vf = vulkan_formats;
using vulkan_args::guest_bytes;
using vulkan_args::GuestRecord;
using vulkan_args::read_handle64;

using vulkan_diag::warn_once;

/// Core VkPipelineStageFlagBits (1.0). The tessellation and geometry stages
/// are accepted whether or not the device enabled their features (VUID-...-
/// 04091/04092 make naming a disabled one invalid usage, which drivers do
/// not reject and desktop engines rely on in "all graphics stages" masks):
/// without the feature no pipeline contains them, so their part of a
/// synchronization scope is empty.
constexpr u32 kAllStages = (l::stage_all << 1) - 1;
constexpr u32 kSupportedStages = kAllStages;
/// Core VkAccessFlagBits (1.0).
constexpr u32 kAllAccess = (l::access_memory_write << 1) - 1;

bool known_layout(u32 layout, bool separate_depth_stencil, bool swapchain) {
    switch (layout) {
    case l::layout_undefined: case l::layout_general: case l::layout_color_attachment:
    case l::layout_depth_attachment: case l::layout_depth_read_only: case l::layout_shader_read:
    case l::layout_transfer_src: case l::layout_transfer_dst: case l::layout_preinitialized:
    case l::layout_depth_ro_stencil_att: case l::layout_depth_att_stencil_ro:
        return true;
    case l::layout_depth_only_attachment: case l::layout_depth_only_read: case l::layout_stencil_attachment:
    case l::layout_stencil_read:
        return separate_depth_stencil;
    case l::layout_present:
        return swapchain;
    default:
        return false;
    }
}

/// VUID-VkImageMemoryBarrier-oldLayout-01208..01213 (and the depth/stencil
/// layouts of maintenance2 and separateDepthStencilLayouts): the image has
/// the usage the layout is for.
bool layout_usage_ok(u32 layout, u32 usage) {
    switch (layout) {
    case l::layout_color_attachment:
        return usage & l::image_color_attachment;
    case l::layout_depth_attachment: case l::layout_depth_read_only: case l::layout_depth_ro_stencil_att:
    case l::layout_depth_att_stencil_ro: case l::layout_depth_only_attachment: case l::layout_depth_only_read:
    case l::layout_stencil_attachment: case l::layout_stencil_read:
        return usage & l::image_depth_attachment;
    case l::layout_shader_read:
        return usage & (l::image_sampled | l::image_input_attachment);
    case l::layout_transfer_src:
        return usage & l::image_transfer_src;
    case l::layout_transfer_dst:
        return usage & l::image_transfer_dst;
    default:
        return true;
    }
}

/// the rule a refused barrier broke, by source line (once
/// per line), since the refusal otherwise surfaces only as the command
/// buffer's VK_ERROR_UNKNOWN at vkEndCommandBuffer.
bool barrier_refused(int line) {
    {
        static std::mutex mutex;
        static std::set<int> reported;
        std::lock_guard lock(mutex);
        if (reported.insert(line).second) {
            std::fprintf(stderr, "[vulkan] barrier refused by sync.cpp:%d\n", line);
        }
    }
    return false;
}

} // namespace

u32 VulkanManager::backend_stages(u32 stages, bool source) {
    // Spec "Pipeline Stages" / "Synchronization Scopes": a first scope also
    // covers the logically earlier stages, a second scope the later ones.
    // TOP_OF_PIPE is no stage in a first scope and every stage in a second;
    // BOTTOM_OF_PIPE the reverse. HOST names no GPU work: its order is the
    // submission's and the fence's.
    using Backend = ::vitreo::graphics::GraphicsBackendDevice;
    constexpr u32 kFragmentSide = l::stage_fragment | l::stage_early_fragment | l::stage_late_fragment |
                                  l::stage_color_output;
    // Vertex, tessellation control and evaluation, and geometry shaders.
    constexpr u32 kVertexSide = l::stage_draw_indirect | (l::stage_fragment - l::stage_vertex_input);
    if (stages & (l::stage_all | (source ? l::stage_bottom : l::stage_top))) return Backend::kStagesAll;
    u32 out = 0;
    if (stages & l::stage_all_graphics) out |= Backend::kStageVertex | Backend::kStageFragment;
    if (stages & kVertexSide) out |= Backend::kStageVertex | (source ? 0u : Backend::kStageFragment);
    if (stages & kFragmentSide) out |= Backend::kStageFragment | (source ? Backend::kStageVertex : 0u);
    if (stages & l::stage_compute) out |= Backend::kStageCompute;
    // Indirect arguments and index data may first pass through a compute
    // step of the backend's.
    if (!source && (stages & (l::stage_draw_indirect | l::stage_vertex_input | l::stage_all_graphics))) {
        out |= Backend::kStageCompute;
    }
    // Copies are blits or dispatches; scaled blits, clears and resolves draw.
    if (stages & l::stage_transfer) out |= Backend::kStageCompute | Backend::kStageFragment;
    return out;
}

bool VulkanManager::record_barriers(Marshaler& m, CommandBufferState_& state, u32 src_stages, u32 dst_stages,
                                    u32 dependency_flags, usize arg) {
    const bool wide = m.cpu_is_64bit();
    const auto& device = m_devices.at(state.device);
    // VUID-vkCmdPipelineBarrier-srcStageMask-04090..04098 / -parameter /
    // -requiredbitmask, -dependencyFlags-parameter, -dependencyFlags-01186
    // (VIEW_LOCAL only inside a render pass with multiview, not offered).
    if (!src_stages || !dst_stages || (src_stages & ~kSupportedStages) || (dst_stages & ~kSupportedStages) ||
        (dependency_flags & ~(l::dependency_by_region | l::dependency_device_group)) ) {
        if (log_refusal()) {
            std::fprintf(stderr, "[vulkan] barrier stages src=0x%x dst=0x%x dependency=0x%x\n", src_stages,
                         dst_stages, dependency_flags);
        }
        return barrier_refused(__LINE__);
    }
    const u32 memory_count = m.arg32(arg), buffer_count = m.arg32(arg + 2), image_count = m.arg32(arg + 4);
    const GuestAddr memory_barriers = m.arg_ptr(arg + 1), buffer_barriers = m.arg_ptr(arg + 3),
                    image_barriers = m.arg_ptr(arg + 5);
    if ((memory_count && !memory_barriers) || (buffer_count && !buffer_barriers) ||
        (image_count && !image_barriers)) return barrier_refused(__LINE__);
    // What an open render pass cannot order by itself. Later draws in it see
    // its attachments, and sampling an attachment it has drawn to begins a new
    // encoder in the backend; copies, dispatches and clears end it anyway. A
    // shader's writes to buffers and storage images reach every later stage
    // only across a boundary, and a global memory barrier after attachment
    // writes may name them through another image on the same memory.
    constexpr u32 shader_writes = l::access_shader_write | l::access_memory_write;
    constexpr u32 attachment_writes = l::access_color_write | l::access_depth_write;
    bool boundary = false;
    const auto family_ok = [](u32 from, u32 to) {
        // One queue family (0): an ownership transfer names it on both sides,
        // or both are VK_QUEUE_FAMILY_IGNORED (VUID-VkBufferMemoryBarrier-
        // srcQueueFamilyIndex-04087 / -buffer-04088).
        const bool from_ok = from == 0 || from == l::queue_ignored, to_ok = to == 0 || to == l::queue_ignored;
        return from_ok && to_ok && ((from == l::queue_ignored) == (to == l::queue_ignored));
    };
    // Each array is translated once; `copy` holds one that spans mappings.
    std::vector<Byte> copy;
    const auto read_array = [&](GuestAddr at, u32 count, l::Offset size) {
        return guest_bytes(m, at, u64{count} * size(wide), copy);
    };
    // No structure this device knows extends a barrier: they are skipped.
    const auto chain_ok = [&m](GuestAddr next) {
        return !next || vulkan_chain::walk(m, next, [](u32, GuestAddr) { return true; });
    };
    if (memory_count) {
        const Byte* at = read_array(memory_barriers, memory_count, l::MemoryBarrier_size);
        if (at == nullptr) return barrier_refused(__LINE__);
        for (u32 i = 0; i < memory_count; ++i, at += l::MemoryBarrier_size(wide)) {
            const GuestRecord barrier{at, wide};
            const u32 src = barrier.word(l::MemoryBarrier_srcAccessMask);
            const u32 dst = barrier.word(l::MemoryBarrier_dstAccessMask);
            // VkMemoryBarrierAccessFlags3KHR's extension is not exposed: skipped.
            if (barrier.word(l::MemoryBarrier_sType) != l::MemoryBarrier_type ||
                !chain_ok(barrier.pointer(l::MemoryBarrier_pNext)) || ((src | dst) & ~kAllAccess)) {
                return barrier_refused(__LINE__);
            }
            boundary |= (src & (shader_writes | attachment_writes)) != 0;
        }
    }
    if (buffer_count) {
        const Byte* at = read_array(buffer_barriers, buffer_count, l::BufferMemoryBarrier_size);
        if (at == nullptr) return barrier_refused(__LINE__);
        for (u32 i = 0; i < buffer_count; ++i, at += l::BufferMemoryBarrier_size(wide)) {
            const GuestRecord barrier{at, wide};
            const u32 src = barrier.word(l::BufferMemoryBarrier_srcAccessMask);
            const u32 dst = barrier.word(l::BufferMemoryBarrier_dstAccessMask);
            if (barrier.word(l::BufferMemoryBarrier_sType) != l::BufferMemoryBarrier_type ||
                !chain_ok(barrier.pointer(l::BufferMemoryBarrier_pNext)) || ((src | dst) & ~kAllAccess) ||
                !family_ok(barrier.word(l::BufferMemoryBarrier_srcQueueFamilyIndex),
                           barrier.word(l::BufferMemoryBarrier_dstQueueFamilyIndex))) {
                return barrier_refused(__LINE__);
            }
            const u64 handle = barrier.handle(l::BufferMemoryBarrier_buffer);
            const u64 offset = barrier.handle(l::BufferMemoryBarrier_offset);
            const u64 size = barrier.handle(l::BufferMemoryBarrier_size_member);
            const auto buffer = m_buffers.find(handle);
            // VUID-VkBufferMemoryBarrier-offset-01187 / -size-01188 / -01189, -buffer-01931.
            if (buffer == m_buffers.end() || buffer->second.device != state.device || !buffer->second.bound ||
                offset >= buffer->second.size || !size ||
                (size != std::numeric_limits<u64>::max() && size > buffer->second.size - offset)) {
                return barrier_refused(__LINE__);
            }
            boundary |= (src & shader_writes) != 0;
            state.recording->named_buffers.push_back(handle);
        }
    }
    // What the images change joins the recording as it is read; a refusal
    // leaves a command buffer that no submission takes.
    auto& uses = state.recording->images;
    const usize first_use = uses.size();
    if (image_count) {
        const Byte* at = read_array(image_barriers, image_count, l::ImageMemoryBarrier_size);
        if (at == nullptr) return barrier_refused(__LINE__);
        for (u32 i = 0; i < image_count; ++i, at += l::ImageMemoryBarrier_size(wide)) {
            const GuestRecord barrier{at, wide};
            const u32 src = barrier.word(l::ImageMemoryBarrier_srcAccessMask);
            const u32 dst = barrier.word(l::ImageMemoryBarrier_dstAccessMask);
            // VkSampleLocationsInfoEXT / VkExternalMemoryAcquireUnmodifiedEXT:
            // extensions this device does not expose, skipped.
            if (barrier.word(l::ImageMemoryBarrier_sType) != l::ImageMemoryBarrier_type ||
                ((src | dst) & ~kAllAccess) ||
                !family_ok(barrier.word(l::ImageMemoryBarrier_srcQueueFamilyIndex),
                           barrier.word(l::ImageMemoryBarrier_dstQueueFamilyIndex)) ||
                !chain_ok(barrier.pointer(l::ImageMemoryBarrier_pNext))) return barrier_refused(__LINE__);
            const u64 handle = barrier.handle(l::ImageMemoryBarrier_image);
            const auto image = m_images.find(handle);
            if (image == m_images.end() || image->second.device != state.device || !image->second.bound ||
                !image->second.format) return barrier_refused(__LINE__);
            const auto& img = image->second;
            const u32 before = barrier.word(l::ImageMemoryBarrier_oldLayout);
            const u32 after = barrier.word(l::ImageMemoryBarrier_newLayout);
            // VUID-VkImageMemoryBarrier-newLayout-01198 and the layout rules
            // (oldLayout-01208..01213/01658/01659, srcQueueFamilyIndex-04065..04068:
            // without synchronization2 every barrier's layouts are "not ignored").
            // PRESENT_SRC_KHR (with VK_KHR_swapchain enabled) carries no usage or
            // image-kind VUID on VkImageMemoryBarrier, as on VkAttachmentDescription
            // initialLayout/finalLayout: an image from vkCreateImage may be
            // transitioned to and from it (engines park their own back buffer
            // there before copying it to a swapchain image).
            if (!known_layout(before, device.separate_depth_stencil_layouts, device.swapchain_enabled) ||
                !known_layout(after, device.separate_depth_stencil_layouts, device.swapchain_enabled) ||
                after == l::layout_undefined || after == l::layout_preinitialized ||
                !layout_usage_ok(before, img.usage) || !layout_usage_ok(after, img.usage)) {
                if (log_refusal()) {
                    std::fprintf(stderr,
                                 "[vulkan] barrier layouts old=%u new=%u image usage=0x%x format=%u swapchain=%d "
                                 "separateDepthStencilLayouts=%d\n",
                                 before, after, img.usage, img.vk_format, img.swapchain != 0,
                                 device.separate_depth_stencil_layouts);
                }
                return barrier_refused(__LINE__);
            }
            const GuestRecord range = barrier.inner(l::ImageMemoryBarrier_subresourceRange);
            const u32 aspect = range.word(l::ImageSubresourceRange_aspectMask);
            const u32 mip = range.word(l::ImageSubresourceRange_baseMipLevel);
            const u32 mips = range.word(l::ImageSubresourceRange_levelCount);
            const u32 layer = range.word(l::ImageSubresourceRange_baseArrayLayer);
            const u32 layers = range.word(l::ImageSubresourceRange_layerCount);
            // VUID-VkImageMemoryBarrier-image-01207 / -03319: the format's aspects.
            // One aspect of a combined depth/stencil image without
            // separateDepthStencilLayouts breaks -03320, which only the validation
            // layers report: the command returns nothing, and drivers transition
            // the image. Layouts are tracked per subresource, not per aspect, so
            // the barrier covers both.
            if (!aspect || (aspect & ~vf::aspects(*img.format))) return barrier_refused(__LINE__);
            const u32 layer_total = img.image_type == l::image_type_3d ? 1u : img.array_layers;
            // VUID-VkImageMemoryBarrier-subresourceRange-01486/-01724/-01488/-01725.
            if (mip >= img.mip_levels || layer >= layer_total || !mips || !layers) return barrier_refused(__LINE__);
            const u32 level_count = mips == l::remaining_mips ? img.mip_levels - mip : mips;
            const u32 layer_count = layers == l::remaining_layers ? layer_total - layer : layers;
            if (level_count > img.mip_levels - mip || layer_count > layer_total - layer) return barrier_refused(__LINE__);
            // Inside a render pass instance a barrier transitions no layout
            // (VUID-vkCmdPipelineBarrier-oldLayout-01181).
            if ((state.active_pass || state.continue_pass) && before != after) return barrier_refused(__LINE__);
            for (u32 level = mip; level < mip + level_count; ++level) {
                for (u32 slice = layer; slice < layer + layer_count; ++slice) {
                    uses.push_back({handle, before, after, before == l::layout_undefined, level, slice});
                }
            }
            // Inside a render pass only the image named matters (its self-dependency).
            boundary |= !state.active_pass && !state.continue_pass && (src & shader_writes) != 0;
        }
    }
    // The boundary ends any open pass; else one that has an image named here
    // among its attachments ends. An image's uses lie together.
    const auto end_passes = [this, global = boundary](std::span<const CommandBufferState_::ImageUse> named) {
        if (global) {
            m_backend->attachment_barrier();
            return;
        }
        u64 last = 0;
        for (const auto& use : named) {
            if (use.image == last) continue;
            last = use.image;
            const auto image = m_images.find(use.image);
            if (image != m_images.end() && image->second.texture) {
                m_backend->attachment_barrier(image->second.texture.get());
            }
        }
    };
    // An execution dependency holds whether or not a memory barrier came
    // with it.
    const u32 before = backend_stages(src_stages, true), after = backend_stages(dst_stages, false);
    if (state.continue_pass) {
        // In a render-pass-continue secondary: the ordering applies where a
        // primary executes it. No layout changes in a pass.
        std::vector<CommandBufferState_::ImageUse> named(uses.begin() + static_cast<std::ptrdiff_t>(first_use),
                                                         uses.end());
        uses.resize(first_use);
        state.deferred.push_back([this, before, after, end_passes, named = std::move(named)](CommandBufferState_&) {
            end_passes(named);
            if (before && after) m_backend->stage_barrier(before, after);
            return true;
        });
        return true;
    }
    ::vitreo::graphics::BackendCommandListCapture capture(state.list.get());
    if (!capture.active()) return barrier_refused(__LINE__);
    end_passes(std::span(uses).subspan(first_use));
    if (before && after) m_backend->stage_barrier(before, after);
    return true;
}

void VulkanManager::impl_vkCmdPipelineBarrier(Marshaler& m) {
    // (cb, srcStageMask, dstStageMask, dependencyFlags, memoryBarrierCount,
    //  pMemoryBarriers, bufferMemoryBarrierCount, pBufferMemoryBarriers,
    //  imageMemoryBarrierCount, pImageMemoryBarriers)
    std::shared_lock lock(m_queue_mutex.objects);
    const auto command = m_command_buffers.find(m.arg_ptr(0));
    if (command == m_command_buffers.end() || command->second.state != CommandBufferState::Recording ||
        command->second.recording_failed) return;
    auto& state = command->second;
    if (!record_barriers(m, state, m.arg32(1), m.arg32(2), m.arg32(3), 4)) state.recording_failed = true;
}

// ---- Events ------------------------------------------------------------------

void VulkanManager::impl_vkCreateEvent(Marshaler& m) {
    // VkResult vkCreateEvent(VkDevice, const VkEventCreateInfo*, const VkAllocationCallbacks*, VkEvent*)
    const u64 device = m.arg_ptr(0);
    const GuestAddr info = m.arg_ptr(1);
    const GuestAddr output = m.arg_ptr(3);
    const bool wide = m.cpu_is_64bit();
    m.set_return(l::validation_failed);
    std::lock_guard lock(m_queue_mutex);
    if (!m_devices.contains(device) || !info || !output) return;
    const auto type = m.memory().read_u32(info + l::EventCreateInfo_sType(wide));
    const auto next = m.read_ptr(info + l::EventCreateInfo_pNext(wide));
    const auto flags = m.memory().read_u32(info + l::EventCreateInfo_flags(wide));
    // VUID-VkEventCreateInfo-flags-parameter (no flags before 1.3).
    // Metal shared-event export/import structures: extensions not exposed, skipped.
    if (!type || !next || !flags || type.value() != l::EventCreateInfo_type || flags.value() ||
        !vulkan_chain::walk(m, next.value(), [](u32, GuestAddr) { return true; })) return;
    const u64 handle = allocate_handle();
    if (m.write_u64(output, handle).is_err()) return;
    m_events.emplace(handle, EventState{device, false});
    m.set_return(VK_SUCCESS);
}

void VulkanManager::impl_vkDestroyEvent(Marshaler& m) {
    usize index = 1;
    const u64 event = read_handle64(m, index);
    std::lock_guard lock(m_queue_mutex);
    const auto it = m_events.find(event);
    if (it != m_events.end() && it->second.device == m.arg_ptr(0)) m_events.erase(it);
}

void VulkanManager::impl_vkGetEventStatus(Marshaler& m) {
    usize index = 1;
    const u64 event = read_handle64(m, index);
    std::shared_lock lock(m_queue_mutex);
    const auto it = m_events.find(event);
    if (it == m_events.end() || it->second.device != m.arg_ptr(0)) {
        m.set_return(l::validation_failed);
        return;
    }
    m.set_return(it->second.signaled ? l::event_set : l::event_reset);
}

void VulkanManager::impl_vkSetEvent(Marshaler& m) {
    usize index = 1;
    const u64 event = read_handle64(m, index);
    std::lock_guard lock(m_queue_mutex.queue);
    const auto it = m_events.find(event);
    if (it == m_events.end() || it->second.device != m.arg_ptr(0)) {
        m.set_return(l::validation_failed);
        return;
    }
    it->second.signaled = true;
    m.set_return(VK_SUCCESS);
}

void VulkanManager::impl_vkResetEvent(Marshaler& m) {
    usize index = 1;
    const u64 event = read_handle64(m, index);
    std::lock_guard lock(m_queue_mutex.queue);
    const auto it = m_events.find(event);
    if (it == m_events.end() || it->second.device != m.arg_ptr(0)) {
        m.set_return(l::validation_failed);
        return;
    }
    it->second.signaled = false;
    m.set_return(VK_SUCCESS);
}

void VulkanManager::impl_vkCmdSetEvent(Marshaler& m) { record_event_op(m, true); }
void VulkanManager::impl_vkCmdResetEvent(Marshaler& m) { record_event_op(m, false); }

void VulkanManager::record_event_op(Marshaler& m, bool set) {
    // (cb, VkEvent, VkPipelineStageFlags stageMask)
    std::shared_lock lock(m_queue_mutex.objects);
    const auto command = m_command_buffers.find(m.arg_ptr(0));
    if (command == m_command_buffers.end() || command->second.state != CommandBufferState::Recording ||
        command->second.recording_failed) return;
    auto& state = command->second;
    usize index = 1;
    const u64 event = read_handle64(m, index);
    const u32 stages = m.arg32(index);
    const auto it = m_events.find(event);
    // VUID-vkCmdSetEvent-renderpass (outside a render pass),
    // -stageMask-04090..04098 / -requiredbitmask (no host stage).
    if (it == m_events.end() || it->second.device != state.device || state.active_pass || state.continue_pass ||
        !stages || (stages & ~kSupportedStages) || (stages & l::stage_host)) {
        state.recording_failed = true;
        return;
    }
    state.completion_ops.push_back([this, event, set] {
        if (const auto e = m_events.find(event); e != m_events.end()) e->second.signaled = set;
    });
}

void VulkanManager::impl_vkCmdWaitEvents(Marshaler& m) {
    // (cb, eventCount, pEvents, srcStageMask, dstStageMask, memoryBarrierCount,
    //  pMemoryBarriers, bufferMemoryBarrierCount, pBufferMemoryBarriers,
    //  imageMemoryBarrierCount, pImageMemoryBarriers)
    std::shared_lock lock(m_queue_mutex.objects);
    const auto command = m_command_buffers.find(m.arg_ptr(0));
    if (command == m_command_buffers.end() || command->second.state != CommandBufferState::Recording ||
        command->second.recording_failed) return;
    auto& state = command->second;
    const u32 count = m.arg32(1);
    const GuestAddr events = m.arg_ptr(2);
    if (!count || !events) {
        state.recording_failed = true;
        return;
    }
    for (u32 i = 0; i < count; ++i) {
        const auto event = m.memory().read_u64(events + u64{i} * 8);
        if (!event || !m_events.contains(event.value()) || m_events.at(event.value()).device != state.device) {
            state.recording_failed = true;
            return;
        }
    }
    // The queue executes in order and the events were set before (by the
    // host before submission, or earlier in this queue): the wait is the
    // barrier it carries.
    if (!record_barriers(m, state, m.arg32(3), m.arg32(4), 0, 5)) state.recording_failed = true;
    // Work before the subpass may be waited for only here: what its draws
    // hoist waits for all of it (tessellation.cpp).
    if (state.continue_pass) {
        state.deferred.push_back([](CommandBufferState_& target) {
            target.subpass_waits = true;
            return true;
        });
    } else if (state.active_pass) {
        state.subpass_waits = true;
    }
}

// ---- Queries -----------------------------------------------------------------

void VulkanManager::impl_vkCreateQueryPool(Marshaler& m) {
    // VkResult vkCreateQueryPool(VkDevice, const VkQueryPoolCreateInfo*, const VkAllocationCallbacks*, VkQueryPool*)
    const u64 device = m.arg_ptr(0);
    const GuestAddr info = m.arg_ptr(1);
    const GuestAddr output = m.arg_ptr(3);
    const bool wide = m.cpu_is_64bit();
    m.set_return(l::validation_failed);
    std::lock_guard lock(m_queue_mutex);
    if (!m_devices.contains(device) || !info || !output) return;
    const auto type = m.memory().read_u32(info + l::QueryPoolCreateInfo_sType(wide));
    const auto next = m.read_ptr(info + l::QueryPoolCreateInfo_pNext(wide));
    const auto flags = m.memory().read_u32(info + l::QueryPoolCreateInfo_flags(wide));
    const auto query_type = m.memory().read_u32(info + l::QueryPoolCreateInfo_queryType(wide));
    const auto count = m.memory().read_u32(info + l::QueryPoolCreateInfo_queryCount(wide));
    const auto statistics = m.memory().read_u32(info + l::QueryPoolCreateInfo_pipelineStatistics(wide));
    if (query_type && flags && count && !((query_type.value() == l::query_type_occlusion ||
                                                   query_type.value() == l::query_type_timestamp ||
                                                   query_type.value() == l::query_type_statistics) &&
                                                  !flags.value() && count.value()) && log_refusal()) {
        std::fprintf(stderr, "[vulkan] vkCreateQueryPool refused: queryType=%u flags=0x%x queryCount=%u\n",
                     query_type.value(), flags.value(), count.value());
    }
    if (!type || !next || !flags || !query_type || !count || !statistics ||
        type.value() != l::QueryPoolCreateInfo_type || flags.value() || !count.value()) return;
    // Performance-query and video-profile structures belong to extensions this
    // device does not expose: skipped.
    if (!vulkan_chain::walk(m, next.value(), [](u32, GuestAddr) { return true; })) return;
    // VUID-VkQueryPoolCreateInfo-queryType-00792: the Vulkan 1.2 statistic
    // bits (the task, mesh and cluster-culling bits belong to extensions this
    // device does not expose). -queryType-00791 asks for pipelineStatisticsQuery,
    // which this device offers; applications create these pools without
    // enabling it because desktop drivers ignore the enable, so the pool is
    // made either way (the counting needs nothing the enable would set up).
    // A zero mask (-09534 in later revisions) is a pool whose queries hold
    // no counters.
    const bool statistics_pool = query_type.value() == l::query_type_statistics;
    if (statistics_pool && (statistics.value() & ~kAllStatistics)) return;
    if (query_type.value() != l::query_type_occlusion && query_type.value() != l::query_type_timestamp &&
        !statistics_pool) return;
    if (query_type.value() == l::query_type_timestamp && !m_backend->supports_timestamps()) {
        warn_once("vkCreateQueryPool: timestamps without backend GPU timing");
        m.set_return(l::unknown_error);
        return;
    }
    const u64 handle = allocate_handle();
    if (m.write_u64(output, handle).is_err()) return;
    QueryPoolState pool{device, query_type.value(), std::vector<QuerySlot>(count.value()),
                        statistics_pool ? statistics.value() : 0u};
    m_query_pools.emplace(handle, std::move(pool));
    m.set_return(VK_SUCCESS);
}

void VulkanManager::impl_vkDestroyQueryPool(Marshaler& m) {
    usize index = 1;
    const u64 pool = read_handle64(m, index);
    std::lock_guard lock(m_queue_mutex);
    const auto it = m_query_pools.find(pool);
    if (it != m_query_pools.end() && it->second.device == m.arg_ptr(0)) m_query_pools.erase(it);
}

void VulkanManager::impl_vkResetQueryPool(Marshaler& m) {
    // void vkResetQueryPool(VkDevice, VkQueryPool, uint32_t firstQuery, uint32_t queryCount)
    usize index = 1;
    const u64 pool = read_handle64(m, index);
    const u32 first = m.arg32(index++);
    const u32 count = m.arg32(index);
    std::lock_guard lock(m_queue_mutex.queue);
    const auto it = m_query_pools.find(pool);
    const auto device = m_devices.find(m.arg_ptr(0));
    // VUID-vkResetQueryPool-None-02665 (hostQueryReset), -firstQuery-02666/-02667.
    if (it == m_query_pools.end() || device == m_devices.end() || it->second.device != device->first ||
        !device->second.host_query_reset || first >= it->second.queries.size() ||
        count > it->second.queries.size() - first) return;
    for (u32 i = first; i < first + count; ++i) it->second.queries[i] = {};
}

void VulkanManager::impl_vkCmdResetQueryPool(Marshaler& m) {
    // (cb, VkQueryPool, firstQuery, queryCount)
    std::shared_lock lock(m_queue_mutex.objects);
    const auto command = m_command_buffers.find(m.arg_ptr(0));
    if (command == m_command_buffers.end() || command->second.state != CommandBufferState::Recording ||
        command->second.recording_failed) return;
    auto& state = command->second;
    usize index = 1;
    const u64 pool = read_handle64(m, index);
    const u32 first = m.arg32(index++);
    const u32 count = m.arg32(index);
    const auto it = m_query_pools.find(pool);
    // VUID-vkCmdResetQueryPool-firstQuery-00796/-00797, -renderpass.
    if (it == m_query_pools.end() || it->second.device != state.device || first >= it->second.queries.size() ||
        count > it->second.queries.size() - first || state.active_pass || state.continue_pass) {
        state.recording_failed = true;
        return;
    }
    state.completion_ops.push_back([this, pool, first, count] {
        if (const auto p = m_query_pools.find(pool); p != m_query_pools.end()) {
            for (u32 i = first; i < first + count && i < p->second.queries.size(); ++i) p->second.queries[i] = {};
        }
    });
}

void VulkanManager::impl_vkCmdBeginQuery(Marshaler& m) {
    // (cb, VkQueryPool, query, VkQueryControlFlags)
    std::shared_lock lock(m_queue_mutex.objects);
    const auto command = m_command_buffers.find(m.arg_ptr(0));
    if (command == m_command_buffers.end() || command->second.state != CommandBufferState::Recording ||
        command->second.recording_failed) return;
    auto& state = command->second;
    usize index = 1;
    const u64 pool = read_handle64(m, index);
    const u32 query = m.arg32(index++);
    const u32 flags = m.arg32(index);
    const auto it = m_query_pools.find(pool);
    if (it != m_query_pools.end() && it->second.device == state.device &&
        it->second.type == l::query_type_statistics) {
        begin_statistics_query(state, pool, it->second, query, flags);
        return;
    }
    // VUID-vkCmdBeginQuery-queryType-02804 (not a timestamp pool), -query-00802,
    // -queryPool-01922 (not already active), -queryType-00800 (PRECISE needs
    // occlusionQueryPrecise).
    if (it == m_query_pools.end() || it->second.device != state.device || it->second.type != l::query_type_occlusion ||
        query >= it->second.queries.size() || state.occlusion.counter || (flags & ~l::query_control_precise) ||
        ((flags & l::query_control_precise) && !m_devices.at(state.device).occlusion_query_precise)) {
        state.recording_failed = true;
        return;
    }
    auto counter = m_backend->create_occlusion_counter();
    if (!counter) {
        warn_once("vkCmdBeginQuery: backend cannot count samples");
        state.recording_failed = true;
        return;
    }
    state.occlusion_counters.push_back(counter);
    state.occlusion = {pool, query, std::move(counter)};
}

void VulkanManager::impl_vkCmdEndQuery(Marshaler& m) {
    // (cb, VkQueryPool, query)
    std::shared_lock lock(m_queue_mutex.objects);
    const auto command = m_command_buffers.find(m.arg_ptr(0));
    if (command == m_command_buffers.end() || command->second.state != CommandBufferState::Recording ||
        command->second.recording_failed) return;
    auto& state = command->second;
    usize index = 1;
    const u64 pool = read_handle64(m, index);
    const u32 query = m.arg32(index);
    if (state.statistics.tally && state.statistics.pool == pool && state.statistics.query == query) {
        end_statistics_query(state);
        return;
    }
    // VUID-vkCmdEndQuery-None-01923: the query is active.
    if (!state.occlusion.counter || state.occlusion.pool != pool || state.occlusion.query != query) {
        state.recording_failed = true;
        return;
    }
    auto counter = std::move(state.occlusion.counter);
    state.occlusion = {};
    state.completion_ops.push_back([this, pool, query, counter] {
        if (const auto p = m_query_pools.find(pool); p != m_query_pools.end() && query < p->second.queries.size()) {
            p->second.queries[query] = {true, counter->samples()};
        }
    });
}

void VulkanManager::impl_vkCmdWriteTimestamp(Marshaler& m) {
    // (cb, VkPipelineStageFlagBits pipelineStage, VkQueryPool, query)
    std::shared_lock lock(m_queue_mutex.objects);
    const auto command = m_command_buffers.find(m.arg_ptr(0));
    if (command == m_command_buffers.end() || command->second.state != CommandBufferState::Recording ||
        command->second.recording_failed) return;
    auto& state = command->second;
    const u32 stage = m.arg32(1);
    usize index = 2;
    const u64 pool = read_handle64(m, index);
    const u32 query = m.arg32(index);
    const auto it = m_query_pools.find(pool);
    // VUID-vkCmdWriteTimestamp-queryPool-01416 (a timestamp pool), -query-04904,
    // -pipelineStage-04074 (one supported stage).
    if (it == m_query_pools.end() || it->second.device != state.device ||
        it->second.type != l::query_type_timestamp || query >= it->second.queries.size() ||
        !std::has_single_bit(stage) || (stage & ~kSupportedStages)) {
        state.recording_failed = true;
        return;
    }
    // The timestamp is taken where the stream reaches this point: every
    // earlier command of the stage has completed (Metal serial execution
    // within a recording).
    std::shared_ptr<::vitreo::graphics::GpuTimestamp> stamp;
    {
        ::vitreo::graphics::BackendCommandListCapture capture(state.list.get());
        if (capture.active()) stamp = m_backend->record_timestamp();
    }
    if (!stamp) {
        state.recording_failed = true;
        return;
    }
    state.completion_ops.push_back([this, pool, query, stamp] {
        if (const auto p = m_query_pools.find(pool); p != m_query_pools.end() && query < p->second.queries.size()) {
            p->second.queries[query] = {true, stamp->gpu_time_ns()};
        }
    });
}

namespace {
/// Result values one query of `pool` writes: one, or one per enabled
/// statistic ("Pipeline statistics queries write one integer value for each
/// bit that is enabled in the pipelineStatistics").
template <class Pool>
u32 result_values(const Pool& pool) {
    return pool.type == l::query_type_statistics ? static_cast<u32>(std::popcount(pool.statistics)) : 1u;
}

/// Writes one query's results (and availability) at `out` per the flags:
/// statistics in bit order from the least significant bit, then the
/// availability value. Without PARTIAL an unavailable query's values are
/// left as they are (spec: undefined); with it they are 0, an intermediate
/// result "between zero and the final result value".
void write_result(u8* out, const VulkanManager::QuerySlotView& slot, u32 flags) {
    const bool wide = flags & l::query_result_64;
    const bool write_value = slot.available || (flags & l::query_result_partial);
    const usize element = wide ? 8 : 4;
    usize n = 0;
    const auto put = [&](u64 value) {
        if (wide) {
            std::memcpy(out + n * element, &value, 8);
        } else {
            const u32 v = static_cast<u32>(value);
            std::memcpy(out + n * element, &v, 4);
        }
        ++n;
    };
    if (slot.statistics) {
        for (u32 bit = 0; bit < VulkanManager::kStatisticCounters; ++bit) {
            if (!(slot.mask & (1u << bit))) continue;
            if (write_value) {
                put(slot.available ? (*slot.statistics)[bit] : 0);
            } else {
                ++n;
            }
        }
    } else if (write_value) {
        put(slot.available ? slot.value : 0);
    } else {
        ++n;
    }
    if (flags & l::query_result_availability) put(slot.available ? 1 : 0);
}

template <class Pool, class Slot>
VulkanManager::QuerySlotView slot_view(const Pool& pool, const Slot& slot) {
    const bool statistics = pool.type == l::query_type_statistics;
    return {slot.available, slot.value, statistics ? &slot.statistics : nullptr, pool.statistics};
}
} // namespace

void VulkanManager::impl_vkGetQueryPoolResults(Marshaler& m) {
    // VkResult vkGetQueryPoolResults(VkDevice, VkQueryPool, uint32_t firstQuery,
    //     uint32_t queryCount, size_t dataSize, void* pData, VkDeviceSize stride,
    //     VkQueryResultFlags flags)
    usize index = 1;
    const u64 pool = read_handle64(m, index);
    const u32 first = m.arg32(index++);
    const u32 count = m.arg32(index++);
    const u64 data_size = m.arg_ptr(index++);
    const GuestAddr data = m.arg_ptr(index++);
    const u64 stride = read_handle64(m, index);
    const u32 flags = m.arg32(index);
    std::shared_lock lock(m_queue_mutex);
    m.set_return(l::validation_failed);
    const auto it = m_query_pools.find(pool);
    const u64 element = (flags & l::query_result_64) ? 8 : 4;
    const u64 values = it == m_query_pools.end() ? 1 : result_values(it->second);
    const u64 entry = element * (values + ((flags & l::query_result_availability) ? 1 : 0));
    // VUID-vkGetQueryPoolResults-firstQuery-00813/-queryCount-00814/-flags-02828
    // (stride alignment), -stride-08993 (each entry fits), -dataSize-00817.
    if (it == m_query_pools.end() || it->second.device != m.arg_ptr(0) || first >= it->second.queries.size() ||
        count > it->second.queries.size() - first || !data || stride % element ||
        (count > 1 && stride < entry) || data_size < (count ? (count - 1) * stride + entry : 0) ||
        (flags & ~(l::query_result_64 | l::query_result_wait | l::query_result_availability |
                   l::query_result_partial))) return;
    // WAIT: until each query is available, while queued work can still make
    // it so (a query no queued submission ends never becomes available).
    if (flags & l::query_result_wait) {
        m_fence_changed.wait(lock, [&] {
            if (m_queue_retired == m_queue_enqueued) return true;
            for (u32 i = 0; i < count; ++i) {
                if (!it->second.queries[first + i].available) return false;
            }
            return true;
        });
    }
    bool all = true;
    std::vector<u8> bytes(static_cast<usize>(data_size));
    if (m.memory().read_bytes(data, reinterpret_cast<Byte*>(bytes.data()), bytes.size()).is_err()) return;
    for (u32 i = 0; i < count; ++i) {
        const auto& slot = it->second.queries[first + i];
        all &= slot.available;
        write_result(bytes.data() + i * stride, slot_view(it->second, slot), flags);
    }
    if (m.memory().write_bytes(data, reinterpret_cast<const Byte*>(bytes.data()), bytes.size()).is_err()) return;
    m.set_return(all ? VK_SUCCESS : l::not_ready);
}

void VulkanManager::impl_vkCmdCopyQueryPoolResults(Marshaler& m) {
    // (cb, VkQueryPool, firstQuery, queryCount, VkBuffer dstBuffer,
    //  VkDeviceSize dstOffset, VkDeviceSize stride, VkQueryResultFlags flags)
    std::shared_lock lock(m_queue_mutex.objects);
    const auto command = m_command_buffers.find(m.arg_ptr(0));
    if (command == m_command_buffers.end() || command->second.state != CommandBufferState::Recording ||
        command->second.recording_failed) return;
    auto& state = command->second;
    usize index = 1;
    const u64 pool = read_handle64(m, index);
    const u32 first = m.arg32(index++);
    const u32 count = m.arg32(index++);
    const u64 destination = read_handle64(m, index);
    const u64 offset = read_handle64(m, index);
    const u64 stride = read_handle64(m, index);
    const u32 flags = m.arg32(index);
    const auto it = m_query_pools.find(pool);
    const auto buffer = m_buffers.find(destination);
    const u64 element = (flags & l::query_result_64) ? 8 : 4;
    const u64 values = it == m_query_pools.end() ? 1 : result_values(it->second);
    const u64 entry = element * (values + ((flags & l::query_result_availability) ? 1 : 0));
    // VUID-vkCmdCopyQueryPoolResults-firstQuery-00820/-00821, -dstOffset-00819,
    // -flags-00822/-00823 (alignment), -dstBuffer-00824/-00825/-00826, -renderpass.
    if (it == m_query_pools.end() || it->second.device != state.device || first >= it->second.queries.size() ||
        count > it->second.queries.size() - first || buffer == m_buffers.end() ||
        buffer->second.device != state.device || !buffer->second.bound ||
        !(buffer->second.usage & l::buffer_transfer_dst) || offset >= buffer->second.size || offset % element ||
        stride % element || (count > 1 && stride < entry) ||
        (count && (count - 1) * stride + entry > buffer->second.size - offset) || state.active_pass ||
        state.continue_pass ||
        (flags & ~(l::query_result_64 | l::query_result_wait | l::query_result_availability |
                   l::query_result_partial))) {
        state.recording_failed = true;
        return;
    }
    const auto target = m_allocations.find(buffer->second.bound_memory);
    if (target == m_allocations.end() || !target->second.heap) {
        state.recording_failed = true;
        return;
    }
    state.recording->named_buffers.push_back(destination);
    state.ops_use_gpu |= !target->second.heap->host_pointer();
    state.completion_ops.push_back([this, pool, first, count, destination, offset, stride, flags, entry] {
        const auto p = m_query_pools.find(pool);
        const auto b = m_buffers.find(destination);
        if (p == m_query_pools.end() || b == m_buffers.end()) return;
        const auto memory = m_allocations.find(b->second.bound_memory);
        if (memory == m_allocations.end() || !memory->second.heap) return;
        const u64 span = count ? (count - 1) * stride + entry : 0;
        const u64 at = b->second.bound_offset + offset;
        // Fields the flags leave unwritten, and what lies between the queries,
        // keep their contents; the application may write there meanwhile.
        if (auto* host = static_cast<u8*>(memory->second.heap->host_pointer())) {
            for (u32 i = 0; i < count; ++i) {
                write_result(host + at + i * stride, slot_view(p->second, p->second.queries[first + i]), flags);
            }
            return;
        }
        std::vector<u8> bytes(static_cast<usize>(span));
        // GPU-private memory: read back, update, write through a staging buffer.
        ::vitreo::graphics::BackendBufferDesc desc{};
        desc.byte_width = span;
        auto staging = m_backend->create_buffer(desc, nullptr);
        auto readback = m_backend->create_heap({span, true, true});
        if (!staging || !readback || !readback->buffer() ||
            !m_backend->copy_buffer_region(readback->buffer(), 0, memory->second.heap->buffer(), at, span)) return;
        const auto done = m_backend->flush_completion();
        if (done) (void)done->wait();
        std::memcpy(bytes.data(), readback->host_pointer(), bytes.size());
        for (u32 i = 0; i < count; ++i) {
            write_result(bytes.data() + i * stride, slot_view(p->second, p->second.queries[first + i]), flags);
        }
        std::memcpy(readback->host_pointer(), bytes.data(), bytes.size());
        if (m_backend->copy_buffer_region(memory->second.heap->buffer(), at, readback->buffer(), 0, span)) {
            if (const auto written = m_backend->flush_completion()) (void)written->wait();
        }
    });
    const u64 begin = buffer->second.address + offset;
    (void)close_segment(state, {result_buffer(target->second, buffer->second), begin,
                                begin + (count ? (count - 1) * stride + entry : 0),
                                (state.usage & l::command_simultaneous) != 0});
}

bool VulkanManager::close_segment(CommandBufferState_& state, ResultCopy copy) {
    auto next = m_backend->create_command_list();
    // The closed segment is submitted on its own, so it ends here
    // (vkEndCommandBuffer closes the last one).
    if (!next || !state.list->close()) {
        state.recording_failed = true;
        return false;
    }
    Recording& recording = *state.recording;
    state.segments.push_back(
        {std::move(state.list), state.completion_ops.size(), recording.buffers.size(), std::move(copy)});
    state.list = std::move(next);
    // What the next segment uses is noted as its own: the buffers bound now,
    // too, which its draws read.
    recording.forget_buffers();
    for (u32 slots = state.vertex_bindings_set; slots != 0; slots &= slots - 1) {
        recording.use_buffer(state.vertex_bindings[static_cast<usize>(std::countr_zero(slots))].buffer);
    }
    if (state.index_buffer) recording.use_buffer(state.index_buffer);
    return true;
}

} // namespace vitreo::winapi::vulkan
