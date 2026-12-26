/// @file test_guest_text.cpp
/// @brief guest_text::read_u16z / read_u16n against their own contract.

#include <gtest/gtest.h>
#include <vitreo/common.hpp>
#include <winapi/core/guest_text.hpp>
#include <core/memory/guest_memory.hpp>

#include <string>

using namespace vitreo;
using namespace vitreo::winapi::guest_text;

namespace {

class GuestTextTest : public ::testing::Test {
protected:
    // [kBase, kEnd) is readable; kEnd starts an unmapped range, so a string
    // that runs up to kEnd without a NUL faults on its next unit.
    static constexpr GuestAddr kBase = 0x10000;
    static constexpr GuestAddr kEnd = 0x20000;

    void SetUp() override {
        ASSERT_TRUE(memory.map_region(kBase, kEnd - kBase, MemoryProtection::ReadWrite).is_ok());
    }

    void put(GuestAddr at, std::u16string_view units) {
        for (usize i = 0; i < units.size(); ++i)
            ASSERT_TRUE(memory.write_u16(at + i * 2, static_cast<u16>(units[i])).is_ok());
    }

    GuestMemory memory;
};

TEST_F(GuestTextTest, StopsAtNulWithoutIt) {
    put(kBase, std::u16string(u"abc\0def", 7));
    for (OnFault f : {OnFault::Fail, OnFault::Truncate})
        for (OnCap c : {OnCap::Fail, OnCap::Truncate})
            EXPECT_EQ(read_u16z(memory, kBase, 100, f, c), std::u16string(u"abc"));
}

TEST_F(GuestTextTest, NullIsNulloptUnderEveryPolicy) {
    for (OnFault f : {OnFault::Fail, OnFault::Truncate})
        for (OnCap c : {OnCap::Fail, OnCap::Truncate})
            EXPECT_EQ(read_u16z(memory, 0, 100, f, c), std::nullopt);
    EXPECT_EQ(read_u16n(memory, 0, 4, OnFault::Truncate), std::nullopt);
}

TEST_F(GuestTextTest, FaultBeforeNulFollowsFaultPolicy) {
    const GuestAddr at = kEnd - 6;
    put(at, u"xyz");
    EXPECT_EQ(read_u16z(memory, at, kNoCap, OnFault::Fail, OnCap::Truncate), std::nullopt);
    EXPECT_EQ(read_u16z(memory, at, kNoCap, OnFault::Truncate, OnCap::Truncate), std::u16string(u"xyz"));
}

TEST_F(GuestTextTest, UnreadableFirstUnit) {
    EXPECT_EQ(read_u16z(memory, kEnd, 10, OnFault::Fail, OnCap::Fail), std::nullopt);
    EXPECT_EQ(read_u16z(memory, kEnd, 10, OnFault::Truncate, OnCap::Truncate), std::u16string());
}

TEST_F(GuestTextTest, CapTruncateKeepsFirstUnitsAndReadsNoFurther) {
    // Three units end exactly at the unmapped page: a cap of 3 under
    // OnCap::Truncate must not touch the faulting unit after them.
    const GuestAddr at = kEnd - 6;
    put(at, u"xyz");
    EXPECT_EQ(read_u16z(memory, at, 3, OnFault::Fail, OnCap::Truncate), std::u16string(u"xyz"));
    EXPECT_EQ(read_u16z(memory, at, 2, OnFault::Fail, OnCap::Truncate), std::u16string(u"xy"));
}

TEST_F(GuestTextTest, CapFailAcceptsAStringOfExactlyCapUnits) {
    put(kBase, std::u16string(u"abcd\0", 5));
    EXPECT_EQ(read_u16z(memory, kBase, 4, OnFault::Fail, OnCap::Fail), std::u16string(u"abcd"));
    EXPECT_EQ(read_u16z(memory, kBase, 3, OnFault::Fail, OnCap::Fail), std::nullopt);
}

TEST_F(GuestTextTest, CapFailReadsTheUnitAtTheCap) {
    // A string of exactly cap units ending at the unmapped page: telling
    // "longer than cap" from "terminated" needs the unit at the cap.
    const GuestAddr at = kEnd - 6;
    put(at, u"xyz");
    EXPECT_EQ(read_u16z(memory, at, 3, OnFault::Fail, OnCap::Fail), std::nullopt);
    EXPECT_EQ(read_u16z(memory, at, 3, OnFault::Truncate, OnCap::Fail), std::u16string(u"xyz"));
}

TEST_F(GuestTextTest, ZeroCap) {
    put(kBase, std::u16string(u"\0", 1));
    EXPECT_EQ(read_u16z(memory, kBase, 0, OnFault::Fail, OnCap::Fail), std::u16string());
    put(kBase, u"a");
    EXPECT_EQ(read_u16z(memory, kBase, 0, OnFault::Fail, OnCap::Fail), std::nullopt);
    EXPECT_EQ(read_u16z(memory, kBase, 0, OnFault::Fail, OnCap::Truncate), std::u16string());
}

TEST_F(GuestTextTest, OddAddressReadsLittleEndianUnits) {
    const GuestAddr at = kBase + 0x101;
    ASSERT_TRUE(memory.write_u8(at + 0, 0x41).is_ok());
    ASSERT_TRUE(memory.write_u8(at + 1, 0x04).is_ok());
    ASSERT_TRUE(memory.write_u8(at + 2, 0x00).is_ok());
    ASSERT_TRUE(memory.write_u8(at + 3, 0x00).is_ok());
    EXPECT_EQ(read_u16z(memory, at, 10, OnFault::Fail, OnCap::Fail), std::u16string(u"\u0441"));
}

TEST_F(GuestTextTest, LimitsStructMatchesExplicitArguments) {
    put(kBase, std::u16string(u"abcdef\0", 7));
    constexpr U16zLimits limits{3, OnFault::Fail, OnCap::Truncate};
    EXPECT_EQ(read_u16z(memory, kBase, limits), read_u16z(memory, kBase, 3, OnFault::Fail, OnCap::Truncate));
}

TEST_F(GuestTextTest, CountedReadKeepsNulsAndFollowsFaultPolicy) {
    put(kBase, std::u16string(u"a\0b", 3));
    EXPECT_EQ(read_u16n(memory, kBase, 3, OnFault::Fail), std::u16string(u"a\0b", 3));

    const GuestAddr at = kEnd - 4;
    put(at, u"pq");
    EXPECT_EQ(read_u16n(memory, at, 2, OnFault::Fail), std::u16string(u"pq"));
    EXPECT_EQ(read_u16n(memory, at, 3, OnFault::Fail), std::nullopt);
    EXPECT_EQ(read_u16n(memory, at, 3, OnFault::Truncate), std::u16string(u"pq"));
}

} // namespace
