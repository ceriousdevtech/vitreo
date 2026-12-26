// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file vulkan_guest.hpp
/// @brief x64 guest threads calling vulkan-1.dll, for tests that record from
/// several threads at once.
///
/// A VulkanGuest is one device; a GuestThread is one guest thread: its own CPU
/// state, stack and scratch memory, and the Win64 calls it makes through
/// Marshaler (RCX, RDX, R8, R9, then [RSP+28h]...). Structures are laid out by
/// the SDK offsets of instance_layout.hpp.

#include <gtest/gtest.h>

#include <core/cpu/state/cpu_state.hpp>
#include <core/memory/guest_memory.hpp>
#include <graphics/metal/metal_device.hpp>
#include <graphics/shaders/glsl_to_spirv.hpp>
#include <winapi/core/marshaler.hpp>
#include <winapi/graphics/vulkan/instance_layout.hpp>
#include <winapi/graphics/vulkan/vulkan.hpp>

#include <cstring>
#include <initializer_list>
#include <memory>
#include <span>
#include <variant>
#include <vector>

namespace vitreo::test {

namespace vk = ::vitreo::winapi::vulkan_instance_layout;
using ::vitreo::winapi::Marshaler;
using ::vitreo::winapi::VulkanManager;

/// Offset of a structure member for a 64-bit guest.
[[nodiscard]] constexpr GuestAddr at64(vk::Offset offset) { return offset.x64; }

class VulkanGuest;

/// One guest thread. Its scratch memory is a bump allocator the caller rewinds.
class GuestThread {
public:
    static constexpr usize kBytes = 0x100000;

    GuestThread(VulkanGuest& guest, GuestMemory& memory, VulkanManager& manager, GuestAddr base)
        : guest(guest), memory(memory), manager(manager), m_base(base), m_marshaler(memory) {
        EXPECT_TRUE(memory.map_region(base, kBytes, MemoryProtection::ReadWrite).is_ok());
        m_cpu.init_long_mode();
        m_marshaler.attach_cpu(m_cpu);
        m_cpu.set_sp(base + kBytes - 0x1000);
        m_host = const_cast<Byte*>(memory.host_ptr(base, kBytes));
        EXPECT_NE(m_host, nullptr);
    }
    GuestThread(const GuestThread&) = delete;
    GuestThread& operator=(const GuestThread&) = delete;

    /// A call as compiled x64 code makes it; returns EAX.
    template <class Method>
    u32 call(Method method, std::initializer_list<u64> args) {
        load(args);
        (manager.*method)(m_marshaler);
        return static_cast<u32>(m_cpu.gpr.rax);
    }
    void load(std::initializer_list<u64> args) {
        u64* const registers[4] = {&m_cpu.gpr.rcx, &m_cpu.gpr.rdx, &m_cpu.gpr.r8, &m_cpu.gpr.r9};
        Byte* const stack = m_host + kBytes - 0x1000 + 0x28;
        usize index = 0;
        for (const u64 arg : args) {
            if (index < 4) *registers[index] = arg;
            else std::memcpy(stack + (index - 4) * 8, &arg, 8);
            ++index;
        }
    }

    /// @p bytes of zeroed scratch, 16-byte aligned.
    [[nodiscard]] GuestAddr scratch(usize bytes) {
        const GuestAddr at = m_base + m_used;
        m_used += (bytes + 15) & ~usize{15};
        EXPECT_LE(m_used, kBytes - 0x2000);
        std::memset(host(at), 0, bytes);
        return at;
    }
    [[nodiscard]] usize mark() const noexcept { return m_used; }
    void rewind(usize mark) noexcept { m_used = mark; }

    [[nodiscard]] Byte* host(GuestAddr at) const noexcept { return m_host + (at - m_base); }
    void put32(GuestAddr at, u32 value) const noexcept { std::memcpy(host(at), &value, 4); }
    void put64(GuestAddr at, u64 value) const noexcept { std::memcpy(host(at), &value, 8); }
    void putf(GuestAddr at, float value) const noexcept { std::memcpy(host(at), &value, 4); }
    [[nodiscard]] u64 get64(GuestAddr at) const noexcept {
        u64 value = 0;
        std::memcpy(&value, host(at), 8);
        return value;
    }

    VulkanGuest& guest;
    GuestMemory& memory;
    VulkanManager& manager;

private:
    GuestAddr m_base;
    Byte* m_host{nullptr};
    usize m_used{0};
    cpu::CpuState m_cpu{};
    Marshaler m_marshaler;
};

/// One binding of a descriptor set layout.
struct GuestBinding {
    u32 binding, type, count, stages;
};

/// VkVertexInputBindingDescription and VkVertexInputAttributeDescription, all
/// at vertex rate.
struct GuestVertexInput {
    struct Binding {
        u32 binding, stride;
    };
    struct Attribute {
        u32 location, binding, format, offset;
    };
    std::vector<Binding> bindings{{0, 8}, {1, 16}};
    std::vector<Attribute> attributes{{0, 0, vk::vkformat_r32g32_sfloat, 0}, {1, 1, vk::vkformat_r32g32b32a32_sfloat, 0}};
};

/// A device and the objects every recording needs.
class VulkanGuest {
public:
    static constexpr GuestAddr kThreads = 0x1000000;

