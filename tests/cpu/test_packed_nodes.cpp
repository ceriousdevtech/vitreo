// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file test_packed_nodes.cpp
/// @brief The storage of the JIT's per-block tables: NodePool, AddressIndex,
///        and the block and translation tables made of them.

#include <core/cpu/jit/block_cache.hpp>
#include <core/cpu/jit/jit_compile_memo.hpp>
#include <core/cpu/jit/packed_nodes.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <list>
#include <map>
#include <random>
#include <set>
#include <unordered_map>
#include <vector>

namespace vitreo::cpu::jit {
namespace {

struct TestNode {
    GuestAddr addr;
    u64 payload[7];
};

TEST(PackedNodesTest, PoolGivesEachNodeItsOwnStorageAndTakesItBack) {
    int owner = 0;
    NodePool<TestNode> pool(&owner);
    std::mt19937_64 random(7);
    std::map<u32, u64> live;
    u32 highest = 0;
    for (int step = 0; step < 60000; ++step) {
        // Grows to thousands of nodes, shrinks to none, and grows again.
        const bool grow = (step / 10000) % 2 == 0 ? random() % 4 != 0 : random() % 4 == 0;
        if (grow || live.empty()) {
            const u32 number = pool.take();
            ASSERT_NE(number, 0u);
            ASSERT_FALSE(live.contains(number));
            const u64 value = random();
            auto* node = new (pool.storage(number)) TestNode{value, {}};
            std::fill(std::begin(node->payload), std::end(node->payload), value);
            ASSERT_EQ(pool.number_of(node), number);
            ASSERT_EQ(pool.owner_of(node), &owner);
            live.emplace(number, value);
            highest = std::max(highest, number);
        } else {
            auto it = live.lower_bound(static_cast<u32>(random() % (highest + 1)));
            if (it == live.end()) it = live.begin();
            pool.give_back(it->first);
            live.erase(it);
        }
    }
    for (const auto& [number, value] : live) {
        const TestNode& node = pool.at(number);
        ASSERT_EQ(node.addr, value);
        for (const u64 word : node.payload) ASSERT_EQ(word, value);
    }
}

TEST(PackedNodesTest, IndexAnswersLikeAMapThroughGrowthAndRemoval) {
    NodePool<TestNode> pool;
    AddressIndex index;
    const auto address_of = [&](u32 number) { return pool.at(number).addr; };
    std::unordered_map<GuestAddr, u32> model;
    std::vector<GuestAddr> addrs;
    std::mt19937_64 random(11);
    EXPECT_EQ(index.find(0, address_of), 0u);
    // Block starts: close together in a few places, address 0 among them. In
    // the second part they are closer than blocks are, so that many ask for
    // the same few slots and most lie far from theirs.
    const GuestAddr bases[] = {0, 0x140000000, 0x7FF812340000};
    for (int step = 0; step < 240000; ++step) {
        const GuestAddr addr = bases[random() % 3] + random() % (step < 120000 ? 9000 : 500);
        const auto known = model.find(addr);
        ASSERT_EQ(index.find(addr, address_of), known == model.end() ? 0u : known->second);
        switch (random() % 4) {
        case 0:
        case 1:
            if (known == model.end()) {
                const u32 number = pool.take();
                new (pool.storage(number)) TestNode{addr, {}};
                index.add(addr, number, address_of);
                model.emplace(addr, number);
            }
            break;
        case 2:
            if (known != model.end()) {
                index.remove(addr, known->second, address_of);
                pool.give_back(known->second);
                model.erase(known);
            }
            break;
        default:
            if (known != model.end()) {
                const u32 number = pool.take();
                new (pool.storage(number)) TestNode{addr, {}};
                index.replace(addr, known->second, number);
                pool.give_back(known->second);
                known->second = number;
            }
        }
        ASSERT_EQ(index.size(), model.size());
    }
    std::set<u32> seen;
    index.for_each([&](u32 number) { seen.insert(number); });
    std::set<u32> expected;
    for (const auto& [addr, number] : model) {
        EXPECT_EQ(index.find(addr, address_of), number);
        expected.insert(number);
    }
    EXPECT_EQ(seen, expected);
}

// The table against a list and a map: same blocks, same order of use, and a
// block keeps its address until it is removed.
TEST(PackedNodesTest, BlockTableKeepsBlocksInOrderOfUse) {
    BlockCache owner(16);
    BlockTable table(&owner);
    struct Known { GuestAddr addr; BasicBlock* block; };
    std::list<Known> model;  // newest first
    std::mt19937_64 random(3);
    const auto find = [&](GuestAddr addr) {
        return std::find_if(model.begin(), model.end(),
                            [&](const Known& k) { return k.addr == addr; });
    };
    const auto check = [&] {
        ASSERT_EQ(table.size(), model.size());
        auto at = model.begin();
        table.for_each([&](const BasicBlock& block) {
            ASSERT_NE(at, model.end());
            EXPECT_EQ(&block, at->block);
            EXPECT_EQ(block.start_addr, at->addr);
            EXPECT_EQ(block.execution_count, static_cast<u32>(at->addr * 3));
            EXPECT_EQ(BlockTable::owner_of(block), &owner);
            ++at;
        });
        ASSERT_EQ(at, model.end());
        EXPECT_EQ(table.oldest(), model.empty() ? nullptr : model.back().block);
    };
    for (int step = 0; step < 20000; ++step) {
        const GuestAddr addr = 0x1000 + random() % 700;
        const auto known = find(addr);
        ASSERT_EQ(table.find(addr), known == model.end() ? nullptr : known->block);
        if (known == model.end()) {
            BasicBlock block;
            block.start_addr = addr;
            block.execution_count = static_cast<u32>(addr * 3);
            BasicBlock* const added = table.add(std::move(block));
            EXPECT_TRUE(added->in_cache.value);
            const BasicBlock copy = *added;
            EXPECT_FALSE(copy.in_cache.value);
            model.push_front({addr, added});
        } else if (random() % 5 < 2) {
            table.make_newest(known->block);
            model.splice(model.begin(), model, known);
        } else {
            table.remove(known->block);
            model.erase(known);
        }
        if (step % 1000 == 0) check();
        if (step == 10000) {
            table.clear();
            model.clear();
        }
    }
    check();
}

class CompiledTableTest : public ::testing::Test {
protected:
    using Memo = JitCompileMemo;
    using Table = Memo::CompiledTable;

