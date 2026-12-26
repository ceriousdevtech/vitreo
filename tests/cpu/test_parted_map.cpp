// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
// PartedMap: the translator tables' hash map in parts

#include <gtest/gtest.h>

#include "core/base/parted_map.hpp"

#include <map>
#include <memory>

namespace vitreo {
namespace {

// Against a std::map over a mix of adds, erases, sweeps and bulk erases.
TEST(PartedMapTest, MatchesAPlainMap) {
    PartedMap<u64, u64> parted;
    std::map<u64, u64> plain;
    u64 state = 0x2545F4914F6CDD1Dull;
    const auto next = [&state] {
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        return state;
    };
    for (int i = 0; i < 60000; ++i) {
        const u64 key = 0x140000000ull + next() % 8192 * 16;
        if (next() % 3 != 0) {
            parted[key] = static_cast<u64>(i);
            plain[key] = static_cast<u64>(i);
        } else {
            parted.erase(key);
            plain.erase(key);
        }
        if (i % 20000 == 19999) {
            const auto odd = [](u64 value) { return (value & 1) != 0; };
            parted.erase_if([&](u64, u64& value) { return odd(value); });
            std::erase_if(plain, [&](const auto& kv) { return odd(kv.second); });
        }
        ASSERT_EQ(parted.size(), plain.size());
    }
    usize seen = 0;
    parted.for_each([&](u64 key, u64& value) {
        ++seen;
        const auto it = plain.find(key);
        ASSERT_NE(it, plain.end());
        EXPECT_EQ(it->second, value);
    });
    EXPECT_EQ(seen, plain.size());
    EXPECT_EQ(parted.find(1), nullptr);
    parted.clear();
    EXPECT_TRUE(parted.empty());
}

// Entries lie in the table: an erased one's neighbours close the gap, across
// the end of a part too, and every one of them is still found.
TEST(PartedMapTest, EverythingLeftIsFoundAfterEachErase) {
    for (const u64 step : {u64{1}, u64{16}, u64{0x1000}, u64{0x100000000}}) {
        PartedMap<u64, u64> map;
        constexpr u64 kCount = 1500;
        for (u64 i = 0; i < kCount; ++i) map[i * step] = i;
        for (u64 gone = 0; gone < kCount; ++gone) {
            map.prefetch(gone * step);
            map.erase(gone * step);
            map.erase(gone * step);  // of nothing
            ASSERT_EQ(map.size(), kCount - gone - 1);
            for (u64 i = gone % 7; i < kCount; i += 7) {
                const u64* const value = map.find(i * step);
                ASSERT_EQ(value != nullptr, i > gone) << i << " after " << gone;
                if (value != nullptr) ASSERT_EQ(*value, i);
            }
        }
    }
}

// Values that own memory move with their entries and go with them.
TEST(PartedMapTest, ValuesMoveAsTheTableGrowsAndShrinks) {
    PartedMap<u64, std::shared_ptr<u64>> map;
    std::weak_ptr<u64> first;
    for (u64 i = 1; i <= 3000; ++i) {
        map[i] = std::make_shared<u64>(i);
        if (i == 1) first = map[i];
    }
    map.erase_if([](u64 key, const std::shared_ptr<u64>&) { return key % 10 != 1; });
    EXPECT_EQ(map.size(), 300u);
    for (usize part = 0; part < decltype(map)::kParts; ++part) {
        map.trim_part(part, [](u64 key, const std::shared_ptr<u64>&) { return key > 1000; });
    }
    EXPECT_EQ(map.size(), 100u);
    for (u64 i = 1; i <= 1000; i += 10) {
        ASSERT_NE(map.find(i), nullptr);
        EXPECT_EQ(**map.find(i), i);
        EXPECT_EQ(map.find(i)->use_count(), 1);
    }
    EXPECT_FALSE(first.expired());
    map.erase(1);
    EXPECT_TRUE(first.expired());
}

// All bits set marks a free place, so it is no key.
TEST(PartedMapTest, NoKeyIsNeverFound) {
    PartedMap<u64, int> map;
    EXPECT_FALSE(map.is_key(~u64{0}));
    EXPECT_EQ(map.find(~u64{0}), nullptr);
    for (u64 i = 0; i < 1000; ++i) map[i] = 1;
    EXPECT_TRUE(map.is_key(0));
    EXPECT_NE(map.find(0), nullptr);
    EXPECT_EQ(map.find(~u64{0}), nullptr);
    map.erase(~u64{0});
    EXPECT_EQ(map.size(), 1000u);
    PartedMap<const void*, int> pointers;
    pointers[nullptr] = 2;
    EXPECT_EQ(*pointers.find(nullptr), 2);
}

// A rolling sweep reaches every entry within one round of the buckets, and
// drops only what it is told to.
TEST(PartedMapTest, RollingSweepReachesEveryEntry) {
    PartedMap<const void*, int> map;
    for (uintptr_t i = 1; i <= 5000; ++i) {
        map[reinterpret_cast<const void*>(i * 64)] = static_cast<int>(i);
    }
    const auto dead = [](const int& value) { return value % 2 == 0; };
    map.sweep_some(16, dead);
    EXPECT_GT(map.size(), 4900u) << "one step looks at a few buckets only";
    for (int i = 0; i < 4000 && map.size() != 2500; ++i) map.sweep_some(16, dead);
    EXPECT_EQ(map.size(), 2500u);
    map.for_each([](const void*, int& value) { EXPECT_EQ(value % 2, 1); });
}

}  // namespace
}  // namespace vitreo