    /// @p features_enabled: members of VkPhysicalDeviceFeatures to enable.
    explicit VulkanGuest(u32 threads, std::initializer_list<vk::Offset> features_enabled = {}) {
        manager.set_memory(&memory);
        manager.set_backend(::vitreo::graphics::MetalDevice::instance());
        for (u32 t = 0; t <= threads; ++t) {
            m_threads.push_back(std::make_unique<GuestThread>(
                *this, memory, manager, kThreads + t * GuestAddr{GuestThread::kBytes}));
        }
        GuestThread& g = main();
        const usize mark = g.mark();
        const GuestAddr info = g.scratch(0x100), out = g.scratch(16), count = g.scratch(16);
        g.put32(info, vk::InstanceCreateInfo_type);
        EXPECT_EQ(g.call(&VulkanManager::impl_vkCreateInstance, {info, 0, out}), 0u);
        const u64 instance = g.get64(out);
        g.put32(count, 1);
        EXPECT_EQ(g.call(&VulkanManager::impl_vkEnumeratePhysicalDevices, {instance, count, out}), 0u);
        const u64 physical = g.get64(out);
        const GuestAddr features = g.scratch(0x200), device_info = g.scratch(0x80);
        g.put32(features, vk::Vulkan12Features_type);
        g.put32(features + at64(vk::PhysicalDeviceVulkan12Features_timelineSemaphore), 1);
        g.put32(features + at64(vk::PhysicalDeviceVulkan12Features_bufferDeviceAddress), 1);
        g.put32(features + at64(vk::PhysicalDeviceVulkan12Features_drawIndirectCount), 1);
        g.put32(device_info, vk::DeviceCreateInfo_type);
        g.put64(device_info + at64(vk::DeviceCreateInfo_pNext), features);
        const GuestAddr core = g.scratch(at64(vk::PhysicalDeviceFeatures_size));
        for (const vk::Offset feature : features_enabled) g.put32(core + at64(feature), 1);
        g.put64(device_info + at64(vk::DeviceCreateInfo_pEnabledFeatures), core);
        EXPECT_EQ(g.call(&VulkanManager::impl_vkCreateDevice, {physical, device_info, 0, out}), 0u);
        device = g.get64(out);
        g.call(&VulkanManager::impl_vkGetDeviceQueue, {device, 0, 0, out});
        queue = g.get64(out);
        g.rewind(mark);
    }

    [[nodiscard]] GuestThread& main() { return *m_threads[0]; }
    [[nodiscard]] GuestThread& worker(u32 index) { return *m_threads[index + 1]; }

    /// Calls `create(info, out)` on the main thread and returns the 64-bit
    /// handle it wrote, 0 when it failed.
    template <class Method>
    u64 create(Method method, GuestAddr info) { return create(main(), method, info); }
    template <class Method>
    u64 create(GuestThread& g, Method method, GuestAddr info) {
        const GuestAddr out = g.scratch(16);
        const u32 result = g.call(method, {device, info, 0, out});
        EXPECT_EQ(result, 0u);
        return result == 0 ? g.get64(out) : 0;
    }

