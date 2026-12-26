// SPDX-License-Identifier: LGPL-2.1-only
//
// D3D11Manager object identity (winapi/graphics/d3d11/d3d11_object_table.hpp).
//
// Expected values come from the contract, not from Vitreo output:
//  - one guest address names at most one live object (§2.1 "an address is
//    handed to one live object");
//  - a slot's gen is monotonic and bumps when its record is destroyed;
//  - a destroyed record's memory is reused only once the retire epoch has
//    advanced past its retire epoch + 1 (§3.4 step 4);
//  - after the final release a lookup misses (the dead-interface path), and
//    a racing reader either misses, fails try_retain at 0, or fails the gen
//    re-check; it never obtains a destroyed record (§2.1 illegal race);
//  - destruction runs exactly once (IUnknown::Release, Learn).

#include <gtest/gtest.h>

#include "winapi/graphics/d3d11/d3d11_object_table.hpp"
#include "winapi/graphics/d3d11/d3d11_registry_map.hpp"

#include <atomic>
#include <memory>
#include <new>
#include <set>
#include <thread>
#include <vector>

namespace vitreo::winapi::d3d11_test {
namespace {

using d3d11::ObjectKind;
using d3d11::ObjectMap;
using d3d11::ObjectTable;
using d3d11::RecordHeader;

constexpr GuestAddr kArena = 0x7f12'3400'0000ull;

struct Rec : RecordHeader {
    GuestAddr stamp{0};
    std::atomic<u32>* destroyed{nullptr};

