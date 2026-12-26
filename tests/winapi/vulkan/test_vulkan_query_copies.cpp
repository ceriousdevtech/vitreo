// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_vulkan_query_copies.cpp
/// @brief vkCmdCopyQueryPoolResults against what the GPU and the host do with
/// the destination, for x86 and x64 guests (Vulkan spec "Copying Query Pool
/// Results": the copy executes in submission order, as a transfer write).
///
/// The host writes the results. Where the GPU may use them afterwards it waits
/// for that; where it cannot, it must not wait. QueryCopyCost compares the two:
/// with
///   VITREO_VULKAN_QUERY_COPY_BENCH=<frames>
/// it prints the frame times, otherwise it runs a few frames as a test.

#include "vulkan_guest.hpp"

#include <graphics/contracts/backend_device.hpp>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>

namespace vitreo::test {
namespace {

using VM = VulkanManager;
using Handle = GuestCaller::Handle;

#define REQUIRE_METAL() \
    if (!::vitreo::graphics::MetalDevice::instance().available()) GTEST_SKIP() << "no Metal device"

constexpr u64 kBytes = 4096;
constexpr u32 kQueries = 64;
constexpr u32 kFlags = vk::query_result_64 | vk::query_result_availability | vk::query_result_wait;
constexpr u32 kUsage = vk::buffer_transfer_src | vk::buffer_transfer_dst | vk::buffer_storage_usage |
                       vk::buffer_vertex_usage;
constexpr u64 kMark = 0xEEEEEEEEEEEEEEEEull;

class VulkanQueryCopies : public ::testing::TestWithParam<bool> {
protected:
    void SetUp() override {
        REQUIRE_METAL();
        guest = std::make_unique<VulkanGuest>(0);
        caller = std::make_unique<GuestCaller>(*guest, GetParam());
        memory = guest->host_memory(16 * kBytes, mapped);
        std::memset(host(0), 0xEE, 16 * kBytes);
        results = guest->buffer(kBytes, kUsage, memory, 0);
        other = guest->buffer(kBytes, kUsage, memory, kBytes);
        GuestThread& g = guest->main();
        const usize mark = g.mark();
        const GuestAddr info = g.scratch(0x20);
        g.put32(info, vk::QueryPoolCreateInfo_type);
        g.put32(info + at64(vk::QueryPoolCreateInfo_queryType), vk::query_type_timestamp);
        g.put32(info + at64(vk::QueryPoolCreateInfo_queryCount), kQueries);
        queries = guest->create(&VM::impl_vkCreateQueryPool, info);
        g.rewind(mark);
        command_pool = guest->command_pool(2);
        fence = guest->fence(false);
        busy = ::vitreo::graphics::MetalDevice::instance().create_fence(0);
        ASSERT_NE(busy, nullptr);
    }
    void TearDown() override {
        if (busy) (void)busy->signal_cpu(~u64{0} >> 1);  // whatever still waits
        if (guest) (void)guest->wait_idle(guest->main());
    }

    [[nodiscard]] Byte* host(u64 offset) const {
        return const_cast<Byte*>(guest->memory.host_ptr(mapped + offset, 8));
    }
    [[nodiscard]] u64 word(u64 offset) const {
        u64 value = 0;
        std::memcpy(&value, host(offset), 8);
        return value;
    }
    [[nodiscard]] u64 stops() const { return guest->manager.query_result_stops_for_test(); }