    /// Host-visible memory: the guest address of its mapping in @p mapped.
    u64 host_memory(u64 bytes, GuestAddr& mapped, u32 allocate_flags = 0) {
        GuestThread& g = main();
        const usize mark = g.mark();
        const u64 memory_handle = allocate(bytes, 1, allocate_flags);
        const GuestAddr out = g.scratch(16);
        EXPECT_EQ(g.call(&VulkanManager::impl_vkMapMemory, {device, memory_handle, 0, bytes, 0, out}), 0u);
        mapped = static_cast<GuestAddr>(g.get64(out));
        g.rewind(mark);
        return memory_handle;
    }
    /// @p allocate_flags: VkMemoryAllocateFlagBits.
    u64 allocate(u64 bytes, u32 type, u32 allocate_flags = 0) {
        GuestThread& g = main();
        const usize mark = g.mark();
        const GuestAddr info = g.scratch(0x40), flags = g.scratch(0x20);
        g.put32(info, vk::MemoryAllocateInfo_type);
        if (allocate_flags != 0) {
            g.put32(flags, vk::MemoryAllocateFlagsInfo_type);
            g.put32(flags + at64(vk::MemoryAllocateFlagsInfo_flags), allocate_flags);
            g.put64(info + 8, flags);
        }
        g.put64(info + 16, bytes);
        g.put32(info + 24, type);
        const u64 handle = create(&VulkanManager::impl_vkAllocateMemory, info);
        g.rewind(mark);
        return handle;
    }
    u64 buffer(u64 bytes, u32 usage, u64 memory_handle, u64 offset) {
        GuestThread& g = main();
        const usize mark = g.mark();
        const GuestAddr info = g.scratch(0x40);
        g.put64(info + 24, bytes);
        g.put32(info + 32, usage);
        g.put32(info, 12);  // VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO
        const u64 handle = create(&VulkanManager::impl_vkCreateBuffer, info);
        EXPECT_EQ(g.call(&VulkanManager::impl_vkBindBufferMemory, {device, handle, memory_handle, offset}), 0u);
        g.rewind(mark);
        return handle;
    }
    /// An RGBA8 image of `size` x `size` bound at `offset`, and its view: 2D, or
    /// 3D of `depth` slices.
    u64 image(u32 size, u32 usage, u64 memory_handle, u64 offset, u64& view,
              u32 format = vk::vkformat_r8g8b8a8_unorm, u32 depth = 0) {
        GuestThread& g = main();
        const usize mark = g.mark();
        const GuestAddr info = g.scratch(0x80);
        g.put32(info + at64(vk::ImageCreateInfo_sType), vk::ImageCreateInfo_type);
        g.put32(info + at64(vk::ImageCreateInfo_imageType), depth != 0 ? vk::image_type_3d : vk::image_type_2d);
        g.put32(info + at64(vk::ImageCreateInfo_format), format);
        g.put32(info + at64(vk::ImageCreateInfo_extent), size);
        g.put32(info + at64(vk::ImageCreateInfo_extent) + 4, size);
        g.put32(info + at64(vk::ImageCreateInfo_extent) + 8, std::max(depth, 1u));
        g.put32(info + at64(vk::ImageCreateInfo_mipLevels), 1);
        g.put32(info + at64(vk::ImageCreateInfo_arrayLayers), 1);
        g.put32(info + at64(vk::ImageCreateInfo_samples), vk::sample_1);
        g.put32(info + at64(vk::ImageCreateInfo_tiling), vk::tiling_optimal);
        g.put32(info + at64(vk::ImageCreateInfo_usage), usage);
        const u64 handle = create(&VulkanManager::impl_vkCreateImage, info);
        EXPECT_EQ(g.call(&VulkanManager::impl_vkBindImageMemory, {device, handle, memory_handle, offset}), 0u);
        g.rewind(mark);
        view = image_view(handle, format, depth != 0 ? vk::image_view_type_3d : vk::image_view_type_2d);
        return handle;
    }
    /// A view of all of an RGBA8 or D32 image of one mip and layer.
    u64 image_view(u64 handle, u32 format = vk::vkformat_r8g8b8a8_unorm, u32 type = vk::image_view_type_2d) {
        GuestThread& g = main();
        const usize mark = g.mark();
        const GuestAddr view_info = g.scratch(0x80);
        g.put32(view_info + at64(vk::ImageViewCreateInfo_sType), vk::ImageViewCreateInfo_type);
        g.put64(view_info + at64(vk::ImageViewCreateInfo_image), handle);
        g.put32(view_info + at64(vk::ImageViewCreateInfo_viewType), type);
        g.put32(view_info + at64(vk::ImageViewCreateInfo_format), format);
        const GuestAddr range = view_info + at64(vk::ImageViewCreateInfo_subresourceRange);
        g.put32(range + at64(vk::ImageSubresourceRange_aspectMask),
                format == vk::vkformat_d32_sfloat ? vk::aspect_depth : vk::aspect_color);
        g.put32(range + at64(vk::ImageSubresourceRange_levelCount), 1);
        g.put32(range + at64(vk::ImageSubresourceRange_layerCount), 1);
        const u64 view = create(&VulkanManager::impl_vkCreateImageView, view_info);
        g.rewind(mark);
        return view;
    }
    /// A view of `range` bytes of a buffer as RGBA8 texels.
    u64 buffer_view(u64 handle, u64 offset, u64 range) {
        GuestThread& g = main();
        const usize mark = g.mark();
        const GuestAddr info = g.scratch(0x40);
        g.put32(info, vk::BufferViewCreateInfo_type);
        g.put64(info + at64(vk::BufferViewCreateInfo_buffer), handle);
        g.put32(info + at64(vk::BufferViewCreateInfo_format), vk::vkformat_r8g8b8a8_unorm);
        g.put64(info + at64(vk::BufferViewCreateInfo_offset), offset);
        g.put64(info + at64(vk::BufferViewCreateInfo_range), range);
        const u64 view = create(&VulkanManager::impl_vkCreateBufferView, info);
        g.rewind(mark);
        return view;
    }
    u64 sampler() {
        GuestThread& g = main();
        const usize mark = g.mark();
        const GuestAddr info = g.scratch(0x60);
        g.put32(info, vk::SamplerCreateInfo_type);
        const u64 handle = create(&VulkanManager::impl_vkCreateSampler, info);
        g.rewind(mark);
        return handle;
    }
    u64 shader(const char* glsl, ::vitreo::graphics::ShaderStage stage) {
        ::vitreo::graphics::glsl_compiler_init();
        ::vitreo::graphics::GlslCompileOptions options{};
        options.vulkan_semantics = true;
        std::vector<u32> words;
        EXPECT_TRUE(::vitreo::graphics::compile_glsl_to_spirv(glsl, stage, options, words));
        GuestThread& g = main();
        const usize mark = g.mark();
        const GuestAddr code = g.scratch(words.size() * 4), info = g.scratch(0x40);
        std::memcpy(g.host(code), words.data(), words.size() * 4);
        g.put32(info + at64(vk::ShaderModuleCreateInfo_sType), vk::ShaderModuleCreateInfo_type);
        g.put64(info + at64(vk::ShaderModuleCreateInfo_codeSize), words.size() * 4);
        g.put64(info + at64(vk::ShaderModuleCreateInfo_pCode), code);
        const u64 handle = create(&VulkanManager::impl_vkCreateShaderModule, info);
        g.rewind(mark);
        return handle;
    }
    u64 set_layout(std::span<const GuestBinding> bindings) {
        GuestThread& g = main();
        const usize mark = g.mark();
        constexpr GuestAddr stride = 24;  // sizeof(VkDescriptorSetLayoutBinding)
        const GuestAddr list = g.scratch(bindings.size() * stride), info = g.scratch(0x20);
        for (usize i = 0; i < bindings.size(); ++i) {
            const GuestAddr at = list + i * stride;
            g.put32(at + at64(vk::DescriptorSetLayoutBinding_binding), bindings[i].binding);
            g.put32(at + at64(vk::DescriptorSetLayoutBinding_descriptorType), bindings[i].type);
            g.put32(at + at64(vk::DescriptorSetLayoutBinding_descriptorCount), bindings[i].count);
            g.put32(at + at64(vk::DescriptorSetLayoutBinding_stageFlags), bindings[i].stages);
        }
        g.put32(info, vk::DescriptorSetLayoutCreateInfo_type);
        g.put32(info + at64(vk::DescriptorSetLayoutCreateInfo_bindingCount), static_cast<u32>(bindings.size()));
        g.put64(info + at64(vk::DescriptorSetLayoutCreateInfo_pBindings), list);
        const u64 handle = create(&VulkanManager::impl_vkCreateDescriptorSetLayout, info);
        g.rewind(mark);
        return handle;
    }
    u64 pipeline_layout(std::initializer_list<u64> sets, u32 push_stages, u32 push_bytes) {
        GuestThread& g = main();
        const usize mark = g.mark();
        const GuestAddr list = g.scratch(64), range = g.scratch(16), info = g.scratch(0x40);
        usize i = 0;
        for (const u64 set : sets) g.put64(list + 8 * i++, set);
        g.put32(range, push_stages);
        g.put32(range + 8, push_bytes);
        g.put32(info, vk::PipelineLayoutCreateInfo_type);
        g.put32(info + at64(vk::PipelineLayoutCreateInfo_setLayoutCount), static_cast<u32>(sets.size()));
        g.put64(info + at64(vk::PipelineLayoutCreateInfo_pSetLayouts), list);
        g.put32(info + at64(vk::PipelineLayoutCreateInfo_pushConstantRangeCount), push_bytes != 0 ? 1 : 0);
        g.put64(info + at64(vk::PipelineLayoutCreateInfo_pPushConstantRanges), push_bytes != 0 ? range : 0);
        const u64 handle = create(&VulkanManager::impl_vkCreatePipelineLayout, info);
        g.rewind(mark);
        return handle;
    }
    /// A pool of `sets` sets holding `sizes` ({type, count} pairs).
    u64 descriptor_pool(u32 sets, std::initializer_list<std::pair<u32, u32>> sizes, u32 flags = 0) {
        return descriptor_pool(main(), sets, sizes, flags);
    }
    u64 descriptor_pool(GuestThread& g, u32 sets, std::initializer_list<std::pair<u32, u32>> sizes, u32 flags) {
        const usize mark = g.mark();
        const GuestAddr list = g.scratch(sizes.size() * 8), info = g.scratch(0x40);
        usize i = 0;
        for (const auto& [type, count] : sizes) {
            g.put32(list + 8 * i, type);
            g.put32(list + 8 * i++ + 4, count);
        }
        g.put32(info, vk::DescriptorPoolCreateInfo_type);
        g.put32(info + at64(vk::DescriptorPoolCreateInfo_flags), flags);
        g.put32(info + at64(vk::DescriptorPoolCreateInfo_maxSets), sets);
        g.put32(info + at64(vk::DescriptorPoolCreateInfo_poolSizeCount), static_cast<u32>(sizes.size()));
        g.put64(info + at64(vk::DescriptorPoolCreateInfo_pPoolSizes), list);
        const u64 handle = create(g, &VulkanManager::impl_vkCreateDescriptorPool, info);
        g.rewind(mark);
        return handle;
    }
    /// VkCommandPoolCreateFlagBits: 1 transient, 2 reset individual buffers.
    u64 command_pool(u32 flags) {
        GuestThread& g = main();
        const usize mark = g.mark();
        const GuestAddr info = g.scratch(0x20);
        g.put32(info, 39);  // VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO
        g.put32(info + 16, flags);
        const u64 handle = create(&VulkanManager::impl_vkCreateCommandPool, info);
        g.rewind(mark);
        return handle;
    }
    std::vector<u64> command_buffers(u64 pool, u32 count) { return command_buffers(main(), pool, count); }
    std::vector<u64> command_buffers(GuestThread& g, u64 pool, u32 count, bool secondary = false) {
        const usize mark = g.mark();
        const GuestAddr info = g.scratch(0x20), out = g.scratch(count * 8);
        g.put32(info, 40);  // VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO
        g.put64(info + 16, pool);
        g.put32(info + 24, secondary ? 1 : 0);
        g.put32(info + 28, count);
        EXPECT_EQ(g.call(&VulkanManager::impl_vkAllocateCommandBuffers, {device, info, out}), 0u);
        std::vector<u64> handles(count);
        for (u32 i = 0; i < count; ++i) handles[i] = g.get64(out + i * 8);
        g.rewind(mark);
        return handles;
    }
    u64 fence(bool signaled) {
        GuestThread& g = main();
        const usize mark = g.mark();
        const GuestAddr info = g.scratch(0x20);
        g.put32(info, vk::FenceCreateInfo_type);
        g.put32(info + at64(vk::FenceCreateInfo_flags), signaled ? 1 : 0);
        const u64 handle = create(&VulkanManager::impl_vkCreateFence, info);
        g.rewind(mark);
        return handle;
    }
    /// A timeline semaphore at 0.
    u64 timeline() {
        GuestThread& g = main();
        const usize mark = g.mark();
        const GuestAddr type = g.scratch(0x20), info = g.scratch(0x20);
        g.put32(type, vk::SemaphoreTypeCreateInfo_type);
        g.put32(type + at64(vk::SemaphoreTypeCreateInfo_semaphoreType), vk::semaphore_type_timeline);
        g.put32(info, vk::SemaphoreCreateInfo_type);
        g.put64(info + at64(vk::SemaphoreCreateInfo_pNext), type);
        const u64 handle = create(&VulkanManager::impl_vkCreateSemaphore, info);
        g.rewind(mark);
        return handle;
    }
    u32 signal(GuestThread& g, u64 semaphore, u64 value) {
        const usize mark = g.mark();
        const GuestAddr info = g.scratch(0x20);
        g.put32(info, vk::SemaphoreSignalInfo_type);
        g.put64(info + at64(vk::SemaphoreSignalInfo_semaphore), semaphore);
        g.put64(info + at64(vk::SemaphoreSignalInfo_value), value);
        const u32 result = g.call(&VulkanManager::impl_vkSignalSemaphore, {device, info});
        g.rewind(mark);
        return result;
    }
    /// vkQueueSubmit of one batch of `commands`, signalling `fence`; it waits
    /// for `value` of the timeline semaphore `after`, when there is one.
    u32 submit(GuestThread& g, std::span<const u64> commands, u64 fence_handle, u64 after = 0, u64 value = 0) {
        const usize mark = g.mark();
        const GuestAddr list = g.scratch(commands.size() * 8), info = g.scratch(0x60);
        std::memcpy(g.host(list), commands.data(), commands.size_bytes());
        g.put32(info, vk::SubmitInfo_type);
        g.put32(info + at64(vk::SubmitInfo_commandBufferCount), static_cast<u32>(commands.size()));
        g.put64(info + at64(vk::SubmitInfo_pCommandBuffers), list);
        if (after != 0) {
            const GuestAddr values = g.scratch(0x40), semaphore = g.scratch(8), number = g.scratch(8), stage = g.scratch(4);
            g.put64(semaphore, after);
            g.put64(number, value);
            g.put32(stage, vk::stage_all);
            g.put32(values, vk::TimelineSemaphoreSubmitInfo_type);
            g.put32(values + at64(vk::TimelineSemaphoreSubmitInfo_waitSemaphoreValueCount), 1);
            g.put64(values + at64(vk::TimelineSemaphoreSubmitInfo_pWaitSemaphoreValues), number);
            g.put64(info + at64(vk::SubmitInfo_pNext), values);
            g.put32(info + at64(vk::SubmitInfo_waitSemaphoreCount), 1);
            g.put64(info + at64(vk::SubmitInfo_pWaitSemaphores), semaphore);
            g.put64(info + at64(vk::SubmitInfo_pWaitDstStageMask), stage);
        }
        const u32 result = g.call(&VulkanManager::impl_vkQueueSubmit, {queue, 1, info, fence_handle});
        g.rewind(mark);
        return result;
    }
    u32 wait(GuestThread& g, u64 fence_handle, u64 timeout = ~u64{0}) {
        const usize mark = g.mark();
        const GuestAddr list = g.scratch(8);
        g.put64(list, fence_handle);
        const u32 result = g.call(&VulkanManager::impl_vkWaitForFences, {device, 1, list, 1, timeout});
        g.rewind(mark);
        return result;
    }
    u32 reset(GuestThread& g, u64 fence_handle) {
        const usize mark = g.mark();
        const GuestAddr list = g.scratch(8);
        g.put64(list, fence_handle);
        const u32 result = g.call(&VulkanManager::impl_vkResetFences, {device, 1, list});
        g.rewind(mark);
        return result;
    }
    u32 wait_idle(GuestThread& g) { return g.call(&VulkanManager::impl_vkQueueWaitIdle, {queue}); }

