/// @file test_vulkan.cpp
/// @brief Unit tests for the vulkan-1.dll loader and physical-device layer.
///
/// The entry points read their arguments through Marshaler, which pulls them
/// from the guest stack (x86 stdcall) or registers (x64). The fixture below
/// pushes arguments the same way a guest caller would, so these tests exercise
/// the real marshaling path rather than calling past it.

#include <gtest/gtest.h>

#include <bit>
#include <set>

#include <core/cpu/state/cpu_state.hpp>
#include <core/memory/guest_memory.hpp>
#include <graphics/metal/metal_device.hpp>
#include <graphics/metal/metal_submit_queue.hpp>
#include <vitreo/common.hpp>
#include <winapi/core/marshaler.hpp>
#include <winapi/graphics/vulkan/vulkan.hpp>
#include <windowing/model/hwnd_manager.hpp>
#include <winapi/graphics/vulkan/instance_layout.hpp>
#include <winapi/graphics/vulkan/command_stdcall.hpp>
#include <graphics/shaders/glsl_to_spirv.hpp>
#include "vulkan_test_view.hpp"

#include <mach/mach.h>
#include <pthread.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <thread>
#include <functional>
#include <array>
#include <cstring>
#include <string>
#include <vector>

using namespace vitreo;
using namespace vitreo::winapi;

class VulkanManagerTest : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(memory_.map_region(MEM_BASE, 0x10000,
                                       MemoryProtection::ReadWrite).is_ok());
        ASSERT_TRUE(memory_.map_region(STACK_BASE, 0x1000,
                                       MemoryProtection::ReadWrite).is_ok());
        cpu_.init_protected_mode();
        mgr_.set_memory(&memory_);
        mgr_.set_backend(::vitreo::graphics::MetalDevice::instance());
    }

    /// Lay out a 32-bit stdcall frame: ESP points at a return address, with
    /// arguments following at ESP+4. Mirrors what the guest pushes.
    void set_args(const std::vector<u32>& args) {
        const GuestAddr frame = STACK_BASE + 0x400;
        cpu_.set_sp(frame);
        (void)memory_.write_u32(frame, 0xDEADBEEF);  // return address
        for (usize index = 0; index < args.size(); ++index) {
            (void)memory_.write_u32(
                frame + 4 + static_cast<GuestAddr>(index * 4), args[index]);
        }
    }

    [[nodiscard]] Marshaler make_marshaler() {
        Marshaler m(memory_);
        m.attach_cpu(cpu_);
        return m;
    }

    [[nodiscard]] u32 read_u32(GuestAddr addr) {
        auto result = memory_.read_u32(addr);
        return result.is_ok() ? result.value() : 0xFFFFFFFFu;
    }

    /// vkCmdPipelineBarrier, every stage and access on both sides. A command
    /// after a render pass or a copy sees its writes only across one (spec
    /// "Synchronization and Cache Control"): nothing orders them implicitly.
    void full_barrier(u32 command) {
        namespace l = vulkan_instance_layout;
        constexpr GuestAddr barrier = MEM_BASE + 0xF80;
        (void)memory_.write_u32(barrier + l::MemoryBarrier_sType.x86, l::MemoryBarrier_type);
        (void)memory_.write_u32(barrier + l::MemoryBarrier_pNext.x86, 0);
        (void)memory_.write_u32(barrier + l::MemoryBarrier_srcAccessMask.x86, l::access_memory_write);
        (void)memory_.write_u32(barrier + l::MemoryBarrier_dstAccessMask.x86,
                                l::access_memory_read | l::access_memory_write);
        set_args({command, l::stage_all, l::stage_all, 0, 1, barrier, 0, 0, 0, 0});
        auto m = make_marshaler();
        mgr_.impl_vkCmdPipelineBarrier(m);
    }
    [[nodiscard]] u32 return_value() const {
        return static_cast<u32>(cpu_.gpr.rax & 0xFFFFFFFFu);
    }

    void write_ansi(GuestAddr addr, const std::string& text) {
        (void)memory_.write_bytes(addr,
                                  reinterpret_cast<const Byte*>(text.c_str()),
                                  text.size() + 1);
    }

    [[nodiscard]] u32 create_instance() {
        constexpr GuestAddr info = STRUCT_ADDR + 0x800;
        constexpr GuestAddr output = OUT_ADDR + 0x80;
        (void)memory_.write_u32(info, vulkan_instance_layout::InstanceCreateInfo_type);
        set_args({info, 0, output});
        auto m = make_marshaler();
        mgr_.impl_vkCreateInstance(m);
        EXPECT_EQ(return_value(), VK_SUCCESS);
        return read_u32(output);
    }

    /// The physical-device handle the manager hands out, discovered the same
    /// way a guest would rather than hard-coded from the implementation.
    [[nodiscard]] u32 physical_device() {
        (void)memory_.write_u32(OUT_ADDR, 1);
        set_args({create_instance(), OUT_ADDR, STRUCT_ADDR});
        auto m = make_marshaler();
        mgr_.impl_vkEnumeratePhysicalDevices(m);
        return read_u32(STRUCT_ADDR);
    }

    [[nodiscard]] bool create_device(bool robust_buffer_access = false) {
        namespace l = vulkan_instance_layout;
        GuestAddr info = 0;
        if (robust_buffer_access) {
            info = STRUCT_ADDR;
            const GuestAddr features = STRUCT_ADDR + 0x80;
            const std::vector<u8> zero(0x80 + l::PhysicalDeviceFeatures_size.x86, 0);
            (void)memory_.write_bytes(info, zero.data(), zero.size());
            (void)memory_.write_u32(info, l::DeviceCreateInfo_type);
            (void)memory_.write_u32(info + l::DeviceCreateInfo_pEnabledFeatures.x86, static_cast<u32>(features));
            (void)memory_.write_u32(features + l::PhysicalDeviceFeatures_robustBufferAccess.x86, 1);
        }
        set_args({physical_device(), static_cast<u32>(info), 0, OUT_ADDR});
        auto m = make_marshaler();
        mgr_.impl_vkCreateDevice(m);
        device_handle_ = read_u32(OUT_ADDR);
        return return_value() == VK_SUCCESS && device_handle_ != 0;
    }

    void run_guest_clear_test(bool wide, u32 format = vulkan_instance_layout::format_rgba8) {
        namespace layout = vulkan_instance_layout;
        ASSERT_TRUE(create_device());
        const u64 memory = allocate_memory(4096);
        const u64 image = create_image(4, 2, format, true,
                                       layout::image_transfer_dst | layout::image_color_attachment);
        ASSERT_TRUE(bind_image(image, memory, 256));
        const auto mapped = map_memory(memory, 0, 4096);
        ASSERT_NE(mapped, 0u);
        const u64 command = allocate_command_buffer(create_command_pool());
        ASSERT_NE(command, 0u);
        if (wide) cpu_.init_long_mode();
        const auto args = [&](std::vector<u32> x86, std::initializer_list<u64> x64) {
            if (!wide) {
                set_args(x86);
                return;
            }
            const GuestAddr stack = STACK_BASE + 0x400;
            cpu_.set_sp(stack);
            const std::array<u64*, 4> registers{
                &cpu_.gpr.rcx, &cpu_.gpr.rdx, &cpu_.gpr.r8, &cpu_.gpr.r9};
            usize index = 0;
            for (const auto value : x64) {
                if (index < registers.size()) *registers[index] = value;
                else ASSERT_TRUE(memory_.write_u64(stack + 0x28 + (index - 4) * 8, value).is_ok());
                ++index;
            }
        };
        constexpr GuestAddr info = STRUCT_ADDR + 0x400;
        constexpr GuestAddr ranges = info + 64;
        constexpr GuestAddr color_address = ranges + 64;
        constexpr GuestAddr commands = color_address + 64;
        ASSERT_TRUE(memory_.write_u32(info, layout::CommandBufferBeginInfo_type).is_ok());
        ASSERT_TRUE(memory_.write_u32(info + layout::CommandBufferBeginInfo_flags(wide), layout::command_one_time).is_ok());
        args({static_cast<u32>(command), info}, {command, info});
        auto m = make_marshaler();
        mgr_.impl_vkBeginCommandBuffer(m);
        ASSERT_EQ(return_value(), VK_SUCCESS);
        const std::array<float, 4> color{1.f, 0.f, 0.f, 1.f};
        ASSERT_TRUE(memory_.write_bytes(color_address, reinterpret_cast<const Byte*>(color.data()), sizeof(color)).is_ok());
        ASSERT_TRUE(memory_.write_u32(ranges + layout::ImageSubresourceRange_aspectMask(wide), layout::aspect_color).is_ok());
        ASSERT_TRUE(memory_.write_u32(ranges + layout::ImageSubresourceRange_levelCount(wide), layout::remaining_mips).is_ok());
        ASSERT_TRUE(memory_.write_u32(ranges + layout::ImageSubresourceRange_layerCount(wide), layout::remaining_layers).is_ok());
        constexpr GuestAddr barrier = info + 512;
        ASSERT_TRUE(memory_.write_u32(barrier, layout::ImageMemoryBarrier_type).is_ok());
        ASSERT_TRUE(memory_.write_u32(barrier + layout::ImageMemoryBarrier_newLayout(wide), layout::layout_general).is_ok());
        ASSERT_TRUE(memory_.write_u32(barrier + layout::ImageMemoryBarrier_dstAccessMask(wide), layout::access_transfer_write).is_ok());
        ASSERT_TRUE(memory_.write_u32(barrier + layout::ImageMemoryBarrier_srcQueueFamilyIndex(wide), layout::queue_ignored).is_ok());
        ASSERT_TRUE(memory_.write_u32(barrier + layout::ImageMemoryBarrier_dstQueueFamilyIndex(wide), layout::queue_ignored).is_ok());
        ASSERT_TRUE(memory_.write_u64(barrier + layout::ImageMemoryBarrier_image(wide), image).is_ok());
        const auto barrier_range = barrier + layout::ImageMemoryBarrier_subresourceRange(wide);
        ASSERT_TRUE(memory_.write_u32(barrier_range + layout::ImageSubresourceRange_aspectMask(wide), layout::aspect_color).is_ok());
        ASSERT_TRUE(memory_.write_u32(barrier_range + layout::ImageSubresourceRange_levelCount(wide), 1).is_ok());
        ASSERT_TRUE(memory_.write_u32(barrier_range + layout::ImageSubresourceRange_layerCount(wide), 1).is_ok());
        args({static_cast<u32>(command), layout::stage_top, layout::stage_transfer, 0, 0, 0, 0, 0, 1, barrier},
             {command, layout::stage_top, layout::stage_transfer, 0, 0, 0, 0, 0, 1, barrier});
        mgr_.impl_vkCmdPipelineBarrier(m);
        args({static_cast<u32>(command), static_cast<u32>(image), static_cast<u32>(image >> 32),
                  layout::layout_general, color_address, 1, ranges},
             {command, image, layout::layout_general, color_address, 1, ranges});
        mgr_.impl_vkCmdClearColorImage(m);
        args({static_cast<u32>(command)}, {command});
        mgr_.impl_vkEndCommandBuffer(m);
        ASSERT_EQ(return_value(), VK_SUCCESS);
        EXPECT_EQ(read_u32(mapped + 256), 0u);
        EXPECT_EQ(read_u32(mapped + 512), 0u);

        args({static_cast<u32>(device_handle_), 0, 0, OUT_ADDR}, {device_handle_, 0, 0, OUT_ADDR});
        mgr_.impl_vkGetDeviceQueue(m);
        const u32 queue = read_u32(OUT_ADDR);
        ASSERT_NE(queue, 0u);
        constexpr GuestAddr submit = info + 256;
        ASSERT_TRUE(m.write_ptr(commands, command).is_ok());
        ASSERT_TRUE(memory_.write_u32(submit, layout::SubmitInfo_type).is_ok());
        ASSERT_TRUE(memory_.write_u32(submit + layout::SubmitInfo_commandBufferCount(wide), 1).is_ok());
        ASSERT_TRUE(m.write_ptr(submit + layout::SubmitInfo_pCommandBuffers(wide), commands).is_ok());
        constexpr GuestAddr fence_info = submit + 64;
        ASSERT_TRUE(memory_.write_u32(fence_info, layout::FenceCreateInfo_type).is_ok());
        args({static_cast<u32>(device_handle_), fence_info, 0, OUT_ADDR}, {device_handle_, fence_info, 0, OUT_ADDR});
        mgr_.impl_vkCreateFence(m);
        ASSERT_EQ(return_value(), VK_SUCCESS);
        const auto fence = memory_.read_u64(OUT_ADDR).value();
        args({queue, 1, submit, static_cast<u32>(fence), static_cast<u32>(fence >> 32)}, {queue, 1, submit, fence});
        mgr_.impl_vkQueueSubmit(m);
        ASSERT_EQ(return_value(), VK_SUCCESS);
        // Submission is asynchronous: wait on the fence before reading.
        constexpr GuestAddr fence_list = fence_info + 64;
        ASSERT_TRUE(memory_.write_u64(fence_list, fence).is_ok());
        args({static_cast<u32>(device_handle_), 1, fence_list, 1, 0xFFFFFFFFu, 0xFFFFFFFFu},
             {device_handle_, 1, fence_list, 1, ~0ull});
        mgr_.impl_vkWaitForFences(m);
        ASSERT_EQ(return_value(), VK_SUCCESS);
        args({static_cast<u32>(device_handle_), static_cast<u32>(fence), static_cast<u32>(fence >> 32)}, {device_handle_, fence});
        mgr_.impl_vkGetFenceStatus(m);
        EXPECT_EQ(return_value(), VK_SUCCESS);
        const u32 expected = format == layout::vkformat_r8_unorm ? 0xffffffffu : 0xff0000ffu;
        EXPECT_EQ(read_u32(mapped + 256), expected);
        EXPECT_EQ(read_u32(mapped + 512), expected);
        args({queue, 1, submit, 0, 0}, {queue, 1, submit, 0});
        mgr_.impl_vkQueueSubmit(m);
        EXPECT_EQ(return_value(), layout::validation_failed);
    }

    [[nodiscard]] u64 create_command_pool() {
        std::vector<u8> info(32, 0);
        (void)memory_.write_bytes(STRUCT_ADDR, info.data(), info.size());
        set_args({static_cast<u32>(device_handle_), STRUCT_ADDR, 0, OUT_ADDR});
        auto m = make_marshaler();
        mgr_.impl_vkCreateCommandPool(m);
        if (return_value() != VK_SUCCESS) return 0;
        auto handle = memory_.read_u64(OUT_ADDR);
        return handle.is_ok() ? handle.value() : 0;
    }

    [[nodiscard]] u64 allocate_command_buffer(u64 pool) {
        // VkCommandBufferAllocateInfo on 32-bit: sType +0, pNext +4,
        // commandPool +8 (64-bit, 8-aligned), level +16, count +20.
        std::vector<u8> info(32, 0);
        (void)memory_.write_bytes(STRUCT_ADDR, info.data(), info.size());
        (void)memory_.write_u64(STRUCT_ADDR + 8, pool);
        (void)memory_.write_u32(STRUCT_ADDR + 20, 1);  // commandBufferCount

        set_args({static_cast<u32>(device_handle_), STRUCT_ADDR, OUT_ADDR});
        auto m = make_marshaler();
        mgr_.impl_vkAllocateCommandBuffers(m);
        if (return_value() != VK_SUCCESS) return 0;
        return read_u32(OUT_ADDR);
    }

    /// Memory type 1 (HOST_VISIBLE | HOST_COHERENT) unless `type` names the
    /// device-local type 0 that optimal images are placed in.
    [[nodiscard]] u64 allocate_memory(u64 size, GuestAddr chain = 0, u32 type = 1) {
        // VkMemoryAllocateInfo on 32-bit: sType +0, pNext +4,
        // allocationSize +8 (64-bit, 8-aligned), memoryTypeIndex +16.
        std::vector<u8> info(32, 0);
        (void)memory_.write_bytes(STRUCT_ADDR, info.data(), info.size());
        (void)memory_.write_u32(STRUCT_ADDR, vulkan_instance_layout::MemoryAllocateInfo_type);
        (void)memory_.write_u32(STRUCT_ADDR + 4, static_cast<u32>(chain));
        (void)memory_.write_u64(STRUCT_ADDR + 8, size);
        (void)memory_.write_u32(STRUCT_ADDR + 16, type);

        set_args({static_cast<u32>(device_handle_), STRUCT_ADDR, 0, OUT_ADDR});
        auto m = make_marshaler();
        mgr_.impl_vkAllocateMemory(m);
        if (return_value() != VK_SUCCESS) return 0;
        auto handle = memory_.read_u64(OUT_ADDR);
        return handle.is_ok() ? handle.value() : 0;
    }

    /// vkMapMemory takes three 64-bit values, so on x86 each occupies two
    /// stack slots and everything after shifts accordingly.
    [[nodiscard]] GuestAddr map_memory(u64 memory_handle, u64 offset, u64 size) {
        set_args({static_cast<u32>(device_handle_),
                  static_cast<u32>(memory_handle & 0xFFFFFFFFu),
                  static_cast<u32>(memory_handle >> 32),
                  static_cast<u32>(offset & 0xFFFFFFFFu),
                  static_cast<u32>(offset >> 32),
                  static_cast<u32>(size & 0xFFFFFFFFu),
                  static_cast<u32>(size >> 32),
                  0,          // flags
                  OUT_ADDR});  // ppData
        auto m = make_marshaler();
        mgr_.impl_vkMapMemory(m);
        if (return_value() != VK_SUCCESS) return 0;
        return static_cast<GuestAddr>(read_u32(OUT_ADDR));
    }

    [[nodiscard]] u64 create_buffer(u64 size, u32 usage = 0) {
        // VkBufferCreateInfo on 32-bit: sType +0, pNext +4, flags +8,
        // pad +12, size +16 (64-bit, 8-aligned), usage +24.
        std::vector<u8> info(48, 0);
        (void)memory_.write_bytes(STRUCT_ADDR, info.data(), info.size());
        (void)memory_.write_u64(STRUCT_ADDR + 16, size);
        (void)memory_.write_u32(STRUCT_ADDR + 24, usage);

        set_args({static_cast<u32>(device_handle_), STRUCT_ADDR, 0, OUT_ADDR});
        auto m = make_marshaler();
        mgr_.impl_vkCreateBuffer(m);
        if (return_value() != VK_SUCCESS) return 0;
        auto handle = memory_.read_u64(OUT_ADDR);
        return handle.is_ok() ? handle.value() : 0;
    }

    [[nodiscard]] bool bind_buffer(u64 buffer, u64 memory_handle, u64 offset) {
        set_args({static_cast<u32>(device_handle_),
                  static_cast<u32>(buffer & 0xFFFFFFFFu),
                  static_cast<u32>(buffer >> 32),
                  static_cast<u32>(memory_handle & 0xFFFFFFFFu),
                  static_cast<u32>(memory_handle >> 32),
                  static_cast<u32>(offset & 0xFFFFFFFFu),
                  static_cast<u32>(offset >> 32)});
        auto m = make_marshaler();
        mgr_.impl_vkBindBufferMemory(m);
        return return_value() == VK_SUCCESS;
    }

    /// VkImageCreateInfo on 32-bit: sType 0, pNext 4, flags 8, imageType 12,
    /// format 16, extent 20..31, mipLevels 32, arrayLayers 36, samples 40,
    /// tiling 44, usage 48.
    [[nodiscard]] u64 create_image(u32 width, u32 height, u32 vk_format,
                                   bool linear, u32 usage = vulkan_instance_layout::image_transfer_dst,
                                   u32 flags = 0) {
        namespace layout = vulkan_instance_layout;
        std::vector<u8> info(80, 0);
        (void)memory_.write_bytes(STRUCT_ADDR, info.data(), info.size());
        (void)memory_.write_u32(STRUCT_ADDR + layout::ImageCreateInfo_sType(false), layout::ImageCreateInfo_type);
        (void)memory_.write_u32(STRUCT_ADDR + layout::ImageCreateInfo_flags(false), flags);
        (void)memory_.write_u32(STRUCT_ADDR + layout::ImageCreateInfo_imageType(false), layout::image_type_2d);
        (void)memory_.write_u32(STRUCT_ADDR + layout::ImageCreateInfo_samples(false), layout::sample_1);
        (void)memory_.write_u32(STRUCT_ADDR + 16, vk_format);
        (void)memory_.write_u32(STRUCT_ADDR + 20, width);
        (void)memory_.write_u32(STRUCT_ADDR + 24, height);
        (void)memory_.write_u32(STRUCT_ADDR + 28, 1);   // extent.depth
        (void)memory_.write_u32(STRUCT_ADDR + 32, 1);   // mipLevels
        (void)memory_.write_u32(STRUCT_ADDR + 36, 1);   // arrayLayers
        (void)memory_.write_u32(STRUCT_ADDR + 44, linear ? 1u : 0u);  // tiling
        (void)memory_.write_u32(STRUCT_ADDR + 48, usage);

        set_args({static_cast<u32>(device_handle_), STRUCT_ADDR, 0, OUT_ADDR});
        auto m = make_marshaler();
        mgr_.impl_vkCreateImage(m);
        if (return_value() != VK_SUCCESS) return 0;
        auto handle = memory_.read_u64(OUT_ADDR);
        return handle.is_ok() ? handle.value() : 0;
    }

    [[nodiscard]] bool bind_image(u64 image, u64 memory_handle, u64 offset) {
        set_args({static_cast<u32>(device_handle_),
                  static_cast<u32>(image & 0xFFFFFFFFu),
                  static_cast<u32>(image >> 32),
                  static_cast<u32>(memory_handle & 0xFFFFFFFFu),
                  static_cast<u32>(memory_handle >> 32),
                  static_cast<u32>(offset & 0xFFFFFFFFu),
                  static_cast<u32>(offset >> 32)});
        auto m = make_marshaler();
        mgr_.impl_vkBindImageMemory(m);
        return return_value() == VK_SUCCESS;
    }

    [[nodiscard]] u64 create_image_view(u64 image, u32 usage_override = 0,
                                        u32 format = vulkan_instance_layout::format_bgra8) {
        namespace layout = vulkan_instance_layout;
        constexpr auto address = STRUCT_ADDR + 0x200;
        std::vector<u8> info(80, 0);
        (void)memory_.write_bytes(address, info.data(), info.size());
        (void)memory_.write_u32(address + layout::ImageViewCreateInfo_sType(false), layout::ImageViewCreateInfo_type);
        (void)memory_.write_u64(address + layout::ImageViewCreateInfo_image(false), image);
        (void)memory_.write_u32(address + layout::ImageViewCreateInfo_viewType(false), layout::image_view_type_2d);
        (void)memory_.write_u32(address + layout::ImageViewCreateInfo_format(false), format);
        const auto range = address + layout::ImageViewCreateInfo_subresourceRange(false);
        (void)memory_.write_u32(range + layout::ImageSubresourceRange_aspectMask(false), layout::aspect_color);
        (void)memory_.write_u32(range + layout::ImageSubresourceRange_levelCount(false), layout::remaining_mips);
        (void)memory_.write_u32(range + layout::ImageSubresourceRange_layerCount(false), layout::remaining_layers);
        if (usage_override) {
            constexpr auto chain = address + 0x100;
            (void)memory_.write_u32(address + layout::ImageViewCreateInfo_pNext(false), chain);
            (void)memory_.write_u32(chain + layout::ImageViewUsageCreateInfo_sType(false), layout::ImageViewUsageCreateInfo_type);
            (void)memory_.write_u32(chain + layout::ImageViewUsageCreateInfo_pNext(false), 0);
            (void)memory_.write_u32(chain + layout::ImageViewUsageCreateInfo_usage(false), usage_override);
        }

        set_args({static_cast<u32>(device_handle_), STRUCT_ADDR + 0x200, 0,
                  OUT_ADDR});
        auto m = make_marshaler();
        mgr_.impl_vkCreateImageView(m);
        if (return_value() != VK_SUCCESS) return 0;
        auto handle = memory_.read_u64(OUT_ADDR);
        return handle.is_ok() ? handle.value() : 0;
    }

    u64 device_handle_{0};

    /// What a thread needs to record draws: created by the calling test.
    struct RecordingScene {
        u64 pass{0}, framebuffer{0}, pipeline{0}, pipeline_layout{0}, vertices{0};
        u32 size{0};
    };

    /// Records `rounds` command buffers of `draws` draws on each of `threads`
    /// threads at once, as an engine does: every thread has its own command
    /// pool, descriptor pool and guest stack, and allocates, writes and binds a
    /// new descriptor set for each draw. Returns the threads' command buffers
    /// (their last recording), empty when a call failed; `ms` is the wall time.
    /// With `draws_per_pass` the draws are split over render passes, with a
    /// pipeline barrier and a buffer fill between them.
    [[nodiscard]] std::vector<u32> record_on_threads(const RecordingScene& scene, u32 threads, u32 rounds, u32 draws,
                                                     double& ms, u32 draws_per_pass = ~0u) {
        namespace l = vulkan_instance_layout;
        const u32 dev = static_cast<u32>(device_handle_);
        const auto lo = [](u64 v) { return static_cast<u32>(v); };
        const auto hi = [](u64 v) { return static_cast<u32>(v >> 32); };
        const auto put32 = [&](GuestAddr at, u32 v) { (void)memory_.write_u32(at, v); };
        const auto put64 = [&](GuestAddr at, u64 v) { (void)memory_.write_u64(at, v); };
        const auto call = [&](std::initializer_list<u64> args, auto method) {
            set_args(std::vector<u32>(args.begin(), args.end()));
            auto m = make_marshaler();
            (mgr_.*method)(m);
            return return_value();
        };
        // One storage buffer per set.
        const u64 host = allocate_memory(4096);
        const u64 storage = create_buffer(1024, l::buffer_storage_usage);
        const u64 filled = create_buffer(256, l::buffer_transfer_dst);
        if (!storage || !bind_buffer(storage, host, 0) || !filled || !bind_buffer(filled, host, 2048)) return {};
        constexpr GuestAddr base = 0x200000, step = 0x4000;
        const std::vector<u8> zero(step, 0);
        struct Worker {
            GuestAddr at{0};
            u32 command{0};
            u64 descriptor_pool{0};
        };
        std::vector<Worker> workers(threads);
        u64 set_layout = 0, sets_layout = 0;
        for (u32 t = 0; t < threads; ++t) {
            auto& w = workers[t];
            w.at = base + t * step;
            if (!memory_.is_mapped(w.at) && memory_.map_region(w.at, step, MemoryProtection::ReadWrite).is_err()) return {};
            (void)memory_.write_bytes(w.at, zero.data(), zero.size());
            if (!set_layout) {
                const GuestAddr binding = w.at + 0x40, layouts = w.at + 0x80, info = w.at + 0xC0;
                put32(binding + l::DescriptorSetLayoutBinding_descriptorType.x86, l::descriptor_storage_buffer);
                put32(binding + l::DescriptorSetLayoutBinding_descriptorCount.x86, 1);
                put32(binding + l::DescriptorSetLayoutBinding_stageFlags.x86, l::shader_stage_fragment);
                put32(w.at + l::DescriptorSetLayoutCreateInfo_sType.x86, l::DescriptorSetLayoutCreateInfo_type);
                put32(w.at + l::DescriptorSetLayoutCreateInfo_bindingCount.x86, 1);
                put32(w.at + l::DescriptorSetLayoutCreateInfo_pBindings.x86, binding);
                if (call({dev, w.at, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateDescriptorSetLayout) != VK_SUCCESS) return {};
                set_layout = memory_.read_u64(OUT_ADDR).value();
                put64(layouts, set_layout);
                put32(info, l::PipelineLayoutCreateInfo_type);
                put32(info + l::PipelineLayoutCreateInfo_setLayoutCount.x86, 1);
                put32(info + l::PipelineLayoutCreateInfo_pSetLayouts.x86, layouts);
                if (call({dev, info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreatePipelineLayout) != VK_SUCCESS) return {};
                sets_layout = memory_.read_u64(OUT_ADDR).value();
                (void)memory_.write_bytes(w.at, zero.data(), zero.size());
            }
            const GuestAddr sizes = w.at + 0x40;
            put32(sizes, l::descriptor_storage_buffer);
            put32(sizes + 4, draws);
            put32(w.at + l::DescriptorPoolCreateInfo_sType.x86, l::DescriptorPoolCreateInfo_type);
            put32(w.at + l::DescriptorPoolCreateInfo_maxSets.x86, draws);
            put32(w.at + l::DescriptorPoolCreateInfo_poolSizeCount.x86, 1);
            put32(w.at + l::DescriptorPoolCreateInfo_pPoolSizes.x86, sizes);
            if (call({dev, w.at, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateDescriptorPool) != VK_SUCCESS) return {};
            w.descriptor_pool = memory_.read_u64(OUT_ADDR).value();
            (void)memory_.write_bytes(w.at, zero.data(), zero.size());
            w.command = static_cast<u32>(allocate_command_buffer(create_command_pool()));
            if (!w.command) return {};
        }
        std::atomic<bool> go{false}, failed{false};
        std::vector<std::thread> running;
        for (const Worker w : workers) {
            running.emplace_back([&, w] {
                cpu::CpuState cpu;
                cpu.init_protected_mode();
                Marshaler m(memory_);
                m.attach_cpu(cpu);
                const auto run = [&](std::initializer_list<u64> args, auto method) {
                    const GuestAddr frame = w.at + 0x3800;
                    cpu.set_sp(frame);
                    GuestAddr at = frame + 4;
                    for (const u64 arg : args) { put32(at, static_cast<u32>(arg)); at += 4; }
                    (mgr_.*method)(m);
                    return static_cast<u32>(cpu.gpr.rax);
                };
                const GuestAddr begin = w.at, clears = w.at + 0x40, pass = w.at + 0x80, viewport = w.at + 0x100;
                const GuestAddr scissor = w.at + 0x140, list = w.at + 0x180, offsets = w.at + 0x1C0, push = w.at + 0x200;
                const GuestAddr alloc = w.at + 0x240, layouts = w.at + 0x280, set = w.at + 0x2C0, write = w.at + 0x300;
                const GuestAddr buffer = w.at + 0x380;
                put32(begin, l::CommandBufferBeginInfo_type);
                put32(pass + l::RenderPassBeginInfo_sType.x86, l::RenderPassBeginInfo_type);
                put64(pass + l::RenderPassBeginInfo_renderPass.x86, scene.pass);
                put64(pass + l::RenderPassBeginInfo_framebuffer.x86, scene.framebuffer);
                const GuestAddr extent = pass + l::RenderPassBeginInfo_renderArea.x86 + l::Rect2D_extent.x86;
                put32(extent + l::Extent2D_width.x86, scene.size);
                put32(extent + l::Extent2D_height.x86, scene.size);
                put32(pass + l::RenderPassBeginInfo_clearValueCount.x86, 1);
                put32(pass + l::RenderPassBeginInfo_pClearValues.x86, clears);
                put32(viewport + 8, std::bit_cast<u32>(static_cast<float>(scene.size)));
                put32(viewport + 12, std::bit_cast<u32>(static_cast<float>(scene.size)));
                put32(viewport + 20, std::bit_cast<u32>(1.0f));
                put32(scissor + 8, scene.size);
                put32(scissor + 12, scene.size);
                put64(list, scene.vertices);
                for (u32 i = 0; i < 4; ++i) put32(push + i * 4, std::bit_cast<u32>(1.0f));
                put64(layouts, set_layout);
                put32(alloc + l::DescriptorSetAllocateInfo_sType.x86, l::DescriptorSetAllocateInfo_type);
                put64(alloc + l::DescriptorSetAllocateInfo_descriptorPool.x86, w.descriptor_pool);
                put32(alloc + l::DescriptorSetAllocateInfo_descriptorSetCount.x86, 1);
                put32(alloc + l::DescriptorSetAllocateInfo_pSetLayouts.x86, layouts);
                put64(buffer + l::DescriptorBufferInfo_buffer.x86, storage);
                put64(buffer + l::DescriptorBufferInfo_range.x86, 1024);
                put32(write + l::WriteDescriptorSet_sType.x86, l::WriteDescriptorSet_type);
                put32(write + l::WriteDescriptorSet_descriptorCount.x86, 1);
                put32(write + l::WriteDescriptorSet_descriptorType.x86, l::descriptor_storage_buffer);
                put32(write + l::WriteDescriptorSet_pBufferInfo.x86, buffer);
                while (!go.load(std::memory_order_acquire)) std::this_thread::yield();
                for (u32 round = 0; round < rounds && !failed.load(std::memory_order_relaxed); ++round) {
                    bool ok = run({dev, lo(w.descriptor_pool), hi(w.descriptor_pool), 0},
                                  &VulkanManager::impl_vkResetDescriptorPool) == VK_SUCCESS;
                    ok = ok && run({w.command, begin}, &VulkanManager::impl_vkBeginCommandBuffer) == VK_SUCCESS;
                    (void)run({w.command, pass, l::subpass_inline}, &VulkanManager::impl_vkCmdBeginRenderPass);
                    (void)run({w.command, 0, 1, viewport}, &VulkanManager::impl_vkCmdSetViewport);
                    (void)run({w.command, 0, 1, scissor}, &VulkanManager::impl_vkCmdSetScissor);
                    for (u32 draw = 0; ok && draw < draws; ++draw) {
                        if (draw && draw % draws_per_pass == 0) {
                            (void)run({w.command}, &VulkanManager::impl_vkCmdEndRenderPass);
                            (void)run({w.command, l::stage_all, l::stage_all, 0, 0, 0, 0, 0, 0, 0},
                                      &VulkanManager::impl_vkCmdPipelineBarrier);
                            (void)run({w.command, lo(filled), hi(filled), 0, 0, 256, 0, 0},
                                      &VulkanManager::impl_vkCmdFillBuffer);
                            (void)run({w.command, pass, l::subpass_inline}, &VulkanManager::impl_vkCmdBeginRenderPass);
                        }
                        ok = run({dev, alloc, set}, &VulkanManager::impl_vkAllocateDescriptorSets) == VK_SUCCESS;
                        put64(write + l::WriteDescriptorSet_dstSet.x86, memory_.read_u64(set).value());
                        (void)run({dev, 1, write, 0, 0}, &VulkanManager::impl_vkUpdateDescriptorSets);
                        (void)run({w.command, l::bind_graphics, lo(sets_layout), hi(sets_layout), 0, 1, set, 0, 0},
                                  &VulkanManager::impl_vkCmdBindDescriptorSets);
                        (void)run({w.command, lo(scene.pipeline_layout), hi(scene.pipeline_layout),
                                   l::shader_stage_fragment, 0, 16, push}, &VulkanManager::impl_vkCmdPushConstants);
                        (void)run({w.command, l::bind_graphics, lo(scene.pipeline), hi(scene.pipeline)},
                                  &VulkanManager::impl_vkCmdBindPipeline);
                        (void)run({w.command, 0, 1, list, offsets}, &VulkanManager::impl_vkCmdBindVertexBuffers);
                        (void)run({w.command, 3, 1, 0, 0}, &VulkanManager::impl_vkCmdDraw);
                    }
                    (void)run({w.command}, &VulkanManager::impl_vkCmdEndRenderPass);
                    // Fails when any recording call above was refused.
                    ok = run({w.command}, &VulkanManager::impl_vkEndCommandBuffer) == VK_SUCCESS && ok;
                    if (!ok) failed = true;
                }
            });
        }
        const auto start = std::chrono::steady_clock::now();
        go.store(true, std::memory_order_release);
        for (auto& thread : running) thread.join();
        ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        if (failed) return {};
        std::vector<u32> commands;
        for (const auto& w : workers) commands.push_back(w.command);
        return commands;
    }

    static constexpr GuestAddr MEM_BASE = 0x10000;
    static constexpr GuestAddr STACK_BASE = 0x80000;
    static constexpr GuestAddr OUT_ADDR = MEM_BASE + 0x100;
    static constexpr GuestAddr NAME_ADDR = MEM_BASE + 0x200;
    static constexpr GuestAddr STRUCT_ADDR = MEM_BASE + 0x1000;

    GuestMemory memory_;
    cpu::CpuState cpu_;
    VulkanManager mgr_;
};

// -----------------------------------------------------------------------------
// Loader
// -----------------------------------------------------------------------------

TEST_F(VulkanManagerTest, EnumerateInstanceVersionReportsOnePointTwo) {
    set_args({OUT_ADDR});
    auto m = make_marshaler();
    mgr_.impl_vkEnumerateInstanceVersion(m);

    EXPECT_EQ(return_value(), VK_SUCCESS);
    // VK_MAKE_API_VERSION(0, 1, 2, 0): major 1, minor 2.
    const u32 version = read_u32(OUT_ADDR);
    EXPECT_EQ((version >> 22) & 0x7F, 1u) << "major version";
    EXPECT_EQ((version >> 12) & 0x3FF, 2u) << "minor version";
}

TEST_F(VulkanManagerTest, EnumerateInstanceVersionRejectsNullOutput) {
    set_args({0});
    auto m = make_marshaler();
    mgr_.impl_vkEnumerateInstanceVersion(m);
    EXPECT_NE(return_value(), VK_SUCCESS);
}

TEST_F(VulkanManagerTest, HeadlessInstanceAdvertisesPhysicalDeviceQueriesOnly) {
    set_args({0, OUT_ADDR, 0});
    auto ext = make_marshaler();
    mgr_.impl_vkEnumerateInstanceExtensionProperties(ext);
    EXPECT_EQ(return_value(), VK_SUCCESS);
    // properties2, device_group_creation and the loader-level
    // portability_enumeration; no surface extensions headless.
    EXPECT_EQ(read_u32(OUT_ADDR), 3u);

    set_args({OUT_ADDR, 0});
    auto layers = make_marshaler();
    mgr_.impl_vkEnumerateInstanceLayerProperties(layers);
    EXPECT_EQ(return_value(), VK_SUCCESS);
    EXPECT_EQ(read_u32(OUT_ADDR), 0u);
}

TEST_F(VulkanManagerTest, GetInstanceProcAddrReturnsNullWithoutRegistry) {
    // No registry attached: there are no guest-callable addresses to hand out,
    // and null is the documented "not provided" answer. Returning anything
    // else would send the caller jumping into a non-address.
    write_ansi(NAME_ADDR, "vkCreateInstance");
    set_args({0, NAME_ADDR});
    auto m = make_marshaler();
    mgr_.impl_vkGetInstanceProcAddr(m);
    EXPECT_EQ(return_value(), 0u);
}

TEST_F(VulkanManagerTest, GetInstanceProcAddrRejectsNullName) {
    set_args({0, 0});
    auto m = make_marshaler();
    mgr_.impl_vkGetInstanceProcAddr(m);
    EXPECT_EQ(return_value(), 0u);
}

// -----------------------------------------------------------------------------
// Instance
// -----------------------------------------------------------------------------

TEST_F(VulkanManagerTest, CreateInstanceSucceedsAndWritesHandle) {
    EXPECT_NE(create_instance(), 0u) << "instance handle must be non-null";
}

TEST_F(VulkanManagerTest, Win32SurfaceTracksWindowLifetimeAcrossBothGuestAbis) {
    namespace layout = vulkan_instance_layout;
    windowing::HwndManager windows;
    constexpr windowing::HWND hwnd = 0x1234;
    windows.set_handle_allocator([] { return hwnd; });
    mgr_.set_drawable_lifetime_resolver([&](GuestAddr handle) {
        EXPECT_EQ(handle, hwnd);
        return windows.drawable_lifetime(hwnd);
    });

    for (bool wide : {false, true}) {
        SCOPED_TRACE(wide ? "PE32+" : "PE32");
        cpu_.init_protected_mode();
        const u32 instance = create_instance();
        const u32 other_instance = create_instance();
        ASSERT_EQ(windows.create(windowing::WindowData{}), hwnd);
        if (wide) cpu_.init_long_mode();
        const auto args = [&](std::vector<u32> x86, u64 a, u64 b, u64 c, u64 d) {
            if (wide) {
                cpu_.set_sp(STACK_BASE + 0x400);
                cpu_.gpr.rcx = a;
                cpu_.gpr.rdx = b;
                cpu_.gpr.r8 = c;
                cpu_.gpr.r9 = d;
            } else {
                set_args(x86);
            }
        };
        ASSERT_TRUE(memory_.write_u32(OUT_ADDR, 1).is_ok());
        args({instance, OUT_ADDR, NAME_ADDR}, instance, OUT_ADDR, NAME_ADDR, 0);
        auto m = make_marshaler();
        mgr_.impl_vkEnumeratePhysicalDevices(m);
        ASSERT_EQ(return_value(), VK_SUCCESS);
        const auto physical = read_u32(NAME_ADDR);
        ASSERT_NE(physical, 0u);

        const std::vector<u8> zero(64, 0);
        ASSERT_TRUE(memory_.write_bytes(STRUCT_ADDR, zero.data(), zero.size()).is_ok());
        ASSERT_TRUE(memory_.write_u32(STRUCT_ADDR, layout::Win32SurfaceCreateInfoKHR_type).is_ok());
        ASSERT_TRUE(m.write_ptr(STRUCT_ADDR + layout::Win32SurfaceCreateInfoKHR_hinstance(wide), 0x400000).is_ok());
        ASSERT_TRUE(m.write_ptr(STRUCT_ADDR + layout::Win32SurfaceCreateInfoKHR_hwnd(wide), hwnd).is_ok());

        constexpr u64 sentinel = 0xfedcba9876543210ull;
        ASSERT_TRUE(memory_.write_u64(OUT_ADDR, sentinel).is_ok());
        args({instance, STRUCT_ADDR, 1, OUT_ADDR}, instance, STRUCT_ADDR, 1, OUT_ADDR);
        mgr_.impl_vkCreateWin32SurfaceKHR(m);
        // Allocation callbacks are accepted (host memory is the
        // implementation's own; the callbacks are not called).
        EXPECT_EQ(return_value(), VK_SUCCESS);
        EXPECT_NE(memory_.read_u64(OUT_ADDR).value(), sentinel);
        args({instance, STRUCT_ADDR, 0, OUT_ADDR}, instance, STRUCT_ADDR, 0, OUT_ADDR);
        mgr_.impl_vkCreateWin32SurfaceKHR(m);
        ASSERT_EQ(return_value(), VK_SUCCESS);
        const u64 surface = memory_.read_u64(OUT_ADDR).value();
        ASSERT_NE(surface, sentinel);
        ASSERT_NE(surface, 0u);

        const auto query = [&](u32 queue) {
            const auto low = static_cast<u32>(surface);
            const auto high = static_cast<u32>(surface >> 32);
            args({physical, queue, low, high, OUT_ADDR}, physical, queue, surface, OUT_ADDR);
            mgr_.impl_vkGetPhysicalDeviceSurfaceSupportKHR(m);
            return return_value();
        };
        const auto destroy = [&](u32 parent) {
            const auto low = static_cast<u32>(surface);
            const auto high = static_cast<u32>(surface >> 32);
            args({parent, low, high, 0}, parent, surface, 0, 0);
            mgr_.impl_vkDestroySurfaceKHR(m);
        };
        destroy(other_instance);
        EXPECT_EQ(query(0), VK_SUCCESS);
        EXPECT_EQ(read_u32(OUT_ADDR), 0u);
        ASSERT_TRUE(memory_.write_u32(OUT_ADDR, 0xaabbccddu).is_ok());
        EXPECT_EQ(query(1), layout::validation_failed);
        EXPECT_EQ(read_u32(OUT_ADDR), 0xaabbccddu);

        windows.destroy(hwnd);
        ASSERT_EQ(windows.create(windowing::WindowData{}), hwnd);
        EXPECT_EQ(query(0), layout::surface_lost);
        EXPECT_EQ(read_u32(OUT_ADDR), 0xaabbccddu);
        destroy(instance);
        EXPECT_EQ(query(0), layout::validation_failed);
        EXPECT_FALSE(windows.drawable_lifetime(hwnd).expired());
        windows.destroy(hwnd);
    }
}

// VK_KHR_swapchain's Vulkan 1.1 device-group commands (registry refpages
// vkGetDeviceGroupPresentCapabilitiesKHR, VkDeviceGroupPresentCapabilitiesKHR,
// vkGetDeviceGroupSurfacePresentModesKHR, vkGetPhysicalDevicePresentRectanglesKHR):
// a one-device group has presentMask[0] with bit 0 set, every other entry 0,
// and modes exactly LOCAL; the surface's modes are a subset of those; the
// present rectangles do not overlap (one: the client area).
TEST_F(VulkanManagerTest, DeviceGroupPresentCommandsFollowTheSpecAcrossBothGuestAbis) {
    namespace layout = vulkan_instance_layout;
    windowing::HwndManager windows;
    constexpr windowing::HWND hwnd = 0x1234;
    windows.set_handle_allocator([] { return hwnd; });
    mgr_.set_drawable_lifetime_resolver([&](GuestAddr) { return windows.drawable_lifetime(hwnd); });
    mgr_.set_presentation_services(
        [](GuestAddr) { return std::optional<std::pair<u32, u32>>(std::pair<u32, u32>{640u, 360u}); },
        [](GuestAddr) { return std::shared_ptr<void>(std::make_shared<int>(0)); });

    for (bool wide : {false, true}) {
        SCOPED_TRACE(wide ? "PE32+" : "PE32");
        cpu_.init_protected_mode();
        // An instance with VK_KHR_surface + VK_KHR_win32_surface (required for
        // a Win32 surface while WSI is available), its physical device and a device.
        constexpr GuestAddr create_info = STRUCT_ADDR + 0x800;
        constexpr GuestAddr names = STRUCT_ADDR + 0x880;
        constexpr GuestAddr surface_name = STRUCT_ADDR + 0x8A0;
        constexpr GuestAddr win32_name = STRUCT_ADDR + 0x8C0;
        const std::vector<u8> blank(0x80, 0);
        ASSERT_TRUE(memory_.write_bytes(create_info, blank.data(), blank.size()).is_ok());
        write_ansi(surface_name, "VK_KHR_surface");
        write_ansi(win32_name, "VK_KHR_win32_surface");
        ASSERT_TRUE(memory_.write_u32(names, surface_name).is_ok());
        ASSERT_TRUE(memory_.write_u32(names + 4, win32_name).is_ok());
        ASSERT_TRUE(memory_.write_u32(create_info, layout::InstanceCreateInfo_type).is_ok());
        ASSERT_TRUE(memory_.write_u32(create_info + layout::InstanceCreateInfo_enabledExtensionCount.x86, 2).is_ok());
        ASSERT_TRUE(memory_.write_u32(create_info + layout::InstanceCreateInfo_ppEnabledExtensionNames.x86, names).is_ok());
        set_args({create_info, 0, OUT_ADDR + 0x80});
        {
            auto m = make_marshaler();
            mgr_.impl_vkCreateInstance(m);
        }
        ASSERT_EQ(return_value(), VK_SUCCESS);
        const u32 instance = read_u32(OUT_ADDR + 0x80);
        ASSERT_TRUE(memory_.write_u32(OUT_ADDR, 1).is_ok());
        set_args({instance, OUT_ADDR, STRUCT_ADDR});
        {
            auto m = make_marshaler();
            mgr_.impl_vkEnumeratePhysicalDevices(m);
        }
        const u32 physical = read_u32(STRUCT_ADDR);
        ASSERT_NE(physical, 0u);
        set_args({physical, 0, 0, OUT_ADDR});
        {
            auto m = make_marshaler();
            mgr_.impl_vkCreateDevice(m);
        }
        ASSERT_EQ(return_value(), VK_SUCCESS);
        const u32 device = read_u32(OUT_ADDR);
        ASSERT_NE(device, 0u);
        ASSERT_EQ(windows.create(windowing::WindowData{}), hwnd);
        if (wide) cpu_.init_long_mode();
        const auto args = [&](std::vector<u32> x86, std::initializer_list<u64> x64) {
            if (!wide) {
                set_args(x86);
                return;
            }
            cpu_.set_sp(STACK_BASE + 0x400);
            const std::array<u64*, 4> registers{&cpu_.gpr.rcx, &cpu_.gpr.rdx, &cpu_.gpr.r8, &cpu_.gpr.r9};
            usize i = 0;
            for (const u64 v : x64) *registers[i++] = v;
        };
        auto m = make_marshaler();

        // vkGetDeviceGroupPresentCapabilitiesKHR.
        constexpr GuestAddr caps = STRUCT_ADDR + 0x400;
        const std::vector<u8> fill(160, 0xAB);
        ASSERT_TRUE(memory_.write_bytes(caps, fill.data(), fill.size()).is_ok());
        ASSERT_TRUE(memory_.write_u32(caps, layout::DeviceGroupPresentCapabilitiesKHR_type).is_ok());
        ASSERT_TRUE(m.write_ptr(caps + layout::DeviceGroupPresentCapabilitiesKHR_pNext(wide), 0).is_ok());
        args({device, caps}, {device, caps});
        mgr_.impl_vkGetDeviceGroupPresentCapabilitiesKHR(m);
        ASSERT_EQ(return_value(), VK_SUCCESS);
        const GuestAddr mask = caps + layout::DeviceGroupPresentCapabilitiesKHR_presentMask(wide);
        EXPECT_EQ(read_u32(mask), 1u);
        for (u32 i = 1; i < layout::max_device_group_size; ++i) EXPECT_EQ(read_u32(mask + 4 * i), 0u) << i;
        EXPECT_EQ(read_u32(caps + layout::DeviceGroupPresentCapabilitiesKHR_modes(wide)),
                  layout::device_group_present_local);
        // A wrong sType or a NULL output is refused.
        ASSERT_TRUE(memory_.write_u32(caps, 0).is_ok());
        args({device, caps}, {device, caps});
        mgr_.impl_vkGetDeviceGroupPresentCapabilitiesKHR(m);
        EXPECT_EQ(return_value(), layout::validation_failed);
        args({device, 0}, {device, 0});
        mgr_.impl_vkGetDeviceGroupPresentCapabilitiesKHR(m);
        EXPECT_EQ(return_value(), layout::validation_failed);

        // A Win32 surface on the device's instance.
        constexpr GuestAddr info = STRUCT_ADDR + 0x600;
        const std::vector<u8> zero(64, 0);
        ASSERT_TRUE(memory_.write_bytes(info, zero.data(), zero.size()).is_ok());
        ASSERT_TRUE(memory_.write_u32(info, layout::Win32SurfaceCreateInfoKHR_type).is_ok());
        ASSERT_TRUE(m.write_ptr(info + layout::Win32SurfaceCreateInfoKHR_hinstance(wide), 0x400000).is_ok());
        ASSERT_TRUE(m.write_ptr(info + layout::Win32SurfaceCreateInfoKHR_hwnd(wide), hwnd).is_ok());
        constexpr GuestAddr surface_out = OUT_ADDR + 0x100;
        args({instance, info, 0, surface_out}, {instance, info, 0, surface_out});
        mgr_.impl_vkCreateWin32SurfaceKHR(m);
        ASSERT_EQ(return_value(), VK_SUCCESS);
        const u64 surface = memory_.read_u64(surface_out).value();
        const auto lo = static_cast<u32>(surface), hi = static_cast<u32>(surface >> 32);

        // vkGetDeviceGroupSurfacePresentModesKHR: LOCAL, a subset of the capabilities' modes.
        constexpr GuestAddr modes = OUT_ADDR + 0x180;
        ASSERT_TRUE(memory_.write_u32(modes, 0xFFFFFFFFu).is_ok());
        args({device, lo, hi, modes}, {device, surface, modes});
        mgr_.impl_vkGetDeviceGroupSurfacePresentModesKHR(m);
        ASSERT_EQ(return_value(), VK_SUCCESS);
        EXPECT_EQ(read_u32(modes), layout::device_group_present_local);

        // vkGetPhysicalDevicePresentRectanglesKHR: count, VK_INCOMPLETE at 0, then the client area.
        constexpr GuestAddr count = OUT_ADDR + 0x1C0;
        constexpr GuestAddr rects = STRUCT_ADDR + 0x700;
        const auto rectangles = [&](GuestAddr out) {
            args({physical, lo, hi, static_cast<u32>(count), static_cast<u32>(out)}, {physical, surface, count, out});
            mgr_.impl_vkGetPhysicalDevicePresentRectanglesKHR(m);
            return return_value();
        };
        ASSERT_TRUE(memory_.write_u32(count, 77).is_ok());
        EXPECT_EQ(rectangles(0), VK_SUCCESS);
        EXPECT_EQ(read_u32(count), 1u);
        ASSERT_TRUE(memory_.write_u32(count, 0).is_ok());
        EXPECT_EQ(rectangles(rects), VK_INCOMPLETE);
        EXPECT_EQ(read_u32(count), 0u);
        const std::vector<u8> mark(16, 0xCD);
        ASSERT_TRUE(memory_.write_bytes(rects, mark.data(), mark.size()).is_ok());
        ASSERT_TRUE(memory_.write_u32(count, 4).is_ok());
        EXPECT_EQ(rectangles(rects), VK_SUCCESS);
        EXPECT_EQ(read_u32(count), 1u);
        EXPECT_EQ(read_u32(rects + layout::Rect2D_offset(wide)), 0u);
        EXPECT_EQ(read_u32(rects + layout::Rect2D_offset(wide) + 4), 0u);
        EXPECT_EQ(read_u32(rects + layout::Rect2D_extent(wide)), 640u);
        EXPECT_EQ(read_u32(rects + layout::Rect2D_extent(wide) + 4), 360u);

        // The window going away loses the surface for both surface queries.
        windows.destroy(hwnd);
        ASSERT_EQ(windows.create(windowing::WindowData{}), hwnd);
        args({device, lo, hi, modes}, {device, surface, modes});
        mgr_.impl_vkGetDeviceGroupSurfacePresentModesKHR(m);
        EXPECT_EQ(return_value(), layout::surface_lost);
        EXPECT_EQ(rectangles(rects), layout::surface_lost);
        windows.destroy(hwnd);
    }
}

// VK_EXT_full_screen_exclusive (refpages vkAcquireFullScreenExclusiveModeEXT,
// vkReleaseFullScreenExclusiveModeEXT, VkFullScreenExclusiveEXT; valid usage
// from the registry): the monitor's support, the access an application takes
// and gives back itself, its passing to a replacing swapchain, and its end
// with the swapchain.
TEST_F(VulkanManagerTest, FullScreenExclusiveAccessFollowsTheSpec) {
    namespace l = vulkan_instance_layout;
    if (!::vitreo::graphics::MetalDevice::instance().available()) GTEST_SKIP() << "no Metal device";
    windowing::HwndManager windows;
    constexpr windowing::HWND hwnd = 0x1234;
    windows.set_handle_allocator([] { return hwnd; });
    std::pair<u32, u32> client{1920, 1080};
    std::array<i32, 4> rect{0, 0, 1920, 1080};
    bool active = true;
    std::vector<std::string> events;
    dxgi::ExclusiveRegistry registry;
    dxgi::ExclusiveWindowServices services;
    services.client_size = [&](u64) { return std::optional(client); };
    services.window_rect = [&](u64) { return std::optional(rect); };
    services.application_active = [&] { return active; };
    services.host_fullscreen = [&](u64, bool on) { events.push_back(on ? "space" : "desktop"); };
    services.enter_exclusive = [&](u64, std::array<i32, 4>, u32 width, u32 height, bool change) {
        events.push_back(std::to_string(width) + "x" + std::to_string(height) + (change ? " switched" : ""));
        rect = {0, 0, static_cast<i32>(width), static_cast<i32>(height)};
        return true;
    };
    services.leave_exclusive = [&](u64, bool changed, std::optional<std::array<i32, 4>> restore) {
        events.push_back(changed ? "restored" : "left");
        if (restore) rect = *restore;
    };
    constexpr u32 monitor = 0xD0001;
    mgr_.set_drawable_lifetime_resolver([&](GuestAddr) { return windows.drawable_lifetime(hwnd); });
    mgr_.set_presentation_services(
        [&](GuestAddr) { return std::optional(client); },
        [view = vitreo::test::make_vulkan_test_view(64, 48)](GuestAddr) { return view; });
    mgr_.set_exclusive_services(services, registry, [](u64 which) -> std::optional<VulkanManager::ExclusiveDisplay> {
        if (which != monitor) return std::nullopt;
        return VulkanManager::ExclusiveDisplay{{0, 0, 2560, 1440}, {{2560, 1440}, {1920, 1080}}, std::nullopt};
    });

    cpu_.init_protected_mode();
    auto m = make_marshaler();
    const auto clear = [&](GuestAddr at, usize bytes) {
        const std::vector<u8> zero(bytes, 0);
        (void)memory_.write_bytes(at, zero.data(), zero.size());
    };
    const auto put = [&](GuestAddr at, u32 value) { (void)memory_.write_u32(at, value); };
    const auto call = [&](std::vector<u32> args, auto method) {
        set_args(std::move(args));
        (mgr_.*method)(m);
        return return_value();
    };
    constexpr GuestAddr info = STRUCT_ADDR + 0x800, names = STRUCT_ADDR + 0x880, text = STRUCT_ADDR + 0x8C0;
    clear(info, 0xC0);
    write_ansi(text, "VK_KHR_surface");
    write_ansi(text + 0x20, "VK_KHR_win32_surface");
    write_ansi(text + 0x40, "VK_KHR_get_surface_capabilities2");
    write_ansi(text + 0x70, "VK_KHR_swapchain");
    write_ansi(text + 0x90, "VK_EXT_full_screen_exclusive");
    const std::array<u32, 5> offsets{0, 0x20, 0x40, 0x70, 0x90};
    for (u32 i = 0; i < offsets.size(); ++i) put(names + 4 * i, text + offsets[i]);
    put(info, l::InstanceCreateInfo_type);
    put(info + l::InstanceCreateInfo_enabledExtensionCount.x86, 3);
    put(info + l::InstanceCreateInfo_ppEnabledExtensionNames.x86, names);
    ASSERT_EQ(call({info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateInstance), VK_SUCCESS);
    const u32 instance = read_u32(OUT_ADDR);
    put(OUT_ADDR, 1);
    ASSERT_EQ(call({instance, OUT_ADDR, STRUCT_ADDR}, &VulkanManager::impl_vkEnumeratePhysicalDevices), VK_SUCCESS);
    const u32 physical = read_u32(STRUCT_ADDR);
    clear(info, 0x80);
    put(info, l::DeviceCreateInfo_type);
    put(info + l::DeviceCreateInfo_enabledExtensionCount.x86, 2);
    put(info + l::DeviceCreateInfo_ppEnabledExtensionNames.x86, names + 12);
    ASSERT_EQ(call({physical, info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateDevice), VK_SUCCESS);
    const u32 device = read_u32(OUT_ADDR);
    ASSERT_EQ(windows.create(windowing::WindowData{}), hwnd);
    constexpr GuestAddr surface_info = STRUCT_ADDR + 0x600;
    clear(surface_info, 0x40);
    put(surface_info, l::Win32SurfaceCreateInfoKHR_type);
    put(surface_info + l::Win32SurfaceCreateInfoKHR_hinstance.x86, 0x400000);
    put(surface_info + l::Win32SurfaceCreateInfoKHR_hwnd.x86, hwnd);
    ASSERT_EQ(call({instance, surface_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateWin32SurfaceKHR), VK_SUCCESS);
    const u64 surface = memory_.read_u64(OUT_ADDR).value();

    // The input chain: the mode, then the monitor.
    constexpr GuestAddr mode_node = STRUCT_ADDR + 0xA00, monitor_node = STRUCT_ADDR + 0xA20;
    const auto chain = [&](u32 mode, u32 named) {
        put(mode_node, l::SurfaceFullScreenExclusiveInfoEXT_type);
        put(mode_node + 4, named ? monitor_node : 0);
        put(mode_node + 8, mode);
        put(monitor_node, l::SurfaceFullScreenExclusiveWin32InfoEXT_type);
        put(monitor_node + 4, 0);
        put(monitor_node + 8, named);
        return static_cast<u32>(mode_node);
    };
    constexpr u32 controlled = l::full_screen_exclusive_application_controlled;

    // vkGetPhysicalDeviceSurfaceCapabilities2KHR.
    constexpr GuestAddr query = STRUCT_ADDR + 0xA40, caps = STRUCT_ADDR + 0xA60, support = STRUCT_ADDR + 0xAC0;
    const auto supported = [&](u32 named) {
        clear(caps, 0x70);
        put(query, l::SurfaceInfo2_type);
        put(query + 4, chain(0, named));
        (void)memory_.write_u64(query + l::PhysicalDeviceSurfaceInfo2KHR_surface.x86, surface);
        put(caps, l::SurfaceCapabilities2_type);
        put(caps + 4, support);
        put(support, l::SurfaceCapabilitiesFullScreenExclusiveEXT_type);
        put(support + 8, 7);
        EXPECT_EQ(call({physical, query, caps}, &VulkanManager::impl_vkGetPhysicalDeviceSurfaceCapabilities2KHR), VK_SUCCESS);
        return read_u32(support + 8);
    };
    EXPECT_EQ(supported(monitor), 1u);
    EXPECT_EQ(supported(0xD0009), 0u);
    // The present modes are the surface's.
    (void)supported(monitor);
    put(OUT_ADDR, 0);
    EXPECT_EQ(call({physical, query, OUT_ADDR, 0}, &VulkanManager::impl_vkGetPhysicalDeviceSurfacePresentModes2EXT), VK_SUCCESS);
    EXPECT_EQ(read_u32(OUT_ADDR), 2u);
    EXPECT_EQ(call({device, query, OUT_ADDR}, &VulkanManager::impl_vkGetDeviceGroupSurfacePresentModes2EXT), VK_SUCCESS);
    EXPECT_EQ(read_u32(OUT_ADDR), l::device_group_present_local);

    constexpr GuestAddr swap_info = STRUCT_ADDR + 0xB00;
    const auto create = [&](u32 next, u64 old) -> u64 {
        clear(swap_info, 0x80);
        put(swap_info, l::SwapchainCreateInfoKHR_type);
        put(swap_info + 4, next);
        (void)memory_.write_u64(swap_info + l::SwapchainCreateInfoKHR_surface.x86, surface);
        put(swap_info + l::SwapchainCreateInfoKHR_minImageCount.x86, 2);
        put(swap_info + l::SwapchainCreateInfoKHR_imageFormat.x86, l::format_bgra8);
        put(swap_info + l::SwapchainCreateInfoKHR_imageExtent.x86, client.first);
        put(swap_info + l::SwapchainCreateInfoKHR_imageExtent.x86 + 4, client.second);
        put(swap_info + l::SwapchainCreateInfoKHR_imageArrayLayers.x86, 1);
        put(swap_info + l::SwapchainCreateInfoKHR_imageUsage.x86, l::image_color_attachment);
        put(swap_info + l::SwapchainCreateInfoKHR_preTransform.x86, l::transform_identity);
        put(swap_info + l::SwapchainCreateInfoKHR_compositeAlpha.x86, l::alpha_opaque);
        put(swap_info + l::SwapchainCreateInfoKHR_presentMode.x86, l::present_fifo);
        (void)memory_.write_u64(swap_info + l::SwapchainCreateInfoKHR_oldSwapchain.x86, old);
        if (call({device, swap_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateSwapchainKHR) != VK_SUCCESS) return 0;
        return memory_.read_u64(OUT_ADDR).value();
    };
    const auto acquire = [&](u64 id) {
        return call({device, static_cast<u32>(id), static_cast<u32>(id >> 32)}, &VulkanManager::impl_vkAcquireFullScreenExclusiveModeEXT);
    };
    const auto release = [&](u64 id) {
        return call({device, static_cast<u32>(id), static_cast<u32>(id >> 32)}, &VulkanManager::impl_vkReleaseFullScreenExclusiveModeEXT);
    };
    const auto destroy = [&](u64 id) {
        set_args({device, static_cast<u32>(id), static_cast<u32>(id >> 32), 0});
        mgr_.impl_vkDestroySwapchainKHR(m);
    };
    const auto take_events = [&] { return std::exchange(events, {}); };
    using Events = std::vector<std::string>;

    // pNext-02679: the application's control names a (valid) monitor.
    EXPECT_EQ(create(chain(controlled, 0), 0), 0u);
    EXPECT_EQ(create(chain(controlled, 0xD0009), 0), 0u);
    EXPECT_EQ(create(chain(4, monitor), 0), 0u);
    // swapchain-02675 / -02678: only an application-controlled swapchain.
    const u64 automatic = create(chain(1, monitor), 0);
    ASSERT_NE(automatic, 0u);
    EXPECT_EQ(acquire(automatic), l::validation_failed);
    EXPECT_EQ(release(automatic), l::validation_failed);
    destroy(automatic);
    EXPECT_TRUE(take_events().empty());

    // A listed mode is switched to, and restored by the release.
    const u64 first = create(chain(controlled, monitor), 0);
    ASSERT_NE(first, 0u);
    active = false;
    EXPECT_EQ(acquire(first), static_cast<u32>(VK_ERROR_INITIALIZATION_FAILED)) << "in the background";
    active = true;
    ASSERT_EQ(acquire(first), VK_SUCCESS);
    EXPECT_EQ(take_events(), (Events{"space", "1920x1080 switched"}));
    EXPECT_EQ(acquire(first), l::validation_failed) << "swapchain-02676";
    EXPECT_NE(registry.owner.load(), 0u) << "DXGI must see the display taken";
    ASSERT_EQ(release(first), VK_SUCCESS);
    EXPECT_EQ(take_events(), (Events{"desktop", "restored"}));
    EXPECT_EQ(registry.owner.load(), 0u);
    ASSERT_EQ(acquire(first), VK_SUCCESS) << "it can be acquired again";
    (void)take_events();

    // The replacing swapchain takes the access over without a transition, and
    // destroying the retired one does not end it.
    const u64 second = create(chain(controlled, monitor), first);
    ASSERT_NE(second, 0u);
    EXPECT_EQ(release(first), l::validation_failed) << "swapchain-02677";
    ASSERT_EQ(acquire(second), VK_SUCCESS);
    destroy(first);
    EXPECT_TRUE(take_events().empty());
    destroy(second);
    EXPECT_EQ(take_events(), (Events{"desktop", "restored"}));
    EXPECT_EQ(registry.owner.load(), 0u);

    // The display's own size needs no switch.
    client = {2560, 1440};
    rect = {0, 0, 2560, 1440};
    const u64 native = create(chain(controlled, monitor), 0);
    ASSERT_EQ(acquire(native), VK_SUCCESS);
    EXPECT_EQ(take_events(), (Events{"space", "2560x1440"}));
    destroy(native);
    EXPECT_EQ(take_events(), (Events{"desktop", "left"}));
    // Neither a mode of the display nor its size.
    client = {1000, 700};
    const u64 odd = create(chain(controlled, monitor), 0);
    EXPECT_EQ(acquire(odd), static_cast<u32>(VK_ERROR_INITIALIZATION_FAILED));
    // Another API has the display.
    client = {1920, 1080};
    destroy(odd);
    const u64 late = create(chain(controlled, monitor), 0);
    registry.owner = 0x5000;
    EXPECT_EQ(acquire(late), static_cast<u32>(VK_ERROR_INITIALIZATION_FAILED));
    registry.owner = 0;
    EXPECT_TRUE(take_events().empty());
    destroy(late);
    windows.destroy(hwnd);
}

// vkCreateSwapchainKHR / vkQueuePresentKHR extension chains (refpages
// VkSwapchainCreateInfoKHR, VkDeviceGroupSwapchainCreateInfoKHR,
// VkPresentInfoKHR, VkDeviceGroupPresentInfoKHR): the structures of supported
// features are validated, those of unexposed extensions skipped ("Valid Usage
// for Structure Pointer Chains"), pAllocator is accepted, and every
// VkSwapchainCreateFlagBitsKHR bit is invalid usage on this one-device,
// unprotected device without mutable_format or swapchainMaintenance1.
TEST_F(VulkanManagerTest, SwapchainAndPresentChainsFollowTheSpecAcrossBothGuestAbis) {
    namespace layout = vulkan_instance_layout;
    windowing::HwndManager windows;
    constexpr windowing::HWND hwnd = 0x1234;
    windows.set_handle_allocator([] { return hwnd; });
    mgr_.set_drawable_lifetime_resolver([&](GuestAddr) { return windows.drawable_lifetime(hwnd); });
    mgr_.set_presentation_services(
        [](GuestAddr) { return std::optional<std::pair<u32, u32>>(std::pair<u32, u32>{640u, 360u}); },
        [](GuestAddr) { return std::shared_ptr<void>(std::make_shared<int>(0)); });
    constexpr u32 full_screen_exclusive_info = 1000255000;  // VK_EXT_full_screen_exclusive, not exposed
    constexpr u32 present_regions = 1000084000;             // VK_KHR_incremental_present, not exposed
    constexpr u32 format_bgra8_srgb = 50;                   // VK_FORMAT_B8G8R8A8_SRGB
    constexpr u32 format_d32 = 126;                         // VK_FORMAT_D32_SFLOAT

    for (bool wide : {false, true}) {
        SCOPED_TRACE(wide ? "PE32+" : "PE32");
        cpu_.init_protected_mode();
        constexpr GuestAddr create_info = STRUCT_ADDR + 0x800;
        constexpr GuestAddr names = STRUCT_ADDR + 0x880;
        constexpr GuestAddr surface_name = STRUCT_ADDR + 0x8A0;
        constexpr GuestAddr win32_name = STRUCT_ADDR + 0x8C0;
        constexpr GuestAddr swapchain_name = STRUCT_ADDR + 0x8E0;
        const std::vector<u8> blank(0x80, 0);
        ASSERT_TRUE(memory_.write_bytes(create_info, blank.data(), blank.size()).is_ok());
        write_ansi(surface_name, "VK_KHR_surface");
        write_ansi(win32_name, "VK_KHR_win32_surface");
        write_ansi(swapchain_name, "VK_KHR_swapchain");
        ASSERT_TRUE(memory_.write_u32(names, surface_name).is_ok());
        ASSERT_TRUE(memory_.write_u32(names + 4, win32_name).is_ok());
        ASSERT_TRUE(memory_.write_u32(create_info, layout::InstanceCreateInfo_type).is_ok());
        ASSERT_TRUE(memory_.write_u32(create_info + layout::InstanceCreateInfo_enabledExtensionCount.x86, 2).is_ok());
        ASSERT_TRUE(memory_.write_u32(create_info + layout::InstanceCreateInfo_ppEnabledExtensionNames.x86, names).is_ok());
        set_args({create_info, 0, OUT_ADDR + 0x80});
        {
            auto m = make_marshaler();
            mgr_.impl_vkCreateInstance(m);
        }
        ASSERT_EQ(return_value(), VK_SUCCESS);
        const u32 instance = read_u32(OUT_ADDR + 0x80);
        ASSERT_TRUE(memory_.write_u32(OUT_ADDR, 1).is_ok());
        set_args({instance, OUT_ADDR, STRUCT_ADDR});
        {
            auto m = make_marshaler();
            mgr_.impl_vkEnumeratePhysicalDevices(m);
        }
        const u32 physical = read_u32(STRUCT_ADDR);
        ASSERT_NE(physical, 0u);
        // A device with VK_KHR_swapchain.
        constexpr GuestAddr device_info = STRUCT_ADDR + 0x900;
        ASSERT_TRUE(memory_.write_bytes(device_info, blank.data(), blank.size()).is_ok());
        ASSERT_TRUE(memory_.write_u32(device_info, layout::DeviceCreateInfo_type).is_ok());
        ASSERT_TRUE(memory_.write_u32(names + 8, swapchain_name).is_ok());
        ASSERT_TRUE(memory_.write_u32(device_info + layout::DeviceCreateInfo_enabledExtensionCount.x86, 1).is_ok());
        ASSERT_TRUE(memory_.write_u32(device_info + layout::DeviceCreateInfo_ppEnabledExtensionNames.x86, names + 8).is_ok());
        set_args({physical, device_info, 0, OUT_ADDR});
        {
            auto m = make_marshaler();
            mgr_.impl_vkCreateDevice(m);
        }
        ASSERT_EQ(return_value(), VK_SUCCESS);
        const u32 device = read_u32(OUT_ADDR);
        ASSERT_NE(device, 0u);
        ASSERT_EQ(windows.create(windowing::WindowData{}), hwnd);
        if (wide) cpu_.init_long_mode();
        const auto args = [&](std::vector<u32> x86, std::initializer_list<u64> x64) {
            if (!wide) {
                set_args(x86);
                return;
            }
            cpu_.set_sp(STACK_BASE + 0x400);
            const std::array<u64*, 4> registers{&cpu_.gpr.rcx, &cpu_.gpr.rdx, &cpu_.gpr.r8, &cpu_.gpr.r9};
            usize i = 0;
            for (const u64 v : x64) *registers[i++] = v;
        };
        auto m = make_marshaler();

        constexpr GuestAddr surface_info = STRUCT_ADDR + 0x600;
        const std::vector<u8> zero(64, 0);
        ASSERT_TRUE(memory_.write_bytes(surface_info, zero.data(), zero.size()).is_ok());
        ASSERT_TRUE(memory_.write_u32(surface_info, layout::Win32SurfaceCreateInfoKHR_type).is_ok());
        ASSERT_TRUE(m.write_ptr(surface_info + layout::Win32SurfaceCreateInfoKHR_hinstance(wide), 0x400000).is_ok());
        ASSERT_TRUE(m.write_ptr(surface_info + layout::Win32SurfaceCreateInfoKHR_hwnd(wide), hwnd).is_ok());
        constexpr GuestAddr surface_out = OUT_ADDR + 0x100;
        args({instance, surface_info, 0, surface_out}, {instance, surface_info, 0, surface_out});
        mgr_.impl_vkCreateWin32SurfaceKHR(m);
        ASSERT_EQ(return_value(), VK_SUCCESS);
        const u64 surface = memory_.read_u64(surface_out).value();

        // Chain nodes: a skipped VK_EXT_full_screen_exclusive node, then
        // VkDeviceGroupSwapchainCreateInfoKHR, then VkImageFormatListCreateInfo.
        constexpr GuestAddr skipped = STRUCT_ADDR + 0xA00;
        constexpr GuestAddr group = STRUCT_ADDR + 0xA40;
        constexpr GuestAddr list = STRUCT_ADDR + 0xA80;
        constexpr GuestAddr view_formats = STRUCT_ADDR + 0xAC0;
        const auto node = [&](GuestAddr at, u32 type, GuestAddr tail) {
            const std::vector<u8> clear(0x40, 0);
            ASSERT_TRUE(memory_.write_bytes(at, clear.data(), clear.size()).is_ok());
            ASSERT_TRUE(memory_.write_u32(at, type).is_ok());
            ASSERT_TRUE(m.write_ptr(at + layout::BaseOutStructure_pNext(wide), tail).is_ok());
        };
        const auto build_chain = [&](u32 modes, u32 listed, u32 view0, u32 view1) {
            node(skipped, full_screen_exclusive_info, group);
            node(group, layout::DeviceGroupSwapchainCreateInfoKHR_type, list);
            ASSERT_TRUE(memory_.write_u32(group + layout::DeviceGroupSwapchainCreateInfoKHR_modes(wide), modes).is_ok());
            node(list, layout::ImageFormatListCreateInfo_type, 0);
            ASSERT_TRUE(memory_.write_u32(list + layout::ImageFormatListCreateInfo_viewFormatCount(wide), listed).is_ok());
            ASSERT_TRUE(m.write_ptr(list + layout::ImageFormatListCreateInfo_pViewFormats(wide), view_formats).is_ok());
            ASSERT_TRUE(memory_.write_u32(view_formats, view0).is_ok());
            ASSERT_TRUE(memory_.write_u32(view_formats + 4, view1).is_ok());
        };

        // The swapchain create info: a valid request for 641x360, so success
        // of everything before the extent check reads as VK_ERROR_OUT_OF_DATE_KHR.
        constexpr GuestAddr info = STRUCT_ADDR + 0xB00;
        constexpr GuestAddr allocator = STRUCT_ADDR + 0xC00;
        constexpr GuestAddr swapchain_out = OUT_ADDR + 0x140;
        const auto create = [&](u32 flags, GuestAddr chain, u32 use = layout::image_color_attachment) {
            const std::vector<u8> clear(0x80, 0);
            EXPECT_TRUE(memory_.write_bytes(info, clear.data(), clear.size()).is_ok());
            const auto put = [&](auto offset, u32 v) { EXPECT_TRUE(memory_.write_u32(info + offset(wide), v).is_ok()); };
            put(layout::SwapchainCreateInfoKHR_sType, layout::SwapchainCreateInfoKHR_type);
            EXPECT_TRUE(m.write_ptr(info + layout::SwapchainCreateInfoKHR_pNext(wide), chain).is_ok());
            put(layout::SwapchainCreateInfoKHR_flags, flags);
            EXPECT_TRUE(memory_.write_u64(info + layout::SwapchainCreateInfoKHR_surface(wide), surface).is_ok());
            put(layout::SwapchainCreateInfoKHR_minImageCount, 3);
            put(layout::SwapchainCreateInfoKHR_imageFormat, layout::format_bgra8);
            put(layout::SwapchainCreateInfoKHR_imageColorSpace, layout::color_srgb);
            put(layout::SwapchainCreateInfoKHR_imageExtent, 641);
            EXPECT_TRUE(memory_.write_u32(info + layout::SwapchainCreateInfoKHR_imageExtent(wide) + 4, 360).is_ok());
            put(layout::SwapchainCreateInfoKHR_imageArrayLayers, 1);
            put(layout::SwapchainCreateInfoKHR_imageUsage, use);
            put(layout::SwapchainCreateInfoKHR_imageSharingMode, layout::sharing_exclusive);
            put(layout::SwapchainCreateInfoKHR_preTransform, layout::transform_identity);
            put(layout::SwapchainCreateInfoKHR_compositeAlpha, layout::alpha_opaque);
            put(layout::SwapchainCreateInfoKHR_presentMode, layout::present_fifo);
            put(layout::SwapchainCreateInfoKHR_clipped, 1);
            args({device, static_cast<u32>(info), static_cast<u32>(allocator), static_cast<u32>(swapchain_out)},
                 {device, info, allocator, swapchain_out});
            mgr_.impl_vkCreateSwapchainKHR(m);
            return return_value();
        };

        // pAllocator + a full valid chain: accepted up to the extent check.
        build_chain(layout::device_group_present_local, 1, format_bgra8_srgb, 0);
        EXPECT_EQ(create(0, skipped), layout::out_of_date);
        EXPECT_EQ(create(0, 0), layout::out_of_date);
        // supportedUsageFlags: every B8G8R8A8_UNORM optimal-tiling usage plus
        // input attachment (a game asks for SAMPLED | COLOR_ATTACHMENT).
        EXPECT_EQ(create(0, 0, layout::image_sampled | layout::image_color_attachment), layout::out_of_date);
        EXPECT_EQ(create(0, 0, layout::image_transfer_src | layout::image_transfer_dst | layout::image_sampled |
                                   layout::image_storage | layout::image_color_attachment |
                                   layout::image_input_attachment),
                  layout::out_of_date);
        EXPECT_EQ(create(0, 0, 0x20u), layout::validation_failed);  // DEPTH_STENCIL_ATTACHMENT
        EXPECT_EQ(create(0, 0, 0), layout::validation_failed);      // imageUsage must not be 0
        // Every create flag bit is invalid usage on this device.
        for (const u32 flag : {0x1u, 0x2u, 0x4u, 0x8u, 0x40u, 0x80u}) {
            EXPECT_EQ(create(flag, 0), layout::validation_failed) << flag;
        }
        // modes outside VkDeviceGroupPresentModeFlagBitsKHR.
        build_chain(0x10, 1, format_bgra8_srgb, 0);
        EXPECT_EQ(create(0, skipped), layout::validation_failed);
        // Any valid combination of the four modes is accepted.
        build_chain(layout::device_group_present_all, 0, 0, 0);
        EXPECT_EQ(create(0, skipped), layout::out_of_date);
        // flags-04100: without MUTABLE_FORMAT at most one view format.
        build_chain(layout::device_group_present_local, 2, format_bgra8_srgb, layout::format_bgra8);
        EXPECT_EQ(create(0, skipped), layout::validation_failed);
        // pNext-04099: the view format must be compatible with imageFormat.
        build_chain(layout::device_group_present_local, 1, format_d32, 0);
        EXPECT_EQ(create(0, skipped), layout::validation_failed);
        // sType-unique.
        build_chain(layout::device_group_present_local, 1, format_bgra8_srgb, 0);
        node(list, layout::DeviceGroupSwapchainCreateInfoKHR_type, 0);
        EXPECT_EQ(create(0, skipped), layout::validation_failed);
        EXPECT_EQ(VulkanManager::swapchain_chain_modes(m, 0, layout::format_bgra8),
                  std::optional<u32>(layout::device_group_present_local));
        build_chain(layout::device_group_present_local | 0x4, 0, 0, 0);
        EXPECT_EQ(VulkanManager::swapchain_chain_modes(m, group, layout::format_bgra8), std::optional<u32>(0x5u));

        // VkPresentInfoKHR chains.
        constexpr GuestAddr present = STRUCT_ADDR + 0xD00;
        constexpr GuestAddr masks = STRUCT_ADDR + 0xD80;
        const auto group_present = [&](u32 count, u32 mode, u32 mask0, u32 mask1, GuestAddr tail = 0) {
            node(present, layout::DeviceGroupPresentInfoKHR_type, tail);
            EXPECT_TRUE(memory_.write_u32(present + layout::DeviceGroupPresentInfoKHR_swapchainCount(wide), count).is_ok());
            EXPECT_TRUE(m.write_ptr(present + layout::DeviceGroupPresentInfoKHR_pDeviceMasks(wide), masks).is_ok());
            EXPECT_TRUE(memory_.write_u32(present + layout::DeviceGroupPresentInfoKHR_mode(wide), mode).is_ok());
            EXPECT_TRUE(memory_.write_u32(masks, mask0).is_ok());
            EXPECT_TRUE(memory_.write_u32(masks + 4, mask1).is_ok());
        };
        const auto mode_of = [&](u32 swapchains, GuestAddr chain = present) {
            return VulkanManager::present_chain_mode(m, chain, swapchains);
        };
        constexpr u32 local = 1, remote = 2, sum = 4, multi = 8;
        EXPECT_EQ(mode_of(1, 0), std::optional<u32>(local));  // absent: LOCAL
        group_present(1, local, 1, 0);
        EXPECT_EQ(mode_of(1), std::optional<u32>(local));
        group_present(0, local, 0, 0);  // swapchainCount 0: masks are 1
        EXPECT_EQ(mode_of(2), std::optional<u32>(local));
        group_present(1, local, 1, 0);
        EXPECT_EQ(mode_of(2), std::nullopt);  // swapchainCount-01297
        group_present(1, local | remote, 1, 0);
        EXPECT_EQ(mode_of(1), std::nullopt);  // mode-parameter: one bit
        group_present(1, 0x10, 1, 0);
        EXPECT_EQ(mode_of(1), std::nullopt);
        group_present(1, local, 0, 0);
        EXPECT_EQ(mode_of(1), std::nullopt);  // mode-01298: exactly one bit
        group_present(1, remote, 2, 0);
        EXPECT_EQ(mode_of(1), std::nullopt);  // mode-01299: no device presents bit 1
        group_present(2, remote, 1, 1);
        EXPECT_EQ(mode_of(2), std::optional<u32>(remote));
        group_present(1, sum, 1, 0);
        EXPECT_EQ(mode_of(1), std::optional<u32>(sum));
        group_present(1, sum, 3, 0);
        EXPECT_EQ(mode_of(1), std::nullopt);  // mode-01300
        group_present(1, multi, 1, 0);
        EXPECT_EQ(mode_of(1), std::optional<u32>(multi));
        group_present(1, multi, 2, 0);
        EXPECT_EQ(mode_of(1), std::nullopt);  // mode-01301
        // An unexposed extension's structure is skipped; a repeated sType is refused.
        constexpr GuestAddr regions = STRUCT_ADDR + 0xE00;
        node(regions, present_regions, 0);
        group_present(1, local, 1, 0, regions);
        EXPECT_EQ(mode_of(1), std::optional<u32>(local));
        node(regions, layout::DeviceGroupPresentInfoKHR_type, 0);
        EXPECT_EQ(mode_of(1), std::nullopt);  // sType-unique

        // Surface formats: B8G8R8A8_UNORM, B8G8R8A8_SRGB, A2B10G10R10_UNORM_PACK32,
        // each SRGB_NONLINEAR; present modes FIFO and IMMEDIATE. Enumeration
        // follows the count / VK_INCOMPLETE rules.
        const u32 lo = static_cast<u32>(surface), hi = static_cast<u32>(surface >> 32);
        constexpr GuestAddr count = OUT_ADDR + 0x1C0;
        constexpr GuestAddr values = STRUCT_ADDR + 0xF00;
        const auto enumerate = [&](bool formats, GuestAddr out) {
            args({physical, lo, hi, static_cast<u32>(count), static_cast<u32>(out)}, {physical, surface, count, out});
            if (formats) mgr_.impl_vkGetPhysicalDeviceSurfaceFormatsKHR(m);
            else mgr_.impl_vkGetPhysicalDeviceSurfacePresentModesKHR(m);
            return return_value();
        };
        EXPECT_EQ(enumerate(true, 0), VK_SUCCESS);
        EXPECT_EQ(read_u32(count), 3u);
        ASSERT_TRUE(memory_.write_u32(count, 3).is_ok());
        EXPECT_EQ(enumerate(true, values), VK_SUCCESS);
        EXPECT_EQ(read_u32(values), layout::format_bgra8);
        EXPECT_EQ(read_u32(values + 8), layout::format_bgra8_srgb);
        EXPECT_EQ(read_u32(values + 16), layout::format_a2b10g10r10);
        for (u32 i = 0; i < 3; ++i) EXPECT_EQ(read_u32(values + 8 * i + 4), layout::color_srgb);
        ASSERT_TRUE(memory_.write_u32(count, 2).is_ok());
        EXPECT_EQ(enumerate(true, values), VK_INCOMPLETE);
        EXPECT_EQ(read_u32(count), 2u);
        EXPECT_EQ(enumerate(false, 0), VK_SUCCESS);
        EXPECT_EQ(read_u32(count), 2u);
        EXPECT_EQ(enumerate(false, values), VK_SUCCESS);
        EXPECT_EQ(read_u32(values), layout::present_fifo);
        EXPECT_EQ(read_u32(values + 4), layout::present_immediate);
        ASSERT_TRUE(memory_.write_u32(count, 0).is_ok());
        EXPECT_EQ(enumerate(false, values), VK_INCOMPLETE);
        EXPECT_EQ(read_u32(count), 0u);
        // Each reported format and mode is accepted by vkCreateSwapchainKHR.
        const auto create_with = [&](u32 format, u32 mode, u32 use) {
            (void)create(0, 0, use);  // fills every field
            EXPECT_TRUE(memory_.write_u32(info + layout::SwapchainCreateInfoKHR_imageFormat(wide), format).is_ok());
            EXPECT_TRUE(memory_.write_u32(info + layout::SwapchainCreateInfoKHR_presentMode(wide), mode).is_ok());
            args({device, static_cast<u32>(info), 0, static_cast<u32>(swapchain_out)}, {device, info, 0, swapchain_out});
            mgr_.impl_vkCreateSwapchainKHR(m);
            return return_value();
        };
        for (const u32 format : {layout::format_bgra8, layout::format_bgra8_srgb, layout::format_a2b10g10r10}) {
            EXPECT_EQ(create_with(format, layout::present_immediate, layout::image_color_attachment), layout::out_of_date)
                << format;
        }
        // VUID-VkSwapchainCreateInfoKHR-imageFormat-01778: B8G8R8A8_SRGB has no storage.
        EXPECT_EQ(create_with(layout::format_bgra8_srgb, layout::present_fifo,
                              layout::image_storage | layout::image_color_attachment),
                  layout::validation_failed);
        EXPECT_EQ(create_with(layout::format_bgra8, 1u /* MAILBOX, not offered */, layout::image_color_attachment),
                  layout::validation_failed);
        windows.destroy(hwnd);
    }
}

// Instance, device, fence, semaphore and command-buffer begin chains (refpages
// VkInstanceCreateInfo, VkDeviceCreateInfo, VkDeviceGroupDeviceCreateInfo,
// VkDeviceQueueCreateInfo, VkExportFenceCreateInfo, VkExportSemaphoreCreateInfo,
// VkDeviceGroupCommandBufferBeginInfo): core structures are processed, those of
// unexposed extensions skipped ("Valid Usage for Structure Pointer Chains"),
// pAllocator accepted, across both guest ABIs.
TEST_F(VulkanManagerTest, CreationChainsProcessCoreStructuresAndSkipUnknownOnes) {
    namespace layout = vulkan_instance_layout;
    constexpr u32 debug_utils_messenger_info = 1000128004;  // VK_EXT_debug_utils, not exposed
    constexpr u32 overallocation_info = 1000189000;         // VK_AMD_memory_overallocation_behavior
    constexpr u32 win32_export_fence = 1000114001;          // VK_KHR_external_fence_win32
    constexpr GuestAddr allocator = STRUCT_ADDR + 0xF80;
    for (bool wide : {false, true}) {
        SCOPED_TRACE(wide ? "PE32+" : "PE32");
        cpu_.init_protected_mode();
        // The fixture's create_instance() reuses STRUCT_ADDR + 0x800.
        const std::vector<u8> blank(0x80, 0);
        ASSERT_TRUE(memory_.write_bytes(STRUCT_ADDR + 0x800, blank.data(), blank.size()).is_ok());
        const u32 physical = physical_device();
        ASSERT_TRUE(create_device());
        const u32 device = static_cast<u32>(device_handle_);
        const u64 pool = create_command_pool();
        const u64 command = allocate_command_buffer(pool);
        ASSERT_NE(command, 0u);
        if (wide) cpu_.init_long_mode();
        const auto args = [&](std::vector<u32> x86, std::initializer_list<u64> x64) {
            if (!wide) {
                set_args(x86);
                return;
            }
            cpu_.set_sp(STACK_BASE + 0x400);
            const std::array<u64*, 4> registers{&cpu_.gpr.rcx, &cpu_.gpr.rdx, &cpu_.gpr.r8, &cpu_.gpr.r9};
            usize i = 0;
            for (const u64 v : x64) *registers[i++] = v;
        };
        auto m = make_marshaler();
        const auto clear = [&](GuestAddr at, usize bytes) {
            const std::vector<u8> zero(bytes, 0);
            ASSERT_TRUE(memory_.write_bytes(at, zero.data(), zero.size()).is_ok());
        };
        const auto node = [&](GuestAddr at, u32 type, GuestAddr tail) {
            clear(at, 0x40);
            ASSERT_TRUE(memory_.write_u32(at, type).is_ok());
            ASSERT_TRUE(m.write_ptr(at + layout::BaseOutStructure_pNext(wide), tail).is_ok());
        };

        // vkCreateInstance: pAllocator, a skipped debug-utils node, and the
        // portability flag only with VK_KHR_portability_enumeration enabled.
        constexpr GuestAddr instance_info = STRUCT_ADDR + 0x800;
        constexpr GuestAddr skipped = STRUCT_ADDR + 0x900;
        constexpr GuestAddr names = STRUCT_ADDR + 0x980;
        constexpr GuestAddr portability = STRUCT_ADDR + 0x9C0;
        constexpr GuestAddr instance_out = OUT_ADDR + 0x80;
        write_ansi(portability, "VK_KHR_portability_enumeration");
        ASSERT_TRUE(m.write_ptr(names, portability).is_ok());
        const auto create_instance_with = [&](u32 flags, u32 extensions) {
            clear(instance_info, 0x40);
            node(skipped, debug_utils_messenger_info, 0);
            EXPECT_TRUE(memory_.write_u32(instance_info, layout::InstanceCreateInfo_type).is_ok());
            EXPECT_TRUE(m.write_ptr(instance_info + layout::InstanceCreateInfo_pNext(wide), skipped).is_ok());
            EXPECT_TRUE(memory_.write_u32(instance_info + layout::InstanceCreateInfo_flags(wide), flags).is_ok());
            EXPECT_TRUE(memory_.write_u32(instance_info + layout::InstanceCreateInfo_enabledExtensionCount(wide), extensions).is_ok());
            EXPECT_TRUE(m.write_ptr(instance_info + layout::InstanceCreateInfo_ppEnabledExtensionNames(wide), names).is_ok());
            args({static_cast<u32>(instance_info), static_cast<u32>(allocator), static_cast<u32>(instance_out)},
                 {instance_info, allocator, instance_out});
            mgr_.impl_vkCreateInstance(m);
            return return_value();
        };
        EXPECT_EQ(create_instance_with(0, 0), VK_SUCCESS);
        EXPECT_EQ(create_instance_with(layout::instance_create_enumerate_portability, 1), VK_SUCCESS);
        EXPECT_NE(create_instance_with(layout::instance_create_enumerate_portability, 0), VK_SUCCESS);  // 06559
        EXPECT_NE(create_instance_with(0x2, 0), VK_SUCCESS);  // reserved bit

        // vkCreateDevice: VkDeviceGroupDeviceCreateInfo naming this device, a
        // skipped AMD node, one queue of family 0 with priority 1.0.
        constexpr GuestAddr device_info = STRUCT_ADDR + 0xA00;
        constexpr GuestAddr group = STRUCT_ADDR + 0xA80;
        constexpr GuestAddr members = STRUCT_ADDR + 0xAC0;
        constexpr GuestAddr amd = STRUCT_ADDR + 0xAE0;
        constexpr GuestAddr queue_info = STRUCT_ADDR + 0xB00;
        constexpr GuestAddr priorities = STRUCT_ADDR + 0xB40;
        constexpr GuestAddr device_out = OUT_ADDR + 0x100;
        const auto create_device_with = [&](u32 group_count, GuestAddr member, u32 queues, u32 family, float priority) {
            clear(device_info, 0x48);
            node(group, layout::DeviceGroupDeviceCreateInfo_type, amd);
            EXPECT_TRUE(memory_.write_u32(group + layout::DeviceGroupDeviceCreateInfo_physicalDeviceCount(wide), group_count).is_ok());
            EXPECT_TRUE(m.write_ptr(group + layout::DeviceGroupDeviceCreateInfo_pPhysicalDevices(wide), members).is_ok());
            EXPECT_TRUE(m.write_ptr(members, member).is_ok());
            node(amd, overallocation_info, 0);
            clear(queue_info, 0x30);
            EXPECT_TRUE(memory_.write_u32(queue_info, layout::DeviceQueueCreateInfo_type).is_ok());
            EXPECT_TRUE(memory_.write_u32(queue_info + layout::DeviceQueueCreateInfo_queueFamilyIndex(wide), family).is_ok());
            EXPECT_TRUE(memory_.write_u32(queue_info + layout::DeviceQueueCreateInfo_queueCount(wide), queues).is_ok());
            EXPECT_TRUE(m.write_ptr(queue_info + layout::DeviceQueueCreateInfo_pQueuePriorities(wide), priorities).is_ok());
            EXPECT_TRUE(memory_.write_u32(priorities, std::bit_cast<u32>(priority)).is_ok());
            EXPECT_TRUE(memory_.write_u32(device_info, layout::DeviceCreateInfo_type).is_ok());
            EXPECT_TRUE(m.write_ptr(device_info + layout::DeviceCreateInfo_pNext(wide), group).is_ok());
            EXPECT_TRUE(memory_.write_u32(device_info + layout::DeviceCreateInfo_queueCreateInfoCount(wide), 1).is_ok());
            EXPECT_TRUE(m.write_ptr(device_info + layout::DeviceCreateInfo_pQueueCreateInfos(wide), queue_info).is_ok());
            args({physical, static_cast<u32>(device_info), static_cast<u32>(allocator), static_cast<u32>(device_out)},
                 {physical, device_info, allocator, device_out});
            mgr_.impl_vkCreateDevice(m);
            return return_value();
        };
        EXPECT_EQ(create_device_with(1, physical, 1, 0, 1.0f), VK_SUCCESS);
        EXPECT_EQ(create_device_with(0, 0, 1, 0, 0.0f), VK_SUCCESS);
        EXPECT_NE(create_device_with(1, physical + 2, 1, 0, 1.0f), VK_SUCCESS);  // 00375: not this device
        EXPECT_NE(create_device_with(2, physical, 1, 0, 1.0f), VK_SUCCESS);      // one-device group
        EXPECT_NE(create_device_with(0, 0, 2, 0, 1.0f), VK_SUCCESS);             // queueCount-00382
        EXPECT_NE(create_device_with(0, 0, 1, 1, 1.0f), VK_SUCCESS);             // queueFamilyIndex-00381
        EXPECT_NE(create_device_with(0, 0, 1, 0, 1.5f), VK_SUCCESS);             // pQueuePriorities-00383

        // vkCreateFence: VkExportFenceCreateInfo with no handle types, a skipped
        // Win32 export node; a non-zero handleTypes is refused (01446).
        constexpr GuestAddr fence_info = STRUCT_ADDR + 0xC00;
        constexpr GuestAddr export_fence = STRUCT_ADDR + 0xC40;
        constexpr GuestAddr win32 = STRUCT_ADDR + 0xC80;
        const auto create_fence_with = [&](u32 handles) {
            clear(fence_info, 0x20);
            node(export_fence, layout::ExportFenceCreateInfo_type, win32);
            EXPECT_TRUE(memory_.write_u32(export_fence + layout::ExportFenceCreateInfo_handleTypes(wide), handles).is_ok());
            node(win32, win32_export_fence, 0);
            EXPECT_TRUE(memory_.write_u32(fence_info, layout::FenceCreateInfo_type).is_ok());
            EXPECT_TRUE(m.write_ptr(fence_info + layout::FenceCreateInfo_pNext(wide), export_fence).is_ok());
            args({device, static_cast<u32>(fence_info), static_cast<u32>(allocator), static_cast<u32>(OUT_ADDR + 0x140)},
                 {device, fence_info, allocator, OUT_ADDR + 0x140});
            mgr_.impl_vkCreateFence(m);
            return return_value();
        };
        EXPECT_EQ(create_fence_with(0), VK_SUCCESS);
        EXPECT_EQ(create_fence_with(1), layout::validation_failed);

        // vkCreateSemaphore: VkExportSemaphoreCreateInfo with no handle types.
        constexpr GuestAddr semaphore_info = STRUCT_ADDR + 0xD00;
        constexpr GuestAddr export_semaphore = STRUCT_ADDR + 0xD40;
        const auto create_semaphore_with = [&](u32 handles) {
            clear(semaphore_info, 0x20);
            node(export_semaphore, layout::ExportSemaphoreCreateInfo_type, 0);
            EXPECT_TRUE(memory_.write_u32(export_semaphore + layout::ExportSemaphoreCreateInfo_handleTypes(wide), handles).is_ok());
            EXPECT_TRUE(memory_.write_u32(semaphore_info, layout::SemaphoreCreateInfo_type).is_ok());
            EXPECT_TRUE(m.write_ptr(semaphore_info + layout::SemaphoreCreateInfo_pNext(wide), export_semaphore).is_ok());
            args({device, static_cast<u32>(semaphore_info), 0, static_cast<u32>(OUT_ADDR + 0x180)},
                 {device, semaphore_info, 0, OUT_ADDR + 0x180});
            mgr_.impl_vkCreateSemaphore(m);
            return return_value();
        };
        EXPECT_EQ(create_semaphore_with(0), VK_SUCCESS);
        EXPECT_EQ(create_semaphore_with(1), layout::validation_failed);

        // vkBeginCommandBuffer: VkDeviceGroupCommandBufferBeginInfo, mask 1.
        constexpr GuestAddr begin_info = STRUCT_ADDR + 0xE00;
        constexpr GuestAddr group_begin = STRUCT_ADDR + 0xE40;
        const auto begin_with = [&](u32 mask) {
            clear(begin_info, 0x20);
            node(group_begin, layout::DeviceGroupCommandBufferBeginInfo_type, 0);
            EXPECT_TRUE(memory_.write_u32(group_begin + layout::DeviceGroupCommandBufferBeginInfo_deviceMask(wide), mask).is_ok());
            EXPECT_TRUE(memory_.write_u32(begin_info, layout::CommandBufferBeginInfo_type).is_ok());
            EXPECT_TRUE(m.write_ptr(begin_info + layout::CommandBufferBeginInfo_pNext(wide), group_begin).is_ok());
            args({static_cast<u32>(command), static_cast<u32>(begin_info)}, {command, begin_info});
            mgr_.impl_vkBeginCommandBuffer(m);
            return return_value();
        };
        EXPECT_EQ(begin_with(2), layout::validation_failed);  // 00106: no device 1
        EXPECT_EQ(begin_with(1), VK_SUCCESS);
    }
}

TEST_F(VulkanManagerTest, CreateInstanceRejectsNullOutputHandle) {
    set_args({0, 0, 0});
    auto m = make_marshaler();
    mgr_.impl_vkCreateInstance(m);
    EXPECT_NE(return_value(), VK_SUCCESS);
}

TEST_F(VulkanManagerTest, CreateInstanceRefusesRequestedExtensions) {
    // The input uses the SDK-generated 32-bit create-info fields.
    // Accepting an extension we do not implement is the failure mode this
    // guards: the caller would proceed believing it had a surface.
    std::vector<u8> create_info(64, 0);
    (void)memory_.write_bytes(STRUCT_ADDR, create_info.data(), create_info.size());
    (void)memory_.write_u32(STRUCT_ADDR,
                            vulkan_instance_layout::InstanceCreateInfo_type);
    (void)memory_.write_u32(STRUCT_ADDR +
        vulkan_instance_layout::InstanceCreateInfo_enabledExtensionCount.x86, 1);

    set_args({STRUCT_ADDR, 0, OUT_ADDR});
    auto m = make_marshaler();
    mgr_.impl_vkCreateInstance(m);

    EXPECT_EQ(static_cast<i32>(return_value()), VK_ERROR_EXTENSION_NOT_PRESENT);
}

TEST_F(VulkanManagerTest, InstancesOwnIndependentPhysicalHandlesAndProcQueries) {
    ThunkRegistry registry(0x70000000);
    (void)registry.register_dll("vulkan-1.dll", create_vulkan_thunks(mgr_));
    mgr_.set_thunk_registry(&registry);
    const auto proc = [&](u32 instance, const std::string& name) {
        write_ansi(NAME_ADDR, name);
        set_args({instance, NAME_ADDR});
        auto m = make_marshaler();
        mgr_.impl_vkGetInstanceProcAddr(m);
        return return_value();
    };
    const auto enumerate = [&](u32 instance) {
        (void)memory_.write_u32(OUT_ADDR, 1);
        set_args({instance, OUT_ADDR, STRUCT_ADDR});
        auto m = make_marshaler();
        mgr_.impl_vkEnumeratePhysicalDevices(m);
        EXPECT_EQ(return_value(), VK_SUCCESS);
        return read_u32(STRUCT_ADDR);
    };
    const u32 first = create_instance();
    const u32 second = create_instance();
    ASSERT_NE(first, second);
    EXPECT_NE(enumerate(first), enumerate(second));
    EXPECT_NE(proc(0, "vkGetInstanceProcAddr"), 0u);
    EXPECT_NE(proc(0, "vkCreateInstance"), 0u);
    EXPECT_EQ(proc(0, "vkDestroyInstance"), 0u);
    EXPECT_NE(proc(first, "vkDestroyInstance"), 0u);
    EXPECT_EQ(proc(first, "vkCreateWin32SurfaceKHR"), 0u);
    EXPECT_EQ(proc(first, "vkCreateDebugReportCallbackEXT"), 0u);
    set_args({first, 0});
    auto destroy = make_marshaler();
    mgr_.impl_vkDestroyInstance(destroy);
    EXPECT_EQ(proc(first, "vkDestroyInstance"), 0u);
    EXPECT_NE(proc(second, "vkDestroyInstance"), 0u);
}

// vkGetInstanceProcAddr spec table: a valid instance gets "available device
// extension commands for any physical device of instance" (VK_KHR_swapchain
// is available while WSI is), with nothing enabled; a NULL instance gets only
// the global commands. The Khronos loader (loader/wsi.c
// wsi_swapchain_instance_gpa) returns the swapchain trampolines
// unconditionally and the three surface-taking device-group commands only
// with VK_KHR_surface enabled, as it does vkDestroySurfaceKHR.
TEST_F(VulkanManagerTest, InstanceProcAddrResolvesSwapchainCommandsWithoutSurfaceExtension) {
    ThunkRegistry registry(0x70000000);
    (void)registry.register_dll("vulkan-1.dll", create_vulkan_thunks(mgr_));
    mgr_.set_thunk_registry(&registry);
    const auto proc = [&](u32 instance, const std::string& name) {
        write_ansi(NAME_ADDR, name);
        set_args({instance, NAME_ADDR});
        auto m = make_marshaler();
        mgr_.impl_vkGetInstanceProcAddr(m);
        return return_value();
    };
    const std::array<const char*, 6> swapchain{"vkCreateSwapchainKHR", "vkDestroySwapchainKHR",
                                               "vkGetSwapchainImagesKHR", "vkAcquireNextImageKHR",
                                               "vkAcquireNextImage2KHR", "vkQueuePresentKHR"};
    const std::array<const char*, 4> surface_gated{"vkGetDeviceGroupPresentCapabilitiesKHR",
                                                   "vkGetDeviceGroupSurfacePresentModesKHR",
                                                   "vkGetPhysicalDevicePresentRectanglesKHR", "vkDestroySurfaceKHR"};

    // No presentation services: VK_KHR_swapchain is not available on the
    // physical device, so its commands are not either.
    const u32 headless = create_instance();
    for (const char* name : swapchain) EXPECT_EQ(proc(headless, name), 0u) << name;

    windowing::HwndManager windows;
    constexpr windowing::HWND hwnd = 0x1234;
    windows.set_handle_allocator([] { return hwnd; });
    mgr_.set_drawable_lifetime_resolver([&](GuestAddr) { return windows.drawable_lifetime(hwnd); });
    mgr_.set_presentation_services(
        [](GuestAddr) { return std::optional<std::pair<u32, u32>>(std::pair<u32, u32>{640u, 360u}); },
        [](GuestAddr) { return std::shared_ptr<void>(std::make_shared<int>(0)); });
    const u32 instance = create_instance();  // no extensions enabled
    for (const char* name : swapchain) {
        EXPECT_NE(proc(instance, name), 0u) << name;
        EXPECT_EQ(proc(0, name), 0u) << name << " (NULL instance: global commands only)";
    }
    for (const char* name : surface_gated) EXPECT_EQ(proc(instance, name), 0u) << name;
    EXPECT_EQ(proc(instance, "vkCreateWin32SurfaceKHR"), 0u);
    // The address is the export (the loader's trampoline).
    const auto thunk = registry.get_thunk_address("vulkan-1.dll", "vkCreateSwapchainKHR");
    ASSERT_TRUE(thunk.is_ok());
    EXPECT_EQ(proc(instance, "vkCreateSwapchainKHR"), registry.guest_entry(thunk.value()));
}

// Presentable images (VK_KHR_swapchain): vkQueueSubmit and
// vkGetSwapchainImagesKHR carry no VUID requiring an image to be acquired
// before a command buffer that uses it is submitted (engines clear and
// transition every image right after vkCreateSwapchainKHR); presenting one
// does: VUID-VkPresentInfoKHR-pImageIndices-01430 (acquired) and -01296
// (PRESENT_SRC_KHR layout when the present executes). Neither vkQueueSubmit
// nor vkQueuePresentKHR waits for the GPU.
TEST_F(VulkanManagerTest, SubmitUsesUnacquiredSwapchainImagesAndPresentRequiresAcquisition) {
    namespace l = vulkan_instance_layout;
    if (!::vitreo::graphics::MetalDevice::instance().available()) GTEST_SKIP() << "no Metal device";
    windowing::HwndManager windows;
    constexpr windowing::HWND hwnd = 0x1234;
    static constexpr u32 width = 64, height = 48;
    windows.set_handle_allocator([] { return hwnd; });
    mgr_.set_drawable_lifetime_resolver([&](GuestAddr) { return windows.drawable_lifetime(hwnd); });
    const auto view = vitreo::test::make_vulkan_test_view(width, height);
    mgr_.set_presentation_services(
        [](GuestAddr) { return std::optional<std::pair<u32, u32>>(std::pair<u32, u32>{width, height}); },
        [view](GuestAddr) { return view; });
    auto m = make_marshaler();
    const auto call = [&](std::vector<u32> args, auto method) {
        set_args(std::move(args));
        (mgr_.*method)(m);
        return return_value();
    };
    const auto put32 = [&](GuestAddr at, u32 v) { ASSERT_TRUE(memory_.write_u32(at, v).is_ok()); };
    const auto lo = [](u64 h) { return static_cast<u32>(h); };
    const auto hi = [](u64 h) { return static_cast<u32>(h >> 32); };
    const std::vector<u8> zero(0x100, 0);

    // Instance with VK_KHR_surface + VK_KHR_win32_surface, device with VK_KHR_swapchain.
    constexpr GuestAddr create_info = STRUCT_ADDR + 0x800, names = STRUCT_ADDR + 0x880,
                        surface_name = STRUCT_ADDR + 0x8A0, win32_name = STRUCT_ADDR + 0x8C0,
                        swapchain_name = STRUCT_ADDR + 0x8E0, device_info = STRUCT_ADDR + 0x900;
    ASSERT_TRUE(memory_.write_bytes(create_info, zero.data(), 0x80).is_ok());
    write_ansi(surface_name, "VK_KHR_surface");
    write_ansi(win32_name, "VK_KHR_win32_surface");
    write_ansi(swapchain_name, "VK_KHR_swapchain");
    put32(names, surface_name);
    put32(names + 4, win32_name);
    put32(names + 8, swapchain_name);
    put32(create_info, l::InstanceCreateInfo_type);
    put32(create_info + l::InstanceCreateInfo_enabledExtensionCount.x86, 2);
    put32(create_info + l::InstanceCreateInfo_ppEnabledExtensionNames.x86, names);
    ASSERT_EQ(call({create_info, 0, OUT_ADDR + 0x80}, &VulkanManager::impl_vkCreateInstance), VK_SUCCESS);
    const u32 instance = read_u32(OUT_ADDR + 0x80);
    put32(OUT_ADDR, 1);
    ASSERT_EQ(call({instance, OUT_ADDR, STRUCT_ADDR}, &VulkanManager::impl_vkEnumeratePhysicalDevices), VK_SUCCESS);
    const u32 physical = read_u32(STRUCT_ADDR);
    ASSERT_TRUE(memory_.write_bytes(device_info, zero.data(), 0x80).is_ok());
    put32(device_info, l::DeviceCreateInfo_type);
    put32(device_info + l::DeviceCreateInfo_enabledExtensionCount.x86, 1);
    put32(device_info + l::DeviceCreateInfo_ppEnabledExtensionNames.x86, names + 8);
    constexpr GuestAddr features12 = STRUCT_ADDR + 0x4600;
    ASSERT_TRUE(memory_.write_bytes(features12, std::vector<u8>(l::PhysicalDeviceVulkan12Features_size.x86, 0).data(),
                                    l::PhysicalDeviceVulkan12Features_size.x86).is_ok());
    put32(features12, l::Vulkan12Features_type);
    put32(features12 + l::PhysicalDeviceVulkan12Features_timelineSemaphore.x86, 1);
    put32(device_info + l::DeviceCreateInfo_pNext.x86, features12);
    ASSERT_EQ(call({physical, device_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateDevice), VK_SUCCESS);
    device_handle_ = read_u32(OUT_ADDR);
    const u32 device = static_cast<u32>(device_handle_);
    ASSERT_EQ(windows.create(windowing::WindowData{}), hwnd);

    constexpr GuestAddr surface_info = STRUCT_ADDR + 0x600;
    ASSERT_TRUE(memory_.write_bytes(surface_info, zero.data(), 0x40).is_ok());
    put32(surface_info, l::Win32SurfaceCreateInfoKHR_type);
    put32(surface_info + l::Win32SurfaceCreateInfoKHR_hinstance.x86, 0x400000);
    put32(surface_info + l::Win32SurfaceCreateInfoKHR_hwnd.x86, hwnd);
    ASSERT_EQ(call({instance, surface_info, 0, OUT_ADDR + 0x100}, &VulkanManager::impl_vkCreateWin32SurfaceKHR),
              VK_SUCCESS);
    const u64 surface = memory_.read_u64(OUT_ADDR + 0x100).value();

    constexpr GuestAddr info = STRUCT_ADDR + 0xB00;
    ASSERT_TRUE(memory_.write_bytes(info, zero.data(), 0x80).is_ok());
    put32(info + l::SwapchainCreateInfoKHR_sType.x86, l::SwapchainCreateInfoKHR_type);
    ASSERT_TRUE(memory_.write_u64(info + l::SwapchainCreateInfoKHR_surface.x86, surface).is_ok());
    put32(info + l::SwapchainCreateInfoKHR_minImageCount.x86, 3);
    put32(info + l::SwapchainCreateInfoKHR_imageFormat.x86, l::format_bgra8);
    put32(info + l::SwapchainCreateInfoKHR_imageColorSpace.x86, l::color_srgb);
    put32(info + l::SwapchainCreateInfoKHR_imageExtent.x86, width);
    put32(info + l::SwapchainCreateInfoKHR_imageExtent.x86 + 4, height);
    put32(info + l::SwapchainCreateInfoKHR_imageArrayLayers.x86, 1);
    put32(info + l::SwapchainCreateInfoKHR_imageUsage.x86, l::image_color_attachment | l::image_transfer_dst);
    put32(info + l::SwapchainCreateInfoKHR_imageSharingMode.x86, l::sharing_exclusive);
    put32(info + l::SwapchainCreateInfoKHR_preTransform.x86, l::transform_identity);
    put32(info + l::SwapchainCreateInfoKHR_compositeAlpha.x86, l::alpha_opaque);
    put32(info + l::SwapchainCreateInfoKHR_presentMode.x86, l::present_immediate);
    put32(info + l::SwapchainCreateInfoKHR_clipped.x86, 1);
    ASSERT_EQ(call({device, info, 0, OUT_ADDR + 0x140}, &VulkanManager::impl_vkCreateSwapchainKHR), VK_SUCCESS);
    const u64 swapchain = memory_.read_u64(OUT_ADDR + 0x140).value();
    constexpr GuestAddr count = OUT_ADDR + 0x180, images = STRUCT_ADDR + 0xC00;
    put32(count, 3);
    ASSERT_EQ(call({device, lo(swapchain), hi(swapchain), count, images}, &VulkanManager::impl_vkGetSwapchainImagesKHR),
              VK_SUCCESS);
    ASSERT_EQ(read_u32(count), 3u);
    const u64 image0 = memory_.read_u64(images).value();

    // Clear image 0 and leave it in PRESENT_SRC_KHR, without acquiring it.
    const u32 command = static_cast<u32>(allocate_command_buffer(create_command_pool()));
    ASSERT_NE(command, 0u);
    constexpr GuestAddr begin = STRUCT_ADDR + 0x380;
    ASSERT_TRUE(memory_.write_bytes(begin, zero.data(), 0x20).is_ok());
    put32(begin, l::CommandBufferBeginInfo_type);
    ASSERT_EQ(call({command, begin}, &VulkanManager::impl_vkBeginCommandBuffer), VK_SUCCESS);
    constexpr GuestAddr barrier = STRUCT_ADDR + 0x400, range = STRUCT_ADDR + 0x480, color = STRUCT_ADDR + 0x4C0;
    const auto transition = [&](u32 before, u32 after) {
        ASSERT_TRUE(memory_.write_bytes(barrier, zero.data(), l::ImageMemoryBarrier_size.x86).is_ok());
        put32(barrier + l::ImageMemoryBarrier_sType.x86, l::ImageMemoryBarrier_type);
        put32(barrier + l::ImageMemoryBarrier_oldLayout.x86, before);
        put32(barrier + l::ImageMemoryBarrier_newLayout.x86, after);
        put32(barrier + l::ImageMemoryBarrier_srcQueueFamilyIndex.x86, l::queue_ignored);
        put32(barrier + l::ImageMemoryBarrier_dstQueueFamilyIndex.x86, l::queue_ignored);
        ASSERT_TRUE(memory_.write_u64(barrier + l::ImageMemoryBarrier_image.x86, image0).is_ok());
        const GuestAddr sub = barrier + l::ImageMemoryBarrier_subresourceRange.x86;
        put32(sub + l::ImageSubresourceRange_aspectMask.x86, l::aspect_color);
        put32(sub + l::ImageSubresourceRange_levelCount.x86, 1);
        put32(sub + l::ImageSubresourceRange_layerCount.x86, 1);
        (void)call({command, l::stage_top, l::stage_transfer, 0, 0, 0, 0, 0, 1, barrier},
                   &VulkanManager::impl_vkCmdPipelineBarrier);
    };
    transition(l::layout_undefined, l::layout_transfer_dst);
    ASSERT_TRUE(memory_.write_bytes(range, zero.data(), 0x20).is_ok());
    put32(range + l::ImageSubresourceRange_aspectMask.x86, l::aspect_color);
    put32(range + l::ImageSubresourceRange_levelCount.x86, 1);
    put32(range + l::ImageSubresourceRange_layerCount.x86, 1);
    ASSERT_TRUE(memory_.write_bytes(color, zero.data(), 16).is_ok());
    (void)call({command, lo(image0), hi(image0), l::layout_transfer_dst, color, 1, range},
               &VulkanManager::impl_vkCmdClearColorImage);
    transition(l::layout_transfer_dst, l::layout_present);
    ASSERT_EQ(call({command}, &VulkanManager::impl_vkEndCommandBuffer), VK_SUCCESS);

    ASSERT_EQ(call({device, 0, 0, OUT_ADDR}, &VulkanManager::impl_vkGetDeviceQueue), VK_SUCCESS);
    const u32 queue = read_u32(OUT_ADDR);
    constexpr GuestAddr commands = STRUCT_ADDR + 0x500, submit = STRUCT_ADDR + 0x520;
    put32(commands, command);
    ASSERT_TRUE(memory_.write_bytes(submit, zero.data(), l::SubmitInfo_size.x86).is_ok());
    put32(submit + l::SubmitInfo_sType.x86, l::SubmitInfo_type);
    put32(submit + l::SubmitInfo_commandBufferCount.x86, 1);
    put32(submit + l::SubmitInfo_pCommandBuffers.x86, commands);
    EXPECT_EQ(call({queue, 1, submit, 0, 0}, &VulkanManager::impl_vkQueueSubmit), VK_SUCCESS);
    EXPECT_EQ(call({queue}, &VulkanManager::impl_vkQueueWaitIdle), VK_SUCCESS);

    // Presenting image 0 before acquiring it: VUID-VkPresentInfoKHR-pImageIndices-01430.
    constexpr GuestAddr present = STRUCT_ADDR + 0x600, chains = STRUCT_ADDR + 0x640, index = STRUCT_ADDR + 0x650;
    ASSERT_TRUE(memory_.write_u64(chains, swapchain).is_ok());
    put32(index, 0);
    ASSERT_TRUE(memory_.write_bytes(present, zero.data(), 0x40).is_ok());
    put32(present + l::PresentInfoKHR_sType.x86, l::PresentInfoKHR_type);
    put32(present + l::PresentInfoKHR_swapchainCount.x86, 1);
    put32(present + l::PresentInfoKHR_pSwapchains.x86, chains);
    put32(present + l::PresentInfoKHR_pImageIndices.x86, index);
    EXPECT_EQ(call({queue, present}, &VulkanManager::impl_vkQueuePresentKHR), l::validation_failed);

    // Acquired (the first available image is 0) and in PRESENT_SRC_KHR: presented.
    constexpr GuestAddr fence_info = STRUCT_ADDR + 0x680;
    ASSERT_TRUE(memory_.write_bytes(fence_info, zero.data(), 0x20).is_ok());
    put32(fence_info, l::FenceCreateInfo_type);
    ASSERT_EQ(call({device, fence_info, 0, OUT_ADDR + 0x1C0}, &VulkanManager::impl_vkCreateFence), VK_SUCCESS);
    const u64 fence = memory_.read_u64(OUT_ADDR + 0x1C0).value();
    constexpr GuestAddr acquired = OUT_ADDR + 0x1D0;
    ASSERT_EQ(call({device, lo(swapchain), hi(swapchain), 0xFFFFFFFFu, 0xFFFFFFFFu, 0, 0, lo(fence), hi(fence),
                    acquired},
                   &VulkanManager::impl_vkAcquireNextImageKHR),
              VK_SUCCESS);
    ASSERT_EQ(read_u32(acquired), 0u);
    EXPECT_EQ(call({queue, present}, &VulkanManager::impl_vkQueuePresentKHR), VK_SUCCESS);

    // Spec "Queue Submission" / vkQueuePresentKHR: neither waits for the GPU.
    // The present follows earlier submissions in queue order, but the caller
    // goes on while the GPU runs them; the fence signals, and the presented
    // image returns to acquisition, once the GPU has. Vitreo waited for the
    // queue to go idle at every present, so the CPU never overlapped the GPU.
    ASSERT_EQ(call({queue}, &VulkanManager::impl_vkQueueWaitIdle), VK_SUCCESS);
    // A single-thread integer recurrence long enough to still be running when
    // the present returns (bounded: no memory spinning, one invocation).
    ::vitreo::graphics::glsl_compiler_init();
    ::vitreo::graphics::GlslCompileOptions gopts{};
    gopts.vulkan_semantics = true;
    std::vector<u32> spirv;
    ASSERT_TRUE(::vitreo::graphics::compile_glsl_to_spirv(R"(
#version 450
layout(local_size_x = 1) in;
layout(std430, set = 0, binding = 0) buffer Out { uint words[]; } o;
layout(push_constant) uniform P { uint n; } p;
void main() {
    uint x = 1u;
    for (uint i = 0u; i < p.n; ++i) x = x * 1664525u + 1013904223u;
    o.words[0] = x;
}
)", ::vitreo::graphics::ShaderStage::Compute, gopts, spirv));
    constexpr u32 kSteps = 1u << 25;
    u32 expected = 1u;
    for (u32 i = 0; i < kSteps; ++i) expected = expected * 1664525u + 1013904223u;
    constexpr GuestAddr code = STRUCT_ADDR + 0x5000, module_info = STRUCT_ADDR + 0x4000;
    ASSERT_TRUE(memory_.write_bytes(code, reinterpret_cast<const Byte*>(spirv.data()), spirv.size() * 4).is_ok());
    ASSERT_TRUE(memory_.write_bytes(module_info, zero.data(), 0x40).is_ok());
    put32(module_info + l::ShaderModuleCreateInfo_sType.x86, l::ShaderModuleCreateInfo_type);
    put32(module_info + l::ShaderModuleCreateInfo_codeSize.x86, static_cast<u32>(spirv.size() * 4));
    put32(module_info + l::ShaderModuleCreateInfo_pCode.x86, code);
    ASSERT_EQ(call({device, module_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateShaderModule), VK_SUCCESS);
    const u64 module = memory_.read_u64(OUT_ADDR).value();
    constexpr GuestAddr binding = STRUCT_ADDR + 0x4080, set_info = STRUCT_ADDR + 0x40C0;
    ASSERT_TRUE(memory_.write_bytes(binding, zero.data(), 0x20).is_ok());
    put32(binding + l::DescriptorSetLayoutBinding_descriptorType.x86, l::descriptor_storage_buffer);
    put32(binding + l::DescriptorSetLayoutBinding_descriptorCount.x86, 1);
    put32(binding + l::DescriptorSetLayoutBinding_stageFlags.x86, l::shader_stage_compute);
    ASSERT_TRUE(memory_.write_bytes(set_info, zero.data(), 0x30).is_ok());
    put32(set_info + l::DescriptorSetLayoutCreateInfo_sType.x86, l::DescriptorSetLayoutCreateInfo_type);
    put32(set_info + l::DescriptorSetLayoutCreateInfo_bindingCount.x86, 1);
    put32(set_info + l::DescriptorSetLayoutCreateInfo_pBindings.x86, binding);
    ASSERT_EQ(call({device, set_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateDescriptorSetLayout), VK_SUCCESS);
    constexpr GuestAddr layouts = STRUCT_ADDR + 0x4100, push_range = STRUCT_ADDR + 0x4110,
                        layout_info = STRUCT_ADDR + 0x4120;
    ASSERT_TRUE(memory_.write_u64(layouts, memory_.read_u64(OUT_ADDR).value()).is_ok());
    put32(push_range, l::shader_stage_compute);
    put32(push_range + 4, 0);
    put32(push_range + 8, 4);
    ASSERT_TRUE(memory_.write_bytes(layout_info, zero.data(), 0x30).is_ok());
    put32(layout_info, l::PipelineLayoutCreateInfo_type);
    put32(layout_info + l::PipelineLayoutCreateInfo_setLayoutCount.x86, 1);
    put32(layout_info + l::PipelineLayoutCreateInfo_pSetLayouts.x86, layouts);
    put32(layout_info + l::PipelineLayoutCreateInfo_pushConstantRangeCount.x86, 1);
    put32(layout_info + l::PipelineLayoutCreateInfo_pPushConstantRanges.x86, push_range);
    ASSERT_EQ(call({device, layout_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreatePipelineLayout), VK_SUCCESS);
    const u64 pipeline_layout = memory_.read_u64(OUT_ADDR).value();
    constexpr GuestAddr pipeline_info = STRUCT_ADDR + 0x4200, entry = STRUCT_ADDR + 0x42F0;
    ASSERT_TRUE(memory_.write_bytes(pipeline_info, zero.data(), 0x100).is_ok());
    ASSERT_TRUE(memory_.write_bytes(entry, reinterpret_cast<const Byte*>("main"), 5).is_ok());
    const GuestAddr stage = pipeline_info + l::ComputePipelineCreateInfo_stage.x86;
    put32(pipeline_info, l::ComputePipelineCreateInfo_type);
    ASSERT_TRUE(memory_.write_u64(pipeline_info + l::ComputePipelineCreateInfo_layout.x86, pipeline_layout).is_ok());
    put32(stage, l::PipelineShaderStageCreateInfo_type);
    put32(stage + l::PipelineShaderStageCreateInfo_stage.x86, l::shader_stage_compute);
    ASSERT_TRUE(memory_.write_u64(stage + l::PipelineShaderStageCreateInfo_module.x86, module).is_ok());
    put32(stage + l::PipelineShaderStageCreateInfo_pName.x86, entry);
    ASSERT_EQ(call({device, 0, 0, 1, pipeline_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateComputePipelines),
              VK_SUCCESS);
    const u64 pipeline = memory_.read_u64(OUT_ADDR).value();
    const u64 memory = allocate_memory(4096);
    const GuestAddr mapped = map_memory(memory, 0, 4096);
    ASSERT_NE(mapped, 0u);
    const u64 out = create_buffer(256, l::buffer_storage_usage);
    ASSERT_TRUE(out != 0 && bind_buffer(out, memory, 0));
    put32(mapped, 0);
    constexpr GuestAddr pool_sizes = STRUCT_ADDR + 0x4300, pool_info = STRUCT_ADDR + 0x4310,
                        alloc_info = STRUCT_ADDR + 0x4340;
    put32(pool_sizes, l::descriptor_storage_buffer);
    put32(pool_sizes + 4, 1);
    ASSERT_TRUE(memory_.write_bytes(pool_info, zero.data(), 0x20).is_ok());
    put32(pool_info + l::DescriptorPoolCreateInfo_sType.x86, l::DescriptorPoolCreateInfo_type);
    put32(pool_info + l::DescriptorPoolCreateInfo_maxSets.x86, 1);
    put32(pool_info + l::DescriptorPoolCreateInfo_poolSizeCount.x86, 1);
    put32(pool_info + l::DescriptorPoolCreateInfo_pPoolSizes.x86, pool_sizes);
    ASSERT_EQ(call({device, pool_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateDescriptorPool), VK_SUCCESS);
    ASSERT_TRUE(memory_.write_bytes(alloc_info, zero.data(), 0x20).is_ok());
    put32(alloc_info + l::DescriptorSetAllocateInfo_sType.x86, l::DescriptorSetAllocateInfo_type);
    ASSERT_TRUE(memory_.write_u64(alloc_info + l::DescriptorSetAllocateInfo_descriptorPool.x86,
                                  memory_.read_u64(OUT_ADDR).value()).is_ok());
    put32(alloc_info + l::DescriptorSetAllocateInfo_descriptorSetCount.x86, 1);
    put32(alloc_info + l::DescriptorSetAllocateInfo_pSetLayouts.x86, layouts);
    ASSERT_EQ(call({device, alloc_info, OUT_ADDR}, &VulkanManager::impl_vkAllocateDescriptorSets), VK_SUCCESS);
    const u64 set = memory_.read_u64(OUT_ADDR).value();
    constexpr GuestAddr write = STRUCT_ADDR + 0x4380, buffer_info = STRUCT_ADDR + 0x43C0;
    ASSERT_TRUE(memory_.write_u64(buffer_info, out).is_ok());
    ASSERT_TRUE(memory_.write_u64(buffer_info + 8, 0).is_ok());
    ASSERT_TRUE(memory_.write_u64(buffer_info + 16, ~0ull).is_ok());
    ASSERT_TRUE(memory_.write_bytes(write, zero.data(), l::WriteDescriptorSet_size.x86).is_ok());
    put32(write + l::WriteDescriptorSet_sType.x86, l::WriteDescriptorSet_type);
    ASSERT_TRUE(memory_.write_u64(write + l::WriteDescriptorSet_dstSet.x86, set).is_ok());
    put32(write + l::WriteDescriptorSet_descriptorCount.x86, 1);
    put32(write + l::WriteDescriptorSet_descriptorType.x86, l::descriptor_storage_buffer);
    put32(write + l::WriteDescriptorSet_pBufferInfo.x86, buffer_info);
    (void)call({device, 1, write, 0, 0}, &VulkanManager::impl_vkUpdateDescriptorSets);
    const u32 slow = static_cast<u32>(allocate_command_buffer(create_command_pool()));
    ASSERT_NE(slow, 0u);
    ASSERT_EQ(call({slow, begin}, &VulkanManager::impl_vkBeginCommandBuffer), VK_SUCCESS);
    (void)call({slow, l::bind_compute, lo(pipeline), hi(pipeline)}, &VulkanManager::impl_vkCmdBindPipeline);
    constexpr GuestAddr set_list = STRUCT_ADDR + 0x4400, steps = STRUCT_ADDR + 0x4410;
    ASSERT_TRUE(memory_.write_u64(set_list, set).is_ok());
    put32(steps, kSteps);
    (void)call({slow, l::bind_compute, lo(pipeline_layout), hi(pipeline_layout), 0, 1, set_list, 0, 0},
               &VulkanManager::impl_vkCmdBindDescriptorSets);
    (void)call({slow, lo(pipeline_layout), hi(pipeline_layout), l::shader_stage_compute, 0, 4, steps},
               &VulkanManager::impl_vkCmdPushConstants);
    (void)call({slow, 1, 1, 1}, &VulkanManager::impl_vkCmdDispatch);
    ASSERT_EQ(call({slow}, &VulkanManager::impl_vkEndCommandBuffer), VK_SUCCESS);
    ASSERT_EQ(call({device, fence_info, 0, OUT_ADDR + 0x1E0}, &VulkanManager::impl_vkCreateFence), VK_SUCCESS);
    const u64 done = memory_.read_u64(OUT_ADDR + 0x1E0).value();
    put32(commands, slow);
    ASSERT_EQ(call({queue, 1, submit, lo(done), hi(done)}, &VulkanManager::impl_vkQueueSubmit), VK_SUCCESS);
    // Present the image the earlier present returned.
    constexpr GuestAddr second = OUT_ADDR + 0x1F0;
    ASSERT_EQ(call({device, lo(swapchain), hi(swapchain), 0xFFFFFFFFu, 0xFFFFFFFFu, 0, 0, lo(fence), hi(fence),
                    second},
                   &VulkanManager::impl_vkAcquireNextImageKHR),
              l::validation_failed)
        << "the acquire fence from before is still signalled";
    // The images take turns: an application that keeps its frames by image
    // index would wait for the frame just submitted if the image presented
    // last came straight back.
    for (const u32 image : {1u, 2u, 0u}) {
        ASSERT_EQ(call({device, 1, OUT_ADDR + 0x1C0}, &VulkanManager::impl_vkResetFences), VK_SUCCESS);
        ASSERT_EQ(call({device, lo(swapchain), hi(swapchain), 0xFFFFFFFFu, 0xFFFFFFFFu, 0, 0, lo(fence), hi(fence),
                        second},
                       &VulkanManager::impl_vkAcquireNextImageKHR),
                  VK_SUCCESS);
        ASSERT_EQ(read_u32(second), image);
    }
    EXPECT_EQ(call({queue, present}, &VulkanManager::impl_vkQueuePresentKHR), VK_SUCCESS);
    EXPECT_EQ(call({device, lo(done), hi(done)}, &VulkanManager::impl_vkGetFenceStatus), l::not_ready)
        << "the present returned while the GPU still ran the submission before it";
    ASSERT_TRUE(memory_.write_u64(OUT_ADDR + 0x200, done).is_ok());
    ASSERT_EQ(call({device, 1, OUT_ADDR + 0x200, 1, 0xFFFFFFFFu, 0xFFFFFFFFu}, &VulkanManager::impl_vkWaitForFences),
              VK_SUCCESS);
    EXPECT_EQ(read_u32(mapped), expected) << "the GPU ran the submission";
    // Once the queue is idle the presented image is free again; the two still
    // acquired are not given out twice.
    ASSERT_EQ(call({queue}, &VulkanManager::impl_vkQueueWaitIdle), VK_SUCCESS);
    ASSERT_EQ(call({device, 1, OUT_ADDR + 0x1C0}, &VulkanManager::impl_vkResetFences), VK_SUCCESS);
    ASSERT_EQ(call({device, lo(swapchain), hi(swapchain), 0, 0, 0, 0, lo(fence), hi(fence), second},
                   &VulkanManager::impl_vkAcquireNextImageKHR),
              VK_SUCCESS);
    EXPECT_EQ(read_u32(second), 0u);
    ASSERT_EQ(call({device, 1, OUT_ADDR + 0x1C0}, &VulkanManager::impl_vkResetFences), VK_SUCCESS);
    EXPECT_EQ(call({device, lo(swapchain), hi(swapchain), 0, 0, 0, 0, lo(fence), hi(fence), second},
                   &VulkanManager::impl_vkAcquireNextImageKHR),
              l::not_ready);

    // Nor does a present wait for earlier submissions to start: one held back
    // by a timeline value the host signals only after the present returns.
    constexpr GuestAddr type_info = STRUCT_ADDR + 0x4500, semaphore_info = STRUCT_ADDR + 0x4520,
                        timeline = STRUCT_ADDR + 0x4540, value = STRUCT_ADDR + 0x4560, waits = STRUCT_ADDR + 0x4568,
                        mask = STRUCT_ADDR + 0x4570, signal = STRUCT_ADDR + 0x4580;
    ASSERT_TRUE(memory_.write_bytes(type_info, zero.data(), 0xA0).is_ok());
    put32(type_info + l::SemaphoreTypeCreateInfo_sType.x86, l::SemaphoreTypeCreateInfo_type);
    put32(type_info + l::SemaphoreTypeCreateInfo_semaphoreType.x86, l::semaphore_type_timeline);
    put32(semaphore_info + l::SemaphoreCreateInfo_sType.x86, l::SemaphoreCreateInfo_type);
    put32(semaphore_info + l::SemaphoreCreateInfo_pNext.x86, type_info);
    ASSERT_EQ(call({device, semaphore_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateSemaphore), VK_SUCCESS);
    const u64 semaphore = memory_.read_u64(OUT_ADDR).value();
    ASSERT_TRUE(memory_.write_u64(value, 1).is_ok());
    ASSERT_TRUE(memory_.write_u64(waits, semaphore).is_ok());
    put32(mask, l::stage_transfer);
    put32(timeline + l::TimelineSemaphoreSubmitInfo_sType.x86, l::TimelineSemaphoreSubmitInfo_type);
    put32(timeline + l::TimelineSemaphoreSubmitInfo_waitSemaphoreValueCount.x86, 1);
    put32(timeline + l::TimelineSemaphoreSubmitInfo_pWaitSemaphoreValues.x86, value);
    ASSERT_TRUE(memory_.write_bytes(submit, zero.data(), l::SubmitInfo_size.x86).is_ok());
    put32(submit + l::SubmitInfo_sType.x86, l::SubmitInfo_type);
    put32(submit + l::SubmitInfo_pNext.x86, timeline);
    put32(submit + l::SubmitInfo_waitSemaphoreCount.x86, 1);
    put32(submit + l::SubmitInfo_pWaitSemaphores.x86, waits);
    put32(submit + l::SubmitInfo_pWaitDstStageMask.x86, mask);
    ASSERT_EQ(call({device, 1, OUT_ADDR + 0x200}, &VulkanManager::impl_vkResetFences), VK_SUCCESS);
    ASSERT_EQ(call({queue, 1, submit, lo(done), hi(done)}, &VulkanManager::impl_vkQueueSubmit), VK_SUCCESS);
    EXPECT_EQ(call({queue, present}, &VulkanManager::impl_vkQueuePresentKHR), VK_SUCCESS);
    EXPECT_EQ(call({device, lo(done), hi(done)}, &VulkanManager::impl_vkGetFenceStatus), l::not_ready);
    EXPECT_EQ(call({device, lo(swapchain), hi(swapchain), 0, 0, 0, 0, lo(fence), hi(fence), second},
                   &VulkanManager::impl_vkAcquireNextImageKHR),
              l::not_ready)
        << "the queued present still holds its image";
    put32(signal + l::SemaphoreSignalInfo_sType.x86, l::SemaphoreSignalInfo_type);
    ASSERT_TRUE(memory_.write_u64(signal + l::SemaphoreSignalInfo_semaphore.x86, semaphore).is_ok());
    ASSERT_TRUE(memory_.write_u64(signal + l::SemaphoreSignalInfo_value.x86, 1).is_ok());
    ASSERT_EQ(call({device, signal}, &VulkanManager::impl_vkSignalSemaphore), VK_SUCCESS);
    ASSERT_EQ(call({queue}, &VulkanManager::impl_vkQueueWaitIdle), VK_SUCCESS);
    EXPECT_EQ(call({device, lo(swapchain), hi(swapchain), 0, 0, 0, 0, lo(fence), hi(fence), second},
                   &VulkanManager::impl_vkAcquireNextImageKHR),
              VK_SUCCESS);
    EXPECT_EQ(read_u32(second), 0u);
    windows.destroy(hwnd);
}

TEST_F(VulkanManagerTest, X64InstanceChecksLayerBeforeExtensionAndLeavesOutputOnFailure) {
    namespace layout = vulkan_instance_layout;
    cpu_.init_long_mode();
    (void)memory_.write_u32(STRUCT_ADDR, layout::InstanceCreateInfo_type);
    (void)memory_.write_u32(STRUCT_ADDR + layout::InstanceCreateInfo_enabledLayerCount.x64, 1);
    (void)memory_.write_u32(STRUCT_ADDR + layout::InstanceCreateInfo_enabledExtensionCount.x64, 1);
    (void)memory_.write_u64(OUT_ADDR, 0x123456789abcdef0ull);
    cpu_.gpr.rcx = STRUCT_ADDR;
    cpu_.gpr.rdx = 0;
    cpu_.gpr.r8 = OUT_ADDR;
    auto m = make_marshaler();
    mgr_.impl_vkCreateInstance(m);
    EXPECT_EQ(static_cast<i32>(return_value()), VK_ERROR_LAYER_NOT_PRESENT);
    EXPECT_EQ(memory_.read_u64(OUT_ADDR).value(), 0x123456789abcdef0ull);

    (void)memory_.write_u32(STRUCT_ADDR + layout::InstanceCreateInfo_enabledLayerCount.x64, 0);
    mgr_.impl_vkCreateInstance(m);
    EXPECT_EQ(static_cast<i32>(return_value()), VK_ERROR_EXTENSION_NOT_PRESENT);
    EXPECT_EQ(memory_.read_u64(OUT_ADDR).value(), 0x123456789abcdef0ull);

    (void)memory_.write_u32(STRUCT_ADDR + layout::InstanceCreateInfo_enabledExtensionCount.x64, 0);
    mgr_.impl_vkCreateInstance(m);
    EXPECT_EQ(return_value(), VK_SUCCESS);
    EXPECT_NE(memory_.read_u64(OUT_ADDR).value(), 0u);
}

// -----------------------------------------------------------------------------
// Physical device
// -----------------------------------------------------------------------------

TEST_F(VulkanManagerTest, EnumeratePhysicalDevicesCountQuery) {
    // Passing a null array is the "how many are there" form, and must not
    // touch the array pointer.
    set_args({create_instance(), OUT_ADDR, 0});
    auto m = make_marshaler();
    mgr_.impl_vkEnumeratePhysicalDevices(m);

    EXPECT_EQ(return_value(), VK_SUCCESS);
    EXPECT_EQ(read_u32(OUT_ADDR), 1u) << "one device: the Metal GPU";
}

TEST_F(VulkanManagerTest, EnumeratePhysicalDevicesFillsHandle) {
    (void)memory_.write_u32(OUT_ADDR, 1);  // capacity
    set_args({create_instance(), OUT_ADDR, STRUCT_ADDR});
    auto m = make_marshaler();
    mgr_.impl_vkEnumeratePhysicalDevices(m);

    EXPECT_EQ(return_value(), VK_SUCCESS);
    EXPECT_EQ(read_u32(OUT_ADDR), 1u);
    EXPECT_NE(read_u32(STRUCT_ADDR), 0u) << "device handle must be non-null";
}

TEST_F(VulkanManagerTest, EnumeratePhysicalDevicesReportsIncompleteOnShortBuffer) {
    (void)memory_.write_u32(OUT_ADDR, 0);  // capacity zero, array non-null
    set_args({create_instance(), OUT_ADDR, STRUCT_ADDR});
    auto m = make_marshaler();
    mgr_.impl_vkEnumeratePhysicalDevices(m);

    // VK_INCOMPLETE is part of the contract, not an error: it tells the caller
    // to re-query with a larger buffer.
    EXPECT_EQ(return_value(), VK_INCOMPLETE);
}

TEST_F(VulkanManagerTest, PhysicalDevicePropertiesReportRealDeviceName) {
    set_args({0, STRUCT_ADDR});
    auto m = make_marshaler();
    mgr_.impl_vkGetPhysicalDeviceProperties(m);

    EXPECT_EQ(read_u32(STRUCT_ADDR + VK_PDP_OFFSET_VENDOR_ID), VK_VENDOR_ID_APPLE);
    EXPECT_EQ(read_u32(STRUCT_ADDR + VK_PDP_OFFSET_DEVICE_TYPE),
              VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU)
        << "the discrete-class profile DXGI reports";
    EXPECT_EQ(read_u32(STRUCT_ADDR + VK_PDP_OFFSET_API_VERSION),
              VK_API_VERSION_1_2);

    std::vector<u8> name(VK_MAX_PHYSICAL_DEVICE_NAME_SIZE, 0);
    ASSERT_TRUE(memory_.read_bytes(STRUCT_ADDR + VK_PDP_OFFSET_DEVICE_NAME,
                                   reinterpret_cast<Byte*>(name.data()),
                                   name.size()).is_ok());
    const std::string device_name(reinterpret_cast<const char*>(name.data()));
    EXPECT_FALSE(device_name.empty()) << "device name must be populated";
    EXPECT_LT(device_name.size(), VK_MAX_PHYSICAL_DEVICE_NAME_SIZE)
        << "name must be null-terminated within the array";
}

TEST_F(VulkanManagerTest, PhysicalDeviceReportsImplementedImageAndComputeLimits) {
    set_args({0, STRUCT_ADDR});
    auto m = make_marshaler();
    mgr_.impl_vkGetPhysicalDeviceProperties(m);

    namespace layout = vulkan_instance_layout;
    const auto limits = STRUCT_ADDR + layout::PhysicalDeviceProperties_limits(false);
    EXPECT_EQ(read_u32(limits + layout::PhysicalDeviceLimits_maxImageDimension2D(false)),
              ::vitreo::graphics::MetalDevice::instance().max_texture_size());
    // vkCreateImage accepts 2048 layers (images.cpp); the spec minimum is 256.
    EXPECT_EQ(read_u32(limits + layout::PhysicalDeviceLimits_maxImageArrayLayers(false)), 2048u);
    if (::vitreo::graphics::MetalDevice::instance().available()) {
        // Spec "Required Limits" minimums for the features this device offers.
        const auto f32 = [&](layout::Offset at) { return std::bit_cast<float>(read_u32(limits + at(false))); };
        EXPECT_GE(read_u32(limits + layout::PhysicalDeviceLimits_maxBoundDescriptorSets(false)), 4u);
        EXPECT_GE(read_u32(limits + layout::PhysicalDeviceLimits_maxPushConstantsSize(false)), 128u);
        EXPECT_GE(read_u32(limits + layout::PhysicalDeviceLimits_maxPerStageDescriptorSamplers(false)), 16u);
        EXPECT_GE(read_u32(limits + layout::PhysicalDeviceLimits_maxPerStageResources(false)), 128u);
        EXPECT_GE(read_u32(limits + layout::PhysicalDeviceLimits_maxVertexInputAttributes(false)), 16u);
        EXPECT_GE(read_u32(limits + layout::PhysicalDeviceLimits_maxColorAttachments(false)), 4u);
        EXPECT_GE(read_u32(limits + layout::PhysicalDeviceLimits_maxViewports(false)), 16u) << "multiViewport";
        EXPECT_GE(f32(layout::PhysicalDeviceLimits_maxSamplerLodBias), 2.0f);
        EXPECT_GE(f32(layout::PhysicalDeviceLimits_maxSamplerAnisotropy), 16.0f) << "samplerAnisotropy";
        EXPECT_GT(f32(layout::PhysicalDeviceLimits_timestampPeriod), 0.0f);
        EXPECT_EQ(read_u32(limits + layout::PhysicalDeviceLimits_framebufferColorSampleCounts(false)) & 5u, 5u)
            << "1 and 4 samples are required";
        EXPECT_GE(read_u32(limits + layout::PhysicalDeviceLimits_maxFragmentDualSrcAttachments(false)), 1u);
        EXPECT_EQ(read_u32(limits + layout::PhysicalDeviceLimits_maxDrawIndexedIndexValue(false)), ~0u)
            << "fullDrawIndexUint32";
    }
    if (::vitreo::graphics::MetalDevice::instance().available()) {
        for (u32 axis = 0; axis < 3; ++axis) {
            EXPECT_GE(read_u32(limits + layout::PhysicalDeviceLimits_maxComputeWorkGroupCount(false) +
                               axis * sizeof(u32)), 65535u);
        }
        EXPECT_GE(read_u32(limits + layout::PhysicalDeviceLimits_maxComputeWorkGroupInvocations(false)),
                  128u);
    }
}

TEST_F(VulkanManagerTest, QueueFamilyReportsOneCombinedFamily) {
    set_args({0, OUT_ADDR, 0});
    auto count = make_marshaler();
    mgr_.impl_vkGetPhysicalDeviceQueueFamilyProperties(count);
    EXPECT_EQ(read_u32(OUT_ADDR), 1u);

    (void)memory_.write_u32(OUT_ADDR, 1);
    set_args({0, OUT_ADDR, STRUCT_ADDR});
    auto fill = make_marshaler();
    mgr_.impl_vkGetPhysicalDeviceQueueFamilyProperties(fill);

    // Metal's single queue serves graphics, compute and blit.
    const u32 flags = read_u32(STRUCT_ADDR);
    EXPECT_TRUE(flags & VK_QUEUE_GRAPHICS_BIT);
    EXPECT_TRUE(flags & VK_QUEUE_COMPUTE_BIT);
    EXPECT_TRUE(flags & VK_QUEUE_TRANSFER_BIT);
    EXPECT_EQ(read_u32(STRUCT_ADDR + 4), 1u) << "queueCount";
    EXPECT_EQ(read_u32(STRUCT_ADDR + 12), 1u) << "transfer granularity width";
}

TEST_F(VulkanManagerTest, MemoryPropertiesSeparateDeviceLocalFromHostVisibleMemory) {
    namespace layout = vulkan_instance_layout;
    set_args({0, STRUCT_ADDR});
    auto m = make_marshaler();
    mgr_.impl_vkGetPhysicalDeviceMemoryProperties(m);

    // Type 0 is private storage in a DEVICE_LOCAL heap, where render targets
    // keep their compression; type 1 is CPU-visible storage in a heap of its
    // own, so an application that asks for device-local memory gets type 0.
    // DEVICE_LOCAL is set on a type exactly when its heap has it (refpage
    // VkMemoryPropertyFlagBits).
    EXPECT_EQ(read_u32(STRUCT_ADDR + layout::PhysicalDeviceMemoryProperties_memoryTypeCount.x86), 2u);
    const auto types = STRUCT_ADDR + layout::PhysicalDeviceMemoryProperties_memoryTypes.x86;
    EXPECT_EQ(read_u32(types), static_cast<u32>(VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT));
    EXPECT_EQ(read_u32(types + 4), 0u) << "heapIndex";
    // Metal shared storage is CPU-cached and coherent on Apple silicon.
    EXPECT_EQ(read_u32(types + 8), static_cast<u32>(VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                   VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                                                   layout::memory_host_cached));
    EXPECT_EQ(read_u32(types + 12), 1u) << "heapIndex";
    EXPECT_EQ(read_u32(STRUCT_ADDR + layout::PhysicalDeviceMemoryProperties_memoryHeapCount.x86), 2u);
    const auto heaps = STRUCT_ADDR + layout::PhysicalDeviceMemoryProperties_memoryHeaps.x86;
    EXPECT_NE(memory_.read_u64(heaps).value(), 0u);
    EXPECT_EQ(read_u32(heaps + 8), layout::heap_device_local);
    EXPECT_NE(memory_.read_u64(heaps + 16).value(), 0u);
    EXPECT_EQ(read_u32(heaps + 24), 0u);
}

TEST_F(VulkanManagerTest, PhysicalDeviceProperties2WrapsBaseProperties) {
    const u32 device = physical_device();
    std::vector<u8> props(VK_PDP_SIZE + 8, 0);
    (void)memory_.write_bytes(STRUCT_ADDR, props.data(), props.size());
    (void)memory_.write_u32(STRUCT_ADDR, 1000059001);  // structure type
    (void)memory_.write_u32(STRUCT_ADDR + 4, 0x12345678);  // pNext

    set_args({device, STRUCT_ADDR});
    auto m = make_marshaler();
    mgr_.impl_vkGetPhysicalDeviceProperties2(m);

    EXPECT_EQ(read_u32(STRUCT_ADDR), 1000059001u);
    EXPECT_EQ(read_u32(STRUCT_ADDR + 4), 0x12345678u);
    EXPECT_EQ(read_u32(STRUCT_ADDR + 8 + VK_PDP_OFFSET_API_VERSION),
              VK_API_VERSION_1_2);
    EXPECT_EQ(read_u32(STRUCT_ADDR + 8 + VK_PDP_OFFSET_VENDOR_ID),
              VK_VENDOR_ID_APPLE);
}

TEST_F(VulkanManagerTest, QueueFamilyProperties2WrapsCombinedMetalQueue) {
    const u32 device = physical_device();
    (void)memory_.write_u32(OUT_ADDR, 1);
    std::vector<u8> props(32, 0);
    (void)memory_.write_bytes(STRUCT_ADDR, props.data(), props.size());
    (void)memory_.write_u32(STRUCT_ADDR, 1000059005);  // structure type

    set_args({device, OUT_ADDR, STRUCT_ADDR});
    auto m = make_marshaler();
    mgr_.impl_vkGetPhysicalDeviceQueueFamilyProperties2(m);

    EXPECT_EQ(read_u32(OUT_ADDR), 1u);
    EXPECT_EQ(read_u32(STRUCT_ADDR), 1000059005u);
    EXPECT_EQ(read_u32(STRUCT_ADDR + 8),
              VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT |
                  VK_QUEUE_TRANSFER_BIT);
    EXPECT_EQ(read_u32(STRUCT_ADDR + 12), 1u);
}

TEST_F(VulkanManagerTest, DeviceGroupsContainTheSinglePhysicalDevice) {
    const u32 instance = create_instance();
    (void)memory_.write_u32(OUT_ADDR, 1);
    set_args({instance, OUT_ADDR, STRUCT_ADDR});
    auto enumerate = make_marshaler();
    mgr_.impl_vkEnumeratePhysicalDevices(enumerate);
    const u32 expected_device = read_u32(STRUCT_ADDR);
    set_args({instance, OUT_ADDR, 0});
    auto count = make_marshaler();
    mgr_.impl_vkEnumeratePhysicalDeviceGroups(count);
    ASSERT_EQ(return_value(), VK_SUCCESS);
    ASSERT_EQ(read_u32(OUT_ADDR), 1u);

    (void)memory_.write_u32(OUT_ADDR, 1);
    std::vector<u8> group(144, 0);
    (void)memory_.write_bytes(STRUCT_ADDR, group.data(), group.size());
    (void)memory_.write_u32(STRUCT_ADDR, 1000070000);  // structure type
    set_args({instance, OUT_ADDR, STRUCT_ADDR});
    auto fill = make_marshaler();
    mgr_.impl_vkEnumeratePhysicalDeviceGroups(fill);

    EXPECT_EQ(return_value(), VK_SUCCESS);
    EXPECT_EQ(read_u32(STRUCT_ADDR), 1000070000u);
    EXPECT_EQ(read_u32(STRUCT_ADDR + 8), 1u);
    EXPECT_EQ(read_u32(STRUCT_ADDR + 12), expected_device);
    EXPECT_EQ(read_u32(STRUCT_ADDR + 140), 0u);
}

TEST_F(VulkanManagerTest, HeadlessDeviceAdvertisesMemoryQueriesAndRejectsUnsupportedFormats) {
    const auto physical = physical_device();
    (void)memory_.write_u32(OUT_ADDR, 99);
    set_args({physical, 0, OUT_ADDR, STRUCT_ADDR});
    auto extensions = make_marshaler();
    mgr_.impl_vkEnumerateDeviceExtensionProperties(extensions);
    EXPECT_EQ(return_value(), VK_SUCCESS);
    // Five device extensions plus the 25 promoted ones (promoted_extensions.hpp);
    // no swapchain headless.
    EXPECT_EQ(read_u32(OUT_ADDR), 30u);

    std::vector<u8> properties(32, 0xCC);
    (void)memory_.write_bytes(STRUCT_ADDR, properties.data(), properties.size());
    set_args({physical_device(), 44, 2, 0, 0, 0, STRUCT_ADDR});
    auto image_format = make_marshaler();
    mgr_.impl_vkGetPhysicalDeviceImageFormatProperties(image_format);
    EXPECT_EQ(static_cast<i32>(return_value()),
              VK_ERROR_FORMAT_NOT_SUPPORTED);
    for (u32 offset = 0; offset < 32; offset += 4) {
        EXPECT_EQ(read_u32(STRUCT_ADDR + offset), 0u);
    }
}

TEST_F(VulkanManagerTest, ThunksExposeRequiredOnePointTwoTopologySurface) {
    const auto exports = create_vulkan_thunks(mgr_);
    const std::vector<std::string> required = {
        "vkEnumerateDeviceExtensionProperties",
        "vkEnumerateDeviceLayerProperties",
        "vkGetPhysicalDeviceFormatProperties",
        "vkGetPhysicalDeviceImageFormatProperties",
        "vkGetPhysicalDeviceSparseImageFormatProperties",
        "vkEnumeratePhysicalDeviceGroups",
        "vkGetPhysicalDeviceExternalBufferProperties",
        "vkGetPhysicalDeviceExternalFenceProperties",
        "vkGetPhysicalDeviceExternalSemaphoreProperties",
        "vkGetPhysicalDeviceFeatures2",
        "vkGetPhysicalDeviceFormatProperties2",
        "vkGetPhysicalDeviceImageFormatProperties2",
        "vkGetPhysicalDeviceMemoryProperties2",
        "vkGetPhysicalDeviceProperties2",
        "vkGetPhysicalDeviceQueueFamilyProperties2",
        "vkGetPhysicalDeviceSparseImageFormatProperties2",
        "vkCmdBindPipeline",
        "vkCmdDispatch",
        "vkCmdDispatchIndirect",
        "vkCmdPushConstants",
    };
    for (const auto& name : required) {
        EXPECT_NE(std::find_if(exports.entries.begin(), exports.entries.end(),
                               [&](const auto& entry) {
                                   return entry.name == name;
                               }),
                  exports.entries.end())
            << name;
    }
}

TEST_F(VulkanManagerTest, QueueSubmitPopsTheFullX86FenceArgument) {
    const auto exports = create_vulkan_thunks(mgr_);
    const auto submit = std::find_if(exports.entries.begin(), exports.entries.end(),
        [](const auto& entry) { return entry.name == "vkQueueSubmit"; });
    ASSERT_NE(submit, exports.entries.end());
    constexpr auto dispatchable_handle_size = sizeof(u32);
    constexpr auto non_dispatchable_handle_size = sizeof(u64);
    EXPECT_EQ(submit->stdcall_bytes,
              dispatchable_handle_size + sizeof(u32) + sizeof(u32) + non_dispatchable_handle_size);
}

// -----------------------------------------------------------------------------
// Logical device
// -----------------------------------------------------------------------------

TEST_F(VulkanManagerTest, CreateDeviceRejectsUnknownPhysicalDevice) {
    (void)memory_.write_u32(OUT_ADDR, 0xCCCCCCCC);  // poison
    set_args({0xBADBAD, 0, 0, OUT_ADDR});
    auto m = make_marshaler();
    mgr_.impl_vkCreateDevice(m);

    EXPECT_EQ(static_cast<i32>(return_value()), VK_ERROR_INITIALIZATION_FAILED);
    EXPECT_EQ(read_u32(OUT_ADDR), 0u) << "handle must be cleared on failure";
}

TEST_F(VulkanManagerTest, CreateDeviceRefusesRequestedExtensions) {
    namespace layout = vulkan_instance_layout;
    std::vector<u8> info(64, 0);
    (void)memory_.write_bytes(STRUCT_ADDR, info.data(), info.size());
    write_ansi(NAME_ADDR, "VK_TEST_unavailable");
    (void)memory_.write_u32(STRUCT_ADDR + 64, NAME_ADDR);
    (void)memory_.write_u32(STRUCT_ADDR + layout::DeviceCreateInfo_enabledExtensionCount.x86, 1);
    (void)memory_.write_u32(STRUCT_ADDR + layout::DeviceCreateInfo_ppEnabledExtensionNames.x86,
                            STRUCT_ADDR + 64);

    set_args({physical_device(), STRUCT_ADDR, 0, OUT_ADDR});
    auto m = make_marshaler();
    mgr_.impl_vkCreateDevice(m);
    EXPECT_EQ(static_cast<i32>(return_value()), VK_ERROR_EXTENSION_NOT_PRESENT);
}

TEST_F(VulkanManagerTest, Maintenance2AndScalarBlockLayoutAreAdvertisedAndEnable) {
    namespace layout = vulkan_instance_layout;
    const auto physical = physical_device();
    // Names come back in the enumeration with their SDK spec versions.
    constexpr u32 list = STRUCT_ADDR + 0x1000;
    (void)memory_.write_u32(OUT_ADDR, 40);
    set_args({physical, 0, OUT_ADDR, list});
    auto enumerate = make_marshaler();
    mgr_.impl_vkEnumerateDeviceExtensionProperties(enumerate);
    ASSERT_EQ(return_value(), VK_SUCCESS);
    bool maintenance2 = false, scalar = false;
    for (u32 i = 0; i < read_u32(OUT_ADDR); ++i) {
        const GuestAddr entry = list + i * layout::ExtensionProperties_size.x86;
        std::array<char, 256> bytes{};
        ASSERT_TRUE(memory_.read_bytes(entry + layout::ExtensionProperties_extensionName.x86,
                                       reinterpret_cast<Byte*>(bytes.data()), bytes.size() - 1).is_ok());
        const std::string name(bytes.data());
        const auto spec = read_u32(entry + layout::ExtensionProperties_specVersion.x86);
        if (name == "VK_KHR_maintenance2") maintenance2 = spec == layout::maintenance2_spec;
        if (name == "VK_EXT_scalar_block_layout") scalar = spec == layout::scalar_block_layout_spec;
    }
    EXPECT_TRUE(maintenance2);
    EXPECT_TRUE(scalar);
    // Promoted extensions carry their own SDK spec versions too.
    bool renderpass2 = false, timeline = false;
    for (u32 i = 0; i < read_u32(OUT_ADDR); ++i) {
        const GuestAddr entry = list + i * layout::ExtensionProperties_size.x86;
        std::array<char, 256> bytes{};
        ASSERT_TRUE(memory_.read_bytes(entry + layout::ExtensionProperties_extensionName.x86,
                                       reinterpret_cast<Byte*>(bytes.data()), bytes.size() - 1).is_ok());
        const std::string name(bytes.data());
        const auto spec = read_u32(entry + layout::ExtensionProperties_specVersion.x86);
        if (name == "VK_KHR_create_renderpass2") renderpass2 = spec == layout::create_renderpass2_spec;
        if (name == "VK_KHR_timeline_semaphore") timeline = spec == layout::timeline_semaphore_spec;
    }
    EXPECT_TRUE(renderpass2);
    EXPECT_TRUE(timeline);

    // VkPhysicalDeviceProperties2 -> VkPhysicalDevicePointClippingProperties.
    constexpr u32 props = STRUCT_ADDR;
    constexpr u32 clipping = STRUCT_ADDR + 0x800;
    std::vector<u8> zero(0x900, 0);
    (void)memory_.write_bytes(props, zero.data(), zero.size());
    (void)memory_.write_u32(props + layout::BaseOutStructure_pNext.x86, clipping);
    (void)memory_.write_u32(clipping + layout::PhysicalDevicePointClippingProperties_sType.x86,
                            layout::PointClippingProperties_type);
    (void)memory_.write_u32(clipping + layout::PhysicalDevicePointClippingProperties_pointClippingBehavior.x86, 0xCC);
    set_args({physical, props});
    auto properties = make_marshaler();
    mgr_.impl_vkGetPhysicalDeviceProperties2(properties);
    EXPECT_EQ(read_u32(clipping + layout::PhysicalDevicePointClippingProperties_pointClippingBehavior.x86),
              layout::point_clipping_all_planes);

    // VkPhysicalDeviceFeatures2 -> scalarBlockLayout reported VK_TRUE.
    constexpr u32 features = STRUCT_ADDR;
    constexpr u32 scalar_node = STRUCT_ADDR + 0x800;
    (void)memory_.write_bytes(features, zero.data(), zero.size());
    (void)memory_.write_u32(features + layout::PhysicalDeviceFeatures2_sType.x86, layout::Features2_type);
    (void)memory_.write_u32(features + layout::PhysicalDeviceFeatures2_pNext.x86, scalar_node);
    (void)memory_.write_u32(scalar_node + layout::PhysicalDeviceScalarBlockLayoutFeatures_sType.x86,
                            layout::ScalarBlockLayoutFeatures_type);
    set_args({physical, features});
    auto query = make_marshaler();
    mgr_.impl_vkGetPhysicalDeviceFeatures2(query);
    EXPECT_EQ(read_u32(scalar_node + layout::PhysicalDeviceScalarBlockLayoutFeatures_scalarBlockLayout.x86), 1u);

    // A device enabling both extensions and the feature is created.
    constexpr u32 info = STRUCT_ADDR + 0x400;
    constexpr u32 names = STRUCT_ADDR + 0x600;
    (void)memory_.write_bytes(info, zero.data(), 0x100);
    (void)memory_.write_u32(scalar_node + layout::PhysicalDeviceScalarBlockLayoutFeatures_pNext.x86, 0);
    (void)memory_.write_u32(info + layout::DeviceCreateInfo_pNext.x86, scalar_node);
    write_ansi(NAME_ADDR, "VK_KHR_maintenance2");
    write_ansi(NAME_ADDR + 0x40, "VK_EXT_scalar_block_layout");
    (void)memory_.write_u32(names, NAME_ADDR);
    (void)memory_.write_u32(names + 4, NAME_ADDR + 0x40);
    (void)memory_.write_u32(info + layout::DeviceCreateInfo_enabledExtensionCount.x86, 2);
    (void)memory_.write_u32(info + layout::DeviceCreateInfo_ppEnabledExtensionNames.x86, names);
    set_args({physical, info, 0, OUT_ADDR});
    auto create = make_marshaler();
    mgr_.impl_vkCreateDevice(create);
    EXPECT_EQ(return_value(), VK_SUCCESS);
    EXPECT_NE(read_u32(OUT_ADDR), 0u);
}

TEST_F(VulkanManagerTest, FeatureQueriesAndDeviceCreationShareOneSupportedSet) {
    namespace layout = vulkan_instance_layout;
    const auto physical = physical_device();
    std::vector<u8> zero(0x900, 0);
    // Core features: the members this implementation backs (spec member
    // names; every other member reads VK_FALSE).
    constexpr u32 core = STRUCT_ADDR;
    (void)memory_.write_bytes(core, zero.data(), zero.size());
    set_args({physical, core});
    auto core_query = make_marshaler();
    mgr_.impl_vkGetPhysicalDeviceFeatures(core_query);
    const std::set<u32> core_on{
        layout::PhysicalDeviceFeatures_robustBufferAccess.x86, layout::PhysicalDeviceFeatures_fullDrawIndexUint32.x86,
        layout::PhysicalDeviceFeatures_imageCubeArray.x86, layout::PhysicalDeviceFeatures_independentBlend.x86,
        layout::PhysicalDeviceFeatures_dualSrcBlend.x86, layout::PhysicalDeviceFeatures_multiDrawIndirect.x86,
        layout::PhysicalDeviceFeatures_drawIndirectFirstInstance.x86, layout::PhysicalDeviceFeatures_depthClamp.x86,
        layout::PhysicalDeviceFeatures_depthBiasClamp.x86, layout::PhysicalDeviceFeatures_largePoints.x86,
        layout::PhysicalDeviceFeatures_multiViewport.x86, layout::PhysicalDeviceFeatures_samplerAnisotropy.x86,
        layout::PhysicalDeviceFeatures_textureCompressionETC2.x86,
        layout::PhysicalDeviceFeatures_textureCompressionASTC_LDR.x86,
        layout::PhysicalDeviceFeatures_textureCompressionBC.x86, layout::PhysicalDeviceFeatures_occlusionQueryPrecise.x86,
        layout::PhysicalDeviceFeatures_pipelineStatisticsQuery.x86,
        layout::PhysicalDeviceFeatures_fragmentStoresAndAtomics.x86,
        layout::PhysicalDeviceFeatures_shaderImageGatherExtended.x86,
        layout::PhysicalDeviceFeatures_shaderStorageImageExtendedFormats.x86,
        layout::PhysicalDeviceFeatures_shaderStorageImageReadWithoutFormat.x86,
        layout::PhysicalDeviceFeatures_shaderStorageImageWriteWithoutFormat.x86,
        layout::PhysicalDeviceFeatures_shaderUniformBufferArrayDynamicIndexing.x86,
        layout::PhysicalDeviceFeatures_shaderSampledImageArrayDynamicIndexing.x86,
        layout::PhysicalDeviceFeatures_shaderStorageBufferArrayDynamicIndexing.x86,
        layout::PhysicalDeviceFeatures_shaderStorageImageArrayDynamicIndexing.x86,
        layout::PhysicalDeviceFeatures_shaderClipDistance.x86, layout::PhysicalDeviceFeatures_shaderCullDistance.x86,
        layout::PhysicalDeviceFeatures_shaderInt64.x86,
        layout::PhysicalDeviceFeatures_shaderInt16.x86, layout::PhysicalDeviceFeatures_shaderResourceMinLod.x86,
        layout::PhysicalDeviceFeatures_variableMultisampleRate.x86,
        layout::PhysicalDeviceFeatures_geometryShader.x86, layout::PhysicalDeviceFeatures_tessellationShader.x86,
        layout::PhysicalDeviceFeatures_shaderTessellationAndGeometryPointSize.x86,
        layout::PhysicalDeviceFeatures_depthBounds.x86};
    for (u32 offset = 0; offset < layout::PhysicalDeviceFeatures_size.x86; offset += 4) {
        EXPECT_EQ(read_u32(core + offset), core_on.contains(offset) ? 1u : 0u) << "member " << offset / 4;
    }
    EXPECT_EQ(read_u32(core + layout::PhysicalDeviceFeatures_geometryShader.x86), 1u);
    EXPECT_EQ(read_u32(core + layout::PhysicalDeviceFeatures_tessellationShader.x86), 1u);
    EXPECT_EQ(read_u32(core + layout::PhysicalDeviceFeatures_logicOp.x86), 0u);

    // Vulkan 1.1 / 1.2 aggregates: exactly the members backed here. Unknown
    // structures keep their bytes.
    constexpr u32 features = STRUCT_ADDR;
    constexpr u32 v11 = STRUCT_ADDR + 0x200;
    constexpr u32 v12 = STRUCT_ADDR + 0x300;
    constexpr u32 unknown = STRUCT_ADDR + 0x500;
    (void)memory_.write_bytes(features, zero.data(), zero.size());
    std::vector<u8> poison(0x100, 0xCC);
    (void)memory_.write_bytes(v11, poison.data(), layout::PhysicalDeviceVulkan11Features_size.x86);
    (void)memory_.write_bytes(v12, poison.data(), layout::PhysicalDeviceVulkan12Features_size.x86);
    (void)memory_.write_bytes(unknown, poison.data(), 16);
    (void)memory_.write_u32(features + layout::PhysicalDeviceFeatures2_sType.x86, layout::Features2_type);
    (void)memory_.write_u32(features + layout::PhysicalDeviceFeatures2_pNext.x86, v11);
    (void)memory_.write_u32(v11, layout::Vulkan11Features_type);
    (void)memory_.write_u32(v11 + layout::PhysicalDeviceVulkan11Features_pNext.x86, v12);
    (void)memory_.write_u32(v12, layout::Vulkan12Features_type);
    (void)memory_.write_u32(v12 + layout::PhysicalDeviceVulkan12Features_pNext.x86, unknown);
    (void)memory_.write_u32(unknown, 0x7FFFFFF0u);  // no such structure
    (void)memory_.write_u32(unknown + 4, 0);
    set_args({physical, features});
    auto query = make_marshaler();
    mgr_.impl_vkGetPhysicalDeviceFeatures2(query);
    EXPECT_EQ(read_u32(features + layout::PhysicalDeviceFeatures2_features.x86), 1u);
    const std::set<u32> v11_on{layout::PhysicalDeviceVulkan11Features_storageBuffer16BitAccess.x86,
                               layout::PhysicalDeviceVulkan11Features_uniformAndStorageBuffer16BitAccess.x86,
                               layout::PhysicalDeviceVulkan11Features_storagePushConstant16.x86,
                               layout::PhysicalDeviceVulkan11Features_multiview.x86};
    for (u32 offset = layout::PhysicalDeviceVulkan11Features_storageBuffer16BitAccess.x86;
         offset < layout::PhysicalDeviceVulkan11Features_size.x86; offset += 4) {
        EXPECT_EQ(read_u32(v11 + offset), v11_on.contains(offset) ? 1u : 0u) << "1.1 offset " << offset;
    }
    for (u32 offset = layout::PhysicalDeviceVulkan12Features_samplerMirrorClampToEdge.x86;
         offset < layout::PhysicalDeviceVulkan12Features_size.x86; offset += 4) {
        namespace f = layout;
        const std::set<u32> v12_on{
            f::PhysicalDeviceVulkan12Features_samplerMirrorClampToEdge.x86,
            f::PhysicalDeviceVulkan12Features_drawIndirectCount.x86,
            f::PhysicalDeviceVulkan12Features_storageBuffer8BitAccess.x86,
            f::PhysicalDeviceVulkan12Features_uniformAndStorageBuffer8BitAccess.x86,
            f::PhysicalDeviceVulkan12Features_storagePushConstant8.x86, f::PhysicalDeviceVulkan12Features_shaderFloat16.x86,
            f::PhysicalDeviceVulkan12Features_shaderInt8.x86, f::PhysicalDeviceVulkan12Features_scalarBlockLayout.x86,
            f::PhysicalDeviceVulkan12Features_uniformBufferStandardLayout.x86,
            f::PhysicalDeviceVulkan12Features_imagelessFramebuffer.x86,
            f::PhysicalDeviceVulkan12Features_separateDepthStencilLayouts.x86,
            f::PhysicalDeviceVulkan12Features_hostQueryReset.x86, f::PhysicalDeviceVulkan12Features_timelineSemaphore.x86,
            f::PhysicalDeviceVulkan12Features_bufferDeviceAddress.x86,
            f::PhysicalDeviceVulkan12Features_shaderOutputViewportIndex.x86,
            f::PhysicalDeviceVulkan12Features_shaderOutputLayer.x86};
        const bool on = v12_on.contains(offset);
        EXPECT_EQ(read_u32(v12 + offset), on ? 1u : 0u) << "1.2 offset " << offset;
    }
    EXPECT_EQ(read_u32(unknown + 8), 0xCCCCCCCCu);

    // A common request: robustBufferAccess plus the standard-layout structure.
    constexpr u32 info = STRUCT_ADDR + 0x600;
    constexpr u32 standard = STRUCT_ADDR + 0x700;
    constexpr u32 enabled = STRUCT_ADDR;
    const auto create = [&](u32 next, u32 robust, u32 second_member) {
        (void)memory_.write_bytes(info, zero.data(), 0x80);
        (void)memory_.write_bytes(enabled, zero.data(), layout::PhysicalDeviceFeatures_size.x86);
        (void)memory_.write_u32(enabled, robust);
        (void)memory_.write_u32(enabled + 4, second_member);
        (void)memory_.write_u32(info + layout::DeviceCreateInfo_pNext.x86, next);
        (void)memory_.write_u32(info + layout::DeviceCreateInfo_pEnabledFeatures.x86, enabled);
        set_args({physical, info, 0, OUT_ADDR});
        auto m = make_marshaler();
        mgr_.impl_vkCreateDevice(m);
        return static_cast<i32>(return_value());
    };
    (void)memory_.write_bytes(standard, zero.data(), 0x20);
    (void)memory_.write_u32(standard, layout::UniformBufferStandardLayoutFeatures_type);
    (void)memory_.write_u32(standard + layout::PhysicalDeviceUniformBufferStandardLayoutFeatures_uniformBufferStandardLayout.x86, 1);
    EXPECT_EQ(create(standard, 1, 0), VK_SUCCESS);
    // fullDrawIndexUint32 (member 1) is supported; logicOp is not.
    EXPECT_EQ(create(standard, 1, 1), VK_SUCCESS);
    (void)memory_.write_u32(enabled + layout::PhysicalDeviceFeatures_logicOp.x86, 1);
    {
        (void)memory_.write_bytes(info, zero.data(), 0x80);
        (void)memory_.write_u32(info + layout::DeviceCreateInfo_pEnabledFeatures.x86, enabled);
        set_args({physical, info, 0, OUT_ADDR});
        (void)memory_.write_u32(OUT_ADDR, 0);
        auto m = make_marshaler();
        mgr_.impl_vkCreateDevice(m);
        EXPECT_EQ(return_value(), layout::feature_not_present);
        EXPECT_EQ(read_u32(OUT_ADDR), 0u);
    }
    // VUID-VkDeviceCreateInfo-pNext-02830: the 1.2 aggregate excludes the
    // structure it promotes.
    (void)memory_.write_bytes(v12, zero.data(), layout::PhysicalDeviceVulkan12Features_size.x86);
    (void)memory_.write_u32(v12, layout::Vulkan12Features_type);
    (void)memory_.write_u32(standard + layout::PhysicalDeviceUniformBufferStandardLayoutFeatures_pNext.x86, v12);
    EXPECT_EQ(static_cast<u32>(create(standard, 0, 0)), layout::validation_failed);
}

namespace {

/// The lowest QoS among this process's threads of that name.
qos_class_t host_thread_qos(const char* name) {
    thread_act_array_t threads = nullptr;
    mach_msg_type_number_t count = 0;
    if (task_threads(mach_task_self(), &threads, &count) != KERN_SUCCESS) return QOS_CLASS_UNSPECIFIED;
    qos_class_t lowest = QOS_CLASS_UNSPECIFIED;
    for (mach_msg_type_number_t i = 0; i < count; ++i) {
        char own[64] = {};
        if (const pthread_t thread = pthread_from_mach_thread_np(threads[i]);
            thread != nullptr && pthread_getname_np(thread, own, sizeof(own)) == 0 && std::strcmp(own, name) == 0) {
            qos_class_t qos = QOS_CLASS_UNSPECIFIED;
            int relative = 0;
            (void)pthread_get_qos_class_np(thread, &qos, &relative);
            lowest = lowest == QOS_CLASS_UNSPECIFIED ? qos : std::min(lowest, qos);
        }
        mach_port_deallocate(mach_task_self(), threads[i]);
    }
    vm_deallocate(mach_task_self(), reinterpret_cast<vm_address_t>(threads), count * sizeof(*threads));
    return lowest;
}
struct ImageSpec {
    u32 type, format, width, height, depth, mips, layers, samples, usage, flags;
};
} // namespace

TEST_F(VulkanManagerTest, ImagesOfEveryShapeAndFormatClassCreateBindAliasAndView) {
    namespace l = vulkan_instance_layout;
    ASSERT_TRUE(create_device());
    const auto make = [&](const ImageSpec& spec, i32* result = nullptr) -> u64 {
        std::vector<u8> info(l::ImageCreateInfo_initialLayout.x86 + 4, 0);
        (void)memory_.write_bytes(STRUCT_ADDR, info.data(), info.size());
        const auto put = [&](l::Offset at, u32 value) { (void)memory_.write_u32(STRUCT_ADDR + at.x86, value); };
        put(l::ImageCreateInfo_sType, l::ImageCreateInfo_type);
        put(l::ImageCreateInfo_flags, spec.flags);
        put(l::ImageCreateInfo_imageType, spec.type);
        put(l::ImageCreateInfo_format, spec.format);
        (void)memory_.write_u32(STRUCT_ADDR + l::ImageCreateInfo_extent.x86 + l::Extent3D_width.x86, spec.width);
        (void)memory_.write_u32(STRUCT_ADDR + l::ImageCreateInfo_extent.x86 + l::Extent3D_height.x86, spec.height);
        (void)memory_.write_u32(STRUCT_ADDR + l::ImageCreateInfo_extent.x86 + l::Extent3D_depth.x86, spec.depth);
        put(l::ImageCreateInfo_mipLevels, spec.mips);
        put(l::ImageCreateInfo_arrayLayers, spec.layers);
        put(l::ImageCreateInfo_samples, spec.samples);
        put(l::ImageCreateInfo_tiling, l::tiling_optimal);
        put(l::ImageCreateInfo_usage, spec.usage);
        set_args({static_cast<u32>(device_handle_), STRUCT_ADDR, 0, OUT_ADDR});
        auto m = make_marshaler();
        mgr_.impl_vkCreateImage(m);
        if (result) *result = static_cast<i32>(return_value());
        return return_value() == VK_SUCCESS ? memory_.read_u64(OUT_ADDR).value() : 0;
    };
    const auto view = [&](u64 image, u32 type, u32 format, u32 aspect, u32 base_layer, u32 layers) -> u64 {
        constexpr auto address = STRUCT_ADDR + 0x200;
        std::vector<u8> info(80, 0);
        (void)memory_.write_bytes(address, info.data(), info.size());
        (void)memory_.write_u32(address + l::ImageViewCreateInfo_sType.x86, l::ImageViewCreateInfo_type);
        (void)memory_.write_u64(address + l::ImageViewCreateInfo_image.x86, image);
        (void)memory_.write_u32(address + l::ImageViewCreateInfo_viewType.x86, type);
        (void)memory_.write_u32(address + l::ImageViewCreateInfo_format.x86, format);
        const auto range = address + l::ImageViewCreateInfo_subresourceRange.x86;
        (void)memory_.write_u32(range + l::ImageSubresourceRange_aspectMask.x86, aspect);
        (void)memory_.write_u32(range + l::ImageSubresourceRange_levelCount.x86, l::remaining_mips);
        (void)memory_.write_u32(range + l::ImageSubresourceRange_baseArrayLayer.x86, base_layer);
        (void)memory_.write_u32(range + l::ImageSubresourceRange_layerCount.x86, layers);
        set_args({static_cast<u32>(device_handle_), address, 0, OUT_ADDR});
        auto m = make_marshaler();
        mgr_.impl_vkCreateImageView(m);
        return return_value() == VK_SUCCESS ? memory_.read_u64(OUT_ADDR).value() : 0;
    };
    const u32 sampled = l::image_sampled | l::image_transfer_dst;
    const auto device_memory = allocate_memory(64ull << 20, 0, 0);
    ASSERT_NE(device_memory, 0u);
    struct Case { ImageSpec spec; u32 view_type; u32 aspect; u32 layers; };
    const Case cases[] = {
        {{l::image_type_1d, l::vkformat_r16g16b16a16_sfloat, 256, 1, 1, 9, 4, 1, sampled, 0}, l::image_view_type_1d_array, l::aspect_color, l::remaining_layers},
        {{l::image_type_3d, l::vkformat_r8g8b8a8_unorm, 32, 32, 32, 6, 1, 1, sampled, 0}, l::image_view_type_3d, l::aspect_color, 1},
        {{l::image_type_2d, l::vkformat_bc7_unorm_block, 64, 64, 1, 7, 12, 1, sampled, l::image_cube_compatible}, l::image_view_type_cube_array, l::aspect_color, 12},
        {{l::image_type_2d, l::vkformat_r8g8b8a8_unorm, 64, 64, 1, 1, 1, 4, l::image_color_attachment, 0}, l::image_view_type_2d, l::aspect_color, 1},
        {{l::image_type_2d, l::vkformat_d24_unorm_s8_uint, 64, 64, 1, 1, 1, 1, l::image_depth_attachment | l::image_sampled, 0}, l::image_view_type_2d, l::aspect_depth, 1},
        {{l::image_type_2d, l::vkformat_d32_sfloat_s8_uint, 64, 64, 1, 1, 2, 1, l::image_depth_attachment, 0}, l::image_view_type_2d_array, l::aspect_depth | l::aspect_stencil, 2},
        {{l::image_type_2d, 177 /* ASTC_10x8_UNORM */, 50, 40, 1, 1, 1, 1, sampled, 0}, l::image_view_type_2d, l::aspect_color, 1},
        {{l::image_type_2d, 23 /* R8G8B8_UNORM */, 16, 16, 1, 1, 1, 1, sampled | l::image_color_attachment, 0}, l::image_view_type_2d, l::aspect_color, 1},
    };
    const auto host_memory = allocate_memory(64ull << 20);
    ASSERT_NE(host_memory, 0u);
    u64 offset = 0, host_offset = 0;
    for (const auto& c : cases) {
        i32 result = 0;
        const u64 image = make(c.spec, &result);
        ASSERT_NE(image, 0u) << "format " << c.spec.format << " result " << result;
        set_args({static_cast<u32>(device_handle_), static_cast<u32>(image), static_cast<u32>(image >> 32), OUT_ADDR + 0x40});
        auto r = make_marshaler();
        mgr_.impl_vkGetImageMemoryRequirements(r);
        const u64 size = memory_.read_u64(OUT_ADDR + 0x40).value();
        const u64 align = memory_.read_u64(OUT_ADDR + 0x48).value();
        EXPECT_EQ(read_u32(OUT_ADDR + 0x50), 3u) << "optimal images live in type 0 or HOST_VISIBLE type 1";
        ASSERT_GT(size, 0u);
        ASSERT_GT(align, 0u);
        offset = (offset + align - 1) / align * align;
        ASSERT_TRUE(bind_image(image, device_memory, offset)) << "format " << c.spec.format;
        EXPECT_NE(view(image, c.view_type, c.spec.format, c.aspect, 0, c.layers), 0u) << "format " << c.spec.format;
        offset += size;
        const u64 hosted = make(c.spec);
        ASSERT_NE(hosted, 0u);
        host_offset = (host_offset + align - 1) / align * align;
        ASSERT_TRUE(bind_image(hosted, host_memory, host_offset)) << "host-visible format " << c.spec.format;
        EXPECT_NE(view(hosted, c.view_type, c.spec.format, c.aspect, 0, c.layers), 0u)
            << "host-visible format " << c.spec.format;
        host_offset += size;
    }

    // Aliasing: a second image bound over the same bytes is legal.
    const ImageSpec target{l::image_type_2d, l::vkformat_r8g8b8a8_unorm, 64, 64, 1, 1, 1, 1, sampled, l::image_alias};
    const u64 first = make(target), second = make(target);
    ASSERT_TRUE(first && second);
    EXPECT_TRUE(bind_image(first, device_memory, 0));
    EXPECT_TRUE(bind_image(second, device_memory, 0));

    // Valid-usage refusals.
    i32 result = 0;
    EXPECT_EQ(make({l::image_type_2d, l::vkformat_r8g8b8a8_unorm, 64, 32, 1, 1, 6, 1, sampled, l::image_cube_compatible}), 0u)
        << "cube-compatible images are square";
    EXPECT_EQ(make({l::image_type_2d, l::vkformat_r8g8b8a8_unorm, 64, 64, 1, 2, 1, 4, l::image_color_attachment, 0}), 0u)
        << "multisampled images have one level";
    EXPECT_EQ(make({l::image_type_3d, l::vkformat_d32_sfloat, 8, 8, 8, 1, 1, 1, l::image_depth_attachment, 0}, &result), 0u);
    EXPECT_EQ(result, VK_ERROR_FORMAT_NOT_SUPPORTED) << "no 3D depth images";
    EXPECT_EQ(make({l::image_type_2d, 119 /* R64G64B64A64_UINT */, 8, 8, 1, 1, 1, 1, l::image_transfer_dst, 0}, &result), 0u);
    EXPECT_EQ(result, VK_ERROR_FORMAT_NOT_SUPPORTED);
    const u64 plain = make({l::image_type_2d, l::vkformat_r8g8b8a8_unorm, 64, 64, 1, 1, 6, 1, sampled, 0});
    ASSERT_NE(plain, 0u);
    ASSERT_TRUE(bind_image(plain, allocate_memory(1ull << 20, 0, 0), 0));
    EXPECT_EQ(view(plain, l::image_view_type_cube, l::vkformat_r8g8b8a8_unorm, l::aspect_color, 0, 6), 0u)
        << "cube views need a cube-compatible image";
    EXPECT_EQ(view(plain, l::image_view_type_2d, l::vkformat_r8g8b8a8_srgb, l::aspect_color, 0, 1), 0u)
        << "another format needs MUTABLE_FORMAT";
    EXPECT_EQ(view(plain, l::image_view_type_2d, l::vkformat_r8g8b8a8_unorm, l::aspect_depth, 0, 1), 0u)
        << "a colour image has no depth aspect";
    EXPECT_NE(view(plain, l::image_view_type_2d_array, l::vkformat_r8g8b8a8_unorm, l::aspect_color, 2, 3), 0u);
    EXPECT_EQ(view(plain, l::image_view_type_2d_array, l::vkformat_r8g8b8a8_unorm, l::aspect_color, 5, 3), 0u)
        << "layers past the image";
}

TEST_F(VulkanManagerTest, FormatPropertiesComeFromTheCoreFormatTable) {
    namespace l = vulkan_instance_layout;
    const auto physical = physical_device();
    const auto query = [&](u32 format) {
        set_args({physical, format, STRUCT_ADDR});
        auto m = make_marshaler();
        mgr_.impl_vkGetPhysicalDeviceFormatProperties(m);
        return std::array<u32, 3>{read_u32(STRUCT_ADDR + l::FormatProperties_linearTilingFeatures.x86),
                                  read_u32(STRUCT_ADDR + l::FormatProperties_optimalTilingFeatures.x86),
                                  read_u32(STRUCT_ADDR + l::FormatProperties_bufferFeatures.x86)};
    };
    const auto rgba8 = query(l::vkformat_r8g8b8a8_unorm);
    EXPECT_TRUE(rgba8[1] & l::ff_storage);
    EXPECT_TRUE(rgba8[1] & l::ff_blend);
    EXPECT_TRUE(rgba8[2] & l::ff_vertex);
    // Desktop GPUs commonly expose STORAGE and COLOR on linear R8 (gpuinfo
    // ~77% / ~82%); Metal buffer-backed textures accept ShaderWrite and
    // RenderTarget.
    EXPECT_TRUE(rgba8[0] & l::ff_storage);
    EXPECT_TRUE(rgba8[0] & l::ff_color);
    const auto r8 = query(l::vkformat_r8_unorm);
    constexpr u32 linear_r8_features = l::ff_storage | l::ff_color;
    EXPECT_EQ(r8[0] & linear_r8_features, linear_r8_features);
    const auto srgb = query(l::vkformat_r8g8b8a8_srgb);
    EXPECT_FALSE(srgb[0] & l::ff_storage);
    EXPECT_FALSE(srgb[1] & l::ff_storage);
    const auto r32ui = query(l::vkformat_r32_uint);
    EXPECT_FALSE(r32ui[1] & (l::ff_linear | l::ff_blend));
    const auto d24 = query(l::vkformat_d24_unorm_s8_uint);
    EXPECT_TRUE(d24[1] & l::ff_depth);
    const auto bc1 = query(l::vkformat_bc1_rgb_unorm_block);
    EXPECT_EQ(bc1[1] & (l::ff_color | l::ff_storage), 0u);
    EXPECT_TRUE(bc1[1] & l::ff_sampled);
    const auto rgb32f = query(l::vkformat_r32g32b32_sfloat);
    EXPECT_TRUE(rgb32f[1] & l::ff_sampled);
    EXPECT_TRUE(rgb32f[2] & l::ff_vertex);
    const auto rgba64 = query(121 /* R64G64B64A64_SFLOAT */);
    EXPECT_EQ(rgba64[1], 0u);
    // Every core format answers (1..184); unknown values report nothing.
    for (u32 format = 1; format <= 184; ++format) (void)query(format);
    const auto unknown = query(1000);
    EXPECT_EQ(unknown[0] | unknown[1] | unknown[2], 0u);
}

TEST_F(VulkanManagerTest, EveryExportPopsTheStdcallBytesTheSdkDeclares) {
    // The i686 decoration _vkName@N of each SDK prototype is the contract.
    const auto exports = create_vulkan_thunks(mgr_);
    for (const auto& entry : exports.entries) {
        std::string name = entry.name;
        if (entry.internal) {
            // A layer chain's terminator pops what its command pops; the
            // loader's other internal entries (vk_layer.h callbacks) are not
            // SDK commands.
            if (!name.starts_with(VulkanManager::kTerminatorPrefix)) continue;
            name.erase(0, VulkanManager::kTerminatorPrefix.size());
            if (name == "vk_layerGetPhysicalDeviceProcAddr") continue;
        }
        const auto expected = vulkan_commands::stdcall_bytes(name);
        ASSERT_NE(expected, 0u) << entry.name << " is not a Vulkan command";
        EXPECT_EQ(entry.stdcall_bytes, expected) << entry.name;
    }
}

TEST_F(VulkanManagerTest, SamplersAcceptEveryValidStateAndRefuseInvalidOnes) {
    namespace l = vulkan_instance_layout;
    ASSERT_TRUE(create_device());
    struct Sampler {
        u32 mag{l::filter_linear}, min{l::filter_linear}, mip{l::mipmap_linear};
        u32 u{l::address_repeat}, v{l::address_repeat}, w{l::address_repeat};
        float bias{0}, anisotropy{1};
        u32 anisotropy_enable{0}, compare_enable{0}, compare{0};
        float min_lod{0}, max_lod{1000};
        u32 border{l::border_float_transparent_black}, unnormalized{0};
        u32 next{0};
    };
    const auto create = [&](const Sampler& s) -> u64 {
        std::vector<u8> info(l::SamplerCreateInfo_unnormalizedCoordinates.x86 + 4, 0);
        (void)memory_.write_bytes(STRUCT_ADDR, info.data(), info.size());
        const auto put = [&](l::Offset at, u32 value) { (void)memory_.write_u32(STRUCT_ADDR + at.x86, value); };
        const auto putf = [&](l::Offset at, float value) { u32 bits; std::memcpy(&bits, &value, 4); put(at, bits); };
        put(l::SamplerCreateInfo_sType, l::SamplerCreateInfo_type);
        put(l::SamplerCreateInfo_pNext, s.next);
        put(l::SamplerCreateInfo_magFilter, s.mag);
        put(l::SamplerCreateInfo_minFilter, s.min);
        put(l::SamplerCreateInfo_mipmapMode, s.mip);
        put(l::SamplerCreateInfo_addressModeU, s.u);
        put(l::SamplerCreateInfo_addressModeV, s.v);
        put(l::SamplerCreateInfo_addressModeW, s.w);
        putf(l::SamplerCreateInfo_mipLodBias, s.bias);
        put(l::SamplerCreateInfo_anisotropyEnable, s.anisotropy_enable);
        putf(l::SamplerCreateInfo_maxAnisotropy, s.anisotropy);
        put(l::SamplerCreateInfo_compareEnable, s.compare_enable);
        put(l::SamplerCreateInfo_compareOp, s.compare);
        putf(l::SamplerCreateInfo_minLod, s.min_lod);
        putf(l::SamplerCreateInfo_maxLod, s.max_lod);
        put(l::SamplerCreateInfo_borderColor, s.border);
        put(l::SamplerCreateInfo_unnormalizedCoordinates, s.unnormalized);
        set_args({static_cast<u32>(device_handle_), STRUCT_ADDR, 0, OUT_ADDR});
        auto m = make_marshaler();
        mgr_.impl_vkCreateSampler(m);
        return return_value() == VK_SUCCESS ? memory_.read_u64(OUT_ADDR).value() : 0;
    };
    EXPECT_NE(create({}), 0u);
    Sampler border;
    border.u = border.v = border.w = l::address_clamp_to_border;
    for (u32 color = l::border_float_transparent_black; color <= l::border_int_opaque_white; ++color) {
        border.border = color;
        EXPECT_NE(create(border), 0u) << "border colour " << color;
    }
    Sampler mirror_once;
    mirror_once.u = l::address_mirror_clamp_to_edge;
    EXPECT_NE(create(mirror_once), 0u);
    Sampler aniso;
    aniso.anisotropy_enable = 1;
    aniso.anisotropy = 16;
    EXPECT_NE(create(aniso), 0u);
    aniso.anisotropy = 17;
    EXPECT_EQ(create(aniso), 0u) << "past maxSamplerAnisotropy";
    Sampler shadow;
    shadow.compare_enable = 1;
    shadow.compare = l::compare_always;
    EXPECT_NE(create(shadow), 0u);
    Sampler texel;
    texel.mag = texel.min = l::filter_nearest;
    texel.mip = l::mipmap_nearest;
    texel.u = texel.v = l::address_clamp_to_edge;
    texel.max_lod = 0;
    texel.unnormalized = 1;
    EXPECT_NE(create(texel), 0u);
    texel.u = l::address_repeat;
    EXPECT_EQ(create(texel), 0u) << "unnormalized coordinates clamp";
    texel.u = l::address_clamp_to_edge;
    texel.max_lod = 1;
    EXPECT_EQ(create(texel), 0u) << "unnormalized coordinates sample level 0";
    Sampler inverted;
    inverted.min_lod = 2;
    inverted.max_lod = 1;
    EXPECT_EQ(create(inverted), 0u);
    Sampler bad;
    bad.u = 99;
    EXPECT_EQ(create(bad), 0u);
    // VkSamplerReductionModeCreateInfo: the weighted average only.
    constexpr u32 chain = STRUCT_ADDR + 0x200;
    (void)memory_.write_u32(chain + l::SamplerReductionModeCreateInfo_sType.x86, l::SamplerReductionModeCreateInfo_type);
    (void)memory_.write_u32(chain + l::SamplerReductionModeCreateInfo_pNext.x86, 0);
    (void)memory_.write_u32(chain + l::SamplerReductionModeCreateInfo_reductionMode.x86, l::reduction_weighted_average);
    Sampler reduced;
    reduced.next = chain;
    EXPECT_NE(create(reduced), 0u);
    (void)memory_.write_u32(chain + l::SamplerReductionModeCreateInfo_reductionMode.x86, 1 /* MIN */);
    EXPECT_EQ(create(reduced), 0u) << "samplerFilterMinmax is not reported";
}

TEST_F(VulkanManagerTest, ComputeReadsUniformTexelAndDynamicStorageDescriptorsThroughSetTables) {
    namespace l = vulkan_instance_layout;
    if (!::vitreo::graphics::MetalDevice::instance().available()) GTEST_SKIP() << "no Metal device";
    ASSERT_TRUE(create_device());
    ::vitreo::graphics::glsl_compiler_init();
    ::vitreo::graphics::GlslCompileOptions gopts{};
    gopts.vulkan_semantics = true;
    std::vector<u32> spirv;
    ASSERT_TRUE(::vitreo::graphics::compile_glsl_to_spirv(R"(
#version 450
layout(local_size_x = 1) in;
layout(std140, set = 0, binding = 0) uniform Params { uint value; } params;
layout(set = 0, binding = 3) uniform usamplerBuffer texels;
layout(std430, set = 0, binding = 5) buffer Out { uint words[]; } results;
void main() {
    results.words[0] = params.value;
    results.words[1] = texelFetch(texels, 2).r;
    results.words[2] = uint(results.words.length());
}
)", ::vitreo::graphics::ShaderStage::Compute, gopts, spirv));
    auto m = make_marshaler();
    const auto call = [&](std::vector<u32> args, auto method) {
        set_args(std::move(args));
        (mgr_.*method)(m);
        return return_value();
    };
    const auto u32s = [](u64 h) { return std::pair<u32, u32>{static_cast<u32>(h), static_cast<u32>(h >> 32)}; };
    // Shader module.
    constexpr GuestAddr code = STRUCT_ADDR + 0x2000;
    ASSERT_TRUE(memory_.write_bytes(code, reinterpret_cast<const Byte*>(spirv.data()), spirv.size() * 4).is_ok());
    constexpr GuestAddr module_info = STRUCT_ADDR;
    std::vector<u8> zero(0x200, 0);
    (void)memory_.write_bytes(module_info, zero.data(), zero.size());
    (void)memory_.write_u32(module_info + l::ShaderModuleCreateInfo_sType.x86, l::ShaderModuleCreateInfo_type);
    (void)memory_.write_u32(module_info + l::ShaderModuleCreateInfo_codeSize.x86, static_cast<u32>(spirv.size() * 4));
    (void)memory_.write_u32(module_info + l::ShaderModuleCreateInfo_pCode.x86, code);
    ASSERT_EQ(call({static_cast<u32>(device_handle_), module_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateShaderModule), VK_SUCCESS);
    const u64 module = memory_.read_u64(OUT_ADDR).value();
    // Set layout: b0 UBO, b3 uniform texel buffer, b5 dynamic SSBO.
    constexpr GuestAddr bindings = STRUCT_ADDR + 0x300;
    constexpr GuestAddr set_info = STRUCT_ADDR + 0x200;
    (void)memory_.write_bytes(set_info, zero.data(), zero.size());
    const struct { u32 binding, type; } entries[] = {
        {0, l::descriptor_uniform_buffer}, {3, l::descriptor_uniform_texel_buffer},
        {5, l::descriptor_storage_buffer_dynamic}};
    for (u32 i = 0; i < 3; ++i) {
        const GuestAddr at = bindings + i * l::DescriptorSetLayoutBinding_size.x86;
        (void)memory_.write_u32(at + l::DescriptorSetLayoutBinding_binding.x86, entries[i].binding);
        (void)memory_.write_u32(at + l::DescriptorSetLayoutBinding_descriptorType.x86, entries[i].type);
        (void)memory_.write_u32(at + l::DescriptorSetLayoutBinding_descriptorCount.x86, 1);
        (void)memory_.write_u32(at + l::DescriptorSetLayoutBinding_stageFlags.x86, l::shader_stage_compute);
        (void)memory_.write_u32(at + l::DescriptorSetLayoutBinding_pImmutableSamplers.x86, 0);
    }
    (void)memory_.write_u32(set_info + l::DescriptorSetLayoutCreateInfo_sType.x86, l::DescriptorSetLayoutCreateInfo_type);
    (void)memory_.write_u32(set_info + l::DescriptorSetLayoutCreateInfo_bindingCount.x86, 3);
    (void)memory_.write_u32(set_info + l::DescriptorSetLayoutCreateInfo_pBindings.x86, bindings);
    ASSERT_EQ(call({static_cast<u32>(device_handle_), set_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateDescriptorSetLayout), VK_SUCCESS);
    const u64 set_layout = memory_.read_u64(OUT_ADDR).value();
    // Pipeline layout and compute pipeline.
    constexpr GuestAddr layouts = STRUCT_ADDR + 0x400;
    (void)memory_.write_u64(layouts, set_layout);
    constexpr GuestAddr layout_info = STRUCT_ADDR + 0x440;
    (void)memory_.write_bytes(layout_info, zero.data(), 0x40);
    (void)memory_.write_u32(layout_info, l::PipelineLayoutCreateInfo_type);
    (void)memory_.write_u32(layout_info + l::PipelineLayoutCreateInfo_setLayoutCount.x86, 1);
    (void)memory_.write_u32(layout_info + l::PipelineLayoutCreateInfo_pSetLayouts.x86, layouts);
    ASSERT_EQ(call({static_cast<u32>(device_handle_), layout_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreatePipelineLayout), VK_SUCCESS);
    const u64 pipeline_layout = memory_.read_u64(OUT_ADDR).value();
    constexpr GuestAddr pipeline_info = STRUCT_ADDR + 0x500;
    constexpr GuestAddr entry = STRUCT_ADDR + 0x5F0;
    (void)memory_.write_bytes(pipeline_info, zero.data(), 0x100);
    (void)memory_.write_bytes(entry, reinterpret_cast<const Byte*>("main"), 5);
    const auto stage = pipeline_info + l::ComputePipelineCreateInfo_stage.x86;
    (void)memory_.write_u32(pipeline_info, l::ComputePipelineCreateInfo_type);
    (void)memory_.write_u64(pipeline_info + l::ComputePipelineCreateInfo_layout.x86, pipeline_layout);
    (void)memory_.write_u32(stage, l::PipelineShaderStageCreateInfo_type);
    (void)memory_.write_u32(stage + l::PipelineShaderStageCreateInfo_stage.x86, l::shader_stage_compute);
    (void)memory_.write_u64(stage + l::PipelineShaderStageCreateInfo_module.x86, module);
    (void)memory_.write_u32(stage + l::PipelineShaderStageCreateInfo_pName.x86, entry);
    ASSERT_EQ(call({static_cast<u32>(device_handle_), 0, 0, 1, pipeline_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateComputePipelines), VK_SUCCESS);
    const u64 pipeline = memory_.read_u64(OUT_ADDR).value();
    // Buffers in one mapped allocation: UBO @0, texels @256, SSBO @512 (size 512).
    const u64 memory = allocate_memory(4096);
    const GuestAddr mapped = map_memory(memory, 0, 4096);
    ASSERT_NE(mapped, 0u);
    const u64 ubo = create_buffer(256, l::buffer_uniform_usage);
    const u64 texel_buffer = create_buffer(256, l::buffer_uniform_texel_usage);
    const u64 ssbo = create_buffer(512, l::buffer_storage_usage);
    ASSERT_TRUE(ubo && texel_buffer && ssbo);
    ASSERT_TRUE(bind_buffer(ubo, memory, 0));
    ASSERT_TRUE(bind_buffer(texel_buffer, memory, 256));
    ASSERT_TRUE(bind_buffer(ssbo, memory, 512));
    (void)memory_.write_u32(mapped, 0xC0FFEE);
    for (u32 i = 0; i < 8; ++i) (void)memory_.write_u32(mapped + 256 + i * 4, 100 + i);
    // R32_UINT view of the texel buffer.
    constexpr GuestAddr view_info = STRUCT_ADDR + 0x600;
    (void)memory_.write_bytes(view_info, zero.data(), 0x40);
    (void)memory_.write_u32(view_info + l::BufferViewCreateInfo_sType.x86, l::BufferViewCreateInfo_type);
    (void)memory_.write_u64(view_info + l::BufferViewCreateInfo_buffer.x86, texel_buffer);
    (void)memory_.write_u32(view_info + l::BufferViewCreateInfo_format.x86, l::vkformat_r32_uint);
    (void)memory_.write_u64(view_info + l::BufferViewCreateInfo_offset.x86, 0);
    (void)memory_.write_u64(view_info + l::BufferViewCreateInfo_range.x86, ~0ull);
    ASSERT_EQ(call({static_cast<u32>(device_handle_), view_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateBufferView), VK_SUCCESS);
    const u64 buffer_view = memory_.read_u64(OUT_ADDR).value();
    // Pool and set.
    constexpr GuestAddr sizes = STRUCT_ADDR + 0x680;
    const u32 pool_types[] = {l::descriptor_uniform_buffer, l::descriptor_uniform_texel_buffer, l::descriptor_storage_buffer_dynamic};
    for (u32 i = 0; i < 3; ++i) {
        (void)memory_.write_u32(sizes + i * 8, pool_types[i]);
        (void)memory_.write_u32(sizes + i * 8 + 4, 1);
    }
    constexpr GuestAddr pool_info = STRUCT_ADDR + 0x6C0;
    (void)memory_.write_bytes(pool_info, zero.data(), 0x20);
    (void)memory_.write_u32(pool_info + l::DescriptorPoolCreateInfo_sType.x86, l::DescriptorPoolCreateInfo_type);
    (void)memory_.write_u32(pool_info + l::DescriptorPoolCreateInfo_maxSets.x86, 1);
    (void)memory_.write_u32(pool_info + l::DescriptorPoolCreateInfo_poolSizeCount.x86, 3);
    (void)memory_.write_u32(pool_info + l::DescriptorPoolCreateInfo_pPoolSizes.x86, sizes);
    ASSERT_EQ(call({static_cast<u32>(device_handle_), pool_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateDescriptorPool), VK_SUCCESS);
    const u64 pool = memory_.read_u64(OUT_ADDR).value();
    constexpr GuestAddr alloc_info = STRUCT_ADDR + 0x700;
    (void)memory_.write_bytes(alloc_info, zero.data(), 0x20);
    (void)memory_.write_u32(alloc_info + l::DescriptorSetAllocateInfo_sType.x86, l::DescriptorSetAllocateInfo_type);
    (void)memory_.write_u64(alloc_info + l::DescriptorSetAllocateInfo_descriptorPool.x86, pool);
    (void)memory_.write_u32(alloc_info + l::DescriptorSetAllocateInfo_descriptorSetCount.x86, 1);
    (void)memory_.write_u32(alloc_info + l::DescriptorSetAllocateInfo_pSetLayouts.x86, layouts);
    ASSERT_EQ(call({static_cast<u32>(device_handle_), alloc_info, OUT_ADDR}, &VulkanManager::impl_vkAllocateDescriptorSets), VK_SUCCESS);
    const u64 set = memory_.read_u64(OUT_ADDR).value();
    // Writes: UBO whole, texel view, SSBO range 256 (64 words) at offset 0.
    constexpr GuestAddr writes = STRUCT_ADDR + 0x800;
    constexpr GuestAddr infos = STRUCT_ADDR + 0x900;
    constexpr auto ws = l::WriteDescriptorSet_size.x86;
    (void)memory_.write_bytes(writes, zero.data(), 0x100);
    (void)memory_.write_u64(infos + 0, ubo);
    (void)memory_.write_u64(infos + 8, 0);
    (void)memory_.write_u64(infos + 16, ~0ull);
    (void)memory_.write_u64(infos + 24, ssbo);
    (void)memory_.write_u64(infos + 32, 0);
    (void)memory_.write_u64(infos + 40, 256);
    (void)memory_.write_u64(infos + 48, buffer_view);
    const struct { u32 binding, type, info_member; GuestAddr info; } w[] = {
        {0, l::descriptor_uniform_buffer, l::WriteDescriptorSet_pBufferInfo.x86, infos},
        {3, l::descriptor_uniform_texel_buffer, l::WriteDescriptorSet_pTexelBufferView.x86, infos + 48},
        {5, l::descriptor_storage_buffer_dynamic, l::WriteDescriptorSet_pBufferInfo.x86, infos + 24}};
    for (u32 i = 0; i < 3; ++i) {
        const GuestAddr at = writes + i * ws;
        (void)memory_.write_u32(at + l::WriteDescriptorSet_sType.x86, l::WriteDescriptorSet_type);
        (void)memory_.write_u64(at + l::WriteDescriptorSet_dstSet.x86, set);
        (void)memory_.write_u32(at + l::WriteDescriptorSet_dstBinding.x86, w[i].binding);
        (void)memory_.write_u32(at + l::WriteDescriptorSet_descriptorCount.x86, 1);
        (void)memory_.write_u32(at + l::WriteDescriptorSet_descriptorType.x86, w[i].type);
        (void)memory_.write_u32(at + w[i].info_member, w[i].info);
    }
    (void)call({static_cast<u32>(device_handle_), 3, writes, 0, 0}, &VulkanManager::impl_vkUpdateDescriptorSets);
    // Record: bind pipeline, bind the set with dynamic offset 256, dispatch.
    const u32 command = static_cast<u32>(allocate_command_buffer(create_command_pool()));
    ASSERT_NE(command, 0u);
    constexpr GuestAddr begin_info = STRUCT_ADDR + 0xA00;
    (void)memory_.write_bytes(begin_info, zero.data(), 0x20);
    (void)memory_.write_u32(begin_info, l::CommandBufferBeginInfo_type);
    ASSERT_EQ(call({command, begin_info}, &VulkanManager::impl_vkBeginCommandBuffer), VK_SUCCESS);
    const auto [pl, ph] = u32s(pipeline);
    (void)call({command, l::bind_compute, pl, ph}, &VulkanManager::impl_vkCmdBindPipeline);
    constexpr GuestAddr set_list = STRUCT_ADDR + 0xA40;
    constexpr GuestAddr offsets = STRUCT_ADDR + 0xA50;
    (void)memory_.write_u64(set_list, set);
    (void)memory_.write_u32(offsets, 256);
    const auto [ll, lh] = u32s(pipeline_layout);
    (void)call({command, l::bind_compute, ll, lh, 0, 1, set_list, 1, offsets}, &VulkanManager::impl_vkCmdBindDescriptorSets);
    (void)call({command, 1, 1, 1}, &VulkanManager::impl_vkCmdDispatch);
    ASSERT_EQ(call({command}, &VulkanManager::impl_vkEndCommandBuffer), VK_SUCCESS);
    ASSERT_EQ(call({static_cast<u32>(device_handle_), 0, 0, OUT_ADDR}, &VulkanManager::impl_vkGetDeviceQueue), VK_SUCCESS);
    const u32 queue = read_u32(OUT_ADDR);
    constexpr GuestAddr commands = STRUCT_ADDR + 0xA60;
    constexpr GuestAddr submit = STRUCT_ADDR + 0xA80;
    (void)memory_.write_u32(commands, command);
    (void)memory_.write_bytes(submit, zero.data(), 0x40);
    (void)memory_.write_u32(submit, l::SubmitInfo_type);
    (void)memory_.write_u32(submit + l::SubmitInfo_commandBufferCount.x86, 1);
    (void)memory_.write_u32(submit + l::SubmitInfo_pCommandBuffers.x86, commands);
    ASSERT_EQ(call({queue, 1, submit, 0, 0}, &VulkanManager::impl_vkQueueSubmit), VK_SUCCESS);
    ASSERT_EQ(call({queue}, &VulkanManager::impl_vkQueueWaitIdle), VK_SUCCESS);
    // The dynamic offset moved the SSBO window to 512 + 256.
    EXPECT_EQ(read_u32(mapped + 768), 0xC0FFEEu);
    EXPECT_EQ(read_u32(mapped + 772), 102u);
    EXPECT_EQ(read_u32(mapped + 776), 64u) << "OpArrayLength is the bound range in words";
    EXPECT_EQ(read_u32(mapped + 512), 0u) << "nothing at the undynamic offset";
}

// A freed descriptor set's buffer-size heap goes to the next allocation
// (vkFreeDescriptorSets and vkResetDescriptorPool both free sets): a new
// MTLBuffer for every set was 14% of UE's RHI thread, and releasing them at
// command-buffer reset another 10%.
TEST_F(VulkanManagerTest, FreedDescriptorSetsLendTheirSizeHeapsToTheNextAllocation) {
    namespace l = vulkan_instance_layout;
    if (!::vitreo::graphics::MetalDevice::instance().available()) GTEST_SKIP() << "no Metal device";
    ASSERT_TRUE(create_device());
    auto m = make_marshaler();
    const auto call = [&](std::vector<u32> args, auto method) {
        set_args(std::move(args));
        (mgr_.*method)(m);
        return return_value();
    };
    std::vector<u8> zero(0x200, 0);
    // Layout: one storage buffer (its size lives in the set's size heap).
    constexpr GuestAddr bindings = STRUCT_ADDR + 0x300;
    constexpr GuestAddr set_info = STRUCT_ADDR + 0x200;
    (void)memory_.write_bytes(set_info, zero.data(), zero.size());
    (void)memory_.write_bytes(bindings, zero.data(), 0x40);
    (void)memory_.write_u32(bindings + l::DescriptorSetLayoutBinding_descriptorType.x86, l::descriptor_storage_buffer);
    (void)memory_.write_u32(bindings + l::DescriptorSetLayoutBinding_descriptorCount.x86, 1);
    (void)memory_.write_u32(bindings + l::DescriptorSetLayoutBinding_stageFlags.x86, l::shader_stage_compute);
    (void)memory_.write_u32(set_info + l::DescriptorSetLayoutCreateInfo_sType.x86, l::DescriptorSetLayoutCreateInfo_type);
    (void)memory_.write_u32(set_info + l::DescriptorSetLayoutCreateInfo_bindingCount.x86, 1);
    (void)memory_.write_u32(set_info + l::DescriptorSetLayoutCreateInfo_pBindings.x86, bindings);
    ASSERT_EQ(call({static_cast<u32>(device_handle_), set_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateDescriptorSetLayout), VK_SUCCESS);
    constexpr GuestAddr layouts = STRUCT_ADDR + 0x400;
    (void)memory_.write_u64(layouts, memory_.read_u64(OUT_ADDR).value());
    // Pool: FREE_DESCRIPTOR_SET, room for two sets.
    constexpr GuestAddr sizes = STRUCT_ADDR + 0x680;
    (void)memory_.write_u32(sizes, l::descriptor_storage_buffer);
    (void)memory_.write_u32(sizes + 4, 2);
    constexpr GuestAddr pool_info = STRUCT_ADDR + 0x6C0;
    (void)memory_.write_bytes(pool_info, zero.data(), 0x20);
    (void)memory_.write_u32(pool_info + l::DescriptorPoolCreateInfo_sType.x86, l::DescriptorPoolCreateInfo_type);
    (void)memory_.write_u32(pool_info + l::DescriptorPoolCreateInfo_flags.x86, l::descriptor_pool_free_set);
    (void)memory_.write_u32(pool_info + l::DescriptorPoolCreateInfo_maxSets.x86, 2);
    (void)memory_.write_u32(pool_info + l::DescriptorPoolCreateInfo_poolSizeCount.x86, 1);
    (void)memory_.write_u32(pool_info + l::DescriptorPoolCreateInfo_pPoolSizes.x86, sizes);
    ASSERT_EQ(call({static_cast<u32>(device_handle_), pool_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateDescriptorPool), VK_SUCCESS);
    const u64 pool = memory_.read_u64(OUT_ADDR).value();
    const u32 pool_lo = static_cast<u32>(pool), pool_hi = static_cast<u32>(pool >> 32);
    constexpr GuestAddr alloc_info = STRUCT_ADDR + 0x700;
    (void)memory_.write_bytes(alloc_info, zero.data(), 0x20);
    (void)memory_.write_u32(alloc_info + l::DescriptorSetAllocateInfo_sType.x86, l::DescriptorSetAllocateInfo_type);
    (void)memory_.write_u64(alloc_info + l::DescriptorSetAllocateInfo_descriptorPool.x86, pool);
    (void)memory_.write_u32(alloc_info + l::DescriptorSetAllocateInfo_descriptorSetCount.x86, 1);
    (void)memory_.write_u32(alloc_info + l::DescriptorSetAllocateInfo_pSetLayouts.x86, layouts);
    const auto allocate = [&]() -> u64 {
        if (call({static_cast<u32>(device_handle_), alloc_info, OUT_ADDR}, &VulkanManager::impl_vkAllocateDescriptorSets) != VK_SUCCESS) return 0;
        return memory_.read_u64(OUT_ADDR).value();
    };
    constexpr GuestAddr free_list = STRUCT_ADDR + 0x780;

    const u64 first = allocate();
    ASSERT_NE(first, 0u);
    const void* first_heap = mgr_.descriptor_size_heap_for_test(first);
    ASSERT_NE(first_heap, nullptr);
    (void)memory_.write_u64(free_list, first);
    ASSERT_EQ(call({static_cast<u32>(device_handle_), pool_lo, pool_hi, 1, free_list}, &VulkanManager::impl_vkFreeDescriptorSets), VK_SUCCESS);
    EXPECT_EQ(mgr_.descriptor_size_heap_for_test(first), nullptr) << "the freed set is gone";
    const u64 second = allocate();
    ASSERT_NE(second, 0u);
    EXPECT_EQ(mgr_.descriptor_size_heap_for_test(second), first_heap) << "vkFreeDescriptorSets lent its heap";

    ASSERT_EQ(call({static_cast<u32>(device_handle_), pool_lo, pool_hi, 0}, &VulkanManager::impl_vkResetDescriptorPool), VK_SUCCESS);
    const u64 third = allocate();
    ASSERT_NE(third, 0u);
    EXPECT_EQ(mgr_.descriptor_size_heap_for_test(third), first_heap) << "vkResetDescriptorPool lent it again";
    const u64 fourth = allocate();
    ASSERT_NE(fourth, 0u);
    EXPECT_NE(mgr_.descriptor_size_heap_for_test(fourth), first_heap) << "a live set's heap is never lent";
}

// An app that resets its pools every frame gets the pool's sets back, whole
// but empty: a reused set holds nothing of its last use, only sets of the
// same layout are reused, and the pool never holds more than maxSets.
TEST_F(VulkanManagerTest, ResetPoolReusesItsSetsEmptied) {
    namespace l = vulkan_instance_layout;
    if (!::vitreo::graphics::MetalDevice::instance().available()) GTEST_SKIP() << "no Metal device";
    ASSERT_TRUE(create_device());
    auto m = make_marshaler();
    const auto call = [&](std::vector<u32> args, auto method) {
        set_args(std::move(args));
        (mgr_.*method)(m);
        return return_value();
    };
    std::vector<u8> zero(0x200, 0);
    // Layout: one storage buffer (its size lives in the set's size heap).
    constexpr GuestAddr bindings = STRUCT_ADDR + 0x300;
    constexpr GuestAddr set_info = STRUCT_ADDR + 0x200;
    (void)memory_.write_bytes(set_info, zero.data(), zero.size());
    (void)memory_.write_bytes(bindings, zero.data(), 0x40);
    (void)memory_.write_u32(bindings + l::DescriptorSetLayoutBinding_descriptorType.x86, l::descriptor_storage_buffer);
    (void)memory_.write_u32(bindings + l::DescriptorSetLayoutBinding_descriptorCount.x86, 1);
    (void)memory_.write_u32(bindings + l::DescriptorSetLayoutBinding_stageFlags.x86, l::shader_stage_compute);
    (void)memory_.write_u32(set_info + l::DescriptorSetLayoutCreateInfo_sType.x86, l::DescriptorSetLayoutCreateInfo_type);
    (void)memory_.write_u32(set_info + l::DescriptorSetLayoutCreateInfo_bindingCount.x86, 1);
    (void)memory_.write_u32(set_info + l::DescriptorSetLayoutCreateInfo_pBindings.x86, bindings);
    ASSERT_EQ(call({static_cast<u32>(device_handle_), set_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateDescriptorSetLayout), VK_SUCCESS);
    constexpr GuestAddr layouts = STRUCT_ADDR + 0x400;
    (void)memory_.write_u64(layouts, memory_.read_u64(OUT_ADDR).value());
    // Pool: FREE_DESCRIPTOR_SET, room for two sets.
    constexpr GuestAddr sizes = STRUCT_ADDR + 0x680;
    (void)memory_.write_u32(sizes, l::descriptor_storage_buffer);
    (void)memory_.write_u32(sizes + 4, 2);
    constexpr GuestAddr pool_info = STRUCT_ADDR + 0x6C0;
    (void)memory_.write_bytes(pool_info, zero.data(), 0x20);
    (void)memory_.write_u32(pool_info + l::DescriptorPoolCreateInfo_sType.x86, l::DescriptorPoolCreateInfo_type);
    (void)memory_.write_u32(pool_info + l::DescriptorPoolCreateInfo_flags.x86, l::descriptor_pool_free_set);
    (void)memory_.write_u32(pool_info + l::DescriptorPoolCreateInfo_maxSets.x86, 2);
    (void)memory_.write_u32(pool_info + l::DescriptorPoolCreateInfo_poolSizeCount.x86, 1);
    (void)memory_.write_u32(pool_info + l::DescriptorPoolCreateInfo_pPoolSizes.x86, sizes);
    ASSERT_EQ(call({static_cast<u32>(device_handle_), pool_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateDescriptorPool), VK_SUCCESS);
    const u64 pool = memory_.read_u64(OUT_ADDR).value();
    const u32 pool_lo = static_cast<u32>(pool), pool_hi = static_cast<u32>(pool >> 32);
    constexpr GuestAddr alloc_info = STRUCT_ADDR + 0x700;
    (void)memory_.write_bytes(alloc_info, zero.data(), 0x20);
    (void)memory_.write_u32(alloc_info + l::DescriptorSetAllocateInfo_sType.x86, l::DescriptorSetAllocateInfo_type);
    (void)memory_.write_u64(alloc_info + l::DescriptorSetAllocateInfo_descriptorPool.x86, pool);
    (void)memory_.write_u32(alloc_info + l::DescriptorSetAllocateInfo_descriptorSetCount.x86, 1);
    (void)memory_.write_u32(alloc_info + l::DescriptorSetAllocateInfo_pSetLayouts.x86, layouts);
    const auto allocate = [&]() -> u64 {
        if (call({static_cast<u32>(device_handle_), alloc_info, OUT_ADDR}, &VulkanManager::impl_vkAllocateDescriptorSets) != VK_SUCCESS) return 0;
        return memory_.read_u64(OUT_ADDR).value();
    };
    const auto reset = [&] {
        return call({static_cast<u32>(device_handle_), pool_lo, pool_hi, 0}, &VulkanManager::impl_vkResetDescriptorPool);
    };
    // A storage buffer to write into a set.
    constexpr GuestAddr buffer_info = STRUCT_ADDR + 0x7A0;
    (void)memory_.write_bytes(buffer_info, zero.data(), 0x40);
    (void)memory_.write_u32(buffer_info, 12)  /* VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO */;
    (void)memory_.write_u64(buffer_info + 16, 256);
    (void)memory_.write_u32(buffer_info + 24, l::buffer_storage_usage);
    ASSERT_EQ(call({static_cast<u32>(device_handle_), buffer_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateBuffer), VK_SUCCESS);
    const u64 buffer = memory_.read_u64(OUT_ADDR).value();
    constexpr GuestAddr memory_info = STRUCT_ADDR + 0x7E0;
    (void)memory_.write_bytes(memory_info, zero.data(), 0x20);
    (void)memory_.write_u32(memory_info + l::MemoryAllocateInfo_sType.x86, l::MemoryAllocateInfo_type);
    (void)memory_.write_u64(memory_info + l::MemoryAllocateInfo_allocationSize.x86, 65536);
    ASSERT_EQ(call({static_cast<u32>(device_handle_), memory_info, 0, OUT_ADDR}, &VulkanManager::impl_vkAllocateMemory), VK_SUCCESS);
    const u64 backing = memory_.read_u64(OUT_ADDR).value();
    ASSERT_EQ(call({static_cast<u32>(device_handle_), static_cast<u32>(buffer), static_cast<u32>(buffer >> 32),
                    static_cast<u32>(backing), static_cast<u32>(backing >> 32), 0, 0}, &VulkanManager::impl_vkBindBufferMemory), VK_SUCCESS);
    constexpr GuestAddr range = STRUCT_ADDR + 0x820;
    (void)memory_.write_bytes(range, zero.data(), 0x20);
    (void)memory_.write_u64(range + l::DescriptorBufferInfo_buffer.x86, buffer);
    (void)memory_.write_u64(range + l::DescriptorBufferInfo_range.x86, 128);
    constexpr GuestAddr write = STRUCT_ADDR + 0x860;
    const auto fill = [&](u64 set) {
        (void)memory_.write_bytes(write, zero.data(), 0x40);
        (void)memory_.write_u32(write + l::WriteDescriptorSet_sType.x86, l::WriteDescriptorSet_type);
        (void)memory_.write_u64(write + l::WriteDescriptorSet_dstSet.x86, set);
        (void)memory_.write_u32(write + l::WriteDescriptorSet_descriptorCount.x86, 1);
        (void)memory_.write_u32(write + l::WriteDescriptorSet_descriptorType.x86, l::descriptor_storage_buffer);
        (void)memory_.write_u32(write + l::WriteDescriptorSet_pBufferInfo.x86, range);
        set_args({static_cast<u32>(device_handle_), 1, write, 0, 0});
        mgr_.impl_vkUpdateDescriptorSets(m);
    };
    const auto slot = [&](u64 set, unsigned index) {
        u64 word = ~u64{0};
        const void *owned = nullptr, *storage = nullptr;
        EXPECT_TRUE(mgr_.descriptor_table_for_test(set)->slot_contents(index, word, owned, storage));
        return std::pair{word, owned};
    };

    const u64 first = allocate();
    ASSERT_NE(first, 0u);
    const auto* table = mgr_.descriptor_table_for_test(first);
    fill(first);
    EXPECT_NE(slot(first, 0).first, 0u);
    EXPECT_EQ(static_cast<const u32*>(mgr_.descriptor_size_heap_for_test(first))[0], 128u);
    const auto size_slot = slot(first, 1);
    ASSERT_EQ(reset(), VK_SUCCESS);
    EXPECT_EQ(mgr_.descriptor_table_for_test(first), nullptr) << "the old handle is dead";

    const u64 second = allocate();
    ASSERT_NE(second, 0u);
    EXPECT_NE(second, first);
    ASSERT_EQ(mgr_.descriptor_table_for_test(second), table) << "the pool's set was not reused";
    EXPECT_EQ(slot(second, 0), (std::pair<u64, const void*>{0, nullptr})) << "the last use's buffer is still there";
    EXPECT_EQ(static_cast<const u32*>(mgr_.descriptor_size_heap_for_test(second))[0], 0u);
    EXPECT_EQ(slot(second, 1), size_slot) << "the set lost its size array";
    fill(second);
    EXPECT_NE(slot(second, 0).first, 0u);
    const u64 third = allocate();
    ASSERT_NE(third, 0u);
    EXPECT_EQ(allocate(), 0u) << "maxSets";
    const auto* third_table = mgr_.descriptor_table_for_test(third);
    ASSERT_EQ(reset(), VK_SUCCESS);

    // Another layout of the same size shares the spare sets, emptied.
    (void)memory_.write_u32(bindings + l::DescriptorSetLayoutBinding_binding.x86, 3);
    ASSERT_EQ(call({static_cast<u32>(device_handle_), set_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateDescriptorSetLayout), VK_SUCCESS);
    const u64 first_layout = memory_.read_u64(layouts).value();
    (void)memory_.write_u64(layouts, memory_.read_u64(OUT_ADDR).value());
    const u64 other = allocate();
    ASSERT_NE(other, 0u);
    EXPECT_TRUE(mgr_.descriptor_table_for_test(other) == table || mgr_.descriptor_table_for_test(other) == third_table)
        << "a set of the same shape was not reused";
    EXPECT_EQ(slot(other, 0).first, 0u);
    fill(other);
    EXPECT_EQ(slot(other, 0).first, 0u) << "binding 0 is not in this layout";
    (void)memory_.write_u64(layouts, first_layout);
    ASSERT_NE(allocate(), 0u);
    EXPECT_EQ(allocate(), 0u);

    // A larger layout does not fit them: it gets a table of its own size,
    // whose last slot holds its size array.
    ASSERT_EQ(reset(), VK_SUCCESS);
    (void)memory_.write_u32(bindings + l::DescriptorSetLayoutBinding_binding.x86, 0);
    (void)memory_.write_u32(bindings + l::DescriptorSetLayoutBinding_descriptorCount.x86, 2);
    ASSERT_EQ(call({static_cast<u32>(device_handle_), set_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateDescriptorSetLayout), VK_SUCCESS);
    (void)memory_.write_u64(layouts, memory_.read_u64(OUT_ADDR).value());
    const u64 larger = allocate();
    ASSERT_NE(larger, 0u);
    EXPECT_NE(slot(larger, 2).first, 0u);
    fill(larger);
    EXPECT_NE(slot(larger, 0).first, 0u);
    EXPECT_EQ(slot(larger, 1).first, 0u);

    // Another pool takes what this one freed, the last freed first.
    const auto* const larger_table = mgr_.descriptor_table_for_test(larger);
    fill(larger);
    ASSERT_EQ(call({static_cast<u32>(device_handle_), pool_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateDescriptorPool), VK_SUCCESS);
    const u64 other_pool = memory_.read_u64(OUT_ADDR).value();
    ASSERT_EQ(reset(), VK_SUCCESS);
    (void)memory_.write_u64(alloc_info + l::DescriptorSetAllocateInfo_descriptorPool.x86, other_pool);
    const u64 taken = allocate();
    ASSERT_NE(taken, 0u);
    EXPECT_EQ(mgr_.descriptor_table_for_test(taken), larger_table);
    EXPECT_EQ(slot(taken, 0).first, 0u) << "the last use's buffer is still there";
    // It is the other pool's now: it outlives the first and goes with its own.
    set_args({static_cast<u32>(device_handle_), pool_lo, pool_hi, 0});
    mgr_.impl_vkDestroyDescriptorPool(m);
    EXPECT_EQ(mgr_.descriptor_table_for_test(taken), larger_table);
    set_args({static_cast<u32>(device_handle_), static_cast<u32>(other_pool), static_cast<u32>(other_pool >> 32), 0});
    mgr_.impl_vkDestroyDescriptorPool(m);
    EXPECT_EQ(mgr_.descriptor_table_for_test(taken), nullptr);
}

// Spec "Descriptor Set Binding": a dispatch uses the dynamic offsets given to
// vkCmdBindDescriptorSets when it was recorded, whenever the command buffer is
// submitted. The offsets of a recorded dispatch lived in a pooled constant
// buffer released when recording returned; once its generation completed the
// slot went to later dispatches, and a command buffer submitted after that read
// their offsets instead (Satisfactory's light-grid shader read its loop count
// from the wrong uniform record and hung the GPU).
TEST_F(VulkanManagerTest, RecordedDispatchKeepsItsDynamicOffsetsUntilSubmitted) {
    namespace l = vulkan_instance_layout;
    if (!::vitreo::graphics::MetalDevice::instance().available()) GTEST_SKIP() << "no Metal device";
    ASSERT_TRUE(create_device());
    ::vitreo::graphics::glsl_compiler_init();
    ::vitreo::graphics::GlslCompileOptions gopts{};
    gopts.vulkan_semantics = true;
    std::vector<u32> spirv;
    ASSERT_TRUE(::vitreo::graphics::compile_glsl_to_spirv(R"(
#version 450
layout(local_size_x = 1) in;
layout(std140, set = 0, binding = 0) uniform Params { uint value; uint slot; } params;
layout(std430, set = 0, binding = 1) buffer Out { uint words[]; } results;
void main() { results.words[params.slot] = params.value; }
)", ::vitreo::graphics::ShaderStage::Compute, gopts, spirv));
    auto m = make_marshaler();
    const auto call = [&](std::vector<u32> args, auto method) {
        set_args(std::move(args));
        (mgr_.*method)(m);
        return return_value();
    };
    const auto u32s = [](u64 h) { return std::pair<u32, u32>{static_cast<u32>(h), static_cast<u32>(h >> 32)}; };
    std::vector<u8> zero(0x200, 0);
    constexpr GuestAddr code = STRUCT_ADDR + 0x2000;
    ASSERT_TRUE(memory_.write_bytes(code, reinterpret_cast<const Byte*>(spirv.data()), spirv.size() * 4).is_ok());
    constexpr GuestAddr module_info = STRUCT_ADDR;
    (void)memory_.write_bytes(module_info, zero.data(), zero.size());
    (void)memory_.write_u32(module_info + l::ShaderModuleCreateInfo_sType.x86, l::ShaderModuleCreateInfo_type);
    (void)memory_.write_u32(module_info + l::ShaderModuleCreateInfo_codeSize.x86, static_cast<u32>(spirv.size() * 4));
    (void)memory_.write_u32(module_info + l::ShaderModuleCreateInfo_pCode.x86, code);
    ASSERT_EQ(call({static_cast<u32>(device_handle_), module_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateShaderModule), VK_SUCCESS);
    const u64 module = memory_.read_u64(OUT_ADDR).value();
    // Set layout: b0 dynamic UBO, b1 SSBO.
    constexpr GuestAddr bindings = STRUCT_ADDR + 0x300;
    constexpr GuestAddr set_info = STRUCT_ADDR + 0x200;
    (void)memory_.write_bytes(set_info, zero.data(), zero.size());
    const u32 types[] = {l::descriptor_uniform_buffer_dynamic, l::descriptor_storage_buffer};
    for (u32 i = 0; i < 2; ++i) {
        const GuestAddr at = bindings + i * l::DescriptorSetLayoutBinding_size.x86;
        (void)memory_.write_u32(at + l::DescriptorSetLayoutBinding_binding.x86, i);
        (void)memory_.write_u32(at + l::DescriptorSetLayoutBinding_descriptorType.x86, types[i]);
        (void)memory_.write_u32(at + l::DescriptorSetLayoutBinding_descriptorCount.x86, 1);
        (void)memory_.write_u32(at + l::DescriptorSetLayoutBinding_stageFlags.x86, l::shader_stage_compute);
        (void)memory_.write_u32(at + l::DescriptorSetLayoutBinding_pImmutableSamplers.x86, 0);
    }
    (void)memory_.write_u32(set_info + l::DescriptorSetLayoutCreateInfo_sType.x86, l::DescriptorSetLayoutCreateInfo_type);
    (void)memory_.write_u32(set_info + l::DescriptorSetLayoutCreateInfo_bindingCount.x86, 2);
    (void)memory_.write_u32(set_info + l::DescriptorSetLayoutCreateInfo_pBindings.x86, bindings);
    ASSERT_EQ(call({static_cast<u32>(device_handle_), set_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateDescriptorSetLayout), VK_SUCCESS);
    const u64 set_layout = memory_.read_u64(OUT_ADDR).value();
    constexpr GuestAddr layouts = STRUCT_ADDR + 0x400;
    (void)memory_.write_u64(layouts, set_layout);
    constexpr GuestAddr layout_info = STRUCT_ADDR + 0x440;
    (void)memory_.write_bytes(layout_info, zero.data(), 0x40);
    (void)memory_.write_u32(layout_info, l::PipelineLayoutCreateInfo_type);
    (void)memory_.write_u32(layout_info + l::PipelineLayoutCreateInfo_setLayoutCount.x86, 1);
    (void)memory_.write_u32(layout_info + l::PipelineLayoutCreateInfo_pSetLayouts.x86, layouts);
    ASSERT_EQ(call({static_cast<u32>(device_handle_), layout_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreatePipelineLayout), VK_SUCCESS);
    const u64 pipeline_layout = memory_.read_u64(OUT_ADDR).value();
    constexpr GuestAddr pipeline_info = STRUCT_ADDR + 0x500;
    constexpr GuestAddr entry = STRUCT_ADDR + 0x5F0;
    (void)memory_.write_bytes(pipeline_info, zero.data(), 0x100);
    (void)memory_.write_bytes(entry, reinterpret_cast<const Byte*>("main"), 5);
    const auto stage = pipeline_info + l::ComputePipelineCreateInfo_stage.x86;
    (void)memory_.write_u32(pipeline_info, l::ComputePipelineCreateInfo_type);
    (void)memory_.write_u64(pipeline_info + l::ComputePipelineCreateInfo_layout.x86, pipeline_layout);
    (void)memory_.write_u32(stage, l::PipelineShaderStageCreateInfo_type);
    (void)memory_.write_u32(stage + l::PipelineShaderStageCreateInfo_stage.x86, l::shader_stage_compute);
    (void)memory_.write_u64(stage + l::PipelineShaderStageCreateInfo_module.x86, module);
    (void)memory_.write_u32(stage + l::PipelineShaderStageCreateInfo_pName.x86, entry);
    ASSERT_EQ(call({static_cast<u32>(device_handle_), 0, 0, 1, pipeline_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateComputePipelines), VK_SUCCESS);
    const u64 pipeline = memory_.read_u64(OUT_ADDR).value();
    // UBO records at 0 {0xAAAA, slot 1} and 256 {0xBBBB, slot 0}; SSBO at 512.
    const u64 memory = allocate_memory(4096);
    const GuestAddr mapped = map_memory(memory, 0, 4096);
    ASSERT_NE(mapped, 0u);
    const u64 ubo = create_buffer(512, l::buffer_uniform_usage);
    const u64 ssbo = create_buffer(256, l::buffer_storage_usage);
    ASSERT_TRUE(ubo && ssbo);
    ASSERT_TRUE(bind_buffer(ubo, memory, 0));
    ASSERT_TRUE(bind_buffer(ssbo, memory, 512));
    (void)memory_.write_u32(mapped + 0, 0xAAAA);
    (void)memory_.write_u32(mapped + 4, 1);
    (void)memory_.write_u32(mapped + 256, 0xBBBB);
    (void)memory_.write_u32(mapped + 260, 0);
    constexpr GuestAddr sizes = STRUCT_ADDR + 0x680;
    for (u32 i = 0; i < 2; ++i) {
        (void)memory_.write_u32(sizes + i * 8, types[i]);
        (void)memory_.write_u32(sizes + i * 8 + 4, 1);
    }
    constexpr GuestAddr pool_info = STRUCT_ADDR + 0x6C0;
    (void)memory_.write_bytes(pool_info, zero.data(), 0x20);
    (void)memory_.write_u32(pool_info + l::DescriptorPoolCreateInfo_sType.x86, l::DescriptorPoolCreateInfo_type);
    (void)memory_.write_u32(pool_info + l::DescriptorPoolCreateInfo_maxSets.x86, 1);
    (void)memory_.write_u32(pool_info + l::DescriptorPoolCreateInfo_poolSizeCount.x86, 2);
    (void)memory_.write_u32(pool_info + l::DescriptorPoolCreateInfo_pPoolSizes.x86, sizes);
    ASSERT_EQ(call({static_cast<u32>(device_handle_), pool_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateDescriptorPool), VK_SUCCESS);
    const u64 pool = memory_.read_u64(OUT_ADDR).value();
    constexpr GuestAddr alloc_info = STRUCT_ADDR + 0x700;
    (void)memory_.write_bytes(alloc_info, zero.data(), 0x20);
    (void)memory_.write_u32(alloc_info + l::DescriptorSetAllocateInfo_sType.x86, l::DescriptorSetAllocateInfo_type);
    (void)memory_.write_u64(alloc_info + l::DescriptorSetAllocateInfo_descriptorPool.x86, pool);
    (void)memory_.write_u32(alloc_info + l::DescriptorSetAllocateInfo_descriptorSetCount.x86, 1);
    (void)memory_.write_u32(alloc_info + l::DescriptorSetAllocateInfo_pSetLayouts.x86, layouts);
    ASSERT_EQ(call({static_cast<u32>(device_handle_), alloc_info, OUT_ADDR}, &VulkanManager::impl_vkAllocateDescriptorSets), VK_SUCCESS);
    const u64 set = memory_.read_u64(OUT_ADDR).value();
    // UBO window 8 bytes at 0 (moved by the dynamic offset), SSBO whole.
    constexpr GuestAddr writes = STRUCT_ADDR + 0x800;
    constexpr GuestAddr infos = STRUCT_ADDR + 0x900;
    constexpr auto ws = l::WriteDescriptorSet_size.x86;
    (void)memory_.write_bytes(writes, zero.data(), 0x100);
    (void)memory_.write_u64(infos + 0, ubo);
    (void)memory_.write_u64(infos + 8, 0);
    (void)memory_.write_u64(infos + 16, 8);
    (void)memory_.write_u64(infos + 24, ssbo);
    (void)memory_.write_u64(infos + 32, 0);
    (void)memory_.write_u64(infos + 40, ~0ull);
    for (u32 i = 0; i < 2; ++i) {
        const GuestAddr at = writes + i * ws;
        (void)memory_.write_u32(at + l::WriteDescriptorSet_sType.x86, l::WriteDescriptorSet_type);
        (void)memory_.write_u64(at + l::WriteDescriptorSet_dstSet.x86, set);
        (void)memory_.write_u32(at + l::WriteDescriptorSet_dstBinding.x86, i);
        (void)memory_.write_u32(at + l::WriteDescriptorSet_descriptorCount.x86, 1);
        (void)memory_.write_u32(at + l::WriteDescriptorSet_descriptorType.x86, types[i]);
        (void)memory_.write_u32(at + l::WriteDescriptorSet_pBufferInfo.x86, infos + i * 24);
    }
    (void)call({static_cast<u32>(device_handle_), 2, writes, 0, 0}, &VulkanManager::impl_vkUpdateDescriptorSets);

    const u64 command_pool = create_command_pool();
    ASSERT_EQ(call({static_cast<u32>(device_handle_), 0, 0, OUT_ADDR}, &VulkanManager::impl_vkGetDeviceQueue), VK_SUCCESS);
    const u32 queue = read_u32(OUT_ADDR);
    constexpr GuestAddr begin_info = STRUCT_ADDR + 0xA00;
    (void)memory_.write_bytes(begin_info, zero.data(), 0x20);
    (void)memory_.write_u32(begin_info, l::CommandBufferBeginInfo_type);
    constexpr GuestAddr set_list = STRUCT_ADDR + 0xA40;
    constexpr GuestAddr offsets = STRUCT_ADDR + 0xA50;
    (void)memory_.write_u64(set_list, set);
    const auto [pl, ph] = u32s(pipeline);
    const auto [ll, lh] = u32s(pipeline_layout);
    // A command buffer of `dispatches` dispatches at dynamic offset `offset`.
    const auto record = [&](u32 offset, u32 dispatches) -> u32 {
        const u32 command = static_cast<u32>(allocate_command_buffer(command_pool));
        if (!command || call({command, begin_info}, &VulkanManager::impl_vkBeginCommandBuffer) != VK_SUCCESS) return 0;
        (void)call({command, l::bind_compute, pl, ph}, &VulkanManager::impl_vkCmdBindPipeline);
        (void)memory_.write_u32(offsets, offset);
        (void)call({command, l::bind_compute, ll, lh, 0, 1, set_list, 1, offsets}, &VulkanManager::impl_vkCmdBindDescriptorSets);
        for (u32 i = 0; i < dispatches; ++i) (void)call({command, 1, 1, 1}, &VulkanManager::impl_vkCmdDispatch);
        return call({command}, &VulkanManager::impl_vkEndCommandBuffer) == VK_SUCCESS ? command : 0;
    };
    constexpr GuestAddr commands = STRUCT_ADDR + 0xA60;
    constexpr GuestAddr submit = STRUCT_ADDR + 0xA80;
    const auto run = [&](u32 command) {
        (void)memory_.write_u32(commands, command);
        (void)memory_.write_bytes(submit, zero.data(), 0x40);
        (void)memory_.write_u32(submit, l::SubmitInfo_type);
        (void)memory_.write_u32(submit + l::SubmitInfo_commandBufferCount.x86, 1);
        (void)memory_.write_u32(submit + l::SubmitInfo_pCommandBuffers.x86, commands);
        return call({queue, 1, submit, 0, 0}, &VulkanManager::impl_vkQueueSubmit) == VK_SUCCESS &&
               call({queue}, &VulkanManager::impl_vkQueueWaitIdle) == VK_SUCCESS;
    };
    // Recorded now, submitted last.
    const u32 first = record(256, 1);
    ASSERT_NE(first, 0u);
    // Other work completes in the meantime, and later recordings bind
    // offset 0 for their dispatches.
    for (u32 round = 0; round < 4; ++round) {
        const u32 other = record(0, 1);
        ASSERT_NE(other, 0u);
        ASSERT_TRUE(run(other));
    }
    const u32 later = record(0, 32);
    ASSERT_NE(later, 0u);
    (void)memory_.write_u32(mapped + 512, 0);
    (void)memory_.write_u32(mapped + 516, 0);
    ASSERT_TRUE(run(first));
    EXPECT_EQ(read_u32(mapped + 512), 0xBBBBu) << "the first command buffer's dispatch used its own offset (256)";
    EXPECT_EQ(read_u32(mapped + 516), 0u) << "it did not read offset 0, recorded by later dispatches";
}

// A uniform block whose struct type and variable share one name (HLSL-origin
// SPIR-V names both after the constant buffer). With a dynamic offset, the
// generated MSL cast the buffer through the type name, which the variable
// hides: "must use 'struct' tag to refer to type 'inConstants'", and
// vkCreateComputePipelines failed with VK_ERROR_UNKNOWN.
TEST_F(VulkanManagerTest, ComputePipelineWithADynamicBlockNamedLikeItsTypeBuilds) {
    namespace l = vulkan_instance_layout;
    if (!::vitreo::graphics::MetalDevice::instance().available()) GTEST_SKIP() << "no Metal device";
    ASSERT_TRUE(create_device());
    ::vitreo::graphics::glsl_compiler_init();
    ::vitreo::graphics::GlslCompileOptions gopts{};
    gopts.vulkan_semantics = true;
    std::vector<u32> spirv;
    ASSERT_TRUE(::vitreo::graphics::compile_glsl_to_spirv(R"(
#version 450
layout(local_size_x = 1) in;
layout(std140, set = 0, binding = 0) uniform inConstantX { uint value; } inConstants;
layout(std430, set = 0, binding = 1) buffer Out { uint words[]; } results;
void main() { results.words[0] = inConstants.value; }
)", ::vitreo::graphics::ShaderStage::Compute, gopts, spirv));
    // Give the block type the variable's name (same length, so OpName's word
    // count is unchanged).
    {
        auto* bytes = reinterpret_cast<char*>(spirv.data());
        const std::string_view all(bytes, spirv.size() * 4);
        const auto at = all.find("inConstantX");
        ASSERT_NE(at, std::string_view::npos);
        bytes[at + 10] = 's';
    }
    auto m = make_marshaler();
    const auto call = [&](std::vector<u32> args, auto method) {
        set_args(std::move(args));
        (mgr_.*method)(m);
        return return_value();
    };
    constexpr GuestAddr code = STRUCT_ADDR + 0x2000;
    ASSERT_TRUE(memory_.write_bytes(code, reinterpret_cast<const Byte*>(spirv.data()), spirv.size() * 4).is_ok());
    std::vector<u8> zero(0x200, 0);
    constexpr GuestAddr module_info = STRUCT_ADDR;
    (void)memory_.write_bytes(module_info, zero.data(), zero.size());
    (void)memory_.write_u32(module_info + l::ShaderModuleCreateInfo_sType.x86, l::ShaderModuleCreateInfo_type);
    (void)memory_.write_u32(module_info + l::ShaderModuleCreateInfo_codeSize.x86, static_cast<u32>(spirv.size() * 4));
    (void)memory_.write_u32(module_info + l::ShaderModuleCreateInfo_pCode.x86, code);
    ASSERT_EQ(call({static_cast<u32>(device_handle_), module_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateShaderModule), VK_SUCCESS);
    const u64 module = memory_.read_u64(OUT_ADDR).value();
    constexpr GuestAddr bindings = STRUCT_ADDR + 0x300;
    constexpr GuestAddr set_info = STRUCT_ADDR + 0x200;
    (void)memory_.write_bytes(set_info, zero.data(), zero.size());
    const struct { u32 binding, type; } entries[] = {
        {0, l::descriptor_uniform_buffer_dynamic}, {1, l::descriptor_storage_buffer}};
    for (u32 i = 0; i < 2; ++i) {
        const GuestAddr at = bindings + i * l::DescriptorSetLayoutBinding_size.x86;
        (void)memory_.write_u32(at + l::DescriptorSetLayoutBinding_binding.x86, entries[i].binding);
        (void)memory_.write_u32(at + l::DescriptorSetLayoutBinding_descriptorType.x86, entries[i].type);
        (void)memory_.write_u32(at + l::DescriptorSetLayoutBinding_descriptorCount.x86, 1);
        (void)memory_.write_u32(at + l::DescriptorSetLayoutBinding_stageFlags.x86, l::shader_stage_compute);
        (void)memory_.write_u32(at + l::DescriptorSetLayoutBinding_pImmutableSamplers.x86, 0);
    }
    (void)memory_.write_u32(set_info + l::DescriptorSetLayoutCreateInfo_sType.x86, l::DescriptorSetLayoutCreateInfo_type);
    (void)memory_.write_u32(set_info + l::DescriptorSetLayoutCreateInfo_bindingCount.x86, 2);
    (void)memory_.write_u32(set_info + l::DescriptorSetLayoutCreateInfo_pBindings.x86, bindings);
    ASSERT_EQ(call({static_cast<u32>(device_handle_), set_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateDescriptorSetLayout), VK_SUCCESS);
    const u64 set_layout = memory_.read_u64(OUT_ADDR).value();
    constexpr GuestAddr layouts = STRUCT_ADDR + 0x400;
    (void)memory_.write_u64(layouts, set_layout);
    constexpr GuestAddr layout_info = STRUCT_ADDR + 0x440;
    (void)memory_.write_bytes(layout_info, zero.data(), 0x40);
    (void)memory_.write_u32(layout_info, l::PipelineLayoutCreateInfo_type);
    (void)memory_.write_u32(layout_info + l::PipelineLayoutCreateInfo_setLayoutCount.x86, 1);
    (void)memory_.write_u32(layout_info + l::PipelineLayoutCreateInfo_pSetLayouts.x86, layouts);
    ASSERT_EQ(call({static_cast<u32>(device_handle_), layout_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreatePipelineLayout), VK_SUCCESS);
    const u64 pipeline_layout = memory_.read_u64(OUT_ADDR).value();
    constexpr GuestAddr pipeline_info = STRUCT_ADDR + 0x500;
    constexpr GuestAddr entry = STRUCT_ADDR + 0x5F0;
    (void)memory_.write_bytes(pipeline_info, zero.data(), 0x100);
    (void)memory_.write_bytes(entry, reinterpret_cast<const Byte*>("main"), 5);
    const auto stage = pipeline_info + l::ComputePipelineCreateInfo_stage.x86;
    (void)memory_.write_u32(pipeline_info, l::ComputePipelineCreateInfo_type);
    (void)memory_.write_u64(pipeline_info + l::ComputePipelineCreateInfo_layout.x86, pipeline_layout);
    (void)memory_.write_u32(stage, l::PipelineShaderStageCreateInfo_type);
    (void)memory_.write_u32(stage + l::PipelineShaderStageCreateInfo_stage.x86, l::shader_stage_compute);
    (void)memory_.write_u64(stage + l::PipelineShaderStageCreateInfo_module.x86, module);
    (void)memory_.write_u32(stage + l::PipelineShaderStageCreateInfo_pName.x86, entry);
    EXPECT_EQ(call({static_cast<u32>(device_handle_), 0, 0, 1, pipeline_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateComputePipelines), VK_SUCCESS);
}

TEST_F(VulkanManagerTest, RenderPassClearsResolvesAcrossSubpassesAndHonoursTheRenderArea) {
    namespace l = vulkan_instance_layout;
    if (!::vitreo::graphics::MetalDevice::instance().available()) GTEST_SKIP() << "no Metal device";
    ASSERT_TRUE(create_device());
    auto m = make_marshaler();
    const auto call = [&](std::vector<u32> args, auto method) {
        set_args(std::move(args));
        (mgr_.*method)(m);
        return return_value();
    };
    const auto lo = [](u64 h) { return static_cast<u32>(h); };
    const auto hi = [](u64 h) { return static_cast<u32>(h >> 32); };
    std::vector<u8> zero(0x400, 0);
    constexpr u32 size = 16;
    const u64 device_memory = allocate_memory(8ull << 20, 0, 0);
    ASSERT_NE(device_memory, 0u);
    u64 cursor = 0;
    const auto image = [&](u32 format, u32 samples, u32 usage) -> u64 {
        std::vector<u8> info(l::ImageCreateInfo_initialLayout.x86 + 4, 0);
        (void)memory_.write_bytes(STRUCT_ADDR, info.data(), info.size());
        const auto put = [&](l::Offset at, u32 v) { (void)memory_.write_u32(STRUCT_ADDR + at.x86, v); };
        put(l::ImageCreateInfo_sType, l::ImageCreateInfo_type);
        put(l::ImageCreateInfo_imageType, l::image_type_2d);
        put(l::ImageCreateInfo_format, format);
        (void)memory_.write_u32(STRUCT_ADDR + l::ImageCreateInfo_extent.x86 + l::Extent3D_width.x86, size);
        (void)memory_.write_u32(STRUCT_ADDR + l::ImageCreateInfo_extent.x86 + l::Extent3D_height.x86, size);
        (void)memory_.write_u32(STRUCT_ADDR + l::ImageCreateInfo_extent.x86 + l::Extent3D_depth.x86, 1);
        put(l::ImageCreateInfo_mipLevels, 1);
        put(l::ImageCreateInfo_arrayLayers, 1);
        put(l::ImageCreateInfo_samples, samples);
        put(l::ImageCreateInfo_tiling, l::tiling_optimal);
        put(l::ImageCreateInfo_usage, usage);
        if (call({static_cast<u32>(device_handle_), STRUCT_ADDR, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateImage) != VK_SUCCESS) return 0;
        const u64 handle = memory_.read_u64(OUT_ADDR).value();
        (void)call({static_cast<u32>(device_handle_), lo(handle), hi(handle), OUT_ADDR + 0x40}, &VulkanManager::impl_vkGetImageMemoryRequirements);
        const u64 bytes = memory_.read_u64(OUT_ADDR + 0x40).value();
        const u64 align = memory_.read_u64(OUT_ADDR + 0x48).value();
        cursor = (cursor + align - 1) / align * align;
        if (!bind_image(handle, device_memory, cursor)) return 0;
        cursor += bytes;
        return handle;
    };
    const auto view = [&](u64 img, u32 format, u32 aspect) -> u64 {
        constexpr auto address = STRUCT_ADDR + 0x200;
        (void)memory_.write_bytes(address, zero.data(), 80);
        (void)memory_.write_u32(address + l::ImageViewCreateInfo_sType.x86, l::ImageViewCreateInfo_type);
        (void)memory_.write_u64(address + l::ImageViewCreateInfo_image.x86, img);
        (void)memory_.write_u32(address + l::ImageViewCreateInfo_viewType.x86, l::image_view_type_2d);
        (void)memory_.write_u32(address + l::ImageViewCreateInfo_format.x86, format);
        const auto range = address + l::ImageViewCreateInfo_subresourceRange.x86;
        (void)memory_.write_u32(range + l::ImageSubresourceRange_aspectMask.x86, aspect);
        (void)memory_.write_u32(range + l::ImageSubresourceRange_levelCount.x86, 1);
        (void)memory_.write_u32(range + l::ImageSubresourceRange_layerCount.x86, 1);
        if (call({static_cast<u32>(device_handle_), address, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateImageView) != VK_SUCCESS) return 0;
        return memory_.read_u64(OUT_ADDR).value();
    };
    const u32 rgba = l::vkformat_r8g8b8a8_unorm, ds = l::vkformat_d32_sfloat_s8_uint;
    const u64 msaa = image(rgba, l::sample_4, l::image_color_attachment);
    const u64 resolved = image(rgba, l::sample_1, l::image_color_attachment | l::image_transfer_src);
    const u64 depth = image(ds, l::sample_4, l::image_depth_attachment);
    ASSERT_TRUE(msaa && resolved && depth);
    const u64 views[3] = {view(msaa, rgba, l::aspect_color), view(resolved, rgba, l::aspect_color),
                          view(depth, ds, l::aspect_depth | l::aspect_stencil)};
    ASSERT_TRUE(views[0] && views[1] && views[2]);
    // Render pass: subpass 0 draws into the MSAA target (resolving into 1)
    // with depth; subpass 1 loads the resolved target.
    constexpr GuestAddr attachments = STRUCT_ADDR + 0x300;
    constexpr GuestAddr refs = STRUCT_ADDR + 0x3C0;
    constexpr GuestAddr subpasses = STRUCT_ADDR + 0x400;
    constexpr GuestAddr pass_info = STRUCT_ADDR + 0x480;
    (void)memory_.write_bytes(attachments, zero.data(), 0x200);
    const struct { u32 format, samples, load, stencil_load, initial, final; } a[3] = {
        {rgba, l::sample_4, l::attachment_clear, l::attachment_load_discard, l::layout_undefined, l::layout_color_attachment},
        {rgba, l::sample_1, l::attachment_load_discard, l::attachment_load_discard, l::layout_undefined, l::layout_transfer_src},
        {ds, l::sample_4, l::attachment_clear, l::attachment_clear, l::layout_undefined, l::layout_depth_attachment}};
    for (u32 i = 0; i < 3; ++i) {
        const GuestAddr at = attachments + i * l::AttachmentDescription_size.x86;
        (void)memory_.write_u32(at + l::AttachmentDescription_format.x86, a[i].format);
        (void)memory_.write_u32(at + l::AttachmentDescription_samples.x86, a[i].samples);
        (void)memory_.write_u32(at + l::AttachmentDescription_loadOp.x86, a[i].load);
        (void)memory_.write_u32(at + l::AttachmentDescription_storeOp.x86, l::attachment_store);
        (void)memory_.write_u32(at + l::AttachmentDescription_stencilLoadOp.x86, a[i].stencil_load);
        (void)memory_.write_u32(at + l::AttachmentDescription_stencilStoreOp.x86, l::attachment_store);
        (void)memory_.write_u32(at + l::AttachmentDescription_initialLayout.x86, a[i].initial);
        (void)memory_.write_u32(at + l::AttachmentDescription_finalLayout.x86, a[i].final);
    }
    // refs: [0]=color 0, [1]=resolve 1, [2]=depth 2, [3]=color 1
    const u32 ref_values[4][2] = {{0, l::layout_color_attachment}, {1, l::layout_color_attachment},
                                  {2, l::layout_depth_attachment}, {1, l::layout_color_attachment}};
    for (u32 i = 0; i < 4; ++i) {
        (void)memory_.write_u32(refs + i * 8, ref_values[i][0]);
        (void)memory_.write_u32(refs + i * 8 + 4, ref_values[i][1]);
    }
    const auto sub = [&](u32 index, u32 color, u32 resolve, u32 depth_ref) {
        const GuestAddr at = subpasses + index * l::SubpassDescription_size.x86;
        (void)memory_.write_u32(at + l::SubpassDescription_pipelineBindPoint.x86, l::bind_graphics);
        (void)memory_.write_u32(at + l::SubpassDescription_colorAttachmentCount.x86, 1);
        (void)memory_.write_u32(at + l::SubpassDescription_pColorAttachments.x86, color);
        (void)memory_.write_u32(at + l::SubpassDescription_pResolveAttachments.x86, resolve);
        (void)memory_.write_u32(at + l::SubpassDescription_pDepthStencilAttachment.x86, depth_ref);
    };
    sub(0, refs, refs + 8, refs + 16);
    sub(1, refs + 24, 0, 0);
    (void)memory_.write_bytes(pass_info, zero.data(), 0x40);
    (void)memory_.write_u32(pass_info + l::RenderPassCreateInfo_sType.x86, l::RenderPassCreateInfo_type);
    (void)memory_.write_u32(pass_info + l::RenderPassCreateInfo_attachmentCount.x86, 3);
    (void)memory_.write_u32(pass_info + l::RenderPassCreateInfo_pAttachments.x86, attachments);
    (void)memory_.write_u32(pass_info + l::RenderPassCreateInfo_subpassCount.x86, 2);
    (void)memory_.write_u32(pass_info + l::RenderPassCreateInfo_pSubpasses.x86, subpasses);
    ASSERT_EQ(call({static_cast<u32>(device_handle_), pass_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateRenderPass), VK_SUCCESS);
    const u64 pass = memory_.read_u64(OUT_ADDR).value();
    // A resolve into a multisampled target is refused.
    (void)memory_.write_u32(attachments + l::AttachmentDescription_size.x86 + l::AttachmentDescription_samples.x86, l::sample_4);
    EXPECT_NE(call({static_cast<u32>(device_handle_), pass_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateRenderPass), VK_SUCCESS);
    (void)memory_.write_u32(attachments + l::AttachmentDescription_size.x86 + l::AttachmentDescription_samples.x86, l::sample_1);
    // Framebuffer.
    constexpr GuestAddr fb_views = STRUCT_ADDR + 0x500;
    constexpr GuestAddr fb_info = STRUCT_ADDR + 0x540;
    for (u32 i = 0; i < 3; ++i) (void)memory_.write_u64(fb_views + i * 8, views[i]);
    (void)memory_.write_bytes(fb_info, zero.data(), 0x40);
    (void)memory_.write_u32(fb_info + l::FramebufferCreateInfo_sType.x86, l::FramebufferCreateInfo_type);
    (void)memory_.write_u64(fb_info + l::FramebufferCreateInfo_renderPass.x86, pass);
    (void)memory_.write_u32(fb_info + l::FramebufferCreateInfo_attachmentCount.x86, 3);
    (void)memory_.write_u32(fb_info + l::FramebufferCreateInfo_pAttachments.x86, fb_views);
    (void)memory_.write_u32(fb_info + l::FramebufferCreateInfo_width.x86, size);
    (void)memory_.write_u32(fb_info + l::FramebufferCreateInfo_height.x86, size);
    (void)memory_.write_u32(fb_info + l::FramebufferCreateInfo_layers.x86, 1);
    ASSERT_EQ(call({static_cast<u32>(device_handle_), fb_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateFramebuffer), VK_SUCCESS);
    const u64 framebuffer = memory_.read_u64(OUT_ADDR).value();
    // Readback buffer.
    const u64 host = allocate_memory(4096);
    const GuestAddr mapped = map_memory(host, 0, 4096);
    const u64 readback = create_buffer(size * size * 4, l::buffer_transfer_dst);
    ASSERT_TRUE(mapped && readback && bind_buffer(readback, host, 0));
    const u32 command = static_cast<u32>(allocate_command_buffer(create_command_pool()));
    constexpr GuestAddr begin_info = STRUCT_ADDR + 0x600;
    (void)memory_.write_bytes(begin_info, zero.data(), 0x20);
    (void)memory_.write_u32(begin_info, l::CommandBufferBeginInfo_type);
    ASSERT_EQ(call({command, begin_info}, &VulkanManager::impl_vkBeginCommandBuffer), VK_SUCCESS);
    constexpr GuestAddr clears = STRUCT_ADDR + 0x640;
    constexpr GuestAddr rp_begin = STRUCT_ADDR + 0x6A0;
    const auto begin_pass = [&](u32 x, u32 y, u32 w, u32 h, std::array<float, 4> color) {
        (void)memory_.write_bytes(clears, reinterpret_cast<const Byte*>(color.data()), 16);
        (void)memory_.write_bytes(clears + 16, zero.data(), 16);
        const float one = 1.0f;
        (void)memory_.write_bytes(clears + 32, reinterpret_cast<const Byte*>(&one), 4);
        (void)memory_.write_u32(clears + 36, 0x7F);
        (void)memory_.write_bytes(rp_begin, zero.data(), 0x40);
        (void)memory_.write_u32(rp_begin + l::RenderPassBeginInfo_sType.x86, l::RenderPassBeginInfo_type);
        (void)memory_.write_u64(rp_begin + l::RenderPassBeginInfo_renderPass.x86, pass);
        (void)memory_.write_u64(rp_begin + l::RenderPassBeginInfo_framebuffer.x86, framebuffer);
        const auto area = rp_begin + l::RenderPassBeginInfo_renderArea.x86;
        (void)memory_.write_u32(area + l::Rect2D_offset.x86 + l::Offset2D_x.x86, x);
        (void)memory_.write_u32(area + l::Rect2D_offset.x86 + l::Offset2D_y.x86, y);
        (void)memory_.write_u32(area + l::Rect2D_extent.x86 + l::Extent2D_width.x86, w);
        (void)memory_.write_u32(area + l::Rect2D_extent.x86 + l::Extent2D_height.x86, h);
        (void)memory_.write_u32(rp_begin + l::RenderPassBeginInfo_clearValueCount.x86, 3);
        (void)memory_.write_u32(rp_begin + l::RenderPassBeginInfo_pClearValues.x86, clears);
        (void)call({command, rp_begin, l::subpass_inline}, &VulkanManager::impl_vkCmdBeginRenderPass);
        (void)call({command, l::subpass_inline}, &VulkanManager::impl_vkCmdNextSubpass);
        (void)call({command}, &VulkanManager::impl_vkCmdEndRenderPass);
    };
    begin_pass(0, 0, size, size, {1.0f, 0.0f, 0.0f, 1.0f});    // whole: red, resolved
    begin_pass(4, 4, 8, 8, {0.0f, 1.0f, 0.0f, 1.0f});          // 8x8 window: green
    // Copy the resolved target out.
    constexpr GuestAddr region = STRUCT_ADDR + 0x700;
    (void)memory_.write_bytes(region, zero.data(), 0x40);
    (void)memory_.write_u32(region + l::BufferImageCopy_imageSubresource.x86 + l::ImageSubresourceLayers_aspectMask.x86, l::aspect_color);
    (void)memory_.write_u32(region + l::BufferImageCopy_imageSubresource.x86 + l::ImageSubresourceLayers_layerCount.x86, 1);
    (void)memory_.write_u32(region + l::BufferImageCopy_imageExtent.x86 + l::Extent3D_width.x86, size);
    (void)memory_.write_u32(region + l::BufferImageCopy_imageExtent.x86 + l::Extent3D_height.x86, size);
    (void)memory_.write_u32(region + l::BufferImageCopy_imageExtent.x86 + l::Extent3D_depth.x86, 1);
    full_barrier(command);
    (void)call({command, lo(resolved), hi(resolved), l::layout_transfer_src, lo(readback), hi(readback), 1, region},
               &VulkanManager::impl_vkCmdCopyImageToBuffer);
    ASSERT_EQ(call({command}, &VulkanManager::impl_vkEndCommandBuffer), VK_SUCCESS);
    ASSERT_EQ(call({static_cast<u32>(device_handle_), 0, 0, OUT_ADDR}, &VulkanManager::impl_vkGetDeviceQueue), VK_SUCCESS);
    const u32 queue = read_u32(OUT_ADDR);
    constexpr GuestAddr commands = STRUCT_ADDR + 0x760;
    constexpr GuestAddr submit = STRUCT_ADDR + 0x780;
    (void)memory_.write_u32(commands, command);
    (void)memory_.write_bytes(submit, zero.data(), 0x40);
    (void)memory_.write_u32(submit, l::SubmitInfo_type);
    (void)memory_.write_u32(submit + l::SubmitInfo_commandBufferCount.x86, 1);
    (void)memory_.write_u32(submit + l::SubmitInfo_pCommandBuffers.x86, commands);
    ASSERT_EQ(call({queue, 1, submit, 0, 0}, &VulkanManager::impl_vkQueueSubmit), VK_SUCCESS);
    ASSERT_EQ(call({queue}, &VulkanManager::impl_vkQueueWaitIdle), VK_SUCCESS);
    // The second instance only clears the MSAA target inside the window and
    // resolves the window: outside it the first resolve's red remains.
    const auto pixel = [&](u32 x, u32 y) { return read_u32(mapped + (y * size + x) * 4); };
    EXPECT_EQ(pixel(0, 0), 0xFF0000FFu);
    EXPECT_EQ(pixel(15, 15), 0xFF0000FFu);
    EXPECT_EQ(pixel(3, 8), 0xFF0000FFu);
    EXPECT_EQ(pixel(4, 4), 0xFF00FF00u);
    EXPECT_EQ(pixel(11, 11), 0xFF00FF00u);
    EXPECT_EQ(pixel(12, 11), 0xFF0000FFu);
}

/// With and without robustBufferAccess, whose vertex fetches are checked.
class VulkanVertexPullTest : public VulkanManagerTest, public ::testing::WithParamInterface<bool> {};

INSTANTIATE_TEST_SUITE_P(RobustBufferAccess, VulkanVertexPullTest, ::testing::Bool());

TEST_P(VulkanVertexPullTest, GraphicsPipelinesDrawListsIndexedFansAndIndirectThroughVertexPulling) {
    namespace l = vulkan_instance_layout;
    if (!::vitreo::graphics::MetalDevice::instance().available()) GTEST_SKIP() << "no Metal device";
    const bool robust = GetParam();
    ASSERT_TRUE(create_device(robust));
    auto m = make_marshaler();
    const auto call = [&](std::vector<u32> args, auto method) {
        set_args(std::move(args));
        (mgr_.*method)(m);
        return return_value();
    };
    const auto lo = [](u64 h) { return static_cast<u32>(h); };
    const auto hi = [](u64 h) { return static_cast<u32>(h >> 32); };
    const u32 dev = static_cast<u32>(device_handle_);
    std::vector<u8> zero(0x1000, 0);
    const auto put32 = [&](GuestAddr at, u32 v) { (void)memory_.write_u32(at, v); };
    const auto put64 = [&](GuestAddr at, u64 v) { (void)memory_.write_u64(at, v); };
    const auto putf = [&](GuestAddr at, float v) { (void)memory_.write_u32(at, std::bit_cast<u32>(v)); };
    const auto clear_at = [&](GuestAddr at, usize n) { (void)memory_.write_bytes(at, zero.data(), n); };
    constexpr u32 size = 16;

    // Shaders: position + colour attributes; the fragment colour is scaled
    // by a push constant.
    ::vitreo::graphics::glsl_compiler_init();
    ::vitreo::graphics::GlslCompileOptions gopts{};
    gopts.vulkan_semantics = true;
    std::vector<u32> vs_spirv, fs_spirv;
    ASSERT_TRUE(::vitreo::graphics::compile_glsl_to_spirv(R"(
#version 450
layout(location = 0) in vec2 position;
layout(location = 1) in vec4 colour;
layout(location = 0) out vec4 v_colour;
void main() { gl_Position = vec4(position, 0.0, 1.0); v_colour = colour; }
)", ::vitreo::graphics::ShaderStage::Vertex, gopts, vs_spirv));
    ASSERT_TRUE(::vitreo::graphics::compile_glsl_to_spirv(R"(
#version 450
layout(location = 0) in vec4 v_colour;
layout(location = 0) out vec4 o;
layout(push_constant) uniform P { vec4 scale; } p;
void main() { o = v_colour * p.scale; }
)", ::vitreo::graphics::ShaderStage::Fragment, gopts, fs_spirv));
    const auto module = [&](const std::vector<u32>& words, GuestAddr code) -> u64 {
        (void)memory_.write_bytes(code, reinterpret_cast<const Byte*>(words.data()), words.size() * 4);
        clear_at(STRUCT_ADDR, 0x40);
        put32(STRUCT_ADDR + l::ShaderModuleCreateInfo_sType.x86, l::ShaderModuleCreateInfo_type);
        put32(STRUCT_ADDR + l::ShaderModuleCreateInfo_codeSize.x86, static_cast<u32>(words.size() * 4));
        put32(STRUCT_ADDR + l::ShaderModuleCreateInfo_pCode.x86, code);
        if (call({dev, STRUCT_ADDR, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateShaderModule) != VK_SUCCESS) return 0;
        return memory_.read_u64(OUT_ADDR).value();
    };
    const u64 vs = module(vs_spirv, STRUCT_ADDR + 0x4000);
    const u64 fs = module(fs_spirv, STRUCT_ADDR + 0x8000);
    ASSERT_TRUE(vs && fs);

    // Colour target (private memory) and its view.
    const u64 device_memory = allocate_memory(1ull << 20, 0, 0);
    const u32 rgba = l::vkformat_r8g8b8a8_unorm;
    clear_at(STRUCT_ADDR, 0x80);
    put32(STRUCT_ADDR + l::ImageCreateInfo_sType.x86, l::ImageCreateInfo_type);
    put32(STRUCT_ADDR + l::ImageCreateInfo_imageType.x86, l::image_type_2d);
    put32(STRUCT_ADDR + l::ImageCreateInfo_format.x86, rgba);
    put32(STRUCT_ADDR + l::ImageCreateInfo_extent.x86 + l::Extent3D_width.x86, size);
    put32(STRUCT_ADDR + l::ImageCreateInfo_extent.x86 + l::Extent3D_height.x86, size);
    put32(STRUCT_ADDR + l::ImageCreateInfo_extent.x86 + l::Extent3D_depth.x86, 1);
    put32(STRUCT_ADDR + l::ImageCreateInfo_mipLevels.x86, 1);
    put32(STRUCT_ADDR + l::ImageCreateInfo_arrayLayers.x86, 1);
    put32(STRUCT_ADDR + l::ImageCreateInfo_samples.x86, l::sample_1);
    put32(STRUCT_ADDR + l::ImageCreateInfo_tiling.x86, l::tiling_optimal);
    put32(STRUCT_ADDR + l::ImageCreateInfo_usage.x86, l::image_color_attachment | l::image_transfer_src);
    ASSERT_EQ(call({dev, STRUCT_ADDR, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateImage), VK_SUCCESS);
    const u64 target = memory_.read_u64(OUT_ADDR).value();
    ASSERT_TRUE(bind_image(target, device_memory, 0));
    clear_at(STRUCT_ADDR, 0x80);
    put32(STRUCT_ADDR + l::ImageViewCreateInfo_sType.x86, l::ImageViewCreateInfo_type);
    put64(STRUCT_ADDR + l::ImageViewCreateInfo_image.x86, target);
    put32(STRUCT_ADDR + l::ImageViewCreateInfo_viewType.x86, l::image_view_type_2d);
    put32(STRUCT_ADDR + l::ImageViewCreateInfo_format.x86, rgba);
    put32(STRUCT_ADDR + l::ImageViewCreateInfo_subresourceRange.x86 + l::ImageSubresourceRange_aspectMask.x86, l::aspect_color);
    put32(STRUCT_ADDR + l::ImageViewCreateInfo_subresourceRange.x86 + l::ImageSubresourceRange_levelCount.x86, 1);
    put32(STRUCT_ADDR + l::ImageViewCreateInfo_subresourceRange.x86 + l::ImageSubresourceRange_layerCount.x86, 1);
    ASSERT_EQ(call({dev, STRUCT_ADDR, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateImageView), VK_SUCCESS);
    const u64 view = memory_.read_u64(OUT_ADDR).value();

    // Render pass (clear to black, store) and framebuffer.
    constexpr GuestAddr att = STRUCT_ADDR + 0x100, ref = STRUCT_ADDR + 0x140, subp = STRUCT_ADDR + 0x160;
    clear_at(att, 0x100);
    put32(att + l::AttachmentDescription_format.x86, rgba);
    put32(att + l::AttachmentDescription_samples.x86, l::sample_1);
    put32(att + l::AttachmentDescription_loadOp.x86, l::attachment_clear);
    put32(att + l::AttachmentDescription_storeOp.x86, l::attachment_store);
    put32(att + l::AttachmentDescription_stencilLoadOp.x86, l::attachment_load_discard);
    put32(att + l::AttachmentDescription_finalLayout.x86, l::layout_transfer_src);
    put32(ref, 0);
    put32(ref + 4, l::layout_color_attachment);
    put32(subp + l::SubpassDescription_pipelineBindPoint.x86, l::bind_graphics);
    put32(subp + l::SubpassDescription_colorAttachmentCount.x86, 1);
    put32(subp + l::SubpassDescription_pColorAttachments.x86, ref);
    constexpr GuestAddr rp_info = STRUCT_ADDR + 0x200;
    clear_at(rp_info, 0x40);
    put32(rp_info + l::RenderPassCreateInfo_sType.x86, l::RenderPassCreateInfo_type);
    put32(rp_info + l::RenderPassCreateInfo_attachmentCount.x86, 1);
    put32(rp_info + l::RenderPassCreateInfo_pAttachments.x86, att);
    put32(rp_info + l::RenderPassCreateInfo_subpassCount.x86, 1);
    put32(rp_info + l::RenderPassCreateInfo_pSubpasses.x86, subp);
    ASSERT_EQ(call({dev, rp_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateRenderPass), VK_SUCCESS);
    const u64 pass = memory_.read_u64(OUT_ADDR).value();
    constexpr GuestAddr fb_info = STRUCT_ADDR + 0x240;
    put64(STRUCT_ADDR + 0x280, view);
    clear_at(fb_info, 0x40);
    put32(fb_info + l::FramebufferCreateInfo_sType.x86, l::FramebufferCreateInfo_type);
    put64(fb_info + l::FramebufferCreateInfo_renderPass.x86, pass);
    put32(fb_info + l::FramebufferCreateInfo_attachmentCount.x86, 1);
    put32(fb_info + l::FramebufferCreateInfo_pAttachments.x86, STRUCT_ADDR + 0x280);
    put32(fb_info + l::FramebufferCreateInfo_width.x86, size);
    put32(fb_info + l::FramebufferCreateInfo_height.x86, size);
    put32(fb_info + l::FramebufferCreateInfo_layers.x86, 1);
    ASSERT_EQ(call({dev, fb_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateFramebuffer), VK_SUCCESS);
    const u64 framebuffer = memory_.read_u64(OUT_ADDR).value();

    // Pipeline layout: 16 bytes of fragment push constants.
    constexpr GuestAddr range = STRUCT_ADDR + 0x2C0, pl_info = STRUCT_ADDR + 0x2D0;
    put32(range, l::shader_stage_fragment);
    put32(range + 4, 0);
    put32(range + 8, 16);
    clear_at(pl_info, 0x30);
    put32(pl_info, l::PipelineLayoutCreateInfo_type);
    put32(pl_info + l::PipelineLayoutCreateInfo_pushConstantRangeCount.x86, 1);
    put32(pl_info + l::PipelineLayoutCreateInfo_pPushConstantRanges.x86, range);
    ASSERT_EQ(call({dev, pl_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreatePipelineLayout), VK_SUCCESS);
    const u64 pipeline_layout = memory_.read_u64(OUT_ADDR).value();

    // Graphics pipelines: list and fan, viewport and scissor dynamic.
    constexpr GuestAddr gp = STRUCT_ADDR + 0x400;
    constexpr GuestAddr stages = gp + 0x100, vi = gp + 0x180, vib = gp + 0x1C0, via = gp + 0x1D0, ia = gp + 0x200;
    constexpr GuestAddr vp = gp + 0x220, rs = gp + 0x240, ms = gp + 0x2A0, cb = gp + 0x2E0, cba = gp + 0x320;
    constexpr GuestAddr dyn = gp + 0x360, dyn_list = gp + 0x380, entry = gp + 0x3F0;
    const auto pipeline = [&](u32 topology) -> u64 {
        clear_at(gp, 0x400);
        (void)memory_.write_bytes(entry, reinterpret_cast<const Byte*>("main"), 5);
        for (u32 i = 0; i < 2; ++i) {
            const GuestAddr at = stages + i * l::PipelineShaderStageCreateInfo_size.x86;
            put32(at + l::PipelineShaderStageCreateInfo_sType.x86, l::PipelineShaderStageCreateInfo_type);
            put32(at + l::PipelineShaderStageCreateInfo_stage.x86, i ? l::shader_stage_fragment : l::shader_stage_vertex);
            put64(at + l::PipelineShaderStageCreateInfo_module.x86, i ? fs : vs);
            put32(at + l::PipelineShaderStageCreateInfo_pName.x86, entry);
        }
        put32(vi + l::PipelineVertexInputStateCreateInfo_sType.x86, l::VertexInputStateCreateInfo_type);
        put32(vi + l::PipelineVertexInputStateCreateInfo_vertexBindingDescriptionCount.x86, 1);
        put32(vi + l::PipelineVertexInputStateCreateInfo_pVertexBindingDescriptions.x86, vib);
        put32(vi + l::PipelineVertexInputStateCreateInfo_vertexAttributeDescriptionCount.x86, 2);
        put32(vi + l::PipelineVertexInputStateCreateInfo_pVertexAttributeDescriptions.x86, via);
        put32(vib + l::VertexInputBindingDescription_binding.x86, 0);
        put32(vib + l::VertexInputBindingDescription_stride.x86, 12);
        put32(vib + l::VertexInputBindingDescription_inputRate.x86, l::input_rate_vertex);
        put32(via + l::VertexInputAttributeDescription_location.x86, 0);
        put32(via + l::VertexInputAttributeDescription_format.x86, l::vkformat_r32g32_sfloat);
        put32(via + l::VertexInputAttributeDescription_offset.x86, 0);
        const GuestAddr second = via + l::VertexInputAttributeDescription_size.x86;
        put32(second + l::VertexInputAttributeDescription_location.x86, 1);
        put32(second + l::VertexInputAttributeDescription_format.x86, rgba);
        put32(second + l::VertexInputAttributeDescription_offset.x86, 8);
        put32(ia + l::PipelineInputAssemblyStateCreateInfo_sType.x86, l::InputAssemblyStateCreateInfo_type);
        put32(ia + l::PipelineInputAssemblyStateCreateInfo_topology.x86, topology);
        put32(vp + l::PipelineViewportStateCreateInfo_sType.x86, l::ViewportStateCreateInfo_type);
        put32(vp + l::PipelineViewportStateCreateInfo_viewportCount.x86, 1);
        put32(vp + l::PipelineViewportStateCreateInfo_scissorCount.x86, 1);
        put32(rs + l::PipelineRasterizationStateCreateInfo_sType.x86, l::RasterizationStateCreateInfo_type);
        put32(rs + l::PipelineRasterizationStateCreateInfo_cullMode.x86, l::cull_none);
        putf(rs + l::PipelineRasterizationStateCreateInfo_lineWidth.x86, 1.0f);
        put32(ms + l::PipelineMultisampleStateCreateInfo_sType.x86, l::MultisampleStateCreateInfo_type);
        put32(ms + l::PipelineMultisampleStateCreateInfo_rasterizationSamples.x86, l::sample_1);
        put32(cb + l::PipelineColorBlendStateCreateInfo_sType.x86, l::ColorBlendStateCreateInfo_type);
        put32(cb + l::PipelineColorBlendStateCreateInfo_attachmentCount.x86, 1);
        put32(cb + l::PipelineColorBlendStateCreateInfo_pAttachments.x86, cba);
        put32(cba + l::PipelineColorBlendAttachmentState_colorWriteMask.x86, 0xF);
        put32(dyn + l::PipelineDynamicStateCreateInfo_sType.x86, l::DynamicStateCreateInfo_type);
        put32(dyn + l::PipelineDynamicStateCreateInfo_dynamicStateCount.x86, 2);
        put32(dyn + l::PipelineDynamicStateCreateInfo_pDynamicStates.x86, dyn_list);
        put32(dyn_list, l::dynamic_viewport);
        put32(dyn_list + 4, l::dynamic_scissor);
        put32(gp + l::GraphicsPipelineCreateInfo_sType.x86, l::GraphicsPipelineCreateInfo_type);
        put32(gp + l::GraphicsPipelineCreateInfo_stageCount.x86, 2);
        put32(gp + l::GraphicsPipelineCreateInfo_pStages.x86, stages);
        put32(gp + l::GraphicsPipelineCreateInfo_pVertexInputState.x86, vi);
        put32(gp + l::GraphicsPipelineCreateInfo_pInputAssemblyState.x86, ia);
        put32(gp + l::GraphicsPipelineCreateInfo_pViewportState.x86, vp);
        put32(gp + l::GraphicsPipelineCreateInfo_pRasterizationState.x86, rs);
        put32(gp + l::GraphicsPipelineCreateInfo_pMultisampleState.x86, ms);
        put32(gp + l::GraphicsPipelineCreateInfo_pColorBlendState.x86, cb);
        put32(gp + l::GraphicsPipelineCreateInfo_pDynamicState.x86, dyn);
        put64(gp + l::GraphicsPipelineCreateInfo_layout.x86, pipeline_layout);
        put64(gp + l::GraphicsPipelineCreateInfo_renderPass.x86, pass);
        put32(gp + l::GraphicsPipelineCreateInfo_basePipelineIndex.x86, ~0u);
        if (const u32 r = call({dev, 0, 0, 1, gp, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateGraphicsPipelines); r != VK_SUCCESS) {
            ADD_FAILURE() << "vkCreateGraphicsPipelines returned " << static_cast<i32>(r);
            return 0;
        }
        return memory_.read_u64(OUT_ADDR).value();
    };
    const u64 list_pipeline = pipeline(l::topology_triangle_list);
    const u64 fan_pipeline = pipeline(l::topology_triangle_fan);
    ASSERT_TRUE(list_pipeline && fan_pipeline);
    // A vertex input whose location has no attribute is refused.
    put32(vi + l::PipelineVertexInputStateCreateInfo_vertexAttributeDescriptionCount.x86, 1);
    EXPECT_EQ(call({dev, 0, 0, 1, gp, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateGraphicsPipelines),
              l::validation_failed);

    // Vertex, index and indirect data in one host-visible allocation.
    const u64 host = allocate_memory(8192);
    const GuestAddr mapped = map_memory(host, 0, 8192);
    ASSERT_NE(mapped, 0u);
    const u64 vertices = create_buffer(1024, l::buffer_vertex_usage);
    const u64 indices = create_buffer(256, l::buffer_index_usage);
    const u64 indirect = create_buffer(256, l::buffer_indirect);
    const u64 readback = create_buffer(size * size * 4, l::buffer_transfer_dst);
    ASSERT_TRUE(vertices && indices && indirect && readback);
    ASSERT_TRUE(bind_buffer(vertices, host, 0) && bind_buffer(indices, host, 1024) &&
                bind_buffer(indirect, host, 1280) && bind_buffer(readback, host, 4096));
    const auto vertex = [&](u32 i, float x, float y, u32 colour) {
        putf(mapped + i * 12, x);
        putf(mapped + i * 12 + 4, y);
        put32(mapped + i * 12 + 8, colour);
    };
    // 0-2: top-left red triangle; 3-6: bottom-right quad (fan, indexed with
    // vertexOffset 3); 7-9: top-right blue triangle (indirect).
    vertex(0, -1, -1, 0xFF0000FF); vertex(1, 0, -1, 0xFF0000FF); vertex(2, -1, 0, 0xFF0000FF);
    vertex(3, 0, 0, 0xFF00FF00); vertex(4, 1, 0, 0xFF00FF00); vertex(5, 1, 1, 0xFF00FF00); vertex(6, 0, 1, 0xFF00FF00);
    vertex(7, 0, -1, 0xFFFF0000); vertex(8, 1, -1, 0xFFFF0000); vertex(9, 1, 0, 0xFFFF0000);
    const u16 fan_indices[4] = {0, 1, 2, 3};
    (void)memory_.write_bytes(mapped + 1024, reinterpret_cast<const Byte*>(fan_indices), sizeof(fan_indices));
    const u32 draw_command[4] = {3, 1, 7, 0};  // vertexCount, instanceCount, firstVertex, firstInstance
    (void)memory_.write_bytes(mapped + 1280, reinterpret_cast<const Byte*>(draw_command), sizeof(draw_command));

    // Record twice: the draws inline in the primary, then in a
    // render-pass-continue secondary whose inherited framebuffer is null; the
    // second round also fills a buffer from an outside-pass secondary.
    const u64 pool = create_command_pool();
    const auto allocate = [&](u32 level) -> u32 {
        clear_at(STRUCT_ADDR, 32);
        put64(STRUCT_ADDR + 8, pool);
        put32(STRUCT_ADDR + 16, level);
        put32(STRUCT_ADDR + 20, 1);
        if (call({dev, STRUCT_ADDR, OUT_ADDR}, &VulkanManager::impl_vkAllocateCommandBuffers) != VK_SUCCESS) return 0;
        return read_u32(OUT_ADDR);
    };
    const u64 filled = create_buffer(256, l::buffer_transfer_dst);
    ASSERT_TRUE(filled && bind_buffer(filled, host, 2048));
    ASSERT_EQ(call({dev, 0, 0, OUT_ADDR}, &VulkanManager::impl_vkGetDeviceQueue), VK_SUCCESS);
    const u32 queue = read_u32(OUT_ADDR);
    // An occlusion query around the first triangle (primary round).
    constexpr GuestAddr qp_info = STRUCT_ADDR + 0xC00;
    clear_at(qp_info, 0x20);
    put32(qp_info + l::QueryPoolCreateInfo_sType.x86, l::QueryPoolCreateInfo_type);
    put32(qp_info + l::QueryPoolCreateInfo_queryType.x86, l::query_type_occlusion);
    put32(qp_info + l::QueryPoolCreateInfo_queryCount.x86, 1);
    ASSERT_EQ(call({dev, qp_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateQueryPool), VK_SUCCESS);
    const u64 query_pool = memory_.read_u64(OUT_ADDR).value();
    for (const bool via_secondary : {false, true}) {
        SCOPED_TRACE(via_secondary ? "secondary" : "primary");
        for (u32 i = 0; i < size * size; ++i) put32(mapped + 4096 + i * 4, 0xDEADBEEF);
        const auto slots_before = ::vitreo::graphics::MetalDevice::visibility_slots_for_test();
        const u32 command = allocate(l::command_primary);
        const u32 secondary = via_secondary ? allocate(l::command_secondary) : 0u;
        const u32 fill_secondary = via_secondary ? allocate(l::command_secondary) : 0u;
        constexpr GuestAddr begin_info = STRUCT_ADDR + 0x900, inheritance = STRUCT_ADDR + 0x920;
        clear_at(begin_info, 0x20);
        put32(begin_info, l::CommandBufferBeginInfo_type);
        ASSERT_EQ(call({command, begin_info}, &VulkanManager::impl_vkBeginCommandBuffer), VK_SUCCESS);
        u32 recorder = command;
        if (via_secondary) {
            clear_at(inheritance, 0x30);
            put32(inheritance + l::CommandBufferInheritanceInfo_sType.x86, l::CommandBufferInheritanceInfo_type);
            put32(begin_info + l::CommandBufferBeginInfo_pInheritanceInfo.x86, inheritance);
            // Outside-pass secondary: fill 64 words with 0x5A5A5A5A.
            ASSERT_EQ(call({fill_secondary, begin_info}, &VulkanManager::impl_vkBeginCommandBuffer), VK_SUCCESS);
            (void)call({fill_secondary, lo(filled), hi(filled), 0, 0, 256, 0, 0x5A5A5A5A},
                       &VulkanManager::impl_vkCmdFillBuffer);
            ASSERT_EQ(call({fill_secondary}, &VulkanManager::impl_vkEndCommandBuffer), VK_SUCCESS);
            put64(inheritance + l::CommandBufferInheritanceInfo_renderPass.x86, pass);
            put32(begin_info + l::CommandBufferBeginInfo_flags.x86, l::command_render_pass_continue);
            ASSERT_EQ(call({secondary, begin_info}, &VulkanManager::impl_vkBeginCommandBuffer), VK_SUCCESS);
            recorder = secondary;
            put32(STRUCT_ADDR + 0xB40, fill_secondary);
            (void)call({command, 1, STRUCT_ADDR + 0xB40}, &VulkanManager::impl_vkCmdExecuteCommands);
        }
        constexpr GuestAddr clears = STRUCT_ADDR + 0x940, rp_begin = STRUCT_ADDR + 0x960;
        clear_at(clears, 16);
        clear_at(rp_begin, 0x40);
        put32(rp_begin + l::RenderPassBeginInfo_sType.x86, l::RenderPassBeginInfo_type);
        put64(rp_begin + l::RenderPassBeginInfo_renderPass.x86, pass);
        put64(rp_begin + l::RenderPassBeginInfo_framebuffer.x86, framebuffer);
        put32(rp_begin + l::RenderPassBeginInfo_renderArea.x86 + l::Rect2D_extent.x86 + l::Extent2D_width.x86, size);
        put32(rp_begin + l::RenderPassBeginInfo_renderArea.x86 + l::Rect2D_extent.x86 + l::Extent2D_height.x86, size);
        put32(rp_begin + l::RenderPassBeginInfo_clearValueCount.x86, 1);
        put32(rp_begin + l::RenderPassBeginInfo_pClearValues.x86, clears);
        if (!via_secondary) (void)call({command, lo(query_pool), hi(query_pool), 0, 1}, &VulkanManager::impl_vkCmdResetQueryPool);
        (void)call({command, rp_begin, via_secondary ? l::subpass_secondary : l::subpass_inline},
                   &VulkanManager::impl_vkCmdBeginRenderPass);
        constexpr GuestAddr viewport = STRUCT_ADDR + 0x9C0, scissor = STRUCT_ADDR + 0x9E0;
        putf(viewport, 0); putf(viewport + 4, 0); putf(viewport + 8, size); putf(viewport + 12, size);
        putf(viewport + 16, 0); putf(viewport + 20, 1);
        put32(scissor, 0); put32(scissor + 4, 0); put32(scissor + 8, 1000); put32(scissor + 12, 1000);  // clamped
        (void)call({recorder, 0, 1, viewport}, &VulkanManager::impl_vkCmdSetViewport);
        (void)call({recorder, 0, 1, scissor}, &VulkanManager::impl_vkCmdSetScissor);
        constexpr GuestAddr vb_list = STRUCT_ADDR + 0xA00, vb_offsets = STRUCT_ADDR + 0xA10, push = STRUCT_ADDR + 0xA20;
        put64(vb_list, vertices);
        put64(vb_offsets, 0);
        putf(push, 1); putf(push + 4, 1); putf(push + 8, 1); putf(push + 12, 1);
        const auto [ll, lh] = std::pair{lo(pipeline_layout), hi(pipeline_layout)};
        (void)call({recorder, ll, lh, l::shader_stage_fragment, 0, 16, push}, &VulkanManager::impl_vkCmdPushConstants);
        (void)call({recorder, l::bind_graphics, lo(list_pipeline), hi(list_pipeline)}, &VulkanManager::impl_vkCmdBindPipeline);
        if (robust) {
            // The last 4 bytes of the buffer hold no vertex: every one reads
            // (0, 0, 0, 1) and the draw covers nothing.
            put64(vb_offsets, 1020);
            (void)call({recorder, 0, 1, vb_list, vb_offsets}, &VulkanManager::impl_vkCmdBindVertexBuffers);
            (void)call({recorder, 3, 1, 0, 0}, &VulkanManager::impl_vkCmdDraw);
            put64(vb_offsets, 0);
        }
        (void)call({recorder, 0, 1, vb_list, vb_offsets}, &VulkanManager::impl_vkCmdBindVertexBuffers);
        if (!via_secondary) (void)call({command, lo(query_pool), hi(query_pool), 0, 0}, &VulkanManager::impl_vkCmdBeginQuery);
        (void)call({recorder, 3, 1, 0, 0}, &VulkanManager::impl_vkCmdDraw);
        if (!via_secondary) (void)call({command, lo(query_pool), hi(query_pool), 0}, &VulkanManager::impl_vkCmdEndQuery);
        (void)call({recorder, lo(indirect), hi(indirect), 0, 0, 1, 16}, &VulkanManager::impl_vkCmdDrawIndirect);
        (void)call({recorder, l::bind_graphics, lo(fan_pipeline), hi(fan_pipeline)}, &VulkanManager::impl_vkCmdBindPipeline);
        (void)call({recorder, lo(indices), hi(indices), 0, 0, l::index_type_uint16}, &VulkanManager::impl_vkCmdBindIndexBuffer);
        (void)call({recorder, 4, 1, 0, 3, 0}, &VulkanManager::impl_vkCmdDrawIndexed);
        if (via_secondary) {
            ASSERT_EQ(call({secondary}, &VulkanManager::impl_vkEndCommandBuffer), VK_SUCCESS);
            put32(STRUCT_ADDR + 0xB40, secondary);
            (void)call({command, 1, STRUCT_ADDR + 0xB40}, &VulkanManager::impl_vkCmdExecuteCommands);
        }
        (void)call({command}, &VulkanManager::impl_vkCmdEndRenderPass);
        constexpr GuestAddr region = STRUCT_ADDR + 0xA80;
        clear_at(region, 0x40);
        put32(region + l::BufferImageCopy_imageSubresource.x86 + l::ImageSubresourceLayers_aspectMask.x86, l::aspect_color);
        put32(region + l::BufferImageCopy_imageSubresource.x86 + l::ImageSubresourceLayers_layerCount.x86, 1);
        put32(region + l::BufferImageCopy_imageExtent.x86 + l::Extent3D_width.x86, size);
        put32(region + l::BufferImageCopy_imageExtent.x86 + l::Extent3D_height.x86, size);
        put32(region + l::BufferImageCopy_imageExtent.x86 + l::Extent3D_depth.x86, 1);
        full_barrier(command);
        (void)call({command, lo(target), hi(target), l::layout_transfer_src, lo(readback), hi(readback), 1, region},
                   &VulkanManager::impl_vkCmdCopyImageToBuffer);
        ASSERT_EQ(call({command}, &VulkanManager::impl_vkEndCommandBuffer), VK_SUCCESS);
        constexpr GuestAddr commands = STRUCT_ADDR + 0xB00, submit = STRUCT_ADDR + 0xB20;
        put32(commands, command);
        clear_at(submit, 0x40);
        put32(submit, l::SubmitInfo_type);
        put32(submit + l::SubmitInfo_commandBufferCount.x86, 1);
        put32(submit + l::SubmitInfo_pCommandBuffers.x86, commands);
        ASSERT_EQ(call({queue, 1, submit, 0, 0}, &VulkanManager::impl_vkQueueSubmit), VK_SUCCESS);
        ASSERT_EQ(call({queue}, &VulkanManager::impl_vkQueueWaitIdle), VK_SUCCESS);
        // NDC y = -1 is the framebuffer's top row (Vulkan clip space).
        const auto pixel = [&](u32 x, u32 y) { return read_u32(mapped + 4096 + (y * size + x) * 4); };
        EXPECT_EQ(pixel(1, 1), 0xFF0000FFu) << "list draw, top-left";
        EXPECT_EQ(pixel(14, 1), 0xFFFF0000u) << "indirect draw, top-right";
        EXPECT_EQ(pixel(9, 9), 0xFF00FF00u) << "indexed fan, bottom-right";
        EXPECT_EQ(pixel(14, 14), 0xFF00FF00u) << "indexed fan, second triangle";
        EXPECT_EQ(pixel(1, 14), 0x00000000u) << "bottom-left untouched";
        EXPECT_EQ(pixel(6, 6), 0x00000000u) << "outside the top-left triangle";
        if (via_secondary) {
            for (u32 i = 0; i < 64; ++i) EXPECT_EQ(read_u32(mapped + 2048 + i * 4), 0x5A5A5A5Au) << "fill word " << i;
        }
        if (!via_secondary) {
            // The triangle covers the top-left 8x8 quadrant's upper-left half:
            // 8 * 9 / 2 = 36 pixel centres at most, 28 at least.
            constexpr GuestAddr results = STRUCT_ADDR + 0xC40;
            ASSERT_EQ(call({dev, lo(query_pool), hi(query_pool), 0, 1, 16, results, 16, 0,
                            l::query_result_64 | l::query_result_availability},
                           &VulkanManager::impl_vkGetQueryPoolResults), VK_SUCCESS);
            const u64 samples = memory_.read_u64(results).value();
            EXPECT_EQ(memory_.read_u64(results + 8).value(), 1u) << "available";
            EXPECT_GE(samples, 28u);
            EXPECT_LE(samples, 36u);
            // Reset out of the pending state, the command buffer's query
            // storage is free again: neither kept for good nor queued for
            // a retirement scan (it was 67% of UE's RHI thread when every
            // captured query's slot stayed in that queue).
            ASSERT_EQ(call({command, 0}, &VulkanManager::impl_vkResetCommandBuffer), VK_SUCCESS);
            const auto slots_after = ::vitreo::graphics::MetalDevice::visibility_slots_for_test();
            EXPECT_EQ(slots_after.abandoned, slots_before.abandoned);
            EXPECT_LE(slots_after.retiring, slots_before.retiring);
            EXPECT_EQ(slots_after.total - slots_after.free, slots_before.total - slots_before.free)
                << "every slot the recording took is free again";
        }
    }

    // Command buffers of different pools recorded on eight threads at once
    // (Vulkan spec "Threading Behavior"): every recording is complete, and
    // each one draws the scene when it runs.
    const RecordingScene scene{pass, framebuffer, list_pipeline, pipeline_layout, vertices, size};
    double one = 0, eight = 0;
    ASSERT_EQ(record_on_threads(scene, 1, 8, 500, one).size(), 1u);
    const auto recorded = record_on_threads(scene, 8, 8, 500, eight);
    ASSERT_EQ(recorded.size(), 8u);
    std::printf("[ recording] 4000 draws, one pass: 1 thread %.1f ms, 8 threads (each) %.1f ms\n", one, eight);
    // The same with a render pass, a barrier and a transfer every ten draws.
    ASSERT_EQ(record_on_threads(scene, 1, 8, 500, one, 10).size(), 1u);
    const auto passes = record_on_threads(scene, 8, 8, 500, eight, 10);
    ASSERT_EQ(passes.size(), 8u);
    std::printf("[ recording] 4000 draws, fifty passes: 1 thread %.1f ms, 8 threads (each) %.1f ms\n", one, eight);
    constexpr GuestAddr commands = STRUCT_ADDR + 0xB00, submit = STRUCT_ADDR + 0xB20;
    std::vector<u32> all = recorded;
    all.insert(all.end(), passes.begin(), passes.end());
    for (const u32 command : all) {
        put32(commands, command);
        clear_at(submit, 0x40);
        put32(submit, l::SubmitInfo_type);
        put32(submit + l::SubmitInfo_commandBufferCount.x86, 1);
        put32(submit + l::SubmitInfo_pCommandBuffers.x86, commands);
        ASSERT_EQ(call({queue, 1, submit, 0, 0}, &VulkanManager::impl_vkQueueSubmit), VK_SUCCESS);
        ASSERT_EQ(call({queue}, &VulkanManager::impl_vkQueueWaitIdle), VK_SUCCESS);
        const u32 copy = allocate(l::command_primary);
        constexpr GuestAddr begin_info = STRUCT_ADDR + 0x900, region = STRUCT_ADDR + 0xA80;
        clear_at(begin_info, 0x20);
        put32(begin_info, l::CommandBufferBeginInfo_type);
        for (u32 i = 0; i < size * size; ++i) put32(mapped + 4096 + i * 4, 0xDEADBEEF);
        ASSERT_EQ(call({copy, begin_info}, &VulkanManager::impl_vkBeginCommandBuffer), VK_SUCCESS);
        full_barrier(copy);
        (void)call({copy, lo(target), hi(target), l::layout_transfer_src, lo(readback), hi(readback), 1, region},
                   &VulkanManager::impl_vkCmdCopyImageToBuffer);
        ASSERT_EQ(call({copy}, &VulkanManager::impl_vkEndCommandBuffer), VK_SUCCESS);
        put32(commands, copy);
        ASSERT_EQ(call({queue, 1, submit, 0, 0}, &VulkanManager::impl_vkQueueSubmit), VK_SUCCESS);
        ASSERT_EQ(call({queue}, &VulkanManager::impl_vkQueueWaitIdle), VK_SUCCESS);
        EXPECT_EQ(read_u32(mapped + 4096 + (size + 1) * 4), 0xFF0000FFu) << "the triangle";
        EXPECT_EQ(read_u32(mapped + 4096 + (14 * size + 14) * 4), 0u) << "outside it";
    }
}

// Pipeline-statistics queries (Vulkan 1.2 "Pipeline Statistics Queries"):
// the feature is reported, every 1.2 bit is counted, results come in bit
// order with 32/64-bit values and availability, a reset makes a query
// unavailable, and vkCmdCopyQueryPoolResults writes the same layout. The
// expected values are the spec's definitions applied to the recorded draws
// and dispatches.
TEST_F(VulkanManagerTest, PipelineStatisticsQueriesCountDrawsAndDispatchesInBitOrder) {
    namespace l = vulkan_instance_layout;
    if (!::vitreo::graphics::MetalDevice::instance().available()) GTEST_SKIP() << "no Metal device";
    // VkPhysicalDeviceFeatures::pipelineStatisticsQuery.
    {
        std::vector<u8> zero_features(0x100, 0);
        (void)memory_.write_bytes(STRUCT_ADDR, zero_features.data(), zero_features.size());
        set_args({physical_device(), STRUCT_ADDR});
        auto features = make_marshaler();
        mgr_.impl_vkGetPhysicalDeviceFeatures(features);
        EXPECT_EQ(read_u32(STRUCT_ADDR + l::PhysicalDeviceFeatures_pipelineStatisticsQuery.x86), 1u);
    }
    ASSERT_TRUE(create_device());
    auto m = make_marshaler();
    const auto call = [&](std::vector<u32> args, auto method) {
        set_args(std::move(args));
        (mgr_.*method)(m);
        return return_value();
    };
    const auto lo = [](u64 h) { return static_cast<u32>(h); };
    const auto hi = [](u64 h) { return static_cast<u32>(h >> 32); };
    const u32 dev = static_cast<u32>(device_handle_);
    std::vector<u8> zero(0x1000, 0);
    const auto put32 = [&](GuestAddr at, u32 v) { (void)memory_.write_u32(at, v); };
    const auto put64 = [&](GuestAddr at, u64 v) { (void)memory_.write_u64(at, v); };
    const auto putf = [&](GuestAddr at, float v) { (void)memory_.write_u32(at, std::bit_cast<u32>(v)); };
    const auto clear_at = [&](GuestAddr at, usize n) { (void)memory_.write_bytes(at, zero.data(), n); };
    constexpr u32 size = 16;

    ::vitreo::graphics::glsl_compiler_init();
    ::vitreo::graphics::GlslCompileOptions gopts{};
    gopts.vulkan_semantics = true;
    std::vector<u32> vs_spirv, fs_spirv, cs_spirv;
    ASSERT_TRUE(::vitreo::graphics::compile_glsl_to_spirv(R"(
#version 450
layout(location = 0) in vec2 position;
layout(location = 0) out vec4 v_colour;
void main() { gl_Position = vec4(position, 0.0, 1.0); v_colour = vec4(position, 0.5, 1.0); }
)", ::vitreo::graphics::ShaderStage::Vertex, gopts, vs_spirv));
    ASSERT_TRUE(::vitreo::graphics::compile_glsl_to_spirv(R"(
#version 450
layout(location = 0) in vec4 v_colour;
layout(location = 0) out vec4 o;
void main() { o = v_colour; }
)", ::vitreo::graphics::ShaderStage::Fragment, gopts, fs_spirv));
    ASSERT_TRUE(::vitreo::graphics::compile_glsl_to_spirv(R"(
#version 450
layout(local_size_x = 4, local_size_y = 2) in;
void main() {}
)", ::vitreo::graphics::ShaderStage::Compute, gopts, cs_spirv));
    const auto module = [&](const std::vector<u32>& words, GuestAddr code) -> u64 {
        (void)memory_.write_bytes(code, reinterpret_cast<const Byte*>(words.data()), words.size() * 4);
        clear_at(STRUCT_ADDR, 0x40);
        put32(STRUCT_ADDR + l::ShaderModuleCreateInfo_sType.x86, l::ShaderModuleCreateInfo_type);
        put32(STRUCT_ADDR + l::ShaderModuleCreateInfo_codeSize.x86, static_cast<u32>(words.size() * 4));
        put32(STRUCT_ADDR + l::ShaderModuleCreateInfo_pCode.x86, code);
        if (call({dev, STRUCT_ADDR, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateShaderModule) != VK_SUCCESS) return 0;
        return memory_.read_u64(OUT_ADDR).value();
    };
    const u64 vs = module(vs_spirv, STRUCT_ADDR + 0x4000);
    const u64 fs = module(fs_spirv, STRUCT_ADDR + 0x8000);
    const u64 cs = module(cs_spirv, STRUCT_ADDR + 0xC000);
    ASSERT_TRUE(vs && fs && cs);

    // A 16x16 colour target, its render pass and framebuffer.
    const u64 device_memory = allocate_memory(1ull << 20, 0, 0);
    const u32 rgba = l::vkformat_r8g8b8a8_unorm;
    clear_at(STRUCT_ADDR, 0x80);
    put32(STRUCT_ADDR + l::ImageCreateInfo_sType.x86, l::ImageCreateInfo_type);
    put32(STRUCT_ADDR + l::ImageCreateInfo_imageType.x86, l::image_type_2d);
    put32(STRUCT_ADDR + l::ImageCreateInfo_format.x86, rgba);
    put32(STRUCT_ADDR + l::ImageCreateInfo_extent.x86 + l::Extent3D_width.x86, size);
    put32(STRUCT_ADDR + l::ImageCreateInfo_extent.x86 + l::Extent3D_height.x86, size);
    put32(STRUCT_ADDR + l::ImageCreateInfo_extent.x86 + l::Extent3D_depth.x86, 1);
    put32(STRUCT_ADDR + l::ImageCreateInfo_mipLevels.x86, 1);
    put32(STRUCT_ADDR + l::ImageCreateInfo_arrayLayers.x86, 1);
    put32(STRUCT_ADDR + l::ImageCreateInfo_samples.x86, l::sample_1);
    put32(STRUCT_ADDR + l::ImageCreateInfo_tiling.x86, l::tiling_optimal);
    put32(STRUCT_ADDR + l::ImageCreateInfo_usage.x86, l::image_color_attachment);
    ASSERT_EQ(call({dev, STRUCT_ADDR, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateImage), VK_SUCCESS);
    const u64 target = memory_.read_u64(OUT_ADDR).value();
    ASSERT_TRUE(bind_image(target, device_memory, 0));
    clear_at(STRUCT_ADDR, 0x80);
    put32(STRUCT_ADDR + l::ImageViewCreateInfo_sType.x86, l::ImageViewCreateInfo_type);
    put64(STRUCT_ADDR + l::ImageViewCreateInfo_image.x86, target);
    put32(STRUCT_ADDR + l::ImageViewCreateInfo_viewType.x86, l::image_view_type_2d);
    put32(STRUCT_ADDR + l::ImageViewCreateInfo_format.x86, rgba);
    put32(STRUCT_ADDR + l::ImageViewCreateInfo_subresourceRange.x86 + l::ImageSubresourceRange_aspectMask.x86, l::aspect_color);
    put32(STRUCT_ADDR + l::ImageViewCreateInfo_subresourceRange.x86 + l::ImageSubresourceRange_levelCount.x86, 1);
    put32(STRUCT_ADDR + l::ImageViewCreateInfo_subresourceRange.x86 + l::ImageSubresourceRange_layerCount.x86, 1);
    ASSERT_EQ(call({dev, STRUCT_ADDR, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateImageView), VK_SUCCESS);
    const u64 view = memory_.read_u64(OUT_ADDR).value();
    constexpr GuestAddr att = STRUCT_ADDR + 0x100, ref = STRUCT_ADDR + 0x140, subp = STRUCT_ADDR + 0x160;
    clear_at(att, 0x100);
    put32(att + l::AttachmentDescription_format.x86, rgba);
    put32(att + l::AttachmentDescription_samples.x86, l::sample_1);
    put32(att + l::AttachmentDescription_loadOp.x86, l::attachment_clear);
    put32(att + l::AttachmentDescription_storeOp.x86, l::attachment_store);
    put32(att + l::AttachmentDescription_stencilLoadOp.x86, l::attachment_load_discard);
    put32(att + l::AttachmentDescription_finalLayout.x86, l::layout_color_attachment);
    put32(ref, 0);
    put32(ref + 4, l::layout_color_attachment);
    put32(subp + l::SubpassDescription_pipelineBindPoint.x86, l::bind_graphics);
    put32(subp + l::SubpassDescription_colorAttachmentCount.x86, 1);
    put32(subp + l::SubpassDescription_pColorAttachments.x86, ref);
    constexpr GuestAddr rp_info = STRUCT_ADDR + 0x200;
    clear_at(rp_info, 0x40);
    put32(rp_info + l::RenderPassCreateInfo_sType.x86, l::RenderPassCreateInfo_type);
    put32(rp_info + l::RenderPassCreateInfo_attachmentCount.x86, 1);
    put32(rp_info + l::RenderPassCreateInfo_pAttachments.x86, att);
    put32(rp_info + l::RenderPassCreateInfo_subpassCount.x86, 1);
    put32(rp_info + l::RenderPassCreateInfo_pSubpasses.x86, subp);
    ASSERT_EQ(call({dev, rp_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateRenderPass), VK_SUCCESS);
    const u64 pass = memory_.read_u64(OUT_ADDR).value();
    constexpr GuestAddr fb_info = STRUCT_ADDR + 0x240;
    put64(STRUCT_ADDR + 0x280, view);
    clear_at(fb_info, 0x40);
    put32(fb_info + l::FramebufferCreateInfo_sType.x86, l::FramebufferCreateInfo_type);
    put64(fb_info + l::FramebufferCreateInfo_renderPass.x86, pass);
    put32(fb_info + l::FramebufferCreateInfo_attachmentCount.x86, 1);
    put32(fb_info + l::FramebufferCreateInfo_pAttachments.x86, STRUCT_ADDR + 0x280);
    put32(fb_info + l::FramebufferCreateInfo_width.x86, size);
    put32(fb_info + l::FramebufferCreateInfo_height.x86, size);
    put32(fb_info + l::FramebufferCreateInfo_layers.x86, 1);
    ASSERT_EQ(call({dev, fb_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateFramebuffer), VK_SUCCESS);
    const u64 framebuffer = memory_.read_u64(OUT_ADDR).value();
    constexpr GuestAddr pl_info = STRUCT_ADDR + 0x2D0;
    clear_at(pl_info, 0x30);
    put32(pl_info, l::PipelineLayoutCreateInfo_type);
    ASSERT_EQ(call({dev, pl_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreatePipelineLayout), VK_SUCCESS);
    const u64 pipeline_layout = memory_.read_u64(OUT_ADDR).value();

    // Graphics pipelines of one vec2 attribute; viewport and scissor dynamic.
    constexpr GuestAddr gp = STRUCT_ADDR + 0x400;
    constexpr GuestAddr stages = gp + 0x100, vi = gp + 0x180, vib = gp + 0x1C0, via = gp + 0x1D0, ia = gp + 0x200;
    constexpr GuestAddr vp = gp + 0x220, rs = gp + 0x240, ms = gp + 0x2A0, cb = gp + 0x2E0, cba = gp + 0x320;
    constexpr GuestAddr dyn = gp + 0x360, dyn_list = gp + 0x380, entry = gp + 0x3F0;
    const auto pipeline = [&](u32 topology, bool restart) -> u64 {
        clear_at(gp, 0x400);
        (void)memory_.write_bytes(entry, reinterpret_cast<const Byte*>("main"), 5);
        for (u32 i = 0; i < 2; ++i) {
            const GuestAddr at = stages + i * l::PipelineShaderStageCreateInfo_size.x86;
            put32(at + l::PipelineShaderStageCreateInfo_sType.x86, l::PipelineShaderStageCreateInfo_type);
            put32(at + l::PipelineShaderStageCreateInfo_stage.x86, i ? l::shader_stage_fragment : l::shader_stage_vertex);
            put64(at + l::PipelineShaderStageCreateInfo_module.x86, i ? fs : vs);
            put32(at + l::PipelineShaderStageCreateInfo_pName.x86, entry);
        }
        put32(vi + l::PipelineVertexInputStateCreateInfo_sType.x86, l::VertexInputStateCreateInfo_type);
        put32(vi + l::PipelineVertexInputStateCreateInfo_vertexBindingDescriptionCount.x86, 1);
        put32(vi + l::PipelineVertexInputStateCreateInfo_pVertexBindingDescriptions.x86, vib);
        put32(vi + l::PipelineVertexInputStateCreateInfo_vertexAttributeDescriptionCount.x86, 1);
        put32(vi + l::PipelineVertexInputStateCreateInfo_pVertexAttributeDescriptions.x86, via);
        put32(vib + l::VertexInputBindingDescription_stride.x86, 8);
        put32(vib + l::VertexInputBindingDescription_inputRate.x86, l::input_rate_vertex);
        put32(via + l::VertexInputAttributeDescription_format.x86, l::vkformat_r32g32_sfloat);
        put32(ia + l::PipelineInputAssemblyStateCreateInfo_sType.x86, l::InputAssemblyStateCreateInfo_type);
        put32(ia + l::PipelineInputAssemblyStateCreateInfo_topology.x86, topology);
        put32(ia + l::PipelineInputAssemblyStateCreateInfo_primitiveRestartEnable.x86, restart ? 1u : 0u);
        put32(vp + l::PipelineViewportStateCreateInfo_sType.x86, l::ViewportStateCreateInfo_type);
        put32(vp + l::PipelineViewportStateCreateInfo_viewportCount.x86, 1);
        put32(vp + l::PipelineViewportStateCreateInfo_scissorCount.x86, 1);
        put32(rs + l::PipelineRasterizationStateCreateInfo_sType.x86, l::RasterizationStateCreateInfo_type);
        put32(rs + l::PipelineRasterizationStateCreateInfo_cullMode.x86, l::cull_none);
        putf(rs + l::PipelineRasterizationStateCreateInfo_lineWidth.x86, 1.0f);
        put32(ms + l::PipelineMultisampleStateCreateInfo_sType.x86, l::MultisampleStateCreateInfo_type);
        put32(ms + l::PipelineMultisampleStateCreateInfo_rasterizationSamples.x86, l::sample_1);
        put32(cb + l::PipelineColorBlendStateCreateInfo_sType.x86, l::ColorBlendStateCreateInfo_type);
        put32(cb + l::PipelineColorBlendStateCreateInfo_attachmentCount.x86, 1);
        put32(cb + l::PipelineColorBlendStateCreateInfo_pAttachments.x86, cba);
        put32(cba + l::PipelineColorBlendAttachmentState_colorWriteMask.x86, 0xF);
        put32(dyn + l::PipelineDynamicStateCreateInfo_sType.x86, l::DynamicStateCreateInfo_type);
        put32(dyn + l::PipelineDynamicStateCreateInfo_dynamicStateCount.x86, 2);
        put32(dyn + l::PipelineDynamicStateCreateInfo_pDynamicStates.x86, dyn_list);
        put32(dyn_list, l::dynamic_viewport);
        put32(dyn_list + 4, l::dynamic_scissor);
        put32(gp + l::GraphicsPipelineCreateInfo_sType.x86, l::GraphicsPipelineCreateInfo_type);
        put32(gp + l::GraphicsPipelineCreateInfo_stageCount.x86, 2);
        put32(gp + l::GraphicsPipelineCreateInfo_pStages.x86, stages);
        put32(gp + l::GraphicsPipelineCreateInfo_pVertexInputState.x86, vi);
        put32(gp + l::GraphicsPipelineCreateInfo_pInputAssemblyState.x86, ia);
        put32(gp + l::GraphicsPipelineCreateInfo_pViewportState.x86, vp);
        put32(gp + l::GraphicsPipelineCreateInfo_pRasterizationState.x86, rs);
        put32(gp + l::GraphicsPipelineCreateInfo_pMultisampleState.x86, ms);
        put32(gp + l::GraphicsPipelineCreateInfo_pColorBlendState.x86, cb);
        put32(gp + l::GraphicsPipelineCreateInfo_pDynamicState.x86, dyn);
        put64(gp + l::GraphicsPipelineCreateInfo_layout.x86, pipeline_layout);
        put64(gp + l::GraphicsPipelineCreateInfo_renderPass.x86, pass);
        put32(gp + l::GraphicsPipelineCreateInfo_basePipelineIndex.x86, ~0u);
        if (const u32 r = call({dev, 0, 0, 1, gp, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateGraphicsPipelines); r != VK_SUCCESS) {
            ADD_FAILURE() << "vkCreateGraphicsPipelines returned " << static_cast<i32>(r);
            return 0;
        }
        return memory_.read_u64(OUT_ADDR).value();
    };
    const u64 strip = pipeline(l::topology_triangle_strip, false);
    const u64 restart_strip = pipeline(l::topology_triangle_strip, true);
    const u64 list = pipeline(l::topology_triangle_list, false);
    const u64 fan = pipeline(l::topology_triangle_fan, false);
    ASSERT_TRUE(strip && restart_strip && list && fan);

    // A compute pipeline of local size 4 x 2 x 1 and no resources.
    constexpr GuestAddr cp_info = STRUCT_ADDR + 0x900;
    clear_at(cp_info, 0x100);
    put32(cp_info, l::ComputePipelineCreateInfo_type);
    put64(cp_info + l::ComputePipelineCreateInfo_layout.x86, pipeline_layout);
    put32(cp_info + l::ComputePipelineCreateInfo_layout.x86 + 16, ~0u);  // basePipelineIndex
    const GuestAddr cstage = cp_info + l::ComputePipelineCreateInfo_stage.x86;
    put32(cstage, l::PipelineShaderStageCreateInfo_type);
    put32(cstage + l::PipelineShaderStageCreateInfo_stage.x86, l::shader_stage_compute);
    put64(cstage + l::PipelineShaderStageCreateInfo_module.x86, cs);
    put32(cstage + l::PipelineShaderStageCreateInfo_pName.x86, entry);
    ASSERT_EQ(call({dev, 0, 0, 1, cp_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateComputePipelines), VK_SUCCESS);
    const u64 compute = memory_.read_u64(OUT_ADDR).value();

    // Vertex, index, indirect and result buffers in one host-visible allocation.
    const u64 host = allocate_memory(8192);
    const GuestAddr mapped = map_memory(host, 0, 8192);
    ASSERT_NE(mapped, 0u);
    const u64 vertices = create_buffer(1024, l::buffer_vertex_usage);
    const u64 indices = create_buffer(256, l::buffer_index_usage);
    const u64 indirect = create_buffer(256, l::buffer_indirect);
    const u64 copied = create_buffer(512, l::buffer_transfer_dst);
    ASSERT_TRUE(vertices && indices && indirect && copied);
    ASSERT_TRUE(bind_buffer(vertices, host, 0) && bind_buffer(indices, host, 1024) &&
                bind_buffer(indirect, host, 1280) && bind_buffer(copied, host, 2048));
    // 0-3: the whole target as a two-triangle strip; 4-5 inside it.
    const std::array<std::array<float, 2>, 6> positions{{{-1, -1}, {1, -1}, {-1, 1}, {1, 1}, {0, 0}, {0.5f, 0.5f}}};
    for (u32 i = 0; i < positions.size(); ++i) {
        putf(mapped + i * 8, positions[i][0]);
        putf(mapped + i * 8 + 4, positions[i][1]);
    }
    const u16 restart_indices[8] = {0, 1, 2, 3, 0xFFFF, 0, 1, 2};
    (void)memory_.write_bytes(mapped + 1024, reinterpret_cast<const Byte*>(restart_indices), sizeof(restart_indices));
    const u32 draw_command[4] = {3, 2, 0, 0};      // VkDrawIndirectCommand
    const u32 dispatch_command[3] = {1, 2, 3};     // VkDispatchIndirectCommand
    (void)memory_.write_bytes(mapped + 1280, reinterpret_cast<const Byte*>(draw_command), sizeof(draw_command));
    (void)memory_.write_bytes(mapped + 1280 + 16, reinterpret_cast<const Byte*>(dispatch_command),
                              sizeof(dispatch_command));

    // Pool A: every Vulkan 1.2 statistic, three queries. Pool B: input
    // assembly vertices and compute invocations only (bits 0 and 10).
    constexpr u32 all = (l::statistic_cs_invocations << 1) - 1;
    const auto create_pool = [&](u32 statistics, u32 count) -> u64 {
        constexpr GuestAddr qp_info = STRUCT_ADDR + 0xC00;
        clear_at(qp_info, 0x20);
        put32(qp_info + l::QueryPoolCreateInfo_sType.x86, l::QueryPoolCreateInfo_type);
        put32(qp_info + l::QueryPoolCreateInfo_queryType.x86, l::query_type_statistics);
        put32(qp_info + l::QueryPoolCreateInfo_queryCount.x86, count);
        put32(qp_info + l::QueryPoolCreateInfo_pipelineStatistics.x86, statistics);
        if (call({dev, qp_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateQueryPool) != VK_SUCCESS) return 0;
        return memory_.read_u64(OUT_ADDR).value();
    };
    const u64 pool_a = create_pool(all, 3);
    const u64 pool_b = create_pool(l::statistic_ia_vertices | l::statistic_cs_invocations, 1);
    ASSERT_TRUE(pool_a && pool_b);

    const u64 command_pool = create_command_pool();
    const auto begin = [&](u32 command) {
        clear_at(STRUCT_ADDR + 0xB80, 0x20);
        put32(STRUCT_ADDR + 0xB80, l::CommandBufferBeginInfo_type);
        return call({command, STRUCT_ADDR + 0xB80}, &VulkanManager::impl_vkBeginCommandBuffer);
    };
    ASSERT_EQ(call({dev, 0, 0, OUT_ADDR}, &VulkanManager::impl_vkGetDeviceQueue), VK_SUCCESS);
    const u32 queue = read_u32(OUT_ADDR);
    const auto submit = [&](u32 command) {
        constexpr GuestAddr commands = STRUCT_ADDR + 0xB00, info = STRUCT_ADDR + 0xB20;
        put32(commands, command);
        clear_at(info, 0x40);
        put32(info, l::SubmitInfo_type);
        put32(info + l::SubmitInfo_commandBufferCount.x86, 1);
        put32(info + l::SubmitInfo_pCommandBuffers.x86, commands);
        ASSERT_EQ(call({queue, 1, info, 0, 0}, &VulkanManager::impl_vkQueueSubmit), VK_SUCCESS);
        ASSERT_EQ(call({queue}, &VulkanManager::impl_vkQueueWaitIdle), VK_SUCCESS);
    };

    // PRECISE is for occlusion queries only (VUID-vkCmdBeginQuery-queryType-00800).
    const u32 precise = static_cast<u32>(allocate_command_buffer(command_pool));
    ASSERT_EQ(begin(precise), VK_SUCCESS);
    (void)call({precise, lo(pool_a), hi(pool_a), 0, l::query_control_precise}, &VulkanManager::impl_vkCmdBeginQuery);
    EXPECT_NE(call({precise}, &VulkanManager::impl_vkEndCommandBuffer), VK_SUCCESS);

    const u32 command = static_cast<u32>(allocate_command_buffer(command_pool));
    ASSERT_EQ(begin(command), VK_SUCCESS);
    (void)call({command, lo(pool_a), hi(pool_a), 0, 3}, &VulkanManager::impl_vkCmdResetQueryPool);
    (void)call({command, lo(pool_b), hi(pool_b), 0, 1}, &VulkanManager::impl_vkCmdResetQueryPool);
    constexpr GuestAddr clears = STRUCT_ADDR + 0x940, rp_begin = STRUCT_ADDR + 0x960;
    clear_at(clears, 16);
    clear_at(rp_begin, 0x40);
    put32(rp_begin + l::RenderPassBeginInfo_sType.x86, l::RenderPassBeginInfo_type);
    put64(rp_begin + l::RenderPassBeginInfo_renderPass.x86, pass);
    put64(rp_begin + l::RenderPassBeginInfo_framebuffer.x86, framebuffer);
    put32(rp_begin + l::RenderPassBeginInfo_renderArea.x86 + l::Rect2D_extent.x86 + l::Extent2D_width.x86, size);
    put32(rp_begin + l::RenderPassBeginInfo_renderArea.x86 + l::Rect2D_extent.x86 + l::Extent2D_height.x86, size);
    put32(rp_begin + l::RenderPassBeginInfo_clearValueCount.x86, 1);
    put32(rp_begin + l::RenderPassBeginInfo_pClearValues.x86, clears);
    (void)call({command, rp_begin, l::subpass_inline}, &VulkanManager::impl_vkCmdBeginRenderPass);
    constexpr GuestAddr viewport = STRUCT_ADDR + 0x9C0, full = STRUCT_ADDR + 0x9E0, empty = STRUCT_ADDR + 0x9F0;
    putf(viewport, 0); putf(viewport + 4, 0); putf(viewport + 8, size); putf(viewport + 12, size);
    putf(viewport + 16, 0); putf(viewport + 20, 1);
    put32(full, 0); put32(full + 4, 0); put32(full + 8, size); put32(full + 12, size);
    clear_at(empty, 16);  // a 0x0 scissor: primitives are assembled and clipped, no fragment is shaded
    (void)call({command, 0, 1, viewport}, &VulkanManager::impl_vkCmdSetViewport);
    constexpr GuestAddr vb_list = STRUCT_ADDR + 0xA00, vb_offsets = STRUCT_ADDR + 0xA10;
    put64(vb_list, vertices);
    put64(vb_offsets, 0);
    (void)call({command, 0, 1, vb_list, vb_offsets}, &VulkanManager::impl_vkCmdBindVertexBuffers);
    (void)call({command, lo(indices), hi(indices), 0, 0, l::index_type_uint16}, &VulkanManager::impl_vkCmdBindIndexBuffer);
    const auto bind = [&](u64 p) {
        (void)call({command, l::bind_graphics, lo(p), hi(p)}, &VulkanManager::impl_vkCmdBindPipeline);
    };
    ASSERT_EQ(call({command, lo(pool_a), hi(pool_a), 0, 0}, &VulkanManager::impl_vkCmdBeginQuery), VK_SUCCESS);
    // a. Strip of 4 over the whole target: 4 vertices, 2 triangles, every
    //    one of the 256 pixel centres shaded once (two triangles sharing an
    //    edge sample each point once, spec "Polygon Rasterization").
    bind(strip);
    (void)call({command, 0, 1, full}, &VulkanManager::impl_vkCmdSetScissor);
    (void)call({command, 4, 1, 0, 0}, &VulkanManager::impl_vkCmdDraw);
    (void)call({command, 0, 1, empty}, &VulkanManager::impl_vkCmdSetScissor);
    // b. List of 6 x 3 instances: 18 vertices, 6 triangles.
    bind(list);
    (void)call({command, 6, 3, 0, 0}, &VulkanManager::impl_vkCmdDraw);
    // c. Indirect list {3, 2}: 6 vertices, 2 triangles.
    (void)call({command, lo(indirect), hi(indirect), 0, 0, 1, 16}, &VulkanManager::impl_vkCmdDrawIndirect);
    // d. Restart strip {0,1,2,3,R,0,1,2}: 7 vertices (the restart index is
    //    none), strips of 4 and 3: 2 + 1 triangles.
    bind(restart_strip);
    (void)call({command, 8, 1, 0, 0, 0}, &VulkanManager::impl_vkCmdDrawIndexed);
    // e. Fan of 5: 5 vertices, 3 triangles.
    bind(fan);
    (void)call({command, 5, 1, 0, 0}, &VulkanManager::impl_vkCmdDraw);
    (void)call({command, lo(pool_a), hi(pool_a), 0}, &VulkanManager::impl_vkCmdEndQuery);
    (void)call({command}, &VulkanManager::impl_vkCmdEndRenderPass);
    // Pool B: dispatch (2,3,1) and indirect (1,2,3) of 8 invocations a group.
    (void)call({command, lo(pool_b), hi(pool_b), 0, 0}, &VulkanManager::impl_vkCmdBeginQuery);
    (void)call({command, l::bind_compute, lo(compute), hi(compute)}, &VulkanManager::impl_vkCmdBindPipeline);
    (void)call({command, 2, 3, 1}, &VulkanManager::impl_vkCmdDispatch);
    (void)call({command, lo(indirect), hi(indirect), 16, 0}, &VulkanManager::impl_vkCmdDispatchIndirect);
    (void)call({command, lo(pool_b), hi(pool_b), 0}, &VulkanManager::impl_vkCmdEndQuery);
    ASSERT_EQ(call({command}, &VulkanManager::impl_vkEndCommandBuffer), VK_SUCCESS);

    // Expected, in VkQueryPipelineStatisticFlagBits order.
    constexpr u64 ia_vertices = 4 + 18 + 6 + 7 + 5, ia_primitives = 2 + 6 + 2 + 3 + 3;
    constexpr u64 fragments = size * size;
    constexpr u64 cs_invocations = (2 * 3 * 1 + 1 * 2 * 3) * 8;
    const auto check_a = [&](const u64* v) {
        EXPECT_EQ(v[0], ia_vertices) << "INPUT_ASSEMBLY_VERTICES";
        EXPECT_EQ(v[1], ia_primitives) << "INPUT_ASSEMBLY_PRIMITIVES";
        // Every vertex shaded at least once; the restart draw's repeated
        // indices 0,1,2 may reuse their shading (4..7 for it).
        EXPECT_GE(v[2], ia_vertices - 3) << "VERTEX_SHADER_INVOCATIONS";
        EXPECT_LE(v[2], ia_vertices) << "VERTEX_SHADER_INVOCATIONS";
        EXPECT_EQ(v[3], 0u) << "GEOMETRY_SHADER_INVOCATIONS (no geometry stage)";
        EXPECT_EQ(v[4], 0u) << "GEOMETRY_SHADER_PRIMITIVES";
        EXPECT_EQ(v[5], ia_primitives) << "CLIPPING_INVOCATIONS: every primitive reaches the clipper";
        EXPECT_GE(v[6], ia_primitives) << "CLIPPING_PRIMITIVES: one or more for each primitive inside the volume";
        EXPECT_EQ(v[7], fragments) << "FRAGMENT_SHADER_INVOCATIONS";
        EXPECT_EQ(v[8], 0u) << "TESSELLATION_CONTROL_SHADER_PATCHES (no tessellation)";
        EXPECT_EQ(v[9], 0u) << "TESSELLATION_EVALUATION_SHADER_INVOCATIONS";
        EXPECT_EQ(v[10], 0u) << "COMPUTE_SHADER_INVOCATIONS (no dispatch in the query)";
    };
    constexpr GuestAddr results = STRUCT_ADDR + 0xD00;
    // Twice: a resubmitted buffer counts afresh.
    for (u32 round = 0; round < 2; ++round) {
        SCOPED_TRACE(round);
        submit(command);
        // 64-bit with availability: 11 values then 1, stride 12 * 8.
        clear_at(results, 0x200);
        ASSERT_EQ(call({dev, lo(pool_a), hi(pool_a), 0, 1, 96, results, 96, 0,
                        l::query_result_64 | l::query_result_availability | l::query_result_wait},
                       &VulkanManager::impl_vkGetQueryPoolResults), VK_SUCCESS);
        std::array<u64, 12> wide{};
        for (u32 i = 0; i < wide.size(); ++i) wide[i] = memory_.read_u64(results + i * 8).value();
        check_a(wide.data());
        EXPECT_EQ(wide[11], 1u) << "available";
    }
    // 32-bit without availability: 11 words.
    (void)memory_.write_bytes(results, std::vector<u8>(0x100, 0xEE).data(), 0x100);
    ASSERT_EQ(call({dev, lo(pool_a), hi(pool_a), 0, 1, 44, results, 44, 0, 0}, &VulkanManager::impl_vkGetQueryPoolResults),
              VK_SUCCESS);
    std::array<u64, 11> narrow{};
    for (u32 i = 0; i < narrow.size(); ++i) narrow[i] = read_u32(results + i * 4);
    check_a(narrow.data());
    EXPECT_EQ(read_u32(results + 44), 0xEEEEEEEEu) << "nothing past the 11 values";
    // Queries 1 and 2 were reset and never ended: NOT_READY, availability 0;
    // without PARTIAL their values are not written, with it they are 0.
    (void)memory_.write_bytes(results, std::vector<u8>(0x200, 0xEE).data(), 0x200);
    EXPECT_EQ(call({dev, lo(pool_a), hi(pool_a), 0, 3, 3 * 96, results, 96, 0,
                    l::query_result_64 | l::query_result_availability},
                   &VulkanManager::impl_vkGetQueryPoolResults), l::not_ready);
    EXPECT_EQ(memory_.read_u64(results + 11 * 8).value(), 1u) << "query 0 available";
    EXPECT_EQ(memory_.read_u64(results + 96).value(), 0xEEEEEEEEEEEEEEEEull) << "query 1 values untouched";
    EXPECT_EQ(memory_.read_u64(results + 96 + 11 * 8).value(), 0u) << "query 1 unavailable";
    EXPECT_EQ(call({dev, lo(pool_a), hi(pool_a), 1, 1, 96, results, 96, 0,
                    l::query_result_64 | l::query_result_availability | l::query_result_partial},
                   &VulkanManager::impl_vkGetQueryPoolResults), l::not_ready);
    for (u32 i = 0; i < 11; ++i) EXPECT_EQ(memory_.read_u64(results + i * 8).value(), 0u) << "partial value " << i;
    EXPECT_EQ(memory_.read_u64(results + 11 * 8).value(), 0u);
    // Pool B (bits 0 and 10), 32-bit with availability: {0, 96, 1}.
    ASSERT_EQ(call({dev, lo(pool_b), hi(pool_b), 0, 1, 12, results, 12, 0, l::query_result_availability},
                   &VulkanManager::impl_vkGetQueryPoolResults), VK_SUCCESS);
    EXPECT_EQ(read_u32(results), 0u) << "INPUT_ASSEMBLY_VERTICES: no draw in the query";
    EXPECT_EQ(read_u32(results + 4), cs_invocations) << "COMPUTE_SHADER_INVOCATIONS";
    EXPECT_EQ(read_u32(results + 8), 1u);
    // A stride that cannot hold a query's values and availability is refused
    // (VUID-vkGetQueryPoolResults-stride-08993).
    EXPECT_EQ(call({dev, lo(pool_a), hi(pool_a), 0, 2, 2 * 96, results, 88, 0,
                    l::query_result_64 | l::query_result_availability},
                   &VulkanManager::impl_vkGetQueryPoolResults), l::validation_failed);

    // vkCmdCopyQueryPoolResults: pool A query 0 (64-bit, availability) at 0,
    // pool B (32-bit, availability) at 256.
    const std::vector<u8> marks(512, 0xEE);
    ASSERT_TRUE(memory_.write_bytes(mapped + 2048, marks.data(), marks.size()).is_ok());
    const u32 copy = static_cast<u32>(allocate_command_buffer(command_pool));
    ASSERT_EQ(begin(copy), VK_SUCCESS);
    (void)call({copy, lo(pool_a), hi(pool_a), 0, 1, lo(copied), hi(copied), 0, 0, 96, 0,
                l::query_result_64 | l::query_result_availability | l::query_result_wait},
               &VulkanManager::impl_vkCmdCopyQueryPoolResults);
    (void)call({copy, lo(pool_b), hi(pool_b), 0, 1, lo(copied), hi(copied), 256, 0, 12, 0,
                l::query_result_availability}, &VulkanManager::impl_vkCmdCopyQueryPoolResults);
    ASSERT_EQ(call({copy}, &VulkanManager::impl_vkEndCommandBuffer), VK_SUCCESS);
    submit(copy);
    std::array<u64, 12> copied_a{};
    for (u32 i = 0; i < copied_a.size(); ++i) copied_a[i] = memory_.read_u64(mapped + 2048 + i * 8).value();
    check_a(copied_a.data());
    EXPECT_EQ(copied_a[11], 1u);
    EXPECT_EQ(memory_.read_u64(mapped + 2048 + 96).value(), 0xEEEEEEEEEEEEEEEEull) << "past the copy";
    EXPECT_EQ(read_u32(mapped + 2048 + 256), 0u);
    EXPECT_EQ(read_u32(mapped + 2048 + 260), cs_invocations);
    EXPECT_EQ(read_u32(mapped + 2048 + 264), 1u);

    // vkCmdResetQueryPool makes the query unavailable again.
    const u32 reset = static_cast<u32>(allocate_command_buffer(command_pool));
    ASSERT_EQ(begin(reset), VK_SUCCESS);
    (void)call({reset, lo(pool_a), hi(pool_a), 0, 1}, &VulkanManager::impl_vkCmdResetQueryPool);
    ASSERT_EQ(call({reset}, &VulkanManager::impl_vkEndCommandBuffer), VK_SUCCESS);
    submit(reset);
    EXPECT_EQ(call({dev, lo(pool_a), hi(pool_a), 0, 1, 96, results, 96, 0,
                    l::query_result_64 | l::query_result_availability},
                   &VulkanManager::impl_vkGetQueryPoolResults), l::not_ready);
    EXPECT_EQ(memory_.read_u64(results + 11 * 8).value(), 0u);
}

TEST_F(VulkanManagerTest, TransfersCopyLayersVolumesBlocksAndDepthCodecs) {
    namespace l = vulkan_instance_layout;
    if (!::vitreo::graphics::MetalDevice::instance().available()) GTEST_SKIP() << "no Metal device";
    ASSERT_TRUE(create_device());
    auto m = make_marshaler();
    const auto call = [&](std::vector<u32> args, auto method) {
        set_args(std::move(args));
        (mgr_.*method)(m);
        return return_value();
    };
    const auto lo = [](u64 h) { return static_cast<u32>(h); };
    const auto hi = [](u64 h) { return static_cast<u32>(h >> 32); };
    const u32 dev = static_cast<u32>(device_handle_);
    std::vector<u8> zero(0x400, 0);
    const auto put32 = [&](GuestAddr at, u32 v) { (void)memory_.write_u32(at, v); };
    const u64 device_memory = allocate_memory(4ull << 20, 0, 0);
    u64 cursor = 0;
    const auto image = [&](u32 type, u32 format, u32 w, u32 h, u32 d, u32 mips, u32 layers, u32 usage) -> u64 {
        (void)memory_.write_bytes(STRUCT_ADDR, zero.data(), 0x80);
        put32(STRUCT_ADDR + l::ImageCreateInfo_sType.x86, l::ImageCreateInfo_type);
        put32(STRUCT_ADDR + l::ImageCreateInfo_imageType.x86, type);
        put32(STRUCT_ADDR + l::ImageCreateInfo_format.x86, format);
        put32(STRUCT_ADDR + l::ImageCreateInfo_extent.x86 + l::Extent3D_width.x86, w);
        put32(STRUCT_ADDR + l::ImageCreateInfo_extent.x86 + l::Extent3D_height.x86, h);
        put32(STRUCT_ADDR + l::ImageCreateInfo_extent.x86 + l::Extent3D_depth.x86, d);
        put32(STRUCT_ADDR + l::ImageCreateInfo_mipLevels.x86, mips);
        put32(STRUCT_ADDR + l::ImageCreateInfo_arrayLayers.x86, layers);
        put32(STRUCT_ADDR + l::ImageCreateInfo_samples.x86, l::sample_1);
        put32(STRUCT_ADDR + l::ImageCreateInfo_tiling.x86, l::tiling_optimal);
        put32(STRUCT_ADDR + l::ImageCreateInfo_usage.x86, usage | l::image_transfer_src | l::image_transfer_dst);
        if (call({dev, STRUCT_ADDR, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateImage) != VK_SUCCESS) return 0;
        const u64 handle = memory_.read_u64(OUT_ADDR).value();
        (void)call({dev, lo(handle), hi(handle), OUT_ADDR + 0x40}, &VulkanManager::impl_vkGetImageMemoryRequirements);
        const u64 bytes = memory_.read_u64(OUT_ADDR + 0x40).value();
        const u64 align = memory_.read_u64(OUT_ADDR + 0x48).value();
        cursor = (cursor + align - 1) / align * align;
        if (!bind_image(handle, device_memory, cursor)) return 0;
        cursor += bytes;
        return handle;
    };
    const u64 array = image(l::image_type_2d, l::vkformat_r8g8b8a8_unorm, 4, 4, 1, 2, 3, l::image_sampled);
    const u64 volume = image(l::image_type_3d, l::vkformat_r8g8b8a8_unorm, 4, 4, 4, 1, 1, l::image_sampled);
    const u64 blocks = image(l::image_type_2d, l::vkformat_bc1_rgb_unorm_block, 8, 8, 1, 1, 1, l::image_sampled);
    const u64 depth = image(l::image_type_2d, l::vkformat_d24_unorm_s8_uint, 4, 4, 1, 1, 1, l::image_depth_attachment);
    const u64 array_copy = image(l::image_type_2d, l::vkformat_r8g8b8a8_unorm, 4, 4, 1, 1, 2, l::image_sampled);
    ASSERT_TRUE(array && volume && blocks && depth && array_copy);

    const u64 host = allocate_memory(16384);
    const GuestAddr mapped = map_memory(host, 0, 16384);
    const u64 staging = create_buffer(16384, l::buffer_transfer_src | l::buffer_transfer_dst);
    ASSERT_TRUE(mapped && staging && bind_buffer(staging, host, 0));
    // Uploads: array mip 0 layers 0-2 at 0 (3 x 64 bytes), volume at 256
    // (4 x 64), BC1 at 512 (4 blocks), depth words at 640, stencil at 704.
    for (u32 i = 0; i < 48; ++i) put32(mapped + i * 4, 0x01000000u * (i / 16) + i);
    for (u32 i = 0; i < 64; ++i) put32(mapped + 256 + i * 4, 0xA0000000u + i);
    for (u32 i = 0; i < 8; ++i) put32(mapped + 512 + i * 4, 0xBC000000u + i);
    const u32 depth_words[4] = {0, 0x7FFFFF, 0xFFFFFF, 12345};
    for (u32 i = 0; i < 16; ++i) put32(mapped + 640 + i * 4, depth_words[i % 4]);
    for (u32 i = 0; i < 16; ++i) (void)memory_.write_u8(mapped + 704 + i, static_cast<u8>(i * 7));

    constexpr GuestAddr region = STRUCT_ADDR + 0x200;
    const auto region_at = [&](u32 index, u64 offset, u32 aspect, u32 mip, u32 layer, u32 layers, u32 x, u32 y, u32 z,
                               u32 w, u32 h, u32 d) {
        const GuestAddr at = region + index * l::BufferImageCopy_size.x86;
        (void)memory_.write_bytes(at, zero.data(), l::BufferImageCopy_size.x86);
        (void)memory_.write_u64(at + l::BufferImageCopy_bufferOffset.x86, offset);
        const GuestAddr sub = at + l::BufferImageCopy_imageSubresource.x86;
        put32(sub + l::ImageSubresourceLayers_aspectMask.x86, aspect);
        put32(sub + l::ImageSubresourceLayers_mipLevel.x86, mip);
        put32(sub + l::ImageSubresourceLayers_baseArrayLayer.x86, layer);
        put32(sub + l::ImageSubresourceLayers_layerCount.x86, layers);
        const GuestAddr o = at + l::BufferImageCopy_imageOffset.x86;
        put32(o + l::Offset3D_x.x86, x);
        put32(o + l::Offset3D_y.x86, y);
        put32(o + l::Offset3D_z.x86, z);
        const GuestAddr e = at + l::BufferImageCopy_imageExtent.x86;
        put32(e + l::Extent3D_width.x86, w);
        put32(e + l::Extent3D_height.x86, h);
        put32(e + l::Extent3D_depth.x86, d);
    };
    const u32 command = static_cast<u32>(allocate_command_buffer(create_command_pool()));
    constexpr GuestAddr begin_info = STRUCT_ADDR + 0x100;
    (void)memory_.write_bytes(begin_info, zero.data(), 0x20);
    put32(begin_info, l::CommandBufferBeginInfo_type);
    ASSERT_EQ(call({command, begin_info}, &VulkanManager::impl_vkBeginCommandBuffer), VK_SUCCESS);
    const auto to_image = [&](u64 img, u32 count) {
        (void)call({command, lo(staging), hi(staging), lo(img), hi(img), l::layout_transfer_dst, count, region},
                   &VulkanManager::impl_vkCmdCopyBufferToImage);
    };
    const auto to_buffer = [&](u64 img, u32 count) {
        full_barrier(command);
        (void)call({command, lo(img), hi(img), l::layout_transfer_src, lo(staging), hi(staging), count, region},
                   &VulkanManager::impl_vkCmdCopyImageToBuffer);
    };
    region_at(0, 0, l::aspect_color, 0, 0, 3, 0, 0, 0, 4, 4, 1);
    to_image(array, 1);
    region_at(0, 256, l::aspect_color, 0, 0, 1, 0, 0, 0, 4, 4, 4);
    to_image(volume, 1);
    region_at(0, 512, l::aspect_color, 0, 0, 1, 0, 0, 0, 8, 8, 1);
    to_image(blocks, 1);
    region_at(0, 640, l::aspect_depth, 0, 0, 1, 0, 0, 0, 4, 4, 1);
    region_at(1, 704, l::aspect_stencil, 0, 0, 1, 0, 0, 0, 4, 4, 1);
    to_image(depth, 2);
    // Image copy: array layers 1-2 into array_copy layers 0-1.
    constexpr GuestAddr image_region = STRUCT_ADDR + 0x300;
    (void)memory_.write_bytes(image_region, zero.data(), l::ImageCopy_size.x86);
    for (const auto [sub, layer] : {std::pair{l::ImageCopy_srcSubresource.x86, 1u}, std::pair{l::ImageCopy_dstSubresource.x86, 0u}}) {
        put32(image_region + sub + l::ImageSubresourceLayers_aspectMask.x86, l::aspect_color);
        put32(image_region + sub + l::ImageSubresourceLayers_baseArrayLayer.x86, layer);
        put32(image_region + sub + l::ImageSubresourceLayers_layerCount.x86, 2);
    }
    put32(image_region + l::ImageCopy_extent.x86 + l::Extent3D_width.x86, 4);
    put32(image_region + l::ImageCopy_extent.x86 + l::Extent3D_height.x86, 4);
    put32(image_region + l::ImageCopy_extent.x86 + l::Extent3D_depth.x86, 1);
    full_barrier(command);
    (void)call({command, lo(array), hi(array), l::layout_transfer_src, lo(array_copy), hi(array_copy),
                l::layout_transfer_dst, 1, image_region}, &VulkanManager::impl_vkCmdCopyImage);
    // Downloads into 4096+: array_copy layer 1 (= array layer 2) at 4096,
    // volume z = 2 at 4160, blocks at 4224, depth at 4288, stencil at 4352.
    region_at(0, 4096, l::aspect_color, 0, 1, 1, 0, 0, 0, 4, 4, 1);
    to_buffer(array_copy, 1);
    region_at(0, 4160, l::aspect_color, 0, 0, 1, 0, 0, 2, 4, 4, 1);
    to_buffer(volume, 1);
    region_at(0, 4224, l::aspect_color, 0, 0, 1, 0, 0, 0, 8, 8, 1);
    to_buffer(blocks, 1);
    region_at(0, 4288, l::aspect_depth, 0, 0, 1, 0, 0, 0, 4, 4, 1);
    region_at(1, 4352, l::aspect_stencil, 0, 0, 1, 0, 0, 0, 4, 4, 1);
    to_buffer(depth, 2);
    // Clear the depth aspect to 0.5 (stencil kept) and read it again at 4416.
    constexpr GuestAddr clear_value = STRUCT_ADDR + 0x380, range = STRUCT_ADDR + 0x390;
    const float half = 0.5f;
    (void)memory_.write_bytes(clear_value, reinterpret_cast<const Byte*>(&half), 4);
    put32(clear_value + 4, 0);
    (void)memory_.write_bytes(range, zero.data(), 0x20);
    put32(range + l::ImageSubresourceRange_aspectMask.x86, l::aspect_depth);
    put32(range + l::ImageSubresourceRange_levelCount.x86, 1);
    put32(range + l::ImageSubresourceRange_layerCount.x86, 1);
    (void)call({command, lo(depth), hi(depth), l::layout_transfer_dst, clear_value, 1, range},
               &VulkanManager::impl_vkCmdClearDepthStencilImage);
    region_at(0, 4416, l::aspect_depth, 0, 0, 1, 0, 0, 0, 4, 4, 1);
    region_at(1, 4480, l::aspect_stencil, 0, 0, 1, 0, 0, 0, 4, 4, 1);
    to_buffer(depth, 2);
    ASSERT_EQ(call({command}, &VulkanManager::impl_vkEndCommandBuffer), VK_SUCCESS);
    ASSERT_EQ(call({dev, 0, 0, OUT_ADDR}, &VulkanManager::impl_vkGetDeviceQueue), VK_SUCCESS);
    const u32 queue = read_u32(OUT_ADDR);
    constexpr GuestAddr commands = STRUCT_ADDR + 0x3C0, submit = STRUCT_ADDR + 0x3E0;
    put32(commands, command);
    (void)memory_.write_bytes(submit, zero.data(), 0x40);
    put32(submit, l::SubmitInfo_type);
    put32(submit + l::SubmitInfo_commandBufferCount.x86, 1);
    put32(submit + l::SubmitInfo_pCommandBuffers.x86, commands);
    ASSERT_EQ(call({queue, 1, submit, 0, 0}, &VulkanManager::impl_vkQueueSubmit), VK_SUCCESS);
    ASSERT_EQ(call({queue}, &VulkanManager::impl_vkQueueWaitIdle), VK_SUCCESS);

    for (u32 i = 0; i < 16; ++i) EXPECT_EQ(read_u32(mapped + 4096 + i * 4), 0x02000000u + 32 + i) << "array layer 2";
    for (u32 i = 0; i < 16; ++i) EXPECT_EQ(read_u32(mapped + 4160 + i * 4), 0xA0000000u + 32 + i) << "volume z 2";
    for (u32 i = 0; i < 8; ++i) EXPECT_EQ(read_u32(mapped + 4224 + i * 4), 0xBC000000u + i) << "BC1 blocks";
    for (u32 i = 0; i < 16; ++i) {
        EXPECT_EQ(read_u32(mapped + 4288 + i * 4) & 0xFFFFFFu, depth_words[i % 4]) << "D24 depth round trip " << i;
        EXPECT_EQ(memory_.read_u8(mapped + 4352 + i).value(), static_cast<u8>(i * 7)) << "stencil " << i;
        const u32 cleared = read_u32(mapped + 4416 + i * 4) & 0xFFFFFFu;
        EXPECT_TRUE(cleared == 0x800000u || cleared == 0x7FFFFFu) << "0.5 as unorm24: " << std::hex << cleared;
        EXPECT_EQ(memory_.read_u8(mapped + 4480 + i).value(), static_cast<u8>(i * 7)) << "stencil kept " << i;
    }
}

// A shader reads the stencil aspect of a combined depth/stencil image as an
// unsigned integer in the RED component, (S, 0, 0, 1) before the view's own
// component mapping (Vulkan spec, "Conversion to RGBA"), and the depth aspect
// of the same image beside it. Neither MUTABLE_FORMAT nor EXTENDED_USAGE is
// involved.
TEST_F(VulkanManagerTest, ShadersReadTheStencilAspectOfADepthStencilImageInRed) {
    namespace l = vulkan_instance_layout;
    if (!::vitreo::graphics::MetalDevice::instance().available()) GTEST_SKIP() << "no Metal device";
    ASSERT_TRUE(create_device());
    ::vitreo::graphics::glsl_compiler_init();
    ::vitreo::graphics::GlslCompileOptions gopts{};
    gopts.vulkan_semantics = true;
    std::vector<u32> spirv;
    ASSERT_TRUE(::vitreo::graphics::compile_glsl_to_spirv(R"(
#version 450
#extension GL_EXT_samplerless_texture_functions : require
layout(local_size_x = 1) in;
layout(std430, set = 0, binding = 0) buffer Out { uvec4 texels[]; } result;
layout(set = 0, binding = 1) uniform utexture2D plain;
layout(set = 0, binding = 2) uniform utexture2D mapped;
layout(set = 0, binding = 3) uniform texture2D depth;
void main() {
    for (int i = 0; i < 16; ++i) {
        const ivec2 at = ivec2(i % 4, i / 4);
        result.texels[3 * i] = texelFetch(plain, at, 0);
        result.texels[3 * i + 1] = texelFetch(mapped, at, 0);
        result.texels[3 * i + 2] = uvec4(texelFetch(depth, at, 0).r * 1000.0 + 0.5);
    }
}
)", ::vitreo::graphics::ShaderStage::Compute, gopts, spirv));
    const u32 dev = static_cast<u32>(device_handle_);
    auto m = make_marshaler();
    const auto call = [&](std::vector<u32> args, auto method) {
        set_args(std::move(args));
        (mgr_.*method)(m);
        return return_value();
    };
    const auto lo = [](u64 h) { return static_cast<u32>(h); };
    const auto hi = [](u64 h) { return static_cast<u32>(h >> 32); };
    const std::vector<u8> zero(0x1000, 0);
    const auto put32 = [&](GuestAddr at, u32 v) { (void)memory_.write_u32(at, v); };
    const auto put64 = [&](GuestAddr at, u64 v) { (void)memory_.write_u64(at, v); };
    // Every structure starts from zero.
    const auto fresh = [&](GuestAddr at, usize bytes) { (void)memory_.write_bytes(at, zero.data(), bytes); };
    const auto created = [&](u32 result) { return result == VK_SUCCESS ? memory_.read_u64(OUT_ADDR).value() : 0; };

    constexpr GuestAddr info = STRUCT_ADDR, extra = STRUCT_ADDR + 0x200, code = STRUCT_ADDR + 0x2000;
    (void)memory_.write_bytes(code, reinterpret_cast<const Byte*>(spirv.data()), spirv.size() * 4);
    fresh(info, 0x100);
    put32(info, l::ShaderModuleCreateInfo_type);
    put32(info + l::ShaderModuleCreateInfo_codeSize.x86, static_cast<u32>(spirv.size() * 4));
    put32(info + l::ShaderModuleCreateInfo_pCode.x86, code);
    const u64 module = created(call({dev, info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateShaderModule));
    ASSERT_NE(module, 0u);

    constexpr u32 types[4] = {l::descriptor_storage_buffer, l::descriptor_sampled_image, l::descriptor_sampled_image,
                              l::descriptor_sampled_image};
    fresh(info, 0x400);
    for (u32 i = 0; i < 4; ++i) {
        const GuestAddr at = extra + i * l::DescriptorSetLayoutBinding_size.x86;
        put32(at + l::DescriptorSetLayoutBinding_binding.x86, i);
        put32(at + l::DescriptorSetLayoutBinding_descriptorType.x86, types[i]);
        put32(at + l::DescriptorSetLayoutBinding_descriptorCount.x86, 1);
        put32(at + l::DescriptorSetLayoutBinding_stageFlags.x86, l::shader_stage_compute);
    }
    put32(info, l::DescriptorSetLayoutCreateInfo_type);
    put32(info + l::DescriptorSetLayoutCreateInfo_bindingCount.x86, 4);
    put32(info + l::DescriptorSetLayoutCreateInfo_pBindings.x86, extra);
    const u64 set_layout = created(call({dev, info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateDescriptorSetLayout));
    ASSERT_NE(set_layout, 0u);
    constexpr GuestAddr layouts = STRUCT_ADDR + 0x700;
    put64(layouts, set_layout);
    fresh(info, 0x100);
    put32(info, l::PipelineLayoutCreateInfo_type);
    put32(info + l::PipelineLayoutCreateInfo_setLayoutCount.x86, 1);
    put32(info + l::PipelineLayoutCreateInfo_pSetLayouts.x86, layouts);
    const u64 pipeline_layout = created(call({dev, info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreatePipelineLayout));
    ASSERT_NE(pipeline_layout, 0u);
    fresh(info, 0x200);
    (void)memory_.write_bytes(extra, reinterpret_cast<const Byte*>("main"), 5);
    const auto stage = info + l::ComputePipelineCreateInfo_stage.x86;
    put32(info, l::ComputePipelineCreateInfo_type);
    put64(info + l::ComputePipelineCreateInfo_layout.x86, pipeline_layout);
    put32(stage, l::PipelineShaderStageCreateInfo_type);
    put32(stage + l::PipelineShaderStageCreateInfo_stage.x86, l::shader_stage_compute);
    put64(stage + l::PipelineShaderStageCreateInfo_module.x86, module);
    put32(stage + l::PipelineShaderStageCreateInfo_pName.x86, extra);
    const u64 pipeline = created(call({dev, 0, 0, 1, info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateComputePipelines));
    ASSERT_NE(pipeline, 0u);

    const u64 host = allocate_memory(8192);
    const GuestAddr mapped = map_memory(host, 0, 8192);
    const u64 staging = create_buffer(4096, l::buffer_transfer_src);
    const u64 output = create_buffer(4096, l::buffer_storage_usage);
    ASSERT_TRUE(mapped && staging && output && bind_buffer(staging, host, 0) && bind_buffer(output, host, 4096));

    ASSERT_EQ(call({dev, 0, 0, OUT_ADDR}, &VulkanManager::impl_vkGetDeviceQueue), VK_SUCCESS);
    const u32 queue = read_u32(OUT_ADDR);
    const u64 command_pool = create_command_pool();

    for (const u32 format : {l::vkformat_d32_sfloat_s8_uint, l::vkformat_d24_unorm_s8_uint}) {
        SCOPED_TRACE(::testing::Message() << "VkFormat " << format);
        fresh(info, 0x100);
        put32(info, l::ImageCreateInfo_type);
        put32(info + l::ImageCreateInfo_imageType.x86, l::image_type_2d);
        put32(info + l::ImageCreateInfo_format.x86, format);
        put32(info + l::ImageCreateInfo_extent.x86 + l::Extent3D_width.x86, 4);
        put32(info + l::ImageCreateInfo_extent.x86 + l::Extent3D_height.x86, 4);
        put32(info + l::ImageCreateInfo_extent.x86 + l::Extent3D_depth.x86, 1);
        put32(info + l::ImageCreateInfo_mipLevels.x86, 1);
        put32(info + l::ImageCreateInfo_arrayLayers.x86, 1);
        put32(info + l::ImageCreateInfo_samples.x86, l::sample_1);
        put32(info + l::ImageCreateInfo_tiling.x86, l::tiling_optimal);
        put32(info + l::ImageCreateInfo_usage.x86,
              l::image_depth_attachment | l::image_sampled | l::image_transfer_dst);
        const u64 image = created(call({dev, info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateImage));
        ASSERT_NE(image, 0u);
        (void)call({dev, lo(image), hi(image), OUT_ADDR + 0x40}, &VulkanManager::impl_vkGetImageMemoryRequirements);
        ASSERT_TRUE(bind_image(image, allocate_memory(memory_.read_u64(OUT_ADDR + 0x40).value(), 0, 0), 0));

        const auto view = [&](u32 aspect, std::array<u32, 4> swizzle) {
            fresh(info, 0x100);
            put32(info, l::ImageViewCreateInfo_type);
            put64(info + l::ImageViewCreateInfo_image.x86, image);
            put32(info + l::ImageViewCreateInfo_viewType.x86, l::image_view_type_2d);
            put32(info + l::ImageViewCreateInfo_format.x86, format);
            const GuestAddr components = info + l::ImageViewCreateInfo_components.x86;
            put32(components + l::ComponentMapping_r.x86, swizzle[0]);
            put32(components + l::ComponentMapping_g.x86, swizzle[1]);
            put32(components + l::ComponentMapping_b.x86, swizzle[2]);
            put32(components + l::ComponentMapping_a.x86, swizzle[3]);
            const GuestAddr range = info + l::ImageViewCreateInfo_subresourceRange.x86;
            put32(range + l::ImageSubresourceRange_aspectMask.x86, aspect);
            put32(range + l::ImageSubresourceRange_levelCount.x86, 1);
            put32(range + l::ImageSubresourceRange_layerCount.x86, 1);
            return created(call({dev, info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateImageView));
        };
        constexpr std::array<u32, 4> identity{l::swizzle_identity, l::swizzle_identity, l::swizzle_identity,
                                              l::swizzle_identity};
        const u64 views[3] = {
            view(l::aspect_stencil, identity),
            view(l::aspect_stencil, {l::swizzle_red + 1, l::swizzle_one, l::swizzle_red, l::swizzle_alpha}),
            view(l::aspect_depth, identity)};
        ASSERT_TRUE(views[0] && views[1] && views[2]);

        fresh(info, 0x100);
        constexpr GuestAddr sizes = STRUCT_ADDR + 0x680;
        put32(sizes, l::descriptor_storage_buffer);
        put32(sizes + 4, 1);
        put32(sizes + 8, l::descriptor_sampled_image);
        put32(sizes + 12, 3);
        put32(info, l::DescriptorPoolCreateInfo_type);
        put32(info + l::DescriptorPoolCreateInfo_maxSets.x86, 1);
        put32(info + l::DescriptorPoolCreateInfo_poolSizeCount.x86, 2);
        put32(info + l::DescriptorPoolCreateInfo_pPoolSizes.x86, sizes);
        const u64 pool = created(call({dev, info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateDescriptorPool));
        fresh(info, 0x100);
        put32(info, l::DescriptorSetAllocateInfo_type);
        put64(info + l::DescriptorSetAllocateInfo_descriptorPool.x86, pool);
        put32(info + l::DescriptorSetAllocateInfo_descriptorSetCount.x86, 1);
        put32(info + l::DescriptorSetAllocateInfo_pSetLayouts.x86, layouts);
        const u64 set = created(call({dev, info, OUT_ADDR}, &VulkanManager::impl_vkAllocateDescriptorSets));
        ASSERT_NE(set, 0u);
        fresh(info, 0x400);
        constexpr GuestAddr infos = STRUCT_ADDR + 0x300;
        put64(infos, output);
        put64(infos + 16, ~0ull);
        for (u32 i = 0; i < 4; ++i) {
            const GuestAddr at = info + i * l::WriteDescriptorSet_size.x86, value = infos + 0x20 * i;
            if (i) {
                put64(value + l::DescriptorImageInfo_imageView.x86, views[i - 1]);
                put32(value + l::DescriptorImageInfo_imageLayout.x86, l::layout_shader_read);
            }
            put32(at, l::WriteDescriptorSet_type);
            put64(at + l::WriteDescriptorSet_dstSet.x86, set);
            put32(at + l::WriteDescriptorSet_dstBinding.x86, i);
            put32(at + l::WriteDescriptorSet_descriptorCount.x86, 1);
            put32(at + l::WriteDescriptorSet_descriptorType.x86, types[i]);
            put32(at + (i ? l::WriteDescriptorSet_pImageInfo.x86 : l::WriteDescriptorSet_pBufferInfo.x86), value);
        }
        (void)call({dev, 4, info, 0, 0}, &VulkanManager::impl_vkUpdateDescriptorSets);

        // Depth i / 16 at 0, stencil 3 + 5 i at 64.
        const bool unorm24 = format == l::vkformat_d24_unorm_s8_uint;
        for (u32 i = 0; i < 16; ++i) {
            const float d = static_cast<float>(i) / 16.0f;
            put32(mapped + i * 4, unorm24 ? static_cast<u32>(d * 16777215.0f + 0.5f) : std::bit_cast<u32>(d));
            (void)memory_.write_u8(mapped + 64 + i, static_cast<u8>(3 + 5 * i));
        }
        (void)memory_.write_bytes(mapped + 4096, zero.data(), 0x400);

        const u32 command = static_cast<u32>(allocate_command_buffer(command_pool));
        fresh(info, 0x100);
        put32(info, l::CommandBufferBeginInfo_type);
        ASSERT_EQ(call({command, info}, &VulkanManager::impl_vkBeginCommandBuffer), VK_SUCCESS);
        fresh(extra, 0x100);
        for (u32 i = 0; i < 2; ++i) {
            const GuestAddr at = extra + i * l::BufferImageCopy_size.x86;
            put64(at + l::BufferImageCopy_bufferOffset.x86, i * 64);
            const GuestAddr sub = at + l::BufferImageCopy_imageSubresource.x86;
            put32(sub + l::ImageSubresourceLayers_aspectMask.x86, i ? l::aspect_stencil : l::aspect_depth);
            put32(sub + l::ImageSubresourceLayers_layerCount.x86, 1);
            const GuestAddr e = at + l::BufferImageCopy_imageExtent.x86;
            put32(e + l::Extent3D_width.x86, 4);
            put32(e + l::Extent3D_height.x86, 4);
            put32(e + l::Extent3D_depth.x86, 1);
        }
        (void)call({command, lo(staging), hi(staging), lo(image), hi(image), l::layout_transfer_dst, 2, extra},
                   &VulkanManager::impl_vkCmdCopyBufferToImage);
        full_barrier(command);
        (void)call({command, l::bind_compute, lo(pipeline), hi(pipeline)}, &VulkanManager::impl_vkCmdBindPipeline);
        constexpr GuestAddr set_list = STRUCT_ADDR + 0x740, submit = STRUCT_ADDR + 0x760;
        put64(set_list, set);
        (void)call({command, l::bind_compute, lo(pipeline_layout), hi(pipeline_layout), 0, 1, set_list, 0, 0},
                   &VulkanManager::impl_vkCmdBindDescriptorSets);
        (void)call({command, 1, 1, 1}, &VulkanManager::impl_vkCmdDispatch);
        ASSERT_EQ(call({command}, &VulkanManager::impl_vkEndCommandBuffer), VK_SUCCESS);
        fresh(submit, 0x40);
        put32(set_list + 8, command);
        put32(submit, l::SubmitInfo_type);
        put32(submit + l::SubmitInfo_commandBufferCount.x86, 1);
        put32(submit + l::SubmitInfo_pCommandBuffers.x86, set_list + 8);
        ASSERT_EQ(call({queue, 1, submit, 0, 0}, &VulkanManager::impl_vkQueueSubmit), VK_SUCCESS);
        ASSERT_EQ(call({queue}, &VulkanManager::impl_vkQueueWaitIdle), VK_SUCCESS);

        for (u32 i = 0; i < 16; ++i) {
            const u32 s = 3 + 5 * i;
            const auto texel = [&](u32 which) {
                std::array<u32, 4> v{};
                for (u32 c = 0; c < 4; ++c) v[c] = read_u32(mapped + 4096 + 16 * (3 * i + which) + 4 * c);
                return v;
            };
            EXPECT_EQ(texel(0), (std::array<u32, 4>{s, 0, 0, 1})) << "stencil " << i;
            EXPECT_EQ(texel(1), (std::array<u32, 4>{0, 1, s, 1})) << "stencil through G, ONE, R, A: " << i;
            EXPECT_EQ(texel(2)[0], static_cast<u32>(i * 1000 / 16.0 + 0.5)) << "depth " << i;
        }
    }
}

TEST_F(VulkanManagerTest, BlitImageScalesMirrorsAndFiltersBetweenLevels) {
    namespace l = vulkan_instance_layout;
    if (!::vitreo::graphics::MetalDevice::instance().available()) GTEST_SKIP() << "no Metal device";
    ASSERT_TRUE(create_device());
    auto m = make_marshaler();
    const auto call = [&](std::vector<u32> args, auto method) {
        set_args(std::move(args));
        (mgr_.*method)(m);
        return return_value();
    };
    const auto lo = [](u64 h) { return static_cast<u32>(h); };
    const auto hi = [](u64 h) { return static_cast<u32>(h >> 32); };
    const u32 dev = static_cast<u32>(device_handle_);
    std::vector<u8> zero(0x400, 0);
    const auto put32 = [&](GuestAddr at, u32 v) { (void)memory_.write_u32(at, v); };
    const u64 device_memory = allocate_memory(1ull << 20, 0, 0);
    u64 cursor = 0;
    const auto image = [&](u32 w, u32 h, u32 mips) -> u64 {
        (void)memory_.write_bytes(STRUCT_ADDR, zero.data(), 0x80);
        put32(STRUCT_ADDR + l::ImageCreateInfo_sType.x86, l::ImageCreateInfo_type);
        put32(STRUCT_ADDR + l::ImageCreateInfo_imageType.x86, l::image_type_2d);
        put32(STRUCT_ADDR + l::ImageCreateInfo_format.x86, l::vkformat_r8g8b8a8_unorm);
        put32(STRUCT_ADDR + l::ImageCreateInfo_extent.x86 + l::Extent3D_width.x86, w);
        put32(STRUCT_ADDR + l::ImageCreateInfo_extent.x86 + l::Extent3D_height.x86, h);
        put32(STRUCT_ADDR + l::ImageCreateInfo_extent.x86 + l::Extent3D_depth.x86, 1);
        put32(STRUCT_ADDR + l::ImageCreateInfo_mipLevels.x86, mips);
        put32(STRUCT_ADDR + l::ImageCreateInfo_arrayLayers.x86, 1);
        put32(STRUCT_ADDR + l::ImageCreateInfo_samples.x86, l::sample_1);
        put32(STRUCT_ADDR + l::ImageCreateInfo_tiling.x86, l::tiling_optimal);
        put32(STRUCT_ADDR + l::ImageCreateInfo_usage.x86, l::image_transfer_src | l::image_transfer_dst | l::image_sampled);
        if (call({dev, STRUCT_ADDR, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateImage) != VK_SUCCESS) return 0;
        const u64 handle = memory_.read_u64(OUT_ADDR).value();
        (void)call({dev, lo(handle), hi(handle), OUT_ADDR + 0x40}, &VulkanManager::impl_vkGetImageMemoryRequirements);
        const u64 bytes = memory_.read_u64(OUT_ADDR + 0x40).value();
        const u64 align = memory_.read_u64(OUT_ADDR + 0x48).value();
        cursor = (cursor + align - 1) / align * align;
        if (!bind_image(handle, device_memory, cursor)) return 0;
        cursor += bytes;
        return handle;
    };
    const u64 small = image(4, 4, 1);
    const u64 big = image(8, 8, 2);
    const u64 mirrored = image(4, 4, 1);
    ASSERT_TRUE(small && big && mirrored);
    const u64 host = allocate_memory(8192);
    const GuestAddr mapped = map_memory(host, 0, 8192);
    const u64 staging = create_buffer(8192, l::buffer_transfer_src | l::buffer_transfer_dst);
    ASSERT_TRUE(mapped && staging && bind_buffer(staging, host, 0));
    for (u32 i = 0; i < 16; ++i) put32(mapped + i * 4, 0xFF000000u | (i * 16) | ((15 - i) * 16) << 8);
    constexpr GuestAddr region = STRUCT_ADDR + 0x200;
    const auto copy_region = [&](u64 offset, u32 mip, u32 w, u32 h) {
        (void)memory_.write_bytes(region, zero.data(), l::BufferImageCopy_size.x86);
        (void)memory_.write_u64(region + l::BufferImageCopy_bufferOffset.x86, offset);
        put32(region + l::BufferImageCopy_imageSubresource.x86 + l::ImageSubresourceLayers_aspectMask.x86, l::aspect_color);
        put32(region + l::BufferImageCopy_imageSubresource.x86 + l::ImageSubresourceLayers_mipLevel.x86, mip);
        put32(region + l::BufferImageCopy_imageSubresource.x86 + l::ImageSubresourceLayers_layerCount.x86, 1);
        put32(region + l::BufferImageCopy_imageExtent.x86 + l::Extent3D_width.x86, w);
        put32(region + l::BufferImageCopy_imageExtent.x86 + l::Extent3D_height.x86, h);
        put32(region + l::BufferImageCopy_imageExtent.x86 + l::Extent3D_depth.x86, 1);
    };
    constexpr GuestAddr blit = STRUCT_ADDR + 0x300;
    const auto blit_region = [&](u32 smip, std::array<i32, 4> s, u32 dmip, std::array<i32, 4> d) {
        (void)memory_.write_bytes(blit, zero.data(), l::ImageBlit_size.x86);
        for (const auto [sub, mip] : {std::pair{l::ImageBlit_srcSubresource.x86, smip}, std::pair{l::ImageBlit_dstSubresource.x86, dmip}}) {
            put32(blit + sub + l::ImageSubresourceLayers_aspectMask.x86, l::aspect_color);
            put32(blit + sub + l::ImageSubresourceLayers_mipLevel.x86, mip);
            put32(blit + sub + l::ImageSubresourceLayers_layerCount.x86, 1);
        }
        const auto offsets = [&](u32 at, std::array<i32, 4> v) {
            put32(blit + at, v[0]); put32(blit + at + 4, v[1]); put32(blit + at + 8, 0);
            put32(blit + at + 12, v[2]); put32(blit + at + 16, v[3]); put32(blit + at + 20, 1);
        };
        offsets(l::ImageBlit_srcOffsets.x86, s);
        offsets(l::ImageBlit_dstOffsets.x86, d);
    };
    const u32 command = static_cast<u32>(allocate_command_buffer(create_command_pool()));
    constexpr GuestAddr begin_info = STRUCT_ADDR + 0x100;
    (void)memory_.write_bytes(begin_info, zero.data(), 0x20);
    put32(begin_info, l::CommandBufferBeginInfo_type);
    ASSERT_EQ(call({command, begin_info}, &VulkanManager::impl_vkBeginCommandBuffer), VK_SUCCESS);
    copy_region(0, 0, 4, 4);
    (void)call({command, lo(staging), hi(staging), lo(small), hi(small), l::layout_transfer_dst, 1, region},
               &VulkanManager::impl_vkCmdCopyBufferToImage);
    // 2x nearest upscale into big mip 0, then big mip 0 -> mip 1 linear,
    // and small -> mirrored with X reversed.
    blit_region(0, {0, 0, 4, 4}, 0, {0, 0, 8, 8});
    full_barrier(command);
    (void)call({command, lo(small), hi(small), l::layout_transfer_src, lo(big), hi(big), l::layout_transfer_dst, 1,
                blit, l::filter_nearest}, &VulkanManager::impl_vkCmdBlitImage);
    blit_region(0, {0, 0, 8, 8}, 1, {0, 0, 4, 4});
    full_barrier(command);
    (void)call({command, lo(big), hi(big), l::layout_general, lo(big), hi(big), l::layout_general, 1, blit,
                l::filter_linear}, &VulkanManager::impl_vkCmdBlitImage);
    blit_region(0, {0, 0, 4, 4}, 0, {4, 0, 0, 4});
    full_barrier(command);
    (void)call({command, lo(small), hi(small), l::layout_transfer_src, lo(mirrored), hi(mirrored),
                l::layout_transfer_dst, 1, blit, l::filter_nearest}, &VulkanManager::impl_vkCmdBlitImage);
    copy_region(1024, 0, 8, 8);
    full_barrier(command);
    (void)call({command, lo(big), hi(big), l::layout_transfer_src, lo(staging), hi(staging), 1, region},
               &VulkanManager::impl_vkCmdCopyImageToBuffer);
    copy_region(2048, 1, 4, 4);
    full_barrier(command);
    (void)call({command, lo(big), hi(big), l::layout_transfer_src, lo(staging), hi(staging), 1, region},
               &VulkanManager::impl_vkCmdCopyImageToBuffer);
    copy_region(3072, 0, 4, 4);
    full_barrier(command);
    (void)call({command, lo(mirrored), hi(mirrored), l::layout_transfer_src, lo(staging), hi(staging), 1, region},
               &VulkanManager::impl_vkCmdCopyImageToBuffer);
    ASSERT_EQ(call({command}, &VulkanManager::impl_vkEndCommandBuffer), VK_SUCCESS);
    ASSERT_EQ(call({dev, 0, 0, OUT_ADDR}, &VulkanManager::impl_vkGetDeviceQueue), VK_SUCCESS);
    const u32 queue = read_u32(OUT_ADDR);
    constexpr GuestAddr commands = STRUCT_ADDR + 0x3C0, submit = STRUCT_ADDR + 0x3E0;
    put32(commands, command);
    (void)memory_.write_bytes(submit, zero.data(), 0x40);
    put32(submit, l::SubmitInfo_type);
    put32(submit + l::SubmitInfo_commandBufferCount.x86, 1);
    put32(submit + l::SubmitInfo_pCommandBuffers.x86, commands);
    ASSERT_EQ(call({queue, 1, submit, 0, 0}, &VulkanManager::impl_vkQueueSubmit), VK_SUCCESS);
    ASSERT_EQ(call({queue}, &VulkanManager::impl_vkQueueWaitIdle), VK_SUCCESS);
    const auto source = [&](u32 x, u32 y) { return read_u32(mapped + (y * 4 + x) * 4); };
    for (u32 y = 0; y < 8; ++y) {
        for (u32 x = 0; x < 8; ++x) {
            EXPECT_EQ(read_u32(mapped + 1024 + (y * 8 + x) * 4), source(x / 2, y / 2)) << "upscale " << x << "," << y;
        }
    }
    // Level 1 from the upscaled level 0: each 2x2 quad is one source texel,
    // so the linear filter at the quad centre returns it exactly.
    for (u32 y = 0; y < 4; ++y) {
        for (u32 x = 0; x < 4; ++x) EXPECT_EQ(read_u32(mapped + 2048 + (y * 4 + x) * 4), source(x, y)) << "mip 1";
    }
    for (u32 y = 0; y < 4; ++y) {
        for (u32 x = 0; x < 4; ++x) EXPECT_EQ(read_u32(mapped + 3072 + (y * 4 + x) * 4), source(3 - x, y)) << "mirror";
    }
}

// VkImageMemoryBarrier valid usage (registry refpage): no VUID ties
// VK_IMAGE_LAYOUT_PRESENT_SRC_KHR to a presentable image, as none does on
// VkAttachmentDescription initial/finalLayout. With VK_KHR_swapchain enabled a
// vkCreateImage image moves UNDEFINED -> PRESENT_SRC_KHR -> TRANSFER_SRC_OPTIMAL
// (an engine's own back buffer before its copy to the swapchain image). The
// layout-usage VUIDs still hold for the other layout (oldLayout-01212:
// TRANSFER_SRC_OPTIMAL needs TRANSFER_SRC usage), and without the extension
// PRESENT_SRC_KHR is not a valid VkImageLayout (newLayout-parameter).
TEST_F(VulkanManagerTest, BarrierMovesAnApplicationImageThroughPresentSrcLayout) {
    namespace l = vulkan_instance_layout;
    if (!::vitreo::graphics::MetalDevice::instance().available()) GTEST_SKIP() << "no Metal device";
    windowing::HwndManager windows;
    constexpr windowing::HWND hwnd = 0x1234;
    windows.set_handle_allocator([] { return hwnd; });
    mgr_.set_drawable_lifetime_resolver([&](GuestAddr) { return windows.drawable_lifetime(hwnd); });
    mgr_.set_presentation_services(
        [](GuestAddr) { return std::optional<std::pair<u32, u32>>(std::pair<u32, u32>{640u, 360u}); },
        [](GuestAddr) { return std::shared_ptr<void>(std::make_shared<int>(0)); });
    auto m = make_marshaler();
    const auto call = [&](std::vector<u32> args, auto method) {
        set_args(std::move(args));
        (mgr_.*method)(m);
        return return_value();
    };
    const auto put32 = [&](GuestAddr at, u32 v) { (void)memory_.write_u32(at, v); };
    const std::vector<u8> zero(0x100, 0);
    const u32 physical = physical_device();
    ASSERT_NE(physical, 0u);
    const auto make_device = [&](bool swapchain) {
        constexpr GuestAddr device_info = STRUCT_ADDR + 0x900, names = STRUCT_ADDR + 0x980,
                            swapchain_name = STRUCT_ADDR + 0x9A0;
        (void)memory_.write_bytes(device_info, zero.data(), 0x80);
        write_ansi(swapchain_name, "VK_KHR_swapchain");
        put32(names, swapchain_name);
        put32(device_info, l::DeviceCreateInfo_type);
        put32(device_info + l::DeviceCreateInfo_enabledExtensionCount.x86, swapchain ? 1 : 0);
        put32(device_info + l::DeviceCreateInfo_ppEnabledExtensionNames.x86, names);
        EXPECT_EQ(call({physical, device_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateDevice), VK_SUCCESS);
        device_handle_ = read_u32(OUT_ADDR);
    };
    // UE's back buffer: A2B10G10R10, TRANSFER_SRC | TRANSFER_DST | SAMPLED | COLOR_ATTACHMENT.
    constexpr u32 back_buffer_usage =
        l::image_transfer_src | l::image_transfer_dst | l::image_sampled | l::image_color_attachment;
    constexpr GuestAddr barrier = STRUCT_ADDR + 0x400;
    const auto record = [&](u64 image, std::initializer_list<std::pair<u32, u32>> transitions) {
        const u32 command = static_cast<u32>(allocate_command_buffer(create_command_pool()));
        (void)memory_.write_bytes(STRUCT_ADDR + 0x380, zero.data(), 0x20);
        put32(STRUCT_ADDR + 0x380, l::CommandBufferBeginInfo_type);
        EXPECT_EQ(call({command, STRUCT_ADDR + 0x380}, &VulkanManager::impl_vkBeginCommandBuffer), VK_SUCCESS);
        for (const auto& [before, after] : transitions) {
            (void)memory_.write_bytes(barrier, zero.data(), l::ImageMemoryBarrier_size.x86);
            put32(barrier + l::ImageMemoryBarrier_sType.x86, l::ImageMemoryBarrier_type);
            put32(barrier + l::ImageMemoryBarrier_oldLayout.x86, before);
            put32(barrier + l::ImageMemoryBarrier_newLayout.x86, after);
            put32(barrier + l::ImageMemoryBarrier_srcQueueFamilyIndex.x86, l::queue_ignored);
            put32(barrier + l::ImageMemoryBarrier_dstQueueFamilyIndex.x86, l::queue_ignored);
            (void)memory_.write_u64(barrier + l::ImageMemoryBarrier_image.x86, image);
            const GuestAddr range = barrier + l::ImageMemoryBarrier_subresourceRange.x86;
            put32(range + l::ImageSubresourceRange_aspectMask.x86, l::aspect_color);
            put32(range + l::ImageSubresourceRange_levelCount.x86, 1);
            put32(range + l::ImageSubresourceRange_layerCount.x86, 1);
            (void)call({command, l::stage_top, l::stage_bottom, 0, 0, 0, 0, 0, 1, barrier},
                       &VulkanManager::impl_vkCmdPipelineBarrier);
        }
        return call({command}, &VulkanManager::impl_vkEndCommandBuffer);
    };

    make_device(true);
    const u64 memory = allocate_memory(1 << 20, 0, 0);
    const u64 image = create_image(64, 64, l::format_a2b10g10r10, false, back_buffer_usage);
    ASSERT_NE(image, 0u);
    ASSERT_TRUE(bind_image(image, memory, 0));
    EXPECT_EQ(record(image, {{l::layout_undefined, l::layout_present},
                             {l::layout_present, l::layout_transfer_src},
                             {l::layout_transfer_src, l::layout_present}}),
              VK_SUCCESS);
    // oldLayout-01212 still applies across the PRESENT_SRC_KHR transition.
    const u64 no_source = create_image(64, 64, l::format_a2b10g10r10, false, l::image_color_attachment);
    ASSERT_TRUE(bind_image(no_source, memory, 0));
    EXPECT_EQ(record(no_source, {{l::layout_undefined, l::layout_present}}), VK_SUCCESS);
    EXPECT_NE(record(no_source, {{l::layout_present, l::layout_transfer_src}}), VK_SUCCESS);

    // Without VK_KHR_swapchain, PRESENT_SRC_KHR is not a VkImageLayout value.
    make_device(false);
    const u64 plain_memory = allocate_memory(1 << 20, 0, 0);
    const u64 plain = create_image(64, 64, l::format_a2b10g10r10, false, back_buffer_usage);
    ASSERT_TRUE(bind_image(plain, plain_memory, 0));
    EXPECT_NE(record(plain, {{l::layout_undefined, l::layout_present}}), VK_SUCCESS);
    EXPECT_EQ(record(plain, {{l::layout_undefined, l::layout_transfer_src}}), VK_SUCCESS);
}

TEST_F(VulkanManagerTest, EventsTimestampsAndBarrierValidation) {
    namespace l = vulkan_instance_layout;
    if (!::vitreo::graphics::MetalDevice::instance().available()) GTEST_SKIP() << "no Metal device";
    ASSERT_TRUE(create_device());
    auto m = make_marshaler();
    const auto call = [&](std::vector<u32> args, auto method) {
        set_args(std::move(args));
        (mgr_.*method)(m);
        return return_value();
    };
    const auto lo = [](u64 h) { return static_cast<u32>(h); };
    const auto hi = [](u64 h) { return static_cast<u32>(h >> 32); };
    const u32 dev = static_cast<u32>(device_handle_);
    std::vector<u8> zero(0x200, 0);
    const auto put32 = [&](GuestAddr at, u32 v) { (void)memory_.write_u32(at, v); };
    // Events: host set/reset and a device-side set.
    (void)memory_.write_bytes(STRUCT_ADDR, zero.data(), 0x20);
    put32(STRUCT_ADDR + l::EventCreateInfo_sType.x86, l::EventCreateInfo_type);
    ASSERT_EQ(call({dev, STRUCT_ADDR, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateEvent), VK_SUCCESS);
    const u64 event = memory_.read_u64(OUT_ADDR).value();
    EXPECT_EQ(call({dev, lo(event), hi(event)}, &VulkanManager::impl_vkGetEventStatus), l::event_reset);
    EXPECT_EQ(call({dev, lo(event), hi(event)}, &VulkanManager::impl_vkSetEvent), VK_SUCCESS);
    EXPECT_EQ(call({dev, lo(event), hi(event)}, &VulkanManager::impl_vkGetEventStatus), l::event_set);
    EXPECT_EQ(call({dev, lo(event), hi(event)}, &VulkanManager::impl_vkResetEvent), VK_SUCCESS);
    // Timestamp pool.
    (void)memory_.write_bytes(STRUCT_ADDR, zero.data(), 0x20);
    put32(STRUCT_ADDR + l::QueryPoolCreateInfo_sType.x86, l::QueryPoolCreateInfo_type);
    put32(STRUCT_ADDR + l::QueryPoolCreateInfo_queryType.x86, l::query_type_timestamp);
    put32(STRUCT_ADDR + l::QueryPoolCreateInfo_queryCount.x86, 2);
    ASSERT_EQ(call({dev, STRUCT_ADDR, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateQueryPool), VK_SUCCESS);
    const u64 pool = memory_.read_u64(OUT_ADDR).value();
    // VK_QUERY_TYPE_PIPELINE_STATISTICS (pipelineStatisticsQuery is offered;
    // the pool is made whether or not the device enabled it, as desktop
    // drivers do): every Vulkan 1.2 statistic bit is accepted, the
    // VK_EXT_mesh_shader task bit (not exposed) is not
    // (VUID-VkQueryPoolCreateInfo-queryType-00792).
    put32(STRUCT_ADDR + l::QueryPoolCreateInfo_queryType.x86, l::query_type_statistics);
    put32(STRUCT_ADDR + l::QueryPoolCreateInfo_queryCount.x86, 8);
    put32(STRUCT_ADDR + l::QueryPoolCreateInfo_pipelineStatistics.x86, (l::statistic_cs_invocations << 1) - 1);
    EXPECT_EQ(call({dev, STRUCT_ADDR, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateQueryPool), VK_SUCCESS);
    const u64 statistics_pool = memory_.read_u64(OUT_ADDR).value();
    EXPECT_NE(statistics_pool, pool);
    put32(STRUCT_ADDR + l::QueryPoolCreateInfo_pipelineStatistics.x86, l::statistic_cs_invocations << 1);
    EXPECT_EQ(call({dev, STRUCT_ADDR, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateQueryPool), l::validation_failed);
    EXPECT_EQ(memory_.read_u64(OUT_ADDR).value(), statistics_pool) << "no handle written on failure";
    (void)call({dev, lo(statistics_pool), hi(statistics_pool), 0}, &VulkanManager::impl_vkDestroyQueryPool);
    put32(STRUCT_ADDR + l::QueryPoolCreateInfo_pipelineStatistics.x86, 0);
    put32(STRUCT_ADDR + l::QueryPoolCreateInfo_queryType.x86, l::query_type_timestamp);
    // Not yet written: NOT_READY with availability 0.
    constexpr GuestAddr results = STRUCT_ADDR + 0x100;
    EXPECT_EQ(call({dev, lo(pool), hi(pool), 0, 2, 32, results, 16, 0,
                    l::query_result_64 | l::query_result_availability}, &VulkanManager::impl_vkGetQueryPoolResults),
              l::not_ready);
    EXPECT_EQ(memory_.read_u64(results + 8).value(), 0u);
    // An image of two layers for a layer-range barrier.
    const u64 device_memory = allocate_memory(1 << 20, 0, 0);
    (void)memory_.write_bytes(STRUCT_ADDR, zero.data(), 0x80);
    put32(STRUCT_ADDR + l::ImageCreateInfo_sType.x86, l::ImageCreateInfo_type);
    put32(STRUCT_ADDR + l::ImageCreateInfo_imageType.x86, l::image_type_2d);
    put32(STRUCT_ADDR + l::ImageCreateInfo_format.x86, l::vkformat_d32_sfloat_s8_uint);
    put32(STRUCT_ADDR + l::ImageCreateInfo_extent.x86 + l::Extent3D_width.x86, 8);
    put32(STRUCT_ADDR + l::ImageCreateInfo_extent.x86 + l::Extent3D_height.x86, 8);
    put32(STRUCT_ADDR + l::ImageCreateInfo_extent.x86 + l::Extent3D_depth.x86, 1);
    put32(STRUCT_ADDR + l::ImageCreateInfo_mipLevels.x86, 1);
    put32(STRUCT_ADDR + l::ImageCreateInfo_arrayLayers.x86, 2);
    put32(STRUCT_ADDR + l::ImageCreateInfo_samples.x86, l::sample_1);
    put32(STRUCT_ADDR + l::ImageCreateInfo_tiling.x86, l::tiling_optimal);
    put32(STRUCT_ADDR + l::ImageCreateInfo_usage.x86, l::image_depth_attachment | l::image_transfer_dst);
    ASSERT_EQ(call({dev, STRUCT_ADDR, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateImage), VK_SUCCESS);
    const u64 image = memory_.read_u64(OUT_ADDR).value();
    ASSERT_TRUE(bind_image(image, device_memory, 0));
    constexpr GuestAddr barrier = STRUCT_ADDR + 0x80;
    const auto image_barrier = [&](u32 old_layout, u32 new_layout, u32 aspect) {
        (void)memory_.write_bytes(barrier, zero.data(), l::ImageMemoryBarrier_size.x86);
        put32(barrier + l::ImageMemoryBarrier_sType.x86, l::ImageMemoryBarrier_type);
        put32(barrier + l::ImageMemoryBarrier_dstAccessMask.x86, l::access_transfer_write);
        put32(barrier + l::ImageMemoryBarrier_oldLayout.x86, old_layout);
        put32(barrier + l::ImageMemoryBarrier_newLayout.x86, new_layout);
        put32(barrier + l::ImageMemoryBarrier_srcQueueFamilyIndex.x86, l::queue_ignored);
        put32(barrier + l::ImageMemoryBarrier_dstQueueFamilyIndex.x86, l::queue_ignored);
        (void)memory_.write_u64(barrier + l::ImageMemoryBarrier_image.x86, image);
        const GuestAddr range = barrier + l::ImageMemoryBarrier_subresourceRange.x86;
        put32(range + l::ImageSubresourceRange_aspectMask.x86, aspect);
        put32(range + l::ImageSubresourceRange_levelCount.x86, 1);
        put32(range + l::ImageSubresourceRange_layerCount.x86, l::remaining_layers);
    };
    const u64 command_pool = create_command_pool();
    const auto begin = [&](u32 command) {
        (void)memory_.write_bytes(STRUCT_ADDR + 0x180, zero.data(), 0x20);
        put32(STRUCT_ADDR + 0x180, l::CommandBufferBeginInfo_type);
        return call({command, STRUCT_ADDR + 0x180}, &VulkanManager::impl_vkBeginCommandBuffer);
    };
    // One aspect of a combined format without separate depth/stencil layouts
    // is invalid usage only the validation layers report
    // (VUID-VkImageMemoryBarrier-image-03320); drivers run the barrier. An
    // aspect the format does not have is still refused.
    for (const u32 aspect : {l::aspect_depth, l::aspect_stencil, l::aspect_color}) {
        const u32 one_aspect = static_cast<u32>(allocate_command_buffer(command_pool));
        ASSERT_EQ(begin(one_aspect), VK_SUCCESS);
        image_barrier(l::layout_undefined, l::layout_transfer_dst, aspect);
        (void)call({one_aspect, l::stage_top, l::stage_transfer, 0, 0, 0, 0, 0, 1, barrier}, &VulkanManager::impl_vkCmdPipelineBarrier);
        EXPECT_EQ(call({one_aspect}, &VulkanManager::impl_vkEndCommandBuffer) == VK_SUCCESS, aspect != l::aspect_color)
            << aspect;
    }
    // Every core 1.0 stage bit is accepted, including the tessellation and
    // geometry stages no pipeline here contains (an engine's "every shader
    // stage" mask: VERTEX..FRAGMENT | COMPUTE -> TRANSFER); a bit outside
    // VkPipelineStageFlagBits 1.0 is still refused.
    constexpr u32 all_graphics = l::stage_vertex_shader | l::stage_tess_control | l::stage_tess_eval |
                                 l::stage_geometry | l::stage_fragment | l::stage_compute;
    const u32 graphics_stages = static_cast<u32>(allocate_command_buffer(command_pool));
    ASSERT_EQ(begin(graphics_stages), VK_SUCCESS);
    image_barrier(l::layout_undefined, l::layout_transfer_dst, l::aspect_depth | l::aspect_stencil);
    (void)call({graphics_stages, all_graphics, l::stage_transfer, 0, 0, 0, 0, 0, 1, barrier},
               &VulkanManager::impl_vkCmdPipelineBarrier);
    (void)call({graphics_stages, lo(event), hi(event), l::stage_geometry}, &VulkanManager::impl_vkCmdSetEvent);
    EXPECT_EQ(call({graphics_stages}, &VulkanManager::impl_vkEndCommandBuffer), VK_SUCCESS);
    const u32 unknown_stage = static_cast<u32>(allocate_command_buffer(command_pool));
    ASSERT_EQ(begin(unknown_stage), VK_SUCCESS);
    (void)call({unknown_stage, l::stage_all << 1, l::stage_transfer, 0, 0, 0, 0, 0, 1, barrier},
               &VulkanManager::impl_vkCmdPipelineBarrier);
    EXPECT_NE(call({unknown_stage}, &VulkanManager::impl_vkEndCommandBuffer), VK_SUCCESS);
    // Valid: both aspects, every layer; then the timestamps and the event.
    const u32 command = static_cast<u32>(allocate_command_buffer(command_pool));
    ASSERT_EQ(begin(command), VK_SUCCESS);
    (void)call({command, lo(pool), hi(pool), 0, 2}, &VulkanManager::impl_vkCmdResetQueryPool);
    (void)call({command, l::stage_top, lo(pool), hi(pool), 0}, &VulkanManager::impl_vkCmdWriteTimestamp);
    image_barrier(l::layout_undefined, l::layout_transfer_dst, l::aspect_depth | l::aspect_stencil);
    (void)call({command, l::stage_top, l::stage_transfer, 0, 0, 0, 0, 0, 1, barrier}, &VulkanManager::impl_vkCmdPipelineBarrier);
    (void)call({command, lo(event), hi(event), l::stage_transfer}, &VulkanManager::impl_vkCmdSetEvent);
    (void)call({command, l::stage_bottom, lo(pool), hi(pool), 1}, &VulkanManager::impl_vkCmdWriteTimestamp);
    ASSERT_EQ(call({command}, &VulkanManager::impl_vkEndCommandBuffer), VK_SUCCESS);
    ASSERT_EQ(call({dev, 0, 0, OUT_ADDR}, &VulkanManager::impl_vkGetDeviceQueue), VK_SUCCESS);
    const u32 queue = read_u32(OUT_ADDR);
    constexpr GuestAddr commands = STRUCT_ADDR + 0x1C0, submit = STRUCT_ADDR + 0x1E0;
    put32(commands, command);
    (void)memory_.write_bytes(submit, zero.data(), 0x20);
    put32(submit, l::SubmitInfo_type);
    put32(submit + l::SubmitInfo_commandBufferCount.x86, 1);
    put32(submit + l::SubmitInfo_pCommandBuffers.x86, commands);
    ASSERT_EQ(call({queue, 1, submit, 0, 0}, &VulkanManager::impl_vkQueueSubmit), VK_SUCCESS);
    ASSERT_EQ(call({queue}, &VulkanManager::impl_vkQueueWaitIdle), VK_SUCCESS);
    EXPECT_EQ(call({dev, lo(event), hi(event)}, &VulkanManager::impl_vkGetEventStatus), l::event_set);
    ASSERT_EQ(call({dev, lo(pool), hi(pool), 0, 2, 32, results, 16, 0,
                    l::query_result_64 | l::query_result_availability | l::query_result_wait},
                   &VulkanManager::impl_vkGetQueryPoolResults), VK_SUCCESS);
    const u64 t0 = memory_.read_u64(results).value(), t1 = memory_.read_u64(results + 16).value();
    EXPECT_EQ(memory_.read_u64(results + 8).value(), 1u);
    EXPECT_EQ(memory_.read_u64(results + 24).value(), 1u);
    EXPECT_GT(t0, 0u);
    EXPECT_GE(t1, t0);

    // vkCmdCopyQueryPoolResults executes in submission order (spec "Queries"):
    // a vkCmdCopyBuffer recorded after it, in the same command buffer, copies
    // the results it wrote.
    const u64 host_memory = allocate_memory(4096);
    const u64 first_buffer = create_buffer(256, l::buffer_transfer_src | l::buffer_transfer_dst);
    const u64 second_buffer = create_buffer(256, l::buffer_transfer_src | l::buffer_transfer_dst);
    ASSERT_TRUE(bind_buffer(first_buffer, host_memory, 0));
    ASSERT_TRUE(bind_buffer(second_buffer, host_memory, 1024));
    const GuestAddr mapped = map_memory(host_memory, 0, 4096);
    ASSERT_NE(mapped, 0u);
    const std::vector<u8> marks(2048, 0xEE);
    ASSERT_TRUE(memory_.write_bytes(mapped, marks.data(), marks.size()).is_ok());
    const u32 ordered = static_cast<u32>(allocate_command_buffer(command_pool));
    ASSERT_EQ(begin(ordered), VK_SUCCESS);
    (void)call({ordered, lo(pool), hi(pool), 0, 2}, &VulkanManager::impl_vkCmdResetQueryPool);
    (void)call({ordered, l::stage_bottom, lo(pool), hi(pool), 0}, &VulkanManager::impl_vkCmdWriteTimestamp);
    (void)call({ordered, lo(pool), hi(pool), 0, 1, lo(first_buffer), hi(first_buffer), 0, 0, 16, 0,
                l::query_result_64 | l::query_result_availability | l::query_result_wait},
               &VulkanManager::impl_vkCmdCopyQueryPoolResults);
    constexpr GuestAddr region = STRUCT_ADDR + 0x1A0;  // VkBufferCopy {src, dst, size}
    (void)memory_.write_u64(region, 0);
    (void)memory_.write_u64(region + 8, 0);
    (void)memory_.write_u64(region + 16, 16);
    (void)call({ordered, lo(first_buffer), hi(first_buffer), lo(second_buffer), hi(second_buffer), 1, region},
               &VulkanManager::impl_vkCmdCopyBuffer);
    ASSERT_EQ(call({ordered}, &VulkanManager::impl_vkEndCommandBuffer), VK_SUCCESS);
    put32(commands, ordered);
    ASSERT_EQ(call({queue, 1, submit, 0, 0}, &VulkanManager::impl_vkQueueSubmit), VK_SUCCESS);
    ASSERT_EQ(call({queue}, &VulkanManager::impl_vkQueueWaitIdle), VK_SUCCESS);
    EXPECT_GT(memory_.read_u64(mapped + 1024).value(), 0u);        // the timestamp
    EXPECT_EQ(memory_.read_u64(mapped + 1024 + 8).value(), 1u);    // available

    // Submissions holding such copies reach the GPU's queue while it is still
    // busy (spec "Queue Submission": vkQueueSubmit does not wait for the
    // work), and each still copies its own results in order.
    auto busy = ::vitreo::graphics::MetalDevice::instance().create_fence(0);
    ASSERT_NE(busy, nullptr);
    ASSERT_TRUE(memory_.write_bytes(mapped, marks.data(), marks.size()).is_ok());
    constexpr u32 submissions = 4;
    std::vector<u32> batch;
    for (u32 i = 0; i < submissions; ++i) {
        const u32 cb = static_cast<u32>(allocate_command_buffer(command_pool));
        ASSERT_EQ(begin(cb), VK_SUCCESS);
        for (u32 half = 0; half < 2; ++half) {
            const u32 at = half * 32;
            (void)call({cb, lo(pool), hi(pool), 0, 2}, &VulkanManager::impl_vkCmdResetQueryPool);
            (void)call({cb, l::stage_bottom, lo(pool), hi(pool), 0}, &VulkanManager::impl_vkCmdWriteTimestamp);
            (void)call({cb, lo(pool), hi(pool), 0, 1, lo(first_buffer), hi(first_buffer), at, 0, 16, 0,
                        l::query_result_64 | l::query_result_availability | l::query_result_wait},
                       &VulkanManager::impl_vkCmdCopyQueryPoolResults);
            (void)memory_.write_u64(region, at);
            (void)memory_.write_u64(region + 8, i * 32 + half * 16);
            (void)memory_.write_u64(region + 16, 16);
            (void)call({cb, lo(first_buffer), hi(first_buffer), lo(second_buffer), hi(second_buffer), 1, region},
                       &VulkanManager::impl_vkCmdCopyBuffer);
        }
        ASSERT_EQ(call({cb}, &VulkanManager::impl_vkEndCommandBuffer), VK_SUCCESS);
        batch.push_back(cb);
    }
    ASSERT_TRUE(busy->wait_gpu(1));
    for (const u32 cb : batch) {
        put32(commands, cb);
        EXPECT_EQ(call({queue, 1, submit, 0, 0}, &VulkanManager::impl_vkQueueSubmit), VK_SUCCESS);
    }
    EXPECT_TRUE(mgr_.queue_submitted_for_test(std::chrono::milliseconds(2000)));
    ASSERT_TRUE(busy->signal_cpu(1));
    ASSERT_EQ(call({queue}, &VulkanManager::impl_vkQueueWaitIdle), VK_SUCCESS);
    u64 previous = 0;
    for (u32 i = 0; i < submissions * 2; ++i) {
        const u64 stamp = memory_.read_u64(mapped + 1024 + i * 16).value();
        EXPECT_GE(stamp, previous) << i;
        EXPECT_NE(stamp, 0xEEEEEEEEEEEEEEEEull) << i;
        EXPECT_GT(stamp, 0u) << i;
        EXPECT_EQ(memory_.read_u64(mapped + 1024 + i * 16 + 8).value(), 1u) << i;
        previous = stamp;
    }
}

/// Runs @p glsl (one storage buffer at set 0, binding 0, built with
/// DISPATCH_BASE) over sixteen words that start as @p initial: @p record gets
/// the command buffer with pipeline and set bound, @p check the words' address
/// once the submission completed.
class VulkanComputeBufferTest : public VulkanManagerTest {
protected:
    void run_on_buffer(const char* glsl, u32 initial, const std::function<void(u32 command)>& record,
                       const std::function<void(GuestAddr words)>& check);
};

void VulkanComputeBufferTest::run_on_buffer(const char* glsl, u32 initial,
                                            const std::function<void(u32 command)>& record,
                                            const std::function<void(GuestAddr words)>& check) {
    namespace l = vulkan_instance_layout;
    if (!::vitreo::graphics::MetalDevice::instance().available()) GTEST_SKIP() << "no Metal device";
    ASSERT_TRUE(create_device());
    ::vitreo::graphics::glsl_compiler_init();
    ::vitreo::graphics::GlslCompileOptions gopts{};
    gopts.vulkan_semantics = true;
    std::vector<u32> spirv;
    ASSERT_TRUE(::vitreo::graphics::compile_glsl_to_spirv(glsl, ::vitreo::graphics::ShaderStage::Compute, gopts, spirv));
    auto m = make_marshaler();
    const auto call = [&](std::vector<u32> args, auto method) {
        set_args(std::move(args));
        (mgr_.*method)(m);
        return return_value();
    };
    const u32 dev = static_cast<u32>(device_handle_);
    std::vector<u8> zero(0x200, 0);
    const auto put32 = [&](GuestAddr at, u32 v) { (void)memory_.write_u32(at, v); };
    constexpr GuestAddr code = STRUCT_ADDR + 0x2000;
    (void)memory_.write_bytes(code, reinterpret_cast<const Byte*>(spirv.data()), spirv.size() * 4);
    (void)memory_.write_bytes(STRUCT_ADDR, zero.data(), 0x40);
    put32(STRUCT_ADDR + l::ShaderModuleCreateInfo_sType.x86, l::ShaderModuleCreateInfo_type);
    put32(STRUCT_ADDR + l::ShaderModuleCreateInfo_codeSize.x86, static_cast<u32>(spirv.size() * 4));
    put32(STRUCT_ADDR + l::ShaderModuleCreateInfo_pCode.x86, code);
    ASSERT_EQ(call({dev, STRUCT_ADDR, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateShaderModule), VK_SUCCESS);
    const u64 module = memory_.read_u64(OUT_ADDR).value();
    constexpr GuestAddr binding = STRUCT_ADDR + 0x100, set_info = STRUCT_ADDR + 0x140;
    (void)memory_.write_bytes(binding, zero.data(), 0x80);
    put32(binding + l::DescriptorSetLayoutBinding_descriptorType.x86, l::descriptor_storage_buffer);
    put32(binding + l::DescriptorSetLayoutBinding_descriptorCount.x86, 1);
    put32(binding + l::DescriptorSetLayoutBinding_stageFlags.x86, l::shader_stage_compute);
    put32(set_info + l::DescriptorSetLayoutCreateInfo_sType.x86, l::DescriptorSetLayoutCreateInfo_type);
    put32(set_info + l::DescriptorSetLayoutCreateInfo_bindingCount.x86, 1);
    put32(set_info + l::DescriptorSetLayoutCreateInfo_pBindings.x86, binding);
    ASSERT_EQ(call({dev, set_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateDescriptorSetLayout), VK_SUCCESS);
    const u64 set_layout = memory_.read_u64(OUT_ADDR).value();
    constexpr GuestAddr layouts = STRUCT_ADDR + 0x180, layout_info = STRUCT_ADDR + 0x1A0;
    (void)memory_.write_u64(layouts, set_layout);
    (void)memory_.write_bytes(layout_info, zero.data(), 0x30);
    put32(layout_info, l::PipelineLayoutCreateInfo_type);
    put32(layout_info + l::PipelineLayoutCreateInfo_setLayoutCount.x86, 1);
    put32(layout_info + l::PipelineLayoutCreateInfo_pSetLayouts.x86, layouts);
    ASSERT_EQ(call({dev, layout_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreatePipelineLayout), VK_SUCCESS);
    const u64 pipeline_layout = memory_.read_u64(OUT_ADDR).value();
    constexpr GuestAddr pipeline_info = STRUCT_ADDR + 0x200, entry = STRUCT_ADDR + 0x2F0;
    (void)memory_.write_bytes(pipeline_info, zero.data(), 0x100);
    (void)memory_.write_bytes(entry, reinterpret_cast<const Byte*>("main"), 5);
    put32(pipeline_info, l::ComputePipelineCreateInfo_type);
    put32(pipeline_info + l::ComputePipelineCreateInfo_flags.x86, l::pipeline_dispatch_base);
    (void)memory_.write_u64(pipeline_info + l::ComputePipelineCreateInfo_layout.x86, pipeline_layout);
    put32(pipeline_info + l::ComputePipelineCreateInfo_layout.x86 + 16, ~0u);  // basePipelineIndex
    const GuestAddr stage = pipeline_info + l::ComputePipelineCreateInfo_stage.x86;
    put32(stage, l::PipelineShaderStageCreateInfo_type);
    put32(stage + l::PipelineShaderStageCreateInfo_stage.x86, l::shader_stage_compute);
    (void)memory_.write_u64(stage + l::PipelineShaderStageCreateInfo_module.x86, module);
    put32(stage + l::PipelineShaderStageCreateInfo_pName.x86, entry);
    ASSERT_EQ(call({dev, 0, 0, 1, pipeline_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateComputePipelines), VK_SUCCESS);
    const u64 pipeline = memory_.read_u64(OUT_ADDR).value();
    const u64 memory = allocate_memory(4096);
    const GuestAddr mapped = map_memory(memory, 0, 4096);
    const u64 ssbo = create_buffer(256, l::buffer_storage_usage);
    ASSERT_TRUE(mapped && ssbo && bind_buffer(ssbo, memory, 0));
    for (u32 i = 0; i < 16; ++i) put32(mapped + i * 4, initial);
    constexpr GuestAddr sizes = STRUCT_ADDR + 0x300, pool_info = STRUCT_ADDR + 0x320, alloc_info = STRUCT_ADDR + 0x340;
    put32(sizes, l::descriptor_storage_buffer);
    put32(sizes + 4, 1);
    (void)memory_.write_bytes(pool_info, zero.data(), 0x20);
    put32(pool_info + l::DescriptorPoolCreateInfo_sType.x86, l::DescriptorPoolCreateInfo_type);
    put32(pool_info + l::DescriptorPoolCreateInfo_maxSets.x86, 1);
    put32(pool_info + l::DescriptorPoolCreateInfo_poolSizeCount.x86, 1);
    put32(pool_info + l::DescriptorPoolCreateInfo_pPoolSizes.x86, sizes);
    ASSERT_EQ(call({dev, pool_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateDescriptorPool), VK_SUCCESS);
    const u64 pool = memory_.read_u64(OUT_ADDR).value();
    (void)memory_.write_bytes(alloc_info, zero.data(), 0x20);
    put32(alloc_info + l::DescriptorSetAllocateInfo_sType.x86, l::DescriptorSetAllocateInfo_type);
    (void)memory_.write_u64(alloc_info + l::DescriptorSetAllocateInfo_descriptorPool.x86, pool);
    put32(alloc_info + l::DescriptorSetAllocateInfo_descriptorSetCount.x86, 1);
    put32(alloc_info + l::DescriptorSetAllocateInfo_pSetLayouts.x86, layouts);
    ASSERT_EQ(call({dev, alloc_info, OUT_ADDR}, &VulkanManager::impl_vkAllocateDescriptorSets), VK_SUCCESS);
    const u64 set = memory_.read_u64(OUT_ADDR).value();
    constexpr GuestAddr write = STRUCT_ADDR + 0x380, info = STRUCT_ADDR + 0x3E0;
    (void)memory_.write_bytes(write, zero.data(), 0x40);
    (void)memory_.write_u64(info, ssbo);
    (void)memory_.write_u64(info + 8, 0);
    (void)memory_.write_u64(info + 16, ~0ull);
    put32(write + l::WriteDescriptorSet_sType.x86, l::WriteDescriptorSet_type);
    (void)memory_.write_u64(write + l::WriteDescriptorSet_dstSet.x86, set);
    put32(write + l::WriteDescriptorSet_descriptorCount.x86, 1);
    put32(write + l::WriteDescriptorSet_descriptorType.x86, l::descriptor_storage_buffer);
    put32(write + l::WriteDescriptorSet_pBufferInfo.x86, info);
    (void)call({dev, 1, write, 0, 0}, &VulkanManager::impl_vkUpdateDescriptorSets);
    const u32 command = static_cast<u32>(allocate_command_buffer(create_command_pool()));
    constexpr GuestAddr begin_info = STRUCT_ADDR + 0x400;
    (void)memory_.write_bytes(begin_info, zero.data(), 0x20);
    put32(begin_info, l::CommandBufferBeginInfo_type);
    ASSERT_EQ(call({command, begin_info}, &VulkanManager::impl_vkBeginCommandBuffer), VK_SUCCESS);
    (void)call({command, l::bind_compute, static_cast<u32>(pipeline), static_cast<u32>(pipeline >> 32)},
               &VulkanManager::impl_vkCmdBindPipeline);
    constexpr GuestAddr set_list = STRUCT_ADDR + 0x440;
    (void)memory_.write_u64(set_list, set);
    (void)call({command, l::bind_compute, static_cast<u32>(pipeline_layout), static_cast<u32>(pipeline_layout >> 32), 0, 1,
                set_list, 0, 0}, &VulkanManager::impl_vkCmdBindDescriptorSets);
    record(command);
    ASSERT_EQ(call({command}, &VulkanManager::impl_vkEndCommandBuffer), VK_SUCCESS);
    ASSERT_EQ(call({dev, 0, 0, OUT_ADDR}, &VulkanManager::impl_vkGetDeviceQueue), VK_SUCCESS);
    const u32 queue = read_u32(OUT_ADDR);
    constexpr GuestAddr commands = STRUCT_ADDR + 0x460, submit = STRUCT_ADDR + 0x480;
    put32(commands, command);
    (void)memory_.write_bytes(submit, zero.data(), 0x40);
    put32(submit, l::SubmitInfo_type);
    put32(submit + l::SubmitInfo_commandBufferCount.x86, 1);
    put32(submit + l::SubmitInfo_pCommandBuffers.x86, commands);
    ASSERT_EQ(call({queue, 1, submit, 0, 0}, &VulkanManager::impl_vkQueueSubmit), VK_SUCCESS);
    ASSERT_EQ(call({queue}, &VulkanManager::impl_vkQueueWaitIdle), VK_SUCCESS);
    check(mapped);
}

TEST_F(VulkanComputeBufferTest, DispatchBaseOffsetsWorkgroupAndGlobalIds) {
    run_on_buffer(R"(
#version 450
layout(local_size_x = 2) in;
layout(std430, set = 0, binding = 0) buffer Out { uint words[]; } results;
void main() {
    uint at = gl_GlobalInvocationID.x;
    results.words[at * 2u] = gl_WorkGroupID.x;
    results.words[at * 2u + 1u] = gl_GlobalInvocationID.x;
}
)", 0xFFFFFFFFu, [&](u32 command) {
        auto m = make_marshaler();
        set_args({command, 2, 0, 0, 1, 1, 1});
        mgr_.impl_vkCmdDispatchBase(m);
    }, [&](GuestAddr mapped) {
        // Base group 2, local size 2: invocations 4 and 5 in workgroup 2.
        EXPECT_EQ(read_u32(mapped + 8 * 4), 2u);
        EXPECT_EQ(read_u32(mapped + 9 * 4), 4u);
        EXPECT_EQ(read_u32(mapped + 10 * 4), 2u);
        EXPECT_EQ(read_u32(mapped + 11 * 4), 5u);
        EXPECT_EQ(read_u32(mapped), 0xFFFFFFFFu) << "invocations 0-3 did not run";
    });
}

// Spec, "Execution and Memory Dependencies": dispatches overlap unless a
// barrier orders them. Each dispatch here reads what the one before it wrote,
// after a long loop, so a missing order loses steps.
TEST_F(VulkanComputeBufferTest, BarriersOrderDispatchesThatMayOtherwiseOverlap) {
    namespace l = vulkan_instance_layout;
    constexpr u32 kSteps = 64;
    run_on_buffer(R"(
#version 450
layout(local_size_x = 16) in;
layout(std430, set = 0, binding = 0) buffer Words { uint words[]; } data;
void main() {
    uint at = gl_LocalInvocationID.x;
    uint value = data.words[at];
    uint spin = value + at;
    for (uint i = 0u; i < 2000u; ++i) spin = spin * 1664525u + 1013904223u;
    data.words[at] = value * 3u + (spin == 0xFFFFFFFFu && at == 77u ? 2u : 1u);
}
)", 0u, [&](u32 command) {
        auto m = make_marshaler();
        constexpr GuestAddr barrier = STRUCT_ADDR + 0x4C0;
        (void)memory_.write_u32(barrier + l::MemoryBarrier_sType.x86, l::MemoryBarrier_type);
        (void)memory_.write_u32(barrier + l::MemoryBarrier_pNext.x86, 0);
        (void)memory_.write_u32(barrier + l::MemoryBarrier_dstAccessMask.x86, l::access_shader_write);
        for (u32 step = 0; step < kSteps; ++step) {
            if (step != 0) {
                // A memory dependency, then an execution dependency alone
                // (the write is made available by the ones around it).
                (void)memory_.write_u32(barrier + l::MemoryBarrier_srcAccessMask.x86,
                                        step % 2 ? l::access_shader_write : 0u);
                const u32 stage = 0x800;  // VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT
                set_args({command, stage, stage, 0, 1, barrier, 0, 0, 0, 0});
                mgr_.impl_vkCmdPipelineBarrier(m);
            }
            set_args({command, 1, 1, 1});
            mgr_.impl_vkCmdDispatch(m);
        }
    }, [&](GuestAddr words) {
        u32 expected = 0;
        for (u32 step = 0; step < kSteps; ++step) expected = expected * 3u + 1u;
        for (u32 i = 0; i < 16; ++i) EXPECT_EQ(read_u32(words + i * 4), expected) << "word " << i;
    });
}

// Vulkan spec "Submission Order": command buffers of one submission run in the
// order pCommandBuffers gives them, however the submission reaches the GPU.
// Forty of them each copy what the one before wrote. The backend is handed the
// submission in several runs, so the first can start before the last arrives.
TEST_F(VulkanManagerTest, ManyCommandBuffersRunInOrderAndReachTheBackendInRuns) {
    namespace l = vulkan_instance_layout;
    if (!::vitreo::graphics::MetalDevice::instance().available()) GTEST_SKIP() << "no Metal device";
    ASSERT_TRUE(create_device());
    auto m = make_marshaler();
    const auto call = [&](std::vector<u32> args, auto method) {
        set_args(std::move(args));
        (mgr_.*method)(m);
        return return_value();
    };
    const auto lo = [](u64 v) { return static_cast<u32>(v); };
    const auto hi = [](u64 v) { return static_cast<u32>(v >> 32); };
    const auto put32 = [&](GuestAddr at, u32 v) { ASSERT_TRUE(memory_.write_u32(at, v).is_ok()); };
    const auto put64 = [&](GuestAddr at, u64 v) { ASSERT_TRUE(memory_.write_u64(at, v).is_ok()); };
    constexpr u32 kCommands = 40, kStep = 256;
    const u32 dev = static_cast<u32>(device_handle_);
    const u64 host = allocate_memory(u64{kStep} * (kCommands + 1));
    ASSERT_NE(host, 0u);
    std::vector<u64> buffers;
    for (u32 i = 0; i <= kCommands; ++i) {
        buffers.push_back(create_buffer(kStep, l::buffer_transfer_src | l::buffer_transfer_dst));
        ASSERT_NE(buffers.back(), 0u);
        ASSERT_TRUE(bind_buffer(buffers.back(), host, u64{i} * kStep));
    }
    const GuestAddr mapped = map_memory(host, 0, u64{kStep} * (kCommands + 1));
    ASSERT_NE(mapped, 0u);
    for (u32 i = 0; i <= kCommands; ++i) put32(mapped + i * kStep, i ? 0u : 0xC0FFEEu);

    constexpr GuestAddr begin = STRUCT_ADDR + 0x100, region = STRUCT_ADDR + 0x140, barrier = STRUCT_ADDR + 0x180,
                        submit = STRUCT_ADDR + 0x1C0, commands = STRUCT_ADDR + 0x200;
    const std::vector<u8> zero(0x100, 0);
    const u64 pool = create_command_pool();
    std::vector<u32> recorded;
    for (u32 i = 0; i < kCommands; ++i) recorded.push_back(static_cast<u32>(allocate_command_buffer(pool)));
    ASSERT_TRUE(memory_.write_bytes(begin, zero.data(), zero.size()).is_ok());
    put32(begin, l::CommandBufferBeginInfo_type);
    put32(begin + l::CommandBufferBeginInfo_flags(false), l::command_one_time);
    put64(region + 16, kStep);
    put32(barrier + l::MemoryBarrier_sType.x86, l::MemoryBarrier_type);
    put32(barrier + l::MemoryBarrier_srcAccessMask.x86, l::access_transfer_write);
    put32(barrier + l::MemoryBarrier_dstAccessMask.x86, l::access_transfer_read);
    for (u32 i = 0; i < kCommands; ++i) {
        const u32 command = recorded[i];
        ASSERT_NE(command, 0u);
        ASSERT_EQ(call({command, begin}, &VulkanManager::impl_vkBeginCommandBuffer), VK_SUCCESS);
        (void)call({command, l::stage_transfer, l::stage_transfer, 0, 1, barrier, 0, 0, 0, 0},
                   &VulkanManager::impl_vkCmdPipelineBarrier);
        (void)call({command, lo(buffers[i]), hi(buffers[i]), lo(buffers[i + 1]), hi(buffers[i + 1]), 1, region},
                   &VulkanManager::impl_vkCmdCopyBuffer);
        ASSERT_EQ(call({command}, &VulkanManager::impl_vkEndCommandBuffer), VK_SUCCESS);
        put32(commands + i * 4, command);
    }
    ASSERT_TRUE(memory_.write_bytes(submit, zero.data(), l::SubmitInfo_size.x86).is_ok());
    put32(submit + l::SubmitInfo_sType.x86, l::SubmitInfo_type);
    put32(submit + l::SubmitInfo_commandBufferCount.x86, kCommands);
    put32(submit + l::SubmitInfo_pCommandBuffers.x86, commands);
    ASSERT_EQ(call({dev, 0, 0, OUT_ADDR}, &VulkanManager::impl_vkGetDeviceQueue), VK_SUCCESS);
    const u32 queue = read_u32(OUT_ADDR);
    auto& stream = ::vitreo::graphics::MetalSubmitQueue::instance();
    const u64 before = stream.recording_generation();
    ASSERT_EQ(call({queue, 1, submit, 0, 0}, &VulkanManager::impl_vkQueueSubmit), VK_SUCCESS);
    ASSERT_EQ(call({queue}, &VulkanManager::impl_vkQueueWaitIdle), VK_SUCCESS);
    EXPECT_GE(stream.recording_generation() - before, 3u) << "40 command buffers went over in one piece";
    for (u32 i = 0; i <= kCommands; ++i) EXPECT_EQ(read_u32(mapped + i * kStep), 0xC0FFEEu) << "buffer " << i;
}

TEST_F(VulkanManagerTest, TimelineSemaphoreWaitBeforeSignalReleasesQueuedWork) {
    namespace l = vulkan_instance_layout;
    if (!::vitreo::graphics::MetalDevice::instance().available()) GTEST_SKIP() << "no Metal device";
    auto m = make_marshaler();
    const auto call = [&](std::vector<u32> args, auto method) {
        set_args(std::move(args));
        (mgr_.*method)(m);
        return return_value();
    };
    std::vector<u8> zero(0x200, 0);
    const auto put32 = [&](GuestAddr at, u32 v) { (void)memory_.write_u32(at, v); };
    // A device with Vulkan12Features::timelineSemaphore.
    const u32 physical = physical_device();
    constexpr GuestAddr info = STRUCT_ADDR, v12 = STRUCT_ADDR + 0x100;
    (void)memory_.write_bytes(info, zero.data(), 0x100);
    (void)memory_.write_bytes(v12, zero.data(), l::PhysicalDeviceVulkan12Features_size.x86);
    put32(v12, l::Vulkan12Features_type);
    put32(v12 + l::PhysicalDeviceVulkan12Features_timelineSemaphore.x86, 1);
    put32(info, l::DeviceCreateInfo_type);
    put32(info + l::DeviceCreateInfo_pNext.x86, v12);
    ASSERT_EQ(call({physical, info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateDevice), VK_SUCCESS);
    const u32 dev = read_u32(OUT_ADDR);
    // Timeline semaphore at 0.
    constexpr GuestAddr type_info = STRUCT_ADDR + 0x200, sem_info = STRUCT_ADDR + 0x220;
    (void)memory_.write_bytes(type_info, zero.data(), 0x40);
    put32(type_info + l::SemaphoreTypeCreateInfo_sType.x86, l::SemaphoreTypeCreateInfo_type);
    put32(type_info + l::SemaphoreTypeCreateInfo_semaphoreType.x86, l::semaphore_type_timeline);
    put32(sem_info + l::SemaphoreCreateInfo_sType.x86, l::SemaphoreCreateInfo_type);
    put32(sem_info + l::SemaphoreCreateInfo_pNext.x86, type_info);
    ASSERT_EQ(call({dev, sem_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateSemaphore), VK_SUCCESS);
    const u64 semaphore = memory_.read_u64(OUT_ADDR).value();
    // A submission waiting for 1 and signalling 2.
    ASSERT_EQ(call({dev, 0, 0, OUT_ADDR}, &VulkanManager::impl_vkGetDeviceQueue), VK_SUCCESS);
    const u32 queue = read_u32(OUT_ADDR);
    constexpr GuestAddr submit = STRUCT_ADDR + 0x280, timeline = STRUCT_ADDR + 0x2C0, values = STRUCT_ADDR + 0x300;
    constexpr GuestAddr semaphores = STRUCT_ADDR + 0x320, stages = STRUCT_ADDR + 0x330;
    (void)memory_.write_u64(semaphores, semaphore);
    put32(stages, l::stage_all);
    (void)memory_.write_u64(values, 1);
    (void)memory_.write_u64(values + 8, 2);
    (void)memory_.write_bytes(timeline, zero.data(), 0x30);
    put32(timeline + l::TimelineSemaphoreSubmitInfo_sType.x86, l::TimelineSemaphoreSubmitInfo_type);
    put32(timeline + l::TimelineSemaphoreSubmitInfo_waitSemaphoreValueCount.x86, 1);
    put32(timeline + l::TimelineSemaphoreSubmitInfo_pWaitSemaphoreValues.x86, values);
    put32(timeline + l::TimelineSemaphoreSubmitInfo_signalSemaphoreValueCount.x86, 1);
    put32(timeline + l::TimelineSemaphoreSubmitInfo_pSignalSemaphoreValues.x86, values + 8);
    (void)memory_.write_bytes(submit, zero.data(), 0x40);
    put32(submit + l::SubmitInfo_sType.x86, l::SubmitInfo_type);
    put32(submit + l::SubmitInfo_pNext.x86, timeline);
    put32(submit + l::SubmitInfo_waitSemaphoreCount.x86, 1);
    put32(submit + l::SubmitInfo_pWaitSemaphores.x86, semaphores);
    put32(submit + l::SubmitInfo_pWaitDstStageMask.x86, stages);
    put32(submit + l::SubmitInfo_signalSemaphoreCount.x86, 1);
    put32(submit + l::SubmitInfo_pSignalSemaphores.x86, semaphores);
    // Returns at once although nothing has signalled 1 yet.
    ASSERT_EQ(call({queue, 1, submit, 0, 0}, &VulkanManager::impl_vkQueueSubmit), VK_SUCCESS);
    const auto counter = [&] {
        (void)call({dev, static_cast<u32>(semaphore), static_cast<u32>(semaphore >> 32), OUT_ADDR},
                   &VulkanManager::impl_vkGetSemaphoreCounterValue);
        return memory_.read_u64(OUT_ADDR).value();
    };
    EXPECT_EQ(counter(), 0u);
    // Waiting for 2 with a zero timeout times out.
    constexpr GuestAddr wait = STRUCT_ADDR + 0x340;
    (void)memory_.write_bytes(wait, zero.data(), 0x30);
    put32(wait + l::SemaphoreWaitInfo_sType.x86, l::SemaphoreWaitInfo_type);
    put32(wait + l::SemaphoreWaitInfo_semaphoreCount.x86, 1);
    put32(wait + l::SemaphoreWaitInfo_pSemaphores.x86, semaphores);
    put32(wait + l::SemaphoreWaitInfo_pValues.x86, values + 8);
    EXPECT_EQ(call({dev, wait, 0, 0}, &VulkanManager::impl_vkWaitSemaphores), l::timeout);
    // The host signals 1: the queued submission runs and signals 2.
    constexpr GuestAddr signal = STRUCT_ADDR + 0x380;
    (void)memory_.write_bytes(signal, zero.data(), 0x20);
    put32(signal + l::SemaphoreSignalInfo_sType.x86, l::SemaphoreSignalInfo_type);
    (void)memory_.write_u64(signal + l::SemaphoreSignalInfo_semaphore.x86, semaphore);
    (void)memory_.write_u64(signal + l::SemaphoreSignalInfo_value.x86, 1);
    ASSERT_EQ(call({dev, signal}, &VulkanManager::impl_vkSignalSemaphore), VK_SUCCESS);
    EXPECT_EQ(call({dev, wait, 0xFFFFFFFFu, 0xFFFFFFFFu}, &VulkanManager::impl_vkWaitSemaphores), VK_SUCCESS);
    EXPECT_EQ(counter(), 2u);
    // A signal below the current value is refused.
    EXPECT_EQ(call({dev, signal}, &VulkanManager::impl_vkSignalSemaphore), l::validation_failed);
    // A submission that waits for the value of an earlier one on this queue
    // goes to the GPU behind it, before the host has seen that one complete.
    // The value still becomes visible only with the completion.
    mgr_.hold_retiring_for_test(true);
    for (u64 value = 2; value <= 3; ++value) {
        (void)memory_.write_u64(values, value);
        (void)memory_.write_u64(values + 8, value + 1);
        ASSERT_EQ(call({queue, 1, submit, 0, 0}, &VulkanManager::impl_vkQueueSubmit), VK_SUCCESS);
    }
    EXPECT_TRUE(mgr_.queue_submitted_for_test(std::chrono::seconds(2)));
    EXPECT_EQ(counter(), 2u);
    mgr_.hold_retiring_for_test(false);
    (void)memory_.write_u64(values + 8, 4);
    EXPECT_EQ(call({dev, wait, 0xFFFFFFFFu, 0xFFFFFFFFu}, &VulkanManager::impl_vkWaitSemaphores), VK_SUCCESS);
    EXPECT_EQ(counter(), 4u);
    EXPECT_EQ(call({dev}, &VulkanManager::impl_vkDeviceWaitIdle), VK_SUCCESS);
    // The threads a frame passes through run ahead of the guest's: job threads
    // that fill every core would otherwise keep the GPU and the fences waiting.
    EXPECT_EQ(host_thread_qos("vitreo-vk-queue"), QOS_CLASS_USER_INTERACTIVE);
    EXPECT_EQ(host_thread_qos("vitreo-vk-retire"), QOS_CLASS_USER_INTERACTIVE);
}

// VUID-vkFreeDescriptorSets-pDescriptorSets-00309: a set recorded into a
// command buffer stays in use until every submission of it has completed. Two
// command buffers share the set, so one of them going away must not release it.
TEST_F(VulkanManagerTest, DescriptorSetIsInUseWhileAnyRecordingCommandBufferIsPending) {
    namespace l = vulkan_instance_layout;
    if (!::vitreo::graphics::MetalDevice::instance().available()) GTEST_SKIP() << "no Metal device";
    auto m = make_marshaler();
    const auto call = [&](std::vector<u32> args, auto method) {
        set_args(std::move(args));
        (mgr_.*method)(m);
        return return_value();
    };
    const std::vector<u8> zero(0x1000, 0);
    (void)memory_.write_bytes(STRUCT_ADDR, zero.data(), zero.size());
    const auto put32 = [&](GuestAddr at, u32 v) { (void)memory_.write_u32(at, v); };
    const auto put64 = [&](GuestAddr at, u64 v) { (void)memory_.write_u64(at, v); };
    const auto lo = [](u64 v) { return static_cast<u32>(v); };
    const auto hi = [](u64 v) { return static_cast<u32>(v >> 32); };
    const auto out64 = [&] { return memory_.read_u64(OUT_ADDR).value(); };
    // A device with timeline semaphores.
    constexpr GuestAddr info = STRUCT_ADDR, v12 = STRUCT_ADDR + 0x100;
    const u32 physical = physical_device();
    (void)memory_.write_bytes(STRUCT_ADDR, zero.data(), zero.size());
    put32(v12, l::Vulkan12Features_type);
    put32(v12 + l::PhysicalDeviceVulkan12Features_timelineSemaphore.x86, 1);
    put32(info, l::DeviceCreateInfo_type);
    put32(info + l::DeviceCreateInfo_pNext.x86, v12);
    ASSERT_EQ(call({physical, info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateDevice), VK_SUCCESS);
    const u32 dev = read_u32(OUT_ADDR);
    device_handle_ = dev;
    // One set of one storage buffer, from a FREE_DESCRIPTOR_SET pool.
    constexpr GuestAddr bindings = STRUCT_ADDR + 0x300, set_info = STRUCT_ADDR + 0x340, layouts = STRUCT_ADDR + 0x380;
    put32(bindings + l::DescriptorSetLayoutBinding_descriptorType.x86, l::descriptor_storage_buffer);
    put32(bindings + l::DescriptorSetLayoutBinding_descriptorCount.x86, 1);
    put32(bindings + l::DescriptorSetLayoutBinding_stageFlags.x86, l::shader_stage_compute);
    put32(set_info + l::DescriptorSetLayoutCreateInfo_sType.x86, l::DescriptorSetLayoutCreateInfo_type);
    put32(set_info + l::DescriptorSetLayoutCreateInfo_bindingCount.x86, 1);
    put32(set_info + l::DescriptorSetLayoutCreateInfo_pBindings.x86, bindings);
    ASSERT_EQ(call({dev, set_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateDescriptorSetLayout), VK_SUCCESS);
    put64(layouts, out64());
    constexpr GuestAddr layout_info = STRUCT_ADDR + 0x3C0;
    put32(layout_info, l::PipelineLayoutCreateInfo_type);
    put32(layout_info + l::PipelineLayoutCreateInfo_setLayoutCount.x86, 1);
    put32(layout_info + l::PipelineLayoutCreateInfo_pSetLayouts.x86, layouts);
    ASSERT_EQ(call({dev, layout_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreatePipelineLayout), VK_SUCCESS);
    const u64 pipeline_layout = out64();
    constexpr GuestAddr sizes = STRUCT_ADDR + 0x400, pool_info = STRUCT_ADDR + 0x420, alloc_info = STRUCT_ADDR + 0x460;
    put32(sizes, l::descriptor_storage_buffer);
    put32(sizes + 4, 1);
    put32(pool_info + l::DescriptorPoolCreateInfo_sType.x86, l::DescriptorPoolCreateInfo_type);
    put32(pool_info + l::DescriptorPoolCreateInfo_flags.x86, l::descriptor_pool_free_set);
    put32(pool_info + l::DescriptorPoolCreateInfo_maxSets.x86, 1);
    put32(pool_info + l::DescriptorPoolCreateInfo_poolSizeCount.x86, 1);
    put32(pool_info + l::DescriptorPoolCreateInfo_pPoolSizes.x86, sizes);
    ASSERT_EQ(call({dev, pool_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateDescriptorPool), VK_SUCCESS);
    const u64 pool = out64();
    put32(alloc_info + l::DescriptorSetAllocateInfo_sType.x86, l::DescriptorSetAllocateInfo_type);
    put64(alloc_info + l::DescriptorSetAllocateInfo_descriptorPool.x86, pool);
    put32(alloc_info + l::DescriptorSetAllocateInfo_descriptorSetCount.x86, 1);
    put32(alloc_info + l::DescriptorSetAllocateInfo_pSetLayouts.x86, layouts);
    constexpr GuestAddr set_list = STRUCT_ADDR + 0x4A0;
    ASSERT_EQ(call({dev, alloc_info, set_list}, &VulkanManager::impl_vkAllocateDescriptorSets), VK_SUCCESS);
    const auto free_set = [&] {
        return call({dev, lo(pool), hi(pool), 1, set_list}, &VulkanManager::impl_vkFreeDescriptorSets);
    };
    // Timeline semaphore at 0, and submissions that wait for a value of it.
    constexpr GuestAddr type_info = STRUCT_ADDR + 0x4C0, sem_info = STRUCT_ADDR + 0x4E0;
    put32(type_info + l::SemaphoreTypeCreateInfo_sType.x86, l::SemaphoreTypeCreateInfo_type);
    put32(type_info + l::SemaphoreTypeCreateInfo_semaphoreType.x86, l::semaphore_type_timeline);
    put32(sem_info + l::SemaphoreCreateInfo_sType.x86, l::SemaphoreCreateInfo_type);
    put32(sem_info + l::SemaphoreCreateInfo_pNext.x86, type_info);
    ASSERT_EQ(call({dev, sem_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateSemaphore), VK_SUCCESS);
    const u64 semaphore = out64();
    const u64 command_pool = create_command_pool();
    ASSERT_EQ(call({dev, 0, 0, OUT_ADDR}, &VulkanManager::impl_vkGetDeviceQueue), VK_SUCCESS);
    const u32 queue = read_u32(OUT_ADDR);
    constexpr GuestAddr begin_info = STRUCT_ADDR + 0x540;
    put32(begin_info, l::CommandBufferBeginInfo_type);
    const auto record = [&]() -> u32 {
        const u32 command = static_cast<u32>(allocate_command_buffer(command_pool));
        if (!command || call({command, begin_info}, &VulkanManager::impl_vkBeginCommandBuffer) != VK_SUCCESS) return 0;
        (void)call({command, l::bind_compute, lo(pipeline_layout), hi(pipeline_layout), 0, 1, set_list, 0, 0},
                   &VulkanManager::impl_vkCmdBindDescriptorSets);
        return call({command}, &VulkanManager::impl_vkEndCommandBuffer) == VK_SUCCESS ? command : 0;
    };
    constexpr GuestAddr submit = STRUCT_ADDR + 0x580, timeline = STRUCT_ADDR + 0x5C0, value = STRUCT_ADDR + 0x600;
    constexpr GuestAddr semaphores = STRUCT_ADDR + 0x610, stages = STRUCT_ADDR + 0x620, commands = STRUCT_ADDR + 0x630;
    const auto submit_after = [&](u32 command, u64 wait_value) {
        put64(semaphores, semaphore);
        put32(stages, l::stage_all);
        put64(value, wait_value);
        put32(commands, command);
        put32(timeline + l::TimelineSemaphoreSubmitInfo_sType.x86, l::TimelineSemaphoreSubmitInfo_type);
        put32(timeline + l::TimelineSemaphoreSubmitInfo_waitSemaphoreValueCount.x86, 1);
        put32(timeline + l::TimelineSemaphoreSubmitInfo_pWaitSemaphoreValues.x86, value);
        put32(submit + l::SubmitInfo_sType.x86, l::SubmitInfo_type);
        put32(submit + l::SubmitInfo_pNext.x86, timeline);
        put32(submit + l::SubmitInfo_waitSemaphoreCount.x86, 1);
        put32(submit + l::SubmitInfo_pWaitSemaphores.x86, semaphores);
        put32(submit + l::SubmitInfo_pWaitDstStageMask.x86, stages);
        put32(submit + l::SubmitInfo_commandBufferCount.x86, 1);
        put32(submit + l::SubmitInfo_pCommandBuffers.x86, commands);
        return call({queue, 1, submit, 0, 0}, &VulkanManager::impl_vkQueueSubmit);
    };
    const auto signal_to = [&](u64 to) {
        constexpr GuestAddr signal = STRUCT_ADDR + 0x680;
        put32(signal + l::SemaphoreSignalInfo_sType.x86, l::SemaphoreSignalInfo_type);
        put64(signal + l::SemaphoreSignalInfo_semaphore.x86, semaphore);
        put64(signal + l::SemaphoreSignalInfo_value.x86, to);
        return call({dev, signal}, &VulkanManager::impl_vkSignalSemaphore);
    };
    const u32 first = record(), second = record(), recorded_only = record();
    ASSERT_TRUE(first && second && recorded_only);
    ASSERT_EQ(submit_after(first, 1), VK_SUCCESS);
    ASSERT_EQ(submit_after(second, 1), VK_SUCCESS);
    EXPECT_EQ(free_set(), l::validation_failed) << "two pending command buffers";
    EXPECT_EQ(call({dev, lo(pool), hi(pool), 0}, &VulkanManager::impl_vkResetDescriptorPool), l::validation_failed);
    // Freeing one pending command buffer (invalid usage) drops only its own use.
    put32(commands, first);
    (void)call({dev, lo(command_pool), hi(command_pool), 1, commands}, &VulkanManager::impl_vkFreeCommandBuffers);
    EXPECT_EQ(free_set(), l::validation_failed) << "one still pending";
    ASSERT_EQ(signal_to(1), VK_SUCCESS);
    ASSERT_EQ(call({queue}, &VulkanManager::impl_vkQueueWaitIdle), VK_SUCCESS);
    // Completed: executable command buffers do not keep the set in use, and a
    // resubmission counts again.
    ASSERT_EQ(submit_after(second, 2), VK_SUCCESS);
    EXPECT_EQ(free_set(), l::validation_failed) << "pending again";
    ASSERT_EQ(signal_to(2), VK_SUCCESS);
    ASSERT_EQ(call({queue}, &VulkanManager::impl_vkQueueWaitIdle), VK_SUCCESS);
    EXPECT_EQ(free_set(), VK_SUCCESS);
}

TEST_F(VulkanManagerTest, Properties2FillsEveryCoreChainStructure) {
    namespace l = vulkan_instance_layout;
    const u32 physical = physical_device();
    std::vector<u8> poison(0x1000, 0xCC);
    constexpr GuestAddr props = STRUCT_ADDR, id = STRUCT_ADDR + 0x400, subgroup = STRUCT_ADDR + 0x480,
                        v12 = STRUCT_ADDR + 0x500, unknown = STRUCT_ADDR + 0xA00;
    (void)memory_.write_bytes(props, poison.data(), poison.size());
    (void)memory_.write_u32(props, l::Properties2_type);
    (void)memory_.write_u32(props + 4, id);
    (void)memory_.write_u32(id, l::IDProperties_type);
    (void)memory_.write_u32(id + 4, subgroup);
    (void)memory_.write_u32(subgroup, l::SubgroupProperties_type);
    (void)memory_.write_u32(subgroup + 4, v12);
    (void)memory_.write_u32(v12, l::Vulkan12Properties_type);
    (void)memory_.write_u32(v12 + 4, unknown);
    (void)memory_.write_u32(unknown, 0x7FFFFFF0u);
    (void)memory_.write_u32(unknown + 4, 0);
    set_args({physical, props});
    auto m = make_marshaler();
    mgr_.impl_vkGetPhysicalDeviceProperties2(m);
    // The LUID DXGI reports for the adapter (dxgi.hpp ADAPTER_LUID_*).
    EXPECT_EQ(read_u32(id + l::PhysicalDeviceIDProperties_deviceLUID.x86), 0x5654524Du);
    EXPECT_EQ(read_u32(id + l::PhysicalDeviceIDProperties_deviceLUID.x86 + 4), 1u);
    EXPECT_EQ(read_u32(id + l::PhysicalDeviceIDProperties_deviceLUIDValid.x86), 1u);
    EXPECT_EQ(read_u32(id + l::PhysicalDeviceIDProperties_deviceNodeMask.x86), 1u);
    // Vulkan 1.1 requires subgroups of at least one invocation with BASIC in compute.
    EXPECT_GE(read_u32(subgroup + l::PhysicalDeviceSubgroupProperties_subgroupSize.x86), 1u);
    EXPECT_TRUE(read_u32(subgroup + l::PhysicalDeviceSubgroupProperties_supportedStages.x86) & 0x20u);
    EXPECT_TRUE(read_u32(subgroup + l::PhysicalDeviceSubgroupProperties_supportedOperations.x86) & l::subgroup_basic);
    EXPECT_EQ(memory_.read_u8(v12 + l::PhysicalDeviceVulkan12Properties_driverName.x86).value(), 'V');
    EXPECT_GE(memory_.read_u64(v12 + l::PhysicalDeviceVulkan12Properties_maxTimelineSemaphoreValueDifference.x86).value(),
              (1ull << 31) - 1);
    EXPECT_EQ(read_u32(v12 + l::PhysicalDeviceVulkan12Properties_supportedDepthResolveModes.x86) &
                  l::resolve_mode_sample_zero, l::resolve_mode_sample_zero);
    EXPECT_EQ(read_u32(v12 + l::PhysicalDeviceVulkan12Properties_shaderSignedZeroInfNanPreserveFloat32.x86), 1u);
    EXPECT_EQ(read_u32(unknown + 8), 0xCCCCCCCCu) << "unknown structures are untouched";
}

TEST_F(VulkanManagerTest, MultiviewDrawsEachViewIntoItsLayerWithViewIndex) {
    namespace l = vulkan_instance_layout;
    if (!::vitreo::graphics::MetalDevice::instance().available()) GTEST_SKIP() << "no Metal device";
    auto m = make_marshaler();
    const auto call = [&](std::vector<u32> args, auto method) {
        set_args(std::move(args));
        (mgr_.*method)(m);
        return return_value();
    };
    const auto lo = [](u64 h) { return static_cast<u32>(h); };
    const auto hi = [](u64 h) { return static_cast<u32>(h >> 32); };
    std::vector<u8> zero(0x400, 0);
    const auto put32 = [&](GuestAddr at, u32 v) { (void)memory_.write_u32(at, v); };
    const auto put64 = [&](GuestAddr at, u64 v) { (void)memory_.write_u64(at, v); };
    const auto putf = [&](GuestAddr at, float v) { (void)memory_.write_u32(at, std::bit_cast<u32>(v)); };
    const auto clear_at = [&](GuestAddr at, usize n) { (void)memory_.write_bytes(at, zero.data(), n); };
    // Device with Vulkan11Features::multiview.
    const u32 physical = physical_device();
    constexpr GuestAddr dinfo = STRUCT_ADDR, v11 = STRUCT_ADDR + 0x100;
    clear_at(dinfo, 0x100);
    clear_at(v11, l::PhysicalDeviceVulkan11Features_size.x86);
    put32(v11, l::Vulkan11Features_type);
    put32(v11 + l::PhysicalDeviceVulkan11Features_multiview.x86, 1);
    put32(dinfo, l::DeviceCreateInfo_type);
    put32(dinfo + l::DeviceCreateInfo_pNext.x86, v11);
    ASSERT_EQ(call({physical, dinfo, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateDevice), VK_SUCCESS);
    device_handle_ = read_u32(OUT_ADDR);
    const u32 dev = static_cast<u32>(device_handle_);
    ::vitreo::graphics::glsl_compiler_init();
    ::vitreo::graphics::GlslCompileOptions gopts{};
    gopts.vulkan_semantics = true;
    std::vector<u32> vs_spirv, fs_spirv;
    ASSERT_TRUE(::vitreo::graphics::compile_glsl_to_spirv(R"(
#version 450
void main() {
    vec2 p = vec2(float((gl_VertexIndex << 1) & 2), float(gl_VertexIndex & 2));
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
)", ::vitreo::graphics::ShaderStage::Vertex, gopts, vs_spirv));
    ASSERT_TRUE(::vitreo::graphics::compile_glsl_to_spirv(R"(
#version 450
#extension GL_EXT_multiview : require
layout(location = 0) out vec4 o;
void main() { o = gl_ViewIndex == 0 ? vec4(1, 0, 0, 1) : vec4(0, 1, 0, 1); }
)", ::vitreo::graphics::ShaderStage::Fragment, gopts, fs_spirv));
    const auto module = [&](const std::vector<u32>& words, GuestAddr code) -> u64 {
        (void)memory_.write_bytes(code, reinterpret_cast<const Byte*>(words.data()), words.size() * 4);
        clear_at(STRUCT_ADDR, 0x40);
        put32(STRUCT_ADDR + l::ShaderModuleCreateInfo_sType.x86, l::ShaderModuleCreateInfo_type);
        put32(STRUCT_ADDR + l::ShaderModuleCreateInfo_codeSize.x86, static_cast<u32>(words.size() * 4));
        put32(STRUCT_ADDR + l::ShaderModuleCreateInfo_pCode.x86, code);
        if (call({dev, STRUCT_ADDR, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateShaderModule) != VK_SUCCESS) return 0;
        return memory_.read_u64(OUT_ADDR).value();
    };
    const u64 vs = module(vs_spirv, STRUCT_ADDR + 0x4000), fs = module(fs_spirv, STRUCT_ADDR + 0x8000);
    ASSERT_TRUE(vs && fs);
    // A 2-layer 4x4 target and a 2-layer view.
    constexpr u32 size = 4;
    const u64 device_memory = allocate_memory(1 << 20, 0, 0);
    clear_at(STRUCT_ADDR, 0x80);
    put32(STRUCT_ADDR + l::ImageCreateInfo_sType.x86, l::ImageCreateInfo_type);
    put32(STRUCT_ADDR + l::ImageCreateInfo_imageType.x86, l::image_type_2d);
    put32(STRUCT_ADDR + l::ImageCreateInfo_format.x86, l::vkformat_r8g8b8a8_unorm);
    put32(STRUCT_ADDR + l::ImageCreateInfo_extent.x86 + l::Extent3D_width.x86, size);
    put32(STRUCT_ADDR + l::ImageCreateInfo_extent.x86 + l::Extent3D_height.x86, size);
    put32(STRUCT_ADDR + l::ImageCreateInfo_extent.x86 + l::Extent3D_depth.x86, 1);
    put32(STRUCT_ADDR + l::ImageCreateInfo_mipLevels.x86, 1);
    put32(STRUCT_ADDR + l::ImageCreateInfo_arrayLayers.x86, 2);
    put32(STRUCT_ADDR + l::ImageCreateInfo_samples.x86, l::sample_1);
    put32(STRUCT_ADDR + l::ImageCreateInfo_tiling.x86, l::tiling_optimal);
    put32(STRUCT_ADDR + l::ImageCreateInfo_usage.x86, l::image_color_attachment | l::image_transfer_src);
    ASSERT_EQ(call({dev, STRUCT_ADDR, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateImage), VK_SUCCESS);
    const u64 target = memory_.read_u64(OUT_ADDR).value();
    ASSERT_TRUE(bind_image(target, device_memory, 0));
    clear_at(STRUCT_ADDR, 0x80);
    put32(STRUCT_ADDR + l::ImageViewCreateInfo_sType.x86, l::ImageViewCreateInfo_type);
    put64(STRUCT_ADDR + l::ImageViewCreateInfo_image.x86, target);
    put32(STRUCT_ADDR + l::ImageViewCreateInfo_viewType.x86, l::image_view_type_2d_array);
    put32(STRUCT_ADDR + l::ImageViewCreateInfo_format.x86, l::vkformat_r8g8b8a8_unorm);
    put32(STRUCT_ADDR + l::ImageViewCreateInfo_subresourceRange.x86 + l::ImageSubresourceRange_aspectMask.x86, l::aspect_color);
    put32(STRUCT_ADDR + l::ImageViewCreateInfo_subresourceRange.x86 + l::ImageSubresourceRange_levelCount.x86, 1);
    put32(STRUCT_ADDR + l::ImageViewCreateInfo_subresourceRange.x86 + l::ImageSubresourceRange_layerCount.x86, 2);
    ASSERT_EQ(call({dev, STRUCT_ADDR, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateImageView), VK_SUCCESS);
    const u64 view = memory_.read_u64(OUT_ADDR).value();
    // Render pass with a view mask of 0b11 (VkRenderPassMultiviewCreateInfo).
    constexpr GuestAddr att = STRUCT_ADDR + 0x100, ref = STRUCT_ADDR + 0x140, subp = STRUCT_ADDR + 0x160;
    constexpr GuestAddr mv = STRUCT_ADDR + 0x1C0, masks = STRUCT_ADDR + 0x1F0, rp_info = STRUCT_ADDR + 0x200;
    clear_at(att, 0x100);
    put32(att + l::AttachmentDescription_format.x86, l::vkformat_r8g8b8a8_unorm);
    put32(att + l::AttachmentDescription_samples.x86, l::sample_1);
    put32(att + l::AttachmentDescription_loadOp.x86, l::attachment_clear);
    put32(att + l::AttachmentDescription_storeOp.x86, l::attachment_store);
    put32(att + l::AttachmentDescription_stencilLoadOp.x86, l::attachment_load_discard);
    put32(att + l::AttachmentDescription_finalLayout.x86, l::layout_transfer_src);
    put32(ref, 0);
    put32(ref + 4, l::layout_color_attachment);
    put32(subp + l::SubpassDescription_pipelineBindPoint.x86, l::bind_graphics);
    put32(subp + l::SubpassDescription_colorAttachmentCount.x86, 1);
    put32(subp + l::SubpassDescription_pColorAttachments.x86, ref);
    put32(masks, 0x3);
    clear_at(mv, 0x30);
    put32(mv + l::RenderPassMultiviewCreateInfo_sType.x86, l::RenderPassMultiviewCreateInfo_type);
    put32(mv + l::RenderPassMultiviewCreateInfo_subpassCount.x86, 1);
    put32(mv + l::RenderPassMultiviewCreateInfo_pViewMasks.x86, masks);
    clear_at(rp_info, 0x40);
    put32(rp_info + l::RenderPassCreateInfo_sType.x86, l::RenderPassCreateInfo_type);
    put32(rp_info + l::RenderPassCreateInfo_pNext.x86, mv);
    put32(rp_info + l::RenderPassCreateInfo_attachmentCount.x86, 1);
    put32(rp_info + l::RenderPassCreateInfo_pAttachments.x86, att);
    put32(rp_info + l::RenderPassCreateInfo_subpassCount.x86, 1);
    put32(rp_info + l::RenderPassCreateInfo_pSubpasses.x86, subp);
    ASSERT_EQ(call({dev, rp_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateRenderPass), VK_SUCCESS);
    const u64 pass = memory_.read_u64(OUT_ADDR).value();
    constexpr GuestAddr fb_info = STRUCT_ADDR + 0x240;
    put64(STRUCT_ADDR + 0x280, view);
    clear_at(fb_info, 0x40);
    put32(fb_info + l::FramebufferCreateInfo_sType.x86, l::FramebufferCreateInfo_type);
    put64(fb_info + l::FramebufferCreateInfo_renderPass.x86, pass);
    put32(fb_info + l::FramebufferCreateInfo_attachmentCount.x86, 1);
    put32(fb_info + l::FramebufferCreateInfo_pAttachments.x86, STRUCT_ADDR + 0x280);
    put32(fb_info + l::FramebufferCreateInfo_width.x86, size);
    put32(fb_info + l::FramebufferCreateInfo_height.x86, size);
    put32(fb_info + l::FramebufferCreateInfo_layers.x86, 1);
    ASSERT_EQ(call({dev, fb_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateFramebuffer), VK_SUCCESS);
    const u64 framebuffer = memory_.read_u64(OUT_ADDR).value();
    constexpr GuestAddr pl_info = STRUCT_ADDR + 0x2D0;
    clear_at(pl_info, 0x30);
    put32(pl_info, l::PipelineLayoutCreateInfo_type);
    ASSERT_EQ(call({dev, pl_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreatePipelineLayout), VK_SUCCESS);
    const u64 pipeline_layout = memory_.read_u64(OUT_ADDR).value();
    // Pipeline: no vertex input, static viewport/scissor.
    constexpr GuestAddr gp = STRUCT_ADDR + 0x400;
    constexpr GuestAddr stages = gp + 0x100, vi = gp + 0x180, ia = gp + 0x200, vp = gp + 0x220, rs = gp + 0x240;
    constexpr GuestAddr ms = gp + 0x2A0, cb = gp + 0x2E0, cba = gp + 0x320, viewport = gp + 0x360, scissor = gp + 0x380;
    constexpr GuestAddr entry = gp + 0x3F0;
    clear_at(gp, 0x400);
    (void)memory_.write_bytes(entry, reinterpret_cast<const Byte*>("main"), 5);
    for (u32 i = 0; i < 2; ++i) {
        const GuestAddr at = stages + i * l::PipelineShaderStageCreateInfo_size.x86;
        put32(at + l::PipelineShaderStageCreateInfo_sType.x86, l::PipelineShaderStageCreateInfo_type);
        put32(at + l::PipelineShaderStageCreateInfo_stage.x86, i ? l::shader_stage_fragment : l::shader_stage_vertex);
        put64(at + l::PipelineShaderStageCreateInfo_module.x86, i ? fs : vs);
        put32(at + l::PipelineShaderStageCreateInfo_pName.x86, entry);
    }
    put32(vi + l::PipelineVertexInputStateCreateInfo_sType.x86, l::VertexInputStateCreateInfo_type);
    put32(ia + l::PipelineInputAssemblyStateCreateInfo_sType.x86, l::InputAssemblyStateCreateInfo_type);
    put32(ia + l::PipelineInputAssemblyStateCreateInfo_topology.x86, l::topology_triangle_list);
    putf(viewport + 8, size); putf(viewport + 12, size); putf(viewport + 20, 1.0f);
    put32(scissor + 8, size); put32(scissor + 12, size);
    put32(vp + l::PipelineViewportStateCreateInfo_sType.x86, l::ViewportStateCreateInfo_type);
    put32(vp + l::PipelineViewportStateCreateInfo_viewportCount.x86, 1);
    put32(vp + l::PipelineViewportStateCreateInfo_pViewports.x86, viewport);
    put32(vp + l::PipelineViewportStateCreateInfo_scissorCount.x86, 1);
    put32(vp + l::PipelineViewportStateCreateInfo_pScissors.x86, scissor);
    put32(rs + l::PipelineRasterizationStateCreateInfo_sType.x86, l::RasterizationStateCreateInfo_type);
    putf(rs + l::PipelineRasterizationStateCreateInfo_lineWidth.x86, 1.0f);
    put32(ms + l::PipelineMultisampleStateCreateInfo_sType.x86, l::MultisampleStateCreateInfo_type);
    put32(ms + l::PipelineMultisampleStateCreateInfo_rasterizationSamples.x86, l::sample_1);
    put32(cb + l::PipelineColorBlendStateCreateInfo_sType.x86, l::ColorBlendStateCreateInfo_type);
    put32(cb + l::PipelineColorBlendStateCreateInfo_attachmentCount.x86, 1);
    put32(cb + l::PipelineColorBlendStateCreateInfo_pAttachments.x86, cba);
    put32(cba + l::PipelineColorBlendAttachmentState_colorWriteMask.x86, 0xF);
    put32(gp + l::GraphicsPipelineCreateInfo_sType.x86, l::GraphicsPipelineCreateInfo_type);
    put32(gp + l::GraphicsPipelineCreateInfo_stageCount.x86, 2);
    put32(gp + l::GraphicsPipelineCreateInfo_pStages.x86, stages);
    put32(gp + l::GraphicsPipelineCreateInfo_pVertexInputState.x86, vi);
    put32(gp + l::GraphicsPipelineCreateInfo_pInputAssemblyState.x86, ia);
    put32(gp + l::GraphicsPipelineCreateInfo_pViewportState.x86, vp);
    put32(gp + l::GraphicsPipelineCreateInfo_pRasterizationState.x86, rs);
    put32(gp + l::GraphicsPipelineCreateInfo_pMultisampleState.x86, ms);
    put32(gp + l::GraphicsPipelineCreateInfo_pColorBlendState.x86, cb);
    put64(gp + l::GraphicsPipelineCreateInfo_layout.x86, pipeline_layout);
    put64(gp + l::GraphicsPipelineCreateInfo_renderPass.x86, pass);
    put32(gp + l::GraphicsPipelineCreateInfo_basePipelineIndex.x86, ~0u);
    ASSERT_EQ(call({dev, 0, 0, 1, gp, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateGraphicsPipelines), VK_SUCCESS);
    const u64 pipeline = memory_.read_u64(OUT_ADDR).value();
    // Record: clear to blue, draw the full-screen triangle, read both layers.
    const u64 host = allocate_memory(4096);
    const GuestAddr mapped = map_memory(host, 0, 4096);
    const u64 readback = create_buffer(2 * size * size * 4, l::buffer_transfer_dst);
    ASSERT_TRUE(mapped && readback && bind_buffer(readback, host, 0));
    const u32 command = static_cast<u32>(allocate_command_buffer(create_command_pool()));
    constexpr GuestAddr begin_info = STRUCT_ADDR + 0x900, clears = STRUCT_ADDR + 0x940, rp_begin = STRUCT_ADDR + 0x960;
    clear_at(begin_info, 0x20);
    put32(begin_info, l::CommandBufferBeginInfo_type);
    ASSERT_EQ(call({command, begin_info}, &VulkanManager::impl_vkBeginCommandBuffer), VK_SUCCESS);
    clear_at(clears, 16);
    putf(clears + 8, 1.0f);
    putf(clears + 12, 1.0f);
    clear_at(rp_begin, 0x40);
    put32(rp_begin + l::RenderPassBeginInfo_sType.x86, l::RenderPassBeginInfo_type);
    put64(rp_begin + l::RenderPassBeginInfo_renderPass.x86, pass);
    put64(rp_begin + l::RenderPassBeginInfo_framebuffer.x86, framebuffer);
    put32(rp_begin + l::RenderPassBeginInfo_renderArea.x86 + l::Rect2D_extent.x86 + l::Extent2D_width.x86, size);
    put32(rp_begin + l::RenderPassBeginInfo_renderArea.x86 + l::Rect2D_extent.x86 + l::Extent2D_height.x86, size);
    put32(rp_begin + l::RenderPassBeginInfo_clearValueCount.x86, 1);
    put32(rp_begin + l::RenderPassBeginInfo_pClearValues.x86, clears);
    (void)call({command, rp_begin, l::subpass_inline}, &VulkanManager::impl_vkCmdBeginRenderPass);
    (void)call({command, l::bind_graphics, lo(pipeline), hi(pipeline)}, &VulkanManager::impl_vkCmdBindPipeline);
    (void)call({command, 3, 1, 0, 0}, &VulkanManager::impl_vkCmdDraw);
    (void)call({command}, &VulkanManager::impl_vkCmdEndRenderPass);
    constexpr GuestAddr region = STRUCT_ADDR + 0xA80;
    clear_at(region, 0x40);
    put32(region + l::BufferImageCopy_imageSubresource.x86 + l::ImageSubresourceLayers_aspectMask.x86, l::aspect_color);
    put32(region + l::BufferImageCopy_imageSubresource.x86 + l::ImageSubresourceLayers_layerCount.x86, 2);
    put32(region + l::BufferImageCopy_imageExtent.x86 + l::Extent3D_width.x86, size);
    put32(region + l::BufferImageCopy_imageExtent.x86 + l::Extent3D_height.x86, size);
    put32(region + l::BufferImageCopy_imageExtent.x86 + l::Extent3D_depth.x86, 1);
    full_barrier(command);
    (void)call({command, lo(target), hi(target), l::layout_transfer_src, lo(readback), hi(readback), 1, region},
               &VulkanManager::impl_vkCmdCopyImageToBuffer);
    ASSERT_EQ(call({command}, &VulkanManager::impl_vkEndCommandBuffer), VK_SUCCESS);
    ASSERT_EQ(call({dev, 0, 0, OUT_ADDR}, &VulkanManager::impl_vkGetDeviceQueue), VK_SUCCESS);
    const u32 queue = read_u32(OUT_ADDR);
    constexpr GuestAddr commands = STRUCT_ADDR + 0xB00, submit = STRUCT_ADDR + 0xB20;
    put32(commands, command);
    clear_at(submit, 0x40);
    put32(submit, l::SubmitInfo_type);
    put32(submit + l::SubmitInfo_commandBufferCount.x86, 1);
    put32(submit + l::SubmitInfo_pCommandBuffers.x86, commands);
    ASSERT_EQ(call({queue, 1, submit, 0, 0}, &VulkanManager::impl_vkQueueSubmit), VK_SUCCESS);
    ASSERT_EQ(call({queue}, &VulkanManager::impl_vkQueueWaitIdle), VK_SUCCESS);
    // The triangle covers the lower-left half and more; pixel (0, 3) is in it.
    EXPECT_EQ(read_u32(mapped + (3 * size + 0) * 4), 0xFF0000FFu) << "view 0 -> layer 0 red";
    EXPECT_EQ(read_u32(mapped + size * size * 4 + (3 * size + 0) * 4), 0xFF00FF00u) << "view 1 -> layer 1 green";
}

// Geometry shaders (spec "Geometry Shading", "Primitive Topologies",
// "Pipeline Statistics Queries"), drawn through the emulation: a layered
// target's layers chosen by Layer, Invocations and InvocationId, the
// PrimitiveId the geometry shader writes read by the fragment shader,
// primitive restart splitting an indexed strip (PrimitiveIdIn counts the
// assembled primitives), the geometry-shader and clipping statistics, an
// adjacency topology without a geometry shader rasterizing only its main
// vertices (the first, third and fifth), and the creation rules
// (geometryShader enabled, VUID-VkPipelineShaderStageCreateInfo-stage-00704;
// a compatible input topology, VUID-VkGraphicsPipelineCreateInfo-pStages-00739).
TEST_F(VulkanManagerTest, GeometryShadersDrawLayersPrimitiveIdsAndAdjacency) {
    namespace l = vulkan_instance_layout;
    if (!::vitreo::graphics::MetalDevice::instance().available()) GTEST_SKIP() << "no Metal device";
    auto m = make_marshaler();
    const auto call = [&](std::vector<u32> args, auto method) {
        set_args(std::move(args));
        (mgr_.*method)(m);
        return return_value();
    };
    const auto lo = [](u64 h) { return static_cast<u32>(h); };
    const auto hi = [](u64 h) { return static_cast<u32>(h >> 32); };
    std::vector<u8> zero(0x400, 0);
    const auto put32 = [&](GuestAddr at, u32 v) { (void)memory_.write_u32(at, v); };
    const auto put64 = [&](GuestAddr at, u64 v) { (void)memory_.write_u64(at, v); };
    const auto putf = [&](GuestAddr at, float v) { (void)memory_.write_u32(at, std::bit_cast<u32>(v)); };
    const auto clear_at = [&](GuestAddr at, usize n) { (void)memory_.write_bytes(at, zero.data(), n); };
    const u32 physical = physical_device();
    const auto make_device = [&](bool geometry) {
        constexpr GuestAddr dinfo = STRUCT_ADDR, features = STRUCT_ADDR + 0x100;
        clear_at(dinfo, 0x100);
        clear_at(features, l::PhysicalDeviceFeatures_size.x86);
        put32(features + l::PhysicalDeviceFeatures_geometryShader.x86, geometry ? 1 : 0);
        put32(features + l::PhysicalDeviceFeatures_pipelineStatisticsQuery.x86, 1);
        put32(dinfo, l::DeviceCreateInfo_type);
        put32(dinfo + l::DeviceCreateInfo_pEnabledFeatures.x86, features);
        EXPECT_EQ(call({physical, dinfo, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateDevice), VK_SUCCESS);
        device_handle_ = read_u32(OUT_ADDR);
    };
    make_device(true);
    const u32 dev = static_cast<u32>(device_handle_);
    ::vitreo::graphics::glsl_compiler_init();
    ::vitreo::graphics::GlslCompileOptions gopts{};
    gopts.vulkan_semantics = true;
    const auto module = [&](const char* source, ::vitreo::graphics::ShaderStage stage, GuestAddr code) -> u64 {
        std::vector<u32> words;
        EXPECT_TRUE(::vitreo::graphics::compile_glsl_to_spirv(source, stage, gopts, words)) << source;
        (void)memory_.write_bytes(code, reinterpret_cast<const Byte*>(words.data()), words.size() * 4);
        clear_at(STRUCT_ADDR, 0x40);
        put32(STRUCT_ADDR + l::ShaderModuleCreateInfo_sType.x86, l::ShaderModuleCreateInfo_type);
        put32(STRUCT_ADDR + l::ShaderModuleCreateInfo_codeSize.x86, static_cast<u32>(words.size() * 4));
        put32(STRUCT_ADDR + l::ShaderModuleCreateInfo_pCode.x86, code);
        if (call({static_cast<u32>(device_handle_), STRUCT_ADDR, 0, OUT_ADDR},
                 &VulkanManager::impl_vkCreateShaderModule) != VK_SUCCESS) return 0;
        return memory_.read_u64(OUT_ADDR).value();
    };
    using S = ::vitreo::graphics::ShaderStage;
    // Three corners of a full-screen triangle; with adjacency the odd
    // vertices sit at the bottom-right corner.
    const u64 vs = module(R"(
#version 450
layout(location = 0) out vec4 v_colour;
void main() {
    vec2 p[3] = vec2[3](vec2(-1.0, -1.0), vec2(3.0, -1.0), vec2(-1.0, 3.0));
    gl_Position = vec4(p[gl_VertexIndex % 3], 0.0, 1.0);
    v_colour = vec4(1.0, 0.0, 0.0, 1.0);
}
)", S::Vertex, STRUCT_ADDR + 0x4000);
    const u64 adjacency_vs = module(R"(
#version 450
layout(location = 0) out vec4 v_colour;
void main() {
    vec2 main_corners[3] = vec2[3](vec2(-1.0, -1.0), vec2(1.0, -1.0), vec2(-1.0, 1.0));
    gl_Position = (gl_VertexIndex & 1) != 0 ? vec4(1.0, 1.0, 0.0, 1.0)
                                            : vec4(main_corners[gl_VertexIndex / 2], 0.0, 1.0);
    v_colour = vec4(1.0, 0.0, 0.0, 1.0);
}
)", S::Vertex, STRUCT_ADDR + 0x5000);
    // Two invocations, each its own layer; PrimitiveId = 7 + 3 * invocation
    // + the input primitive's id.
    const u64 layered_gs = module(R"(
#version 450
layout(triangles, invocations = 2) in;
layout(triangle_strip, max_vertices = 3) out;
layout(location = 0) in vec4 v_colour[];
layout(location = 0) out vec4 g_colour;
void main() {
    for (int i = 0; i < 3; ++i) {
        gl_Position = gl_in[i].gl_Position;
        g_colour = gl_InvocationID == 0 ? v_colour[i] : vec4(0.0, 1.0, 0.0, 1.0);
        gl_Layer = gl_InvocationID;
        gl_PrimitiveID = 7 + 3 * gl_InvocationID + gl_PrimitiveIDIn;
        EmitVertex();
    }
}
)", S::Geometry, STRUCT_ADDR + 0x6000);
    // One invocation; the input primitive's id picks the layer and colour.
    const u64 primitive_gs = module(R"(
#version 450
layout(triangles) in;
layout(triangle_strip, max_vertices = 3) out;
layout(location = 0) out vec4 g_colour;
void main() {
    for (int i = 0; i < 3; ++i) {
        gl_Position = gl_in[i].gl_Position;
        g_colour = gl_PrimitiveIDIn == 0 ? vec4(1.0, 0.0, 0.0, 1.0) : vec4(0.0, 0.0, 1.0, 1.0);
        gl_Layer = gl_PrimitiveIDIn;
        gl_PrimitiveID = gl_PrimitiveIDIn;
        EmitVertex();
    }
    EndPrimitive();
}
)", S::Geometry, STRUCT_ADDR + 0x7000);
    const u64 fs = module(R"(
#version 450
layout(location = 0) in vec4 g_colour;
layout(location = 0) out vec4 o;
void main() { o = vec4(g_colour.rgb, float(gl_PrimitiveID) / 255.0); }
)", S::Fragment, STRUCT_ADDR + 0x8000);
    const u64 plain_fs = module(R"(
#version 450
layout(location = 0) in vec4 v_colour;
layout(location = 0) out vec4 o;
void main() { o = v_colour; }
)", S::Fragment, STRUCT_ADDR + 0x9000);
    ASSERT_TRUE(vs && adjacency_vs && layered_gs && primitive_gs && fs && plain_fs);

    // A 2-layer 4x4 target, its 2-layer view and a layered framebuffer.
    constexpr u32 size = 4;
    const u64 device_memory = allocate_memory(1 << 20, 0, 0);
    clear_at(STRUCT_ADDR, 0x80);
    put32(STRUCT_ADDR + l::ImageCreateInfo_sType.x86, l::ImageCreateInfo_type);
    put32(STRUCT_ADDR + l::ImageCreateInfo_imageType.x86, l::image_type_2d);
    put32(STRUCT_ADDR + l::ImageCreateInfo_format.x86, l::vkformat_r8g8b8a8_unorm);
    put32(STRUCT_ADDR + l::ImageCreateInfo_extent.x86 + l::Extent3D_width.x86, size);
    put32(STRUCT_ADDR + l::ImageCreateInfo_extent.x86 + l::Extent3D_height.x86, size);
    put32(STRUCT_ADDR + l::ImageCreateInfo_extent.x86 + l::Extent3D_depth.x86, 1);
    put32(STRUCT_ADDR + l::ImageCreateInfo_mipLevels.x86, 1);
    put32(STRUCT_ADDR + l::ImageCreateInfo_arrayLayers.x86, 2);
    put32(STRUCT_ADDR + l::ImageCreateInfo_samples.x86, l::sample_1);
    put32(STRUCT_ADDR + l::ImageCreateInfo_tiling.x86, l::tiling_optimal);
    put32(STRUCT_ADDR + l::ImageCreateInfo_usage.x86, l::image_color_attachment | l::image_transfer_src);
    ASSERT_EQ(call({dev, STRUCT_ADDR, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateImage), VK_SUCCESS);
    const u64 target = memory_.read_u64(OUT_ADDR).value();
    ASSERT_TRUE(bind_image(target, device_memory, 0));
    clear_at(STRUCT_ADDR, 0x80);
    put32(STRUCT_ADDR + l::ImageViewCreateInfo_sType.x86, l::ImageViewCreateInfo_type);
    put64(STRUCT_ADDR + l::ImageViewCreateInfo_image.x86, target);
    put32(STRUCT_ADDR + l::ImageViewCreateInfo_viewType.x86, l::image_view_type_2d_array);
    put32(STRUCT_ADDR + l::ImageViewCreateInfo_format.x86, l::vkformat_r8g8b8a8_unorm);
    put32(STRUCT_ADDR + l::ImageViewCreateInfo_subresourceRange.x86 + l::ImageSubresourceRange_aspectMask.x86, l::aspect_color);
    put32(STRUCT_ADDR + l::ImageViewCreateInfo_subresourceRange.x86 + l::ImageSubresourceRange_levelCount.x86, 1);
    put32(STRUCT_ADDR + l::ImageViewCreateInfo_subresourceRange.x86 + l::ImageSubresourceRange_layerCount.x86, 2);
    ASSERT_EQ(call({dev, STRUCT_ADDR, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateImageView), VK_SUCCESS);
    const u64 view = memory_.read_u64(OUT_ADDR).value();
    const auto make_pass = [&]() -> u64 {
    constexpr GuestAddr att = STRUCT_ADDR + 0x100, ref = STRUCT_ADDR + 0x140, subp = STRUCT_ADDR + 0x160;
    constexpr GuestAddr rp_info = STRUCT_ADDR + 0x200;
    clear_at(att, 0x100);
    put32(att + l::AttachmentDescription_format.x86, l::vkformat_r8g8b8a8_unorm);
    put32(att + l::AttachmentDescription_samples.x86, l::sample_1);
    put32(att + l::AttachmentDescription_loadOp.x86, l::attachment_clear);
    put32(att + l::AttachmentDescription_storeOp.x86, l::attachment_store);
    put32(att + l::AttachmentDescription_stencilLoadOp.x86, l::attachment_load_discard);
    put32(att + l::AttachmentDescription_finalLayout.x86, l::layout_transfer_src);
    put32(ref, 0);
    put32(ref + 4, l::layout_color_attachment);
    put32(subp + l::SubpassDescription_pipelineBindPoint.x86, l::bind_graphics);
    put32(subp + l::SubpassDescription_colorAttachmentCount.x86, 1);
    put32(subp + l::SubpassDescription_pColorAttachments.x86, ref);
    clear_at(rp_info, 0x40);
    put32(rp_info + l::RenderPassCreateInfo_sType.x86, l::RenderPassCreateInfo_type);
    put32(rp_info + l::RenderPassCreateInfo_attachmentCount.x86, 1);
    put32(rp_info + l::RenderPassCreateInfo_pAttachments.x86, att);
    put32(rp_info + l::RenderPassCreateInfo_subpassCount.x86, 1);
    put32(rp_info + l::RenderPassCreateInfo_pSubpasses.x86, subp);
    EXPECT_EQ(call({static_cast<u32>(device_handle_), rp_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateRenderPass),
              VK_SUCCESS);
    return memory_.read_u64(OUT_ADDR).value();
    };
    u64 pass = make_pass();
    constexpr GuestAddr fb_info = STRUCT_ADDR + 0x240;
    put64(STRUCT_ADDR + 0x280, view);
    clear_at(fb_info, 0x40);
    put32(fb_info + l::FramebufferCreateInfo_sType.x86, l::FramebufferCreateInfo_type);
    put64(fb_info + l::FramebufferCreateInfo_renderPass.x86, pass);
    put32(fb_info + l::FramebufferCreateInfo_attachmentCount.x86, 1);
    put32(fb_info + l::FramebufferCreateInfo_pAttachments.x86, STRUCT_ADDR + 0x280);
    put32(fb_info + l::FramebufferCreateInfo_width.x86, size);
    put32(fb_info + l::FramebufferCreateInfo_height.x86, size);
    put32(fb_info + l::FramebufferCreateInfo_layers.x86, 2);
    ASSERT_EQ(call({dev, fb_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateFramebuffer), VK_SUCCESS);
    const u64 framebuffer = memory_.read_u64(OUT_ADDR).value();
    constexpr GuestAddr pl_info = STRUCT_ADDR + 0x2D0;
    clear_at(pl_info, 0x30);
    put32(pl_info, l::PipelineLayoutCreateInfo_type);
    ASSERT_EQ(call({dev, pl_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreatePipelineLayout), VK_SUCCESS);
    u64 pipeline_layout = memory_.read_u64(OUT_ADDR).value();

    // A pipeline of (vertex, geometry or none, fragment) over `topology`.
    const auto make_pipeline = [&](u64 vertex, u64 geometry, u64 fragment, u32 topology, bool restart) -> u32 {
        constexpr GuestAddr gp = STRUCT_ADDR + 0x400;
        constexpr GuestAddr stages = gp + 0x100, vi = gp + 0x1C0, ia = gp + 0x200, vp = gp + 0x220, rs = gp + 0x240;
        constexpr GuestAddr ms = gp + 0x2A0, cb = gp + 0x2E0, cba = gp + 0x320, viewport = gp + 0x360;
        constexpr GuestAddr scissor = gp + 0x380, entry = gp + 0x3F0;
        clear_at(gp, 0x400);
        (void)memory_.write_bytes(entry, reinterpret_cast<const Byte*>("main"), 5);
        std::vector<std::pair<u32, u64>> list{{l::shader_stage_vertex, vertex}};
        if (geometry) list.push_back({l::shader_stage_geometry, geometry});
        list.push_back({l::shader_stage_fragment, fragment});
        for (u32 i = 0; i < list.size(); ++i) {
            const GuestAddr at = stages + i * l::PipelineShaderStageCreateInfo_size.x86;
            put32(at + l::PipelineShaderStageCreateInfo_sType.x86, l::PipelineShaderStageCreateInfo_type);
            put32(at + l::PipelineShaderStageCreateInfo_stage.x86, list[i].first);
            put64(at + l::PipelineShaderStageCreateInfo_module.x86, list[i].second);
            put32(at + l::PipelineShaderStageCreateInfo_pName.x86, entry);
        }
        put32(vi + l::PipelineVertexInputStateCreateInfo_sType.x86, l::VertexInputStateCreateInfo_type);
        put32(ia + l::PipelineInputAssemblyStateCreateInfo_sType.x86, l::InputAssemblyStateCreateInfo_type);
        put32(ia + l::PipelineInputAssemblyStateCreateInfo_topology.x86, topology);
        put32(ia + l::PipelineInputAssemblyStateCreateInfo_primitiveRestartEnable.x86, restart ? 1 : 0);
        putf(viewport + 8, size); putf(viewport + 12, size); putf(viewport + 20, 1.0f);
        put32(scissor + 8, size); put32(scissor + 12, size);
        put32(vp + l::PipelineViewportStateCreateInfo_sType.x86, l::ViewportStateCreateInfo_type);
        put32(vp + l::PipelineViewportStateCreateInfo_viewportCount.x86, 1);
        put32(vp + l::PipelineViewportStateCreateInfo_pViewports.x86, viewport);
        put32(vp + l::PipelineViewportStateCreateInfo_scissorCount.x86, 1);
        put32(vp + l::PipelineViewportStateCreateInfo_pScissors.x86, scissor);
        put32(rs + l::PipelineRasterizationStateCreateInfo_sType.x86, l::RasterizationStateCreateInfo_type);
        putf(rs + l::PipelineRasterizationStateCreateInfo_lineWidth.x86, 1.0f);
        put32(ms + l::PipelineMultisampleStateCreateInfo_sType.x86, l::MultisampleStateCreateInfo_type);
        put32(ms + l::PipelineMultisampleStateCreateInfo_rasterizationSamples.x86, l::sample_1);
        put32(cb + l::PipelineColorBlendStateCreateInfo_sType.x86, l::ColorBlendStateCreateInfo_type);
        put32(cb + l::PipelineColorBlendStateCreateInfo_attachmentCount.x86, 1);
        put32(cb + l::PipelineColorBlendStateCreateInfo_pAttachments.x86, cba);
        put32(cba + l::PipelineColorBlendAttachmentState_colorWriteMask.x86, 0xF);
        put32(gp + l::GraphicsPipelineCreateInfo_sType.x86, l::GraphicsPipelineCreateInfo_type);
        put32(gp + l::GraphicsPipelineCreateInfo_stageCount.x86, static_cast<u32>(list.size()));
        put32(gp + l::GraphicsPipelineCreateInfo_pStages.x86, stages);
        put32(gp + l::GraphicsPipelineCreateInfo_pVertexInputState.x86, vi);
        put32(gp + l::GraphicsPipelineCreateInfo_pInputAssemblyState.x86, ia);
        put32(gp + l::GraphicsPipelineCreateInfo_pViewportState.x86, vp);
        put32(gp + l::GraphicsPipelineCreateInfo_pRasterizationState.x86, rs);
        put32(gp + l::GraphicsPipelineCreateInfo_pMultisampleState.x86, ms);
        put32(gp + l::GraphicsPipelineCreateInfo_pColorBlendState.x86, cb);
        put64(gp + l::GraphicsPipelineCreateInfo_layout.x86, pipeline_layout);
        put64(gp + l::GraphicsPipelineCreateInfo_renderPass.x86, pass);
        put32(gp + l::GraphicsPipelineCreateInfo_basePipelineIndex.x86, ~0u);
        return call({static_cast<u32>(device_handle_), 0, 0, 1, gp, 0, OUT_ADDR},
                    &VulkanManager::impl_vkCreateGraphicsPipelines);
    };
    ASSERT_EQ(make_pipeline(vs, layered_gs, fs, l::topology_triangle_list, false), VK_SUCCESS);
    const u64 layered = memory_.read_u64(OUT_ADDR).value();
    ASSERT_EQ(make_pipeline(vs, primitive_gs, fs, l::topology_triangle_strip, true), VK_SUCCESS);
    const u64 restarted = memory_.read_u64(OUT_ADDR).value();
    ASSERT_EQ(make_pipeline(adjacency_vs, 0, plain_fs, l::topology_triangle_list_adjacency, false), VK_SUCCESS);
    const u64 adjacency = memory_.read_u64(OUT_ADDR).value();
    // A triangle-input geometry shader over points is refused.
    EXPECT_EQ(make_pipeline(vs, layered_gs, fs, l::topology_point_list, false), l::validation_failed);

    // Index data (16-bit): a strip of 3, a restart, a strip of 3.
    const u64 host = allocate_memory(8192);
    const GuestAddr mapped = map_memory(host, 0, 8192);
    const u64 readback = create_buffer(2 * size * size * 4, l::buffer_transfer_dst);
    const u64 indices = create_buffer(64, l::buffer_index_usage);
    ASSERT_TRUE(mapped && readback && indices && bind_buffer(readback, host, 0) && bind_buffer(indices, host, 4096));
    const u16 index_data[7] = {0, 1, 2, 0xFFFF, 3, 4, 5};
    (void)memory_.write_bytes(mapped + 4096, reinterpret_cast<const Byte*>(index_data), sizeof(index_data));
    // GS invocations, GS primitives, clipping invocations, clipping primitives.
    constexpr u32 counted = l::statistic_gs_invocations | l::statistic_gs_primitives |
                            l::statistic_clipping_invocations | l::statistic_clipping_primitives;
    constexpr GuestAddr qp_info = STRUCT_ADDR + 0xC00;
    clear_at(qp_info, 0x20);
    put32(qp_info + l::QueryPoolCreateInfo_sType.x86, l::QueryPoolCreateInfo_type);
    put32(qp_info + l::QueryPoolCreateInfo_queryType.x86, l::query_type_statistics);
    put32(qp_info + l::QueryPoolCreateInfo_queryCount.x86, 1);
    put32(qp_info + l::QueryPoolCreateInfo_pipelineStatistics.x86, counted);
    ASSERT_EQ(call({dev, qp_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateQueryPool), VK_SUCCESS);
    const u64 query_pool = memory_.read_u64(OUT_ADDR).value();
    ASSERT_EQ(call({dev, 0, 0, OUT_ADDR}, &VulkanManager::impl_vkGetDeviceQueue), VK_SUCCESS);
    const u32 queue = read_u32(OUT_ADDR);
    const u64 command_pool = create_command_pool();

    // Clears both layers to blue, records `draw` inside the pass, copies
    // both layers out and returns pixel (x, y) of a layer.
    const auto run = [&](const std::function<void(u32)>& draw) {
        const u32 command = static_cast<u32>(allocate_command_buffer(command_pool));
        constexpr GuestAddr begin_info = STRUCT_ADDR + 0x900, clears = STRUCT_ADDR + 0x940, rp_begin = STRUCT_ADDR + 0x960;
        clear_at(begin_info, 0x20);
        put32(begin_info, l::CommandBufferBeginInfo_type);
        EXPECT_EQ(call({command, begin_info}, &VulkanManager::impl_vkBeginCommandBuffer), VK_SUCCESS);
        (void)call({command, lo(query_pool), hi(query_pool), 0, 1}, &VulkanManager::impl_vkCmdResetQueryPool);
        clear_at(clears, 16);
        putf(clears + 8, 1.0f);
        putf(clears + 12, 1.0f);
        clear_at(rp_begin, 0x40);
        put32(rp_begin + l::RenderPassBeginInfo_sType.x86, l::RenderPassBeginInfo_type);
        put64(rp_begin + l::RenderPassBeginInfo_renderPass.x86, pass);
        put64(rp_begin + l::RenderPassBeginInfo_framebuffer.x86, framebuffer);
        put32(rp_begin + l::RenderPassBeginInfo_renderArea.x86 + l::Rect2D_extent.x86 + l::Extent2D_width.x86, size);
        put32(rp_begin + l::RenderPassBeginInfo_renderArea.x86 + l::Rect2D_extent.x86 + l::Extent2D_height.x86, size);
        put32(rp_begin + l::RenderPassBeginInfo_clearValueCount.x86, 1);
        put32(rp_begin + l::RenderPassBeginInfo_pClearValues.x86, clears);
        (void)call({command, rp_begin, l::subpass_inline}, &VulkanManager::impl_vkCmdBeginRenderPass);
        (void)call({command, lo(query_pool), hi(query_pool), 0, 0}, &VulkanManager::impl_vkCmdBeginQuery);
        draw(command);
        (void)call({command, lo(query_pool), hi(query_pool), 0}, &VulkanManager::impl_vkCmdEndQuery);
        (void)call({command}, &VulkanManager::impl_vkCmdEndRenderPass);
        constexpr GuestAddr region = STRUCT_ADDR + 0xA80;
        clear_at(region, 0x40);
        put32(region + l::BufferImageCopy_imageSubresource.x86 + l::ImageSubresourceLayers_aspectMask.x86, l::aspect_color);
        put32(region + l::BufferImageCopy_imageSubresource.x86 + l::ImageSubresourceLayers_layerCount.x86, 2);
        put32(region + l::BufferImageCopy_imageExtent.x86 + l::Extent3D_width.x86, size);
        put32(region + l::BufferImageCopy_imageExtent.x86 + l::Extent3D_height.x86, size);
        put32(region + l::BufferImageCopy_imageExtent.x86 + l::Extent3D_depth.x86, 1);
        full_barrier(command);
        (void)call({command, lo(target), hi(target), l::layout_transfer_src, lo(readback), hi(readback), 1, region},
                   &VulkanManager::impl_vkCmdCopyImageToBuffer);
        ASSERT_EQ(call({command}, &VulkanManager::impl_vkEndCommandBuffer), VK_SUCCESS);
        constexpr GuestAddr commands = STRUCT_ADDR + 0xB00, submit = STRUCT_ADDR + 0xB20;
        put32(commands, command);
        clear_at(submit, 0x40);
        put32(submit, l::SubmitInfo_type);
        put32(submit + l::SubmitInfo_commandBufferCount.x86, 1);
        put32(submit + l::SubmitInfo_pCommandBuffers.x86, commands);
        ASSERT_EQ(call({queue, 1, submit, 0, 0}, &VulkanManager::impl_vkQueueSubmit), VK_SUCCESS);
        ASSERT_EQ(call({queue}, &VulkanManager::impl_vkQueueWaitIdle), VK_SUCCESS);
    };
    const auto pixel = [&](u32 layer, u32 x, u32 y) { return read_u32(mapped + layer * size * size * 4 + (y * size + x) * 4); };
    const auto statistics = [&]() {
        constexpr GuestAddr results = STRUCT_ADDR + 0xD00;
        clear_at(results, 16);
        EXPECT_EQ(call({dev, lo(query_pool), hi(query_pool), 0, 1, 16, results, 16, 0, 0},
                       &VulkanManager::impl_vkGetQueryPoolResults), VK_SUCCESS);
        return std::array<u32, 4>{read_u32(results), read_u32(results + 4), read_u32(results + 8),
                                  read_u32(results + 12)};
    };
    constexpr u32 blue = 0xFFFF0000u;

    // 1. One triangle, two invocations: invocation 0 red into layer 0 with
    //    PrimitiveId 7, invocation 1 green into layer 1 with PrimitiveId 10.
    run([&](u32 command) {
        (void)call({command, l::bind_graphics, lo(layered), hi(layered)}, &VulkanManager::impl_vkCmdBindPipeline);
        (void)call({command, 3, 1, 0, 0}, &VulkanManager::impl_vkCmdDraw);
    });
    for (u32 y = 0; y < size; ++y) {
        for (u32 x = 0; x < size; ++x) {
            EXPECT_EQ(pixel(0, x, y), 0x070000FFu) << x << "," << y;
            EXPECT_EQ(pixel(1, x, y), 0x0A00FF00u) << x << "," << y;
        }
    }
    // 2 invocations, 2 primitives, both clipped.
    EXPECT_EQ(statistics(), (std::array<u32, 4>{2, 2, 2, 2}));

    // 2. An indexed strip {0 1 2, restart, 3 4 5}: two primitives, 0 red
    //    into layer 0 and 1 blue-tagged into layer 1 (PrimitiveId 1).
    run([&](u32 command) {
        (void)call({command, l::bind_graphics, lo(restarted), hi(restarted)}, &VulkanManager::impl_vkCmdBindPipeline);
        (void)call({command, lo(indices), hi(indices), 0, 0, l::index_type_uint16},
                   &VulkanManager::impl_vkCmdBindIndexBuffer);
        (void)call({command, 7, 1, 0, 0, 0}, &VulkanManager::impl_vkCmdDrawIndexed);
    });
    EXPECT_EQ(pixel(0, 1, 1), 0x000000FFu);
    EXPECT_EQ(pixel(1, 1, 1), 0x01FF0000u);
    EXPECT_EQ(statistics(), (std::array<u32, 4>{2, 2, 2, 2}));

    // 3. Triangle list with adjacency, no geometry shader: only vertices
    //    0, 2, 4 -- the top-left half -- are rasterized, into layer 0.
    run([&](u32 command) {
        (void)call({command, l::bind_graphics, lo(adjacency), hi(adjacency)}, &VulkanManager::impl_vkCmdBindPipeline);
        (void)call({command, 6, 1, 0, 0}, &VulkanManager::impl_vkCmdDraw);
    });
    EXPECT_EQ(pixel(0, 0, 0), 0xFF0000FFu);
    EXPECT_EQ(pixel(0, 0, 2), 0xFF0000FFu);
    EXPECT_EQ(pixel(0, 3, 3), blue) << "an adjacency vertex was rasterized";
    EXPECT_EQ(pixel(1, 0, 0), blue);
    EXPECT_EQ(statistics(), (std::array<u32, 4>{0, 0, 1, 1}));

    // Without geometryShader: no geometry stage, no adjacency topology.
    make_device(false);
    pass = make_pass();
    clear_at(pl_info, 0x30);
    put32(pl_info, l::PipelineLayoutCreateInfo_type);
    ASSERT_EQ(call({static_cast<u32>(device_handle_), pl_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreatePipelineLayout),
              VK_SUCCESS);
    pipeline_layout = memory_.read_u64(OUT_ADDR).value();
    const u64 vs2 = module(R"(
#version 450
layout(location = 0) out vec4 v_colour;
void main() { gl_Position = vec4(0.0, 0.0, 0.0, 1.0); v_colour = vec4(1.0); }
)", S::Vertex, STRUCT_ADDR + 0x4000);
    const u64 gs2 = module(R"(
#version 450
layout(triangles) in;
layout(triangle_strip, max_vertices = 3) out;
layout(location = 0) out vec4 g_colour;
void main() { gl_Position = gl_in[0].gl_Position; g_colour = vec4(1.0); EmitVertex(); }
)", S::Geometry, STRUCT_ADDR + 0x6000);
    const u64 fs2 = module(R"(
#version 450
layout(location = 0) in vec4 v_colour;
layout(location = 0) out vec4 o;
void main() { o = v_colour; }
)", S::Fragment, STRUCT_ADDR + 0x8000);
    ASSERT_TRUE(vs2 && gs2 && fs2);
    EXPECT_EQ(make_pipeline(vs2, 0, fs2, l::topology_triangle_list, false), VK_SUCCESS);
    EXPECT_EQ(make_pipeline(vs2, gs2, fs2, l::topology_triangle_list, false), l::validation_failed);
    EXPECT_EQ(make_pipeline(vs2, 0, fs2, l::topology_triangle_list_adjacency, false), l::validation_failed);
}

// The depth bounds test (spec "Depth Bounds Test"): a sample whose stored
// depth Za lies outside [minDepthBounds, maxDepthBounds] loses its coverage
// -- whatever the depth test, before any colour or depth write -- with the
// bounds from the pipeline or VK_DYNAMIC_STATE_DEPTH_BOUNDS; a pipeline
// without a fragment shader is tested too.
TEST_F(VulkanManagerTest, DepthBoundsKeepOnlySamplesWhoseStoredDepthIsInRange) {
    namespace l = vulkan_instance_layout;
    if (!::vitreo::graphics::MetalDevice::instance().available()) GTEST_SKIP() << "no Metal device";
    auto m = make_marshaler();
    const auto call = [&](std::vector<u32> args, auto method) {
        set_args(std::move(args));
        (mgr_.*method)(m);
        return return_value();
    };
    const auto lo = [](u64 h) { return static_cast<u32>(h); };
    const auto hi = [](u64 h) { return static_cast<u32>(h >> 32); };
    std::vector<u8> zero(0x400, 0);
    const auto put32 = [&](GuestAddr at, u32 v) { (void)memory_.write_u32(at, v); };
    const auto put64 = [&](GuestAddr at, u64 v) { (void)memory_.write_u64(at, v); };
    const auto putf = [&](GuestAddr at, float v) { (void)memory_.write_u32(at, std::bit_cast<u32>(v)); };
    const auto clear_at = [&](GuestAddr at, usize n) { (void)memory_.write_bytes(at, zero.data(), n); };
    // A device with depthBounds.
    {
        constexpr GuestAddr dinfo = STRUCT_ADDR, features = STRUCT_ADDR + 0x100;
        clear_at(dinfo, 0x100);
        clear_at(features, l::PhysicalDeviceFeatures_size.x86);
        put32(features + l::PhysicalDeviceFeatures_depthBounds.x86, 1);
        put32(dinfo, l::DeviceCreateInfo_type);
        put32(dinfo + l::DeviceCreateInfo_pEnabledFeatures.x86, features);
        ASSERT_EQ(call({physical_device(), dinfo, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateDevice), VK_SUCCESS);
        device_handle_ = read_u32(OUT_ADDR);
    }
    const u32 dev = static_cast<u32>(device_handle_);
    ::vitreo::graphics::glsl_compiler_init();
    ::vitreo::graphics::GlslCompileOptions gopts{};
    gopts.vulkan_semantics = true;
    const auto module = [&](const char* source, ::vitreo::graphics::ShaderStage stage, GuestAddr code) -> u64 {
        std::vector<u32> words;
        EXPECT_TRUE(::vitreo::graphics::compile_glsl_to_spirv(source, stage, gopts, words)) << source;
        (void)memory_.write_bytes(code, reinterpret_cast<const Byte*>(words.data()), words.size() * 4);
        clear_at(STRUCT_ADDR, 0x40);
        put32(STRUCT_ADDR + l::ShaderModuleCreateInfo_sType.x86, l::ShaderModuleCreateInfo_type);
        put32(STRUCT_ADDR + l::ShaderModuleCreateInfo_codeSize.x86, static_cast<u32>(words.size() * 4));
        put32(STRUCT_ADDR + l::ShaderModuleCreateInfo_pCode.x86, code);
        if (call({dev, STRUCT_ADDR, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateShaderModule) != VK_SUCCESS) return 0;
        return memory_.read_u64(OUT_ADDR).value();
    };
    using S = ::vitreo::graphics::ShaderStage;
    // The left half at depth 0.25 (a strip), and full-screen triangles.
    const u64 left_half = module(R"(
#version 450
void main() {
    vec2 p[4] = vec2[4](vec2(-1.0, -1.0), vec2(0.0, -1.0), vec2(-1.0, 1.0), vec2(0.0, 1.0));
    gl_Position = vec4(p[gl_VertexIndex], 0.25, 1.0);
}
)", S::Vertex, STRUCT_ADDR + 0x4000);
    const u64 full = module(R"(
#version 450
layout(push_constant) uniform P { float z; } p;
void main() {
    vec2 c[3] = vec2[3](vec2(-1.0, -1.0), vec2(3.0, -1.0), vec2(-1.0, 3.0));
    gl_Position = vec4(c[gl_VertexIndex], p.z, 1.0);
}
)", S::Vertex, STRUCT_ADDR + 0x5000);
    const u64 red = module(R"(
#version 450
layout(location = 0) out vec4 o;
void main() { o = vec4(1.0, 0.0, 0.0, 1.0); }
)", S::Fragment, STRUCT_ADDR + 0x6000);
    const u64 green = module(R"(
#version 450
layout(location = 0) out vec4 o;
void main() { o = vec4(0.0, 1.0, 0.0, 1.0); }
)", S::Fragment, STRUCT_ADDR + 0x7000);
    ASSERT_TRUE(left_half && full && red && green);

    // A 4x4 RGBA8 colour and D32 depth target.
    constexpr u32 size = 4;
    const u64 device_memory = allocate_memory(1 << 20, 0, 0);
    const auto image = [&](u32 format, u32 usage, u64 offset) -> u64 {
        clear_at(STRUCT_ADDR, 0x80);
        put32(STRUCT_ADDR + l::ImageCreateInfo_sType.x86, l::ImageCreateInfo_type);
        put32(STRUCT_ADDR + l::ImageCreateInfo_imageType.x86, l::image_type_2d);
        put32(STRUCT_ADDR + l::ImageCreateInfo_format.x86, format);
        put32(STRUCT_ADDR + l::ImageCreateInfo_extent.x86 + l::Extent3D_width.x86, size);
        put32(STRUCT_ADDR + l::ImageCreateInfo_extent.x86 + l::Extent3D_height.x86, size);
        put32(STRUCT_ADDR + l::ImageCreateInfo_extent.x86 + l::Extent3D_depth.x86, 1);
        put32(STRUCT_ADDR + l::ImageCreateInfo_mipLevels.x86, 1);
        put32(STRUCT_ADDR + l::ImageCreateInfo_arrayLayers.x86, 1);
        put32(STRUCT_ADDR + l::ImageCreateInfo_samples.x86, l::sample_1);
        put32(STRUCT_ADDR + l::ImageCreateInfo_tiling.x86, l::tiling_optimal);
        put32(STRUCT_ADDR + l::ImageCreateInfo_usage.x86, usage);
        if (call({dev, STRUCT_ADDR, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateImage) != VK_SUCCESS) return 0;
        const u64 handle = memory_.read_u64(OUT_ADDR).value();
        return bind_image(handle, device_memory, offset) ? handle : 0;
    };
    const auto image_view = [&](u64 target, u32 format, u32 aspect) -> u64 {
        clear_at(STRUCT_ADDR, 0x80);
        put32(STRUCT_ADDR + l::ImageViewCreateInfo_sType.x86, l::ImageViewCreateInfo_type);
        put64(STRUCT_ADDR + l::ImageViewCreateInfo_image.x86, target);
        put32(STRUCT_ADDR + l::ImageViewCreateInfo_viewType.x86, l::image_view_type_2d);
        put32(STRUCT_ADDR + l::ImageViewCreateInfo_format.x86, format);
        put32(STRUCT_ADDR + l::ImageViewCreateInfo_subresourceRange.x86 + l::ImageSubresourceRange_aspectMask.x86, aspect);
        put32(STRUCT_ADDR + l::ImageViewCreateInfo_subresourceRange.x86 + l::ImageSubresourceRange_levelCount.x86, 1);
        put32(STRUCT_ADDR + l::ImageViewCreateInfo_subresourceRange.x86 + l::ImageSubresourceRange_layerCount.x86, 1);
        if (call({dev, STRUCT_ADDR, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateImageView) != VK_SUCCESS) return 0;
        return memory_.read_u64(OUT_ADDR).value();
    };
    const u64 colour = image(l::vkformat_r8g8b8a8_unorm, l::image_color_attachment | l::image_transfer_src, 0);
    const u64 depth = image(l::vkformat_d32_sfloat, l::image_depth_attachment | l::image_transfer_src, 65536);
    ASSERT_TRUE(colour && depth);
    const u64 colour_view = image_view(colour, l::vkformat_r8g8b8a8_unorm, l::aspect_color);
    const u64 depth_view = image_view(depth, l::vkformat_d32_sfloat, l::aspect_depth);
    ASSERT_TRUE(colour_view && depth_view);
    // Render pass: colour cleared to blue, depth to 0.5, both kept.
    constexpr GuestAddr att = STRUCT_ADDR + 0x100, refs = STRUCT_ADDR + 0x180, subp = STRUCT_ADDR + 0x1A0;
    constexpr GuestAddr rp_info = STRUCT_ADDR + 0x200;
    clear_at(att, 0x80);
    for (u32 i = 0; i < 2; ++i) {
        const GuestAddr a = att + i * l::AttachmentDescription_size.x86;
        put32(a + l::AttachmentDescription_format.x86, i ? l::vkformat_d32_sfloat : l::vkformat_r8g8b8a8_unorm);
        put32(a + l::AttachmentDescription_samples.x86, l::sample_1);
        put32(a + l::AttachmentDescription_loadOp.x86, l::attachment_clear);
        put32(a + l::AttachmentDescription_storeOp.x86, l::attachment_store);
        put32(a + l::AttachmentDescription_stencilLoadOp.x86, l::attachment_load_discard);
        put32(a + l::AttachmentDescription_finalLayout.x86, l::layout_transfer_src);
    }
    put32(refs, 0);
    put32(refs + 4, l::layout_color_attachment);
    put32(refs + 8, 1);
    put32(refs + 12, l::layout_depth_attachment);
    clear_at(subp, 0x40);
    put32(subp + l::SubpassDescription_pipelineBindPoint.x86, l::bind_graphics);
    put32(subp + l::SubpassDescription_colorAttachmentCount.x86, 1);
    put32(subp + l::SubpassDescription_pColorAttachments.x86, refs);
    put32(subp + l::SubpassDescription_pDepthStencilAttachment.x86, refs + 8);
    clear_at(rp_info, 0x40);
    put32(rp_info + l::RenderPassCreateInfo_sType.x86, l::RenderPassCreateInfo_type);
    put32(rp_info + l::RenderPassCreateInfo_attachmentCount.x86, 2);
    put32(rp_info + l::RenderPassCreateInfo_pAttachments.x86, att);
    put32(rp_info + l::RenderPassCreateInfo_subpassCount.x86, 1);
    put32(rp_info + l::RenderPassCreateInfo_pSubpasses.x86, subp);
    ASSERT_EQ(call({dev, rp_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateRenderPass), VK_SUCCESS);
    const u64 pass = memory_.read_u64(OUT_ADDR).value();
    constexpr GuestAddr fb_info = STRUCT_ADDR + 0x240, fb_views = STRUCT_ADDR + 0x280;
    put64(fb_views, colour_view);
    put64(fb_views + 8, depth_view);
    clear_at(fb_info, 0x40);
    put32(fb_info + l::FramebufferCreateInfo_sType.x86, l::FramebufferCreateInfo_type);
    put64(fb_info + l::FramebufferCreateInfo_renderPass.x86, pass);
    put32(fb_info + l::FramebufferCreateInfo_attachmentCount.x86, 2);
    put32(fb_info + l::FramebufferCreateInfo_pAttachments.x86, fb_views);
    put32(fb_info + l::FramebufferCreateInfo_width.x86, size);
    put32(fb_info + l::FramebufferCreateInfo_height.x86, size);
    put32(fb_info + l::FramebufferCreateInfo_layers.x86, 1);
    ASSERT_EQ(call({dev, fb_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateFramebuffer), VK_SUCCESS);
    const u64 framebuffer = memory_.read_u64(OUT_ADDR).value();
    // Layout: 4 bytes of vertex push constants (the full triangle's z).
    constexpr GuestAddr pl_info = STRUCT_ADDR + 0x2D0, push_range = STRUCT_ADDR + 0x300;
    clear_at(pl_info, 0x30);
    put32(push_range, l::shader_stage_vertex);
    put32(push_range + 4, 0);
    put32(push_range + 8, 4);
    put32(pl_info, l::PipelineLayoutCreateInfo_type);
    put32(pl_info + l::PipelineLayoutCreateInfo_pushConstantRangeCount.x86, 1);
    put32(pl_info + l::PipelineLayoutCreateInfo_pPushConstantRanges.x86, push_range);
    ASSERT_EQ(call({dev, pl_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreatePipelineLayout), VK_SUCCESS);
    const u64 pipeline_layout = memory_.read_u64(OUT_ADDR).value();

    struct Options {
        u64 vertex{0}, fragment{0};
        u32 topology{l::topology_triangle_list};
        bool depth_test{false}, depth_write{false}, bounds{false}, dynamic_bounds{false}, colour_writes{true};
        float min_bounds{0}, max_bounds{1};
    };
    const auto make_pipeline = [&](const Options& o) -> u64 {
        constexpr GuestAddr gp = STRUCT_ADDR + 0x400;
        constexpr GuestAddr stages = gp + 0x100, vi = gp + 0x1C0, ia = gp + 0x200, vp = gp + 0x220, rs = gp + 0x240;
        constexpr GuestAddr ms = gp + 0x2A0, cb = gp + 0x2E0, cba = gp + 0x320, viewport = gp + 0x360;
        constexpr GuestAddr scissor = gp + 0x380, entry = gp + 0x3F0, ds = gp + 0x480, dyn = gp + 0x500;
        constexpr GuestAddr dyn_states = gp + 0x520;
        clear_at(gp, 0x400);
        clear_at(ds, 0x80);
        clear_at(dyn, 0x40);
        (void)memory_.write_bytes(entry, reinterpret_cast<const Byte*>("main"), 5);
        std::vector<std::pair<u32, u64>> list{{l::shader_stage_vertex, o.vertex}};
        if (o.fragment) list.push_back({l::shader_stage_fragment, o.fragment});
        for (u32 i = 0; i < list.size(); ++i) {
            const GuestAddr at = stages + i * l::PipelineShaderStageCreateInfo_size.x86;
            put32(at + l::PipelineShaderStageCreateInfo_sType.x86, l::PipelineShaderStageCreateInfo_type);
            put32(at + l::PipelineShaderStageCreateInfo_stage.x86, list[i].first);
            put64(at + l::PipelineShaderStageCreateInfo_module.x86, list[i].second);
            put32(at + l::PipelineShaderStageCreateInfo_pName.x86, entry);
        }
        put32(vi + l::PipelineVertexInputStateCreateInfo_sType.x86, l::VertexInputStateCreateInfo_type);
        put32(ia + l::PipelineInputAssemblyStateCreateInfo_sType.x86, l::InputAssemblyStateCreateInfo_type);
        put32(ia + l::PipelineInputAssemblyStateCreateInfo_topology.x86, o.topology);
        putf(viewport + 8, size); putf(viewport + 12, size); putf(viewport + 20, 1.0f);
        put32(scissor + 8, size); put32(scissor + 12, size);
        put32(vp + l::PipelineViewportStateCreateInfo_sType.x86, l::ViewportStateCreateInfo_type);
        put32(vp + l::PipelineViewportStateCreateInfo_viewportCount.x86, 1);
        put32(vp + l::PipelineViewportStateCreateInfo_pViewports.x86, viewport);
        put32(vp + l::PipelineViewportStateCreateInfo_scissorCount.x86, 1);
        put32(vp + l::PipelineViewportStateCreateInfo_pScissors.x86, scissor);
        put32(rs + l::PipelineRasterizationStateCreateInfo_sType.x86, l::RasterizationStateCreateInfo_type);
        putf(rs + l::PipelineRasterizationStateCreateInfo_lineWidth.x86, 1.0f);
        put32(ms + l::PipelineMultisampleStateCreateInfo_sType.x86, l::MultisampleStateCreateInfo_type);
        put32(ms + l::PipelineMultisampleStateCreateInfo_rasterizationSamples.x86, l::sample_1);
        put32(ds + l::PipelineDepthStencilStateCreateInfo_sType.x86, l::DepthStencilStateCreateInfo_type);
        put32(ds + l::PipelineDepthStencilStateCreateInfo_depthTestEnable.x86, o.depth_test ? 1 : 0);
        put32(ds + l::PipelineDepthStencilStateCreateInfo_depthWriteEnable.x86, o.depth_write ? 1 : 0);
        put32(ds + l::PipelineDepthStencilStateCreateInfo_depthCompareOp.x86, l::compare_always);
        put32(ds + l::PipelineDepthStencilStateCreateInfo_depthBoundsTestEnable.x86, o.bounds ? 1 : 0);
        putf(ds + l::PipelineDepthStencilStateCreateInfo_minDepthBounds.x86, o.min_bounds);
        putf(ds + l::PipelineDepthStencilStateCreateInfo_maxDepthBounds.x86, o.max_bounds);
        put32(cb + l::PipelineColorBlendStateCreateInfo_sType.x86, l::ColorBlendStateCreateInfo_type);
        put32(cb + l::PipelineColorBlendStateCreateInfo_attachmentCount.x86, 1);
        put32(cb + l::PipelineColorBlendStateCreateInfo_pAttachments.x86, cba);
        put32(cba + l::PipelineColorBlendAttachmentState_colorWriteMask.x86, o.colour_writes ? 0xF : 0);
        put32(dyn_states, l::dynamic_depth_bounds);
        put32(dyn + l::PipelineDynamicStateCreateInfo_sType.x86, l::DynamicStateCreateInfo_type);
        put32(dyn + l::PipelineDynamicStateCreateInfo_dynamicStateCount.x86, 1);
        put32(dyn + l::PipelineDynamicStateCreateInfo_pDynamicStates.x86, dyn_states);
        put32(gp + l::GraphicsPipelineCreateInfo_sType.x86, l::GraphicsPipelineCreateInfo_type);
        put32(gp + l::GraphicsPipelineCreateInfo_stageCount.x86, static_cast<u32>(list.size()));
        put32(gp + l::GraphicsPipelineCreateInfo_pStages.x86, stages);
        put32(gp + l::GraphicsPipelineCreateInfo_pVertexInputState.x86, vi);
        put32(gp + l::GraphicsPipelineCreateInfo_pInputAssemblyState.x86, ia);
        put32(gp + l::GraphicsPipelineCreateInfo_pViewportState.x86, vp);
        put32(gp + l::GraphicsPipelineCreateInfo_pRasterizationState.x86, rs);
        put32(gp + l::GraphicsPipelineCreateInfo_pMultisampleState.x86, ms);
        put32(gp + l::GraphicsPipelineCreateInfo_pDepthStencilState.x86, ds);
        put32(gp + l::GraphicsPipelineCreateInfo_pColorBlendState.x86, cb);
        if (o.dynamic_bounds) put32(gp + l::GraphicsPipelineCreateInfo_pDynamicState.x86, dyn);
        put64(gp + l::GraphicsPipelineCreateInfo_layout.x86, pipeline_layout);
        put64(gp + l::GraphicsPipelineCreateInfo_renderPass.x86, pass);
        put32(gp + l::GraphicsPipelineCreateInfo_basePipelineIndex.x86, ~0u);
        if (call({dev, 0, 0, 1, gp, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateGraphicsPipelines) != VK_SUCCESS) return 0;
        return memory_.read_u64(OUT_ADDR).value();
    };
    // 1. Writes depth 0.25 over the left half, no colour.
    Options writer{left_half, red, l::topology_triangle_strip, true, true, false, false, false};
    // 2. Red where 0.4 <= Za <= 0.6 (static bounds, no depth test).
    Options inside{full, red};
    inside.bounds = true;
    inside.min_bounds = 0.4f;
    inside.max_bounds = 0.6f;
    // 3. Green where Za is in the dynamic bounds.
    Options dynamic{full, green};
    dynamic.bounds = dynamic.dynamic_bounds = true;
    // 4. No fragment shader: depth 1.0 written where 0.4 <= Za <= 0.6.
    Options depth_only{full, 0};
    depth_only.depth_test = depth_only.depth_write = depth_only.bounds = true;
    depth_only.colour_writes = false;
    depth_only.min_bounds = 0.4f;
    depth_only.max_bounds = 0.6f;
    const u64 p_writer = make_pipeline(writer), p_inside = make_pipeline(inside), p_dynamic = make_pipeline(dynamic),
              p_depth = make_pipeline(depth_only);
    ASSERT_TRUE(p_writer && p_inside && p_dynamic && p_depth);

    const u64 host = allocate_memory(8192);
    const GuestAddr mapped = map_memory(host, 0, 8192);
    const u64 readback = create_buffer(2 * size * size * 4, l::buffer_transfer_dst);
    ASSERT_TRUE(mapped && readback && bind_buffer(readback, host, 0));
    const u32 command = static_cast<u32>(allocate_command_buffer(create_command_pool()));
    constexpr GuestAddr begin_info = STRUCT_ADDR + 0x900, clears = STRUCT_ADDR + 0x940, rp_begin = STRUCT_ADDR + 0x960;
    clear_at(begin_info, 0x20);
    put32(begin_info, l::CommandBufferBeginInfo_type);
    ASSERT_EQ(call({command, begin_info}, &VulkanManager::impl_vkBeginCommandBuffer), VK_SUCCESS);
    clear_at(clears, 32);
    putf(clears + 8, 1.0f);
    putf(clears + 12, 1.0f);
    putf(clears + 16, 0.5f);  // depth
    clear_at(rp_begin, 0x40);
    put32(rp_begin + l::RenderPassBeginInfo_sType.x86, l::RenderPassBeginInfo_type);
    put64(rp_begin + l::RenderPassBeginInfo_renderPass.x86, pass);
    put64(rp_begin + l::RenderPassBeginInfo_framebuffer.x86, framebuffer);
    put32(rp_begin + l::RenderPassBeginInfo_renderArea.x86 + l::Rect2D_extent.x86 + l::Extent2D_width.x86, size);
    put32(rp_begin + l::RenderPassBeginInfo_renderArea.x86 + l::Rect2D_extent.x86 + l::Extent2D_height.x86, size);
    put32(rp_begin + l::RenderPassBeginInfo_clearValueCount.x86, 2);
    put32(rp_begin + l::RenderPassBeginInfo_pClearValues.x86, clears);
    (void)call({command, rp_begin, l::subpass_inline}, &VulkanManager::impl_vkCmdBeginRenderPass);
    const auto bind = [&](u64 p) {
        (void)call({command, l::bind_graphics, lo(p), hi(p)}, &VulkanManager::impl_vkCmdBindPipeline);
    };
    const auto z = [&](float value) {
        constexpr GuestAddr data = STRUCT_ADDR + 0xA00;
        putf(data, value);
        (void)call({command, lo(pipeline_layout), hi(pipeline_layout), l::shader_stage_vertex, 0, 4, data},
                   &VulkanManager::impl_vkCmdPushConstants);
    };
    bind(p_writer);
    (void)call({command, 4, 1, 0, 0}, &VulkanManager::impl_vkCmdDraw);
    bind(p_inside);
    z(0.9f);
    (void)call({command, 3, 1, 0, 0}, &VulkanManager::impl_vkCmdDraw);
    bind(p_dynamic);
    (void)call({command, std::bit_cast<u32>(0.2f), std::bit_cast<u32>(0.3f)}, &VulkanManager::impl_vkCmdSetDepthBounds);
    (void)call({command, 3, 1, 0, 0}, &VulkanManager::impl_vkCmdDraw);
    bind(p_depth);
    z(1.0f);
    (void)call({command, 3, 1, 0, 0}, &VulkanManager::impl_vkCmdDraw);
    (void)call({command}, &VulkanManager::impl_vkCmdEndRenderPass);
    constexpr GuestAddr region = STRUCT_ADDR + 0xA80;
    const auto copy_out = [&](u64 target, u32 aspect, u64 offset) {
        clear_at(region, 0x40);
        put64(region + l::BufferImageCopy_bufferOffset.x86, offset);
        put32(region + l::BufferImageCopy_imageSubresource.x86 + l::ImageSubresourceLayers_aspectMask.x86, aspect);
        put32(region + l::BufferImageCopy_imageSubresource.x86 + l::ImageSubresourceLayers_layerCount.x86, 1);
        put32(region + l::BufferImageCopy_imageExtent.x86 + l::Extent3D_width.x86, size);
        put32(region + l::BufferImageCopy_imageExtent.x86 + l::Extent3D_height.x86, size);
        put32(region + l::BufferImageCopy_imageExtent.x86 + l::Extent3D_depth.x86, 1);
        full_barrier(command);
        (void)call({command, lo(target), hi(target), l::layout_transfer_src, lo(readback), hi(readback), 1, region},
                   &VulkanManager::impl_vkCmdCopyImageToBuffer);
    };
    copy_out(colour, l::aspect_color, 0);
    copy_out(depth, l::aspect_depth, size * size * 4);
    ASSERT_EQ(call({command}, &VulkanManager::impl_vkEndCommandBuffer), VK_SUCCESS);
    ASSERT_EQ(call({dev, 0, 0, OUT_ADDR}, &VulkanManager::impl_vkGetDeviceQueue), VK_SUCCESS);
    const u32 queue = read_u32(OUT_ADDR);
    constexpr GuestAddr commands = STRUCT_ADDR + 0xB00, submit = STRUCT_ADDR + 0xB20;
    put32(commands, command);
    clear_at(submit, 0x40);
    put32(submit, l::SubmitInfo_type);
    put32(submit + l::SubmitInfo_commandBufferCount.x86, 1);
    put32(submit + l::SubmitInfo_pCommandBuffers.x86, commands);
    ASSERT_EQ(call({queue, 1, submit, 0, 0}, &VulkanManager::impl_vkQueueSubmit), VK_SUCCESS);
    ASSERT_EQ(call({queue}, &VulkanManager::impl_vkQueueWaitIdle), VK_SUCCESS);
    for (u32 y = 0; y < size; ++y) {
        for (u32 x = 0; x < size; ++x) {
            const bool left = x < 2;
            // Left: Za 0.25 -- outside [0.4, 0.6], inside [0.2, 0.3]: green.
            // Right: Za 0.5 -- inside [0.4, 0.6]: red, then outside the
            // dynamic bounds; its depth becomes 1.0, the left's stays.
            EXPECT_EQ(read_u32(mapped + (y * size + x) * 4), left ? 0xFF00FF00u : 0xFF0000FFu) << x << "," << y;
            float stored = 0;
            const u32 bits = read_u32(mapped + size * size * 4 + (y * size + x) * 4);
            std::memcpy(&stored, &bits, 4);
            EXPECT_FLOAT_EQ(stored, left ? 0.25f : 1.0f) << x << "," << y;
        }
    }
    // Deferred lights: one render pass each over the kept attachments, with
    // bounds and no depth write. They read the attached depth, so nothing
    // separates them and one encoder draws them all.
    for (u32 i = 0; i < 2; ++i) {
        const GuestAddr a = att + i * l::AttachmentDescription_size.x86;
        put32(a + l::AttachmentDescription_loadOp.x86, l::attachment_load);
        put32(a + l::AttachmentDescription_initialLayout.x86, l::layout_transfer_src);
    }
    ASSERT_EQ(call({dev, rp_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateRenderPass), VK_SUCCESS);
    const u64 light_pass = memory_.read_u64(OUT_ADDR).value();
    ASSERT_EQ(call({command, 0}, &VulkanManager::impl_vkResetCommandBuffer), VK_SUCCESS);
    ASSERT_EQ(call({command, begin_info}, &VulkanManager::impl_vkBeginCommandBuffer), VK_SUCCESS);
    put64(rp_begin + l::RenderPassBeginInfo_renderPass.x86, light_pass);
    constexpr u32 lights = 4;
    for (u32 i = 0; i < lights; ++i) {
        (void)call({command, rp_begin, l::subpass_inline}, &VulkanManager::impl_vkCmdBeginRenderPass);
        // Stored depth is 0.25 on the left, 1.0 on the right. The last light
        // alone reaches the right half; the first, the left.
        bind(p_dynamic);
        const float low = i == 0 ? 0.2f : i == lights - 1 ? 0.9f : 0.5f, high = i == 0 ? 0.3f : i == lights - 1 ? 1.0f : 0.6f;
        (void)call({command, std::bit_cast<u32>(low), std::bit_cast<u32>(high)}, &VulkanManager::impl_vkCmdSetDepthBounds);
        z(0.9f);
        (void)call({command, 3, 1, 0, 0}, &VulkanManager::impl_vkCmdDraw);
        (void)call({command}, &VulkanManager::impl_vkCmdEndRenderPass);
    }
    copy_out(colour, l::aspect_color, 0);
    copy_out(depth, l::aspect_depth, size * size * 4);
    ASSERT_EQ(call({command}, &VulkanManager::impl_vkEndCommandBuffer), VK_SUCCESS);
    auto& metal_queue = ::vitreo::graphics::MetalSubmitQueue::instance();
    const auto merged = [&] {
        return metal_queue.passes_continued() + metal_queue.passes_folded() - metal_queue.folds_split();
    };
    const u64 before = merged();
    ASSERT_EQ(call({queue, 1, submit, 0, 0}, &VulkanManager::impl_vkQueueSubmit), VK_SUCCESS);
    ASSERT_EQ(call({queue}, &VulkanManager::impl_vkQueueWaitIdle), VK_SUCCESS);
    EXPECT_EQ(merged() - before, lights - 1);
    for (u32 y = 0; y < size; ++y) {
        for (u32 x = 0; x < size; ++x) {
            EXPECT_EQ(read_u32(mapped + (y * size + x) * 4), 0xFF00FF00u) << x << "," << y;
            EXPECT_EQ(std::bit_cast<float>(read_u32(mapped + size * size * 4 + (y * size + x) * 4)), x < 2 ? 0.25f : 1.0f)
                << x << "," << y;
        }
    }
}

// -----------------------------------------------------------------------------
// Device, queue and command buffers
// -----------------------------------------------------------------------------

TEST_F(VulkanManagerTest, DescriptorPoolAllocationIsAtomicAndRestoresCapacity) {
    namespace l = vulkan_instance_layout;
    ASSERT_TRUE(create_device());
    constexpr u32 layout_info = STRUCT_ADDR;
    constexpr u32 binding = STRUCT_ADDR + 0x80;
    constexpr u32 pool_info = STRUCT_ADDR + 0x100;
    constexpr u32 pool_size = STRUCT_ADDR + 0x180;
    constexpr u32 allocate_info = STRUCT_ADDR + 0x200;
    constexpr u32 layout_array = STRUCT_ADDR + 0x280;
    constexpr u32 set_array = STRUCT_ADDR + 0x300;
    auto m = make_marshaler();
    const auto put32 = [&](GuestAddr at, u32 value) {
        EXPECT_TRUE(memory_.write_u32(at, value).is_ok());
    };
    const auto put64 = [&](GuestAddr at, u64 value) {
        EXPECT_TRUE(memory_.write_u64(at, value).is_ok());
    };
    put32(layout_info + l::DescriptorSetLayoutCreateInfo_sType.x86, l::DescriptorSetLayoutCreateInfo_type);
    put32(layout_info + l::DescriptorSetLayoutCreateInfo_bindingCount.x86, 1);
    put32(layout_info + l::DescriptorSetLayoutCreateInfo_pBindings.x86, binding);
    put32(binding + l::DescriptorSetLayoutBinding_descriptorType.x86, l::descriptor_storage_buffer);
    put32(binding + l::DescriptorSetLayoutBinding_descriptorCount.x86, 1);
    put32(binding + l::DescriptorSetLayoutBinding_stageFlags.x86, l::shader_stage_compute);
    set_args({static_cast<u32>(device_handle_), layout_info, 0, OUT_ADDR});
    mgr_.impl_vkCreateDescriptorSetLayout(m);
    ASSERT_EQ(return_value(), VK_SUCCESS);
    const u64 layout = memory_.read_u64(OUT_ADDR).value();

    put32(pool_info + l::DescriptorPoolCreateInfo_sType.x86, l::DescriptorPoolCreateInfo_type);
    put32(pool_info + l::DescriptorPoolCreateInfo_flags.x86, l::descriptor_pool_free_set);
    put32(pool_info + l::DescriptorPoolCreateInfo_maxSets.x86, 2);
    put32(pool_info + l::DescriptorPoolCreateInfo_poolSizeCount.x86, 1);
    put32(pool_info + l::DescriptorPoolCreateInfo_pPoolSizes.x86, pool_size);
    put32(pool_size + l::DescriptorPoolSize_type.x86, l::descriptor_storage_buffer);
    put32(pool_size + l::DescriptorPoolSize_descriptorCount.x86, 1);
    set_args({static_cast<u32>(device_handle_), pool_info, 0, OUT_ADDR});
    mgr_.impl_vkCreateDescriptorPool(m);
    ASSERT_EQ(return_value(), VK_SUCCESS);
    const u64 pool = memory_.read_u64(OUT_ADDR).value();

    put32(allocate_info + l::DescriptorSetAllocateInfo_sType.x86, l::DescriptorSetAllocateInfo_type);
    put64(allocate_info + l::DescriptorSetAllocateInfo_descriptorPool.x86, pool);
    put32(allocate_info + l::DescriptorSetAllocateInfo_pSetLayouts.x86, layout_array);
    put64(layout_array, layout);
    put64(layout_array + sizeof(u64), layout);
    const auto allocate_sets = [&](u32 count) {
        put32(allocate_info + l::DescriptorSetAllocateInfo_descriptorSetCount.x86, count);
        set_args({static_cast<u32>(device_handle_), allocate_info, set_array});
        mgr_.impl_vkAllocateDescriptorSets(m);
        return return_value();
    };
    put64(set_array, 0xfeed);
    put64(set_array + sizeof(u64), 0xfeed);
    EXPECT_EQ(allocate_sets(2), l::descriptor_out_of_pool_memory);
    EXPECT_EQ(memory_.read_u64(set_array).value(), 0u);
    EXPECT_EQ(memory_.read_u64(set_array + sizeof(u64)).value(), 0u);

    ASSERT_EQ(allocate_sets(1), VK_SUCCESS);
    const u64 first = memory_.read_u64(set_array).value();
    const auto free_set = [&](u64 handle) {
        put64(set_array, handle);
        set_args({static_cast<u32>(device_handle_), static_cast<u32>(pool), static_cast<u32>(pool >> 32), 1, set_array});
        mgr_.impl_vkFreeDescriptorSets(m);
        return return_value();
    };
    EXPECT_EQ(free_set(first), VK_SUCCESS);
    ASSERT_EQ(allocate_sets(1), VK_SUCCESS);
    const u64 second = memory_.read_u64(set_array).value();
    EXPECT_NE(first, second);

    set_args({static_cast<u32>(device_handle_), static_cast<u32>(pool), static_cast<u32>(pool >> 32), 0});
    mgr_.impl_vkResetDescriptorPool(m);
    EXPECT_EQ(return_value(), VK_SUCCESS);
    EXPECT_EQ(free_set(second), l::validation_failed);
    EXPECT_EQ(allocate_sets(1), VK_SUCCESS);
}

TEST_F(VulkanManagerTest, CreateDeviceSucceedsOnTheRealPhysicalDevice) {
    EXPECT_EQ(create_device(), true);
    EXPECT_NE(device_handle_, 0u);
}

TEST_F(VulkanManagerTest, GetDeviceQueueReturnsQueueForFamilyZero) {
    ASSERT_TRUE(create_device());
    set_args({static_cast<u32>(device_handle_), 0, 0, OUT_ADDR});
    auto m = make_marshaler();
    mgr_.impl_vkGetDeviceQueue(m);
    EXPECT_NE(read_u32(OUT_ADDR), 0u);
}

TEST_F(VulkanManagerTest, GetDeviceQueueRejectsFamiliesThatWereNeverAdvertised) {
    ASSERT_TRUE(create_device());
    // Only family 0 / queue 0 exists, per the queue-family properties. Handing
    // back a queue for family 3 would contradict our own enumeration.
    set_args({static_cast<u32>(device_handle_), 3, 0, OUT_ADDR});
    auto m = make_marshaler();
    mgr_.impl_vkGetDeviceQueue(m);
    EXPECT_EQ(read_u32(OUT_ADDR), 0u);
}

TEST_F(VulkanManagerTest, CommandPoolAndBufferRoundTrip) {
    ASSERT_TRUE(create_device());
    const u64 pool = create_command_pool();
    ASSERT_NE(pool, 0u);

    const u64 buffer = allocate_command_buffer(pool);
    ASSERT_NE(buffer, 0u);
    EXPECT_EQ(mgr_.command_buffer_count(), 1u);
}

TEST_F(VulkanManagerTest, CommandBufferStateMachineIsEnforced) {
    ASSERT_TRUE(create_device());
    const u64 buffer = allocate_command_buffer(create_command_pool());
    ASSERT_NE(buffer, 0u);
    constexpr GuestAddr begin_info = STRUCT_ADDR + 0x400;
    ASSERT_TRUE(memory_.write_u32(begin_info, vulkan_instance_layout::CommandBufferBeginInfo_type).is_ok());

    // Ending a buffer that never began is a use error, not a no-op.
    set_args({static_cast<u32>(buffer)});
    auto premature_end = make_marshaler();
    mgr_.impl_vkEndCommandBuffer(premature_end);
    EXPECT_NE(return_value(), VK_SUCCESS);

    set_args({static_cast<u32>(buffer), begin_info});
    auto begin = make_marshaler();
    mgr_.impl_vkBeginCommandBuffer(begin);
    EXPECT_EQ(return_value(), VK_SUCCESS);

    // Beginning twice means the app has lost track of its own state; accepting
    // it silently hides that until the recorded commands come out wrong.
    set_args({static_cast<u32>(buffer), begin_info});
    auto double_begin = make_marshaler();
    mgr_.impl_vkBeginCommandBuffer(double_begin);
    EXPECT_NE(return_value(), VK_SUCCESS);

    set_args({static_cast<u32>(buffer)});
    auto end = make_marshaler();
    mgr_.impl_vkEndCommandBuffer(end);
    EXPECT_EQ(return_value(), VK_SUCCESS);
}

TEST_F(VulkanManagerTest, ResetCommandPoolReturnsBuffersToInitialWithoutFreeing) {
    ASSERT_TRUE(create_device());
    const u64 pool = create_command_pool();
    const u64 buffer = allocate_command_buffer(pool);
    ASSERT_NE(buffer, 0u);
    constexpr GuestAddr begin_info = STRUCT_ADDR + 0x400;
    ASSERT_TRUE(memory_.write_u32(begin_info, vulkan_instance_layout::CommandBufferBeginInfo_type).is_ok());

    set_args({static_cast<u32>(buffer), begin_info});
    auto begin = make_marshaler();
    mgr_.impl_vkBeginCommandBuffer(begin);
    ASSERT_EQ(return_value(), VK_SUCCESS);

    // A 64-bit pool handle occupies two x86 stack slots; passing it as one
    // would reset nothing and silently succeed.
    set_args({static_cast<u32>(device_handle_),
              static_cast<u32>(pool & 0xFFFFFFFFu),
              static_cast<u32>(pool >> 32), 0});
    auto reset = make_marshaler();
    mgr_.impl_vkResetCommandPool(reset);
    EXPECT_EQ(return_value(), VK_SUCCESS);

    // Reset returns buffers to Initial but does not free them - that is the
    // distinction from vkDestroyCommandPool.
    EXPECT_EQ(mgr_.command_buffer_count(), 1u);
    set_args({static_cast<u32>(buffer), begin_info});
    auto begin_again = make_marshaler();
    mgr_.impl_vkBeginCommandBuffer(begin_again);
    EXPECT_EQ(return_value(), VK_SUCCESS) << "buffer should be recordable again";
}

TEST_F(VulkanManagerTest, DestroyCommandPoolFreesItsBuffers) {
    ASSERT_TRUE(create_device());
    const u64 pool = create_command_pool();
    ASSERT_NE(allocate_command_buffer(pool), 0u);
    ASSERT_EQ(mgr_.command_buffer_count(), 1u);

    set_args({static_cast<u32>(device_handle_),
              static_cast<u32>(pool & 0xFFFFFFFFu),
              static_cast<u32>(pool >> 32), 0});
    auto m = make_marshaler();
    mgr_.impl_vkDestroyCommandPool(m);
    EXPECT_EQ(mgr_.command_buffer_count(), 0u)
        << "destroying a pool frees every buffer allocated from it";
}

TEST_F(VulkanManagerTest, DestroyDeviceDropsItsPoolsAndBuffers) {
    ASSERT_TRUE(create_device());
    ASSERT_NE(allocate_command_buffer(create_command_pool()), 0u);
    ASSERT_EQ(mgr_.device_count(), 1u);

    set_args({static_cast<u32>(device_handle_), 0});
    auto m = make_marshaler();
    mgr_.impl_vkDestroyDevice(m);
    EXPECT_EQ(mgr_.device_count(), 0u);
    EXPECT_EQ(mgr_.command_buffer_count(), 0u);
}

// -----------------------------------------------------------------------------
// Device memory and buffers
// -----------------------------------------------------------------------------

TEST_F(VulkanManagerTest, AllocateMemorySucceedsAndFreeReleasesIt) {
    ASSERT_TRUE(create_device());
    const u64 memory = allocate_memory(4096);
    ASSERT_NE(memory, 0u);
    EXPECT_EQ(mgr_.allocation_count(), 1u);

    set_args({static_cast<u32>(device_handle_),
              static_cast<u32>(memory & 0xFFFFFFFFu),
              static_cast<u32>(memory >> 32), 0});
    auto m = make_marshaler();
    mgr_.impl_vkFreeMemory(m);
    EXPECT_EQ(mgr_.allocation_count(), 0u);
}

TEST_F(VulkanManagerTest, AllocateMemoryRejectsUnadvertisedMemoryType) {
    ASSERT_TRUE(create_device());
    // The advertised types are 0 and 1 (see MemoryPropertiesSeparateDeviceLocalFromHostVisibleMemory).
    std::vector<u8> info(32, 0);
    (void)memory_.write_bytes(STRUCT_ADDR, info.data(), info.size());
    (void)memory_.write_u64(STRUCT_ADDR + 8, 4096);
    (void)memory_.write_u32(STRUCT_ADDR + 16, 3);  // memoryTypeIndex

    set_args({static_cast<u32>(device_handle_), STRUCT_ADDR, 0, OUT_ADDR});
    auto m = make_marshaler();
    mgr_.impl_vkAllocateMemory(m);
    EXPECT_NE(return_value(), VK_SUCCESS);
}

TEST_F(VulkanManagerTest, MappedMemoryIsGuestWritableAndZeroCopy) {
    ASSERT_TRUE(create_device());
    const u64 memory = allocate_memory(4096);
    ASSERT_NE(memory, 0u);

    const GuestAddr mapped = map_memory(memory, 0, 4096);
    ASSERT_NE(mapped, 0u) << "vkMapMemory must hand back a guest address";

    // The point of binding the MTLBuffer's own storage into the guest address
    // space: a guest write is immediately visible to the GPU with no staging
    // copy. If this were a staged buffer the write would not be observable
    // until an explicit flush, which HOST_COHERENT promises is unnecessary.
    ASSERT_TRUE(memory_.write_u32(mapped, 0xCAFEBABE).is_ok());
    EXPECT_EQ(read_u32(mapped), 0xCAFEBABEu);
    ASSERT_TRUE(memory_.write_u32(mapped + 4092, 0x12345678).is_ok());
    EXPECT_EQ(read_u32(mapped + 4092), 0x12345678u) << "end of range must be mapped";
}

TEST_F(VulkanManagerTest, DoubleMapIsRejected) {
    ASSERT_TRUE(create_device());
    const u64 memory = allocate_memory(4096);
    ASSERT_NE(map_memory(memory, 0, 4096), 0u);

    // Vulkan forbids mapping an already-mapped allocation.
    EXPECT_EQ(map_memory(memory, 0, 4096), 0u);
}

TEST_F(VulkanManagerTest, UnmapAllowsRemapping) {
    ASSERT_TRUE(create_device());
    const u64 memory = allocate_memory(4096);
    ASSERT_NE(map_memory(memory, 0, 4096), 0u);

    set_args({static_cast<u32>(device_handle_),
              static_cast<u32>(memory & 0xFFFFFFFFu),
              static_cast<u32>(memory >> 32)});
    auto unmap = make_marshaler();
    mgr_.impl_vkUnmapMemory(unmap);

    EXPECT_NE(map_memory(memory, 0, 4096), 0u) << "remapping after unmap must work";
}

TEST_F(VulkanManagerTest, MapRejectsRangesPastTheAllocation) {
    ASSERT_TRUE(create_device());
    const u64 memory = allocate_memory(4096);
    // Offset plus size must stay inside the allocation, or the guest would get
    // a mapping that runs off the end of the MTLBuffer.
    EXPECT_EQ(map_memory(memory, 2048, 4096), 0u);
    EXPECT_EQ(map_memory(memory, 8192, 16), 0u);
}

TEST_F(VulkanManagerTest, BufferMemoryRequirementsReportSizeAndTypeMask) {
    ASSERT_TRUE(create_device());
    const u64 buffer = create_buffer(1024);
    ASSERT_NE(buffer, 0u);

    set_args({static_cast<u32>(device_handle_),
              static_cast<u32>(buffer & 0xFFFFFFFFu),
              static_cast<u32>(buffer >> 32), STRUCT_ADDR});
    auto m = make_marshaler();
    mgr_.impl_vkGetBufferMemoryRequirements(m);

    auto size = memory_.read_u64(STRUCT_ADDR);
    ASSERT_TRUE(size.is_ok());
    EXPECT_EQ(size.value(), 1024u);
    // A buffer may live in either memory type (device-local or host-visible).
    EXPECT_EQ(read_u32(STRUCT_ADDR + 16), 0x3u);
}

TEST_F(VulkanManagerTest, BindBufferMemorySucceedsOnceAndRejectsRebinding) {
    ASSERT_TRUE(create_device());
    const u64 memory = allocate_memory(4096);
    const u64 buffer = create_buffer(1024);
    ASSERT_NE(memory, 0u);
    ASSERT_NE(buffer, 0u);

    EXPECT_TRUE(bind_buffer(buffer, memory, 0));
    // Rebinding would leave descriptors pointing at the previous allocation.
    EXPECT_FALSE(bind_buffer(buffer, memory, 0));
}

TEST_F(VulkanManagerTest, BindBufferMemoryRejectsOffsetsThatOverrunTheAllocation) {
    ASSERT_TRUE(create_device());
    const u64 memory = allocate_memory(1024);
    const u64 buffer = create_buffer(1024);
    ASSERT_NE(memory, 0u);
    ASSERT_NE(buffer, 0u);

    // offset 512 + size 1024 exceeds the 1024-byte allocation.
    EXPECT_FALSE(bind_buffer(buffer, memory, 512));
}

TEST_F(VulkanManagerTest, DedicatedMemoryBindsOnlyItsSelectedBufferAtZero) {
    namespace layout = vulkan_instance_layout;
    ASSERT_TRUE(create_device());
    const auto chosen_buffer = create_buffer(1024);
    const auto other_buffer = create_buffer(1024);
    ASSERT_NE(chosen_buffer, 0u);
    ASSERT_NE(other_buffer, 0u);
    constexpr GuestAddr chain = STRUCT_ADDR + 0x100;
    (void)memory_.write_u32(chain + layout::MemoryDedicatedAllocateInfo_sType(false),
                             layout::DedicatedAllocateInfo_type);
    (void)memory_.write_u32(chain + layout::MemoryDedicatedAllocateInfo_pNext(false), 0);
    (void)memory_.write_u64(chain + layout::MemoryDedicatedAllocateInfo_image(false), 0);
    (void)memory_.write_u64(chain + layout::MemoryDedicatedAllocateInfo_buffer(false), chosen_buffer);
    EXPECT_EQ(allocate_memory(1023, chain), 0u);
    const auto memory = allocate_memory(2048, chain);
    ASSERT_NE(memory, 0u);
    EXPECT_FALSE(bind_buffer(other_buffer, memory, 0));
    EXPECT_FALSE(bind_buffer(chosen_buffer, memory, 256));
    EXPECT_TRUE(bind_buffer(chosen_buffer, memory, 0));
}

TEST_F(VulkanManagerTest, BufferCopyRejectsOverlapAcrossDistinctAliasedBuffers) {
    namespace layout = vulkan_instance_layout;
    ASSERT_TRUE(create_device());
    const auto memory = allocate_memory(4096);
    const auto source = create_buffer(1024, layout::buffer_transfer_src);
    const auto destination = create_buffer(1024, layout::buffer_transfer_dst);
    ASSERT_TRUE(bind_buffer(source, memory, 0));
    ASSERT_TRUE(bind_buffer(destination, memory, 256));
    const auto command = allocate_command_buffer(create_command_pool());
    ASSERT_NE(command, 0u);
    (void)memory_.write_u32(STRUCT_ADDR, layout::CommandBufferBeginInfo_type);
    (void)memory_.write_u32(STRUCT_ADDR + 4, 0);
    (void)memory_.write_u32(STRUCT_ADDR + 8, 0);
    set_args({static_cast<u32>(command), STRUCT_ADDR});
    auto begin = make_marshaler();
    mgr_.impl_vkBeginCommandBuffer(begin);
    ASSERT_EQ(return_value(), VK_SUCCESS);

    (void)memory_.write_u64(STRUCT_ADDR + layout::BufferCopy_srcOffset(false), 255);
    (void)memory_.write_u64(STRUCT_ADDR + layout::BufferCopy_dstOffset(false), 0);
    (void)memory_.write_u64(STRUCT_ADDR + layout::BufferCopy_size_member(false), 2);
    set_args({static_cast<u32>(command), static_cast<u32>(source), static_cast<u32>(source >> 32),
        static_cast<u32>(destination), static_cast<u32>(destination >> 32), 1, STRUCT_ADDR});
    auto copy = make_marshaler();
    mgr_.impl_vkCmdCopyBuffer(copy);
    set_args({static_cast<u32>(command)});
    auto end = make_marshaler();
    mgr_.impl_vkEndCommandBuffer(end);
    EXPECT_EQ(static_cast<u32>(return_value()), layout::unknown_error);
}

TEST_F(VulkanManagerTest, DestroyBufferReleasesIt) {
    ASSERT_TRUE(create_device());
    const u64 buffer = create_buffer(256);
    ASSERT_EQ(mgr_.buffer_count(), 1u);

    set_args({static_cast<u32>(device_handle_),
              static_cast<u32>(buffer & 0xFFFFFFFFu),
              static_cast<u32>(buffer >> 32), 0});
    auto m = make_marshaler();
    mgr_.impl_vkDestroyBuffer(m);
    EXPECT_EQ(mgr_.buffer_count(), 0u);
}

// -----------------------------------------------------------------------------
// Images and image views
// -----------------------------------------------------------------------------

TEST_F(VulkanManagerTest, CreateImageAcceptsASupportedFormat) {
    ASSERT_TRUE(create_device());
    // VK_FORMAT_B8G8R8A8_UNORM
    EXPECT_NE(create_image(64, 64, 44, /*linear=*/true), 0u);
    EXPECT_EQ(mgr_.image_count(), 1u);
}

TEST_F(VulkanManagerTest, CreateImageAcceptsLinearR8WithStorageUsage) {
    namespace l = vulkan_instance_layout;
    ASSERT_TRUE(create_device());
    // Linear R8_UNORM with TRANSFER|SAMPLED|STORAGE, and later COLOR.
    constexpr u32 usage =
        l::image_transfer_src | l::image_transfer_dst | l::image_sampled | l::image_storage;
    const u64 image = create_image(2048, 2048, l::vkformat_r8_unorm, /*linear=*/true, usage);
    ASSERT_NE(image, 0u);
    set_args({static_cast<u32>(device_handle_),
              static_cast<u32>(image & 0xFFFFFFFFu),
              static_cast<u32>(image >> 32), STRUCT_ADDR});
    auto m = make_marshaler();
    mgr_.impl_vkGetImageMemoryRequirements(m);
    ASSERT_TRUE(memory_.read_u64(STRUCT_ADDR).is_ok());
    const u64 size = memory_.read_u64(STRUCT_ADDR).value();
    ASSERT_NE(size, 0u);
    const u64 memory = allocate_memory(size, 0, /*type=*/1);
    ASSERT_NE(memory, 0u);
    EXPECT_TRUE(bind_image(image, memory, 0));
}

TEST_F(VulkanManagerTest, CreateImageAcceptsLinearR8WithColorAttachmentUsage) {
    namespace l = vulkan_instance_layout;
    ASSERT_TRUE(create_device());
    constexpr u32 usage = l::image_transfer_src | l::image_transfer_dst | l::image_sampled |
                          l::image_color_attachment;
    EXPECT_NE(create_image(256, 256, l::vkformat_r8_unorm, /*linear=*/true, usage), 0u);
}

TEST_F(VulkanManagerTest, CreateImageRefusesAnUnsupportedFormat) {
    ASSERT_TRUE(create_device());
    // Substituting a near-miss format would give the caller wrong colours
    // everywhere with nothing pointing at the cause.
    EXPECT_EQ(create_image(64, 64, /*vk_format=*/9999, true), 0u);
}

TEST_F(VulkanManagerTest, ImageMemoryRequirementsAlignRowPitch) {
    ASSERT_TRUE(create_device());
    const u64 image = create_image(100, 10, 44, true);
    ASSERT_NE(image, 0u);

    set_args({static_cast<u32>(device_handle_),
              static_cast<u32>(image & 0xFFFFFFFFu),
              static_cast<u32>(image >> 32), STRUCT_ADDR});
    auto m = make_marshaler();
    mgr_.impl_vkGetImageMemoryRequirements(m);

    auto size = memory_.read_u64(STRUCT_ADDR);
    ASSERT_TRUE(size.is_ok());
    // 100 px * 4 bytes = 400, aligned up to 512; times 10 rows.
    EXPECT_EQ(size.value(), 512u * 10u)
        << "row pitch must be 256-aligned for buffer-backed textures";
}

TEST_F(VulkanManagerTest, LinearImageAliasesTheMemoryTheGuestMapped) {
    ASSERT_TRUE(create_device());
    const u32 width = 64, height = 4;
    const u64 memory = allocate_memory(256 * height);
    const u64 image = create_image(width, height, 44, /*linear=*/true);
    ASSERT_NE(memory, 0u);
    ASSERT_NE(image, 0u);
    ASSERT_TRUE(bind_image(image, memory, 0));

    // This is the whole point of a buffer-backed texture: the guest maps the
    // allocation, writes pixels, and those are the bytes the GPU samples. If
    // the texture had its own storage the write would go nowhere.
    const GuestAddr mapped = map_memory(memory, 0, 256 * height);
    ASSERT_NE(mapped, 0u);
    ASSERT_TRUE(memory_.write_u32(mapped, 0xFF0000FF).is_ok());
    ASSERT_TRUE(memory_.write_u32(mapped + 256, 0xFF00FF00).is_ok());
    set_args({static_cast<u32>(device_handle_), static_cast<u32>(memory),
              static_cast<u32>(memory >> 32)});
    auto unmap = make_marshaler();
    mgr_.impl_vkUnmapMemory(unmap);
    const GuestAddr row = map_memory(memory, 256, 4);
    ASSERT_NE(row, 0u);
    EXPECT_EQ(read_u32(row), 0xFF00FF00u);
}

TEST_F(VulkanManagerTest, BindImageMemoryRejectsUndersizedAllocations) {
    ASSERT_TRUE(create_device());
    const u64 memory = allocate_memory(256);  // one row
    const u64 image = create_image(64, 8, 44, true);  // needs eight
    ASSERT_NE(memory, 0u);
    ASSERT_NE(image, 0u);
    EXPECT_FALSE(bind_image(image, memory, 0));
}

TEST_F(VulkanManagerTest, SharedBackendLinearTextureReadsPixelsFromHeapOffset) {
    auto& backend = ::vitreo::graphics::MetalDevice::instance();
    ::vitreo::graphics::BackendHeapDesc heap_desc{};
    heap_desc.size = 4096;
    heap_desc.cpu_visible = true;
    heap_desc.buffers_only = true;
    auto heap = backend.create_heap(heap_desc);
    ASSERT_TRUE(heap);
    auto* bytes = static_cast<u8*>(heap->host_pointer());
    ASSERT_NE(bytes, nullptr);

    ::vitreo::graphics::BackendTexture2DDesc desc{};
    desc.width = 4;
    desc.height = 2;
    desc.pixel_format = ::vitreo::graphics::PixelFormat::RGBA8Unorm;
    desc.shader_resource = true;
    desc.render_target = true;
    EXPECT_FALSE(backend.create_linear_texture_2d(desc, *heap, 1, 256));
    EXPECT_FALSE(backend.create_linear_texture_2d(desc, *heap, 3840, 256));
    auto texture = backend.create_linear_texture_2d(desc, *heap, 256, 256);
    ASSERT_TRUE(texture);

    const std::array<u32, 4> first{0xff0000ff, 0xff00ff00, 0xffff0000, 0xff112233};
    const std::array<u32, 4> second{0xff445566, 0xff778899, 0xffaabbcc, 0xffddeeff};
    std::memcpy(bytes + 256, first.data(), sizeof(first));
    std::memcpy(bytes + 512, second.data(), sizeof(second));
    std::array<std::array<u32, 4>, 2> pixels{};
    ASSERT_TRUE(texture->readback(0, pixels.data(), sizeof(first)));
    EXPECT_EQ(pixels[0], first);
    EXPECT_EQ(pixels[1], second);

    auto commands = backend.create_command_list();
    ASSERT_TRUE(commands);
    {
        ::vitreo::graphics::BackendCommandListCapture capture(commands.get());
        ASSERT_TRUE(capture.active());
        ASSERT_TRUE(texture->clear_render_target({0.f, 1.f, 0.f, 1.f}));
    }
    ASSERT_TRUE(commands->close());
    u32 before_submit = 0;
    std::memcpy(&before_submit, bytes + 256, sizeof(before_submit));
    EXPECT_EQ(before_submit, first[0]);
    ASSERT_TRUE(backend.submit_command_list(commands.get()));
    const auto completion = backend.flush_completion();
    ASSERT_TRUE(completion);
    ASSERT_TRUE(completion->wait());
    ASSERT_TRUE(texture->readback(0, pixels.data(), sizeof(first)));
    const std::array<u32, 4> green{0xff00ff00, 0xff00ff00, 0xff00ff00, 0xff00ff00};
    EXPECT_EQ(pixels[0], green);
    EXPECT_EQ(pixels[1], green);
}

TEST_F(VulkanManagerTest, GuestClearWritesBoundImageOnlyAfterQueueSubmission) {
    run_guest_clear_test(false);
}

TEST_F(VulkanManagerTest, X64GuestClearWritesBoundImageOnlyAfterQueueSubmission) {
    run_guest_clear_test(true);
}

TEST_F(VulkanManagerTest, LinearMipChainKeepsHostBytesAndGpuWritesAtItsSubresourceLayout) {
    namespace l = vulkan_instance_layout;
    ASSERT_TRUE(create_device());
    // A linear R32_SFLOAT image with a mip chain (transfer + sampled): the
    // host's bytes at vkGetImageSubresourceLayout's offsets are the image.
    constexpr GuestAddr info = STRUCT_ADDR + 0x2100;
    const std::vector<u8> zero(0x80, 0);
    ASSERT_TRUE(memory_.write_bytes(info, zero.data(), zero.size()).is_ok());
    const auto put = [&](l::Offset at, u32 v) { ASSERT_TRUE(memory_.write_u32(info + at.x86, v).is_ok()); };
    put(l::ImageCreateInfo_sType, l::ImageCreateInfo_type);
    put(l::ImageCreateInfo_imageType, l::image_type_2d);
    put(l::ImageCreateInfo_format, l::vkformat_r32_sfloat);
    ASSERT_TRUE(memory_.write_u32(info + l::ImageCreateInfo_extent.x86 + l::Extent3D_width.x86, 16).is_ok());
    ASSERT_TRUE(memory_.write_u32(info + l::ImageCreateInfo_extent.x86 + l::Extent3D_height.x86, 8).is_ok());
    ASSERT_TRUE(memory_.write_u32(info + l::ImageCreateInfo_extent.x86 + l::Extent3D_depth.x86, 1).is_ok());
    put(l::ImageCreateInfo_mipLevels, 3);
    put(l::ImageCreateInfo_arrayLayers, 1);
    put(l::ImageCreateInfo_samples, l::sample_1);
    put(l::ImageCreateInfo_tiling, l::tiling_linear);
    put(l::ImageCreateInfo_usage, l::image_transfer_src | l::image_transfer_dst | l::image_sampled);
    set_args({static_cast<u32>(device_handle_), info, 0, OUT_ADDR});
    auto m = make_marshaler();
    mgr_.impl_vkCreateImage(m);
    ASSERT_EQ(return_value(), VK_SUCCESS);
    const u64 image = memory_.read_u64(OUT_ADDR).value();
    const u64 memory = allocate_memory(65536);
    ASSERT_TRUE(bind_image(image, memory, 0));
    const GuestAddr mapped = map_memory(memory, 0, 65536);
    ASSERT_NE(mapped, 0u);

    struct Level { u64 offset, row_pitch; u32 width, height; };
    std::array<Level, 3> levels{};
    constexpr GuestAddr subresource = STRUCT_ADDR + 0x2200, layout_out = STRUCT_ADDR + 0x2240;
    for (u32 mip = 0; mip < 3; ++mip) {
        ASSERT_TRUE(memory_.write_u32(subresource + l::ImageSubresource_aspectMask.x86, l::aspect_color).is_ok());
        ASSERT_TRUE(memory_.write_u32(subresource + l::ImageSubresource_mipLevel.x86, mip).is_ok());
        ASSERT_TRUE(memory_.write_u32(subresource + l::ImageSubresource_arrayLayer.x86, 0).is_ok());
        set_args({static_cast<u32>(device_handle_), static_cast<u32>(image), static_cast<u32>(image >> 32),
                  subresource, layout_out});
        auto q = make_marshaler();
        mgr_.impl_vkGetImageSubresourceLayout(q);
        levels[mip] = {memory_.read_u64(layout_out + l::SubresourceLayout_offset.x86).value(),
                       memory_.read_u64(layout_out + l::SubresourceLayout_rowPitch.x86).value(), 16u >> mip,
                       8u >> mip};
        ASSERT_GE(levels[mip].row_pitch, u64{levels[mip].width} * 4);
        if (mip) ASSERT_GE(levels[mip].offset, levels[mip - 1].offset + levels[mip - 1].row_pitch * levels[mip - 1].height);
    }
    const auto texel = [&](u32 mip, u32 x, u32 y) {
        return mapped + levels[mip].offset + y * levels[mip].row_pitch + x * 4u;
    };
    const auto pattern = [](u32 mip, u32 x, u32 y) { return static_cast<float>(mip * 1000 + y * 16 + x); };
    for (u32 mip = 0; mip < 3; ++mip) {
        for (u32 y = 0; y < levels[mip].height; ++y) {
            for (u32 x = 0; x < levels[mip].width; ++x) {
                const float v = pattern(mip, x, y);
                ASSERT_TRUE(memory_.write_bytes(texel(mip, x, y), reinterpret_cast<const Byte*>(&v), 4).is_ok());
            }
        }
    }

    // Clear mip 2 only, on the GPU.
    const u64 command = allocate_command_buffer(create_command_pool());
    ASSERT_NE(command, 0u);
    constexpr GuestAddr begin = STRUCT_ADDR + 0x2400, ranges = begin + 64, color = ranges + 64, barrier = begin + 512;
    ASSERT_TRUE(memory_.write_bytes(begin, zero.data(), zero.size()).is_ok());
    ASSERT_TRUE(memory_.write_u32(begin, l::CommandBufferBeginInfo_type).is_ok());
    set_args({static_cast<u32>(command), begin});
    auto b = make_marshaler();
    mgr_.impl_vkBeginCommandBuffer(b);
    ASSERT_EQ(return_value(), VK_SUCCESS);
    ASSERT_TRUE(memory_.write_bytes(barrier, zero.data(), zero.size()).is_ok());
    ASSERT_TRUE(memory_.write_u32(barrier, l::ImageMemoryBarrier_type).is_ok());
    ASSERT_TRUE(memory_.write_u32(barrier + l::ImageMemoryBarrier_oldLayout.x86, l::layout_undefined).is_ok());
    ASSERT_TRUE(memory_.write_u32(barrier + l::ImageMemoryBarrier_newLayout.x86, l::layout_general).is_ok());
    ASSERT_TRUE(memory_.write_u32(barrier + l::ImageMemoryBarrier_dstAccessMask.x86, l::access_transfer_write).is_ok());
    ASSERT_TRUE(memory_.write_u32(barrier + l::ImageMemoryBarrier_srcQueueFamilyIndex.x86, l::queue_ignored).is_ok());
    ASSERT_TRUE(memory_.write_u32(barrier + l::ImageMemoryBarrier_dstQueueFamilyIndex.x86, l::queue_ignored).is_ok());
    ASSERT_TRUE(memory_.write_u64(barrier + l::ImageMemoryBarrier_image.x86, image).is_ok());
    const auto barrier_range = barrier + l::ImageMemoryBarrier_subresourceRange.x86;
    ASSERT_TRUE(memory_.write_u32(barrier_range + l::ImageSubresourceRange_aspectMask.x86, l::aspect_color).is_ok());
    ASSERT_TRUE(memory_.write_u32(barrier_range + l::ImageSubresourceRange_baseMipLevel.x86, 2).is_ok());
    ASSERT_TRUE(memory_.write_u32(barrier_range + l::ImageSubresourceRange_levelCount.x86, 1).is_ok());
    ASSERT_TRUE(memory_.write_u32(barrier_range + l::ImageSubresourceRange_layerCount.x86, 1).is_ok());
    set_args({static_cast<u32>(command), l::stage_top, l::stage_transfer, 0, 0, 0, 0, 0, 1, barrier});
    mgr_.impl_vkCmdPipelineBarrier(b);
    const std::array<float, 4> seven{7.f, 7.f, 7.f, 7.f};
    ASSERT_TRUE(memory_.write_bytes(color, reinterpret_cast<const Byte*>(seven.data()), sizeof(seven)).is_ok());
    ASSERT_TRUE(memory_.write_bytes(ranges, zero.data(), 32).is_ok());
    ASSERT_TRUE(memory_.write_u32(ranges + l::ImageSubresourceRange_aspectMask.x86, l::aspect_color).is_ok());
    ASSERT_TRUE(memory_.write_u32(ranges + l::ImageSubresourceRange_baseMipLevel.x86, 2).is_ok());
    ASSERT_TRUE(memory_.write_u32(ranges + l::ImageSubresourceRange_levelCount.x86, 1).is_ok());
    ASSERT_TRUE(memory_.write_u32(ranges + l::ImageSubresourceRange_layerCount.x86, 1).is_ok());
    set_args({static_cast<u32>(command), static_cast<u32>(image), static_cast<u32>(image >> 32), l::layout_general,
              color, 1, ranges});
    mgr_.impl_vkCmdClearColorImage(b);
    set_args({static_cast<u32>(command)});
    mgr_.impl_vkEndCommandBuffer(b);
    ASSERT_EQ(return_value(), VK_SUCCESS);

    set_args({static_cast<u32>(device_handle_), 0, 0, OUT_ADDR});
    mgr_.impl_vkGetDeviceQueue(b);
    const u32 queue = read_u32(OUT_ADDR);
    constexpr GuestAddr submit = begin + 256, commands = submit + 128;
    ASSERT_TRUE(memory_.write_bytes(submit, zero.data(), 64).is_ok());
    ASSERT_TRUE(memory_.write_u32(commands, static_cast<u32>(command)).is_ok());
    ASSERT_TRUE(memory_.write_u32(submit, l::SubmitInfo_type).is_ok());
    ASSERT_TRUE(memory_.write_u32(submit + l::SubmitInfo_commandBufferCount.x86, 1).is_ok());
    ASSERT_TRUE(memory_.write_u32(submit + l::SubmitInfo_pCommandBuffers.x86, commands).is_ok());
    set_args({queue, 1, submit, 0, 0});
    mgr_.impl_vkQueueSubmit(b);
    ASSERT_EQ(return_value(), VK_SUCCESS);
    set_args({queue});
    mgr_.impl_vkQueueWaitIdle(b);
    ASSERT_EQ(return_value(), VK_SUCCESS);

    const auto read_float = [&](GuestAddr at) {
        float v = 0;
        const u32 bits = read_u32(at);
        std::memcpy(&v, &bits, 4);
        return v;
    };
    for (u32 mip = 0; mip < 3; ++mip) {
        for (u32 y = 0; y < levels[mip].height; ++y) {
            for (u32 x = 0; x < levels[mip].width; ++x) {
                EXPECT_EQ(read_float(texel(mip, x, y)), mip == 2 ? 7.f : pattern(mip, x, y))
                    << "mip " << mip << " (" << x << "," << y << ")";
            }
        }
    }
}

TEST_F(VulkanManagerTest, X64GuestClearWritesLinearR8AfterQueueSubmission) {
    run_guest_clear_test(true, vulkan_instance_layout::vkformat_r8_unorm);
}

TEST_F(VulkanManagerTest, BindImageMemoryRejectsRebinding) {
    ASSERT_TRUE(create_device());
    const u64 memory = allocate_memory(4096);
    const u64 image = create_image(64, 4, 44, true);
    ASSERT_TRUE(bind_image(image, memory, 0));
    EXPECT_FALSE(bind_image(image, memory, 0));
}

TEST_F(VulkanManagerTest, OptimalTilingImageBindsWithPrivateOrHostVisibleStorage) {
    ASSERT_TRUE(create_device());
    // Optimal images may be placed in the device-local type 0 heap or the
    // HOST_VISIBLE type 1 heap, as desktop drivers report; applications pick
    // a type from memoryTypeBits by property flags and rely on finding one.
    const u64 image = create_image(64, 64, 44, /*linear=*/false);
    ASSERT_NE(image, 0u);
    set_args({static_cast<u32>(device_handle_), static_cast<u32>(image), static_cast<u32>(image >> 32), STRUCT_ADDR});
    auto m = make_marshaler();
    mgr_.impl_vkGetImageMemoryRequirements(m);
    EXPECT_EQ(read_u32(STRUCT_ADDR + 16), 0x3u);
    const u64 size = memory_.read_u64(STRUCT_ADDR).value();
    const u64 alignment = memory_.read_u64(STRUCT_ADDR + 8).value();
    ASSERT_NE(size, 0u);
    ASSERT_NE(alignment, 0u);
    const u64 span = (size + alignment + 65535u) / 65536u * 65536u;
    EXPECT_TRUE(bind_image(image, allocate_memory(span), alignment));
    const u64 second = create_image(64, 64, 44, /*linear=*/false);
    ASSERT_NE(second, 0u);
    EXPECT_TRUE(bind_image(second, allocate_memory(span, 0, 0), 0));
}

TEST_F(VulkanManagerTest, ImageViewRequiresABoundImage) {
    ASSERT_TRUE(create_device());
    const u64 image = create_image(64, 64, 44, true);
    ASSERT_NE(image, 0u);

    // A view onto an image with no storage would reference nothing.
    EXPECT_EQ(create_image_view(image), 0u);

    const u64 memory = allocate_memory(65536);
    ASSERT_TRUE(bind_image(image, memory, 0));
    EXPECT_NE(create_image_view(image), 0u);
}

TEST_F(VulkanManagerTest, DestroyImageDropsItsViews) {
    ASSERT_TRUE(create_device());
    const u64 memory = allocate_memory(65536);
    const u64 image = create_image(64, 64, 44, true);
    ASSERT_TRUE(bind_image(image, memory, 0));
    ASSERT_NE(create_image_view(image), 0u);
    ASSERT_EQ(mgr_.image_view_count(), 1u);

    set_args({static_cast<u32>(device_handle_),
              static_cast<u32>(image & 0xFFFFFFFFu),
              static_cast<u32>(image >> 32), 0});
    auto m = make_marshaler();
    mgr_.impl_vkDestroyImage(m);
    EXPECT_EQ(mgr_.image_count(), 0u);
    EXPECT_EQ(mgr_.image_view_count(), 0u)
        << "views must not outlive the image they reference";
}

TEST_F(VulkanManagerTest, DestroyImageDropsOnlyItsOwnLiveViews) {
    ASSERT_TRUE(create_device());
    const auto destroy = [this](u64 handle, bool view) {
        set_args({static_cast<u32>(device_handle_), static_cast<u32>(handle), static_cast<u32>(handle >> 32), 0});
        auto m = make_marshaler();
        if (view) {
            mgr_.impl_vkDestroyImageView(m);
        } else {
            mgr_.impl_vkDestroyImage(m);
        }
    };
    const u64 first = create_image(64, 64, 44, true);
    const u64 second = create_image(64, 64, 44, true);
    ASSERT_TRUE(bind_image(first, allocate_memory(65536), 0));
    ASSERT_TRUE(bind_image(second, allocate_memory(65536), 0));
    const u64 gone = create_image_view(first);
    ASSERT_NE(gone, 0u);
    ASSERT_NE(create_image_view(first), 0u);
    ASSERT_NE(create_image_view(first), 0u);
    ASSERT_NE(create_image_view(second), 0u);
    ASSERT_EQ(mgr_.image_view_count(), 4u);
    destroy(gone, true);
    EXPECT_EQ(mgr_.image_view_count(), 3u);
    destroy(first, false);
    EXPECT_EQ(mgr_.image_count(), 1u);
    EXPECT_EQ(mgr_.image_view_count(), 1u) << "the other image keeps its view";
    destroy(second, false);
    EXPECT_EQ(mgr_.image_view_count(), 0u);
}

TEST_F(VulkanManagerTest, ImageViewUsageMayRestrictButCannotExtendImageUsage) {
    namespace layout = vulkan_instance_layout;
    ASSERT_TRUE(create_device());
    const auto image = create_image(64, 4, layout::format_bgra8, true, layout::image_transfer_dst);
    ASSERT_TRUE(bind_image(image, allocate_memory(4096), 0));
    EXPECT_EQ(create_image_view(image, layout::image_sampled), 0u);
    EXPECT_EQ(mgr_.image_view_count(), 0u);
    EXPECT_NE(create_image_view(image, layout::image_transfer_dst), 0u);
}

TEST_F(VulkanManagerTest, MutableImageViewRequiresACompatibleFormat) {
    namespace layout = vulkan_instance_layout;
    ASSERT_TRUE(create_device());
    const auto immutable = create_image(32, 32, layout::format_rgba8, false,
                                        layout::image_color_attachment);
    const auto mutable_image = create_image(32, 32, layout::format_rgba8, false,
        layout::image_color_attachment, layout::image_mutable_format);
    ASSERT_NE(immutable, 0u);
    ASSERT_NE(mutable_image, 0u);
    ASSERT_TRUE(bind_image(immutable, allocate_memory(65536, 0, 0), 0));
    ASSERT_TRUE(bind_image(mutable_image, allocate_memory(65536, 0, 0), 0));
    EXPECT_NE(create_image_view(immutable, 0, layout::format_rgba8), 0u);
    EXPECT_EQ(create_image_view(immutable, 0, layout::format_rgba8_srgb), 0u);
    EXPECT_NE(create_image_view(mutable_image, 0, layout::format_rgba8_srgb), 0u);
    EXPECT_NE(create_image_view(mutable_image, 0, layout::format_bgra8), 0u);
    EXPECT_EQ(create_image_view(mutable_image, 0, layout::format_r8), 0u);
}

TEST_F(VulkanManagerTest, CommandPoolRejectsUnknownDevice) {
    set_args({0xBADBAD, 0, 0, OUT_ADDR});
    auto m = make_marshaler();
    mgr_.impl_vkCreateCommandPool(m);
    EXPECT_NE(return_value(), VK_SUCCESS);
}

TEST_F(VulkanManagerTest, CreateRenderPassWritesHandle) {
    namespace layout = vulkan_instance_layout;
    ASSERT_TRUE(create_device());
    std::vector<u8> info(0x180, 0);
    (void)memory_.write_bytes(STRUCT_ADDR, info.data(), info.size());
    constexpr GuestAddr attachment = STRUCT_ADDR + 0x80;
    constexpr GuestAddr subpass = STRUCT_ADDR + 0xC0;
    constexpr GuestAddr reference = STRUCT_ADDR + 0x140;
    const auto write = [&](GuestAddr base, layout::Offset field, u32 value) {
        ASSERT_TRUE(memory_.write_u32(base + field(false), value).is_ok());
    };
    write(STRUCT_ADDR, layout::RenderPassCreateInfo_sType, layout::RenderPassCreateInfo_type);
    write(STRUCT_ADDR, layout::RenderPassCreateInfo_attachmentCount, 1);
    write(STRUCT_ADDR, layout::RenderPassCreateInfo_pAttachments, attachment);
    write(STRUCT_ADDR, layout::RenderPassCreateInfo_subpassCount, 1);
    write(STRUCT_ADDR, layout::RenderPassCreateInfo_pSubpasses, subpass);
    write(attachment, layout::AttachmentDescription_format, layout::format_bgra8);
    write(attachment, layout::AttachmentDescription_samples, layout::sample_1);
    write(attachment, layout::AttachmentDescription_loadOp, layout::attachment_clear);
    write(attachment, layout::AttachmentDescription_finalLayout, layout::layout_color_attachment);
    write(subpass, layout::SubpassDescription_colorAttachmentCount, 1);
    write(subpass, layout::SubpassDescription_pColorAttachments, reference);
    write(reference, layout::AttachmentReference_layout, layout::layout_color_attachment);
    set_args({static_cast<u32>(device_handle_), STRUCT_ADDR, 0, OUT_ADDR});
    auto m = make_marshaler();
    mgr_.impl_vkCreateRenderPass(m);
    EXPECT_EQ(return_value(), VK_SUCCESS);
    auto handle = memory_.read_u64(OUT_ADDR);
    ASSERT_TRUE(handle.is_ok());
    EXPECT_NE(handle.value(), 0u);
    EXPECT_EQ(mgr_.render_pass_count(), 1u);

    set_args({static_cast<u32>(device_handle_),
              static_cast<u32>(handle.value() & 0xFFFFFFFFu),
              static_cast<u32>(handle.value() >> 32), 0});
    auto destroy = make_marshaler();
    mgr_.impl_vkDestroyRenderPass(destroy);
    EXPECT_EQ(mgr_.render_pass_count(), 0u);
}

TEST_F(VulkanManagerTest, CreateRenderPassRejectsUnknownDevice) {
    std::vector<u8> info(32, 0);
    (void)memory_.write_bytes(STRUCT_ADDR, info.data(), info.size());
    set_args({0xBADBAD, STRUCT_ADDR, 0, OUT_ADDR});
    auto m = make_marshaler();
    mgr_.impl_vkCreateRenderPass(m);
    EXPECT_NE(return_value(), VK_SUCCESS);
    EXPECT_EQ(mgr_.render_pass_count(), 0u);
}

TEST_F(VulkanManagerTest, CreateShaderModuleRequiresSpirvAndPreservesOutputOnError) {
    namespace layout = vulkan_instance_layout;
    ASSERT_TRUE(create_device());
    // glslangValidator -V -g0 for an empty compute shader with local_size_x=1.
    constexpr u32 shader[] = {
        0x07230203, 0x00010000, 0x0008000b, 0x0000000a, 0x00000000, 0x00020011,
        0x00000001, 0x0006000b, 0x00000001, 0x4c534c47, 0x6474732e, 0x3035342e,
        0x00000000, 0x0003000e, 0x00000000, 0x00000001, 0x0005000f, 0x00000005,
        0x00000004, 0x6e69616d, 0x00000000, 0x00060010, 0x00000004, 0x00000011,
        0x00000001, 0x00000001, 0x00000001, 0x00040047, 0x00000009, 0x0000000b,
        0x00000019, 0x00020013, 0x00000002, 0x00030021, 0x00000003, 0x00000002,
        0x00040015, 0x00000006, 0x00000020, 0x00000000, 0x00040017, 0x00000007,
        0x00000006, 0x00000003, 0x0004002b, 0x00000006, 0x00000008, 0x00000001,
        0x0006002c, 0x00000007, 0x00000009, 0x00000008, 0x00000008, 0x00000008,
        0x00050036, 0x00000002, 0x00000004, 0x00000000, 0x00000003, 0x000200f8,
        0x00000005, 0x000100fd, 0x00010038,
    };
    constexpr auto code = STRUCT_ADDR + 0x100;
    std::vector<u8> info(32, 0);
    (void)memory_.write_bytes(STRUCT_ADDR, info.data(), info.size());
    (void)memory_.write_u32(STRUCT_ADDR + layout::ShaderModuleCreateInfo_sType(false), layout::ShaderModuleCreateInfo_type);
    (void)memory_.write_u32(STRUCT_ADDR + layout::ShaderModuleCreateInfo_pCode(false), code);
    (void)memory_.write_u32(STRUCT_ADDR + layout::ShaderModuleCreateInfo_codeSize(false), sizeof(shader));
    (void)memory_.write_bytes(code, reinterpret_cast<const Byte*>(shader), sizeof(shader));
    (void)memory_.write_u32(code + 5 * sizeof(u32), 0);
    (void)memory_.write_u64(OUT_ADDR, 0x1234);
    set_args({static_cast<u32>(device_handle_), STRUCT_ADDR, 0, OUT_ADDR});
    auto invalid = make_marshaler();
    mgr_.impl_vkCreateShaderModule(invalid);
    EXPECT_EQ(return_value(), layout::validation_failed);
    EXPECT_EQ(read_u32(OUT_ADDR), 0x1234u);
    EXPECT_EQ(mgr_.shader_module_count(), 0u);

    (void)memory_.write_u32(code + 5 * sizeof(u32), shader[5]);
    set_args({static_cast<u32>(device_handle_), STRUCT_ADDR, 0, OUT_ADDR});
    auto m = make_marshaler();
    mgr_.impl_vkCreateShaderModule(m);
    EXPECT_EQ(return_value(), VK_SUCCESS);
    auto handle = memory_.read_u64(OUT_ADDR);
    ASSERT_TRUE(handle.is_ok());
    EXPECT_NE(handle.value(), 0u);
    EXPECT_EQ(mgr_.shader_module_count(), 1u);

    if (::vitreo::graphics::MetalDevice::instance().available()) {
        constexpr auto layout_info = STRUCT_ADDR + 0x240;
        constexpr auto pipeline_infos = STRUCT_ADDR + 0x280;
        constexpr auto pipeline_stride = layout::ComputePipelineCreateInfo_size(false);
        constexpr auto pipeline_layout_out = OUT_ADDR + 0x10;
        constexpr auto pipelines_out = OUT_ADDR + 0x20;
        constexpr auto entry = STRUCT_ADDR + 0x380;
        constexpr auto missing_entry = entry + 0x10;
        const std::array<u8, layout::PipelineLayoutCreateInfo_pushConstantRangeCount(false) + sizeof(u32)> empty{};
        ASSERT_TRUE(memory_.write_bytes(layout_info, empty.data(), empty.size()).is_ok());
        ASSERT_TRUE(memory_.write_u32(layout_info, layout::PipelineLayoutCreateInfo_type).is_ok());
        set_args({static_cast<u32>(device_handle_), layout_info, 0, pipeline_layout_out});
        auto pipeline_layout_call = make_marshaler();
        mgr_.impl_vkCreatePipelineLayout(pipeline_layout_call);
        ASSERT_EQ(return_value(), VK_SUCCESS);
        const u64 pipeline_layout = memory_.read_u64(pipeline_layout_out).value();
        const std::array<u8, pipeline_stride * 2> blank{};
        ASSERT_TRUE(memory_.write_bytes(pipeline_infos, blank.data(), blank.size()).is_ok());
        ASSERT_TRUE(memory_.write_bytes(entry, reinterpret_cast<const Byte*>("main"), 5).is_ok());
        ASSERT_TRUE(memory_.write_bytes(missing_entry, reinterpret_cast<const Byte*>("missing"), 8).is_ok());
        for (u32 i = 0; i < 2; ++i) {
            const auto info_address = pipeline_infos + i * pipeline_stride;
            const auto stage = info_address + layout::ComputePipelineCreateInfo_stage(false);
            ASSERT_TRUE(memory_.write_u32(info_address, layout::ComputePipelineCreateInfo_type).is_ok());
            ASSERT_TRUE(memory_.write_u64(info_address + layout::ComputePipelineCreateInfo_layout(false), pipeline_layout).is_ok());
            ASSERT_TRUE(memory_.write_u32(stage, layout::PipelineShaderStageCreateInfo_type).is_ok());
            ASSERT_TRUE(memory_.write_u32(stage + layout::PipelineShaderStageCreateInfo_stage(false), layout::shader_stage_compute).is_ok());
            ASSERT_TRUE(memory_.write_u64(stage + layout::PipelineShaderStageCreateInfo_module(false), handle.value()).is_ok());
            ASSERT_TRUE(memory_.write_u32(stage + layout::PipelineShaderStageCreateInfo_pName(false), i ? entry : missing_entry).is_ok());
        }
        set_args({static_cast<u32>(device_handle_), 0, 0, 2, pipeline_infos, 0, pipelines_out});
        auto pipeline_call = make_marshaler();
        mgr_.impl_vkCreateComputePipelines(pipeline_call);
        EXPECT_EQ(return_value(), layout::unknown_error);
        EXPECT_EQ(memory_.read_u64(pipelines_out).value(), 0u);
        const u64 pipeline = memory_.read_u64(pipelines_out + sizeof(u64)).value();
        ASSERT_NE(pipeline, 0u);
        EXPECT_EQ(mgr_.pipeline_count(), 1u);
        const u32 command = static_cast<u32>(allocate_command_buffer(create_command_pool()));
        ASSERT_NE(command, 0u);
        constexpr auto begin_info = STRUCT_ADDR + 0x460;
        ASSERT_TRUE(memory_.write_u32(begin_info, layout::CommandBufferBeginInfo_type).is_ok());
        const auto start = [&] {
            set_args({command, begin_info});
            auto begin = make_marshaler();
            mgr_.impl_vkBeginCommandBuffer(begin);
            ASSERT_EQ(return_value(), VK_SUCCESS);
        };
        const auto finish = [&] {
            set_args({command});
            auto end = make_marshaler();
            mgr_.impl_vkEndCommandBuffer(end);
            return return_value();
        };
        start();
        set_args({command, layout::bind_compute, static_cast<u32>(pipeline),
                  static_cast<u32>(pipeline >> 32)});
        auto bind = make_marshaler();
        mgr_.impl_vkCmdBindPipeline(bind);
        set_args({command, 0, 2, 1});
        auto empty_dispatch = make_marshaler();
        mgr_.impl_vkCmdDispatch(empty_dispatch);
        set_args({command, 1, 2, 1});
        auto dispatch = make_marshaler();
        mgr_.impl_vkCmdDispatch(dispatch);
        EXPECT_EQ(finish(), VK_SUCCESS);
        start();
        set_args({command, 1, 1, 1});
        auto unbound_dispatch = make_marshaler();
        mgr_.impl_vkCmdDispatch(unbound_dispatch);
        EXPECT_EQ(finish(), layout::unknown_error);
        set_args({static_cast<u32>(device_handle_), static_cast<u32>(pipeline),
                  static_cast<u32>(pipeline >> 32), 0});
        auto destroy_pipeline = make_marshaler();
        mgr_.impl_vkDestroyPipeline(destroy_pipeline);
        EXPECT_EQ(mgr_.pipeline_count(), 0u);
    }

    set_args({static_cast<u32>(device_handle_),
              static_cast<u32>(handle.value() & 0xFFFFFFFFu),
              static_cast<u32>(handle.value() >> 32), 0});
    auto destroy = make_marshaler();
    mgr_.impl_vkDestroyShaderModule(destroy);
    EXPECT_EQ(mgr_.shader_module_count(), 0u);
}

TEST_F(VulkanManagerTest, CreatePipelineLayoutWritesHandleAndMalformedGraphicsPipelineIsRefused) {
    ASSERT_TRUE(create_device());
    std::vector<u8> info(32, 0);
    (void)memory_.write_bytes(STRUCT_ADDR, info.data(), info.size());
    (void)memory_.write_u32(STRUCT_ADDR, vulkan_instance_layout::PipelineLayoutCreateInfo_type);
    set_args({static_cast<u32>(device_handle_), STRUCT_ADDR, 0, OUT_ADDR});
    auto layout_m = make_marshaler();
    mgr_.impl_vkCreatePipelineLayout(layout_m);
    EXPECT_EQ(return_value(), VK_SUCCESS);
    EXPECT_EQ(mgr_.pipeline_layout_count(), 1u);

    // x86: device, cache.lo, cache.hi, count, infos, allocator, out
    set_args({static_cast<u32>(device_handle_), 0, 0, 1, STRUCT_ADDR, 0,
              OUT_ADDR});
    auto pipe_m = make_marshaler();
    mgr_.impl_vkCreateGraphicsPipelines(pipe_m);
    // The create info is a pipeline layout's: refused, outputs null.
    EXPECT_EQ(return_value(), vulkan_instance_layout::validation_failed);
    auto handle = memory_.read_u64(OUT_ADDR);
    ASSERT_TRUE(handle.is_ok());
    EXPECT_EQ(handle.value(), 0u);
    EXPECT_EQ(mgr_.pipeline_count(), 0u);
}

TEST_F(VulkanManagerTest, PushConstantsValidateComputeRangeAndRecording) {
    namespace l = vulkan_instance_layout;
    ASSERT_TRUE(create_device());
    const u32 command = static_cast<u32>(allocate_command_buffer(create_command_pool()));
    ASSERT_NE(command, 0u);
    constexpr auto info = STRUCT_ADDR + 0x400;
    constexpr auto range = info + 64;
    constexpr auto begin_info = range + 32;
    constexpr auto values = begin_info + 32;
    ASSERT_TRUE(memory_.write_u32(info, l::PipelineLayoutCreateInfo_type).is_ok());
    ASSERT_TRUE(memory_.write_u32(info + l::PipelineLayoutCreateInfo_pushConstantRangeCount(false), 1).is_ok());
    ASSERT_TRUE(memory_.write_u32(info + l::PipelineLayoutCreateInfo_pPushConstantRanges(false), range).is_ok());
    ASSERT_TRUE(memory_.write_u32(range + l::PushConstantRange_stageFlags(false), l::shader_stage_compute).is_ok());
    ASSERT_TRUE(memory_.write_u32(range + l::PushConstantRange_offset(false), 16).is_ok());
    ASSERT_TRUE(memory_.write_u32(range + l::PushConstantRange_size_member(false), 8).is_ok());
    set_args({static_cast<u32>(device_handle_), info, 0, OUT_ADDR});
    auto create = make_marshaler();
    mgr_.impl_vkCreatePipelineLayout(create);
    ASSERT_EQ(return_value(), VK_SUCCESS);
    const auto pipeline_layout = memory_.read_u64(OUT_ADDR).value();
    ASSERT_TRUE(memory_.write_u32(begin_info, l::CommandBufferBeginInfo_type).is_ok());
    ASSERT_TRUE(memory_.write_u64(values, 0x1020304050607080ull).is_ok());

    const auto record = [&](u32 offset, u32 size) {
        set_args({command, begin_info});
        auto begin = make_marshaler();
        mgr_.impl_vkBeginCommandBuffer(begin);
        EXPECT_EQ(return_value(), VK_SUCCESS);
        set_args({command, static_cast<u32>(pipeline_layout), static_cast<u32>(pipeline_layout >> 32),
                  l::shader_stage_compute, offset, size, values});
        auto push = make_marshaler();
        mgr_.impl_vkCmdPushConstants(push);
        set_args({command});
        auto end = make_marshaler();
        mgr_.impl_vkEndCommandBuffer(end);
        return return_value();
    };
    EXPECT_EQ(record(20, 4), VK_SUCCESS);
    EXPECT_EQ(record(20, 8), l::unknown_error);
    EXPECT_EQ(record(17, 4), l::unknown_error);
}

TEST_F(VulkanManagerTest, CreatePipelineCacheWritesHandle) {
    ASSERT_TRUE(create_device());
    std::vector<u8> info(32, 0);
    (void)memory_.write_bytes(STRUCT_ADDR, info.data(), info.size());
    set_args({static_cast<u32>(device_handle_), STRUCT_ADDR, 0, OUT_ADDR});
    auto m = make_marshaler();
    mgr_.impl_vkCreatePipelineCache(m);
    EXPECT_EQ(return_value(), VK_SUCCESS);
    auto handle = memory_.read_u64(OUT_ADDR);
    ASSERT_TRUE(handle.is_ok());
    EXPECT_NE(handle.value(), 0u);
    EXPECT_EQ(mgr_.pipeline_cache_count(), 1u);
}

// -----------------------------------------------------------------------------
// Memory, image, sampler, shader and buffer-view chains (audit: memory/images)
// -----------------------------------------------------------------------------

TEST_F(VulkanManagerTest, MemoryAllocationAndBindMemory2ChainsFollowTheSpecAcrossBothGuestAbis) {
    namespace l = vulkan_instance_layout;
    if (!::vitreo::graphics::MetalDevice::instance().available()) GTEST_SKIP() << "no Metal device";
    constexpr u32 memory_priority_info = 1000238001;  // VK_EXT_memory_priority, not exposed
    constexpr u32 bind_memory_status = 1000545002;    // VK_KHR_maintenance6, not exposed
    constexpr i32 invalid_external_handle = -1000072003;  // VK_ERROR_INVALID_EXTERNAL_HANDLE
    for (bool wide : {false, true}) {
        SCOPED_TRACE(wide ? "PE32+" : "PE32");
        cpu_.init_protected_mode();
        const std::vector<u8> blank(0x200, 0);
        ASSERT_TRUE(memory_.write_bytes(STRUCT_ADDR + 0x800, blank.data(), 0x80).is_ok());
        const u32 physical = physical_device();
        // A device with bufferDeviceAddress (VkPhysicalDeviceVulkan12Features).
        constexpr GuestAddr device_info = STRUCT_ADDR + 0x2000, v12 = STRUCT_ADDR + 0x2100;
        ASSERT_TRUE(memory_.write_bytes(device_info, blank.data(), 0x80).is_ok());
        ASSERT_TRUE(memory_.write_bytes(v12, blank.data(), l::PhysicalDeviceVulkan12Features_size.x86).is_ok());
        ASSERT_TRUE(memory_.write_u32(device_info, l::DeviceCreateInfo_type).is_ok());
        ASSERT_TRUE(memory_.write_u32(device_info + l::DeviceCreateInfo_pNext.x86, v12).is_ok());
        ASSERT_TRUE(memory_.write_u32(v12, l::Vulkan12Features_type).is_ok());
        ASSERT_TRUE(memory_.write_u32(v12 + l::PhysicalDeviceVulkan12Features_bufferDeviceAddress.x86, 1).is_ok());
        set_args({physical, device_info, 0, OUT_ADDR});
        {
            auto m = make_marshaler();
            mgr_.impl_vkCreateDevice(m);
        }
        ASSERT_EQ(return_value(), VK_SUCCESS);
        device_handle_ = read_u32(OUT_ADDR);
        const u32 device = static_cast<u32>(device_handle_);
        // Resources through the 32-bit fixture helpers.
        const u64 address_buffer = create_buffer(4096, l::buffer_device_address_usage);
        const u64 dedicated_buffer = create_buffer(4096, l::buffer_transfer_src);
        const u64 group_buffer = create_buffer(4096, l::buffer_transfer_src);
        const u64 plain = allocate_memory(4096);
        const u64 image = create_image(16, 16, l::vkformat_r8g8b8a8_unorm, false, l::image_sampled);
        ASSERT_TRUE(address_buffer && dedicated_buffer && group_buffer && plain && image);
        if (wide) cpu_.init_long_mode();
        const auto args = [&](std::vector<u32> x86, std::initializer_list<u64> x64) {
            if (!wide) {
                set_args(x86);
                return;
            }
            cpu_.set_sp(STACK_BASE + 0x400);
            const std::array<u64*, 4> registers{&cpu_.gpr.rcx, &cpu_.gpr.rdx, &cpu_.gpr.r8, &cpu_.gpr.r9};
            usize i = 0;
            for (const u64 v : x64) *registers[i++] = v;
        };
        auto m = make_marshaler();
        const auto node = [&](GuestAddr at, u32 type, GuestAddr tail) {
            ASSERT_TRUE(memory_.write_bytes(at, blank.data(), 0x40).is_ok());
            ASSERT_TRUE(memory_.write_u32(at, type).is_ok());
            ASSERT_TRUE(m.write_ptr(at + l::BaseOutStructure_pNext(wide), tail).is_ok());
        };
        constexpr GuestAddr info = STRUCT_ADDR + 0x2200, out = OUT_ADDR + 0x40;
        u64 allocated = 0;
        const auto alloc = [&](GuestAddr chain, u32 type = 1, u64 size = 4096) {
            EXPECT_TRUE(memory_.write_bytes(info, blank.data(), 0x40).is_ok());
            EXPECT_TRUE(memory_.write_u32(info + l::MemoryAllocateInfo_sType(wide), l::MemoryAllocateInfo_type).is_ok());
            EXPECT_TRUE(m.write_ptr(info + l::MemoryAllocateInfo_pNext(wide), chain).is_ok());
            EXPECT_TRUE(memory_.write_u64(info + l::MemoryAllocateInfo_allocationSize(wide), size).is_ok());
            EXPECT_TRUE(memory_.write_u32(info + l::MemoryAllocateInfo_memoryTypeIndex(wide), type).is_ok());
            args({device, static_cast<u32>(info), 0, static_cast<u32>(out)}, {device, info, 0, out});
            mgr_.impl_vkAllocateMemory(m);
            allocated = return_value() == VK_SUCCESS ? memory_.read_u64(out).value() : 0;
            return static_cast<i32>(return_value());
        };
        constexpr GuestAddr n0 = STRUCT_ADDR + 0x2300, n1 = n0 + 0x40, n2 = n0 + 0x80, n3 = n0 + 0xC0, n4 = n0 + 0x100;
        const auto flags_node = [&](GuestAddr at, GuestAddr tail, u32 flags, u32 mask) {
            node(at, l::MemoryAllocateFlagsInfo_type, tail);
            EXPECT_TRUE(memory_.write_u32(at + l::MemoryAllocateFlagsInfo_flags(wide), flags).is_ok());
            EXPECT_TRUE(memory_.write_u32(at + l::MemoryAllocateFlagsInfo_deviceMask(wide), mask).is_ok());
        };

        // Reproduce the rejected allocation from the bring-up trace, then
        // change only memoryTypeIndex to isolate the failing field.
        constexpr u64 traced_size = 3932160;
        constexpr u32 unadvertised_index = 19469;
        EXPECT_EQ(alloc(0, unadvertised_index, traced_size), l::validation_failed);
        ASSERT_EQ(alloc(0, 1, traced_size), VK_SUCCESS);

        // VkMemoryAllocateFlagsInfo (core 1.1/1.2).
        flags_node(n0, 0, l::memory_allocate_device_address, 0);
        ASSERT_EQ(alloc(n0), VK_SUCCESS);
        const u64 address_memory = allocated;
        flags_node(n0, 0, l::memory_allocate_device_mask, 1);
        EXPECT_EQ(alloc(n0), VK_SUCCESS) << "deviceMask 1 names the one physical device";
        flags_node(n0, 0, l::memory_allocate_device_mask, 2);
        EXPECT_EQ(alloc(n0), static_cast<i32>(l::validation_failed)) << "VUID-...-deviceMask-00675";
        flags_node(n0, 0, l::memory_allocate_device_mask, 0);
        EXPECT_EQ(alloc(n0), static_cast<i32>(l::validation_failed)) << "VUID-...-deviceMask-00676";
        flags_node(n0, 0, l::memory_allocate_device_address | l::memory_allocate_capture_replay, 0);
        EXPECT_EQ(alloc(n0), static_cast<i32>(l::validation_failed)) << "VUID-VkMemoryAllocateInfo-flags-03330";
        // Dedicated -> flags -> skipped priority -> opaque address 0 -> export 0.
        node(n0, l::DedicatedAllocateInfo_type, n1);
        ASSERT_TRUE(memory_.write_u64(n0 + l::MemoryDedicatedAllocateInfo_buffer(wide), dedicated_buffer).is_ok());
        flags_node(n1, n2, 0, 0);
        node(n2, memory_priority_info, n3);
        node(n3, l::MemoryOpaqueCaptureAddressAllocateInfo_type, n4);
        node(n4, l::ExportMemoryAllocateInfo_type, 0);
        EXPECT_EQ(alloc(n0), VK_SUCCESS);
        ASSERT_TRUE(memory_.write_u32(n4 + l::ExportMemoryAllocateInfo_handleTypes(wide), 1).is_ok());
        EXPECT_EQ(alloc(n0), invalid_external_handle) << "no exportable handle type";
        ASSERT_TRUE(memory_.write_u32(n4 + l::ExportMemoryAllocateInfo_handleTypes(wide), 0).is_ok());
        ASSERT_TRUE(memory_.write_u64(n3 + l::MemoryOpaqueCaptureAddressAllocateInfo_opaqueCaptureAddress(wide), 0x1000)
                        .is_ok());
        EXPECT_EQ(alloc(n0), static_cast<i32>(l::validation_failed)) << "VUID-...-opaqueCaptureAddress-03329";
        flags_node(n0, n1, 0, 0);
        flags_node(n1, 0, 0, 0);
        EXPECT_EQ(alloc(n0), static_cast<i32>(l::validation_failed)) << "sType-unique";

        // vkBindBufferMemory2.
        constexpr GuestAddr bind = STRUCT_ADDR + 0x2600;
        const auto bind_buffer2 = [&](u64 buffer, u64 memory, GuestAddr chain) {
            EXPECT_TRUE(memory_.write_bytes(bind, blank.data(), 0x40).is_ok());
            EXPECT_TRUE(memory_.write_u32(bind + l::BindBufferMemoryInfo_sType(wide), l::BindBufferMemoryInfo_type).is_ok());
            EXPECT_TRUE(m.write_ptr(bind + l::BindBufferMemoryInfo_pNext(wide), chain).is_ok());
            EXPECT_TRUE(memory_.write_u64(bind + l::BindBufferMemoryInfo_buffer(wide), buffer).is_ok());
            EXPECT_TRUE(memory_.write_u64(bind + l::BindBufferMemoryInfo_memory(wide), memory).is_ok());
            args({device, 1, static_cast<u32>(bind)}, {device, 1, bind});
            mgr_.impl_vkBindBufferMemory2(m);
            return return_value();
        };
        constexpr GuestAddr indices = STRUCT_ADDR + 0x2700;
        const auto buffer_group = [&](GuestAddr at, GuestAddr tail, u32 count, u32 index) {
            node(at, l::BindBufferMemoryDeviceGroupInfo_type, tail);
            EXPECT_TRUE(memory_.write_u32(at + l::BindBufferMemoryDeviceGroupInfo_deviceIndexCount(wide), count).is_ok());
            EXPECT_TRUE(m.write_ptr(at + l::BindBufferMemoryDeviceGroupInfo_pDeviceIndices(wide), indices).is_ok());
            EXPECT_TRUE(memory_.write_u32(indices, index).is_ok());
        };
        EXPECT_EQ(bind_buffer2(address_buffer, plain, 0), l::validation_failed)
            << "VUID-vkBindBufferMemory-bufferDeviceAddress-03339";
        buffer_group(n0, n1, 1, 1);
        node(n1, bind_memory_status, 0);
        EXPECT_EQ(bind_buffer2(group_buffer, plain, n0), l::validation_failed) << "device index 1 does not exist";
        buffer_group(n0, n1, 2, 0);
        EXPECT_EQ(bind_buffer2(group_buffer, plain, n0), l::validation_failed) << "deviceIndexCount is 0 or 1";
        buffer_group(n0, n1, 1, 0);
        EXPECT_EQ(bind_buffer2(address_buffer, address_memory, n0), VK_SUCCESS);
        buffer_group(n0, n1, 0, 7);
        EXPECT_EQ(bind_buffer2(group_buffer, plain, n0), VK_SUCCESS) << "count 0: pDeviceIndices is ignored";
        // The DEVICE_ADDRESS allocation's buffer has an address.
        constexpr GuestAddr address_info = STRUCT_ADDR + 0x2780;
        ASSERT_TRUE(memory_.write_bytes(address_info, blank.data(), 0x20).is_ok());
        ASSERT_TRUE(memory_.write_u32(address_info, l::BufferDeviceAddressInfo_type).is_ok());
        ASSERT_TRUE(memory_.write_u64(address_info + l::BufferDeviceAddressInfo_buffer(wide), address_buffer).is_ok());
        cpu_.gpr.rax = cpu_.gpr.rdx = 0;
        args({device, static_cast<u32>(address_info)}, {device, address_info});
        mgr_.impl_vkGetBufferDeviceAddress(m);
        EXPECT_TRUE(cpu_.gpr.rax != 0 || (!wide && cpu_.gpr.rdx != 0)) << "vkGetBufferDeviceAddress";

        // vkBindImageMemory2.
        ASSERT_EQ(alloc(0, 0, 1u << 20), VK_SUCCESS);
        const u64 image_memory = allocated;
        const auto bind_image2 = [&](u64 memory, GuestAddr chain) {
            EXPECT_TRUE(memory_.write_bytes(bind, blank.data(), 0x40).is_ok());
            EXPECT_TRUE(memory_.write_u32(bind + l::BindImageMemoryInfo_sType(wide), l::BindImageMemoryInfo_type).is_ok());
            EXPECT_TRUE(m.write_ptr(bind + l::BindImageMemoryInfo_pNext(wide), chain).is_ok());
            EXPECT_TRUE(memory_.write_u64(bind + l::BindImageMemoryInfo_image(wide), image).is_ok());
            EXPECT_TRUE(memory_.write_u64(bind + l::BindImageMemoryInfo_memory(wide), memory).is_ok());
            args({device, 1, static_cast<u32>(bind)}, {device, 1, bind});
            mgr_.impl_vkBindImageMemory2(m);
            return return_value();
        };
        const auto image_group = [&](GuestAddr tail, u32 count, u32 regions) {
            node(n0, l::BindImageMemoryDeviceGroupInfo_type, tail);
            EXPECT_TRUE(memory_.write_u32(n0 + l::BindImageMemoryDeviceGroupInfo_deviceIndexCount(wide), count).is_ok());
            EXPECT_TRUE(m.write_ptr(n0 + l::BindImageMemoryDeviceGroupInfo_pDeviceIndices(wide), indices).is_ok());
            EXPECT_TRUE(memory_.write_u32(indices, 0).is_ok());
            EXPECT_TRUE(memory_.write_u32(
                n0 + l::BindImageMemoryDeviceGroupInfo_splitInstanceBindRegionCount(wide), regions).is_ok());
            EXPECT_TRUE(m.write_ptr(n0 + l::BindImageMemoryDeviceGroupInfo_pSplitInstanceBindRegions(wide), indices).is_ok());
        };
        image_group(0, 0, 1);
        EXPECT_EQ(bind_image2(image_memory, n0), l::validation_failed) << "VUID-VkBindImageMemoryInfo-pNext-01627";
        node(n0, l::BindImagePlaneMemoryInfo_type, 0);
        EXPECT_EQ(bind_image2(image_memory, n0), l::validation_failed) << "VUID-VkBindImageMemoryInfo-pNext-01618";
        node(n0, l::BindImageMemorySwapchainInfoKHR_type, 0);
        ASSERT_TRUE(memory_.write_u64(n0 + l::BindImageMemorySwapchainInfoKHR_swapchain(wide), 0x7777).is_ok());
        EXPECT_EQ(bind_image2(0, n0), l::validation_failed) << "not a swapchain";
        image_group(n1, 1, 0);
        node(n1, bind_memory_status, 0);
        EXPECT_EQ(bind_image2(image_memory, n0), VK_SUCCESS);
    }
}

TEST_F(VulkanManagerTest, ImageViewSamplerShaderAndBufferViewChainsSkipUnexposedStructuresAcrossBothGuestAbis) {
    namespace l = vulkan_instance_layout;
    if (!::vitreo::graphics::MetalDevice::instance().available()) GTEST_SKIP() << "no Metal device";
    constexpr u32 dedicated_image_nv = 1000026000;        // VK_NV_dedicated_allocation, not exposed
    constexpr u32 compression_control = 1000338001;       // VK_EXT_image_compression_control
    constexpr u32 view_min_lod = 1000391001;              // VK_EXT_image_view_min_lod
    constexpr u32 custom_border_color = 1000287000;       // VK_EXT_custom_border_color
    constexpr u32 validation_cache_info = 1000160001;     // VK_EXT_validation_cache
    constexpr u32 buffer_usage2 = 1000470006;             // VK_KHR_maintenance5
    for (bool wide : {false, true}) {
        SCOPED_TRACE(wide ? "PE32+" : "PE32");
        cpu_.init_protected_mode();
        const std::vector<u8> blank(0x200, 0);
        ASSERT_TRUE(memory_.write_bytes(STRUCT_ADDR + 0x800, blank.data(), 0x80).is_ok());
        ASSERT_TRUE(create_device());
        const u32 device = static_cast<u32>(device_handle_);
        const u64 image_memory = allocate_memory(8u << 20, 0, 0);
        const u64 host_memory = allocate_memory(4096);
        const u64 texel_buffer = create_buffer(4096, l::buffer_uniform_texel_usage);
        ASSERT_TRUE(image_memory && host_memory && texel_buffer && bind_buffer(texel_buffer, host_memory, 0));
        if (wide) cpu_.init_long_mode();
        const auto args = [&](std::vector<u32> x86, std::initializer_list<u64> x64) {
            if (!wide) {
                set_args(x86);
                return;
            }
            cpu_.set_sp(STACK_BASE + 0x400);
            const std::array<u64*, 4> registers{&cpu_.gpr.rcx, &cpu_.gpr.rdx, &cpu_.gpr.r8, &cpu_.gpr.r9};
            usize i = 0;
            for (const u64 v : x64) *registers[i++] = v;
        };
        auto m = make_marshaler();
        const auto node = [&](GuestAddr at, u32 type, GuestAddr tail) {
            ASSERT_TRUE(memory_.write_bytes(at, blank.data(), 0x40).is_ok());
            ASSERT_TRUE(memory_.write_u32(at, type).is_ok());
            ASSERT_TRUE(m.write_ptr(at + l::BaseOutStructure_pNext(wide), tail).is_ok());
        };
        constexpr GuestAddr info = STRUCT_ADDR + 0x3000, out = OUT_ADDR + 0x40;
        constexpr GuestAddr n0 = STRUCT_ADDR + 0x3100, n1 = n0 + 0x40, n2 = n0 + 0x80;
        u64 created = 0;
        const auto create_image = [&](u32 format, u32 usage, GuestAddr chain) {
            EXPECT_TRUE(memory_.write_bytes(info, blank.data(), 0x80).is_ok());
            const auto put = [&](l::Offset at, u32 v) { EXPECT_TRUE(memory_.write_u32(info + at(wide), v).is_ok()); };
            put(l::ImageCreateInfo_sType, l::ImageCreateInfo_type);
            EXPECT_TRUE(m.write_ptr(info + l::ImageCreateInfo_pNext(wide), chain).is_ok());
            put(l::ImageCreateInfo_imageType, l::image_type_2d);
            put(l::ImageCreateInfo_format, format);
            const GuestAddr extent = info + l::ImageCreateInfo_extent(wide);
            EXPECT_TRUE(memory_.write_u32(extent + l::Extent3D_width(wide), 16).is_ok());
            EXPECT_TRUE(memory_.write_u32(extent + l::Extent3D_height(wide), 16).is_ok());
            EXPECT_TRUE(memory_.write_u32(extent + l::Extent3D_depth(wide), 1).is_ok());
            put(l::ImageCreateInfo_mipLevels, 1);
            put(l::ImageCreateInfo_arrayLayers, 1);
            put(l::ImageCreateInfo_samples, l::sample_1);
            put(l::ImageCreateInfo_tiling, l::tiling_optimal);
            put(l::ImageCreateInfo_usage, usage);
            args({device, static_cast<u32>(info), 0, static_cast<u32>(out)}, {device, info, 0, out});
            mgr_.impl_vkCreateImage(m);
            created = return_value() == VK_SUCCESS ? memory_.read_u64(out).value() : 0;
            return return_value();
        };
        const auto stencil_node = [&](GuestAddr at, GuestAddr tail, u32 stencil_usage) {
            node(at, l::ImageStencilUsageCreateInfo_type, tail);
            EXPECT_TRUE(memory_.write_u32(at + l::ImageStencilUsageCreateInfo_stencilUsage(wide), stencil_usage).is_ok());
        };

        // vkCreateImage: skipped NV / compression nodes, a NULL swapchain.
        node(n0, dedicated_image_nv, n1);
        node(n1, compression_control, n2);
        node(n2, l::ImageSwapchainCreateInfoKHR_type, 0);
        EXPECT_EQ(create_image(l::vkformat_r8g8b8a8_unorm, l::image_sampled, n0), VK_SUCCESS);
        ASSERT_TRUE(memory_.write_u64(n2 + l::ImageSwapchainCreateInfoKHR_swapchain(wide), 0x7777).is_ok());
        EXPECT_EQ(create_image(l::vkformat_r8g8b8a8_unorm, l::image_sampled, n0), l::validation_failed)
            << "VkImageSwapchainCreateInfoKHR names no swapchain";
        // VkImageStencilUsageCreateInfo: allowed (ignored) without stencil.
        stencil_node(n0, 0, l::image_sampled);
        EXPECT_EQ(create_image(l::vkformat_r8g8b8a8_unorm, l::image_sampled, n0), VK_SUCCESS);
        // VUID-VkImageCreateInfo-format-02795: both or neither attach.
        stencil_node(n0, 0, l::image_sampled);
        EXPECT_EQ(create_image(l::vkformat_d32_sfloat_s8_uint, l::image_depth_attachment | l::image_sampled, n0),
                  l::validation_failed);
        // Separate stencil usage: DS | TRANSFER_SRC, depth DS | SAMPLED.
        stencil_node(n0, 0, l::image_depth_attachment | l::image_transfer_src);
        ASSERT_EQ(create_image(l::vkformat_d32_sfloat_s8_uint, l::image_depth_attachment | l::image_sampled, n0),
                  VK_SUCCESS);
        const u64 depth_stencil = created;
        if (wide) cpu_.init_protected_mode();  // the fixture helper lays out an x86 frame
        ASSERT_TRUE(bind_image(depth_stencil, image_memory, 0));
        if (wide) cpu_.init_long_mode();

        // vkCreateImageView.
        constexpr GuestAddr view_info = STRUCT_ADDR + 0x3200;
        const auto view = [&](u64 image, u32 format, u32 aspect, GuestAddr chain) {
            EXPECT_TRUE(memory_.write_bytes(view_info, blank.data(), 0x80).is_ok());
            EXPECT_TRUE(memory_.write_u32(view_info + l::ImageViewCreateInfo_sType(wide), l::ImageViewCreateInfo_type).is_ok());
            EXPECT_TRUE(m.write_ptr(view_info + l::ImageViewCreateInfo_pNext(wide), chain).is_ok());
            EXPECT_TRUE(memory_.write_u64(view_info + l::ImageViewCreateInfo_image(wide), image).is_ok());
            EXPECT_TRUE(memory_.write_u32(view_info + l::ImageViewCreateInfo_viewType(wide), l::image_view_type_2d).is_ok());
            EXPECT_TRUE(memory_.write_u32(view_info + l::ImageViewCreateInfo_format(wide), format).is_ok());
            const GuestAddr range = view_info + l::ImageViewCreateInfo_subresourceRange(wide);
            EXPECT_TRUE(memory_.write_u32(range + l::ImageSubresourceRange_aspectMask(wide), aspect).is_ok());
            EXPECT_TRUE(memory_.write_u32(range + l::ImageSubresourceRange_levelCount(wide), 1).is_ok());
            EXPECT_TRUE(memory_.write_u32(range + l::ImageSubresourceRange_layerCount(wide), 1).is_ok());
            args({device, static_cast<u32>(view_info), 0, static_cast<u32>(out)}, {device, view_info, 0, out});
            mgr_.impl_vkCreateImageView(m);
            return return_value();
        };
        const auto usage_node = [&](GuestAddr at, GuestAddr tail, u32 usage) {
            node(at, l::ImageViewUsageCreateInfo_type, tail);
            EXPECT_TRUE(memory_.write_u32(at + l::ImageViewUsageCreateInfo_usage(wide), usage).is_ok());
        };
        constexpr u32 ds_format = l::vkformat_d32_sfloat_s8_uint;
        usage_node(n0, 0, l::image_sampled);
        EXPECT_EQ(view(depth_stencil, ds_format, l::aspect_depth, n0), VK_SUCCESS) << "depth: usage";
        EXPECT_EQ(view(depth_stencil, ds_format, l::aspect_stencil, n0), l::validation_failed)
            << "stencil-only view: implicit usage is stencilUsage, which lacks SAMPLED";
        usage_node(n0, n1, l::image_depth_attachment);
        node(n1, view_min_lod, 0);
        EXPECT_EQ(view(depth_stencil, ds_format, l::aspect_stencil, n0), VK_SUCCESS) << "min-LOD node skipped";
        EXPECT_EQ(view(depth_stencil, ds_format, l::aspect_depth | l::aspect_stencil, n0), VK_SUCCESS);
        usage_node(n0, 0, l::image_sampled);
        EXPECT_EQ(view(depth_stencil, ds_format, l::aspect_depth | l::aspect_stencil, n0), l::validation_failed)
            << "both aspects: the intersection of usage and stencilUsage";
        node(n0, l::SamplerYcbcrConversionInfo_type, 0);
        EXPECT_EQ(view(depth_stencil, ds_format, l::aspect_depth, n0), l::validation_failed)
            << "samplerYcbcrConversion is FALSE";

        // vkCreateSampler (all-zero state is a valid nearest/repeat sampler).
        constexpr GuestAddr sampler_info = STRUCT_ADDR + 0x3300;
        const auto sampler = [&](GuestAddr chain) {
            EXPECT_TRUE(memory_.write_bytes(sampler_info, blank.data(), 0x60).is_ok());
            EXPECT_TRUE(memory_.write_u32(sampler_info + l::SamplerCreateInfo_sType(wide), l::SamplerCreateInfo_type).is_ok());
            EXPECT_TRUE(m.write_ptr(sampler_info + l::SamplerCreateInfo_pNext(wide), chain).is_ok());
            args({device, static_cast<u32>(sampler_info), 0, static_cast<u32>(out)}, {device, sampler_info, 0, out});
            mgr_.impl_vkCreateSampler(m);
            return return_value();
        };
        node(n0, custom_border_color, 0);
        EXPECT_EQ(sampler(n0), VK_SUCCESS);
        node(n0, l::SamplerYcbcrConversionInfo_type, 0);
        EXPECT_EQ(sampler(n0), l::validation_failed);

        // vkCreateShaderModule: a VK_EXT_validation_cache node is skipped.
        constexpr GuestAddr module_info = STRUCT_ADDR + 0x3400, code = STRUCT_ADDR + 0x3480;
        const u32 words[] = {l::spirv_magic, 0x00010000u, 0, 1, 0,
                             (2u << l::spirv_word_count_shift) | l::spirv_op_capability, l::spirv_capability_shader};
        ASSERT_TRUE(memory_.write_bytes(code, reinterpret_cast<const Byte*>(words), sizeof(words)).is_ok());
        node(n0, validation_cache_info, 0);
        ASSERT_TRUE(memory_.write_bytes(module_info, blank.data(), 0x40).is_ok());
        ASSERT_TRUE(memory_.write_u32(module_info + l::ShaderModuleCreateInfo_sType(wide), l::ShaderModuleCreateInfo_type).is_ok());
        ASSERT_TRUE(m.write_ptr(module_info + l::ShaderModuleCreateInfo_pNext(wide), n0).is_ok());
        ASSERT_TRUE(m.write_ptr(module_info + l::ShaderModuleCreateInfo_codeSize(wide), sizeof(words)).is_ok());
        ASSERT_TRUE(m.write_ptr(module_info + l::ShaderModuleCreateInfo_pCode(wide), code).is_ok());
        args({device, static_cast<u32>(module_info), 0, static_cast<u32>(out)}, {device, module_info, 0, out});
        mgr_.impl_vkCreateShaderModule(m);
        EXPECT_EQ(return_value(), VK_SUCCESS);

        // vkCreateBufferView: a VK_KHR_maintenance5 usage2 node is skipped.
        constexpr GuestAddr buffer_view_info = STRUCT_ADDR + 0x3500;
        node(n0, buffer_usage2, 0);
        ASSERT_TRUE(memory_.write_bytes(buffer_view_info, blank.data(), 0x40).is_ok());
        ASSERT_TRUE(memory_.write_u32(buffer_view_info + l::BufferViewCreateInfo_sType(wide), l::BufferViewCreateInfo_type).is_ok());
        ASSERT_TRUE(m.write_ptr(buffer_view_info + l::BufferViewCreateInfo_pNext(wide), n0).is_ok());
        ASSERT_TRUE(memory_.write_u64(buffer_view_info + l::BufferViewCreateInfo_buffer(wide), texel_buffer).is_ok());
        ASSERT_TRUE(memory_.write_u32(buffer_view_info + l::BufferViewCreateInfo_format(wide), l::vkformat_r32_sfloat).is_ok());
        ASSERT_TRUE(memory_.write_u64(buffer_view_info + l::BufferViewCreateInfo_range(wide), 256).is_ok());
        args({device, static_cast<u32>(buffer_view_info), 0, static_cast<u32>(out)}, {device, buffer_view_info, 0, out});
        mgr_.impl_vkCreateBufferView(m);
        EXPECT_EQ(return_value(), VK_SUCCESS);
    }
}

TEST_F(VulkanManagerTest, FormatCapabilitiesAgreeWithImageCreationAndViews) {
    namespace l = vulkan_instance_layout;
    if (!::vitreo::graphics::MetalDevice::instance().available()) GTEST_SKIP() << "no Metal device";
    ASSERT_TRUE(create_device());
    const u32 physical = physical_device();
    const u32 dev = static_cast<u32>(device_handle_);
    auto m = make_marshaler();
    const auto call = [&](std::vector<u32> args, auto method) {
        set_args(std::move(args));
        (mgr_.*method)(m);
        return return_value();
    };
    constexpr u32 etc2_rgb8 = 147;        // VK_FORMAT_ETC2_R8G8B8_UNORM_BLOCK
    constexpr u32 b8g8r8a8_uint = 48;     // VK_FORMAT_B8G8R8A8_UINT
    constexpr u32 r16_sint = 75;          // VK_FORMAT_R16_SINT
    constexpr u32 x8_d24 = 125;           // VK_FORMAT_X8_D24_UNORM_PACK32

    // Memory types: the host-visible type is HOST_CACHED and coherent, and only
    // type 0 is DEVICE_LOCAL.
    constexpr GuestAddr props = STRUCT_ADDR + 0x2000;
    set_args({physical, props});
    mgr_.impl_vkGetPhysicalDeviceMemoryProperties(m);
    const GuestAddr types = props + l::PhysicalDeviceMemoryProperties_memoryTypes.x86;
    const u32 host = read_u32(types + 8), device_local = read_u32(types);
    EXPECT_EQ(host, l::memory_host_visible | l::memory_host_coherent | l::memory_host_cached);
    EXPECT_EQ(device_local, l::memory_device_local);

    // Format features: integer colour formats blit (Required Format Support
    // tables), depth-only formats are blit destinations, stencil formats not.
    const auto optimal = [&](u32 format) {
        set_args({physical, format, props});
        mgr_.impl_vkGetPhysicalDeviceFormatProperties(m);
        return read_u32(props + l::FormatProperties_optimalTilingFeatures.x86);
    };
    const u32 blit = l::ff_blit_src | l::ff_blit_dst;
    for (const u32 format : {l::vkformat_r8_uint, r16_sint, l::vkformat_r32_uint, l::vkformat_r32_sint,
                             b8g8r8a8_uint, l::vkformat_d16_unorm, x8_d24, l::vkformat_d32_sfloat}) {
        EXPECT_EQ(optimal(format) & blit, blit) << "format " << format;
    }
    EXPECT_EQ(optimal(l::vkformat_d24_unorm_s8_uint) & blit, l::ff_blit_src);
    EXPECT_EQ(optimal(l::vkformat_bc1_rgb_unorm_block) & blit, l::ff_blit_src);

    // vkGetPhysicalDeviceImageFormatProperties and vkCreateImage agree.
    const auto query = [&](u32 format, u32 type, u32 usage, u32 flags, u32 tiling = l::tiling_optimal) {
        return call({physical, format, type, tiling, usage, flags, props},
                    &VulkanManager::impl_vkGetPhysicalDeviceImageFormatProperties);
    };
    constexpr GuestAddr info = STRUCT_ADDR + 0x2100, list = STRUCT_ADDR + 0x2200, formats = STRUCT_ADDR + 0x2240;
    const auto create = [&](u32 format, u32 type, u32 w, u32 h, u32 d, u32 mips, u32 usage, u32 flags,
                            std::vector<u32> listed = {}, u32 tiling = l::tiling_optimal) -> std::pair<u32, u64> {
        const std::vector<u8> zero(0x80, 0);
        (void)memory_.write_bytes(info, zero.data(), zero.size());
        const auto put = [&](l::Offset at, u32 v) { (void)memory_.write_u32(info + at.x86, v); };
        put(l::ImageCreateInfo_sType, l::ImageCreateInfo_type);
        if (!listed.empty()) {
            (void)memory_.write_bytes(list, zero.data(), 0x20);
            (void)memory_.write_u32(list, l::ImageFormatListCreateInfo_type);
            (void)memory_.write_u32(list + l::ImageFormatListCreateInfo_viewFormatCount.x86, static_cast<u32>(listed.size()));
            (void)memory_.write_u32(list + l::ImageFormatListCreateInfo_pViewFormats.x86, formats);
            for (usize i = 0; i < listed.size(); ++i) (void)memory_.write_u32(formats + 4 * i, listed[i]);
            put(l::ImageCreateInfo_pNext, list);
        }
        put(l::ImageCreateInfo_flags, flags);
        put(l::ImageCreateInfo_imageType, type);
        put(l::ImageCreateInfo_format, format);
        (void)memory_.write_u32(info + l::ImageCreateInfo_extent.x86 + l::Extent3D_width.x86, w);
        (void)memory_.write_u32(info + l::ImageCreateInfo_extent.x86 + l::Extent3D_height.x86, h);
        (void)memory_.write_u32(info + l::ImageCreateInfo_extent.x86 + l::Extent3D_depth.x86, d);
        put(l::ImageCreateInfo_mipLevels, mips);
        put(l::ImageCreateInfo_arrayLayers, 1);
        put(l::ImageCreateInfo_samples, l::sample_1);
        put(l::ImageCreateInfo_tiling, tiling);
        put(l::ImageCreateInfo_usage, usage);
        const u32 result = call({dev, info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateImage);
        return {result, result == VK_SUCCESS ? memory_.read_u64(OUT_ADDR).value() : 0};
    };
    const u64 device_memory = allocate_memory(16u << 20, 0, 0);
    ASSERT_NE(device_memory, 0u);
    const u32 sampled = l::image_sampled | l::image_transfer_dst;
    // Linear 3D images (an application's sampled/storage volume) are
    // supported by both, as desktop drivers support them.
    constexpr u32 float_volume = l::vkformat_r16g16b16a16_sfloat;
    constexpr u32 volume_usage = l::image_sampled | l::image_storage | l::image_transfer_src | l::image_transfer_dst;
    constexpr u32 slice_compatible = l::image_2d_array_compatible;
    EXPECT_EQ(query(float_volume, l::image_type_3d, volume_usage, slice_compatible, l::tiling_linear), VK_SUCCESS);
    const auto linear_volume = create(float_volume, l::image_type_3d, 64, 64, 16, 1, volume_usage, slice_compatible,
                                      {}, l::tiling_linear);
    ASSERT_EQ(linear_volume.first, VK_SUCCESS);
    EXPECT_TRUE(bind_image(linear_volume.second, allocate_memory(1u << 20), 0));
    EXPECT_EQ(query(float_volume, l::image_type_3d, volume_usage, slice_compatible), VK_SUCCESS);
    EXPECT_EQ(create(float_volume, l::image_type_3d, 64, 64, 16, 1, volume_usage, slice_compatible).first, VK_SUCCESS);

    // Compressed volumes: BC only (Metal holds no ETC2/ASTC 3D texture).
    EXPECT_EQ(query(etc2_rgb8, l::image_type_3d, sampled, 0), static_cast<u32>(VK_ERROR_FORMAT_NOT_SUPPORTED));
    EXPECT_EQ(create(etc2_rgb8, l::image_type_3d, 8, 8, 8, 1, sampled, 0).first,
              static_cast<u32>(VK_ERROR_FORMAT_NOT_SUPPORTED));
    ASSERT_EQ(query(l::vkformat_bc1_rgb_unorm_block, l::image_type_3d, sampled, 0), VK_SUCCESS);
    const auto volume = create(l::vkformat_bc1_rgb_unorm_block, l::image_type_3d, 8, 8, 8, 1, sampled, 0);
    ASSERT_EQ(volume.first, VK_SUCCESS);
    EXPECT_TRUE(bind_image(volume.second, device_memory, 0)) << "a promised BC1 volume is placed";
    // MUTABLE_FORMAT on an emulated-storage format: refused by both.
    EXPECT_EQ(query(b8g8r8a8_uint, l::image_type_2d, sampled, l::image_mutable_format),
              static_cast<u32>(VK_ERROR_FORMAT_NOT_SUPPORTED));
    EXPECT_EQ(create(b8g8r8a8_uint, l::image_type_2d, 8, 8, 1, 1, sampled, l::image_mutable_format).first,
              static_cast<u32>(VK_ERROR_FORMAT_NOT_SUPPORTED));
    EXPECT_EQ(query(l::vkformat_b8g8r8a8_unorm, l::image_type_2d, sampled, l::image_mutable_format), VK_SUCCESS);
    // ...and a format list naming one on a native image.
    EXPECT_EQ(create(l::vkformat_b8g8r8a8_unorm, l::image_type_2d, 8, 8, 1, 1, sampled, l::image_mutable_format,
                     {b8g8r8a8_uint}).first,
              static_cast<u32>(VK_ERROR_FORMAT_NOT_SUPPORTED));
    EXPECT_EQ(create(l::vkformat_b8g8r8a8_unorm, l::image_type_2d, 8, 8, 1, 1, sampled, l::image_mutable_format,
                     {l::vkformat_b8g8r8a8_srgb}).first, VK_SUCCESS);
    // VUID-VkImageCreateInfo-pNext-06722: a BLOCK_TEXEL_VIEW_COMPATIBLE BC1
    // image may list an uncompressed format of the block's 8 bytes.
    const u32 block_texel = l::image_block_texel_view | l::image_mutable_format;
    EXPECT_EQ(create(l::vkformat_bc1_rgb_unorm_block, l::image_type_2d, 16, 16, 1, 1, sampled, block_texel,
                     {l::vkformat_bc1_rgb_srgb_block, l::vkformat_r32g32_uint}).first, VK_SUCCESS);
    EXPECT_NE(create(l::vkformat_bc1_rgb_unorm_block, l::image_type_2d, 16, 16, 1, 1, sampled, block_texel,
                     {l::vkformat_r32_uint}).first, VK_SUCCESS) << "4 bytes is not the 8-byte block";

    // A 2D view of a 2D_ARRAY_COMPATIBLE volume: no usage restriction at view
    // creation (inherits SAMPLED | COLOR_ATTACHMENT), one level (04970).
    const auto lut = create(l::vkformat_r8g8b8a8_unorm, l::image_type_3d, 16, 16, 16, 2,
                            l::image_sampled | l::image_color_attachment, l::image_2d_array_compatible);
    ASSERT_EQ(lut.first, VK_SUCCESS);
    ASSERT_TRUE(bind_image(lut.second, device_memory, 1u << 20));
    const auto slice_view = [&](u32 type, u32 levels, u32 layer, u32 layers) {
        constexpr GuestAddr view_info = STRUCT_ADDR + 0x2300;
        const std::vector<u8> zero(0x80, 0);
        (void)memory_.write_bytes(view_info, zero.data(), zero.size());
        (void)memory_.write_u32(view_info + l::ImageViewCreateInfo_sType.x86, l::ImageViewCreateInfo_type);
        (void)memory_.write_u64(view_info + l::ImageViewCreateInfo_image.x86, lut.second);
        (void)memory_.write_u32(view_info + l::ImageViewCreateInfo_viewType.x86, type);
        (void)memory_.write_u32(view_info + l::ImageViewCreateInfo_format.x86, l::vkformat_r8g8b8a8_unorm);
        const GuestAddr range = view_info + l::ImageViewCreateInfo_subresourceRange.x86;
        (void)memory_.write_u32(range + l::ImageSubresourceRange_aspectMask.x86, l::aspect_color);
        (void)memory_.write_u32(range + l::ImageSubresourceRange_levelCount.x86, levels);
        (void)memory_.write_u32(range + l::ImageSubresourceRange_baseArrayLayer.x86, layer);
        (void)memory_.write_u32(range + l::ImageSubresourceRange_layerCount.x86, layers);
        return call({dev, view_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateImageView);
    };
    EXPECT_EQ(slice_view(l::image_view_type_2d, 1, 5, 1), VK_SUCCESS);
    EXPECT_EQ(slice_view(l::image_view_type_2d_array, 1, 0, 16), VK_SUCCESS);
    EXPECT_EQ(slice_view(l::image_view_type_2d, l::remaining_mips, 5, 1), l::validation_failed)
        << "VUID-VkImageViewCreateInfo-image-04970";
    EXPECT_EQ(slice_view(l::image_view_type_3d, l::remaining_mips, 0, 1), VK_SUCCESS);
}

TEST_F(VulkanManagerTest, BlitImageReadsCompressedSourcesAndBlitsIntegerAndDepthImages) {
    namespace l = vulkan_instance_layout;
    if (!::vitreo::graphics::MetalDevice::instance().available()) GTEST_SKIP() << "no Metal device";
    ASSERT_TRUE(create_device());
    auto m = make_marshaler();
    const auto call = [&](std::vector<u32> args, auto method) {
        set_args(std::move(args));
        (mgr_.*method)(m);
        return return_value();
    };
    const auto lo = [](u64 h) { return static_cast<u32>(h); };
    const auto hi = [](u64 h) { return static_cast<u32>(h >> 32); };
    const u32 dev = static_cast<u32>(device_handle_);
    std::vector<u8> zero(0x400, 0);
    const auto put32 = [&](GuestAddr at, u32 v) { (void)memory_.write_u32(at, v); };
    const u64 device_memory = allocate_memory(1ull << 20, 0, 0);
    ASSERT_NE(device_memory, 0u);
    u64 cursor = 0;
    const auto image = [&](u32 format, u32 w, u32 h) -> u64 {
        (void)memory_.write_bytes(STRUCT_ADDR, zero.data(), 0x80);
        put32(STRUCT_ADDR + l::ImageCreateInfo_sType.x86, l::ImageCreateInfo_type);
        put32(STRUCT_ADDR + l::ImageCreateInfo_imageType.x86, l::image_type_2d);
        put32(STRUCT_ADDR + l::ImageCreateInfo_format.x86, format);
        put32(STRUCT_ADDR + l::ImageCreateInfo_extent.x86 + l::Extent3D_width.x86, w);
        put32(STRUCT_ADDR + l::ImageCreateInfo_extent.x86 + l::Extent3D_height.x86, h);
        put32(STRUCT_ADDR + l::ImageCreateInfo_extent.x86 + l::Extent3D_depth.x86, 1);
        put32(STRUCT_ADDR + l::ImageCreateInfo_mipLevels.x86, 1);
        put32(STRUCT_ADDR + l::ImageCreateInfo_arrayLayers.x86, 1);
        put32(STRUCT_ADDR + l::ImageCreateInfo_samples.x86, l::sample_1);
        put32(STRUCT_ADDR + l::ImageCreateInfo_tiling.x86, l::tiling_optimal);
        put32(STRUCT_ADDR + l::ImageCreateInfo_usage.x86, l::image_transfer_src | l::image_transfer_dst);
        if (call({dev, STRUCT_ADDR, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateImage) != VK_SUCCESS) return 0;
        const u64 handle = memory_.read_u64(OUT_ADDR).value();
        (void)call({dev, lo(handle), hi(handle), OUT_ADDR + 0x40}, &VulkanManager::impl_vkGetImageMemoryRequirements);
        const u64 bytes = memory_.read_u64(OUT_ADDR + 0x40).value();
        const u64 align = memory_.read_u64(OUT_ADDR + 0x48).value();
        cursor = (cursor + align - 1) / align * align;
        if (!bind_image(handle, device_memory, cursor)) return 0;
        cursor += bytes;
        return handle;
    };
    const u64 bc1 = image(l::vkformat_bc1_rgb_unorm_block, 4, 4);
    const u64 rgba = image(l::vkformat_r8g8b8a8_unorm, 4, 4);
    const u64 uint_small = image(l::vkformat_r32_uint, 2, 2);
    const u64 uint_big = image(l::vkformat_r32_uint, 4, 4);
    const u64 depth_small = image(l::vkformat_d32_sfloat, 2, 2);
    const u64 depth_big = image(l::vkformat_d32_sfloat, 4, 4);
    ASSERT_TRUE(bc1 && rgba && uint_small && uint_big && depth_small && depth_big);
    const u64 host = allocate_memory(8192);
    const GuestAddr mapped = map_memory(host, 0, 8192);
    const u64 staging = create_buffer(8192, l::buffer_transfer_src | l::buffer_transfer_dst);
    ASSERT_TRUE(mapped && staging && bind_buffer(staging, host, 0));
    // One BC1 block: colour0 == colour1 == pure red (RGB565 0xF800), every
    // index 0, so all 16 texels decode to (255, 0, 0) and BC1 RGB alpha is 1.
    put32(mapped + 0, 0xF800F800u);
    put32(mapped + 4, 0);
    for (u32 i = 0; i < 4; ++i) put32(mapped + 64 + i * 4, 100 + i);          // R32_UINT 2x2
    const float depths[4] = {0.125f, 0.25f, 0.5f, 0.75f};
    for (u32 i = 0; i < 4; ++i) {
        u32 bits;
        std::memcpy(&bits, &depths[i], 4);
        put32(mapped + 128 + i * 4, bits);                                     // D32 2x2
    }
    constexpr GuestAddr region = STRUCT_ADDR + 0x200;
    const auto copy_region = [&](u64 offset, u32 aspect, u32 w, u32 h) {
        (void)memory_.write_bytes(region, zero.data(), l::BufferImageCopy_size.x86);
        (void)memory_.write_u64(region + l::BufferImageCopy_bufferOffset.x86, offset);
        put32(region + l::BufferImageCopy_imageSubresource.x86 + l::ImageSubresourceLayers_aspectMask.x86, aspect);
        put32(region + l::BufferImageCopy_imageSubresource.x86 + l::ImageSubresourceLayers_layerCount.x86, 1);
        put32(region + l::BufferImageCopy_imageExtent.x86 + l::Extent3D_width.x86, w);
        put32(region + l::BufferImageCopy_imageExtent.x86 + l::Extent3D_height.x86, h);
        put32(region + l::BufferImageCopy_imageExtent.x86 + l::Extent3D_depth.x86, 1);
    };
    constexpr GuestAddr blit = STRUCT_ADDR + 0x300;
    const auto blit_region = [&](u32 aspect, std::array<i32, 2> s, std::array<i32, 2> d) {
        (void)memory_.write_bytes(blit, zero.data(), l::ImageBlit_size.x86);
        for (const u32 sub : {l::ImageBlit_srcSubresource.x86, l::ImageBlit_dstSubresource.x86}) {
            put32(blit + sub + l::ImageSubresourceLayers_aspectMask.x86, aspect);
            put32(blit + sub + l::ImageSubresourceLayers_layerCount.x86, 1);
        }
        const auto offsets = [&](u32 at, std::array<i32, 2> v) {
            put32(blit + at + 12, v[0]); put32(blit + at + 16, v[1]); put32(blit + at + 20, 1);
        };
        offsets(l::ImageBlit_srcOffsets.x86, s);
        offsets(l::ImageBlit_dstOffsets.x86, d);
    };
    const u32 command = static_cast<u32>(allocate_command_buffer(create_command_pool()));
    constexpr GuestAddr begin_info = STRUCT_ADDR + 0x100;
    (void)memory_.write_bytes(begin_info, zero.data(), 0x20);
    put32(begin_info, l::CommandBufferBeginInfo_type);
    ASSERT_EQ(call({command, begin_info}, &VulkanManager::impl_vkBeginCommandBuffer), VK_SUCCESS);
    const auto upload = [&](u64 img, u64 offset, u32 aspect, u32 w, u32 h) {
        copy_region(offset, aspect, w, h);
        (void)call({command, lo(staging), hi(staging), lo(img), hi(img), l::layout_transfer_dst, 1, region},
                   &VulkanManager::impl_vkCmdCopyBufferToImage);
    };
    const auto download = [&](u64 img, u64 offset, u32 aspect, u32 w, u32 h) {
        copy_region(offset, aspect, w, h);
        full_barrier(command);
        (void)call({command, lo(img), hi(img), l::layout_transfer_src, lo(staging), hi(staging), 1, region},
                   &VulkanManager::impl_vkCmdCopyImageToBuffer);
    };
    const auto do_blit = [&](u64 src, u64 dst, u32 aspect, std::array<i32, 2> s, std::array<i32, 2> d) {
        blit_region(aspect, s, d);
        full_barrier(command);
        (void)call({command, lo(src), hi(src), l::layout_transfer_src, lo(dst), hi(dst), l::layout_transfer_dst, 1,
                    blit, l::filter_nearest}, &VulkanManager::impl_vkCmdBlitImage);
    };
    upload(bc1, 0, l::aspect_color, 4, 4);
    upload(uint_small, 64, l::aspect_color, 2, 2);
    upload(depth_small, 128, l::aspect_depth, 2, 2);
    do_blit(bc1, rgba, l::aspect_color, {4, 4}, {4, 4});
    do_blit(uint_small, uint_big, l::aspect_color, {2, 2}, {4, 4});
    do_blit(depth_small, depth_big, l::aspect_depth, {2, 2}, {4, 4});
    download(rgba, 1024, l::aspect_color, 4, 4);
    download(uint_big, 2048, l::aspect_color, 4, 4);
    download(depth_big, 3072, l::aspect_depth, 4, 4);
    ASSERT_EQ(call({command}, &VulkanManager::impl_vkEndCommandBuffer), VK_SUCCESS) << "every command recorded";
    ASSERT_EQ(call({dev, 0, 0, OUT_ADDR}, &VulkanManager::impl_vkGetDeviceQueue), VK_SUCCESS);
    const u32 queue = read_u32(OUT_ADDR);
    constexpr GuestAddr commands = STRUCT_ADDR + 0x3C0, submit = STRUCT_ADDR + 0x3E0;
    put32(commands, command);
    (void)memory_.write_bytes(submit, zero.data(), 0x40);
    put32(submit, l::SubmitInfo_type);
    put32(submit + l::SubmitInfo_commandBufferCount.x86, 1);
    put32(submit + l::SubmitInfo_pCommandBuffers.x86, commands);
    ASSERT_EQ(call({queue, 1, submit, 0, 0}, &VulkanManager::impl_vkQueueSubmit), VK_SUCCESS);
    ASSERT_EQ(call({queue}, &VulkanManager::impl_vkQueueWaitIdle), VK_SUCCESS);
    for (u32 i = 0; i < 16; ++i) EXPECT_EQ(read_u32(mapped + 1024 + i * 4), 0xFF0000FFu) << "BC1 texel " << i;
    for (u32 y = 0; y < 4; ++y) {
        for (u32 x = 0; x < 4; ++x) {
            const u32 at = y * 4 + x, from = (y / 2) * 2 + x / 2;
            EXPECT_EQ(read_u32(mapped + 2048 + at * 4), 100 + from) << "uint " << x << "," << y;
            u32 bits = read_u32(mapped + 3072 + at * 4);
            float depth;
            std::memcpy(&depth, &bits, 4);
            EXPECT_EQ(depth, depths[from]) << "depth " << x << "," << y;
        }
    }
}

TEST_F(VulkanManagerTest, DescriptorLayoutPoolAndAllocationChainsFollowTheSpecAcrossBothGuestAbis) {
    // Vulkan 1.2: UPDATE_AFTER_BIND layout and pool flags are core and need no
    // feature; VkDescriptorSetVariableDescriptorCountAllocateInfo and
    // ...LayoutSupport are core; structures of unexposed extensions are
    // skipped (spec "Valid Usage for Structure Pointer Chains"); bits of
    // unexposed extensions are invalid usage.
    namespace l = vulkan_instance_layout;
    constexpr u32 mutable_type_info = 1000351002;  // VkMutableDescriptorTypeCreateInfoEXT, not exposed
    constexpr u32 inline_pool_info = 1000138003;   // VkDescriptorPoolInlineUniformBlockCreateInfo, not exposed
    for (bool wide : {false, true}) {
        SCOPED_TRACE(wide ? "PE32+" : "PE32");
        cpu_.init_protected_mode();
        ASSERT_TRUE(create_device());
        const u64 dev = device_handle_;
        if (wide) cpu_.init_long_mode();
        auto m = make_marshaler();
        const auto call = [&](std::vector<u64> values, auto method) {
            if (!wide) {
                std::vector<u32> x86;
                for (const u64 v : values) x86.push_back(static_cast<u32>(v));
                set_args(x86);
            } else {
                cpu_.set_sp(STACK_BASE + 0x400);
                const std::array<u64*, 4> registers{&cpu_.gpr.rcx, &cpu_.gpr.rdx, &cpu_.gpr.r8, &cpu_.gpr.r9};
                for (usize i = 0; i < values.size(); ++i) {
                    if (i < 4) *registers[i] = values[i];
                    else (void)memory_.write_u64(STACK_BASE + 0x400 + 0x28 + (i - 4) * 8, values[i]);
                }
            }
            (mgr_.*method)(m);
            return return_value();
        };
        const std::vector<u8> zero(0x400, 0);
        ASSERT_TRUE(memory_.write_bytes(STRUCT_ADDR, zero.data(), zero.size()).is_ok());
        const auto put32 = [&](GuestAddr at, u32 v) { ASSERT_TRUE(memory_.write_u32(at, v).is_ok()); };
        const auto ptr = [&](GuestAddr at, GuestAddr v) { ASSERT_TRUE(m.write_ptr(at, v).is_ok()); };
        constexpr GuestAddr info = STRUCT_ADDR, binding = STRUCT_ADDR + 0x40, chain = STRUCT_ADDR + 0x80;
        constexpr GuestAddr flags_info = STRUCT_ADDR + 0xC0, flag_list = STRUCT_ADDR + 0x100;
        put32(info + l::DescriptorSetLayoutCreateInfo_sType(wide), l::DescriptorSetLayoutCreateInfo_type);
        put32(info + l::DescriptorSetLayoutCreateInfo_bindingCount(wide), 1);
        ptr(info + l::DescriptorSetLayoutCreateInfo_pBindings(wide), binding);
        put32(binding + l::DescriptorSetLayoutBinding_descriptorType(wide), l::descriptor_uniform_buffer);
        put32(binding + l::DescriptorSetLayoutBinding_descriptorCount(wide), 1);
        put32(binding + l::DescriptorSetLayoutBinding_stageFlags(wide), l::shader_stage_compute);
        put32(chain + l::BaseOutStructure_sType(wide), mutable_type_info);
        put32(flags_info + l::DescriptorSetLayoutBindingFlagsCreateInfo_sType(wide),
              l::DescriptorSetLayoutBindingFlagsCreateInfo_type);
        put32(flags_info + l::DescriptorSetLayoutBindingFlagsCreateInfo_bindingCount(wide), 1);
        ptr(flags_info + l::DescriptorSetLayoutBindingFlagsCreateInfo_pBindingFlags(wide), flag_list);
        ptr(chain + l::BaseOutStructure_pNext(wide), flags_info);
        const auto create_layout = [&](u32 flags, GuestAddr next) {
            put32(info + l::DescriptorSetLayoutCreateInfo_flags(wide), flags);
            ptr(info + l::DescriptorSetLayoutCreateInfo_pNext(wide), next);
            (void)memory_.write_u64(OUT_ADDR, 0);
            const u32 status = call({dev, info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateDescriptorSetLayout);
            return std::pair<u32, u64>{status, memory_.read_u64(OUT_ADDR).value()};
        };
        const auto [plain_status, plain_layout] = create_layout(0, 0);
        ASSERT_EQ(plain_status, VK_SUCCESS);
        const auto [uab_status, uab_layout] = create_layout(l::layout_update_after_bind_pool, chain);
        ASSERT_EQ(uab_status, VK_SUCCESS) << "UPDATE_AFTER_BIND_POOL is core 1.2; the EXT structure is skipped";
        EXPECT_EQ(create_layout(l::layout_push_descriptor, 0).first, l::validation_failed)
            << "VK_KHR_push_descriptor is not exposed";
        EXPECT_EQ(create_layout(l::layout_host_only_pool, 0).first, l::validation_failed)
            << "VK_EXT_mutable_descriptor_type is not exposed";
        put32(flag_list, 1);  // VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT needs a feature not reported
        EXPECT_EQ(create_layout(l::layout_update_after_bind_pool, chain).first, l::validation_failed);
        put32(flag_list, 0);

        // vkGetDescriptorSetLayoutSupport fills the core 1.2 output structure.
        constexpr GuestAddr support = STRUCT_ADDR + 0x140, variable = STRUCT_ADDR + 0x180;
        put32(support + l::DescriptorSetLayoutSupport_sType(wide), l::DescriptorSetLayoutSupport_type);
        ptr(support + l::DescriptorSetLayoutSupport_pNext(wide), variable);
        put32(variable + l::DescriptorSetVariableDescriptorCountLayoutSupport_sType(wide),
              l::DescriptorSetVariableDescriptorCountLayoutSupport_type);
        ptr(variable + l::DescriptorSetVariableDescriptorCountLayoutSupport_pNext(wide), 0);
        put32(variable + l::DescriptorSetVariableDescriptorCountLayoutSupport_maxVariableDescriptorCount(wide),
              0xDEADBEEF);
        put32(support + l::DescriptorSetLayoutSupport_supported(wide), 0xDEADBEEF);
        (void)call({dev, info, support}, &VulkanManager::impl_vkGetDescriptorSetLayoutSupport);
        EXPECT_EQ(read_u32(support + l::DescriptorSetLayoutSupport_supported(wide)), 1u);
        EXPECT_EQ(read_u32(variable + l::DescriptorSetVariableDescriptorCountLayoutSupport_maxVariableDescriptorCount(wide)),
                  0u) << "no binding has VARIABLE_DESCRIPTOR_COUNT";

        // Pools: UPDATE_AFTER_BIND is accepted, extension structures skipped.
        constexpr GuestAddr pool_info = STRUCT_ADDR + 0x200, sizes = STRUCT_ADDR + 0x240,
                            pool_chain = STRUCT_ADDR + 0x260;
        put32(pool_info + l::DescriptorPoolCreateInfo_sType(wide), l::DescriptorPoolCreateInfo_type);
        put32(pool_info + l::DescriptorPoolCreateInfo_maxSets(wide), 4);
        put32(pool_info + l::DescriptorPoolCreateInfo_poolSizeCount(wide), 1);
        ptr(pool_info + l::DescriptorPoolCreateInfo_pPoolSizes(wide), sizes);
        put32(sizes + l::DescriptorPoolSize_type(wide), l::descriptor_uniform_buffer);
        put32(sizes + l::DescriptorPoolSize_descriptorCount(wide), 4);
        put32(pool_chain + l::BaseOutStructure_sType(wide), inline_pool_info);
        ptr(pool_chain + l::BaseOutStructure_pNext(wide), 0);
        const auto create_pool = [&](u32 flags, GuestAddr next) {
            put32(pool_info + l::DescriptorPoolCreateInfo_flags(wide), flags);
            ptr(pool_info + l::DescriptorPoolCreateInfo_pNext(wide), next);
            const u32 status = call({dev, pool_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateDescriptorPool);
            return std::pair<u32, u64>{status, memory_.read_u64(OUT_ADDR).value()};
        };
        const auto [pool_status, plain_pool] = create_pool(l::descriptor_pool_free_set, 0);
        ASSERT_EQ(pool_status, VK_SUCCESS);
        const auto [uab_pool_status, uab_pool] =
            create_pool(l::descriptor_pool_free_set | l::descriptor_pool_update_after_bind, pool_chain);
        ASSERT_EQ(uab_pool_status, VK_SUCCESS);
        EXPECT_EQ(create_pool(l::descriptor_pool_host_only, 0).first, l::validation_failed);

        // Allocation: the variable-count structure is read, its counts
        // ignored for layouts without a variable-count binding (03045 checked).
        constexpr GuestAddr alloc = STRUCT_ADDR + 0x300, layouts = STRUCT_ADDR + 0x340,
                            variable_alloc = STRUCT_ADDR + 0x360, counts = STRUCT_ADDR + 0x3A0;
        put32(alloc + l::DescriptorSetAllocateInfo_sType(wide), l::DescriptorSetAllocateInfo_type);
        put32(alloc + l::DescriptorSetAllocateInfo_descriptorSetCount(wide), 1);
        ptr(alloc + l::DescriptorSetAllocateInfo_pSetLayouts(wide), layouts);
        put32(variable_alloc + l::DescriptorSetVariableDescriptorCountAllocateInfo_sType(wide),
              l::DescriptorSetVariableDescriptorCountAllocateInfo_type);
        ptr(variable_alloc + l::DescriptorSetVariableDescriptorCountAllocateInfo_pNext(wide), 0);
        ptr(variable_alloc + l::DescriptorSetVariableDescriptorCountAllocateInfo_pDescriptorCounts(wide), counts);
        put32(counts, 7);
        const auto allocate = [&](u64 pool, u64 layout, GuestAddr next, u32 variable_sets) {
            (void)memory_.write_u64(alloc + l::DescriptorSetAllocateInfo_descriptorPool(wide), pool);
            ptr(alloc + l::DescriptorSetAllocateInfo_pNext(wide), next);
            (void)memory_.write_u64(layouts, layout);
            put32(variable_alloc + l::DescriptorSetVariableDescriptorCountAllocateInfo_descriptorSetCount(wide),
                  variable_sets);
            return call({dev, alloc, OUT_ADDR + 0x40}, &VulkanManager::impl_vkAllocateDescriptorSets);
        };
        EXPECT_EQ(allocate(plain_pool, plain_layout, variable_alloc, 1), VK_SUCCESS);
        EXPECT_EQ(allocate(plain_pool, plain_layout, variable_alloc, 0), VK_SUCCESS);
        EXPECT_EQ(allocate(plain_pool, plain_layout, variable_alloc, 2), l::validation_failed)
            << "VUID-VkDescriptorSetVariableDescriptorCountAllocateInfo-descriptorSetCount-03045";
        EXPECT_EQ(allocate(plain_pool, uab_layout, 0, 0), l::validation_failed)
            << "VUID-VkDescriptorSetAllocateInfo-pSetLayouts-03044";
        EXPECT_EQ(allocate(uab_pool, uab_layout, 0, 0), VK_SUCCESS);
        EXPECT_EQ(allocate(uab_pool, plain_layout, variable_alloc, 1), VK_SUCCESS);
    }
}

TEST_F(VulkanManagerTest, LimitsReportEightSetsTwoHundredFiftySixPushBytesAndTheDeviceRanges) {
    namespace l = vulkan_instance_layout;
    const u32 physical = physical_device();
    constexpr GuestAddr props = STRUCT_ADDR;
    const std::vector<u8> zero(0x400, 0);
    ASSERT_TRUE(memory_.write_bytes(props, zero.data(), zero.size()).is_ok());
    set_args({physical, props});
    {
        auto m = make_marshaler();
        mgr_.impl_vkGetPhysicalDeviceProperties(m);
    }
    const GuestAddr limits = props + l::PhysicalDeviceProperties_limits(false);
    EXPECT_EQ(read_u32(limits + l::PhysicalDeviceLimits_maxBoundDescriptorSets(false)), 8u);
    EXPECT_EQ(read_u32(limits + l::PhysicalDeviceLimits_maxPushConstantsSize(false)), 256u);
    auto& device = ::vitreo::graphics::MetalDevice::instance();
    if (device.available()) {
        EXPECT_EQ(read_u32(limits + l::PhysicalDeviceLimits_maxStorageBufferRange(false)),
                  static_cast<u32>(std::min<u64>(device.max_buffer_length(), 0xFFFFFFFFull)));
        EXPECT_EQ(read_u32(limits + l::PhysicalDeviceLimits_maxComputeSharedMemorySize(false)),
                  device.max_threadgroup_memory_length());
    }
    EXPECT_GE(read_u32(limits + l::PhysicalDeviceLimits_maxStorageBufferRange(false)), 1u << 27);
    EXPECT_GE(read_u32(limits + l::PhysicalDeviceLimits_maxComputeSharedMemorySize(false)), 16384u);
}

TEST_F(VulkanManagerTest, EightSetsArrayedDynamicOffsetsWidePushConstantsAndPartialUpdatesReachTheShader) {
    // maxBoundDescriptorSets 8 (set 7 read), maxPushConstantsSize 256 (byte
    // 252 read), a dynamic binding of descriptorCount 2 followed by another
    // (spec: dynamic offsets in binding order, each array element its own),
    // and vkUpdateDescriptorSets: an invalid write is invalid usage only for
    // itself, a VkWriteDescriptorSet chain of an unexposed extension is
    // skipped, and a copy of unwritten descriptors copies them unwritten.
    namespace l = vulkan_instance_layout;
    if (!::vitreo::graphics::MetalDevice::instance().available()) GTEST_SKIP() << "no Metal device";
    ASSERT_TRUE(create_device());
    ::vitreo::graphics::glsl_compiler_init();
    ::vitreo::graphics::GlslCompileOptions gopts{};
    gopts.vulkan_semantics = true;
    std::vector<u32> spirv;
    ASSERT_TRUE(::vitreo::graphics::compile_glsl_to_spirv(R"(
#version 450
layout(local_size_x = 1) in;
layout(std140, set = 7, binding = 0) uniform Params { uint value; } params;
layout(std430, set = 0, binding = 0) buffer Pair { uint words[]; } pair[2];
layout(std430, set = 0, binding = 1) buffer After { uint words[]; } after;
layout(push_constant) uniform Push { layout(offset = 252) uint tail; } push;
void main() {
    pair[0].words[0] = params.value;
    pair[1].words[0] = push.tail;
    after.words[0] = 0xABCDu;
}
)", ::vitreo::graphics::ShaderStage::Compute, gopts, spirv));
    const u32 dev = static_cast<u32>(device_handle_);
    auto m = make_marshaler();
    const auto call = [&](std::vector<u32> args, auto method) {
        set_args(std::move(args));
        (mgr_.*method)(m);
        return return_value();
    };
    const auto lo = [](u64 h) { return static_cast<u32>(h); };
    const auto hi = [](u64 h) { return static_cast<u32>(h >> 32); };
    const std::vector<u8> zero(0x1000, 0);
    ASSERT_TRUE(memory_.write_bytes(STRUCT_ADDR, zero.data(), zero.size()).is_ok());
    const auto put32 = [&](GuestAddr at, u32 v) { ASSERT_TRUE(memory_.write_u32(at, v).is_ok()); };
    const auto put64 = [&](GuestAddr at, u64 v) { ASSERT_TRUE(memory_.write_u64(at, v).is_ok()); };
    // Shader module.
    constexpr GuestAddr code = STRUCT_ADDR + 0x2000;
    ASSERT_TRUE(memory_.write_bytes(code, reinterpret_cast<const Byte*>(spirv.data()), spirv.size() * 4).is_ok());
    put32(STRUCT_ADDR + l::ShaderModuleCreateInfo_sType.x86, l::ShaderModuleCreateInfo_type);
    put32(STRUCT_ADDR + l::ShaderModuleCreateInfo_codeSize.x86, static_cast<u32>(spirv.size() * 4));
    put32(STRUCT_ADDR + l::ShaderModuleCreateInfo_pCode.x86, code);
    ASSERT_EQ(call({dev, STRUCT_ADDR, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateShaderModule), VK_SUCCESS);
    const u64 module = memory_.read_u64(OUT_ADDR).value();
    // Set layouts: set 0 = {0: dynamic SSBO x2, 1: dynamic SSBO}, set 7 = {0: UBO}, sets 1..6 empty.
    const auto make_layout = [&](std::vector<std::array<u32, 3>> bindings) {
        constexpr GuestAddr info = STRUCT_ADDR + 0x100, list = STRUCT_ADDR + 0x140;
        ASSERT_TRUE(memory_.write_bytes(info, zero.data(), 0x100).is_ok());
        for (u32 i = 0; i < bindings.size(); ++i) {
            const GuestAddr at = list + i * l::DescriptorSetLayoutBinding_size.x86;
            put32(at + l::DescriptorSetLayoutBinding_binding.x86, bindings[i][0]);
            put32(at + l::DescriptorSetLayoutBinding_descriptorType.x86, bindings[i][1]);
            put32(at + l::DescriptorSetLayoutBinding_descriptorCount.x86, bindings[i][2]);
            put32(at + l::DescriptorSetLayoutBinding_stageFlags.x86, l::shader_stage_compute);
        }
        put32(info + l::DescriptorSetLayoutCreateInfo_sType.x86, l::DescriptorSetLayoutCreateInfo_type);
        put32(info + l::DescriptorSetLayoutCreateInfo_bindingCount.x86, static_cast<u32>(bindings.size()));
        put32(info + l::DescriptorSetLayoutCreateInfo_pBindings.x86, list);
        ASSERT_EQ(call({dev, info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateDescriptorSetLayout), VK_SUCCESS);
    };
    make_layout({{0, l::descriptor_storage_buffer_dynamic, 2}, {1, l::descriptor_storage_buffer_dynamic, 1}});
    const u64 dynamic_layout = memory_.read_u64(OUT_ADDR).value();
    make_layout({});
    const u64 empty_layout = memory_.read_u64(OUT_ADDR).value();
    make_layout({{0, l::descriptor_uniform_buffer, 1}});
    const u64 uniform_layout = memory_.read_u64(OUT_ADDR).value();
    constexpr GuestAddr set_layouts = STRUCT_ADDR + 0x300;
    put64(set_layouts, dynamic_layout);
    for (u32 s = 1; s < 7; ++s) put64(set_layouts + s * 8, empty_layout);
    put64(set_layouts + 7 * 8, uniform_layout);
    // Pipeline layout: 8 sets, one 256-byte push range.
    constexpr GuestAddr layout_info = STRUCT_ADDR + 0x380, push_range = STRUCT_ADDR + 0x3C0;
    put32(layout_info, l::PipelineLayoutCreateInfo_type);
    put32(layout_info + l::PipelineLayoutCreateInfo_setLayoutCount.x86, 8);
    put32(layout_info + l::PipelineLayoutCreateInfo_pSetLayouts.x86, set_layouts);
    put32(layout_info + l::PipelineLayoutCreateInfo_pushConstantRangeCount.x86, 1);
    put32(layout_info + l::PipelineLayoutCreateInfo_pPushConstantRanges.x86, push_range);
    put32(push_range + l::PushConstantRange_stageFlags.x86, l::shader_stage_compute);
    put32(push_range + l::PushConstantRange_size_member.x86, 256);
    ASSERT_EQ(call({dev, layout_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreatePipelineLayout), VK_SUCCESS);
    const u64 pipeline_layout = memory_.read_u64(OUT_ADDR).value();
    put32(layout_info + l::PipelineLayoutCreateInfo_setLayoutCount.x86, 9);
    EXPECT_EQ(call({dev, layout_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreatePipelineLayout), l::validation_failed)
        << "VUID-VkPipelineLayoutCreateInfo-setLayoutCount-00286";
    // Compute pipeline (VkComputePipelineCreateInfo pNext: an unexposed
    // VkPipelineCreationFeedbackCreateInfo is skipped).
    constexpr GuestAddr pipeline_info = STRUCT_ADDR + 0x400, entry = STRUCT_ADDR + 0x4F0, feedback = STRUCT_ADDR + 0x4C0;
    ASSERT_TRUE(memory_.write_bytes(entry, reinterpret_cast<const Byte*>("main"), 5).is_ok());
    const auto stage = pipeline_info + l::ComputePipelineCreateInfo_stage.x86;
    put32(pipeline_info, l::ComputePipelineCreateInfo_type);
    put32(pipeline_info + l::ComputePipelineCreateInfo_pNext.x86, feedback);
    put32(feedback, 1000192000);  // VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO (1.3 / EXT)
    put64(pipeline_info + l::ComputePipelineCreateInfo_layout.x86, pipeline_layout);
    put32(stage, l::PipelineShaderStageCreateInfo_type);
    put32(stage + l::PipelineShaderStageCreateInfo_stage.x86, l::shader_stage_compute);
    put64(stage + l::PipelineShaderStageCreateInfo_module.x86, module);
    put32(stage + l::PipelineShaderStageCreateInfo_pName.x86, entry);
    put32(pipeline_info + l::ComputePipelineCreateInfo_layout.x86 + 16, ~0u);  // basePipelineIndex -1
    ASSERT_EQ(call({dev, 0, 0, 1, pipeline_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateComputePipelines),
              VK_SUCCESS);
    const u64 pipeline = memory_.read_u64(OUT_ADDR).value();
    // Buffers: UBO @0, three 512-byte SSBOs @512, @1024, @1536.
    const u64 memory = allocate_memory(4096);
    const GuestAddr mapped = map_memory(memory, 0, 4096);
    ASSERT_NE(mapped, 0u);
    ASSERT_TRUE(memory_.write_bytes(mapped, zero.data(), 4096).is_ok());
    const u64 ubo = create_buffer(256, l::buffer_uniform_usage);
    std::array<u64, 3> ssbo{};
    ASSERT_TRUE(bind_buffer(ubo, memory, 0));
    for (u32 i = 0; i < 3; ++i) {
        ssbo[i] = create_buffer(512, l::buffer_storage_usage);
        ASSERT_TRUE(bind_buffer(ssbo[i], memory, 512 + 512u * i));
    }
    put32(mapped, 0xC0FFEE);
    // Pool: 8 + 2 sets.
    constexpr GuestAddr sizes = STRUCT_ADDR + 0x500, pool_info = STRUCT_ADDR + 0x540;
    put32(sizes, l::descriptor_storage_buffer_dynamic);
    put32(sizes + 4, 3);
    put32(sizes + 8, l::descriptor_uniform_buffer);
    put32(sizes + 12, 3);
    put32(pool_info + l::DescriptorPoolCreateInfo_sType.x86, l::DescriptorPoolCreateInfo_type);
    put32(pool_info + l::DescriptorPoolCreateInfo_maxSets.x86, 10);
    put32(pool_info + l::DescriptorPoolCreateInfo_poolSizeCount.x86, 2);
    put32(pool_info + l::DescriptorPoolCreateInfo_pPoolSizes.x86, sizes);
    ASSERT_EQ(call({dev, pool_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateDescriptorPool), VK_SUCCESS);
    const u64 pool = memory_.read_u64(OUT_ADDR).value();
    constexpr GuestAddr alloc = STRUCT_ADDR + 0x580, sets = STRUCT_ADDR + 0x5C0;
    put32(alloc + l::DescriptorSetAllocateInfo_sType.x86, l::DescriptorSetAllocateInfo_type);
    put64(alloc + l::DescriptorSetAllocateInfo_descriptorPool.x86, pool);
    put32(alloc + l::DescriptorSetAllocateInfo_descriptorSetCount.x86, 8);
    put32(alloc + l::DescriptorSetAllocateInfo_pSetLayouts.x86, set_layouts);
    ASSERT_EQ(call({dev, alloc, sets}, &VulkanManager::impl_vkAllocateDescriptorSets), VK_SUCCESS);
    // Two more uniform sets: `staging` is written, `unwritten` never is.
    constexpr GuestAddr extra_layouts = STRUCT_ADDR + 0x600, extra = STRUCT_ADDR + 0x620;
    put64(extra_layouts, uniform_layout);
    put64(extra_layouts + 8, uniform_layout);
    put32(alloc + l::DescriptorSetAllocateInfo_descriptorSetCount.x86, 2);
    put32(alloc + l::DescriptorSetAllocateInfo_pSetLayouts.x86, extra_layouts);
    ASSERT_EQ(call({dev, alloc, extra}, &VulkanManager::impl_vkAllocateDescriptorSets), VK_SUCCESS);
    const u64 dynamic_set = memory_.read_u64(sets).value();
    const u64 uniform_set = memory_.read_u64(sets + 7 * 8).value();
    const u64 staging = memory_.read_u64(extra).value();
    const u64 unwritten = memory_.read_u64(extra + 8).value();
    // Writes: [0] invalid (an unknown set), [1] staging's UBO with a chain of
    // an unexposed extension, [2] the pair (ranges 256), [3] `after`.
    constexpr GuestAddr writes = STRUCT_ADDR + 0x700, infos = STRUCT_ADDR + 0x900,
                        write_chain = STRUCT_ADDR + 0x8C0;
    constexpr auto ws = l::WriteDescriptorSet_size.x86;
    const auto buffer_info = [&](u32 index, u64 buffer, u64 range) {
        put64(infos + index * 24, buffer);
        put64(infos + index * 24 + 8, 0);
        put64(infos + index * 24 + 16, range);
    };
    buffer_info(0, ubo, ~0ull);
    buffer_info(1, ssbo[0], 256);
    buffer_info(2, ssbo[1], 256);
    buffer_info(3, ssbo[2], 256);
    put32(write_chain, 1000138000);  // VkWriteDescriptorSetInlineUniformBlock, not exposed
    const struct { u64 set; u32 binding, count, type, info; GuestAddr next; } w[] = {
        {0xBAD0BAD0ull, 0, 1, l::descriptor_uniform_buffer, 0, 0},
        {staging, 0, 1, l::descriptor_uniform_buffer, 0, write_chain},
        {dynamic_set, 0, 2, l::descriptor_storage_buffer_dynamic, 1, 0},
        {dynamic_set, 1, 1, l::descriptor_storage_buffer_dynamic, 3, 0}};
    for (u32 i = 0; i < 4; ++i) {
        const GuestAddr at = writes + i * ws;
        put32(at + l::WriteDescriptorSet_sType.x86, l::WriteDescriptorSet_type);
        put32(at + l::WriteDescriptorSet_pNext.x86, w[i].next);
        put64(at + l::WriteDescriptorSet_dstSet.x86, w[i].set);
        put32(at + l::WriteDescriptorSet_dstBinding.x86, w[i].binding);
        put32(at + l::WriteDescriptorSet_descriptorCount.x86, w[i].count);
        put32(at + l::WriteDescriptorSet_descriptorType.x86, w[i].type);
        put32(at + l::WriteDescriptorSet_pBufferInfo.x86, infos + w[i].info * 24);
    }
    // Copies: [0] the unwritten set into set 7 (copied unwritten), [1] staging
    // into set 7.
    constexpr GuestAddr copies = STRUCT_ADDR + 0xA00;
    constexpr auto cs = l::CopyDescriptorSet_size.x86;
    const u64 sources[2] = {unwritten, staging};
    for (u32 i = 0; i < 2; ++i) {
        const GuestAddr at = copies + i * cs;
        put32(at + l::CopyDescriptorSet_sType.x86, l::CopyDescriptorSet_type);
        put64(at + l::CopyDescriptorSet_srcSet.x86, sources[i]);
        put64(at + l::CopyDescriptorSet_dstSet.x86, uniform_set);
        put32(at + l::CopyDescriptorSet_descriptorCount.x86, 1);
    }
    (void)call({dev, 4, writes, 2, copies}, &VulkanManager::impl_vkUpdateDescriptorSets);
    // Record: bind, dynamic offsets {256, 0, 256}, push byte 252, dispatch 1.
    const u32 command = static_cast<u32>(allocate_command_buffer(create_command_pool()));
    ASSERT_NE(command, 0u);
    constexpr GuestAddr begin_info = STRUCT_ADDR + 0xB00;
    put32(begin_info, l::CommandBufferBeginInfo_type);
    ASSERT_EQ(call({command, begin_info}, &VulkanManager::impl_vkBeginCommandBuffer), VK_SUCCESS);
    (void)call({command, l::bind_compute, lo(pipeline), hi(pipeline)}, &VulkanManager::impl_vkCmdBindPipeline);
    constexpr GuestAddr offsets = STRUCT_ADDR + 0xB40, push = STRUCT_ADDR + 0xB60;
    put32(offsets, 256);
    put32(offsets + 4, 0);
    put32(offsets + 8, 256);
    (void)call({command, l::bind_compute, lo(pipeline_layout), hi(pipeline_layout), 0, 8, sets, 3, offsets},
               &VulkanManager::impl_vkCmdBindDescriptorSets);
    put32(push, 0x5151);
    (void)call({command, lo(pipeline_layout), hi(pipeline_layout), l::shader_stage_compute, 252, 4, push},
               &VulkanManager::impl_vkCmdPushConstants);
    (void)call({command, 1, 1, 1}, &VulkanManager::impl_vkCmdDispatch);
    ASSERT_EQ(call({command}, &VulkanManager::impl_vkEndCommandBuffer), VK_SUCCESS) << "every command recorded";
    ASSERT_EQ(call({dev, 0, 0, OUT_ADDR}, &VulkanManager::impl_vkGetDeviceQueue), VK_SUCCESS);
    const u32 queue = read_u32(OUT_ADDR);
    constexpr GuestAddr commands = STRUCT_ADDR + 0xB80, submit = STRUCT_ADDR + 0xBA0;
    put32(commands, command);
    put32(submit, l::SubmitInfo_type);
    put32(submit + l::SubmitInfo_commandBufferCount.x86, 1);
    put32(submit + l::SubmitInfo_pCommandBuffers.x86, commands);
    ASSERT_EQ(call({queue, 1, submit, 0, 0}, &VulkanManager::impl_vkQueueSubmit), VK_SUCCESS);
    ASSERT_EQ(call({queue}, &VulkanManager::impl_vkQueueWaitIdle), VK_SUCCESS);
    EXPECT_EQ(read_u32(mapped + 512 + 256), 0xC0FFEEu) << "pair[0] at offset 256 got set 7's copied UBO";
    EXPECT_EQ(read_u32(mapped + 1024), 0x5151u) << "pair[1] at offset 0 got push byte 252";
    EXPECT_EQ(read_u32(mapped + 1536 + 256), 0xABCDu) << "`after` reads the third offset, not the second";
    EXPECT_EQ(read_u32(mapped + 1536), 0u);
}

// Spec "Pipeline Layout Compatibility": set layouts created separately with
// the same bindings are identically defined, so pipeline layouts built from
// them are compatible. A set allocated from one twin binds through a
// pipeline layout built from the other (VUID-vkCmdBindDescriptorSets-
// pDescriptorSets-00358), binding set N through a layout compatible for N
// keeps every other set and its dynamic offsets, and binding set N through
// an incompatible layout disturbs every later set.
TEST_F(VulkanManagerTest, IdenticallyDefinedSetLayoutsAreCompatibleAndIncompatibleBindsDisturbLaterSets) {
    namespace l = vulkan_instance_layout;
    if (!::vitreo::graphics::MetalDevice::instance().available()) GTEST_SKIP() << "no Metal device";
    ASSERT_TRUE(create_device());
    ::vitreo::graphics::glsl_compiler_init();
    ::vitreo::graphics::GlslCompileOptions gopts{};
    gopts.vulkan_semantics = true;
    std::vector<u32> spirv;
    ASSERT_TRUE(::vitreo::graphics::compile_glsl_to_spirv(R"(
#version 450
layout(local_size_x = 1) in;
layout(std430, set = 0, binding = 0) buffer Out { uint words[]; } result;
layout(std140, set = 1, binding = 0) uniform In { uint value; } source;
void main() { result.words[0] = source.value; }
)", ::vitreo::graphics::ShaderStage::Compute, gopts, spirv));
    const u32 dev = static_cast<u32>(device_handle_);
    auto m = make_marshaler();
    const auto call = [&](std::vector<u32> args, auto method) {
        set_args(std::move(args));
        (mgr_.*method)(m);
        return return_value();
    };
    const auto lo = [](u64 h) { return static_cast<u32>(h); };
    const auto hi = [](u64 h) { return static_cast<u32>(h >> 32); };
    const std::vector<u8> zero(0x1000, 0);
    ASSERT_TRUE(memory_.write_bytes(STRUCT_ADDR, zero.data(), zero.size()).is_ok());
    const auto put32 = [&](GuestAddr at, u32 v) { ASSERT_TRUE(memory_.write_u32(at, v).is_ok()); };
    const auto put64 = [&](GuestAddr at, u64 v) { ASSERT_TRUE(memory_.write_u64(at, v).is_ok()); };
    constexpr GuestAddr code = STRUCT_ADDR + 0x2000;
    ASSERT_TRUE(memory_.write_bytes(code, reinterpret_cast<const Byte*>(spirv.data()), spirv.size() * 4).is_ok());
    put32(STRUCT_ADDR + l::ShaderModuleCreateInfo_sType.x86, l::ShaderModuleCreateInfo_type);
    put32(STRUCT_ADDR + l::ShaderModuleCreateInfo_codeSize.x86, static_cast<u32>(spirv.size() * 4));
    put32(STRUCT_ADDR + l::ShaderModuleCreateInfo_pCode.x86, code);
    ASSERT_EQ(call({dev, STRUCT_ADDR, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateShaderModule), VK_SUCCESS);
    const u64 module = memory_.read_u64(OUT_ADDR).value();
    const auto make_layout = [&](u32 type) {
        constexpr GuestAddr info = STRUCT_ADDR + 0x100, list = STRUCT_ADDR + 0x140;
        ASSERT_TRUE(memory_.write_bytes(info, zero.data(), 0x100).is_ok());
        put32(list + l::DescriptorSetLayoutBinding_binding.x86, 0);
        put32(list + l::DescriptorSetLayoutBinding_descriptorType.x86, type);
        put32(list + l::DescriptorSetLayoutBinding_descriptorCount.x86, 1);
        put32(list + l::DescriptorSetLayoutBinding_stageFlags.x86, l::shader_stage_compute);
        put32(info + l::DescriptorSetLayoutCreateInfo_sType.x86, l::DescriptorSetLayoutCreateInfo_type);
        put32(info + l::DescriptorSetLayoutCreateInfo_bindingCount.x86, 1);
        put32(info + l::DescriptorSetLayoutCreateInfo_pBindings.x86, list);
        ASSERT_EQ(call({dev, info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateDescriptorSetLayout), VK_SUCCESS);
    };
    make_layout(l::descriptor_storage_buffer_dynamic);
    const u64 out_layout = memory_.read_u64(OUT_ADDR).value();
    make_layout(l::descriptor_storage_buffer_dynamic);
    const u64 out_twin = memory_.read_u64(OUT_ADDR).value();
    make_layout(l::descriptor_uniform_buffer_dynamic);
    const u64 in_layout = memory_.read_u64(OUT_ADDR).value();
    make_layout(l::descriptor_uniform_buffer_dynamic);
    const u64 in_twin = memory_.read_u64(OUT_ADDR).value();
    make_layout(l::descriptor_storage_buffer);
    const u64 other_layout = memory_.read_u64(OUT_ADDR).value();
    ASSERT_NE(out_layout, out_twin);
    ASSERT_NE(in_layout, in_twin);
    const auto make_pipeline_layout = [&](u64 set0, u64 set1) {
        constexpr GuestAddr set_layouts = STRUCT_ADDR + 0x300, info = STRUCT_ADDR + 0x380;
        put64(set_layouts, set0);
        put64(set_layouts + 8, set1);
        ASSERT_TRUE(memory_.write_bytes(info, zero.data(), 0x40).is_ok());
        put32(info, l::PipelineLayoutCreateInfo_type);
        put32(info + l::PipelineLayoutCreateInfo_setLayoutCount.x86, 2);
        put32(info + l::PipelineLayoutCreateInfo_pSetLayouts.x86, set_layouts);
        ASSERT_EQ(call({dev, info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreatePipelineLayout), VK_SUCCESS);
    };
    make_pipeline_layout(out_layout, in_layout);
    const u64 layout_a = memory_.read_u64(OUT_ADDR).value();
    make_pipeline_layout(out_twin, in_twin);
    const u64 layout_b = memory_.read_u64(OUT_ADDR).value();
    make_pipeline_layout(other_layout, in_layout);
    const u64 layout_c = memory_.read_u64(OUT_ADDR).value();
    constexpr GuestAddr pipeline_info = STRUCT_ADDR + 0x400, entry = STRUCT_ADDR + 0x4F0;
    ASSERT_TRUE(memory_.write_bytes(entry, reinterpret_cast<const Byte*>("main"), 5).is_ok());
    const auto stage = pipeline_info + l::ComputePipelineCreateInfo_stage.x86;
    put32(pipeline_info, l::ComputePipelineCreateInfo_type);
    put64(pipeline_info + l::ComputePipelineCreateInfo_layout.x86, layout_a);
    put32(stage, l::PipelineShaderStageCreateInfo_type);
    put32(stage + l::PipelineShaderStageCreateInfo_stage.x86, l::shader_stage_compute);
    put64(stage + l::PipelineShaderStageCreateInfo_module.x86, module);
    put32(stage + l::PipelineShaderStageCreateInfo_pName.x86, entry);
    put32(pipeline_info + l::ComputePipelineCreateInfo_layout.x86 + 16, ~0u);  // basePipelineIndex -1
    ASSERT_EQ(call({dev, 0, 0, 1, pipeline_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateComputePipelines),
              VK_SUCCESS);
    const u64 pipeline = memory_.read_u64(OUT_ADDR).value();
    // The UBO holds 0x11, 0x22, 0x33 at 0, 256, 512; the SSBO follows it.
    const u64 memory = allocate_memory(4096);
    const GuestAddr mapped = map_memory(memory, 0, 4096);
    ASSERT_NE(mapped, 0u);
    ASSERT_TRUE(memory_.write_bytes(mapped, zero.data(), 4096).is_ok());
    const u64 ubo = create_buffer(1024, l::buffer_uniform_usage);
    const u64 ssbo = create_buffer(1024, l::buffer_storage_usage);
    const u64 other = create_buffer(256, l::buffer_storage_usage);
    ASSERT_TRUE(bind_buffer(ubo, memory, 0));
    ASSERT_TRUE(bind_buffer(ssbo, memory, 1024));
    ASSERT_TRUE(bind_buffer(other, memory, 2048));
    put32(mapped, 0x11);
    put32(mapped + 256, 0x22);
    put32(mapped + 512, 0x33);
    constexpr GuestAddr sizes = STRUCT_ADDR + 0x500, pool_info = STRUCT_ADDR + 0x540;
    put32(sizes, l::descriptor_storage_buffer_dynamic);
    put32(sizes + 4, 1);
    put32(sizes + 8, l::descriptor_uniform_buffer_dynamic);
    put32(sizes + 12, 1);
    put32(sizes + 16, l::descriptor_storage_buffer);
    put32(sizes + 20, 1);
    put32(pool_info + l::DescriptorPoolCreateInfo_sType.x86, l::DescriptorPoolCreateInfo_type);
    put32(pool_info + l::DescriptorPoolCreateInfo_maxSets.x86, 3);
    put32(pool_info + l::DescriptorPoolCreateInfo_poolSizeCount.x86, 3);
    put32(pool_info + l::DescriptorPoolCreateInfo_pPoolSizes.x86, sizes);
    ASSERT_EQ(call({dev, pool_info, 0, OUT_ADDR}, &VulkanManager::impl_vkCreateDescriptorPool), VK_SUCCESS);
    const u64 pool = memory_.read_u64(OUT_ADDR).value();
    // The output set comes from out_twin, the input set from in_layout.
    constexpr GuestAddr alloc = STRUCT_ADDR + 0x580, alloc_layouts = STRUCT_ADDR + 0x5A0, sets = STRUCT_ADDR + 0x5C0;
    put64(alloc_layouts, out_twin);
    put64(alloc_layouts + 8, in_layout);
    put64(alloc_layouts + 16, other_layout);
    put32(alloc + l::DescriptorSetAllocateInfo_sType.x86, l::DescriptorSetAllocateInfo_type);
    put64(alloc + l::DescriptorSetAllocateInfo_descriptorPool.x86, pool);
    put32(alloc + l::DescriptorSetAllocateInfo_descriptorSetCount.x86, 3);
    put32(alloc + l::DescriptorSetAllocateInfo_pSetLayouts.x86, alloc_layouts);
    ASSERT_EQ(call({dev, alloc, sets}, &VulkanManager::impl_vkAllocateDescriptorSets), VK_SUCCESS);
    const u64 out_set = memory_.read_u64(sets).value();
    const u64 in_set = memory_.read_u64(sets + 8).value();
    const u64 other_set = memory_.read_u64(sets + 16).value();
    constexpr GuestAddr writes = STRUCT_ADDR + 0x700, infos = STRUCT_ADDR + 0x900;
    constexpr auto ws = l::WriteDescriptorSet_size.x86;
    const struct { u64 set, buffer, range; u32 type; } w[] = {
        {out_set, ssbo, 256, l::descriptor_storage_buffer_dynamic},
        {in_set, ubo, 16, l::descriptor_uniform_buffer_dynamic},
        {other_set, other, 256, l::descriptor_storage_buffer}};
    for (u32 i = 0; i < 3; ++i) {
        const GuestAddr at = writes + i * ws;
        put64(infos + i * 24, w[i].buffer);
        put64(infos + i * 24 + 16, w[i].range);
        put32(at + l::WriteDescriptorSet_sType.x86, l::WriteDescriptorSet_type);
        put64(at + l::WriteDescriptorSet_dstSet.x86, w[i].set);
        put32(at + l::WriteDescriptorSet_descriptorCount.x86, 1);
        put32(at + l::WriteDescriptorSet_descriptorType.x86, w[i].type);
        put32(at + l::WriteDescriptorSet_pBufferInfo.x86, infos + i * 24);
    }
    (void)call({dev, 3, writes, 0, 0}, &VulkanManager::impl_vkUpdateDescriptorSets);
    constexpr GuestAddr begin_info = STRUCT_ADDR + 0xB00, bind_sets = STRUCT_ADDR + 0xB20,
                        offsets = STRUCT_ADDR + 0xB40;
    put32(begin_info, l::CommandBufferBeginInfo_type);
    put64(bind_sets, out_set);
    put64(bind_sets + 8, in_set);
    put64(bind_sets + 16, other_set);
    // vkCmdBindDescriptorSets(layout, firstSet, count, sets at `bind_sets +
    // 8 * first_index`, the given dynamic offsets).
    const auto bind = [&](u32 command, u64 layout, u32 first, u32 count, u32 set_index, std::vector<u32> values) {
        for (u32 i = 0; i < values.size(); ++i) put32(offsets + 4 * i, values[i]);
        (void)call({command, l::bind_compute, lo(layout), hi(layout), first, count, static_cast<u32>(bind_sets + 8 * set_index),
                    static_cast<u32>(values.size()), offsets},
                   &VulkanManager::impl_vkCmdBindDescriptorSets);
    };
    const u64 pool_handle = create_command_pool();
    const u32 command = static_cast<u32>(allocate_command_buffer(pool_handle));
    ASSERT_NE(command, 0u);
    ASSERT_EQ(call({command, begin_info}, &VulkanManager::impl_vkBeginCommandBuffer), VK_SUCCESS);
    (void)call({command, l::bind_compute, lo(pipeline), hi(pipeline)}, &VulkanManager::impl_vkCmdBindPipeline);
    // The twin-allocated output set binds through B, the input set through A.
    bind(command, layout_b, 0, 1, 0, {0});
    bind(command, layout_a, 1, 1, 1, {256});
    (void)call({command, 1, 1, 1}, &VulkanManager::impl_vkCmdDispatch);       // out@0 = 0x22
    // Set 0 again through B (compatible with A for set 0): set 1 and its
    // offset stay bound.
    bind(command, layout_b, 0, 1, 0, {256});
    (void)call({command, 1, 1, 1}, &VulkanManager::impl_vkCmdDispatch);       // out@256 = 0x22
    // Both sets through B in one call.
    bind(command, layout_b, 0, 2, 0, {512, 0});
    (void)call({command, 1, 1, 1}, &VulkanManager::impl_vkCmdDispatch);       // out@512 = 0x11
    ASSERT_EQ(call({command}, &VulkanManager::impl_vkEndCommandBuffer), VK_SUCCESS)
        << "every set the dispatches use is bound through a compatible layout";
    ASSERT_EQ(call({dev, 0, 0, OUT_ADDR}, &VulkanManager::impl_vkGetDeviceQueue), VK_SUCCESS);
    const u32 queue = read_u32(OUT_ADDR);
    constexpr GuestAddr commands = STRUCT_ADDR + 0xB80, submit = STRUCT_ADDR + 0xBA0;
    put32(commands, command);
    put32(submit, l::SubmitInfo_type);
    put32(submit + l::SubmitInfo_commandBufferCount.x86, 1);
    put32(submit + l::SubmitInfo_pCommandBuffers.x86, commands);
    ASSERT_EQ(call({queue, 1, submit, 0, 0}, &VulkanManager::impl_vkQueueSubmit), VK_SUCCESS);
    ASSERT_EQ(call({queue}, &VulkanManager::impl_vkQueueWaitIdle), VK_SUCCESS);
    EXPECT_EQ(read_u32(mapped + 1024), 0x22u) << "set 0 through B, set 1 at offset 256 through A";
    EXPECT_EQ(read_u32(mapped + 1024 + 256), 0x22u) << "rebinding set 0 compatibly kept set 1 and its offset";
    EXPECT_EQ(read_u32(mapped + 1024 + 512), 0x11u) << "both sets and offsets replaced";

    // Set 0 rebound through C (set 0 incompatible with A's) disturbs set 1;
    // binding set 0 back through A restores set 0 alone, so the dispatch
    // finds set 1 unbound and recording fails.
    const u32 disturbed = static_cast<u32>(allocate_command_buffer(pool_handle));
    ASSERT_NE(disturbed, 0u);
    ASSERT_EQ(call({disturbed, begin_info}, &VulkanManager::impl_vkBeginCommandBuffer), VK_SUCCESS);
    (void)call({disturbed, l::bind_compute, lo(pipeline), hi(pipeline)}, &VulkanManager::impl_vkCmdBindPipeline);
    bind(disturbed, layout_a, 0, 2, 0, {0, 0});
    bind(disturbed, layout_c, 0, 1, 2, {});
    bind(disturbed, layout_a, 0, 1, 0, {0});
    (void)call({disturbed, 1, 1, 1}, &VulkanManager::impl_vkCmdDispatch);
    EXPECT_NE(call({disturbed}, &VulkanManager::impl_vkEndCommandBuffer), VK_SUCCESS)
        << "set 1 was disturbed by the incompatible bind of set 0";
}

// SPIR-V: declaring a capability implicitly declares the capabilities it
// depends on (spirv.core.grammar.json "capabilities"). A Vulkan module may
// declare Shader only through e.g. StorageImageExtendedFormats (49, which
// depends on Shader); Kernel (6) does not imply Shader and is refused.
TEST_F(VulkanManagerTest, ShaderModuleAcceptsShaderDeclaredThroughADependentCapability) {
    namespace layout = vulkan_instance_layout;
    ASSERT_TRUE(create_device());
    // A minimal module: header, then OpCapability <cap>, OpMemoryModel Logical GLSL450.
    const auto create_with = [&](u32 capability) {
        const u32 words[] = {0x07230203, 0x00010000, 0, 1, 0, 0x00020011, capability, 0x0003000e, 0, 1};
        constexpr auto code = STRUCT_ADDR + 0x100;
        std::vector<u8> info(32, 0);
        (void)memory_.write_bytes(STRUCT_ADDR, info.data(), info.size());
        (void)memory_.write_u32(STRUCT_ADDR + layout::ShaderModuleCreateInfo_sType(false), layout::ShaderModuleCreateInfo_type);
        (void)memory_.write_u32(STRUCT_ADDR + layout::ShaderModuleCreateInfo_pCode(false), code);
        (void)memory_.write_u32(STRUCT_ADDR + layout::ShaderModuleCreateInfo_codeSize(false), sizeof(words));
        (void)memory_.write_bytes(code, reinterpret_cast<const Byte*>(words), sizeof(words));
        set_args({static_cast<u32>(device_handle_), STRUCT_ADDR, 0, OUT_ADDR});
        auto m = make_marshaler();
        mgr_.impl_vkCreateShaderModule(m);
        return return_value();
    };
    EXPECT_EQ(create_with(1), VK_SUCCESS);                       // Shader
    EXPECT_EQ(create_with(49), VK_SUCCESS);                      // StorageImageExtendedFormats
    EXPECT_EQ(create_with(50), VK_SUCCESS);                      // ImageQuery
    EXPECT_EQ(create_with(6), layout::validation_failed);        // Kernel
}