    // --- Recording ---------------------------------------------------------
    template <class Method>
    u32 call(Method method, std::initializer_list<GuestCaller::Arg> args) { return caller->call(method, args); }
    u64 begin(u32 flags = vk::command_one_time, bool secondary = false) {
        const u64 command = guest->command_buffers(guest->main(), command_pool, 1, secondary)[0];
        const bool wide = caller->wide();
        const GuestAddr info = caller->scratch(0x20), inheritance = caller->scratch(0x40);
        caller->put32(info, vk::CommandBufferBeginInfo_type);
        caller->put32(info + vk::CommandBufferBeginInfo_flags(wide), flags);
        caller->put32(inheritance, vk::CommandBufferInheritanceInfo_type);
        caller->pointer(info + vk::CommandBufferBeginInfo_pInheritanceInfo(wide), inheritance);
        EXPECT_EQ(call(&VM::impl_vkBeginCommandBuffer, {command, info}), 0u);
        return command;
    }
    void end(u64 command) { EXPECT_EQ(call(&VM::impl_vkEndCommandBuffer, {command}), 0u); }
    void timestamp(u64 command, u32 query) {
        call(&VM::impl_vkCmdResetQueryPool, {command, Handle{queries}, u64{query}, u64{1}});
        call(&VM::impl_vkCmdWriteTimestamp, {command, u64{vk::stage_bottom}, Handle{queries}, u64{query}});
    }
    void copy_results(u64 command, u32 query, u64 into, u64 offset, u32 count = 1, u64 stride = 16) {
        call(&VM::impl_vkCmdCopyQueryPoolResults, {command, Handle{queries}, u64{query}, u64{count}, Handle{into},
                                                   Handle{offset}, Handle{stride}, u64{kFlags}});
    }
    void timestamp_to(u64 command, u32 query, u64 into, u64 offset) {
        timestamp(command, query);
        copy_results(command, query, into, offset);
    }
    void copy_buffer(u64 command, u64 from, u64 to, u64 source, u64 destination, u64 bytes = 16) {
        const GuestAddr region = caller->scratch(24);
        caller->put64(region, source);
        caller->put64(region + 8, destination);
        caller->put64(region + 16, bytes);
        call(&VM::impl_vkCmdCopyBuffer, {command, Handle{from}, Handle{to}, u64{1}, region});
    }
    void fill(u64 command, u64 buffer, u64 offset, u64 bytes, u32 value) {
        call(&VM::impl_vkCmdFillBuffer, {command, Handle{buffer}, Handle{offset}, Handle{bytes}, u64{value}});
    }
    void barrier(u64 command, u64 buffer, u32 to_stage, u32 to_access) {
        const bool wide = caller->wide();
        const GuestAddr info = caller->scratch(0x40);
        caller->put32(info, vk::BufferMemoryBarrier_type);
        caller->put32(info + vk::BufferMemoryBarrier_srcAccessMask(wide), vk::access_transfer_write);
        caller->put32(info + vk::BufferMemoryBarrier_dstAccessMask(wide), to_access);
        caller->put32(info + vk::BufferMemoryBarrier_srcQueueFamilyIndex(wide), vk::queue_ignored);
        caller->put32(info + vk::BufferMemoryBarrier_dstQueueFamilyIndex(wide), vk::queue_ignored);
        caller->put64(info + vk::BufferMemoryBarrier_buffer(wide), buffer);
        caller->put64(info + vk::BufferMemoryBarrier_size_member(wide), kWhole);
        call(&VM::impl_vkCmdPipelineBarrier, {command, u64{vk::stage_transfer}, u64{to_stage}, u64{0}, u64{0}, u64{0},
                                              u64{1}, info, u64{0}, u64{0}});
    }

    // --- Submission ----------------------------------------------------------
    /// From here on the GPU starts nothing until release_gpu().
    void hold_gpu() { ASSERT_TRUE(busy->wait_gpu(++held)); }
    void release_gpu() { ASSERT_TRUE(busy->signal_cpu(held)); }
    void submit(std::initializer_list<u64> commands, u64 signal = 0) {
        EXPECT_EQ(guest->submit(guest->main(), std::span(commands.begin(), commands.size()), signal), 0u);
    }
    void submit_and_wait(std::initializer_list<u64> commands) {
        submit(commands, fence);
        EXPECT_EQ(guest->wait(guest->main(), fence), 0u);
        EXPECT_EQ(guest->reset(guest->main(), fence), 0u);
    }
    /// An available timestamp lies at `offset` of the memory.
    void expect_result(u64 offset) const {
        EXPECT_NE(word(offset), kMark) << offset;
        EXPECT_NE(word(offset), 0u) << offset;
        EXPECT_EQ(word(offset + 8), 1u) << offset;
    }