    /// A colour render pass (clear, store, ending in @p final_layout) over
    /// @p view, and its framebuffer; with @p depth_view, a D32 view it clears
    /// and does not store. @p load is the colour attachment's load operation.
    u64 color_pass(u32 size, u64 view, u32 final_layout, u64& framebuffer, u64 depth_view = 0,
                   u32 load = vk::attachment_clear) {
        GuestThread& g = main();
        const usize mark = g.mark();
        const u32 attachments = depth_view != 0 ? 2 : 1;
        const GuestAddr attachment = g.scratch(2 * at64(vk::AttachmentDescription_size)), reference = g.scratch(16);
        const GuestAddr subpass = g.scratch(0x60);
        const GuestAddr info = g.scratch(0x60), views = g.scratch(16), frame = g.scratch(0x60);
        g.put32(attachment + at64(vk::AttachmentDescription_format), vk::vkformat_r8g8b8a8_unorm);
        g.put32(attachment + at64(vk::AttachmentDescription_samples), vk::sample_1);
        g.put32(attachment + at64(vk::AttachmentDescription_loadOp), load);
        g.put32(attachment + at64(vk::AttachmentDescription_storeOp), vk::attachment_store);
        g.put32(attachment + at64(vk::AttachmentDescription_stencilLoadOp), vk::attachment_load_discard);
        // Keeping contents is allowed; an undefined initial layout is not needed.
        if (load == vk::attachment_load_discard) {
            g.put32(attachment + at64(vk::AttachmentDescription_initialLayout), final_layout);
        }
        g.put32(attachment + at64(vk::AttachmentDescription_finalLayout), final_layout);
        g.put32(reference + 4, vk::layout_color_attachment);
        g.put32(subpass + at64(vk::SubpassDescription_pipelineBindPoint), vk::bind_graphics);
        g.put32(subpass + at64(vk::SubpassDescription_colorAttachmentCount), 1);
        g.put64(subpass + at64(vk::SubpassDescription_pColorAttachments), reference);
        if (depth_view != 0) {
            const GuestAddr depth = attachment + at64(vk::AttachmentDescription_size);
            g.put32(depth + at64(vk::AttachmentDescription_format), vk::vkformat_d32_sfloat);
            g.put32(depth + at64(vk::AttachmentDescription_samples), vk::sample_1);
            g.put32(depth + at64(vk::AttachmentDescription_loadOp), vk::attachment_clear);
            g.put32(depth + at64(vk::AttachmentDescription_storeOp), vk::attachment_store_discard);
            g.put32(depth + at64(vk::AttachmentDescription_stencilLoadOp), vk::attachment_load_discard);
            g.put32(depth + at64(vk::AttachmentDescription_stencilStoreOp), vk::attachment_store_discard);
            g.put32(depth + at64(vk::AttachmentDescription_finalLayout), vk::layout_depth_attachment);
            g.put32(reference + 8, 1);
            g.put32(reference + 12, vk::layout_depth_attachment);
            g.put64(subpass + at64(vk::SubpassDescription_pDepthStencilAttachment), reference + 8);
        }
        g.put32(info + at64(vk::RenderPassCreateInfo_sType), vk::RenderPassCreateInfo_type);
        g.put32(info + at64(vk::RenderPassCreateInfo_attachmentCount), attachments);
        g.put64(info + at64(vk::RenderPassCreateInfo_pAttachments), attachment);
        g.put32(info + at64(vk::RenderPassCreateInfo_subpassCount), 1);
        g.put64(info + at64(vk::RenderPassCreateInfo_pSubpasses), subpass);
        const u64 pass = create(&VulkanManager::impl_vkCreateRenderPass, info);
        g.put64(views, view);
        g.put64(views + 8, depth_view);
        g.put32(frame + at64(vk::FramebufferCreateInfo_sType), vk::FramebufferCreateInfo_type);
        g.put64(frame + at64(vk::FramebufferCreateInfo_renderPass), pass);
        g.put32(frame + at64(vk::FramebufferCreateInfo_attachmentCount), attachments);
        g.put64(frame + at64(vk::FramebufferCreateInfo_pAttachments), views);
        g.put32(frame + at64(vk::FramebufferCreateInfo_width), size);
        g.put32(frame + at64(vk::FramebufferCreateInfo_height), size);
        g.put32(frame + at64(vk::FramebufferCreateInfo_layers), 1);
        framebuffer = create(&VulkanManager::impl_vkCreateFramebuffer, frame);
        g.rewind(mark);
        return pass;
    }

