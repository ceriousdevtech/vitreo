// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_vulkan_set_lifetimes.cpp
/// @brief Descriptor sets, pools and command buffers used by several guest
/// threads at once keep the lifetimes and the synchronization the Vulkan spec
/// gives them ("Threading Behavior", "Command Buffer Lifecycle", and the valid
/// usage of vkFreeDescriptorSets and vkResetDescriptorPool).

#include "vulkan_guest.hpp"

#include "winapi/graphics/vulkan/recorded_sets.hpp"
#include "winapi/graphics/vulkan/stable_handle_table.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <numeric>
#include <thread>

namespace vitreo::test {
namespace {

using VM = VulkanManager;

struct Entry : ::vitreo::winapi::StableHandle {
    u64 value{0};
};
using EntryTable = ::vitreo::winapi::StableHandleTable<Entry>;

TEST(StableHandleTable, AStaleHandleNeverFindsTheNextObjectInItsPlace) {
    EntryTable table;
    Entry* const first = table.take();
    ASSERT_NE(first, nullptr);
    first->value = 7;
    EXPECT_EQ(first->handle(), 0u);
    const u64 old = table.open(*first);
    ASSERT_NE(old, 0u);
    EXPECT_EQ(table.find(old), first);
    table.close(*first);
    EXPECT_EQ(table.find(old), nullptr);
    table.put_back(first);
    Entry* const second = table.take();
    ASSERT_EQ(second, first);
    EXPECT_EQ(second->value, 7u);  // what the last owner left in it
    const u64 handle = table.open(*second);
    EXPECT_NE(handle, old);
    EXPECT_EQ(table.find(old), nullptr);
    EXPECT_EQ(table.find(handle), second);
    // Assigning an object keeps its handle.
    *second = {};
    EXPECT_EQ(second->value, 0u);
    EXPECT_EQ(table.find(handle), second);
    // No handle of this table.
    for (const u64 wrong : {u64{0}, handle + 1, handle + (u64{1} << 32), handle & 0xFFFFFFFFu, u64{1} << 32, ~u64{0},
                            handle | 0x80000000u}) {
        EXPECT_EQ(table.find(wrong), nullptr) << std::hex << wrong;
    }
}

TEST(StableHandleTable, ObjectsStayInPlaceWhileOthersComeAndGo) {
    EntryTable table;
    std::vector<std::pair<Entry*, u64>> held;
    for (u64 i = 0; i < 3000; ++i) {
        Entry* const entry = table.take();
        ASSERT_NE(entry, nullptr);
        entry->value = i;
        held.push_back({entry, table.open(*entry)});
    }
    for (usize i = 0; i < held.size(); i += 2) {
        table.close(*held[i].first);
        table.put_back(held[i].first);
    }
    for (usize i = 0; i < held.size(); ++i) {
        EXPECT_EQ(table.find(held[i].second), i % 2 != 0 ? held[i].first : nullptr);
        if (i % 2 != 0) EXPECT_EQ(held[i].first->value, i);
    }
    usize left = 0;
    table.for_each([&](Entry& entry) {
        ++left;
        table.close(entry);
    });
    EXPECT_EQ(left, held.size() / 2);
    table.for_each([&](Entry&) { ADD_FAILURE() << "a closed object was visited"; });
}

TEST(StableHandleTable, LookupsRunBesideThreadsThatOpenAndClose) {
    EntryTable table;
    Entry* const kept = table.take();
    kept->value = 42;
    const u64 handle = table.open(*kept);
    std::atomic<u64> passing{0};
    std::atomic<bool> stop{false};
    std::vector<std::thread> readers;
    for (u32 t = 0; t < 3; ++t) {
        readers.emplace_back([&] {
            while (!stop.load(std::memory_order_relaxed)) {
                EXPECT_EQ(table.find(handle), kept);
                EXPECT_EQ(kept->value, 42u);
                // It may be closed by now, and its place taken by another.
                const u64 other = passing.load(std::memory_order_relaxed);
                if (const Entry* found = table.find(other)) EXPECT_NE(found, kept);
            }
        });
    }
    std::vector<std::thread> writers;
    for (u32 t = 0; t < 2; ++t) {
        writers.emplace_back([&] {
            std::array<Entry*, 40> mine{};
            for (u32 round = 0; round < 400; ++round) {
                for (Entry*& entry : mine) {
                    entry = table.take();
                    entry->value = round;
                    passing.store(table.open(*entry), std::memory_order_relaxed);
                }
                for (Entry* entry : mine) {
                    table.close(*entry);
                    table.put_back(entry);
                }
            }
        });
    }
    for (auto& writer : writers) writer.join();
    stop = true;
    for (auto& reader : readers) reader.join();
}

TEST(RecordedSets, ASetIsListedOnceWithTheGenerationOfItsFirstUse) {
    ::vitreo::winapi::RecordedSets<int> sets;
    std::array<int, 500> objects{};
    for (u32 round = 0; round < 2; ++round) {  // cleared, it starts over
        for (u64 i = 0; i < objects.size(); ++i) {
            // Handles that differ only in one half, too.
            const u64 handle = ((i % 5) << 32) | (i / 5 + 1);
            EXPECT_EQ(sets.add(&objects[i], handle, 10 + round), 10u + round);
            EXPECT_EQ(sets.add(&objects[i / 2], ((i / 2 % 5) << 32) | (i / 2 / 5 + 1), 99), 10u + round);
        }
        usize at = 0;
        for (const auto& use : sets) {
            EXPECT_EQ(use.set, &objects[at]);
            EXPECT_EQ(use.generation, 10u + round);
            ++at;
        }
        EXPECT_EQ(at, objects.size());
        sets.clear();
        EXPECT_EQ(sets.begin(), sets.end());
    }
}

constexpr const char* kShader = R"(
#version 450
layout(local_size_x = 1) in;
layout(set = 0, binding = 0) uniform In { uint value; } u;
layout(set = 0, binding = 1) buffer Out { uint value; } o;
void main() { o.value = u.value * 3u + 1u; }
)";
constexpr u32 kSlice = 256;

/// A compute pipeline of one set: a uniform slice in, a storage slice out.
/// Slice i of the two buffers belongs to whoever asks for it. With @p dynamic,
/// a set names its output only, and each dispatch its input (a dynamic offset).
class Slices {
public:
    Slices(VulkanGuest& guest, u32 count, bool dynamic = false)
        : v(guest), m_input(dynamic ? vk::descriptor_uniform_buffer_dynamic : vk::descriptor_uniform_buffer) {
        const u64 in = v.host_memory(u64{count} * kSlice, m_in_at), out = v.host_memory(u64{count} * kSlice, m_out_at);
        m_in = v.buffer(u64{count} * kSlice, vk::buffer_uniform_usage, in, 0);
        m_out = v.buffer(u64{count} * kSlice, vk::buffer_storage_usage, out, 0);
        m_in_host = const_cast<Byte*>(v.memory.host_ptr(m_in_at, usize{count} * kSlice));
        m_out_host = const_cast<Byte*>(v.memory.host_ptr(m_out_at, usize{count} * kSlice));
        EXPECT_NE(m_in_host, nullptr);
        EXPECT_NE(m_out_host, nullptr);
        const GuestBinding bindings[] = {{0, m_input, 1, vk::shader_stage_compute},
                                         {1, vk::descriptor_storage_buffer, 1, vk::shader_stage_compute}};
        set_layout = v.set_layout(bindings);
        layout = v.pipeline_layout({set_layout}, 0, 0);
        pipeline = v.compute_pipeline(v.shader(kShader, ::vitreo::graphics::ShaderStage::Compute), layout);
        // An update template whose data is {VkDescriptorBufferInfo in, out}.
        GuestThread& g = v.main();
        const usize mark = g.mark();
        const GuestAddr info = g.scratch(0x60), entries = g.scratch(2 * at64(vk::DescriptorUpdateTemplateEntry_size));
        g.put32(info, vk::DescriptorUpdateTemplateCreateInfo_type);
        g.put32(info + at64(vk::DescriptorUpdateTemplateCreateInfo_descriptorUpdateEntryCount), 2);
        g.put64(info + at64(vk::DescriptorUpdateTemplateCreateInfo_pDescriptorUpdateEntries), entries);
        g.put64(info + at64(vk::DescriptorUpdateTemplateCreateInfo_descriptorSetLayout), set_layout);
        for (u32 i = 0; i < 2; ++i) {
            const GuestAddr at = entries + i * at64(vk::DescriptorUpdateTemplateEntry_size);
            g.put32(at + at64(vk::DescriptorUpdateTemplateEntry_dstBinding), i);
            g.put32(at + at64(vk::DescriptorUpdateTemplateEntry_descriptorCount), 1);
            g.put32(at + at64(vk::DescriptorUpdateTemplateEntry_descriptorType),
                    i == 0 ? m_input : vk::descriptor_storage_buffer);
            g.put64(at + at64(vk::DescriptorUpdateTemplateEntry_offset), i * at64(vk::DescriptorBufferInfo_size));
        }
        update_template = v.create(&VM::impl_vkCreateDescriptorUpdateTemplate, info);
        g.rewind(mark);
    }