    static Memo::CompiledKey key(GuestAddr addr, u64 hash, u32 policy = 0) {
        Memo::CompiledKey out{};
        out.start_addr = addr;
        out.code_hash = hash;
        out.pin_layout = 0x1122334455667788ull + policy;
        out.guest_size = static_cast<u32>(hash % 90) + 1;
        out.is_64bit = policy & 1;
        out.native_ud2 = policy & 2;
        out.forward_join_state = policy & 4;
        out.native_callret = policy & 8;
        out.call_cont_inline = policy & 16;
        out.native_callret_arena = policy & 32;
        out.ir_policy = policy * 77;
        out.jit_view = policy & 1;
        out.inchain_thunks = policy & 2;
        out.cold_residency = policy & 4;
        out.cold_eager = policy & 8;
        out.relayout_epoch = policy / 3;
        return out;
    }
    static std::vector<Memo::DirectLinkMeta> links(GuestAddr addr, usize count) {
        std::vector<Memo::DirectLinkMeta> out;
        for (usize i = 0; i < count; ++i) {
            out.push_back({static_cast<u32>(20 + i * 24), static_cast<u32>(i * 24),
                           addr - 1000 + i * 555});
        }
        return out;
    }
    static Memo::CompiledRecord record(u64 seed, std::vector<Memo::DirectLinkMeta> links) {
        Memo::CompiledRecord out{};
        out.code = reinterpret_cast<void*>(seed * 64);
        out.memory = reinterpret_cast<GuestMemory*>((seed % 2 + 1) * 4096);
        out.arena_generation = seed << 33;
        out.code_size = static_cast<u32>(seed * 4);
        out.native_insns = static_cast<u32>(seed + 1);
        out.link_code_offset = static_cast<u32>(seed + 2);
        out.call_code_offset = static_cast<u32>(~seed);
        out.instruction_count = static_cast<u32>(seed + 3);
        out.terminal_opcode = static_cast<u16>(seed + 4);
        out.cold_offset = static_cast<u16>(seed + 5);
        out.cold_size = static_cast<u16>(seed + 6);
        out.requires_protection_lease = seed & 1;
        out.ends_with_branch = seed & 2;
        out.has_delegate = seed & 4;
        out.links = std::move(links);
        return out;
    }
    static void expect_same(const Table& table, const Memo::CompiledEntry& got,
                            const Memo::CompiledRecord& want) {
        EXPECT_EQ(got.record.code, want.code);
        EXPECT_EQ(got.record.memory, want.memory);
        EXPECT_EQ(got.record.arena_generation, want.arena_generation);
        EXPECT_EQ(got.record.code_size, want.code_size);
        EXPECT_EQ(got.record.native_insns, want.native_insns);
        EXPECT_EQ(got.record.link_code_offset, want.link_code_offset);
        EXPECT_EQ(got.record.call_code_offset, want.call_code_offset);
        EXPECT_EQ(got.record.instruction_count, want.instruction_count);
        EXPECT_EQ(got.record.terminal_opcode, want.terminal_opcode);
        EXPECT_EQ(got.record.cold_offset, want.cold_offset);
        EXPECT_EQ(got.record.cold_size, want.cold_size);
        EXPECT_EQ(got.record.requires_protection_lease, want.requires_protection_lease);
        EXPECT_EQ(got.record.ends_with_branch, want.ends_with_branch);
        EXPECT_EQ(got.record.has_delegate, want.has_delegate);
        std::vector<Memo::DirectLinkMeta> got_links{{9, 9, 9}};
        table.copy_links(got, got_links);
        ASSERT_EQ(got_links.size(), want.links.size());
        for (usize i = 0; i < got_links.size(); ++i) {
            EXPECT_EQ(got_links[i].patch_offset, want.links[i].patch_offset);
            EXPECT_EQ(got_links[i].gen_offset, want.links[i].gen_offset);
            EXPECT_EQ(got_links[i].target, want.links[i].target);
        }
    }
};

TEST_F(CompiledTableTest, ReturnsEveryFieldAndEveryLinkItWasGiven) {
    Table table;
    EXPECT_FALSE(table.contains(0));
    std::map<GuestAddr, std::pair<Memo::CompiledKey, Memo::CompiledRecord>> model;
    for (u32 i = 0; i < 1500; ++i) {
        const GuestAddr addr = 0x7FF800000000 + i * 7;
        auto made = record(i + 1, links(addr, i % 13));
        if (i % 50 == 3) made.links.resize(1), made.links[0].target = 0x10;          // far
        if (i % 50 == 4) made.links.resize(1), made.links[0].patch_offset = 0x40000;  // wide
        if (i % 50 == 5) made.links.resize(1), made.links[0].gen_offset = 6;          // odd
        const auto k = key(addr, i * 0x9E3779B97F4A7C15ull, i % 40);
        ASSERT_TRUE(table.add(k, made));
        model.emplace(addr, std::pair{k, made});
    }
    usize visited = 0;
    table.for_each([&](const Memo::CompiledEntry& e) {
        ++visited;
        const auto& [k, made] = model.at(e.key.start_addr);
        EXPECT_TRUE(e.key == k);
        expect_same(table, e, made);
    });
    EXPECT_EQ(visited, model.size());
    for (const auto& [addr, made] : model) {
        Memo::CompiledEntry found;
        ASSERT_TRUE(table.find(made.first, found));
        EXPECT_TRUE(found.key == made.first);
        auto other = made.first;
        other.cold_eager = !other.cold_eager;
        EXPECT_FALSE(table.find(other, found));
    }
}

TEST_F(CompiledTableTest, KeepsSeveralTranslationsOfAnAddressOldestFirst) {
    std::mt19937_64 random(5);
    Table table;
    std::map<GuestAddr, std::vector<std::pair<Memo::CompiledKey, Memo::CompiledRecord>>> model;
    u64 serial = 0;
    for (int step = 0; step < 20000; ++step) {
        const GuestAddr addr = 0x401000 + random() % 200;
        auto& at = model[addr];
        ASSERT_EQ(table.count(addr), at.size());
        ASSERT_EQ(table.contains(addr), !at.empty());
        if (random() % 2 == 0 && at.size() < 6) {
            ++serial;
            const auto k = key(addr, serial, static_cast<u32>(serial % 5));
            const auto made = record(serial, links(addr, serial % 8));
            ASSERT_TRUE(table.add(k, made));
            at.emplace_back(k, made);
        } else {
            const u64 bit = random() % 3;
            const auto retire = [&](u64 hash) { return hash % 3 == bit; };
            table.erase_if(addr, [&](const Memo::CompiledEntry& e) {
                return retire(e.key.code_hash);
            });
            std::erase_if(at, [&](const auto& p) { return retire(p.first.code_hash); });
        }
        usize i = 0;
        table.for_each_at(addr, [&](const Memo::CompiledEntry& e) {
            ASSERT_LT(i, at.size());
            EXPECT_TRUE(e.key == at[i].first);
            expect_same(table, e, at[i].second);
            ++i;
        });
        ASSERT_EQ(i, at.size());
    }
    table.clear();
    EXPECT_TRUE(table.empty());
    for (const auto& [addr, at] : model) EXPECT_FALSE(table.contains(addr));
}

}  // namespace
}  // namespace vitreo::cpu::jit