    /// A triangle-list pipeline whose binding 0 is vec2 positions and binding
    /// 1 a vec4 per vertex, unless @p input says otherwise, with dynamic
    /// viewport and scissor; with @p depth, it tests against the pass's depth
    /// attachment (@p compare, a VkCompareOp) and writes it.
    u64 graphics_pipeline(u64 vs, u64 fs, u64 layout, u64 pass, bool depth = false, const GuestVertexInput& input = {},
                          u32 compare = vk::compare_always) {
        GuestThread& g = main();
        const usize mark = g.mark();
        const GuestAddr entry = g.scratch(8), stages = g.scratch(2 * vk::PipelineShaderStageCreateInfo_size.x64);
        std::memcpy(g.host(entry), "main", 5);
        for (u32 i = 0; i < 2; ++i) {
            const GuestAddr at = stages + i * at64(vk::PipelineShaderStageCreateInfo_size);
            g.put32(at + at64(vk::PipelineShaderStageCreateInfo_sType), vk::PipelineShaderStageCreateInfo_type);
            g.put32(at + at64(vk::PipelineShaderStageCreateInfo_stage), i ? vk::shader_stage_fragment : vk::shader_stage_vertex);
            g.put64(at + at64(vk::PipelineShaderStageCreateInfo_module), i ? fs : vs);
            g.put64(at + at64(vk::PipelineShaderStageCreateInfo_pName), entry);
        }
        const GuestAddr vi = g.scratch(0x40), vib = g.scratch(input.bindings.size() * 12);
        const GuestAddr via = g.scratch(input.attributes.size() * 16), ia = g.scratch(0x20);
        g.put32(vi + at64(vk::PipelineVertexInputStateCreateInfo_sType), vk::VertexInputStateCreateInfo_type);
        g.put32(vi + at64(vk::PipelineVertexInputStateCreateInfo_vertexBindingDescriptionCount),
                static_cast<u32>(input.bindings.size()));
        g.put64(vi + at64(vk::PipelineVertexInputStateCreateInfo_pVertexBindingDescriptions), vib);
        g.put32(vi + at64(vk::PipelineVertexInputStateCreateInfo_vertexAttributeDescriptionCount),
                static_cast<u32>(input.attributes.size()));
        g.put64(vi + at64(vk::PipelineVertexInputStateCreateInfo_pVertexAttributeDescriptions), via);
        for (usize i = 0; i < input.bindings.size(); ++i) {
            g.put32(vib + 12 * i + at64(vk::VertexInputBindingDescription_binding), input.bindings[i].binding);
            g.put32(vib + 12 * i + at64(vk::VertexInputBindingDescription_stride), input.bindings[i].stride);
        }
        for (usize i = 0; i < input.attributes.size(); ++i) {
            const auto& attribute = input.attributes[i];
            g.put32(via + 16 * i + at64(vk::VertexInputAttributeDescription_location), attribute.location);
            g.put32(via + 16 * i + at64(vk::VertexInputAttributeDescription_binding), attribute.binding);
            g.put32(via + 16 * i + at64(vk::VertexInputAttributeDescription_format), attribute.format);
            g.put32(via + 16 * i + at64(vk::VertexInputAttributeDescription_offset), attribute.offset);
        }
        g.put32(ia + at64(vk::PipelineInputAssemblyStateCreateInfo_sType), vk::InputAssemblyStateCreateInfo_type);
        g.put32(ia + at64(vk::PipelineInputAssemblyStateCreateInfo_topology), vk::topology_triangle_list);
        const GuestAddr vp = g.scratch(0x40), rs = g.scratch(0x60), ms = g.scratch(0x40), cb = g.scratch(0x40);
        const GuestAddr cba = g.scratch(0x30), dyn = g.scratch(0x30), dyn_list = g.scratch(8), info = g.scratch(0xA0);
        g.put32(vp + at64(vk::PipelineViewportStateCreateInfo_sType), vk::ViewportStateCreateInfo_type);
        g.put32(vp + at64(vk::PipelineViewportStateCreateInfo_viewportCount), 1);
        g.put32(vp + at64(vk::PipelineViewportStateCreateInfo_scissorCount), 1);
        g.put32(rs + at64(vk::PipelineRasterizationStateCreateInfo_sType), vk::RasterizationStateCreateInfo_type);
        g.put32(rs + at64(vk::PipelineRasterizationStateCreateInfo_cullMode), vk::cull_none);
        g.putf(rs + at64(vk::PipelineRasterizationStateCreateInfo_lineWidth), 1.0f);
        g.put32(ms + at64(vk::PipelineMultisampleStateCreateInfo_sType), vk::MultisampleStateCreateInfo_type);
        g.put32(ms + at64(vk::PipelineMultisampleStateCreateInfo_rasterizationSamples), vk::sample_1);
        g.put32(cb + at64(vk::PipelineColorBlendStateCreateInfo_sType), vk::ColorBlendStateCreateInfo_type);
        g.put32(cb + at64(vk::PipelineColorBlendStateCreateInfo_attachmentCount), 1);
        g.put64(cb + at64(vk::PipelineColorBlendStateCreateInfo_pAttachments), cba);
        g.put32(cba + at64(vk::PipelineColorBlendAttachmentState_colorWriteMask), 0xF);
        g.put32(dyn + at64(vk::PipelineDynamicStateCreateInfo_sType), vk::DynamicStateCreateInfo_type);
        g.put32(dyn + at64(vk::PipelineDynamicStateCreateInfo_dynamicStateCount), 2);
        g.put64(dyn + at64(vk::PipelineDynamicStateCreateInfo_pDynamicStates), dyn_list);
        g.put32(dyn_list, vk::dynamic_viewport);
        g.put32(dyn_list + 4, vk::dynamic_scissor);
        g.put32(info + at64(vk::GraphicsPipelineCreateInfo_sType), vk::GraphicsPipelineCreateInfo_type);
        g.put32(info + at64(vk::GraphicsPipelineCreateInfo_stageCount), 2);
        g.put64(info + at64(vk::GraphicsPipelineCreateInfo_pStages), stages);
        g.put64(info + at64(vk::GraphicsPipelineCreateInfo_pVertexInputState), vi);
        g.put64(info + at64(vk::GraphicsPipelineCreateInfo_pInputAssemblyState), ia);
        g.put64(info + at64(vk::GraphicsPipelineCreateInfo_pViewportState), vp);
        g.put64(info + at64(vk::GraphicsPipelineCreateInfo_pRasterizationState), rs);
        g.put64(info + at64(vk::GraphicsPipelineCreateInfo_pMultisampleState), ms);
        g.put64(info + at64(vk::GraphicsPipelineCreateInfo_pColorBlendState), cb);
        g.put64(info + at64(vk::GraphicsPipelineCreateInfo_pDynamicState), dyn);
        if (depth) {
            const GuestAddr ds = g.scratch(0x70);
            g.put32(ds, vk::DepthStencilStateCreateInfo_type);
            g.put32(ds + at64(vk::PipelineDepthStencilStateCreateInfo_depthTestEnable), 1);
            g.put32(ds + at64(vk::PipelineDepthStencilStateCreateInfo_depthWriteEnable), 1);
            g.put32(ds + at64(vk::PipelineDepthStencilStateCreateInfo_depthCompareOp), compare);
            g.put64(info + at64(vk::GraphicsPipelineCreateInfo_pDepthStencilState), ds);
        }
        g.put64(info + at64(vk::GraphicsPipelineCreateInfo_layout), layout);
        g.put64(info + at64(vk::GraphicsPipelineCreateInfo_renderPass), pass);
        g.put32(info + at64(vk::GraphicsPipelineCreateInfo_basePipelineIndex), ~0u);
        const GuestAddr out = g.scratch(8);
        EXPECT_EQ(g.call(&VulkanManager::impl_vkCreateGraphicsPipelines, {device, 0, 1, info, 0, out}), 0u);
        const u64 handle = g.get64(out);
        g.rewind(mark);
        return handle;
    }
    u64 compute_pipeline(u64 cs, u64 layout) {
        GuestThread& g = main();
        const usize mark = g.mark();
        const GuestAddr entry = g.scratch(8), info = g.scratch(0x80), out = g.scratch(8);
        std::memcpy(g.host(entry), "main", 5);
        g.put32(info + at64(vk::ComputePipelineCreateInfo_sType), vk::ComputePipelineCreateInfo_type);
        const GuestAddr stage = info + at64(vk::ComputePipelineCreateInfo_stage);
        g.put32(stage + at64(vk::PipelineShaderStageCreateInfo_sType), vk::PipelineShaderStageCreateInfo_type);
        g.put32(stage + at64(vk::PipelineShaderStageCreateInfo_stage), vk::shader_stage_compute);
        g.put64(stage + at64(vk::PipelineShaderStageCreateInfo_module), cs);
        g.put64(stage + at64(vk::PipelineShaderStageCreateInfo_pName), entry);
        g.put64(info + at64(vk::ComputePipelineCreateInfo_layout), layout);
        EXPECT_EQ(g.call(&VulkanManager::impl_vkCreateComputePipelines, {device, 0, 1, info, 0, out}), 0u);
        const u64 handle = g.get64(out);
        g.rewind(mark);
        return handle;
    }