    Rec() = default;
    Rec(GuestAddr s, std::atomic<u32>* d) : stamp(s), destroyed(d) {}
    Rec(Rec&& o) noexcept
        : RecordHeader(o), stamp(o.stamp), destroyed(o.destroyed) {
        o.destroyed = nullptr;
    }
    ~Rec() {
        if (destroyed != nullptr) destroyed->fetch_add(1);
        stamp = 0xdead;
    }
};

// RegistryMap's per-thread find memo (d3d11_registry_map.hpp). The contract
// is the plain map's: find returns the element stored under the key now, or
// end() -- after an erase, a re-insert under the same key, another map of the
// same type, and a map rebuilt at the same address alike.
TEST(D3D11RegistryMap, FindAlwaysNamesTheCurrentElement) {
    using Map = d3d11::RegistryMap<GuestAddr, int>;
    Map a;
    Map b;
    a.try_emplace(0x1000, 1);
    b.try_emplace(0x1000, 2);
    ASSERT_NE(a.find(0x1000), a.end());
    EXPECT_EQ(a.find(0x1000)->second, 1);
    EXPECT_EQ(b.find(0x1000)->second, 2);
    EXPECT_EQ(a.find(0x1000)->second, 1);  // a memo hit, still a's element
    // Erased: a miss, not the memo.
    EXPECT_EQ(a.erase(0x1000), 1u);
    EXPECT_EQ(a.find(0x1000), a.end());
    EXPECT_EQ(b.find(0x1000)->second, 2);
    // Re-inserted under the same key: the new element.
    a.try_emplace(0x1000, 3);
    EXPECT_EQ(a.find(0x1000)->second, 3);
    // An erase of another key leaves this one found, with its value.
    a.try_emplace(0x2000, 4);
    EXPECT_EQ(a.erase(0x2000), 1u);
    EXPECT_EQ(a.find(0x1000)->second, 3);
    // take() and clear() are erases too.
    EXPECT_EQ(a.take(0x1000).value_or(0), 3);
    EXPECT_EQ(a.find(0x1000), a.end());
    a.try_emplace(0x1000, 5);
    EXPECT_EQ(a.find(0x1000)->second, 5);
    a.clear();
    EXPECT_EQ(a.find(0x1000), a.end());
    // A map destroyed and rebuilt in the same storage starts empty, whatever
    // this thread found in its predecessor.
    alignas(Map) unsigned char storage[sizeof(Map)];
    Map* first = new (storage) Map();
    first->try_emplace(0x3000, 6);
    EXPECT_EQ(first->find(0x3000)->second, 6);
    first->~Map();
    Map* second = new (storage) Map();
    EXPECT_EQ(second->find(0x3000), second->end());
    second->try_emplace(0x3000, 7);
    EXPECT_EQ(second->find(0x3000)->second, 7);
    second->~Map();
}

// The memo is per thread: an element another thread erased and replaced is
// never what this thread's next find returns.
TEST(D3D11RegistryMap, AnotherThreadsEraseIsSeen) {
    d3d11::RegistryMap<GuestAddr, int> map;
    map.try_emplace(0x1000, 1);
    EXPECT_EQ(map.find(0x1000)->second, 1);
    std::thread writer([&] {
        EXPECT_EQ(map.erase(0x1000), 1u);
        map.try_emplace(0x1000, 2);
    });
    writer.join();
    EXPECT_EQ(map.find(0x1000)->second, 2);
}

TEST(D3D11ObjectTable, InsertFindEraseIsOneLiveRecordPerAddress) {
    ObjectTable table;
    ObjectMap<Rec> map(table, ObjectKind::Buffer);
    const GuestAddr a = kArena;
    EXPECT_EQ(map.find_live(a), nullptr);
    auto [rec, inserted] = map.emplace(a, Rec{a, nullptr});
    ASSERT_TRUE(inserted);
    EXPECT_EQ(rec->stamp, a);
    EXPECT_EQ(map.find_live(a), rec);
    EXPECT_EQ(map.key_of(*rec), a);
    EXPECT_TRUE(map.contains(a));
    EXPECT_EQ(map.size(), 1u);
    // A second insert under a live address changes nothing.
    auto [again, second] = map.emplace(a, Rec{0x1234, nullptr});
    EXPECT_FALSE(second);
    EXPECT_EQ(again, rec);
    EXPECT_EQ(again->stamp, a);
    EXPECT_TRUE(map.erase(a));
    EXPECT_FALSE(map.erase(a));
    EXPECT_EQ(map.find_live(a), nullptr);
    EXPECT_TRUE(map.empty());
}

TEST(D3D11ObjectTable, KindsShareTheIndexWithoutSeeingEachOther) {
    ObjectTable table;
    ObjectMap<Rec> buffers(table, ObjectKind::Buffer);
    ObjectMap<Rec> textures(table, ObjectKind::Texture);
    const GuestAddr a = kArena + 0x40;
    ASSERT_TRUE(buffers.emplace(a, Rec{a, nullptr}).second);
    EXPECT_FALSE(textures.contains(a));
    EXPECT_EQ(textures.find_live(a), nullptr);
    // An internal key inside a live slot (a domain shader's hidden vertex
    // shader at `hidden | 1`) is still its own record.
    ASSERT_TRUE(textures.emplace(a | 1u, Rec{a | 1u, nullptr}).second);
    EXPECT_EQ(textures.find_live(a | 1u)->stamp, a | 1u);
    EXPECT_EQ(buffers.find_live(a)->stamp, a);
    EXPECT_FALSE(buffers.contains(a | 1u));
    EXPECT_TRUE(textures.erase(a | 1u));
    EXPECT_FALSE(textures.contains(a | 1u));
    EXPECT_TRUE(buffers.contains(a));
}

TEST(D3D11ObjectTable, IterationIsInsertionOrderAndToleratesErase) {
    ObjectTable table;
    ObjectMap<Rec> map(table, ObjectKind::Query);
    const std::vector<GuestAddr> keys = {kArena + 0x300, kArena + 0x40,
                                         kArena + 0x80000, kArena + 0x100};
    for (GuestAddr k : keys) ASSERT_TRUE(map.emplace(k, Rec{k, nullptr}).second);
    std::vector<GuestAddr> seen;
    for (auto& [key, rec] : map.entries()) {
        EXPECT_EQ(rec.stamp, key);
        seen.push_back(key);
        if (key == keys[1]) EXPECT_TRUE(map.erase(key));
        // Erasing a later entry from the body: the loop skips it.
        if (key == keys[0]) EXPECT_TRUE(map.erase(keys[3]));
    }
    EXPECT_EQ(seen, (std::vector<GuestAddr>{keys[0], keys[1], keys[2]}));
    EXPECT_EQ(map.size(), 2u);
    ASSERT_TRUE(map.emplace(keys[3], Rec{keys[3], nullptr}).second);
    EXPECT_EQ(map.erase_if([&](GuestAddr k, Rec&) { return k == keys[2]; }),
              1u);
    seen.clear();
    for (auto& [key, rec] : map.entries()) seen.push_back(key);
    EXPECT_EQ(seen, (std::vector<GuestAddr>{keys[0], keys[3]}));
}

// §5 test 11 at the pool: the record memory of a destroyed object is reused
// only after the retire epoch has advanced twice past its retirement.
TEST(D3D11ObjectTable, RetiredRecordNotReusedBeforeTwoEpochs) {
    ObjectTable table;
    ObjectMap<Rec> map(table, ObjectKind::Buffer);
    const GuestAddr a = kArena;
    const Rec* first = map.emplace(a, Rec{a, nullptr}).first;
    ASSERT_TRUE(map.erase(a));
    const Rec* second = map.emplace(a, Rec{a, nullptr}).first;
    EXPECT_NE(second, first);
    ASSERT_TRUE(map.erase(a));
    table.advance_epoch();
    const Rec* third = map.emplace(a, Rec{a, nullptr}).first;
    EXPECT_NE(third, first);
    EXPECT_NE(third, second);
    ASSERT_TRUE(map.erase(a));
    table.advance_epoch();
    // first and second retired at epoch 0, now epoch 2: reusable; third
    // (epoch 1) is not.
    const Rec* fourth = map.emplace(a, Rec{a, nullptr}).first;
    EXPECT_TRUE(fourth == first || fourth == second);
    EXPECT_NE(fourth, third);
}

// §3.4 step 4: a reader that pinned the table (every guest entry does) holds
// back the recycling of anything retired since its pin, however many epochs
// pass; once it unpins, the usual two-epoch rule applies.
TEST(D3D11ObjectTable, RetirementWaitsForAPinnedReader) {
    ObjectTable table;
    ObjectMap<Rec> map(table, ObjectKind::Buffer);
    const GuestAddr a = kArena;
    const GuestAddr b = kArena + 0x40;
    std::atomic<int> phase{0};
    std::thread reader([&] {
        table.pin();
        phase = 1;
        while (phase.load() != 2) std::this_thread::yield();
        table.unpin();
        phase = 3;
    });
    while (phase.load() != 1) std::this_thread::yield();
    const Rec* first = map.emplace(a, Rec{a, nullptr}).first;
    ASSERT_TRUE(map.erase(a));  // retired while the reader is pinned
    for (int i = 0; i < 4; ++i) table.advance_epoch();
    const Rec* second = map.emplace(b, Rec{b, nullptr}).first;
    EXPECT_NE(second, first) << "recycled under a pinned reader";
    phase = 2;
    while (phase.load() != 3) std::this_thread::yield();
    reader.join();
    ASSERT_TRUE(map.erase(b));
    table.advance_epoch();
    table.advance_epoch();
    const Rec* third = map.emplace(a, Rec{a, nullptr}).first;
    EXPECT_TRUE(third == first || third == second);
}

TEST(D3D11ObjectTable, SlotGenIsMonotonicAcrossReuse) {
    ObjectTable table;
    ObjectMap<Rec> map(table, ObjectKind::SamplerState);
    const GuestAddr a = kArena + 0x1c0;
    u64 last = 0;
    for (int i = 0; i < 100; ++i) {
        ASSERT_TRUE(map.emplace(a, Rec{a, nullptr}).second);
        const u64 live_gen = map.gen_of(a);
        EXPECT_GT(live_gen, last);
        ASSERT_TRUE(map.erase(a));
        EXPECT_GT(map.gen_of(a), live_gen);
        last = map.gen_of(a);
    }
}

TEST(D3D11ObjectTable, DestroyedRecordCannotBeRetained) {
    ObjectTable table;
    ObjectMap<Rec> map(table, ObjectKind::Buffer);
    const GuestAddr a = kArena;
    Rec* rec = map.emplace(a, Rec{a, nullptr}).first;
    // A record whose count reached 0 is being destroyed: no new reference.
    ASSERT_EQ(rec->ref_count.release(), 0u);
    EXPECT_EQ(map.try_retain(a), nullptr);
    rec->ref_count.initialize(1);
    EXPECT_EQ(map.try_retain(a), rec);
    EXPECT_EQ(rec->ref_count.load(), 2u);
    ASSERT_TRUE(map.erase(a));
    EXPECT_EQ(map.try_retain(a), nullptr);
}

// §5 test 10: create/destroy storms on four threads over a shared address
// set; no address ever names two live objects, every record dies once.
TEST(D3D11ObjectTable, CreateDestroyStormKeepsAddressesUnique) {
    ObjectTable table;
    ObjectMap<Rec> map(table, ObjectKind::ShaderResourceView);
    constexpr u32 kKeys = 64;
    constexpr u32 kThreads = 4;
    constexpr u32 kRounds = 20'000;
    std::array<std::atomic<u32>, kKeys> owners{};
    std::atomic<u32> created{0};
    std::atomic<u32> destroyed{0};
    std::atomic<u32> refused{0};
    std::atomic<bool> duplicate{false};
    std::vector<std::thread> threads;
    for (u32 t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t] {
            u32 seed = 0x9e3779b9u * (t + 1);
            for (u32 r = 0; r < kRounds; ++r) {
                seed = seed * 1664525u + 1013904223u;
                const u32 k = (seed >> 8) % kKeys;
                const GuestAddr key = kArena + GuestAddr{k} * 0x40 +
                                      (k % 3 == 0 ? 0x40000 : 0);
                auto [rec, inserted] = map.emplace(key, Rec{key, &destroyed});
                // A refused insert destroys only its argument.
                if (!inserted) {
                    refused.fetch_add(1);
                    continue;
                }
                created.fetch_add(1);
                if (owners[k].fetch_add(1) != 0) duplicate.store(true);
                if (rec->stamp != key) duplicate.store(true);
                owners[k].fetch_sub(1);
                ASSERT_TRUE(map.erase(key));
            }
        });
    }
    for (auto& th : threads) th.join();
    EXPECT_FALSE(duplicate.load());
    EXPECT_EQ(map.size(), 0u);
    EXPECT_EQ(created.load() + refused.load(), kThreads * kRounds);
    EXPECT_EQ(destroyed.load(), kThreads * kRounds);
}

