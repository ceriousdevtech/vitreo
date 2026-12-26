// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_vulkan_barriers.cpp
/// @brief vkCmdPipelineBarrier's arrays as an x86 and an x64 program lay them
/// out (Vulkan spec "Memory Barriers": every element of the three arrays takes
/// effect, and invalid usage in any of them invalidates the command buffer).
///
/// VulkanBarrierCost.Record times the call by shape: with
///   VITREO_VULKAN_BARRIER_BENCH=<command buffers>
/// it prints the thread's CPU time per call, otherwise it runs as a test.

#include "vulkan_guest.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <functional>
#include <string>

namespace vitreo::test {
namespace {

using VM = VulkanManager;
using Handle = GuestCaller::Handle;

constexpr u32 kSize = 16, kMips = 4, kLayers = 2;
constexpr u64 kWhole = ~u64{0};
constexpr u64 kReadback = 64 * 1024;

/// One element of pImageMemoryBarriers.
struct ImageBarrier {
    u64 image{0};
    u32 before{vk::layout_undefined}, after{vk::layout_general};
    u32 mip{0}, mips{vk::remaining_mips}, layer{0}, layers{vk::remaining_layers};
    u32 from_access{vk::access_transfer_write}, to_access{vk::access_transfer_read};
};

class BarrierGuest {
public:
    explicit BarrierGuest(bool wide) : guest(0), caller(guest, wide), wide(wide) {
        command_pool = guest.command_pool(2);
        fence = guest.fence(false);
        readback_memory = guest.host_memory(kReadback, mapped);
        readback = guest.buffer(kReadback, vk::buffer_transfer_src | vk::buffer_transfer_dst, readback_memory, 0);
        image_memory = guest.allocate(1 << 20, 0);
        for (u32 i = 0; i < images.size(); ++i) images[i] = make_image(u64{i} * 0x20000);
    }
    ~BarrierGuest() { (void)guest.wait_idle(guest.main()); }

    /// RGBA8, kSize square, kMips mips, kLayers layers.
    u64 make_image(u64 offset) {
        GuestThread& g = guest.main();
        const usize mark = g.mark();
        const GuestAddr info = g.scratch(0x80);
        g.put32(info, vk::ImageCreateInfo_type);
        g.put32(info + at64(vk::ImageCreateInfo_imageType), vk::image_type_2d);
        g.put32(info + at64(vk::ImageCreateInfo_format), vk::vkformat_r8g8b8a8_unorm);
        g.put32(info + at64(vk::ImageCreateInfo_extent), kSize);
        g.put32(info + at64(vk::ImageCreateInfo_extent) + 4, kSize);
        g.put32(info + at64(vk::ImageCreateInfo_extent) + 8, 1);
        g.put32(info + at64(vk::ImageCreateInfo_mipLevels), kMips);
        g.put32(info + at64(vk::ImageCreateInfo_arrayLayers), kLayers);
        g.put32(info + at64(vk::ImageCreateInfo_samples), vk::sample_1);
        g.put32(info + at64(vk::ImageCreateInfo_tiling), vk::tiling_optimal);
        g.put32(info + at64(vk::ImageCreateInfo_usage), vk::image_transfer_src | vk::image_transfer_dst);
        const u64 handle = guest.create(&VM::impl_vkCreateImage, info);
        EXPECT_EQ(g.call(&VM::impl_vkBindImageMemory, {guest.device, handle, image_memory, offset}), 0u);
        g.rewind(mark);
        return handle;
    }

    template <class Method>
    u32 call(Method method, std::initializer_list<GuestCaller::Arg> args) { return caller.call(method, args); }

    u64 begin() {
        const u64 command = guest.command_buffers(guest.main(), command_pool, 1)[0];
        begin_again(command);
        return command;
    }
    void begin_again(u64 command) { EXPECT_EQ(guest.begin(guest.main(), command), 0u); }
    [[nodiscard]] u32 end(u64 command) { return call(&VM::impl_vkEndCommandBuffer, {command}); }
    void submit_and_wait(u64 command) {
        GuestThread& g = guest.main();
        const u64 list[] = {command};
        EXPECT_EQ(guest.submit(g, list, fence), 0u);
        EXPECT_EQ(guest.wait(g, fence), 0u);
        EXPECT_EQ(guest.reset(g, fence), 0u);
    }