    /// vkBeginCommandBuffer for one submission.
    u32 begin(GuestThread& g, u64 command) {
        const usize mark = g.mark();
        const GuestAddr info = g.scratch(0x20);
        g.put32(info, vk::CommandBufferBeginInfo_type);
        g.put32(info + at64(vk::CommandBufferBeginInfo_flags), vk::command_one_time);
        // Read for secondary command buffers only.
        const GuestAddr inheritance = g.scratch(0x40);
        g.put32(inheritance, vk::CommandBufferInheritanceInfo_type);
        g.put64(info + at64(vk::CommandBufferBeginInfo_pInheritanceInfo), inheritance);
        const u32 result = g.call(&VulkanManager::impl_vkBeginCommandBuffer, {command, info});
        g.rewind(mark);
        return result;
    }
    /// A global memory barrier over every stage and access.
    void full_barrier(GuestThread& g, u64 command) {
        const usize mark = g.mark();
        const GuestAddr info = g.scratch(0x20);
        g.put32(info, vk::MemoryBarrier_type);
        g.put32(info + at64(vk::MemoryBarrier_srcAccessMask), vk::access_memory_write);
        g.put32(info + at64(vk::MemoryBarrier_dstAccessMask), vk::access_memory_read | vk::access_memory_write);
        g.call(&VulkanManager::impl_vkCmdPipelineBarrier,
               {command, vk::stage_all, vk::stage_all, 0, 1, info, 0, 0, 0, 0});
        g.rewind(mark);
    }