    u64 pool(GuestThread& g, u32 sets, u32 flags = 0) {
        return v.descriptor_pool(g, sets, {{m_input, sets}, {vk::descriptor_storage_buffer, sets}},
                                 flags);
    }
    /// `count` sets in one call; empty when it is refused.
    std::vector<u64> allocate(GuestThread& g, u64 from, u32 count) {
        const usize mark = g.mark();
        const GuestAddr info = g.scratch(0x30), layouts = g.scratch(count * 8), out = g.scratch(count * 8);
        g.put32(info, vk::DescriptorSetAllocateInfo_type);
        g.put64(info + at64(vk::DescriptorSetAllocateInfo_descriptorPool), from);
        g.put32(info + at64(vk::DescriptorSetAllocateInfo_descriptorSetCount), count);
        g.put64(info + at64(vk::DescriptorSetAllocateInfo_pSetLayouts), layouts);
        for (u32 i = 0; i < count; ++i) g.put64(layouts + i * 8, set_layout);
        std::vector<u64> sets;
        if (g.call(&VM::impl_vkAllocateDescriptorSets, {v.device, info, out}) == 0) {
            for (u32 i = 0; i < count; ++i) sets.push_back(g.get64(out + i * 8));
        }
        g.rewind(mark);
        return sets;
    }
    u32 free(GuestThread& g, u64 from, std::span<const u64> sets) {
        const usize mark = g.mark();
        const GuestAddr list = g.scratch(sets.size_bytes());
        std::memcpy(g.host(list), sets.data(), sets.size_bytes());
        const u32 result = g.call(&VM::impl_vkFreeDescriptorSets, {v.device, from, sets.size(), list});
        g.rewind(mark);
        return result;
    }
    u32 reset(GuestThread& g, u64 from) { return g.call(&VM::impl_vkResetDescriptorPool, {v.device, from, 0}); }