    // --- The arrays --------------------------------------------------------
    void put(GuestAddr at, vk::Offset member, u32 value) const {
        ASSERT_TRUE(const_cast<GuestMemory&>(guest.memory).write_u32(at + member(wide), value).is_ok());
    }
    void put_wide(GuestAddr at, vk::Offset member, u64 value) const {
        ASSERT_TRUE(const_cast<GuestMemory&>(guest.memory).write_u64(at + member(wide), value).is_ok());
    }
    void put_pointer(GuestAddr at, vk::Offset member, GuestAddr value) const {
        if (wide) put_wide(at, member, value);
        else put(at, member, static_cast<u32>(value));
    }
    void put_memory(GuestAddr at, u32 from, u32 to) const {
        put(at, vk::MemoryBarrier_sType, vk::MemoryBarrier_type);
        put_pointer(at, vk::MemoryBarrier_pNext, 0);
        put(at, vk::MemoryBarrier_srcAccessMask, from);
        put(at, vk::MemoryBarrier_dstAccessMask, to);
    }
    void put_buffer(GuestAddr at, u64 buffer, u64 offset, u64 size) const {
        put(at, vk::BufferMemoryBarrier_sType, vk::BufferMemoryBarrier_type);
        put_pointer(at, vk::BufferMemoryBarrier_pNext, 0);
        put(at, vk::BufferMemoryBarrier_srcAccessMask, vk::access_transfer_write);
        put(at, vk::BufferMemoryBarrier_dstAccessMask, vk::access_transfer_read);
        put(at, vk::BufferMemoryBarrier_srcQueueFamilyIndex, vk::queue_ignored);
        put(at, vk::BufferMemoryBarrier_dstQueueFamilyIndex, vk::queue_ignored);
        put_wide(at, vk::BufferMemoryBarrier_buffer, buffer);
        put_wide(at, vk::BufferMemoryBarrier_offset, offset);
        put_wide(at, vk::BufferMemoryBarrier_size_member, size);
    }
    void put_image(GuestAddr at, const ImageBarrier& b) const {
        put(at, vk::ImageMemoryBarrier_sType, vk::ImageMemoryBarrier_type);
        put_pointer(at, vk::ImageMemoryBarrier_pNext, 0);
        put(at, vk::ImageMemoryBarrier_srcAccessMask, b.from_access);
        put(at, vk::ImageMemoryBarrier_dstAccessMask, b.to_access);
        put(at, vk::ImageMemoryBarrier_oldLayout, b.before);
        put(at, vk::ImageMemoryBarrier_newLayout, b.after);
        put(at, vk::ImageMemoryBarrier_srcQueueFamilyIndex, vk::queue_ignored);
        put(at, vk::ImageMemoryBarrier_dstQueueFamilyIndex, vk::queue_ignored);
        put_wide(at, vk::ImageMemoryBarrier_image, b.image);
        const GuestAddr range = at + vk::ImageMemoryBarrier_subresourceRange(wide);
        put(range, vk::ImageSubresourceRange_aspectMask, vk::aspect_color);
        put(range, vk::ImageSubresourceRange_baseMipLevel, b.mip);
        put(range, vk::ImageSubresourceRange_levelCount, b.mips);
        put(range, vk::ImageSubresourceRange_baseArrayLayer, b.layer);
        put(range, vk::ImageSubresourceRange_layerCount, b.layers);
    }
    void barrier(u64 command, u32 memory_count, GuestAddr memories, u32 buffer_count, GuestAddr buffers,
                 u32 image_count, GuestAddr image_list) {
        call(&VM::impl_vkCmdPipelineBarrier,
             {command, u64{vk::stage_transfer}, u64{vk::stage_transfer}, u64{0}, u64{memory_count}, memories,
              u64{buffer_count}, buffers, u64{image_count}, image_list});
    }
    void barrier(u64 command, std::initializer_list<ImageBarrier> list) {
        const GuestAddr at = caller.scratch(list.size() * image_stride());
        usize i = 0;
        for (const auto& b : list) put_image(at + i++ * image_stride(), b);
        barrier(command, 0, 0, 0, 0, static_cast<u32>(list.size()), at);
    }
    [[nodiscard]] usize memory_stride() const { return vk::MemoryBarrier_size(wide); }
    [[nodiscard]] usize buffer_stride() const { return vk::BufferMemoryBarrier_size(wide); }
    [[nodiscard]] usize image_stride() const { return vk::ImageMemoryBarrier_size(wide); }

