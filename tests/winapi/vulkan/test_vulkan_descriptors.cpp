// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_vulkan_descriptors.cpp
/// @brief Descriptor sets from vkUpdateDescriptorSets, its copies and update
/// templates to the words shaders read, for x86 and x64 guests (Vulkan spec
/// "Descriptor Set Updates", "Allocation of Descriptor Sets").
///
/// DescriptorCost has the shape of an engine that builds small sets on many
/// threads, one descriptor pool per thread and frame: it resets the pool, then
/// allocates each set and writes it once. With
///   VITREO_VULKAN_DESCRIPTOR_BENCH=<frames>
/// it prints the time per call (8 threads, 4,000 sets a frame); otherwise it
/// runs a few small frames as a test. RegisterCost is the same with layouts
/// numbered as a compiler numbers HLSL registers: every descriptor a binding of
/// its own, buffers, textures and samplers each in a range of numbers. WriteCost
/// is one thread's CPU time per descriptor, by type, everything in the caches:
///   VITREO_VULKAN_WRITE_BENCH=<rounds>

#include "vulkan_guest.hpp"

#include <graphics/contracts/backend_bindings.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <optional>
#include <set>
#include <thread>
#include <utility>
#include <vector>

#include <mach/mach_time.h>
#include <pthread.h>
#include <time.h>

namespace vitreo::test {
namespace {

using VM = VulkanManager;

#define REQUIRE_METAL() \
    if (!::vitreo::graphics::MetalDevice::instance().available()) GTEST_SKIP() << "no Metal device"

constexpr u64 kWhole = ~u64{0};

struct Buffer {
    u64 handle;
    u64 offset{0}, range{kWhole};
};
struct Image {
    u64 view;
    u32 layout{vk::layout_shader_read};
    u64 sampler{0};
};

/// One VkWriteDescriptorSet.
struct Write {
    u64 set;
    u32 binding, element, type;
    std::vector<Buffer> buffers{};
    std::vector<Image> images{};
    /// descriptorCount, when the arrays do not say it (a null pointer).
    u32 count{0};
    /// Buffer views.
    std::vector<u64> texels{};
};
struct Copy {
    u64 from;
    u32 from_binding, from_element;
    u64 to;
    u32 to_binding, to_element, count;
};

[[nodiscard]] double thread_ns() {
    timespec now{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &now);
    return static_cast<double>(now.tv_sec) * 1e9 + static_cast<double>(now.tv_nsec);
}

/// The descriptor calls of an x86 or an x64 program.
class Caller : public GuestCaller {
public:
    using GuestCaller::GuestCaller;

    std::vector<u64> allocate(u64 pool, std::span<const u64> layouts) {
        const usize mark = m_used;
        const GuestAddr info = scratch(0x30), list = scratch(layouts.size() * 8), out = scratch(layouts.size() * 8);
        put32(info, vk::DescriptorSetAllocateInfo_type);
        put64(info + vk::DescriptorSetAllocateInfo_descriptorPool(m_wide), pool);
        put32(info + vk::DescriptorSetAllocateInfo_descriptorSetCount(m_wide), static_cast<u32>(layouts.size()));
        pointer(info + vk::DescriptorSetAllocateInfo_pSetLayouts(m_wide), list);
        std::memcpy(host(list), layouts.data(), layouts.size_bytes());
        std::vector<u64> sets;
        if (call(&VM::impl_vkAllocateDescriptorSets, {v.device, info, out}) == 0) {
            sets.resize(layouts.size());
            std::memcpy(sets.data(), host(out), layouts.size_bytes());
        }
        m_used = mark;
        return sets;
    }
    u64 allocate(u64 pool, u64 layout) {
        const auto sets = allocate(pool, std::span(&layout, 1));
        return sets.empty() ? 0 : sets[0];
    }
    u32 reset(u64 pool) { return call(&VM::impl_vkResetDescriptorPool, {v.device, Handle{pool}, u64{0}}); }
    u32 free(u64 pool, u64 set) {
        const usize mark = m_used;
        const GuestAddr list = scratch(8);
        put64(list, set);
        const u32 result = call(&VM::impl_vkFreeDescriptorSets, {v.device, Handle{pool}, u64{1}, list});
        m_used = mark;
        return result;
    }

    /// The infos of @p write, back to back; 0 when it names none.
    GuestAddr infos(const Write& write) {
        if (!write.buffers.empty()) {
            const usize size = vk::DescriptorBufferInfo_size(m_wide);
            const GuestAddr list = scratch(write.buffers.size() * size);
            for (usize i = 0; i < write.buffers.size(); ++i) {
                put64(list + i * size, write.buffers[i].handle);
                put64(list + i * size + vk::DescriptorBufferInfo_offset(m_wide), write.buffers[i].offset);
                put64(list + i * size + vk::DescriptorBufferInfo_range(m_wide), write.buffers[i].range);
            }
            return list;
        }
        if (!write.texels.empty()) {
            const GuestAddr list = scratch(write.texels.size() * 8);
            std::memcpy(host(list), write.texels.data(), write.texels.size() * 8);
            return list;
        }
        if (write.images.empty()) return 0;
        const usize size = vk::DescriptorImageInfo_size(m_wide);
        const GuestAddr list = scratch(write.images.size() * size);
        for (usize i = 0; i < write.images.size(); ++i) {
            put64(list + i * size + vk::DescriptorImageInfo_sampler(m_wide), write.images[i].sampler);
            put64(list + i * size + vk::DescriptorImageInfo_imageView(m_wide), write.images[i].view);
            put32(list + i * size + vk::DescriptorImageInfo_imageLayout(m_wide), write.images[i].layout);
        }
        return list;
    }
    static u32 count_of(const Write& write) {
        return write.count != 0 ? write.count : static_cast<u32>(write.buffers.size() + write.images.size() + write.texels.size());
    }
    /// Which member of VkWriteDescriptorSet names the infos.
    [[nodiscard]] unsigned infos_member(const Write& write) const {
        return !write.texels.empty()    ? vk::WriteDescriptorSet_pTexelBufferView(m_wide)
               : !write.buffers.empty() ? vk::WriteDescriptorSet_pBufferInfo(m_wide)
                                        : vk::WriteDescriptorSet_pImageInfo(m_wide);
    }
    [[nodiscard]] unsigned info_size(const Write& write) const {
        return !write.texels.empty()    ? 8u
               : !write.buffers.empty() ? vk::DescriptorBufferInfo_size(m_wide)
                                        : vk::DescriptorImageInfo_size(m_wide);
    }
    void update(std::span<const Write> writes, std::span<const Copy> copies = {}) {
        const usize mark = m_used;
        const usize write_size = vk::WriteDescriptorSet_size(m_wide), copy_size = vk::CopyDescriptorSet_size(m_wide);
        const GuestAddr first = scratch(writes.size() * write_size + 8), copied = scratch(copies.size() * copy_size + 8);
        for (usize i = 0; i < writes.size(); ++i) {
            const Write& write = writes[i];
            const GuestAddr at = first + i * write_size;
            put32(at, vk::WriteDescriptorSet_type);
            put64(at + vk::WriteDescriptorSet_dstSet(m_wide), write.set);
            put32(at + vk::WriteDescriptorSet_dstBinding(m_wide), write.binding);
            put32(at + vk::WriteDescriptorSet_dstArrayElement(m_wide), write.element);
            put32(at + vk::WriteDescriptorSet_descriptorCount(m_wide), count_of(write));
            put32(at + vk::WriteDescriptorSet_descriptorType(m_wide), write.type);
            pointer(at + infos_member(write), infos(write));
        }
        for (usize i = 0; i < copies.size(); ++i) {
            const Copy& copy = copies[i];
            const GuestAddr at = copied + i * copy_size;
            put32(at, vk::CopyDescriptorSet_type);
            put64(at + vk::CopyDescriptorSet_srcSet(m_wide), copy.from);
            put32(at + vk::CopyDescriptorSet_srcBinding(m_wide), copy.from_binding);
            put32(at + vk::CopyDescriptorSet_srcArrayElement(m_wide), copy.from_element);
            put64(at + vk::CopyDescriptorSet_dstSet(m_wide), copy.to);
            put32(at + vk::CopyDescriptorSet_dstBinding(m_wide), copy.to_binding);
            put32(at + vk::CopyDescriptorSet_dstArrayElement(m_wide), copy.to_element);
            put32(at + vk::CopyDescriptorSet_descriptorCount(m_wide), copy.count);
        }
        const double start = thread_ns();
        for (u32 i = 0; i < m_repeat; ++i) {
            call(&VM::impl_vkUpdateDescriptorSets,
                 {v.device, u64{writes.size()}, writes.empty() ? 0 : first, u64{copies.size()}, copies.empty() ? 0 : copied});
        }
        m_took = thread_ns() - start;
        m_used = mark;
    }
    /// The CPU time of `calls` times the same update.
    double time_update(std::span<const Write> writes, u32 calls) {
        m_repeat = calls;
        update(writes);
        m_repeat = 1;
        return m_took;
    }
    void update(std::initializer_list<Write> writes) { update(std::span(writes.begin(), writes.size())); }
    void copy(std::initializer_list<Copy> copies) { update({}, std::span(copies.begin(), copies.size())); }