    /// Points `set` at slice `slice`, in one of four ways the app may; the
    /// last copies from `spare`, a set of the same layout.
    void write(GuestThread& g, u64 set, u32 slice, u32 way, u64 spare) {
        const usize mark = g.mark();
        constexpr GuestAddr info = at64(vk::DescriptorBufferInfo_size), stride = at64(vk::WriteDescriptorSet_size),
                            copy = at64(vk::CopyDescriptorSet_size);
        const GuestAddr infos = g.scratch(2 * info), writes = g.scratch(2 * stride), copies = g.scratch(2 * copy);
        for (u32 i = 0; i < 2; ++i) {
            g.put64(infos + i * info, i == 0 ? m_in : m_out);
            g.put64(infos + i * info + at64(vk::DescriptorBufferInfo_offset), i == 0 && dynamic() ? 0 : u64{slice} * kSlice);
            g.put64(infos + i * info + at64(vk::DescriptorBufferInfo_range), kSlice);
            const GuestAddr at = writes + i * stride;
            g.put32(at, vk::WriteDescriptorSet_type);
            g.put64(at + at64(vk::WriteDescriptorSet_dstSet), way == 3 ? spare : set);
            g.put32(at + at64(vk::WriteDescriptorSet_dstBinding), i);
            g.put32(at + at64(vk::WriteDescriptorSet_descriptorCount), 1);
            g.put32(at + at64(vk::WriteDescriptorSet_descriptorType),
                    i == 0 ? m_input : vk::descriptor_storage_buffer);
            g.put64(at + at64(vk::WriteDescriptorSet_pBufferInfo), infos + i * info);
            const GuestAddr from = copies + i * copy;
            g.put32(from, vk::CopyDescriptorSet_type);
            g.put64(from + at64(vk::CopyDescriptorSet_srcSet), spare);
            g.put32(from + at64(vk::CopyDescriptorSet_srcBinding), i);
            g.put64(from + at64(vk::CopyDescriptorSet_dstSet), set);
            g.put32(from + at64(vk::CopyDescriptorSet_dstBinding), i);
            g.put32(from + at64(vk::CopyDescriptorSet_descriptorCount), 1);
        }
        switch (way) {
        case 0: g.call(&VM::impl_vkUpdateDescriptorSets, {v.device, 2, writes, 0, 0}); break;
        case 1: g.call(&VM::impl_vkUpdateDescriptorSetWithTemplate, {v.device, set, update_template, infos}); break;
        case 2:
            g.call(&VM::impl_vkUpdateDescriptorSets, {v.device, 1, writes + stride, 0, 0});
            g.call(&VM::impl_vkUpdateDescriptorSets, {v.device, 1, writes, 0, 0});
            break;
        default: g.call(&VM::impl_vkUpdateDescriptorSets, {v.device, 2, writes, 2, copies}); break;
        }
        g.rewind(mark);
    }
    void bind(GuestThread& g, u64 command, u64 set, u32 input = 0) {
        const usize mark = g.mark();
        const GuestAddr list = g.scratch(8), offset = g.scratch(4);
        g.put64(list, set);
        g.put32(offset, input * kSlice);
        g.call(&VM::impl_vkCmdBindPipeline, {command, vk::bind_compute, pipeline});
        g.call(&VM::impl_vkCmdBindDescriptorSets, {command, vk::bind_compute, layout, 0, 1, list, dynamic(), offset});
        g.rewind(mark);
    }
    void dispatch(GuestThread& g, u64 command, u64 set, u32 input = 0) {
        bind(g, command, set, input);
        g.call(&VM::impl_vkCmdDispatch, {command, 1, 1, 1});
    }