    GuestMemory memory;
    VulkanManager manager;
    u64 device{0};
    u64 queue{0};

private:
    std::vector<std::unique_ptr<GuestThread>> m_threads;
};

/// Calls as an x86 or an x64 program makes them: structures in its layout,
/// arguments on its stack or in its registers. It has scratch memory of its
/// own, beside the threads'.
class GuestCaller {
public:
    static constexpr GuestAddr kBase = 0x9000000;
    static constexpr usize kBytes = 0x40000;

    GuestCaller(VulkanGuest& guest, bool wide) : v(guest), m_wide(wide), m_marshaler(guest.memory) {
        EXPECT_TRUE(v.memory.map_region(kBase, kBytes, MemoryProtection::ReadWrite).is_ok());
        if (wide) m_cpu.init_long_mode();
        else m_cpu.init_protected_mode();
        m_marshaler.attach_cpu(m_cpu);
        m_cpu.set_sp(kBase + kBytes - 0x1000);
        m_host = const_cast<Byte*>(v.memory.host_ptr(kBase, kBytes));
        EXPECT_NE(m_host, nullptr);
    }
    GuestCaller(const GuestCaller&) = delete;
    GuestCaller& operator=(const GuestCaller&) = delete;

    /// A 64-bit argument on both: a handle. Others are one word.
    struct Handle {
        u64 value;
    };
    using Arg = std::variant<u64, Handle>;
    template <class Method>
    u32 call(Method method, std::initializer_list<Arg> args) {
        if (m_wide) {
            u64* const registers[4] = {&m_cpu.gpr.rcx, &m_cpu.gpr.rdx, &m_cpu.gpr.r8, &m_cpu.gpr.r9};
            usize index = 0;
            for (const Arg& arg : args) {
                const u64 value = std::holds_alternative<u64>(arg) ? std::get<u64>(arg) : std::get<Handle>(arg).value;
                if (index < 4) *registers[index] = value;
                else put64(kBase + kBytes - 0x1000 + 0x28 + (index - 4) * 8, value);
                ++index;
            }
        } else {
            GuestAddr at = kBase + kBytes - 0x1000 + 4;
            for (const Arg& arg : args) {
                if (std::holds_alternative<Handle>(arg)) {
                    put64(at, std::get<Handle>(arg).value);
                    at += 8;
                } else {
                    put32(at, static_cast<u32>(std::get<u64>(arg)));
                    at += 4;
                }
            }
        }
        (v.manager.*method)(m_marshaler);
        return static_cast<u32>(m_cpu.gpr.rax);
    }