    /// The same writes through an update template of @p layout.
    void update_with_template(u64 layout, std::span<const Write> writes) {
        const usize mark = m_used, entry_size = vk::DescriptorUpdateTemplateEntry_size(m_wide);
        const GuestAddr info = scratch(0x60), entries = scratch(writes.size() * entry_size), out = scratch(8);
        const GuestAddr data = kBase + m_used;
        put32(info, vk::DescriptorUpdateTemplateCreateInfo_type);
        put32(info + vk::DescriptorUpdateTemplateCreateInfo_descriptorUpdateEntryCount(m_wide), static_cast<u32>(writes.size()));
        pointer(info + vk::DescriptorUpdateTemplateCreateInfo_pDescriptorUpdateEntries(m_wide), entries);
        put64(info + vk::DescriptorUpdateTemplateCreateInfo_descriptorSetLayout(m_wide), layout);
        for (usize i = 0; i < writes.size(); ++i) {
            const GuestAddr at = entries + i * entry_size, from = infos(writes[i]);
            put32(at + vk::DescriptorUpdateTemplateEntry_dstBinding(m_wide), writes[i].binding);
            put32(at + vk::DescriptorUpdateTemplateEntry_dstArrayElement(m_wide), writes[i].element);
            put32(at + vk::DescriptorUpdateTemplateEntry_descriptorCount(m_wide), count_of(writes[i]));
            put32(at + vk::DescriptorUpdateTemplateEntry_descriptorType(m_wide), writes[i].type);
            pointer(at + vk::DescriptorUpdateTemplateEntry_offset(m_wide), from == 0 ? 0 : from - data);
            pointer(at + vk::DescriptorUpdateTemplateEntry_stride(m_wide), info_size(writes[i]));
        }
        EXPECT_EQ(call(&VM::impl_vkCreateDescriptorUpdateTemplate, {v.device, info, u64{0}, out}), 0u);
        u64 handle = 0;
        std::memcpy(&handle, host(out), 8);
        call(&VM::impl_vkUpdateDescriptorSetWithTemplate, {v.device, Handle{writes[0].set}, Handle{handle}, data});
        call(&VM::impl_vkDestroyDescriptorUpdateTemplate, {v.device, Handle{handle}, u64{0}});
        m_used = mark;
    }

private:
    u32 m_repeat{1};
    double m_took{0};
};

/// The objects the sets below name.
class DescriptorSets : public ::testing::TestWithParam<bool> {
protected:
    void SetUp() override {
        REQUIRE_METAL();
        guest = std::make_unique<VulkanGuest>(0);
        caller = std::make_unique<Caller>(*guest, GetParam());
        VulkanGuest& v = *guest;
        GuestAddr mapped = 0;
        host_memory = v.host_memory(0x40000, mapped);
        constexpr u32 usage = vk::buffer_uniform_usage | vk::buffer_storage_usage;
        for (u32 i = 0; i < buffers.size(); ++i) buffers[i] = v.buffer(0x1000, usage, host_memory, i * 0x1000);
        device_memory = v.allocate(4ull << 20, 0);
        for (u32 i = 0; i < 4; ++i) {
            u64 view = 0;
            images[i] = v.image(4, vk::image_sampled | vk::image_storage | vk::image_transfer_dst, device_memory,
                                i * 0x10000ull, view);
            views[i] = view;
        }
        target = v.image(16, vk::image_color_attachment | vk::image_sampled, device_memory, 0x100000, target_view);
        sampler = v.sampler();
    }
    /// What slot `slot` of the set's argument buffer holds.
    [[nodiscard]] u64 word(u64 set, u32 slot) const {
        u64 value = 0;
        const void *owned = nullptr, *storage = nullptr;
        const auto* table = guest->manager.descriptor_table_for_test(set);
        EXPECT_NE(table, nullptr);
        if (table != nullptr) EXPECT_TRUE(table->slot_contents(slot, value, owned, storage));
        return value;
    }
    /// The texture the slot names to the draws that bind the set.
    [[nodiscard]] const void* named(u64 set, u32 slot) const {
        u64 value = 0;
        const void *owned = nullptr, *storage = nullptr;
        const auto* table = guest->manager.descriptor_table_for_test(set);
        EXPECT_NE(table, nullptr);
        if (table != nullptr) EXPECT_TRUE(table->slot_contents(slot, value, owned, storage));
        return owned;
    }
    [[nodiscard]] u32 size(u64 set, u32 slot) const {
        const auto* sizes = static_cast<const u32*>(guest->manager.descriptor_size_heap_for_test(set));
        EXPECT_NE(sizes, nullptr);
        return sizes == nullptr ? ~0u : sizes[slot];
    }
    /// `count` empty slots from `first` on.
    void expect_empty(u64 set, u32 first, u32 count) const {
        for (u32 slot = first; slot < first + count; ++slot) {
            EXPECT_EQ(word(set, slot), 0u) << "slot " << slot;
            EXPECT_EQ(named(set, slot), nullptr) << "slot " << slot;
            EXPECT_EQ(size(set, slot), 0u) << "slot " << slot;
        }
    }
    u64 pool(u32 sets, u32 flags = 0) {
        return guest->descriptor_pool(sets, {{vk::descriptor_uniform_buffer, 256},
                                             {vk::descriptor_uniform_buffer_dynamic, 256},
                                             {vk::descriptor_storage_buffer, 256},
                                             {vk::descriptor_sampled_image, 256},
                                             {vk::descriptor_storage_image, 256},
                                             {vk::descriptor_input_attachment, 256},
                                             {vk::descriptor_uniform_texel_buffer, 256},
                                             {vk::descriptor_storage_texel_buffer, 256},
                                             {vk::descriptor_combined_image_sampler, 256},
                                             {vk::descriptor_sampler, 256}}, flags);
    }
    u64 layout(std::initializer_list<GuestBinding> bindings) {
        return guest->set_layout(std::span(bindings.begin(), bindings.size()));
    }
    /// The word a view has in a sampled-image slot.
    u64 view_word(u64 view) {
        const u64 one = layout({{0, vk::descriptor_sampled_image, 1, vk::shader_stage_compute}});
        const u64 set = caller->allocate(pool(1), one);
        caller->update({{set, 0, 0, vk::descriptor_sampled_image, {}, {{view}}}});
        const u64 value = word(set, 0);
        EXPECT_NE(value, 0u);
        return value;
    }