    static constexpr u64 kWhole = ~u64{0};
    std::unique_ptr<VulkanGuest> guest;
    std::unique_ptr<GuestCaller> caller;
    std::shared_ptr<::vitreo::graphics::BackendFence> busy;
    u64 held{0};
    u64 memory{0}, results{0}, other{0}, queries{0}, command_pool{0}, fence{0};
    GuestAddr mapped{0};
};

// The host finds the results once the fence signals, and the GPU never waits:
// a barrier towards the host is no use of the buffer.
TEST_P(VulkanQueryCopies, ResultsOnlyTheHostReadsDoNotStopTheGpu) {
    for (u32 round = 0; round < 3; ++round) {
        std::memset(host(0), 0xEE, 2 * kBytes);
        const u64 first = begin();
        timestamp_to(first, 0, results, 0);
        barrier(first, results, vk::stage_host, vk::access_host_read);
        timestamp_to(first, 1, results, 32);
        fill(first, other, 0, 64, 0x01010101u * (round + 1));
        end(first);
        const u64 second = begin();
        timestamp_to(second, 2, results, 64);
        end(second);
        submit_and_wait({first, second});
        for (const u64 at : {0, 32, 64}) expect_result(at);
        EXPECT_LE(word(0), word(32));
        EXPECT_LE(word(32), word(64));
        // Between the queries nothing is written.
        EXPECT_EQ(word(16), kMark);
        EXPECT_EQ(word(48), kMark);
        EXPECT_EQ(word(kBytes), 0x0101010101010101ull * (round + 1));
    }
    EXPECT_EQ(stops(), 0u);
}

TEST_P(VulkanQueryCopies, SeveralQueriesKeepWhatLiesBetweenThem) {
    const u64 command = begin();
    for (u32 query = 0; query < 4; ++query) timestamp(command, query);
    copy_results(command, 0, results, 64, 4, 48);
    end(command);
    submit_and_wait({command});
    for (u32 query = 0; query < 4; ++query) {
        expect_result(64 + query * 48);
        for (u32 gap = 16; gap < 48; gap += 8) EXPECT_EQ(word(64 + query * 48 + gap), kMark) << query << " " << gap;
    }
    EXPECT_EQ(word(56), kMark);
    EXPECT_EQ(stops(), 0u);
}

// A copy out of the buffer sees the results: in the same command buffer, the
// next one, and a submission made while the first has not run.
TEST_P(VulkanQueryCopies, ALaterCopyReadsTheResults) {
    const u64 same = begin();
    timestamp_to(same, 0, results, 0);
    copy_buffer(same, results, other, 0, 0);
    end(same);
    submit_and_wait({same});
    expect_result(kBytes);
    EXPECT_EQ(word(kBytes), word(0));
    EXPECT_EQ(stops(), 1u);

    const u64 writes = begin(), reads = begin();
    timestamp_to(writes, 1, results, 32);
    end(writes);
    copy_buffer(reads, results, other, 32, 32);
    end(reads);
    submit_and_wait({writes, reads});
    expect_result(kBytes + 32);
    EXPECT_EQ(word(kBytes + 32), word(32));
    EXPECT_EQ(stops(), 2u);

    const u64 earlier = begin(), later = begin();
    timestamp_to(earlier, 2, results, 64);
    end(earlier);
    copy_buffer(later, results, other, 64, 64);
    end(later);
    hold_gpu();
    submit({earlier});
    submit({later}, fence);
    EXPECT_TRUE(guest->manager.queue_submitted_for_test(std::chrono::milliseconds(2000)));
    EXPECT_EQ(word(kBytes + 64), kMark);
    release_gpu();
    EXPECT_EQ(guest->wait(guest->main(), fence), 0u);
    expect_result(kBytes + 64);
    EXPECT_EQ(word(kBytes + 64), word(64));
    EXPECT_EQ(stops(), 3u);

    // Once the results are written there is nothing to wait for.
    EXPECT_EQ(guest->reset(guest->main(), fence), 0u);
    const u64 after = begin();
    copy_buffer(after, results, other, 0, 128);
    end(after);
    submit_and_wait({after});
    EXPECT_EQ(word(kBytes + 128), word(0));
    EXPECT_EQ(stops(), 3u);
}

// Only the bytes a copy wrote make a later command wait.
TEST_P(VulkanQueryCopies, OtherBytesOfTheBufferAreFree) {
    const u64 command = begin();
    timestamp_to(command, 0, results, 0);
    fill(command, results, 16, 16, 0x22222222u);
    copy_buffer(command, other, results, 0, 32);
    end(command);
    std::memset(host(kBytes), 0x33, 16);
    submit_and_wait({command});
    expect_result(0);
    EXPECT_EQ(word(16), 0x2222222222222222ull);
    EXPECT_EQ(word(32), 0x3333333333333333ull);
    EXPECT_EQ(stops(), 0u);
}

// A write recorded after the copy comes after it.
TEST_P(VulkanQueryCopies, ALaterWriteIsNotOverwritten) {
    const u64 command = begin();
    timestamp_to(command, 0, results, 0);
    fill(command, results, 0, 16, 0x55555555u);
    end(command);
    submit_and_wait({command});
    EXPECT_EQ(word(0), 0x5555555555555555ull);
    EXPECT_EQ(word(8), 0x5555555555555555ull);
    EXPECT_EQ(stops(), 1u);
}

// Another buffer on the same memory names the same bytes, whether it was bound
// before the copy was recorded or after.
TEST_P(VulkanQueryCopies, ABufferOnTheSameMemoryReadsTheResults) {
    const u64 before = guest->buffer(kBytes, kUsage, memory, 0);
    const u64 command = begin();
    timestamp_to(command, 0, results, 256);
    copy_buffer(command, before, other, 256, 0);
    timestamp_to(command, 1, results, 512);
    const u64 after = guest->buffer(kBytes / 2, kUsage, memory, 256);
    copy_buffer(command, after, other, 256, 32);
    end(command);
    submit_and_wait({command});
    expect_result(kBytes);
    expect_result(kBytes + 32);
    EXPECT_EQ(word(kBytes), word(256));
    EXPECT_EQ(word(kBytes + 32), word(512));
    EXPECT_EQ(stops(), 2u);
    // One that shares no byte with it does not matter.
    const u64 apart = guest->buffer(256, kUsage, memory, 2 * kBytes);
    const u64 next = begin();
    timestamp_to(next, 2, results, 0);
    copy_buffer(next, apart, other, 0, 64);
    end(next);
    submit_and_wait({next});
    EXPECT_EQ(stops(), 2u);
}

// A shader reads the results through a descriptor no command names.
TEST_P(VulkanQueryCopies, AShaderReadsTheResults) {
    const GuestBinding bindings[] = {{0, vk::descriptor_storage_buffer, 1, vk::shader_stage_compute},
                                     {1, vk::descriptor_storage_buffer, 1, vk::shader_stage_compute}};
    const u64 set_layout = guest->set_layout(bindings);
    const u64 layout = guest->pipeline_layout({set_layout}, 0, 0);
    const u64 pipeline = guest->compute_pipeline(
        guest->shader("#version 450\n"
                      "layout(set = 0, binding = 0) readonly buffer In { uvec4 from; };\n"
                      "layout(set = 0, binding = 1) writeonly buffer Out { uvec4 to; };\n"
                      "void main() { to = from; }\n",
                      ::vitreo::graphics::ShaderStage::Compute),
        layout);
    const u64 pool = guest->descriptor_pool(1, {{vk::descriptor_storage_buffer, 2}});
    const bool wide = caller->wide();
    const GuestAddr allocate = caller->scratch(0x30), list = caller->scratch(8), out = caller->scratch(8);
    caller->put32(allocate, vk::DescriptorSetAllocateInfo_type);
    caller->put64(allocate + vk::DescriptorSetAllocateInfo_descriptorPool(wide), pool);
    caller->put32(allocate + vk::DescriptorSetAllocateInfo_descriptorSetCount(wide), 1);
    caller->pointer(allocate + vk::DescriptorSetAllocateInfo_pSetLayouts(wide), list);
    caller->put64(list, set_layout);
    ASSERT_EQ(call(&VM::impl_vkAllocateDescriptorSets, {guest->device, allocate, out}), 0u);
    u64 set = 0;
    std::memcpy(&set, caller->host(out), 8);
    const auto write = [&](u32 binding, u64 buffer) {
        const GuestAddr info = caller->scratch(0x20), update = caller->scratch(0x50);
        caller->put64(info, buffer);
        caller->put64(info + vk::DescriptorBufferInfo_range(wide), kWhole);
        caller->put32(update, vk::WriteDescriptorSet_type);
        caller->put64(update + vk::WriteDescriptorSet_dstSet(wide), set);
        caller->put32(update + vk::WriteDescriptorSet_dstBinding(wide), binding);
        caller->put32(update + vk::WriteDescriptorSet_descriptorCount(wide), 1);
        caller->put32(update + vk::WriteDescriptorSet_descriptorType(wide), vk::descriptor_storage_buffer);
        caller->pointer(update + vk::WriteDescriptorSet_pBufferInfo(wide), info);
        call(&VM::impl_vkUpdateDescriptorSets, {guest->device, u64{1}, update, u64{0}, u64{0}});
    };
    write(1, other);
    // `other` is in a descriptor, the results are not: nothing waits.
    const u64 alone = begin();
    timestamp_to(alone, 0, results, 0);
    end(alone);
    submit_and_wait({alone});
    EXPECT_EQ(stops(), 0u);

    write(0, results);
    const u64 command = begin();
    timestamp_to(command, 1, results, 0);
    barrier(command, results, vk::stage_compute, vk::access_shader_read);
    call(&VM::impl_vkCmdBindPipeline, {command, u64{vk::bind_compute}, Handle{pipeline}});
    const GuestAddr sets = caller->scratch(8);
    caller->put64(sets, set);
    call(&VM::impl_vkCmdBindDescriptorSets,
         {command, u64{vk::bind_compute}, Handle{layout}, u64{0}, u64{1}, sets, u64{0}, u64{0}});
    call(&VM::impl_vkCmdDispatch, {command, u64{1}, u64{1}, u64{1}});
    end(command);
    submit_and_wait({command});
    expect_result(kBytes);
    EXPECT_EQ(word(kBytes), word(0));
    EXPECT_EQ(stops(), 1u);
}

// An address the application has asked for may be anywhere.
TEST_P(VulkanQueryCopies, ABufferWithAnAddressStopsTheGpu) {
    GuestAddr at = 0;
    const u64 addressed = guest->host_memory(kBytes, at, vk::memory_allocate_device_address);
    const u64 buffer = guest->buffer(kBytes, kUsage | vk::buffer_device_address_usage, addressed, 0);
    const auto submit_copy = [&](u32 query) {
        const u64 command = begin();
        timestamp_to(command, query, buffer, 0);
        end(command);
        submit_and_wait({command});
    };
    submit_copy(0);
    EXPECT_EQ(stops(), 0u);
    const GuestAddr info = caller->scratch(0x20);
    caller->put32(info, vk::BufferDeviceAddressInfo_type);
    caller->put64(info + vk::BufferDeviceAddressInfo_buffer(caller->wide()), buffer);
    call(&VM::impl_vkGetBufferDeviceAddress, {guest->device, info});
    submit_copy(1);
    EXPECT_EQ(stops(), 1u);
}

// So may an image that shares the memory.
TEST_P(VulkanQueryCopies, AnImageOnTheSameMemoryStopsTheGpu) {
    GuestAddr at = 0;
    const u64 shared = guest->host_memory(16 * kBytes, at);
    const u64 buffer = guest->buffer(kBytes, kUsage, shared, 0);
    const auto submit_copy = [&](u32 query) {
        const u64 command = begin();
        timestamp_to(command, query, buffer, 0);
        end(command);
        submit_and_wait({command});
    };
    submit_copy(0);
    EXPECT_EQ(stops(), 0u);
    GuestThread& g = guest->main();
    const usize mark = g.mark();
    const GuestAddr info = g.scratch(0x80);
    g.put32(info + at64(vk::ImageCreateInfo_sType), vk::ImageCreateInfo_type);
    g.put32(info + at64(vk::ImageCreateInfo_imageType), vk::image_type_2d);
    g.put32(info + at64(vk::ImageCreateInfo_format), vk::vkformat_r8g8b8a8_unorm);
    for (u32 axis = 0; axis < 3; ++axis) g.put32(info + at64(vk::ImageCreateInfo_extent) + 4 * axis, axis < 2 ? 16 : 1);
    g.put32(info + at64(vk::ImageCreateInfo_mipLevels), 1);
    g.put32(info + at64(vk::ImageCreateInfo_arrayLayers), 1);
    g.put32(info + at64(vk::ImageCreateInfo_samples), vk::sample_1);
    g.put32(info + at64(vk::ImageCreateInfo_tiling), vk::tiling_linear);
    g.put32(info + at64(vk::ImageCreateInfo_usage), vk::image_transfer_src);
    const u64 image = guest->create(&VM::impl_vkCreateImage, info);
    g.rewind(mark);
    ASSERT_EQ(g.call(&VM::impl_vkBindImageMemory, {guest->device, image, shared, 0}), 0u);
    submit_copy(1);
    EXPECT_EQ(stops(), 1u);
}

// A vertex buffer bound before the copy is read by the draws after it, also
// when the application binds the same one again.
TEST_P(VulkanQueryCopies, ABufferBoundBeforeTheCopyIsUsedAfterIt) {
    for (const bool again : {false, true}) {
        const u64 before = stops();
        const u64 command = begin();
        const GuestAddr buffers = caller->scratch(8), offsets = caller->scratch(8);
        caller->put64(buffers, results);
        const auto bind = [&] {
            call(&VM::impl_vkCmdBindVertexBuffers, {command, u64{0}, u64{1}, buffers, offsets});
        };
        bind();
        timestamp_to(command, 0, results, 0);
        if (again) bind();
        end(command);
        submit_and_wait({command});
        EXPECT_EQ(stops(), before + 1) << again;
    }
}

// In a secondary command buffer the copy is ordered as in a primary.
TEST_P(VulkanQueryCopies, SecondariesOrderTheirCopies) {
    const u64 inside = begin(vk::command_one_time, true);
    timestamp_to(inside, 0, results, 0);
    copy_buffer(inside, results, other, 0, 0);
    timestamp_to(inside, 1, results, 32);
    end(inside);
    const u64 primary = begin();
    const GuestAddr list = caller->scratch(8);
    caller->pointer(list, inside);
    call(&VM::impl_vkCmdExecuteCommands, {primary, u64{1}, list});
    copy_buffer(primary, results, other, 32, 32);
    timestamp_to(primary, 2, results, 64);
    end(primary);
    submit_and_wait({primary});
    for (const u64 at : {0, 32, 64}) expect_result(at);
    expect_result(kBytes);
    expect_result(kBytes + 32);
    EXPECT_EQ(word(kBytes), word(0));
    EXPECT_EQ(word(kBytes + 32), word(32));
    EXPECT_LE(word(0), word(32));
    EXPECT_LE(word(32), word(64));
    EXPECT_EQ(stops(), 2u);
}

// A command buffer that may run again while pending counts its queries anew:
// each run's results are written before the next run.
TEST_P(VulkanQueryCopies, EveryRunOfASimultaneousCommandBufferHasItsResults) {
    const u64 command = begin(vk::command_simultaneous);
    timestamp_to(command, 0, results, 0);
    end(command);
    const u64 keep_first = begin();
    copy_buffer(keep_first, results, other, 0, 0);
    end(keep_first);
    hold_gpu();
    submit({command});
    submit({keep_first});
    submit({command}, fence);
    EXPECT_TRUE(guest->manager.queue_submitted_for_test(std::chrono::milliseconds(2000)));
    release_gpu();
    EXPECT_EQ(guest->wait(guest->main(), fence), 0u);
    expect_result(0);
    expect_result(kBytes);
    EXPECT_LT(word(kBytes), word(0));
    EXPECT_GE(stops(), 2u);
}

// Memory the host cannot address: the copy goes through the GPU.
TEST_P(VulkanQueryCopies, PrivateMemoryReceivesTheResults) {
    const u64 device_memory = guest->allocate(kBytes, 0);
    const u64 hidden = guest->buffer(kBytes, kUsage, device_memory, 0);
    const u64 command = begin();
    fill(command, hidden, 0, 64, 0x77777777u);
    timestamp_to(command, 0, hidden, 16);
    copy_buffer(command, hidden, other, 0, 0, 64);
    end(command);
    submit_and_wait({command});
    EXPECT_EQ(word(kBytes), 0x7777777777777777ull);
    expect_result(kBytes + 16);
    EXPECT_EQ(word(kBytes + 32), 0x7777777777777777ull);
}

// More uses than the backend takes waits for in one submission.
TEST_P(VulkanQueryCopies, ManyStopsInOneSubmission) {
    constexpr u32 count = 140;
    const u64 command = begin();
    for (u32 i = 0; i < count; ++i) {
        timestamp_to(command, i % kQueries, results, 0);
        copy_buffer(command, results, other, 0, i * 16);
    }
    end(command);
    submit_and_wait({command});
    u64 previous = 0;
    for (u32 i = 0; i < count; ++i) {
        expect_result(kBytes + i * 16);
        EXPECT_GE(word(kBytes + i * 16), previous) << i;
        previous = word(kBytes + i * 16);
    }
}

INSTANTIATE_TEST_SUITE_P(Bitness, VulkanQueryCopies, ::testing::Bool(),
                         [](const auto& info) { return info.param ? "x64" : "x86"; });

[[nodiscard]] double median(std::vector<double> values) {
    const auto middle = values.begin() + static_cast<std::ptrdiff_t>(values.size() / 2);
    std::nth_element(values.begin(), middle, values.end());
    return *middle;
}

// Frames of ten command buffers that copy their results `copies` times, two in
// flight: the results' buffer is one only the host reads, or one a shader may
// reach, for which the GPU waits at every copy.
TEST(VulkanQueryCopyCost, Frame) {
    REQUIRE_METAL();
    const char* const asked = std::getenv("VITREO_VULKAN_QUERY_COPY_BENCH");
    const u32 frames = asked != nullptr ? static_cast<u32>(std::strtoul(asked, nullptr, 10)) : 6;
    constexpr u32 kCommands = 10, kInFlight = 2;
    // About half a millisecond a command buffer when it measures.
    const u32 groups = asked != nullptr ? 60000 : 1500;
    VulkanGuest v(0);
    GuestThread& g = v.main();
    GuestAddr mapped = 0;
    const u64 memory = v.host_memory(3 * kBytes, mapped);
    const u64 plain = v.buffer(kBytes, kUsage, memory, 0), reached = v.buffer(kBytes, kUsage, memory, kBytes);
    const u64 work = v.buffer(kBytes, kUsage, memory, 2 * kBytes);
    const GuestBinding bindings[] = {{0, vk::descriptor_storage_buffer, 1, vk::shader_stage_compute}};
    const u64 set_layout = v.set_layout(bindings), layout = v.pipeline_layout({set_layout}, 0, 0);
    const u64 pipeline = v.compute_pipeline(
        v.shader("#version 450\n"
                 "layout(local_size_x = 64) in;\n"
                 "layout(set = 0, binding = 0) buffer Work { float value[]; };\n"
                 "void main() {\n"
                 "    float x = float(gl_GlobalInvocationID.x);\n"
                 "    for (int i = 0; i < 64; ++i) x = sin(x) + 1.5;\n"
                 "    value[gl_LocalInvocationID.x] = x;\n"
                 "}\n",
                 ::vitreo::graphics::ShaderStage::Compute),
        layout);
    const u64 pool = v.descriptor_pool(2, {{vk::descriptor_storage_buffer, 2}});
    std::array<u64, 2> sets{};
    {
        const GuestAddr allocate = g.scratch(0x30), list = g.scratch(16), out = g.scratch(16);
        g.put32(allocate, vk::DescriptorSetAllocateInfo_type);
        g.put64(allocate + at64(vk::DescriptorSetAllocateInfo_descriptorPool), pool);
        g.put32(allocate + at64(vk::DescriptorSetAllocateInfo_descriptorSetCount), 2);
        g.put64(allocate + at64(vk::DescriptorSetAllocateInfo_pSetLayouts), list);
        g.put64(list, set_layout);
        g.put64(list + 8, set_layout);
        ASSERT_EQ(g.call(&VM::impl_vkAllocateDescriptorSets, {v.device, allocate, out}), 0u);
        for (u32 i = 0; i < 2; ++i) {
            sets[i] = g.get64(out + 8 * i);
            const GuestAddr info = g.scratch(0x20), update = g.scratch(0x50);
            g.put64(info, i == 0 ? work : reached);
            g.put64(info + at64(vk::DescriptorBufferInfo_range), ~u64{0});
            g.put32(update, vk::WriteDescriptorSet_type);
            g.put64(update + at64(vk::WriteDescriptorSet_dstSet), sets[i]);
            g.put32(update + at64(vk::WriteDescriptorSet_descriptorCount), 1);
            g.put32(update + at64(vk::WriteDescriptorSet_descriptorType), vk::descriptor_storage_buffer);
            g.put64(update + at64(vk::WriteDescriptorSet_pBufferInfo), info);
            g.call(&VM::impl_vkUpdateDescriptorSets, {v.device, 1, update, 0, 0});
        }
    }
    const GuestAddr query_info = g.scratch(0x20), bound = g.scratch(8);
    g.put32(query_info, vk::QueryPoolCreateInfo_type);
    g.put32(query_info + at64(vk::QueryPoolCreateInfo_queryType), vk::query_type_timestamp);
    g.put32(query_info + at64(vk::QueryPoolCreateInfo_queryCount), kInFlight * kCommands);
    const u64 queries = v.create(&VM::impl_vkCreateQueryPool, query_info);
    g.put64(bound, sets[0]);
    const u64 command_pool = v.command_pool(2);
    const auto commands = v.command_buffers(command_pool, kInFlight * kCommands);
    std::array<u64, kInFlight> fences{};
    for (auto& fence : fences) fence = v.fence(true);

    u32 frame = 0;
    const auto run = [&](u64 into, u32 copies) {
        const u32 slot = frame++ % kInFlight;
        EXPECT_EQ(v.wait(g, fences[slot]), 0u);
        EXPECT_EQ(v.reset(g, fences[slot]), 0u);
        const std::span mine(commands.data() + slot * kCommands, kCommands);
        for (u32 c = 0; c < kCommands; ++c) {
            const u64 command = mine[c];
            const u32 query = slot * kCommands + c;
            EXPECT_EQ(v.begin(g, command), 0u);
            g.call(&VM::impl_vkCmdBindPipeline, {command, vk::bind_compute, pipeline});
            g.call(&VM::impl_vkCmdBindDescriptorSets, {command, vk::bind_compute, layout, 0, 1, bound, 0, 0});
            g.call(&VM::impl_vkCmdDispatch, {command, groups, 1, 1});
            v.full_barrier(g, command);
            if (c < copies) {
                g.call(&VM::impl_vkCmdResetQueryPool, {command, queries, query, 1});
                g.call(&VM::impl_vkCmdWriteTimestamp, {command, vk::stage_bottom, queries, query});
                g.call(&VM::impl_vkCmdCopyQueryPoolResults, {command, queries, query, 1, into, query * 16, 16, kFlags});
            }
            EXPECT_EQ(g.call(&VM::impl_vkEndCommandBuffer, {command}), 0u);
        }
        EXPECT_EQ(v.submit(g, mine, fences[slot]), 0u);
    };
    const auto frame_ms = [&](u64 into, u32 copies) {
        for (u32 i = 0; i < 4; ++i) run(into, copies);
        const auto start = std::chrono::steady_clock::now();
        for (u32 i = 0; i < frames; ++i) run(into, copies);
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count() / frames;
    };
    for (const u32 copies : asked != nullptr ? std::vector<u32>{1, 2, 4, 8} : std::vector<u32>{2}) {
        std::vector<double> free, stopped;
        for (u32 round = 0; round < (asked != nullptr ? 7u : 1u); ++round) {
            const u64 at_start = v.manager.query_result_stops_for_test();
            free.push_back(frame_ms(plain, copies));
            EXPECT_EQ(v.wait_idle(g), 0u);
            EXPECT_EQ(v.manager.query_result_stops_for_test(), at_start);
            stopped.push_back(frame_ms(reached, copies));
            EXPECT_EQ(v.wait_idle(g), 0u);
            EXPECT_EQ(v.manager.query_result_stops_for_test(), at_start + u64{copies} * (frames + 4));
        }
        if (asked != nullptr) {
            std::printf("[ vulkan  ] %u query copies a frame: %.3f ms without stops, %.3f ms with (%.3f ms a stop)\n",
                        copies, median(free), median(stopped), (median(stopped) - median(free)) / copies);
        }
    }
}

}  // namespace
}  // namespace vitreo::test
