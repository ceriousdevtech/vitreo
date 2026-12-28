// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_vulkan_frame_generation.mm
/// @brief A swapchain answers the same with frame generation on and off:
///        results, the order its images are acquired in and when they are
///        free again, on the real Metal backend.

#import <AppKit/NSView.h>
#import <QuartzCore/CAMetalLayer.h>

#include <gtest/gtest.h>

#include "vulkan_guest.hpp"

#include "graphics/common/frame_generation.hpp"
#include "windowing/model/hwnd_manager.hpp"

#include <array>
#include <chrono>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace vitreo::test {
namespace {

constexpr windowing::HWND kWindow = 0x1234;
constexpr u32 kWidth = 640, kHeight = 360, kImages = 3;

class VulkanFrameGeneration : public ::testing::Test {
protected:
    void SetUp() override {
        if (!::vitreo::graphics::MetalDevice::instance().available()) GTEST_SKIP() << "no Metal device";
        m_view = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, kWidth, kHeight)];
        m_view.wantsLayer = YES;
        m_view.layer = [CALayer layer];
        m_windows.set_handle_allocator([] { return kWindow; });
        ASSERT_EQ(m_windows.create(windowing::WindowData{}), kWindow);
        m_guest = std::make_unique<VulkanGuest>(0);
        m_guest->manager.set_drawable_lifetime_resolver(
            [this](GuestAddr) { return m_windows.drawable_lifetime(kWindow); });
        m_guest->manager.set_presentation_services(
            [](GuestAddr) { return std::optional(std::pair<u32, u32>{kWidth, kHeight}); },
            [this](GuestAddr) {
                return std::shared_ptr<void>((__bridge_retained void*)m_view, [](void* view) { CFRelease(view); });
            });
        create_device();
    }
    void TearDown() override {
        ::vitreo::graphics::set_frame_generation(false);
        m_guest.reset();
        m_windows.destroy(kWindow);
    }

    GuestAddr text(std::string_view name) {
        const GuestAddr at = guest().scratch(name.size() + 1);
        std::memcpy(guest().host(at), name.data(), name.size());
        return at;
    }
    GuestAddr list(std::initializer_list<std::string_view> names) {
        const GuestAddr at = guest().scratch(names.size() * 8);
        usize i = 0;
        for (const std::string_view name : names) guest().put64(at + 8 * i++, text(name));
        return at;
    }
    /// An instance that can present to windows, a device with a swapchain and
    /// the window's surface.
    void create_device() {
        GuestThread& g = guest();
        const usize mark = g.mark();
        const GuestAddr info = g.scratch(0x100), out = g.scratch(16), count = g.scratch(16);
        g.put32(info, vk::InstanceCreateInfo_type);
        g.put32(info + at64(vk::InstanceCreateInfo_enabledExtensionCount), 2);
        g.put64(info + at64(vk::InstanceCreateInfo_ppEnabledExtensionNames),
                list({"VK_KHR_surface", "VK_KHR_win32_surface"}));
        ASSERT_EQ(g.call(&VulkanManager::impl_vkCreateInstance, {info, 0, out}), 0u);
        const u64 instance = g.get64(out);
        g.put32(count, 1);
        ASSERT_EQ(g.call(&VulkanManager::impl_vkEnumeratePhysicalDevices, {instance, count, out}), 0u);
        const u64 physical = g.get64(out);
        const GuestAddr device_info = g.scratch(0x80);
        g.put32(device_info, vk::DeviceCreateInfo_type);
        g.put32(device_info + at64(vk::DeviceCreateInfo_enabledExtensionCount), 1);
        g.put64(device_info + at64(vk::DeviceCreateInfo_ppEnabledExtensionNames), list({"VK_KHR_swapchain"}));
        ASSERT_EQ(g.call(&VulkanManager::impl_vkCreateDevice, {physical, device_info, 0, out}), 0u);
        m_guest->device = g.get64(out);
        g.call(&VulkanManager::impl_vkGetDeviceQueue, {m_guest->device, 0, 0, out});
        m_guest->queue = g.get64(out);
        const GuestAddr surface_info = g.scratch(0x40);
        g.put32(surface_info, vk::Win32SurfaceCreateInfoKHR_type);
        g.put64(surface_info + at64(vk::Win32SurfaceCreateInfoKHR_hinstance), 0x400000);
        g.put64(surface_info + at64(vk::Win32SurfaceCreateInfoKHR_hwnd), kWindow);
        ASSERT_EQ(g.call(&VulkanManager::impl_vkCreateWin32SurfaceKHR, {instance, surface_info, 0, out}), 0u);
        m_surface = g.get64(out);
        g.rewind(mark);
    }
    void create_swapchain(u32 present_mode) {
        GuestThread& g = guest();
        const usize mark = g.mark();
        const GuestAddr info = g.scratch(0x80), count = g.scratch(16), images = g.scratch(kImages * 8);
        g.put32(info, vk::SwapchainCreateInfoKHR_type);
        g.put64(info + at64(vk::SwapchainCreateInfoKHR_surface), m_surface);
        g.put32(info + at64(vk::SwapchainCreateInfoKHR_minImageCount), kImages);
        g.put32(info + at64(vk::SwapchainCreateInfoKHR_imageFormat), vk::format_bgra8);
        g.put32(info + at64(vk::SwapchainCreateInfoKHR_imageColorSpace), vk::color_srgb);
        g.put32(info + at64(vk::SwapchainCreateInfoKHR_imageExtent), kWidth);
        g.put32(info + at64(vk::SwapchainCreateInfoKHR_imageExtent) + 4, kHeight);
        g.put32(info + at64(vk::SwapchainCreateInfoKHR_imageArrayLayers), 1);
        g.put32(info + at64(vk::SwapchainCreateInfoKHR_imageUsage),
                vk::image_color_attachment | vk::image_transfer_dst);
        g.put32(info + at64(vk::SwapchainCreateInfoKHR_imageSharingMode), vk::sharing_exclusive);
        g.put32(info + at64(vk::SwapchainCreateInfoKHR_preTransform), vk::transform_identity);
        g.put32(info + at64(vk::SwapchainCreateInfoKHR_compositeAlpha), vk::alpha_opaque);
        g.put32(info + at64(vk::SwapchainCreateInfoKHR_presentMode), present_mode);
        g.put32(info + at64(vk::SwapchainCreateInfoKHR_clipped), 1);
        m_swapchain = m_guest->create(&VulkanManager::impl_vkCreateSwapchainKHR, info);
        ASSERT_NE(m_swapchain, 0u);
        g.put32(count, kImages);
        ASSERT_EQ(g.call(&VulkanManager::impl_vkGetSwapchainImagesKHR, {m_guest->device, m_swapchain, count, images}),
                  0u);
        for (u32 i = 0; i < kImages; ++i) m_images[i] = g.get64(images + 8 * i);
        m_commands = m_guest->command_buffers(m_guest->command_pool(2), kImages);
        m_fence = m_guest->fence(false);
        g.rewind(mark);
    }
    /// vkAcquireNextImageKHR without waiting: its result, and the image.
    std::pair<u32, u32> acquire() {
        GuestThread& g = guest();
        const usize mark = g.mark();
        const GuestAddr index = g.scratch(16);
        g.put32(index, 99);
        const u32 result =
            g.call(&VulkanManager::impl_vkAcquireNextImageKHR, {m_guest->device, m_swapchain, 0, 0, m_fence, index});
        const auto image = static_cast<u32>(g.get64(index));
        g.rewind(mark);
        if (result == 0) EXPECT_EQ(m_guest->reset(g, m_fence), 0u);
        return {result, image};
    }
    /// Clear @p image to a colour of its own and present it.
    u32 draw_and_present(u32 image) {
        GuestThread& g = guest();
        const usize mark = g.mark();
        const u64 commands = m_commands[image];
        const GuestAddr begin = g.scratch(0x20), range = g.scratch(0x20), color = g.scratch(16);
        g.put32(begin, vk::CommandBufferBeginInfo_type);
        EXPECT_EQ(g.call(&VulkanManager::impl_vkBeginCommandBuffer, {commands, begin}), 0u);
        g.put32(range + at64(vk::ImageSubresourceRange_aspectMask), vk::aspect_color);
        g.put32(range + at64(vk::ImageSubresourceRange_levelCount), 1);
        g.put32(range + at64(vk::ImageSubresourceRange_layerCount), 1);
        const float shade = static_cast<float>(m_drawn++ % 8) / 8.0f;
        g.putf(color, shade);
        g.putf(color + 4, 0.5f);
        g.putf(color + 8, 1.0f - shade);
        g.putf(color + 12, 1.0f);
        const auto transition = [&](u32 before, u32 after) {
            const GuestAddr barrier = g.scratch(at64(vk::ImageMemoryBarrier_size));
            g.put32(barrier, vk::ImageMemoryBarrier_type);
            g.put32(barrier + at64(vk::ImageMemoryBarrier_oldLayout), before);
            g.put32(barrier + at64(vk::ImageMemoryBarrier_newLayout), after);
            g.put32(barrier + at64(vk::ImageMemoryBarrier_srcQueueFamilyIndex), vk::queue_ignored);
            g.put32(barrier + at64(vk::ImageMemoryBarrier_dstQueueFamilyIndex), vk::queue_ignored);
            g.put64(barrier + at64(vk::ImageMemoryBarrier_image), m_images[image]);
            std::memcpy(g.host(barrier + at64(vk::ImageMemoryBarrier_subresourceRange)), g.host(range), 20);
            g.call(&VulkanManager::impl_vkCmdPipelineBarrier,
                   {commands, vk::stage_top, vk::stage_transfer, 0, 0, 0, 0, 0, 1, barrier});
        };
        transition(vk::layout_undefined, vk::layout_transfer_dst);
        g.call(&VulkanManager::impl_vkCmdClearColorImage,
               {commands, m_images[image], vk::layout_transfer_dst, color, 1, range});
        transition(vk::layout_transfer_dst, vk::layout_present);
        EXPECT_EQ(g.call(&VulkanManager::impl_vkEndCommandBuffer, {commands}), 0u);
        EXPECT_EQ(m_guest->submit(g, std::span(&commands, 1), 0), 0u);
        const GuestAddr present = g.scratch(0x40), chains = g.scratch(8), index = g.scratch(8);
        g.put64(chains, m_swapchain);
        g.put32(index, image);
        g.put32(present, vk::PresentInfoKHR_type);
        g.put32(present + at64(vk::PresentInfoKHR_swapchainCount), 1);
        g.put64(present + at64(vk::PresentInfoKHR_pSwapchains), chains);
        g.put64(present + at64(vk::PresentInfoKHR_pImageIndices), index);
        const u32 result = g.call(&VulkanManager::impl_vkQueuePresentKHR, {m_guest->queue, present});
        g.rewind(mark);
        return result;
    }
    /// While pictures are paced, the layer does not wait for the display
    /// although the program's present mode asks for that.
    [[nodiscard]] bool paced() const {
        for (CALayer* sub in m_view.layer.sublayers) {
            if ([sub isKindOfClass:[CAMetalLayer class]]) return !((CAMetalLayer*)sub).displaySyncEnabled;
        }
        return false;
    }

    /// What the swapchain answers to a program that acquires, presents and
    /// waits, one line per frame.
    std::vector<std::string> answers(bool frame_generation) {
        ::vitreo::graphics::set_frame_generation(frame_generation);
        create_swapchain(vk::present_fifo);
        if (HasFatalFailure()) return {};
        GuestThread& g = guest();
        // Frame generation starts behind the program's back once its GPU
        // programs are compiled.
        const auto from = std::chrono::steady_clock::now();
        u32 frames = 0;
        while (frame_generation ? !paced() : frames < 6) {
            const auto [result, image] = acquire();
            EXPECT_EQ(result, 0u);
            EXPECT_EQ(draw_and_present(image), 0u);
            EXPECT_EQ(m_guest->wait_idle(g), 0u);
            ++frames;
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.002, false);
            if (HasFailure() || std::chrono::steady_clock::now() - from > std::chrono::seconds(20)) {
                ADD_FAILURE() << "after " << frames << " frames";
                return {};
            }
        }
        // The images take turns: count from the one that comes next.
        std::vector<std::string> lines;
        u32 first = kImages;
        const auto say = [&](std::string& line, std::pair<u32, u32> got) {
            line += " " + std::to_string(got.first);
            if (got.first != 0) return;
            if (first == kImages) first = got.second;
            line += " image " + std::to_string((got.second + kImages - first) % kImages);
        };
        for (u32 frame = 0; frame < 12; ++frame) {
            std::string line = "acquire";
            const auto image = acquire();
            say(line, image);
            if (image.first != 0) return lines;
            line += ", present " + std::to_string(draw_and_present(image.second));
            line += ", idle " + std::to_string(m_guest->wait_idle(g));
            lines.push_back(line);
        }
        // All three at once, and a fourth there is none of.
        std::string line = "all";
        std::array<std::pair<u32, u32>, kImages> all;
        for (auto& image : all) say(line, image = acquire());
        say(line, acquire());
        lines.push_back(line);
        line = "back";
        for (const auto& image : all) {
            line += " " + std::to_string(draw_and_present(image.second));
            EXPECT_EQ(m_guest->wait_idle(g), 0u);
            say(line, acquire());
        }
        lines.push_back(line);
        g.call(&VulkanManager::impl_vkDestroySwapchainKHR, {m_guest->device, m_swapchain, 0});
        return lines;
    }

    GuestThread& guest() { return m_guest->main(); }

    NSView* m_view = nil;
    windowing::HwndManager m_windows;
    std::unique_ptr<VulkanGuest> m_guest;
    u64 m_surface{0}, m_swapchain{0}, m_fence{0};
    std::array<u64, kImages> m_images{};
    std::vector<u64> m_commands;
    u32 m_drawn{0};
};

TEST_F(VulkanFrameGeneration, TheProgramSeesNoDifference) {
    @autoreleasepool {
        const std::vector<std::string> without = answers(false);
        ASSERT_FALSE(HasFailure());
        ASSERT_EQ(without.size(), 14u);
        EXPECT_EQ(answers(true), without);
        EXPECT_EQ(answers(false), without) << "off again";
    }
}

}  // namespace
}  // namespace vitreo::test