    [[nodiscard]] bool wide() const { return m_wide; }
    /// @p bytes of zeroed scratch, 16-byte aligned.
    GuestAddr scratch(usize bytes) {
        const GuestAddr at = kBase + m_used;
        m_used += (bytes + 15) & ~usize{15};
        EXPECT_LE(m_used, kBytes - 0x2000);
        std::memset(host(at), 0, bytes);
        return at;
    }
    [[nodiscard]] usize mark() const { return m_used; }
    void rewind(usize mark) { m_used = mark; }
    [[nodiscard]] Byte* host(GuestAddr at) const { return m_host + (at - kBase); }
    void put32(GuestAddr at, u32 value) const { std::memcpy(host(at), &value, 4); }
    void put64(GuestAddr at, u64 value) const { std::memcpy(host(at), &value, 8); }
    void putf(GuestAddr at, float value) const { std::memcpy(host(at), &value, 4); }
    void pointer(GuestAddr at, u64 value) const { std::memcpy(host(at), &value, m_wide ? 8 : 4); }

    VulkanGuest& v;

protected:
    const bool m_wide;
    usize m_used{0};

private:
    Byte* m_host{nullptr};
    cpu::CpuState m_cpu{};
    Marshaler m_marshaler;
};

}  // namespace vitreo::test