    void put(u32 slice, u32 value) {
        const u32 empty = 0;
        std::memcpy(m_in_host + usize{slice} * kSlice, &value, 4);
        std::memcpy(m_out_host + usize{slice} * kSlice, &empty, 4);
    }
    [[nodiscard]] u32 result(u32 slice) const {
        u32 value = 0;
        std::memcpy(&value, m_out_host + usize{slice} * kSlice, 4);
        return value;
    }
    [[nodiscard]] static u32 expected(u32 value) { return value * 3 + 1; }
    [[nodiscard]] bool dynamic() const { return m_input == vk::descriptor_uniform_buffer_dynamic; }

    VulkanGuest& v;
    u64 set_layout{0}, layout{0}, pipeline{0}, update_template{0};

private:
    const u32 m_input;
    u64 m_in{0}, m_out{0};
    GuestAddr m_in_at{0}, m_out_at{0};
    Byte *m_in_host{nullptr}, *m_out_host{nullptr};
};

#define REQUIRE_METAL() \
    if (!::vitreo::graphics::MetalDevice::instance().available()) GTEST_SKIP() << "no Metal device"

/// std::barrier, but one Thread Sanitizer can follow: libc++ keeps the real
/// one's atomics in its dylib, which is not instrumented, and every hand-over
/// of a command buffer through it is reported as a race.
class Meeting {
public:
    explicit Meeting(u32 count) : m_count(count) {}
    void arrive_and_wait() {
        std::unique_lock lock(m_mutex);
        const u32 round = m_round;
        if (++m_arrived == m_count) {
            m_arrived = 0;
            ++m_round;
            m_changed.notify_all();
        } else {
            m_changed.wait(lock, [&] { return m_round != round; });
        }
    }

private:
    const u32 m_count;
    u32 m_arrived{0}, m_round{0};
    std::mutex m_mutex;
    std::condition_variable m_changed;
};

/// Six threads build sets of their own pools in every way there is while the
/// main thread submits their last round and retires the one before. Each
/// dispatch must have read and written the slices its set named when it was
/// recorded.
TEST(VulkanSetLifetimes, ThreadsBuildSetsWhileOthersAreSubmittedAndRetired) {
    REQUIRE_METAL();
    constexpr u32 kThreads = 6, kRounds = 40, kSets = 24, kSlots = 3;
    VulkanGuest v(kThreads);
    Slices slices(v, kThreads * kSlots * kSets);
    std::array<std::array<u64, kSlots>, kThreads> commands{}, pools{};
    std::array<u64, kSlots> fences{};
    for (u64& fence : fences) fence = v.fence(false);
    for (u32 t = 0; t < kThreads; ++t) {
        for (u64& command : commands[t]) command = v.command_buffers(v.command_pool(2), 1)[0];
        for (u64& pool : pools[t]) pool = slices.pool(v.main(), kSets + 1, t % 3 == 1 ? vk::descriptor_pool_free_set : 0);
    }
    const auto slice_of = [&](u32 t, u32 slot, u32 set) { return (t * kSlots + slot) * kSets + set; };
    const auto value_of = [](u32 t, u32 round, u32 set) { return (round * 64 + t) * 1024 + set; };
    std::array<std::atomic<u32>, kThreads> refused{};
    Meeting round_start(kThreads + 1), round_end(kThreads + 1);
    std::vector<std::thread> threads;
    for (u32 t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t] {
            GuestThread& g = v.worker(t);
            std::array<std::vector<u64>, kSlots> sets;
            const auto check = [&](bool ok) { if (!ok) refused[t].fetch_add(1); };
            for (u32 round = 0; round < kRounds; ++round) {
                round_start.arrive_and_wait();
                const u32 slot = round % kSlots;
                if (t % 3 == 0) {
                    check(slices.reset(g, pools[t][slot]) == 0);
                } else if (t % 3 == 1 && !sets[slot].empty()) {
                    // Not in the order they were allocated, and in two calls.
                    std::rotate(sets[slot].begin(), sets[slot].begin() + round % kSets, sets[slot].end());
                    const std::span<const u64> all(sets[slot]);
                    check(slices.free(g, pools[t][slot], all.first(7)) == 0);
                    check(slices.free(g, pools[t][slot], all.subspan(7)) == 0);
                } else if (t % 3 == 2) {
                    g.call(&VM::impl_vkDestroyDescriptorPool, {v.device, pools[t][slot], 0});
                    pools[t][slot] = slices.pool(g, kSets + 1);
                }
                sets[slot] = slices.allocate(g, pools[t][slot], 1);
                while (sets[slot].size() < kSets + 1) {
                    const auto more = slices.allocate(g, pools[t][slot], std::min<u32>(5, kSets + 1 - sets[slot].size()));
                    check(!more.empty());
                    if (more.empty()) break;
                    sets[slot].insert(sets[slot].end(), more.begin(), more.end());
                }
                const u64 command = commands[t][slot];
                check(v.begin(g, command) == 0);
                for (u32 i = 0; i < kSets && i + 1 < sets[slot].size(); ++i) {
                    slices.put(slice_of(t, slot, i), value_of(t, round, i));
                    slices.write(g, sets[slot][i], slice_of(t, slot, i), (i + round) % 4, sets[slot][kSets]);
                    slices.dispatch(g, command, sets[slot][i]);
                }
                v.full_barrier(g, command);
                check(g.call(&VM::impl_vkEndCommandBuffer, {command}) == 0);
                round_end.arrive_and_wait();
            }
        });
    }
    const auto submit = [&](u32 round) {
        std::vector<u64> list;
        for (const auto& mine : commands) list.push_back(mine[round % kSlots]);
        EXPECT_EQ(v.submit(v.main(), list, fences[round % kSlots]), 0u) << "round " << round;
    };
    const auto retire = [&](u32 round) {
        EXPECT_EQ(v.wait(v.main(), fences[round % kSlots]), 0u);
        for (u32 t = 0; t < kThreads; ++t) {
            for (u32 i = 0; i < kSets; ++i) {
                EXPECT_EQ(slices.result(slice_of(t, round % kSlots, i)), Slices::expected(value_of(t, round, i)))
                    << "round " << round << " thread " << t << " set " << i;
            }
        }
        EXPECT_EQ(v.reset(v.main(), fences[round % kSlots]), 0u);
    };
    for (u32 round = 0; round < kRounds; ++round) {
        round_start.arrive_and_wait();
        if (round >= 1) submit(round - 1);
        if (round >= 2) retire(round - 2);
        round_end.arrive_and_wait();
    }
    for (auto& thread : threads) thread.join();
    submit(kRounds - 1);
    retire(kRounds - 2);
    retire(kRounds - 1);
    for (u32 t = 0; t < kThreads; ++t) EXPECT_EQ(refused[t].load(), 0u) << "thread " << t;
}