    // --- Contents ------------------------------------------------------------
    void clear(u64 command, u64 image, u32 layout, u32 mip, u32 layer, float value) {
        const GuestAddr color = caller.scratch(16), range = caller.scratch(24);
        for (u32 i = 0; i < 4; ++i) caller.put32(color + i * 4, std::bit_cast<u32>(value));
        caller.put32(range + vk::ImageSubresourceRange_aspectMask(wide), vk::aspect_color);
        caller.put32(range + vk::ImageSubresourceRange_baseMipLevel(wide), mip);
        caller.put32(range + vk::ImageSubresourceRange_levelCount(wide), 1);
        caller.put32(range + vk::ImageSubresourceRange_baseArrayLayer(wide), layer);
        caller.put32(range + vk::ImageSubresourceRange_layerCount(wide), 1);
        call(&VM::impl_vkCmdClearColorImage, {command, Handle{image}, u64{layout}, color, u64{1}, range});
    }
    void read_back(u64 command, u64 image, u32 layout, u32 mip, u32 layer, u64 offset) {
        const GuestAddr region = caller.scratch(vk::BufferImageCopy_size(wide));
        caller.put64(region + vk::BufferImageCopy_bufferOffset(wide), offset);
        const GuestAddr layers = region + vk::BufferImageCopy_imageSubresource(wide);
        caller.put32(layers, vk::aspect_color);
        caller.put32(layers + 4, mip);
        caller.put32(layers + 8, layer);
        caller.put32(layers + 12, 1);
        const GuestAddr extent = region + vk::BufferImageCopy_imageExtent(wide);
        caller.put32(extent, kSize >> mip);
        caller.put32(extent + 4, kSize >> mip);
        caller.put32(extent + 8, 1);
        call(&VM::impl_vkCmdCopyImageToBuffer,
             {command, Handle{image}, u64{layout}, Handle{readback}, u64{1}, region});
    }
    [[nodiscard]] u32 pixel(u64 offset) const {
        u32 value = 0;
        std::memcpy(&value, guest.memory.host_ptr(mapped + offset, 4), 4);
        return value;
    }

    VulkanGuest guest;
    GuestCaller caller;
    const bool wide;
    u64 command_pool{0}, fence{0}, readback_memory{0}, readback{0}, image_memory{0};
    std::array<u64, 8> images{};
    GuestAddr mapped{0};
};

class VulkanBarriers : public ::testing::TestWithParam<bool> {
protected:
    void SetUp() override {
        if (!::vitreo::graphics::MetalDevice::instance().available()) GTEST_SKIP() << "no Metal device";
        v = std::make_unique<BarrierGuest>(GetParam());
    }
    /// Three valid elements of each kind, one after the other in `at`.
    struct Arrays {
        GuestAddr memories, buffers, images;
    };
    Arrays arrays() {
        Arrays a{v->caller.scratch(3 * v->memory_stride()), v->caller.scratch(3 * v->buffer_stride()),
                 v->caller.scratch(3 * v->image_stride())};
        fill(a);
        return a;
    }
    void fill(const Arrays& a) {
        for (u32 i = 0; i < 3; ++i) {
            v->put_memory(a.memories + i * v->memory_stride(), vk::access_transfer_write, vk::access_transfer_read);
            v->put_buffer(a.buffers + i * v->buffer_stride(), v->readback, i * 256, i == 2 ? kWhole : 256);
            v->put_image(a.images + i * v->image_stride(), {.image = v->images[i]});
        }
    }
    [[nodiscard]] bool accepted(const Arrays& a, u32 memories = 3, u32 buffers = 3, u32 images = 3) {
        const u64 command = v->begin();
        v->barrier(command, memories, a.memories, buffers, a.buffers, images, a.images);
        return v->end(command) == 0;
    }