    std::unique_ptr<VulkanGuest> guest;
    std::unique_ptr<Caller> caller;
    u64 host_memory{0}, device_memory{0}, target{0}, target_view{0}, sampler{0};
    std::array<u64, 6> buffers{};
    std::array<u64, 4> images{}, views{};
};
INSTANTIATE_TEST_SUITE_P(Abi, DescriptorSets, ::testing::Bool(),
                         [](const auto& info) { return info.param ? "x64" : "x86"; });

constexpr u32 kCompute = vk::shader_stage_compute;

TEST_P(DescriptorSets, AWriteChangesOnlyTheElementsItNames) {
    REQUIRE_METAL();
    const u64 one = layout({{0, vk::descriptor_sampled_image, 4, kCompute},
                            {1, vk::descriptor_storage_buffer, 3, kCompute},
                            {5, vk::descriptor_sampler, 1, kCompute}});
    const u64 set = caller->allocate(pool(1), one);
    ASSERT_NE(set, 0u);
    expect_empty(set, 0, 8);
    EXPECT_NE(word(set, 8), 0u) << "the address of the size array";
    caller->update({{set, 0, 1, vk::descriptor_sampled_image, {}, {{views[0]}, {views[1]}}},
                    {set, 1, 1, vk::descriptor_storage_buffer, {{buffers[0], 512, 256}}},
                    {set, 5, 0, vk::descriptor_sampler, {}, {{0, 0, sampler}}}});
    EXPECT_EQ(word(set, 1), view_word(views[0]));
    EXPECT_EQ(word(set, 2), view_word(views[1]));
    const u64 at_512 = word(set, 5), sampler_word = word(set, 7);
    EXPECT_NE(at_512, 0u);
    EXPECT_NE(sampler_word, 0u);
    EXPECT_EQ(size(set, 5), 256u);
    expect_empty(set, 0, 1);
    expect_empty(set, 3, 2);
    expect_empty(set, 6, 1);
    // One of them again, and one after a gap.
    caller->update({{set, 0, 2, vk::descriptor_sampled_image, {}, {{views[3], vk::layout_general}}},
                    {set, 1, 2, vk::descriptor_storage_buffer, {{buffers[0]}}}});
    EXPECT_EQ(word(set, 1), view_word(views[0]));
    EXPECT_EQ(word(set, 2), view_word(views[3]));
    EXPECT_EQ(word(set, 5), at_512);
    EXPECT_EQ(word(set, 6), at_512 - 512);
    EXPECT_EQ(size(set, 6), 0x1000u) << "VK_WHOLE_SIZE";
    EXPECT_EQ(word(set, 7), sampler_word);
    expect_empty(set, 3, 2);
}

/// "Consecutive binding updates": past a binding's end an update goes on at
/// element 0 of the next one, if that has the same type and stages.
TEST_P(DescriptorSets, AnUpdatePastABindingsEndGoesOnAtTheNext) {
    REQUIRE_METAL();
    const u64 one = layout({{0, vk::descriptor_uniform_buffer, 2, kCompute},
                            {1, vk::descriptor_uniform_buffer, 0, kCompute},
                            {2, vk::descriptor_uniform_buffer, 2, kCompute},
                            {3, vk::descriptor_uniform_buffer, 1, vk::shader_stage_vertex},
                            {4, vk::descriptor_storage_buffer, 1, vk::shader_stage_vertex}});
    const u64 sets = pool(3);
    for (const bool by_template : {false, true}) {
        const u64 set = caller->allocate(sets, one);
        const auto apply = [&](const Write& write) {
            if (by_template) caller->update_with_template(one, std::span(&write, 1));
            else caller->update({write});
        };
        apply({set, 0, 1, vk::descriptor_uniform_buffer, {{buffers[0], 0, 256}, {buffers[1], 256, 512}, {buffers[2]}}});
        expect_empty(set, 0, 1);
        EXPECT_NE(word(set, 1), 0u);
        EXPECT_EQ(word(set, 2), word(set, 1) + 0x1000 + 256);
        EXPECT_EQ(word(set, 3), word(set, 1) + 0x2000);
        EXPECT_EQ(size(set, 1), 256u);
        EXPECT_EQ(size(set, 2), 512u);
        EXPECT_EQ(size(set, 3), 0x1000u);
        expect_empty(set, 4, 2);
        // Binding 3 has other stages, binding 4 another type; nothing of such
        // an update is written.
        const u64 before = word(set, 3);
        apply({set, 2, 1, vk::descriptor_uniform_buffer, {{buffers[4]}, {buffers[5]}}});
        apply({set, 3, 0, vk::descriptor_uniform_buffer, {{buffers[4]}, {buffers[5]}}});
        EXPECT_EQ(word(set, 3), before);
        expect_empty(set, 4, 2);
        // An element past the binding's end.
        caller->update({{set, 4, 1, vk::descriptor_storage_buffer, {{buffers[4]}}}});
        expect_empty(set, 5, 1);
    }
}

/// An invalid write is refused alone and whole; the others of the call apply.
TEST_P(DescriptorSets, AnInvalidWriteChangesNothing) {
    REQUIRE_METAL();
    VulkanGuest& v = *guest;
    const u64 one = layout({{0, vk::descriptor_uniform_buffer, 3, kCompute},
                            {1, vk::descriptor_sampled_image, 2, kCompute},
                            {2, vk::descriptor_storage_image, 1, kCompute},
                            {3, vk::descriptor_combined_image_sampler, 1, kCompute}});
    const u64 sets = pool(1);
    u64 set = caller->allocate(sets, one);
    const u64 storage_only = v.buffer(0x1000, vk::buffer_storage_usage, host_memory, 0x10000);
    const u64 large = v.buffer(0x20000, vk::buffer_uniform_usage, host_memory, 0x20000);
    const u64 gone = v.image_view(images[0]);
    GuestThread& g = v.main();
    // A place given back and used again: the old handle names nothing.
    g.call(&VM::impl_vkDestroyImageView, {v.device, gone, 0});
    EXPECT_EQ(v.manager.image_view_count(), 5u);
    const u64 fresh = v.image_view(images[1]);
    EXPECT_NE(fresh, gone);
    // A buffer outlives its memory; one bound there and destroyed before is no bother.
    GuestAddr mapped = 0;
    const u64 freed = v.host_memory(0x10000, mapped);
    const u64 orphan = v.buffer(0x1000, vk::buffer_uniform_usage, freed, 0);
    g.call(&VM::impl_vkDestroyBuffer, {v.device, v.buffer(0x1000, vk::buffer_uniform_usage, freed, 0x1000), 0});
    caller->update({{set, 0, 0, vk::descriptor_uniform_buffer, {{orphan}}}});
    EXPECT_NE(word(set, 0), 0u);
    g.call(&VM::impl_vkFreeMemory, {v.device, freed, 0});
    caller->reset(sets);
    set = caller->allocate(sets, one);
    u64 depth_view = 0;
    v.image(16, vk::image_depth_attachment, device_memory, 0x200000, depth_view, vk::vkformat_d32_sfloat);
    const u32 uniform = vk::descriptor_uniform_buffer, sampled = vk::descriptor_sampled_image;
    const std::vector<Write> wrong = {
        {set, 0, 0, uniform, {{buffers[0]}, {buffers[1]}, {0}}},
        {set, 0, 0, uniform, {{buffers[0]}, {storage_only}}},
        {set, 0, 0, uniform, {{buffers[0], 128}}},
        {set, 0, 0, uniform, {{buffers[0], 0x1000}}},
        {set, 0, 0, uniform, {{buffers[0], 0, 0}}},
        {set, 0, 0, uniform, {{buffers[0], 256, 0x1000}}},
        {set, 0, 0, uniform, {{large}}},  // past maxUniformBufferRange
        {set, 0, 0, uniform, {{views[0]}}},
        {set, 0, 0, uniform, {}, {}, 1},  // no array
        {set, 0, 0, vk::descriptor_storage_buffer, {{buffers[0]}}},  // not the binding's type
        {set, 7, 0, uniform, {{buffers[0]}}},
        {set, 1, 0, sampled, {}, {{views[0]}, {gone}}},
        {set, 1, 0, sampled, {}, {{views[0]}, {depth_view}}},  // no sampled usage
        {set, 1, 0, sampled, {}, {{views[0], vk::layout_transfer_dst}}},
        {set, 1, 0, sampled, {}, {{buffers[0]}}},
        {set, 2, 0, vk::descriptor_storage_image, {}, {{views[0], vk::layout_shader_read}}},
        {set, 2, 0, vk::descriptor_storage_image, {}, {{target_view, vk::layout_general}}},
        {set, 3, 0, vk::descriptor_combined_image_sampler, {}, {{views[0], vk::layout_general, 0}}},
        {set, 3, 0, vk::descriptor_combined_image_sampler, {}, {{views[0], vk::layout_general, views[0]}}},
        {set ^ (u64{1} << 40), 0, 0, uniform, {{buffers[0]}}},
        {set, 0, 0, uniform, {{orphan}}},
    };
    for (usize i = 0; i < wrong.size(); ++i) {
        SCOPED_TRACE(i);
        caller->update(std::span(&wrong[i], 1));
        expect_empty(set, 0, 8);
    }
    std::vector<Write> mixed = {wrong[0], {set, 0, 2, uniform, {{buffers[2]}}}, wrong[11],
                                {set, 1, 1, sampled, {}, {{fresh}}}};
    caller->update(mixed);
    expect_empty(set, 0, 2);
    EXPECT_NE(word(set, 2), 0u);
    expect_empty(set, 3, 1);
    EXPECT_NE(word(set, 4), 0u);
    expect_empty(set, 5, 3);
}

/// Bindings have any numbers, in any order; a number between them, before the
/// first or past the last is no binding, and an update goes on only at the very
/// next number.
TEST_P(DescriptorSets, BindingsMayHaveAnyNumbers) {
    REQUIRE_METAL();
    const u32 uniform = vk::descriptor_uniform_buffer, sampled = vk::descriptor_sampled_image;
    constexpr u32 kLast = ~u32{0};
    const u64 one = layout({{kLast, uniform, 1, kCompute}, {200, vk::descriptor_sampler, 1, kCompute}, {33, sampled, 2, kCompute},
                            {5, uniform, 1, kCompute}, {34, sampled, 1, kCompute}, {36, sampled, 1, kCompute},
                            {0x12345, uniform, 1, kCompute}});
    const u64 sets = pool(2);
    for (const bool by_template : {false, true}) {
        const u64 set = caller->allocate(sets, one);
        ASSERT_NE(set, 0u);
        const auto apply = [&](const Write& write) {
            if (by_template) caller->update_with_template(one, std::span(&write, 1));
            else caller->update({write});
        };
        // Slots: 5, 33 (two), 34, 36, 200, 0x12345, the last.
        apply({set, kLast, 0, uniform, {{buffers[0], 256, 256}}});
        EXPECT_NE(word(set, 7), 0u);
        expect_empty(set, 0, 7);
        apply({set, 33, 1, sampled, {}, {{views[0]}, {views[1]}}});
        expect_empty(set, 0, 2);
        EXPECT_EQ(word(set, 2), view_word(views[0]));
        EXPECT_EQ(word(set, 3), view_word(views[1]));
        apply({set, 34, 0, sampled, {}, {{views[2]}}});
        EXPECT_EQ(word(set, 3), view_word(views[2]));
        apply({set, 0x12345, 0, uniform, {{buffers[0]}}});
        EXPECT_EQ(word(set, 6), word(set, 7) - 256);
        apply({set, 5, 0, uniform, {{buffers[0], 512}}});
        EXPECT_EQ(word(set, 0), word(set, 7) + 256);
        apply({set, 200, 0, vk::descriptor_sampler, {}, {{0, 0, sampler}}});
        EXPECT_NE(word(set, 5), 0u);
        expect_empty(set, 1, 1);
        expect_empty(set, 4, 1);
        if (by_template) continue;  // one with no such binding is not created
        for (const u32 none : {0u, 4u, 6u, 32u, 35u, 37u, 199u, 201u, 1023u, 1024u, 0x12344u, 0x12346u, kLast - 1}) {
            caller->update({{set, none, 0, uniform, {{buffers[1]}}}, {set, none, 0, sampled, {}, {{views[3]}}}});
        }
        caller->update({{set, 34, 0, sampled, {}, {{views[3]}, {views[3]}}}});  // there is no 35
        caller->update({{set, 5, 1, uniform, {{buffers[1]}}}});
        caller->update({{set, kLast, 0, uniform, {{buffers[1]}, {buffers[1]}}}});
        expect_empty(set, 1, 1);
        expect_empty(set, 4, 1);
        EXPECT_EQ(word(set, 3), view_word(views[2]));
        EXPECT_EQ(word(set, 0), word(set, 7) + 256);
        EXPECT_EQ(word(set, 6), word(set, 7) - 256);
    }
}

/// Texel buffers: a slot has the view's texture, by a write, a copy or a
/// template, and names nothing to draws. The view's buffer says which types it
/// may be, and neither may be gone.
TEST_P(DescriptorSets, TexelBuffers) {
    REQUIRE_METAL();
    VulkanGuest& v = *guest;
    GuestThread& g = v.main();
    const u32 uniform = vk::descriptor_uniform_texel_buffer, storage = vk::descriptor_storage_texel_buffer;
    const u64 one = layout({{40, uniform, 3, kCompute}, {41, uniform, 1, kCompute}, {50, storage, 2, kCompute},
                            {60, vk::descriptor_uniform_buffer, 1, kCompute}});
    GuestAddr mapped = 0;
    const u64 memory = v.host_memory(0x10000, mapped);
    const u64 both = v.buffer(0x1000, vk::buffer_uniform_texel_usage | vk::buffer_storage_texel_usage, memory, 0);
    const u64 read_only = v.buffer(0x1000, vk::buffer_uniform_texel_usage, memory, 0x1000);
    const u64 write_only = v.buffer(0x1000, vk::buffer_storage_texel_usage, memory, 0x2000);
    std::array<u64, 5> texels{v.buffer_view(both, 0, 256), v.buffer_view(both, 256, 512), v.buffer_view(read_only, 0, kWhole),
                              v.buffer_view(write_only, 0, kWhole), v.buffer_view(both, 0, 256)};
    for (const u64 view : texels) ASSERT_NE(view, 0u);
    const auto write = [](u64 set, u32 binding, u32 element, u32 type, std::vector<u64> names) {
        return Write{set, binding, element, type, {}, {}, 0, std::move(names)};
    };
    const u64 sets = pool(4);
    for (const bool by_template : {false, true}) {
        const auto two = caller->allocate(sets, std::array{one, one});
        ASSERT_EQ(two.size(), 2u);
        const u64 set = two[0];
        const auto apply = [&](const std::vector<Write>& writes) {
            if (by_template) caller->update_with_template(one, writes);
            else caller->update(writes);
        };
        // Slots: four uniform ones, two storage ones, a buffer.
        apply({write(set, 40, 1, uniform, {texels[0], texels[1], texels[2]}), write(set, 50, 0, storage, {texels[0]}),
               write(set, 50, 1, storage, {texels[3]})});
        expect_empty(set, 0, 1);
        for (u32 slot = 1; slot < 6; ++slot) {
            EXPECT_NE(word(set, slot), 0u) << slot;
            EXPECT_EQ(named(set, slot), nullptr) << slot;
            EXPECT_EQ(size(set, slot), 0u) << slot;
        }
        expect_empty(set, 6, 1);
        EXPECT_EQ(word(set, 4), word(set, 1)) << "one view";
        EXPECT_NE(word(set, 2), word(set, 1));
        EXPECT_NE(word(set, 3), word(set, 2));
        caller->copy({{set, 40, 0, two[1], 40, 0, 4}, {set, 50, 1, two[1], 50, 0, 1}});
        expect_empty(two[1], 0, 1);
        for (u32 slot = 1; slot < 4; ++slot) EXPECT_EQ(word(two[1], slot), word(set, slot)) << slot;
        EXPECT_EQ(word(two[1], 4), word(set, 5));
        expect_empty(two[1], 5, 2);
        // Of the wrong usage or kind, one of several wrong, and none at all.
        const u64 before = word(set, 1), stored = word(set, 4);
        apply({write(set, 40, 0, uniform, {texels[3]}), write(set, 40, 0, uniform, {texels[1], both}),
               write(set, 40, 0, uniform, {0}), write(set, 40, 0, uniform, {texels[1], texels[3]}),
               write(set, 50, 0, storage, {texels[2]}), write(set, 50, 0, storage, {buffers[0]})});
        expect_empty(set, 0, 1);
        EXPECT_EQ(word(set, 1), before);
        EXPECT_EQ(word(set, 4), stored);
        // Of the binding's other type; a texel buffer's view is no buffer.
        caller->update({write(set, 40, 0, storage, {texels[0]}), {set, 60, 0, vk::descriptor_uniform_buffer, {{texels[0]}}},
                        {set, 40, 0, uniform, {}, {}, 1}});
        expect_empty(set, 0, 1);
        expect_empty(set, 6, 1);
    }
    // A destroyed view, and views of a destroyed buffer, one of them destroyed
    // after it: refused, and copies of what named them write nothing.
    EXPECT_EQ(caller->reset(sets), 0u);
    const auto two = caller->allocate(sets, std::array{one, one});
    ASSERT_EQ(two.size(), 2u);
    const u64 set = two[0], other = two[1];
    caller->update({write(set, 40, 0, uniform, {texels[0], texels[1], texels[2], texels[4]})});
    g.call(&VM::impl_vkDestroyBufferView, {v.device, texels[0], 0});
    (void)v.manager.buffer_count();
    caller->update({write(other, 40, 0, uniform, {texels[0]}), write(other, 40, 1, uniform, {texels[1]})});
    expect_empty(other, 0, 1);
    EXPECT_EQ(word(other, 1), word(set, 1));
    g.call(&VM::impl_vkDestroyBuffer, {v.device, both, 0});
    (void)v.manager.buffer_count();
    caller->update({write(other, 40, 0, uniform, {texels[1]}), write(other, 40, 2, uniform, {texels[2]}),
                    write(other, 50, 0, storage, {texels[4]})});
    expect_empty(other, 0, 1);
    EXPECT_EQ(word(other, 2), word(set, 2)) << "its buffer is still there";
    expect_empty(other, 4, 2);
    caller->copy({{set, 40, 0, other, 40, 0, 2}});
    expect_empty(other, 0, 2);
    g.call(&VM::impl_vkDestroyBufferView, {v.device, texels[1], 0});
    (void)v.manager.buffer_count();
    const u64 fresh = v.buffer_view(read_only, 256, 256);
    caller->update({write(other, 40, 0, uniform, {fresh})});
    EXPECT_NE(word(other, 0), 0u);
    // The memory of a buffer and its views is freed first.
    g.call(&VM::impl_vkFreeMemory, {v.device, memory, 0});
    caller->update({write(other, 40, 1, uniform, {fresh})});
    expect_empty(other, 1, 1);
    caller->copy({{other, 40, 2, other, 40, 1, 1}});
    expect_empty(other, 1, 1);
}

/// Views of one buffer made and destroyed on several threads, each written to a
/// set of its thread, while the lock's exclusive holders file them.
TEST(VulkanDescriptors, TexelBufferViewsComeAndGoOnSeveralThreads) {
    REQUIRE_METAL();
    constexpr u32 kThreads = 4, kRounds = 200;
    VulkanGuest v(kThreads);
    GuestAddr mapped = 0;
    const u64 memory = v.host_memory(0x10000, mapped);
    const u64 buffer = v.buffer(0x1000, vk::buffer_uniform_texel_usage, memory, 0);
    const GuestBinding binding{7, vk::descriptor_uniform_texel_buffer, 1, vk::shader_stage_compute};
    const u64 layout = v.set_layout(std::span(&binding, 1));
    std::vector<u64> sets(kThreads);
    Caller main(v, true);
    for (u64& set : sets) set = main.allocate(v.descriptor_pool(1, {{vk::descriptor_uniform_texel_buffer, 1}}), layout);
    std::atomic<u32> wrong{0}, running{kThreads};
    std::vector<std::thread> crew;
    for (u32 t = 0; t < kThreads; ++t) {
        crew.emplace_back([&, t] {
            GuestThread& g = v.worker(t);
            const GuestAddr info = g.scratch(0x40), write = g.scratch(at64(vk::WriteDescriptorSet_size)), name = g.scratch(8);
            g.put32(info, vk::BufferViewCreateInfo_type);
            g.put64(info + at64(vk::BufferViewCreateInfo_buffer), buffer);
            g.put32(info + at64(vk::BufferViewCreateInfo_format), vk::vkformat_r8g8b8a8_unorm);
            g.put64(info + at64(vk::BufferViewCreateInfo_offset), t * 256);
            g.put64(info + at64(vk::BufferViewCreateInfo_range), 256);
            g.put32(write, vk::WriteDescriptorSet_type);
            g.put64(write + at64(vk::WriteDescriptorSet_dstSet), sets[t]);
            g.put32(write + at64(vk::WriteDescriptorSet_dstBinding), binding.binding);
            g.put32(write + at64(vk::WriteDescriptorSet_descriptorCount), 1);
            g.put32(write + at64(vk::WriteDescriptorSet_descriptorType), binding.type);
            g.put64(write + at64(vk::WriteDescriptorSet_pTexelBufferView), name);
            const auto* const table = v.manager.descriptor_table_for_test(sets[t]);
            const auto held = [&] {
                u64 word = 0;
                const void *owned = nullptr, *storage = nullptr;
                return table->slot_contents(0, word, owned, storage) ? word : 0;
            };
            for (u32 round = 0; round < kRounds; ++round) {
                const u64 view = v.create(g, &VM::impl_vkCreateBufferView, info);
                g.put64(name, view);
                g.call(&VM::impl_vkUpdateDescriptorSets, {v.device, 1, write, 0, 0});
                if (view == 0 || held() == 0) ++wrong;
                g.call(&VM::impl_vkDestroyBufferView, {v.device, view, 0});
            }
            --running;
        });
    }
    while (running.load() != 0) (void)v.manager.buffer_count();
    for (auto& thread : crew) thread.join();
    EXPECT_EQ(wrong.load(), 0u);
}

/// VkCopyDescriptorSet copies descriptors as they are: written ones, and
/// unwritten ones over written ones.
TEST_P(DescriptorSets, CopiesTakeWrittenAndUnwrittenDescriptors) {
    REQUIRE_METAL();
    VulkanGuest& v = *guest;
    const u64 one = layout({{0, vk::descriptor_storage_buffer, 2, kCompute},
                            {1, vk::descriptor_storage_buffer, 2, kCompute},
                            {2, vk::descriptor_combined_image_sampler, 2, kCompute}});
    const auto sets = caller->allocate(pool(2), std::array{one, one});
    ASSERT_EQ(sets.size(), 2u);
    const u64 from = sets[0], to = sets[1];
    const u32 storage = vk::descriptor_storage_buffer, combined = vk::descriptor_combined_image_sampler;
    caller->update({{from, 0, 1, storage, {{buffers[1], 256, 512}, {buffers[2]}}},
                    {from, 2, 0, combined, {}, {{target_view, vk::layout_shader_read, sampler}}},
                    {to, 0, 0, storage, {{buffers[3]}, {buffers[3]}, {buffers[3]}, {buffers[3]}}},
                    {to, 2, 0, combined, {}, {{views[0], vk::layout_general, sampler}, {views[1], vk::layout_general, sampler}}}});
    EXPECT_EQ(named(to, 4), nullptr);
    // Slots: 4 buffers, 2 textures, 2 samplers.
    caller->copy({{from, 0, 0, to, 0, 0, 4}, {from, 2, 0, to, 2, 0, 2}});
    expect_empty(to, 0, 1);
    for (const u32 slot : {1u, 2u}) {
        EXPECT_NE(word(to, slot), 0u);
        EXPECT_EQ(word(to, slot), word(from, slot));
        EXPECT_EQ(size(to, slot), size(from, slot));
    }
    expect_empty(to, 3, 1);
    EXPECT_EQ(word(to, 4), word(from, 4));
    EXPECT_NE(named(to, 4), nullptr) << "a render target is named to draws";
    EXPECT_EQ(named(to, 4), named(from, 4));
    EXPECT_EQ(word(to, 6), word(from, 6));
    EXPECT_NE(word(to, 6), 0u);
    expect_empty(to, 5, 1);
    expect_empty(to, 7, 1);
    // Within one set, and a copy of the wrong type or past the end.
    caller->copy({{to, 0, 1, to, 1, 1, 1}, {to, 0, 1, to, 2, 0, 1}, {to, 1, 1, to, 0, 0, 2}});
    EXPECT_EQ(word(to, 3), word(from, 1));
    EXPECT_EQ(size(to, 3), 512u);
    EXPECT_EQ(word(to, 4), word(from, 4));
    expect_empty(to, 0, 1);
    // The buffer of a copied descriptor is gone: nothing is encoded.
    v.main().call(&VM::impl_vkDestroyBuffer, {v.device, buffers[2], 0});
    (void)v.manager.buffer_count();
    caller->copy({{from, 1, 0, to, 1, 0, 1}});
    expect_empty(to, 2, 1);
}

/// "pImmutableSamplers": such a binding has its samplers from allocation on; a
/// write to it ignores the sampler it names, and one of samplers alone reads
/// nothing at all.
TEST_P(DescriptorSets, ImmutableSamplersStayWhatTheLayoutSays) {
    REQUIRE_METAL();
    VulkanGuest& v = *guest;
    GuestThread& g = v.main();
    const usize mark = g.mark();
    const GuestAddr list = g.scratch(48), info = g.scratch(0x20), samplers = g.scratch(16);
    g.put64(samplers, sampler);
    g.put64(samplers + 8, sampler);
    for (u32 i = 0; i < 2; ++i) {
        const GuestAddr at = list + i * 24;
        g.put32(at + at64(vk::DescriptorSetLayoutBinding_binding), i);
        g.put32(at + at64(vk::DescriptorSetLayoutBinding_descriptorType),
                i == 0 ? vk::descriptor_combined_image_sampler : vk::descriptor_sampler);
        g.put32(at + at64(vk::DescriptorSetLayoutBinding_descriptorCount), i == 0 ? 2 : 1);
        g.put32(at + at64(vk::DescriptorSetLayoutBinding_stageFlags), kCompute);
        g.put64(at + at64(vk::DescriptorSetLayoutBinding_pImmutableSamplers), samplers);
    }
    g.put32(info, vk::DescriptorSetLayoutCreateInfo_type);
    g.put32(info + at64(vk::DescriptorSetLayoutCreateInfo_bindingCount), 2);
    g.put64(info + at64(vk::DescriptorSetLayoutCreateInfo_pBindings), list);
    const u64 one = v.create(&VM::impl_vkCreateDescriptorSetLayout, info);
    g.rewind(mark);
    const u64 sets = pool(2, vk::descriptor_pool_free_set);
    // Slots: 2 textures, their 2 samplers, 1 sampler.
    for (u32 round = 0; round < 3; ++round) {
        const u64 set = caller->allocate(sets, one);
        expect_empty(set, 0, 2);
        const u64 immutable = word(set, 2);
        EXPECT_NE(immutable, 0u);
        EXPECT_EQ(word(set, 3), immutable);
        EXPECT_EQ(word(set, 4), immutable);
        caller->update({{set, 0, 1, vk::descriptor_combined_image_sampler, {}, {{views[0], vk::layout_general, 0xBAD}}},
                        {set, 1, 0, vk::descriptor_sampler, {}, {}, 1}});
        expect_empty(set, 0, 1);
        EXPECT_EQ(word(set, 1), view_word(views[0]));
        for (const u32 slot : {2u, 3u, 4u}) EXPECT_EQ(word(set, slot), immutable);
        // Copied, too: into a set of the same layout, the unwritten one last.
        const u64 other = caller->allocate(sets, one);
        caller->copy({{set, 0, 0, other, 0, 0, 2}, {set, 1, 0, other, 1, 0, 1}});
        expect_empty(other, 0, 1);
        EXPECT_EQ(word(other, 1), word(set, 1));
        for (const u32 slot : {2u, 3u, 4u}) EXPECT_EQ(word(other, slot), immutable);
        EXPECT_EQ(caller->free(sets, set), 0u);
        EXPECT_EQ(caller->free(sets, other), 0u);
    }
}

/// A texture that may be a render target is named to the draws that bind the
/// set for as long as a slot holds it, and no longer.
TEST_P(DescriptorSets, ARenderTargetIsNamedWhileASlotHoldsIt) {
    REQUIRE_METAL();
    const u64 one = layout({{0, vk::descriptor_sampled_image, 3, vk::shader_stage_fragment},
                            {1, vk::descriptor_combined_image_sampler, 1, vk::shader_stage_fragment}});
    const u64 sets = pool(1);
    const u32 sampled = vk::descriptor_sampled_image;
    u64 set = caller->allocate(sets, one);
    caller->update({{set, 0, 0, sampled, {}, {{target_view}, {views[0]}, {target_view, vk::layout_general}}},
                    {set, 1, 0, vk::descriptor_combined_image_sampler, {}, {{target_view, vk::layout_general, sampler}}}});
    const void* const texture = named(set, 0);
    EXPECT_NE(texture, nullptr);
    EXPECT_EQ(named(set, 1), nullptr);
    EXPECT_EQ(named(set, 2), texture);
    EXPECT_EQ(named(set, 3), texture);
    EXPECT_NE(word(set, 0), 0u);
    EXPECT_EQ(word(set, 0), word(set, 2));
    EXPECT_NE(word(set, 4), 0u) << "its sampler";
    // Written again with it, with another, and with nothing valid.
    caller->update({{set, 0, 0, sampled, {}, {{target_view}}},
                    {set, 0, 2, sampled, {}, {{views[1]}}},
                    {set, 0, 0, sampled, {}, {{0}}}});
    EXPECT_EQ(named(set, 0), texture);
    EXPECT_EQ(named(set, 2), nullptr);
    EXPECT_EQ(word(set, 2), view_word(views[1]));
    // The next set in the same memory starts empty.
    EXPECT_EQ(caller->reset(sets), 0u);
    set = caller->allocate(sets, one);
    expect_empty(set, 0, 5);
}

/// The view, its image or a buffer may be destroyed while a set names it (the
/// set is then not to be used until written again), and the set still be
/// written, copied from, reset and freed.
TEST_P(DescriptorSets, ASetOutlivesWhatItNames) {
    REQUIRE_METAL();
    VulkanGuest& v = *guest;
    GuestThread& g = v.main();
    const u64 one = layout({{0, vk::descriptor_sampled_image, 2, kCompute}, {1, vk::descriptor_uniform_buffer, 1, kCompute}});
    const u64 sets = pool(2);
    const u32 sampled = vk::descriptor_sampled_image;
    for (u32 round = 0; round < 4; ++round) {
        u64 view = 0;
        const u64 image = v.image(16, vk::image_color_attachment | vk::image_sampled, device_memory, 0x300000, view);
        const u64 buffer = v.buffer(0x100, vk::buffer_uniform_usage, host_memory, 0x10000);
        const auto two = caller->allocate(sets, std::array{one, one});
        ASSERT_EQ(two.size(), 2u);
        caller->update({{two[0], 0, 0, sampled, {}, {{view}, {views[0]}}}, {two[0], 1, 0, vk::descriptor_uniform_buffer, {{buffer}}}});
        EXPECT_NE(named(two[0], 0), nullptr);
        if (round % 2 == 0) g.call(&VM::impl_vkDestroyImageView, {v.device, view, 0});
        g.call(&VM::impl_vkDestroyImage, {v.device, image, 0});
        g.call(&VM::impl_vkDestroyBuffer, {v.device, buffer, 0});
        EXPECT_EQ(v.manager.image_count(), 5u);
        EXPECT_EQ(v.manager.buffer_count(), buffers.size());
        caller->update({{two[1], 0, 0, sampled, {}, {{view}}}, {two[1], 1, 0, vk::descriptor_uniform_buffer, {{buffer}}}});
        expect_empty(two[1], 0, 3);
        caller->copy({{two[0], 0, 0, two[1], 0, 0, 2}, {two[0], 1, 0, two[1], 1, 0, 1}});
        expect_empty(two[1], 0, 1);
        EXPECT_EQ(word(two[1], 1), view_word(views[0]));
        expect_empty(two[1], 2, 1);
        if (round != 1) {
            caller->update({{two[0], 0, 0, sampled, {}, {{views[1]}}}});
            EXPECT_EQ(named(two[0], 0), nullptr);
        }
        EXPECT_EQ(caller->reset(sets), 0u);
    }
}

/// Sets of other layouts take turns in the same memory: nothing of the last
/// shows, neither its words and sizes nor what copies and dynamic offsets look
/// at.
TEST_P(DescriptorSets, ANewSetHoldsNothingOfTheLastInItsMemory) {
    REQUIRE_METAL();
    const u64 buffers_only = layout({{0, vk::descriptor_uniform_buffer_dynamic, 6, kCompute}});
    const u64 images_only = layout({{0, vk::descriptor_combined_image_sampler, 3, kCompute}});
    const u64 mixed = layout({{0, vk::descriptor_sampler, 1, kCompute},
                              {1, vk::descriptor_sampled_image, 2, kCompute},
                              {2, vk::descriptor_uniform_buffer_dynamic, 3, kCompute}});
    const u64 sets = pool(1), spare = pool(1);
    u64 empty = caller->allocate(spare, buffers_only);
    for (u32 round = 0; round < 3; ++round) {
        u64 set = caller->allocate(sets, buffers_only);
        expect_empty(set, 0, 6);
        // An unwritten descriptor copies as one.
        caller->copy({{set, 0, 0, empty, 0, 0, 6}});
        expect_empty(empty, 0, 6);
        caller->update({{set, 0, 0, vk::descriptor_uniform_buffer_dynamic,
                         {{buffers[0]}, {buffers[1]}, {buffers[2]}, {buffers[3]}, {buffers[4]}, {buffers[5]}}}});
        EXPECT_EQ(caller->reset(sets), 0u);
        set = caller->allocate(sets, images_only);
        expect_empty(set, 0, 6);
        caller->update({{set, 0, 0, vk::descriptor_combined_image_sampler, {},
                         {{views[0], vk::layout_general, sampler}, {target_view, vk::layout_general, sampler},
                          {views[2], vk::layout_general, sampler}}}});
        EXPECT_EQ(caller->reset(sets), 0u);
        set = caller->allocate(sets, mixed);
        expect_empty(set, 0, 6);
        // Written last to first, then copied with the hole in it.
        caller->update({{set, 2, 2, vk::descriptor_uniform_buffer_dynamic, {{buffers[1], 256, 256}}},
                        {set, 2, 0, vk::descriptor_uniform_buffer_dynamic, {{buffers[0], 0, 256}}}});
        caller->copy({{set, 2, 0, empty, 0, 1, 3}});
        expect_empty(empty, 0, 1);
        EXPECT_EQ(word(empty, 1), word(set, 3));
        expect_empty(empty, 2, 1);
        EXPECT_EQ(word(empty, 3), word(set, 5));
        expect_empty(empty, 4, 2);
        EXPECT_EQ(caller->reset(sets), 0u);
        EXPECT_EQ(caller->reset(spare), 0u);
        empty = caller->allocate(spare, buffers_only);
        expect_empty(empty, 0, 6);
    }
}

/// One call may ask for any number of sets of any sizes: it gives all of them,
/// each empty whatever its memory held, or none.
TEST_P(DescriptorSets, OneCallMayAskForManySets) {
    REQUIRE_METAL();
    const std::array<u64, 4> layouts{layout({{0, vk::descriptor_sampled_image, 1, kCompute}}),
                                     layout({{0, vk::descriptor_sampled_image, 25, kCompute}}),
                                     layout({{0, vk::descriptor_sampled_image, 40, kCompute}}),
                                     layout({{0, vk::descriptor_sampled_image, 100, kCompute}})};
    constexpr std::array<u32, 4> images_of{1, 25, 40, 100};
    constexpr u32 kSets = 41, kImages = 41 * 166 / 4 + 100;
    const u64 sets = guest->descriptor_pool(kSets, {{vk::descriptor_sampled_image, kImages}});
    u32 turn = 0;
    const auto asked = [&](u32 count) {
        std::vector<u64> list(count);
        for (u32 i = 0; i < count; ++i) list[i] = layouts[(i + turn) % layouts.size()];
        return list;
    };
    for (; turn < 5; ++turn) {
        for (const u32 count : {1u, 2u, 16u, 17u, kSets}) {
            const auto made = caller->allocate(sets, asked(count));
            ASSERT_EQ(made.size(), count);
            EXPECT_EQ(std::set<u64>(made.begin(), made.end()).size(), count);
            for (u32 i = 0; i < count; ++i) {
                const u32 slots = images_of[(i + turn) % layouts.size()];
                expect_empty(made[i], 0, slots);
                // The last word is where the sizes are.
                EXPECT_EQ(word(made[i], slots), guest->manager.descriptor_table_for_test(made[i])->words_address() +
                                                    (slots + 1) * sizeof(u64));
                std::vector<Image> written(slots, Image{views[i % views.size()], vk::layout_general});
                written.back().view = target_view;
                caller->update({{made[i], 0, 0, vk::descriptor_sampled_image, {}, written}});
                EXPECT_NE(word(made[i], slots - 1), 0u);
            }
            if (::testing::Test::HasFailure()) return;
            ASSERT_EQ(caller->reset(sets), 0u);
        }
    }
    // The last does not fit, by its descriptors or by its number.
    for (const u32 count : {2u, 18u, kSets + 1}) {
        const auto list = count > kSets ? asked(count) : std::vector<u64>(count, layouts[3]);
        const u64 full = count > kSets ? sets : guest->descriptor_pool(count, {{vk::descriptor_sampled_image, count * 100 - 1}});
        const usize mark = caller->mark();
        const bool wide = caller->wide();
        const GuestAddr info = caller->scratch(0x30), names = caller->scratch(count * 8), out = caller->scratch(count * 8 + 8);
        std::memset(caller->host(out), 0xCC, count * 8 + 8);
        std::memcpy(caller->host(names), list.data(), count * 8);
        caller->put32(info, vk::DescriptorSetAllocateInfo_type);
        caller->put64(info + vk::DescriptorSetAllocateInfo_descriptorPool(wide), full);
        caller->put32(info + vk::DescriptorSetAllocateInfo_descriptorSetCount(wide), count);
        caller->pointer(info + vk::DescriptorSetAllocateInfo_pSetLayouts(wide), names);
        EXPECT_EQ(caller->call(&VM::impl_vkAllocateDescriptorSets, {guest->device, info, out}),
                  static_cast<u32>(vk::descriptor_out_of_pool_memory));
        for (u32 i = 0; i <= count; ++i) {
            u64 handle = 0;
            std::memcpy(&handle, caller->host(out + i * 8), 8);
            EXPECT_EQ(handle, i < count ? 0u : 0xCCCCCCCCCCCCCCCCu) << i << " of " << count;
        }
        caller->rewind(mark);
        // It took nothing from the pool.
        const auto fits = caller->allocate(full, std::span(list).first(count - 1));
        ASSERT_EQ(fits.size(), count - 1);
        expect_empty(fits.back(), 0, 1);
    }
}

/// A set with more descriptors than one step of its memory, an input
/// attachment and a storage image.
TEST_P(DescriptorSets, LargeSetsAndEveryImageType) {
    REQUIRE_METAL();
    VulkanGuest& v = *guest;
    const u64 one = layout({{0, vk::descriptor_uniform_buffer, 100, kCompute}, {1, vk::descriptor_storage_image, 2, kCompute}});
    const u64 set = caller->allocate(pool(1), one);
    std::vector<Buffer> all(100, Buffer{buffers[0], 0, 256});
    for (u32 i = 0; i < 100; ++i) all[i] = {buffers[i % 5], (i % 16) * 256ull, 256};
    const Write writes[] = {{set, 0, 0, vk::descriptor_uniform_buffer, all},
                            {set, 1, 0, vk::descriptor_storage_image, {}, {{views[0], vk::layout_general}, {views[1], vk::layout_general}}}};
    caller->update(writes);
    const u64 base = word(set, 0);
    for (u32 i = 0; i < 100; ++i) {
        EXPECT_EQ(word(set, i), base + (i % 5) * 0x1000 + (i % 16) * 256) << i;
        EXPECT_EQ(size(set, i), 256u) << i;
    }
    EXPECT_EQ(word(set, 100), view_word(views[0]));
    EXPECT_EQ(word(set, 101), view_word(views[1]));
    // Of a 3D image: as sampled and storage image, beside one of a 2D image.
    u64 volume_view = 0, target_volume_view = 0;
    const u32 sampled = vk::descriptor_sampled_image;
    v.image(4, vk::image_sampled | vk::image_storage | vk::image_transfer_dst, device_memory, 0x200000, volume_view,
            vk::vkformat_r8g8b8a8_unorm, 4);
    v.image(4, vk::image_sampled | vk::image_color_attachment, device_memory, 0x240000, target_volume_view,
            vk::vkformat_r8g8b8a8_unorm, 4);
    const u64 volumes = layout({{0, sampled, 3, kCompute}, {1, vk::descriptor_storage_image, 1, kCompute}});
    const u64 volume_set = caller->allocate(pool(1), volumes);
    caller->update({{volume_set, 0, 0, sampled, {}, {{volume_view}, {views[0]}}},
                    {volume_set, 0, 2, sampled, {}, {{target_volume_view}}},
                    {volume_set, 1, 0, vk::descriptor_storage_image, {}, {{volume_view, vk::layout_general}}}});
    EXPECT_NE(word(volume_set, 0), 0u);
    EXPECT_EQ(word(volume_set, 1), view_word(views[0]));
    EXPECT_EQ(word(volume_set, 3), word(volume_set, 0));
    EXPECT_EQ(named(volume_set, 0), nullptr);
    EXPECT_NE(word(volume_set, 2), 0u);
    EXPECT_NE(named(volume_set, 2), nullptr) << "it may be a render target";
    u64 input_view = 0;
    v.image(16, vk::image_color_attachment | vk::image_input_attachment, device_memory, 0x300000, input_view);
    const u64 input = layout({{0, vk::descriptor_input_attachment, 1, vk::shader_stage_fragment}});
    const u64 pass_set = caller->allocate(pool(1), input);
    caller->update({{pass_set, 0, 0, vk::descriptor_input_attachment, {}, {{views[0]}}}});  // no such usage
    expect_empty(pass_set, 0, 1);
    caller->update({{pass_set, 0, 0, vk::descriptor_input_attachment, {}, {{input_view}}}});
    EXPECT_NE(word(pass_set, 0), 0u);
    EXPECT_NE(named(pass_set, 0), nullptr);
}

/// A dynamic offset is aligned and leaves the descriptor's range in its buffer
/// (VUID-vkCmdBindDescriptorSets-pDynamicOffsets-01971, -pDescriptorSets-01979);
/// for an unwritten descriptor only the first is asked.
TEST_P(DescriptorSets, DynamicOffsetsStayInTheBuffer) {
    REQUIRE_METAL();
    VulkanGuest& v = *guest;
    const u32 dynamic = vk::descriptor_uniform_buffer_dynamic;
    const u64 one = layout({{0, dynamic, 3, kCompute}});
    const u64 pipeline_layout = v.pipeline_layout({one}, 0, 0), sets = pool(1);
    const u64 commands = v.command_pool(0);
    const GuestAddr list = caller->scratch(8), offsets = caller->scratch(12);
    const auto binds = [&](u64 set, std::array<u32, 3> by) {
        const u64 command = v.command_buffers(commands, 1)[0];
        EXPECT_EQ(v.begin(v.main(), command), 0u);
        caller->put64(list, set);
        for (u32 i = 0; i < 3; ++i) caller->put32(offsets + i * 4, by[i]);
        caller->call(&VM::impl_vkCmdBindDescriptorSets,
                     {command, u64{vk::bind_compute}, Caller::Handle{pipeline_layout}, u64{0}, u64{1}, list, u64{3}, offsets});
        return caller->call(&VM::impl_vkEndCommandBuffer, {command}) == 0;
    };
    u64 set = caller->allocate(sets, one);
    EXPECT_TRUE(binds(set, {0, 0x100000, 256})) << "nothing written";
    EXPECT_FALSE(binds(set, {0, 128, 0}));
    caller->update({{set, 0, 0, dynamic, {{buffers[0], 256, 512}}}, {set, 0, 2, dynamic, {{buffers[1]}}}});
    EXPECT_TRUE(binds(set, {0, 0x100000, 0}));
    EXPECT_TRUE(binds(set, {0x1000 - 768, 0, 0}));
    EXPECT_FALSE(binds(set, {0x1000 - 512, 0, 0}));
    EXPECT_FALSE(binds(set, {0, 0, 256})) << "past a VK_WHOLE_SIZE range";
    v.main().call(&VM::impl_vkDestroyBuffer, {v.device, buffers[1], 0});
    EXPECT_EQ(v.manager.buffer_count(), buffers.size() - 1);
    EXPECT_FALSE(binds(set, {0, 0, 0})) << "its buffer is gone";
    caller->update({{set, 0, 2, dynamic, {{buffers[2], 0, 256}}}});
    EXPECT_TRUE(binds(set, {0, 0, 0x1000 - 256}));
    // The next set in its memory has none of its descriptors.
    EXPECT_EQ(caller->reset(sets), 0u);
    set = caller->allocate(sets, one);
    EXPECT_TRUE(binds(set, {0x100000, 0x100000, 0x100000}));
}

/// Pipeline layouts are compatible for set N when they have the same push
/// constant ranges and identically defined layouts for sets 0 to N (spec
/// "Pipeline Layout Compatibility"), whichever of them still exist.
TEST_P(DescriptorSets, LayoutsAreCompatibleByTheirDefinition) {
    REQUIRE_METAL();
    VulkanGuest& v = *guest;
    const u32 uniform = vk::descriptor_uniform_buffer;
    const u64 one = layout({{0, uniform, 1, kCompute}}), two = layout({{0, uniform, 2, kCompute}});
    const u64 kernel = v.shader(
        "#version 450\nlayout(local_size_x = 1) in;\n"
        "layout(set = 0, binding = 0) uniform A { uvec4 a; };\nlayout(set = 1, binding = 0) uniform B { uvec4 b; };\n"
        "layout(push_constant) uniform P { uint c; };\nshared uint kept;\n"
        "void main() { kept = a.x + b.x + c; }\n", ::vitreo::graphics::ShaderStage::Compute);
    const u64 sets = pool(4), commands = v.command_pool(0);
    const u64 set = caller->allocate(sets, one), other = caller->allocate(sets, two);
    caller->update({{set, 0, 0, uniform, {{buffers[0]}}}, {other, 0, 0, uniform, {{buffers[0]}, {buffers[1]}}}});
    const auto destroy = [&](u64 made) {
        caller->call(&VM::impl_vkDestroyPipelineLayout, {v.device, Caller::Handle{made}, u64{0}});
    };
    const GuestAddr list = caller->scratch(16), pushed = caller->scratch(16);
    const auto bind = [&](u64 command, u64 with, u32 first, std::initializer_list<u64> bound) {
        std::ranges::copy(bound, reinterpret_cast<u64*>(caller->host(list)));
        caller->call(&VM::impl_vkCmdBindDescriptorSets, {command, u64{vk::bind_compute}, Caller::Handle{with}, u64{first},
                                                         u64{bound.size()}, list, u64{0}, u64{0}});
    };
    const u64 used = v.pipeline_layout({one, one}, kCompute, 16), pipeline = v.compute_pipeline(kernel, used);
    ASSERT_NE(pipeline, 0u);
    /// Whether a dispatch is valid after what @p binds bound.
    const auto runs = [&](auto binds) {
        const u64 command = v.command_buffers(commands, 1)[0];
        EXPECT_EQ(v.begin(v.main(), command), 0u);
        binds(command);
        caller->call(&VM::impl_vkCmdBindPipeline, {command, u64{vk::bind_compute}, Caller::Handle{pipeline}});
        caller->call(&VM::impl_vkCmdPushConstants,
                     {command, Caller::Handle{used}, u64{kCompute}, u64{0}, u64{16}, pushed});
        caller->call(&VM::impl_vkCmdDispatch, {command, u64{1}, u64{1}, u64{1}});
        return caller->call(&VM::impl_vkEndCommandBuffer, {command}) == 0;
    };
    // Each layout is gone before the dispatch, and the memory it had serves
    // the next ones.
    for (u32 round = 0; round < 100; ++round) {
        const u64 same = v.pipeline_layout({one, one}, kCompute, 16), longer = v.pipeline_layout({one, one, two}, kCompute, 16);
        const u64 pushes = v.pipeline_layout({one, one}, kCompute, 32), second = v.pipeline_layout({one, two}, kCompute, 16);
        const u64 first = v.pipeline_layout({two, one}, kCompute, 16);
        EXPECT_TRUE(runs([&](u64 c) { bind(c, same, 0, {set, set}); destroy(same); }));
        EXPECT_TRUE(runs([&](u64 c) { bind(c, longer, 0, {set, set, other}); bind(c, second, 0, {set}); destroy(longer); }));
        EXPECT_FALSE(runs([&](u64 c) { bind(c, pushes, 0, {set, set}); })) << "other push constants";
        EXPECT_FALSE(runs([&](u64 c) { bind(c, used, 1, {set}); bind(c, second, 0, {set}); bind(c, pushes, 0, {set}); }));
        EXPECT_FALSE(runs([&](u64 c) { bind(c, used, 0, {set}); bind(c, pushes, 1, {set}); })) << "set 0 was disturbed";
        EXPECT_FALSE(runs([&](u64 c) { bind(c, used, 0, {set}); bind(c, second, 1, {other}); })) << "another set 1";
        EXPECT_TRUE(runs([&](u64 c) { bind(c, used, 0, {set}); bind(c, second, 1, {other}); bind(c, used, 1, {set}); }));
        EXPECT_FALSE(runs([&](u64 c) { bind(c, used, 0, {set, set}); bind(c, first, 0, {other}); bind(c, used, 0, {set}); }))
            << "an incompatible set 0 disturbed set 1";
        destroy(pushes);
        destroy(second);
        destroy(first);
        const u64 again = v.pipeline_layout({one, one}, kCompute, 16);
        EXPECT_TRUE(runs([&](u64 c) { bind(c, again, 0, {set}); destroy(again); bind(c, used, 1, {set}); }));
        if (::testing::Test::HasFailure()) return;
    }
}

// -----------------------------------------------------------------------------
// What it costs
// -----------------------------------------------------------------------------

[[nodiscard]] u32 env_or(const char* name, u32 fallback) {
    const char* text = std::getenv(name);
    return text != nullptr && *text != '\0' ? static_cast<u32>(std::strtoul(text, nullptr, 10)) : fallback;
}

struct Shape {
    std::vector<GuestBinding> bindings;
    u32 targets{0};  ///< Bit n: the images of bindings[n] are render targets.
};
constexpr u32 kAll = vk::shader_stage_vertex | vk::shader_stage_fragment;
const std::vector<Shape>& array_shapes() {
    static const std::vector<Shape> shapes{
        {{{0, vk::descriptor_uniform_buffer_dynamic, 1, kAll}, {1, vk::descriptor_uniform_buffer, 1, kAll}}},
        {{{0, vk::descriptor_sampled_image, 6, kAll}}},
        {{{0, vk::descriptor_sampled_image, 3, kAll}, {1, vk::descriptor_sampler, 1, kAll}, {2, vk::descriptor_storage_buffer, 1, kAll}}},
        {{{0, vk::descriptor_sampled_image, 4, kAll}, {1, vk::descriptor_sampler, 1, kAll}}, 1},
        {{{0, vk::descriptor_uniform_buffer, 3, kAll}, {1, vk::descriptor_sampled_image, 2, kAll}}},
        {{{0, vk::descriptor_sampled_image, 1, kAll}}},
        {{{0, vk::descriptor_uniform_buffer, 1, kAll}, {1, vk::descriptor_sampled_image, 8, kAll}, {2, vk::descriptor_sampler, 2, kAll},
          {3, vk::descriptor_storage_buffer, 1, kAll}}},
        {{{0, vk::descriptor_combined_image_sampler, 3, kAll}}},
    };
    return shapes;
}
/// Buffers from 0 on, textures and texel buffers from 32, samplers from 160,
/// what shaders write from 224.
const std::vector<Shape>& register_shapes() {
    static const std::vector<Shape> shapes = [] {
        const auto numbered = [](std::vector<std::pair<u32, u32>> list, u32 targets = 0) {
            Shape shape{{}, targets};
            for (const auto& [number, type] : list) shape.bindings.push_back({number, type, 1, kAll});
            return shape;
        };
        const u32 uniform = vk::descriptor_uniform_buffer, moved = vk::descriptor_uniform_buffer_dynamic,
                  sampled = vk::descriptor_sampled_image, plain = vk::descriptor_sampler, storage = vk::descriptor_storage_buffer,
                  texel = vk::descriptor_uniform_texel_buffer, texel_out = vk::descriptor_storage_texel_buffer;
        return std::vector<Shape>{
            numbered({{0, moved}, {3, uniform}}),
            numbered({{2, uniform}, {5, uniform}, {33, sampled}, {34, sampled}, {35, sampled}, {162, plain}}),
            numbered({{32, sampled}, {33, sampled}, {34, sampled}, {35, sampled}, {36, sampled}, {37, sampled}, {160, plain}, {161, plain}}),
            numbered({{4, uniform}, {38, storage}, {39, texel}}),
            numbered({{0, uniform}, {40, sampled}, {41, sampled}, {42, sampled}, {43, sampled}, {163, plain}}, 0b110),
            numbered({{33, sampled}}),
            numbered({{1, uniform}, {32, texel}, {33, storage}, {224, storage}, {225, texel_out}}),
            numbered({{0, uniform}, {1, uniform}, {2, uniform}, {3, uniform}}),
        };
    }();
    return shapes;
}

void run_descriptor_frames(const std::vector<Shape>& shapes, const char* name) {
    const u32 frames = env_or("VITREO_VULKAN_DESCRIPTOR_BENCH", 0);
    const u32 threads = frames == 0 ? 3 : env_or("VITREO_VULKAN_DESCRIPTOR_THREADS", 8);
    const u32 sets = (frames == 0 ? 240 : env_or("VITREO_VULKAN_DESCRIPTOR_SETS", 4000)) / threads;
    const u32 spread = frames == 0 ? 16 : 1500;
    // What the program itself does between two sets, as lines of its own memory.
    const u32 wander = env_or("VITREO_VULKAN_DESCRIPTOR_WANDER", frames == 0 ? 0 : 48);
    constexpr u32 kPools = 3;
    VulkanGuest v(threads);
    GuestAddr mapped = 0;
    const u64 memory = v.host_memory(0x10000, mapped), device_memory = v.allocate(4ull << 20, 0);
    std::vector<u64> buffers, views, targets, texels;
    std::array<u64, 4> images{}, target_images{};
    for (u32 i = 0; i < 4; ++i) {
        u64 view = 0;
        images[i] = v.image(4, vk::image_sampled, device_memory, i * 0x10000ull, view);
        target_images[i] = v.image(16, vk::image_sampled | vk::image_color_attachment, device_memory, 0x100000 + i * 0x10000ull, view);
        targets.push_back(view);
    }
    for (u32 i = 0; i < spread; ++i) {
        buffers.push_back(v.buffer(0x1000, vk::buffer_uniform_usage | vk::buffer_storage_usage | vk::buffer_uniform_texel_usage |
                                               vk::buffer_storage_texel_usage, memory, 0));
        texels.push_back(v.buffer_view(buffers.back(), (i % 8) * 256, 256));
        views.push_back(v.image_view(images[i % 4]));
        views.push_back(v.image_view(images[(i + 1) % 4]));
    }
    const u64 sampler = v.sampler();
    std::vector<u64> layouts;
    for (const Shape& shape : shapes) layouts.push_back(v.set_layout(shape.bindings));
    std::vector<std::array<u64, kPools>> pools(threads);
    for (auto& mine : pools) {
        for (u64& pool : mine) {
            pool = v.descriptor_pool(sets, {{vk::descriptor_uniform_buffer, sets * 4}, {vk::descriptor_uniform_buffer_dynamic, sets},
                                            {vk::descriptor_storage_buffer, sets}, {vk::descriptor_sampled_image, sets * 8},
                                            {vk::descriptor_combined_image_sampler, sets * 3}, {vk::descriptor_sampler, sets * 2},
                                            {vk::descriptor_uniform_texel_buffer, sets}, {vk::descriptor_storage_texel_buffer, sets}});
        }
    }
    enum { Reset, Allocate, Update, Kinds };
    struct alignas(128) Times {
        std::array<u64, Kinds> ticks{}, calls{};
        u64 descriptors{0}, writes{0}, refused{0}, sum{0};
    };
    std::vector<Times> times(threads);
    const u32 total = frames == 0 ? 7 : frames, warm = total / 4;
    std::vector<std::thread> crew;
    for (u32 t = 0; t < threads; ++t) {
        crew.emplace_back([&, t] {
            pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
            GuestThread& g = v.worker(t);
            std::vector<std::array<u64, 16>> own(wander == 0 ? 1 : 65536);  // 8 MB
            Times mine;
            constexpr GuestAddr write = at64(vk::WriteDescriptorSet_size), buffer_info = at64(vk::DescriptorBufferInfo_size),
                                image_info = at64(vk::DescriptorImageInfo_size);
            const GuestAddr allocate = g.scratch(0x30), layout = g.scratch(8), out = g.scratch(8);
            const GuestAddr writes = g.scratch(16 * write), infos = g.scratch(32 * 24);
            g.put32(allocate, vk::DescriptorSetAllocateInfo_type);
            g.put32(allocate + at64(vk::DescriptorSetAllocateInfo_descriptorSetCount), 1);
            g.put64(allocate + at64(vk::DescriptorSetAllocateInfo_pSetLayouts), layout);
            u32 random = t * 7919 + 1;
            const auto next = [&random] { return random = random * 1664525u + 1013904223u, random >> 8; };
            const auto timed = [&](u32 kind, bool count, auto method, std::initializer_list<u64> args) {
                g.load(args);
                const u64 start = mach_absolute_time();
                const u32 result = g.call(method, {});
                const u64 ticks = mach_absolute_time() - start;
                if (count) {
                    mine.ticks[kind] += ticks;
                    ++mine.calls[kind];
                }
                return result;
            };
            for (u32 frame = 0; frame < total; ++frame) {
                const bool count = frame >= warm;
                const u64 pool = pools[t][frame % kPools];
                mine.refused += timed(Reset, count, &VM::impl_vkResetDescriptorPool, {v.device, pool, 0}) != 0;
                g.put64(allocate + at64(vk::DescriptorSetAllocateInfo_descriptorPool), pool);
                for (u32 i = 0; i < sets; ++i) {
                    for (u32 w = 0; w < wander; ++w) mine.sum += own[next() % own.size()][0]++;
                    const u32 s = next() % shapes.size();
                    const Shape& shape = shapes[s];
                    g.put64(layout, layouts[s]);
                    mine.refused += timed(Allocate, count, &VM::impl_vkAllocateDescriptorSets, {v.device, allocate, out}) != 0;
                    const u64 set = g.get64(out);
                    GuestAddr info = infos;
                    const u32 used = static_cast<u32>(shape.bindings.size());
                    for (u32 b = 0; b < used; ++b) {
                        const GuestBinding& binding = shape.bindings[b];
                        const GuestAddr at = writes + b * write;
                        g.put32(at, vk::WriteDescriptorSet_type);
                        g.put64(at + at64(vk::WriteDescriptorSet_dstSet), set);
                        g.put32(at + at64(vk::WriteDescriptorSet_dstBinding), binding.binding);
                        g.put32(at + at64(vk::WriteDescriptorSet_descriptorCount), binding.count);
                        g.put32(at + at64(vk::WriteDescriptorSet_descriptorType), binding.type);
                        const bool buffer = binding.type == vk::descriptor_uniform_buffer || binding.type == vk::descriptor_storage_buffer ||
                                            binding.type == vk::descriptor_uniform_buffer_dynamic;
                        const bool texel = binding.type == vk::descriptor_uniform_texel_buffer ||
                                           binding.type == vk::descriptor_storage_texel_buffer;
                        g.put64(at + (buffer  ? at64(vk::WriteDescriptorSet_pBufferInfo)
                                      : texel ? at64(vk::WriteDescriptorSet_pTexelBufferView)
                                              : at64(vk::WriteDescriptorSet_pImageInfo)), info);
                        for (u32 e = 0; e < binding.count; ++e) {
                            if (buffer) {
                                g.put64(info, buffers[next() % spread]);
                                g.put64(info + at64(vk::DescriptorBufferInfo_offset), (next() % 8) * 256);
                                g.put64(info + at64(vk::DescriptorBufferInfo_range), 256);
                                info += buffer_info;
                            } else if (texel) {
                                g.put64(info, texels[next() % spread]);
                                info += 8;
                            } else {
                                g.put64(info + at64(vk::DescriptorImageInfo_sampler), sampler);
                                g.put64(info + at64(vk::DescriptorImageInfo_imageView),
                                        (shape.targets >> b & 1) != 0 ? targets[next() % targets.size()] : views[next() % views.size()]);
                                g.put32(info + at64(vk::DescriptorImageInfo_imageLayout), vk::layout_shader_read);
                                info += image_info;
                            }
                        }
                        if (count) mine.descriptors += binding.count;
                    }
                    if (count) mine.writes += used;
                    timed(Update, count, &VM::impl_vkUpdateDescriptorSets, {v.device, used, writes, 0, 0});
                    if (frames == 0) {
                        // Every slot is written.
                        const auto* table = v.manager.descriptor_table_for_test(set);
                        u32 slots = 0;
                        for (const GuestBinding& binding : shape.bindings) {
                            slots += binding.count * (binding.type == vk::descriptor_combined_image_sampler ? 2 : 1);
                        }
                        for (u32 slot = 0; slot < slots; ++slot) {
                            u64 word = 0;
                            const void *owned = nullptr, *storage = nullptr;
                            mine.refused += !table->slot_contents(slot, word, owned, storage) || word == 0;
                        }
                    }
                }
            }
            times[t] = mine;
        });
    }
    for (auto& thread : crew) thread.join();
    Times all;
    for (const Times& mine : times) {
        for (u32 k = 0; k < Kinds; ++k) {
            all.ticks[k] += mine.ticks[k];
            all.calls[k] += mine.calls[k];
        }
        all.descriptors += mine.descriptors;
        all.writes += mine.writes;
        all.refused += mine.refused;
    }
    EXPECT_EQ(all.refused, 0u);
    if (frames == 0) return;
    mach_timebase_info_data_t base{};
    mach_timebase_info(&base);
    const auto ns = [&](u32 kind) { return static_cast<double>(all.ticks[kind]) * base.numer / base.denom; };
    const double count = static_cast<double>(all.calls[Allocate]);
    std::printf("[ %s ] %u threads, %u sets/frame, %.1f writes and %.1f descriptors a set: allocate %.0f ns, update %.0f ns "
                "(%.1f a write), reset %.1f ns a set; %.0f ns in all, %.3f ms a frame\n",
                name, threads, sets * threads, static_cast<double>(all.writes) / count, static_cast<double>(all.descriptors) / count,
                ns(Allocate) / count, ns(Update) / count, ns(Update) / static_cast<double>(all.writes), ns(Reset) / count, (ns(Allocate) + ns(Update) + ns(Reset)) / count,
                (ns(Allocate) + ns(Update) + ns(Reset)) / (total - warm) / 1e6);
}

TEST(VulkanDescriptors, DescriptorCost) {
    REQUIRE_METAL();
    run_descriptor_frames(array_shapes(), "arrays");
}
TEST(VulkanDescriptors, RegisterCost) {
    REQUIRE_METAL();
    run_descriptor_frames(register_shapes(), "registers");
}

TEST_P(DescriptorSets, WriteCost) {
    REQUIRE_METAL();
    const u32 asked = env_or("VITREO_VULKAN_WRITE_BENCH", 0), rounds = asked == 0 ? 2 : asked;
    constexpr u32 kEach = 16, kCalls = 100;
    VulkanGuest& v = *guest;
    const u64 texel_buffer = v.buffer(0x1000, vk::buffer_uniform_texel_usage | vk::buffer_storage_texel_usage, host_memory, 0x10000);
    const u64 texels = v.buffer_view(texel_buffer, 0, 256);
    struct Kind {
        const char* name;
        u32 type;
        Write one;
    };
    const u32 combined = vk::descriptor_combined_image_sampler;
    const Kind kinds[] = {
        {"uniform buffer", vk::descriptor_uniform_buffer, {.buffers = {{buffers[0], 256, 256}}}},
        {"dynamic buffer", vk::descriptor_uniform_buffer_dynamic, {.buffers = {{buffers[0], 0, 256}}}},
        {"storage buffer", vk::descriptor_storage_buffer, {.buffers = {{buffers[1]}}}},
        {"sampled image", vk::descriptor_sampled_image, {.images = {{views[0]}}}},
        {"sampled target", vk::descriptor_sampled_image, {.images = {{target_view}}}},
        {"storage image", vk::descriptor_storage_image, {.images = {{views[1], vk::layout_general}}}},
        {"sampler", vk::descriptor_sampler, {.images = {{0, 0, sampler}}}},
        {"image and sampler", combined, {.images = {{views[2], vk::layout_general, sampler}}}},
        {"uniform texels", vk::descriptor_uniform_texel_buffer, {.texels = {texels}}},
        {"storage texels", vk::descriptor_storage_texel_buffer, {.texels = {texels}}},
    };
    for (const Kind& kind : kinds) {
        // Bindings of one descriptor, the first at 0 or not; and one of many.
        for (const u32 way : {0u, 1u, 2u}) {
            std::vector<GuestBinding> bindings;
            const u32 first = way == 1 ? 40 : 0;
            if (way == 2) bindings.push_back({0, kind.type, kEach, kCompute});
            else for (u32 b = 0; b < kEach; ++b) bindings.push_back({first + b, kind.type, 1, kCompute});
            const u64 set = caller->allocate(pool(1), v.set_layout(bindings));
            ASSERT_NE(set, 0u);
            std::vector<Write> writes;
            for (const GuestBinding& binding : bindings) {
                Write write = kind.one;
                write.set = set;
                write.binding = binding.binding;
                write.type = kind.type;
                write.element = 0;
                for (u32 i = 1; i < binding.count; ++i) {
                    if (!write.buffers.empty()) write.buffers.push_back(write.buffers[0]);
                    if (!write.images.empty()) write.images.push_back(write.images[0]);
                    if (!write.texels.empty()) write.texels.push_back(write.texels[0]);
                }
                writes.push_back(std::move(write));
            }
            std::vector<double> costs;
            for (u32 round = 0; round < rounds; ++round) costs.push_back(caller->time_update(writes, kCalls) / kCalls / kEach);
            std::ranges::nth_element(costs, costs.begin() + static_cast<std::ptrdiff_t>(costs.size() / 2));
            for (u32 slot = 0; slot < kEach; ++slot) EXPECT_NE(word(set, slot), 0u) << kind.name << " " << way;
            if (asked != 0) {
                std::printf("[ write ] %s %s, %s: %.1f ns\n", GetParam() ? "x64" : "x86", kind.name,
                            way == 0 ? "bindings from 0" : way == 1 ? "bindings from 40" : "one array", costs[costs.size() / 2]);
            }
        }
    }
}

}  // namespace
}  // namespace vitreo::test