/// "Fences ... Once signaled, the implementation has completed the submission":
/// from then on its sets may be freed, written and reset, and its command
/// buffer recorded over. Four threads do so at once, sharing the queue.
TEST(VulkanSetLifetimes, ASignalledFenceMakesTheSetsFreeAtOnce) {
    REQUIRE_METAL();
    constexpr u32 kThreads = 4, kRounds = 60, kSets = 8;
    VulkanGuest v(kThreads);
    Slices slices(v, kThreads * kSets);
    std::array<u64, kThreads> pools{}, commands{}, fences{};
    for (u32 t = 0; t < kThreads; ++t) {
        pools[t] = slices.pool(v.main(), kSets, vk::descriptor_pool_free_set);
        commands[t] = v.command_buffers(v.command_pool(2), 1)[0];
        fences[t] = v.fence(false);
    }
    std::mutex queue;
    std::array<std::atomic<u32>, kThreads> refused{}, wrong{};
    std::vector<std::thread> threads;
    for (u32 t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t] {
            GuestThread& g = v.worker(t);
            const auto check = [&](bool ok) { if (!ok) refused[t].fetch_add(1); };
            for (u32 round = 0; round < kRounds; ++round) {
                const auto sets = slices.allocate(g, pools[t], kSets);
                check(sets.size() == kSets);
                check(v.begin(g, commands[t]) == 0);
                for (u32 i = 0; i < sets.size(); ++i) {
                    slices.put(t * kSets + i, round * kSets + i);
                    slices.write(g, sets[i], t * kSets + i, i % 3, 0);
                    slices.dispatch(g, commands[t], sets[i]);
                }
                v.full_barrier(g, commands[t]);
                check(g.call(&VM::impl_vkEndCommandBuffer, {commands[t]}) == 0);
                {
                    std::lock_guard lock(queue);
                    const u64 list[] = {commands[t]};
                    check(v.submit(g, list, fences[t]) == 0);
                }
                check(v.wait(g, fences[t]) == 0);
                check(round % 2 == 0 ? slices.reset(g, pools[t]) == 0 : slices.free(g, pools[t], sets) == 0);
                for (u32 i = 0; i < kSets; ++i) {
                    if (slices.result(t * kSets + i) != Slices::expected(round * kSets + i)) wrong[t].fetch_add(1);
                }
                check(v.reset(g, fences[t]) == 0);
            }
        });
    }
    for (auto& thread : threads) thread.join();
    for (u32 t = 0; t < kThreads; ++t) {
        EXPECT_EQ(refused[t].load(), 0u) << "thread " << t;
        EXPECT_EQ(wrong[t].load(), 0u) << "thread " << t;
    }
}