// §2.1 illegal race: readers retain by address while the owner destroys and
// recreates the object there. A reader either fails or holds a live record
// stamped with its address; destruction runs exactly once per creation.
TEST(D3D11ObjectTable, RetainRacingFinalReleaseNeverResurrects) {
    ObjectTable table;
    ObjectMap<Rec> map(table, ObjectKind::Buffer);
    const GuestAddr a = kArena + 0x80;
    std::atomic<u32> destroyed{0};
    std::atomic<u32> created{0};
    std::atomic<u32> refused{0};
    std::atomic<bool> stop{false};
    std::atomic<bool> bad{false};
    auto release = [&](Rec* rec) {
        if (rec->ref_count.release() == 0) {
            if (!map.erase(a)) bad.store(true);
        }
    };
    std::vector<std::thread> readers;
    for (int t = 0; t < 3; ++t) {
        readers.emplace_back([&] {
            while (!stop.load(std::memory_order_relaxed)) {
                if (Rec* rec = map.try_retain(a)) {
                    if (rec->stamp != a) bad.store(true);
                    release(rec);
                }
            }
        });
    }
    for (u32 i = 0; i < 50'000; ++i) {
        Rec* rec = nullptr;
        while (rec == nullptr) {
            auto [r, inserted] = map.emplace(a, Rec{a, &destroyed});
            if (inserted) {
                created.fetch_add(1);
                rec = r;
            } else {
                refused.fetch_add(1);
            }
        }
        release(rec); // the owner's final reference
    }
    stop.store(true);
    for (auto& th : readers) th.join();
    EXPECT_FALSE(bad.load());
    EXPECT_FALSE(map.contains(a));
    EXPECT_EQ(destroyed.load(), created.load() + refused.load());
}

} // namespace
} // namespace vitreo::winapi::d3d11_test
