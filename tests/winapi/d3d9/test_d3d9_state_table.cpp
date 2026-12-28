/// @file test_d3d9_state_table.cpp
/// @brief The flat table of one D3D9 state enumeration (d3d9_state_table.hpp).

#include "winapi/graphics/d3d9/d3d9_state_table.hpp"

#include <gtest/gtest.h>

#include <utility>
#include <vector>

using namespace vitreo;
using namespace vitreo::winapi;

namespace {

using Table = D3d9StateTable<16>;

[[nodiscard]] std::vector<std::pair<u32, u32>> entries(const Table& table) {
    std::vector<std::pair<u32, u32>> out;
    table.for_each([&](u32 state, u32 value) { out.emplace_back(state, value); });
    return out;
}

}  // namespace

TEST(D3d9StateTableTest, AStateNeverSetIsAbsentAndZeroIsAValue) {
    Table table;
    EXPECT_EQ(table.find(3), nullptr);
    EXPECT_TRUE(table.set(3, 0)) << "absent and zero are different states";
    ASSERT_NE(table.find(3), nullptr);
    EXPECT_EQ(*table.find(3), 0u);
    EXPECT_FALSE(table.set(3, 0));
    EXPECT_TRUE(table.set(3, 7));
    EXPECT_EQ(*table.find(3), 7u);
    EXPECT_EQ(table.size(), 1u);
}

TEST(D3d9StateTableTest, EqualityIsOverTheStatesAndTheirValues) {
    Table a;
    Table b;
    (void)a.set(5, 0);
    EXPECT_NE(a, b);
    (void)b.set(5, 1);
    EXPECT_NE(a, b);
    (void)b.set(5, 0);
    EXPECT_EQ(a, b);
    a.clear();
    EXPECT_EQ(a, Table{});
    EXPECT_EQ(a.find(5), nullptr);
}

TEST(D3d9StateTableTest, AStateTheEnumerationLacksIsKeptToo) {
    // GetRenderState answers any state with what the program set.
    Table table;
    EXPECT_TRUE(table.set(16, 1));
    EXPECT_TRUE(table.set(0xFFFFFFFFu, 2));
    EXPECT_FALSE(table.set(0xFFFFFFFFu, 2));
    EXPECT_TRUE(table.set(15, 3));
    EXPECT_EQ(*table.find(0xFFFFFFFFu), 2u);
    EXPECT_EQ(table.find(17), nullptr);
    EXPECT_EQ(table.size(), 3u);
    EXPECT_EQ(entries(table), (std::vector<std::pair<u32, u32>>{
                                  {15, 3}, {16, 1}, {0xFFFFFFFFu, 2}}));
    Table other = table;
    EXPECT_EQ(other, table);
    (void)other.set(16, 9);
    EXPECT_NE(other, table);
}

TEST(D3d9StateTableTest, AVisitorMayGiveTheVisitedStateANewValue) {
    // StateBlock::Capture updates the block it walks.
    Table table;
    for (u32 state = 1; state < 14; ++state) (void)table.set(state, state);
    (void)table.set(99, 99);
    table.for_each([&](u32 state, u32 value) { (void)table.set(state, value * 2); });
    for (const auto& [state, value] : entries(table)) EXPECT_EQ(value, state * 2);
    EXPECT_EQ(table.size(), 14u);
}