/// VUID-vkFreeDescriptorSets-pDescriptorSets-00309, -vkResetDescriptorPool-
/// descriptorPool-00313, -vkDestroyDescriptorPool-descriptorPool-00303 and
/// -vkUpdateDescriptorSets-None-03047: a set that a pending command buffer
/// uses, also through a secondary, stays as it is. The host is kept from the
/// mistake; the same calls work once the command buffer has run.
TEST(VulkanSetLifetimes, APendingCommandBufferKeepsItsSetsAndThoseOfItsSecondaries) {
    REQUIRE_METAL();
    VulkanGuest v(0);
    Slices slices(v, 4);
    GuestThread& g = v.main();
    const u64 pool = slices.pool(g, 3, vk::descriptor_pool_free_set);
    const auto sets = slices.allocate(g, pool, 3);
    ASSERT_EQ(sets.size(), 3u);
    for (u32 i = 0; i < 3; ++i) {
        slices.put(i, 100 + i);
        slices.write(g, sets[i], i, 0, 0);
    }
    slices.put(3, 200);
    const u64 command_pool = v.command_pool(2);
    const u64 primary = v.command_buffers(g, command_pool, 1)[0];
    const u64 secondary = v.command_buffers(g, command_pool, 1, true)[0];
    ASSERT_EQ(v.begin(g, secondary), 0u);
    slices.dispatch(g, secondary, sets[0]);
    ASSERT_EQ(g.call(&VM::impl_vkEndCommandBuffer, {secondary}), 0u);
    ASSERT_EQ(v.begin(g, primary), 0u);
    const GuestAddr list = g.scratch(8);
    g.put64(list, secondary);
    g.call(&VM::impl_vkCmdExecuteCommands, {primary, 1, list});
    slices.dispatch(g, primary, sets[1]);
    v.full_barrier(g, primary);
    ASSERT_EQ(g.call(&VM::impl_vkEndCommandBuffer, {primary}), 0u);
    const u64 semaphore = v.timeline();
    const u64 commands[] = {primary};
    ASSERT_EQ(v.submit(g, commands, 0, semaphore, 1), 0u);

    for (u32 i = 0; i < 2; ++i) {
        EXPECT_NE(slices.free(g, pool, std::span(sets).subspan(i, 1)), 0u) << i;
        slices.write(g, sets[i], 3, i, 0);  // refused: it still writes slice i
    }
    EXPECT_NE(slices.free(g, pool, sets), 0u);  // none of them, the idle one included
    EXPECT_NE(slices.reset(g, pool), 0u);
    g.call(&VM::impl_vkDestroyDescriptorPool, {v.device, pool, 0});
    for (const u64 set : sets) EXPECT_NE(v.manager.descriptor_table_for_test(set), nullptr);
    EXPECT_EQ(slices.free(g, pool, std::span(sets).subspan(2, 1)), 0u);  // recorded nowhere
    EXPECT_EQ(v.manager.descriptor_table_for_test(sets[2]), nullptr);

    ASSERT_EQ(v.signal(g, semaphore, 1), 0u);
    ASSERT_EQ(v.wait_idle(g), 0u);
    EXPECT_EQ(slices.result(0), Slices::expected(100));
    EXPECT_EQ(slices.result(1), Slices::expected(101));
    EXPECT_EQ(slices.result(3), 0u);
    EXPECT_EQ(slices.free(g, pool, std::span(sets).first(1)), 0u);
    EXPECT_NE(slices.free(g, pool, std::span(sets).first(1)), 0u);  // freed already
    EXPECT_EQ(slices.reset(g, pool), 0u);
    EXPECT_EQ(slices.allocate(g, pool, 3).size(), 3u);
}