    std::unique_ptr<BarrierGuest> v;
};

// Every mip and layer named by one call or by several elements of one call is
// written before the reads after it, and nothing else changes.
TEST_P(VulkanBarriers, EveryElementOrdersItsSubresources) {
    const u64 command = v->begin();
    v->barrier(command, {{.image = v->images[0], .after = vk::layout_transfer_dst},
                         {.image = v->images[1], .after = vk::layout_transfer_dst, .mips = 1, .layers = 1},
                         {.image = v->images[1], .after = vk::layout_transfer_dst, .mips = 1, .layer = 1},
                         {.image = v->images[2], .after = vk::layout_transfer_dst},
                         {.image = v->images[1], .after = vk::layout_transfer_dst, .mip = 1}});
    const auto value = [](u32 image, u32 mip, u32 layer) { return 1 + image * 8 + mip * 2 + layer; };
    for (u32 image = 0; image < 3; ++image) {
        for (u32 mip = 0; mip < kMips; ++mip) {
            for (u32 layer = 0; layer < kLayers; ++layer) {
                v->clear(command, v->images[image], vk::layout_transfer_dst, mip, layer,
                         static_cast<float>(value(image, mip, layer)) / 255.0f);
            }
        }
    }
    v->barrier(command, {{.image = v->images[0], .before = vk::layout_transfer_dst, .after = vk::layout_transfer_src},
                         {.image = v->images[1], .before = vk::layout_transfer_dst, .after = vk::layout_transfer_src},
                         {.image = v->images[2], .before = vk::layout_transfer_dst, .after = vk::layout_transfer_src}});
    u64 offset = 0;
    for (u32 image = 0; image < 3; ++image) {
        for (u32 mip = 0; mip < kMips; ++mip) {
            for (u32 layer = 0; layer < kLayers; ++layer) {
                v->read_back(command, v->images[image], vk::layout_transfer_src, mip, layer, offset);
                offset += kSize * kSize * 4;
            }
        }
    }
    ASSERT_EQ(v->end(command), 0u);
    v->submit_and_wait(command);
    offset = 0;
    for (u32 image = 0; image < 3; ++image) {
        for (u32 mip = 0; mip < kMips; ++mip) {
            for (u32 layer = 0; layer < kLayers; ++layer) {
                EXPECT_EQ(v->pixel(offset), value(image, mip, layer) * 0x01010101u) << image << " " << mip << " " << layer;
                offset += kSize * kSize * 4;
            }
        }
    }
}

TEST_P(VulkanBarriers, EveryElementIsChecked) {
    const Arrays a = arrays();
    ASSERT_TRUE(accepted(a));
    ASSERT_TRUE(accepted(a, 0, 0, 0));
    struct Case {
        const char* what;
        std::function<void(GuestAddr memory, GuestAddr buffer, GuestAddr image)> spoil;
    };
    const bool wide = GetParam();
    const GuestAddr range = vk::ImageMemoryBarrier_subresourceRange(wide);
    const std::vector<Case> cases = {
        {"memory sType", [&](GuestAddr m, GuestAddr, GuestAddr) { v->put(m, vk::MemoryBarrier_sType, 1); }},
        {"memory pNext", [&](GuestAddr m, GuestAddr, GuestAddr) { v->put(m, vk::MemoryBarrier_pNext, 0x10); }},
        {"memory source access",
         [&](GuestAddr m, GuestAddr, GuestAddr) { v->put(m, vk::MemoryBarrier_srcAccessMask, 1u << 31); }},
        {"memory destination access",
         [&](GuestAddr m, GuestAddr, GuestAddr) { v->put(m, vk::MemoryBarrier_dstAccessMask, 1u << 31); }},
        {"buffer sType", [&](GuestAddr, GuestAddr b, GuestAddr) { v->put(b, vk::BufferMemoryBarrier_sType, 1); }},
        {"buffer families",
         [&](GuestAddr, GuestAddr b, GuestAddr) { v->put(b, vk::BufferMemoryBarrier_srcQueueFamilyIndex, 0); }},
        {"buffer handle",
         [&](GuestAddr, GuestAddr b, GuestAddr) { v->put_wide(b, vk::BufferMemoryBarrier_buffer, 0x1234); }},
        {"buffer offset",
         [&](GuestAddr, GuestAddr b, GuestAddr) { v->put_wide(b, vk::BufferMemoryBarrier_offset, kReadback); }},
        {"buffer offset above 4 GB",
         [&](GuestAddr, GuestAddr b, GuestAddr) { v->put_wide(b, vk::BufferMemoryBarrier_offset, u64{1} << 32); }},
        {"buffer size",
         [&](GuestAddr, GuestAddr b, GuestAddr) { v->put_wide(b, vk::BufferMemoryBarrier_size_member, 0); }},
        {"image sType", [&](GuestAddr, GuestAddr, GuestAddr i) { v->put(i, vk::ImageMemoryBarrier_sType, 1); }},
        {"image pNext", [&](GuestAddr, GuestAddr, GuestAddr i) { v->put(i, vk::ImageMemoryBarrier_pNext, 0x10); }},
        {"image handle",
         [&](GuestAddr, GuestAddr, GuestAddr i) { v->put_wide(i, vk::ImageMemoryBarrier_image, 0x1234); }},
        {"image new layout",
         [&](GuestAddr, GuestAddr, GuestAddr i) {
             v->put(i, vk::ImageMemoryBarrier_newLayout, vk::layout_undefined);
         }},
        {"image layout's usage",
         [&](GuestAddr, GuestAddr, GuestAddr i) {
             v->put(i, vk::ImageMemoryBarrier_newLayout, vk::layout_shader_read);
         }},
        {"image families",
         [&](GuestAddr, GuestAddr, GuestAddr i) { v->put(i, vk::ImageMemoryBarrier_dstQueueFamilyIndex, 0); }},
        {"image aspect",
         [&](GuestAddr, GuestAddr, GuestAddr i) {
             v->put(i + range, vk::ImageSubresourceRange_aspectMask, vk::aspect_depth);
         }},
        {"image mip",
         [&](GuestAddr, GuestAddr, GuestAddr i) { v->put(i + range, vk::ImageSubresourceRange_baseMipLevel, kMips); }},
        {"image mips",
         [&](GuestAddr, GuestAddr, GuestAddr i) { v->put(i + range, vk::ImageSubresourceRange_levelCount, kMips + 1); }},
        {"image layers",
         [&](GuestAddr, GuestAddr, GuestAddr i) { v->put(i + range, vk::ImageSubresourceRange_layerCount, kLayers + 1); }},
    };
    for (const u32 element : {0u, 2u}) {
        for (const Case& c : cases) {
            fill(a);
            c.spoil(a.memories + element * v->memory_stride(), a.buffers + element * v->buffer_stride(),
                    a.images + element * v->image_stride());
            EXPECT_FALSE(accepted(a)) << c.what << " of element " << element;
        }
    }
    fill(a);
    EXPECT_TRUE(accepted(a));
}

// The arrays need not lie in one mapping, and one that runs into memory that is
// not there is refused whatever its count says.
TEST_P(VulkanBarriers, ArraysAcrossMappings) {
    constexpr usize kPage = 0x10000;
    constexpr GuestAddr kFirst = 0xB000000, kSecond = kFirst + kPage, kEnd = kSecond + kPage;
    auto& memory = v->guest.memory;
    ASSERT_TRUE(memory.map_region(kFirst, kPage, MemoryProtection::ReadWrite).is_ok());
    ASSERT_TRUE(memory.map_region(kSecond, kPage, MemoryProtection::ReadWrite).is_ok());
    for (const u32 kind : {0u, 1u, 2u}) {
        const usize stride = kind == 0 ? v->memory_stride() : kind == 1 ? v->buffer_stride() : v->image_stride();
        for (const GuestAddr boundary : {kSecond, kEnd}) {
            for (const usize inside : {stride, stride + 4, 2 * stride + 8}) {
                // Elements 0..2, of which `inside` bytes lie before the boundary.
                const GuestAddr at = boundary - inside;
                const u32 whole = boundary == kEnd ? static_cast<u32>(inside / stride) : 3;
                for (u32 i = 0; i < whole; ++i) {
                    const GuestAddr element = at + i * stride;
                    if (kind == 0) v->put_memory(element, vk::access_transfer_write, vk::access_transfer_read);
                    else if (kind == 1) v->put_buffer(element, v->readback, 0, kWhole);
                    else v->put_image(element, {.image = v->images[i]});
                }
                const auto takes = [&](u32 count) {
                    return accepted({at, at, at}, kind == 0 ? count : 0, kind == 1 ? count : 0, kind == 2 ? count : 0);
                };
                EXPECT_TRUE(takes(whole)) << kind << " " << boundary << " " << inside;
                if (boundary == kEnd) {
                    EXPECT_FALSE(takes(whole + 1)) << kind << " " << inside;
                    EXPECT_FALSE(takes(~0u)) << kind << " " << inside;
                }
            }
        }
        EXPECT_FALSE(accepted({0, 0, 0}, kind == 0, kind == 1, kind == 2)) << kind;
    }
}

INSTANTIATE_TEST_SUITE_P(Guests, VulkanBarriers, ::testing::Bool(),
                         [](const auto& param) { return param.param ? "x64" : "x86"; });

[[nodiscard]] double thread_ns() {
    timespec now{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &now);
    return static_cast<double>(now.tv_sec) * 1e9 + static_cast<double>(now.tv_nsec);
}

TEST(VulkanBarrierCost, Record) {
    if (!::vitreo::graphics::MetalDevice::instance().available()) GTEST_SKIP() << "no Metal device";
    const char* const asked = std::getenv("VITREO_VULKAN_BARRIER_BENCH");
    const u32 rounds = asked != nullptr ? static_cast<u32>(std::strtoul(asked, nullptr, 10)) : 3;
    constexpr u32 kCalls = 64;
    BarrierGuest v(true);
    const GuestAddr memories = v.caller.scratch(v.memory_stride()), buffers = v.caller.scratch(4 * v.buffer_stride()),
                    images = v.caller.scratch(8 * v.image_stride());
    v.put_memory(memories, vk::access_transfer_write, vk::access_transfer_read);
    for (u32 i = 0; i < 4; ++i) v.put_buffer(buffers + i * v.buffer_stride(), v.readback, i * 256, 256);
    for (u32 i = 0; i < 8; ++i) {
        v.put_image(images + i * v.image_stride(),
                    {.image = v.images[i], .before = vk::layout_general, .mips = 1, .layers = 1});
    }
    struct Shape {
        const char* name;
        u32 memories, buffers, images;
    };
    const u64 command = v.guest.command_buffers(v.guest.main(), v.command_pool, 1)[0];
    for (const Shape& shape : {Shape{"1 memory", 1, 0, 0}, Shape{"4 buffers", 0, 4, 0}, Shape{"1 image", 0, 0, 1},
                               Shape{"2 images", 0, 0, 2}, Shape{"8 images", 0, 0, 8}}) {
        std::vector<double> costs;
        for (u32 round = 0; round < rounds; ++round) {
            v.begin_again(command);
            const double start = thread_ns();
            for (u32 i = 0; i < kCalls; ++i) {
                v.barrier(command, shape.memories, memories, shape.buffers, buffers, shape.images, images);
            }
            costs.push_back((thread_ns() - start) / kCalls);
            ASSERT_EQ(v.end(command), 0u) << shape.name;
        }
        std::nth_element(costs.begin(), costs.begin() + static_cast<std::ptrdiff_t>(costs.size() / 2), costs.end());
        if (asked != nullptr) std::printf("[ vulkan  ] barrier, %s: %.0f ns\n", shape.name, costs[costs.size() / 2]);
    }
}

}  // namespace
}  // namespace vitreo::test