/// "Updating the descriptors of a set that was bound invalidates the command
/// buffer" (spec "Command Buffer Lifecycle"), and so does freeing it: such a
/// command buffer is not executed, also when the set's memory serves a new set.
TEST(VulkanSetLifetimes, ACommandBufferWhoseSetChangedIsNotSubmitted) {
    REQUIRE_METAL();
    VulkanGuest v(0);
    Slices slices(v, 2);
    GuestThread& g = v.main();
    const u64 pool = slices.pool(g, 1, vk::descriptor_pool_free_set);
    const u64 command = v.command_buffers(v.command_pool(2), 1)[0];
    const u64 commands[] = {command};
    for (const bool freed : {false, true}) {
        u64 set = slices.allocate(g, pool, 1).at(0);
        slices.put(0, 5);
        slices.write(g, set, 0, 0, 0);
        ASSERT_EQ(v.begin(g, command), 0u);
        slices.dispatch(g, command, set);
        ASSERT_EQ(g.call(&VM::impl_vkEndCommandBuffer, {command}), 0u);
        if (freed) {
            ASSERT_EQ(slices.free(g, pool, std::span(&set, 1)), 0u);
            const u64 next = slices.allocate(g, pool, 1).at(0);
            EXPECT_NE(next, set);
            set = next;
        }
        slices.write(g, set, 1, 0, 0);
        EXPECT_NE(v.submit(g, commands, 0), 0u);
        EXPECT_EQ(v.wait_idle(g), 0u);
        EXPECT_EQ(slices.result(0), 0u);
        ASSERT_EQ(slices.reset(g, pool), 0u);
    }
}

/// What the calls of a command buffer write for the GPU (here the dynamic
/// offsets of its dispatches) lies in memory that later recordings reuse. A
/// primary shares that of the secondaries it executed: it does not write its
/// own over theirs, and when both are recorded over, it serves one new
/// recording, not two at a time.
TEST(VulkanSetLifetimes, ScratchMemoryServesOneRecordingAtATime) {
    REQUIRE_METAL();
    constexpr u32 kSets = 4;
    VulkanGuest v(0);
    Slices slices(v, 3 * kSets, true);
    GuestThread& g = v.main();
    const u64 pool = slices.pool(g, kSets);
    const auto sets = slices.allocate(g, pool, kSets);
    ASSERT_EQ(sets.size(), kSets);
    for (u32 i = 0; i < kSets; ++i) slices.write(g, sets[i], i, 0, 0);
    const u64 command_pool = v.command_pool(2);
    const auto primaries = v.command_buffers(g, command_pool, kSets);
    const u64 secondary = v.command_buffers(g, command_pool, 1, true)[0];
    const GuestAddr list = g.scratch(8);
    g.put64(list, secondary);
    const auto end = [&](u64 command) { ASSERT_EQ(g.call(&VM::impl_vkEndCommandBuffer, {command}), 0u); };
    for (u32 round = 0; round < 4; ++round) {
        for (u32 i = 0; i < 3 * kSets; ++i) slices.put(i, 1000 * (round + 1) + i);
        ASSERT_EQ(v.begin(g, secondary), 0u);
        slices.dispatch(g, secondary, sets[0], kSets);
        end(secondary);
        ASSERT_EQ(v.begin(g, primaries[0]), 0u);
        g.call(&VM::impl_vkCmdExecuteCommands, {primaries[0], 1, list});
        slices.dispatch(g, primaries[0], sets[1], kSets + 1);
        v.full_barrier(g, primaries[0]);
        end(primaries[0]);
        ASSERT_EQ(v.submit(g, std::span(primaries).first(1), 0), 0u);
        ASSERT_EQ(v.wait_idle(g), 0u);
        EXPECT_EQ(slices.result(0), Slices::expected(1000 * (round + 1) + kSets));
        EXPECT_EQ(slices.result(1), Slices::expected(1000 * (round + 1) + kSets + 1));
        // Both over again, then several recorded before any of them runs.
        ASSERT_EQ(g.call(&VM::impl_vkResetCommandBuffer, {secondary, 0}), 0u);
        ASSERT_EQ(g.call(&VM::impl_vkResetCommandBuffer, {primaries[0], 0}), 0u);
        for (u32 i = 0; i < kSets; ++i) {
            ASSERT_EQ(v.begin(g, primaries[i]), 0u);
            slices.dispatch(g, primaries[i], sets[i], 2 * kSets + i);
            v.full_barrier(g, primaries[i]);
            end(primaries[i]);
        }
        ASSERT_EQ(v.submit(g, primaries, 0), 0u);
        ASSERT_EQ(v.wait_idle(g), 0u);
        for (u32 i = 0; i < kSets; ++i) {
            EXPECT_EQ(slices.result(i), Slices::expected(1000 * (round + 1) + 2 * kSets + i)) << "round " << round << " " << i;
        }
    }
}

/// Freeing a command buffer while vkQueueSubmit looks at it is the app's
/// mistake (VkCommandBuffer is externally synchronized), but not one that may
/// bring the runtime down: the submission holds what it walks.
TEST(VulkanSetLifetimes, ACommandBufferFreedDuringItsSubmissionDoesNoHarm) {
    REQUIRE_METAL();
    constexpr u32 kRounds = 60, kBinds = 1500;
    VulkanGuest v(1);
    Slices slices(v, 1);
    GuestThread &g = v.main(), &other = v.worker(0);
    const u64 pool = slices.pool(g, 1), command_pool = v.command_pool(2);
    slices.put(0, 9);
    GuestAddr mapped = 0;
    const u64 vertices = v.buffer(256, vk::buffer_vertex_usage, v.host_memory(0x1000, mapped), 0);
    const GuestAddr buffers = g.scratch(16), offsets = g.scratch(16), freed = other.scratch(8);
    g.put64(buffers, vertices);
    Meeting start(2);
    std::atomic<u64> victim{0};
    std::thread thief([&] {
        for (u32 round = 0; round < kRounds; ++round) {
            start.arrive_and_wait();
            for (u32 spin = 0; spin < round * 40; ++spin) std::atomic_signal_fence(std::memory_order_seq_cst);
            other.put64(freed, victim.load());
            other.call(&VM::impl_vkFreeCommandBuffers, {v.device, command_pool, 1, freed});
            start.arrive_and_wait();
        }
    });
    for (u32 round = 0; round < kRounds; ++round) {
        const auto sets = slices.allocate(g, pool, 1);
        EXPECT_EQ(sets.size(), 1u);
        slices.write(g, sets.at(0), 0, 0, 0);
        const u64 command = v.command_buffers(g, command_pool, 1)[0];
        EXPECT_EQ(v.begin(g, command), 0u);
        for (u32 i = 0; i < kBinds; ++i) {
            g.call(&VM::impl_vkCmdBindVertexBuffers, {command, 0, 1, buffers, offsets});
        }
        slices.dispatch(g, command, sets[0]);
        EXPECT_EQ(g.call(&VM::impl_vkEndCommandBuffer, {command}), 0u);
        victim = command;
        const u64 list[] = {command};
        start.arrive_and_wait();
        (void)v.submit(g, list, 0);
        start.arrive_and_wait();
        EXPECT_EQ(v.wait_idle(g), 0u);
        // Whatever became of the command buffer, its set is idle again.
        EXPECT_EQ(slices.reset(g, pool), 0u);
    }
    thief.join();
}

}  // namespace
}  // namespace vitreo::test
