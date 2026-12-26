/// @file test_guid.cpp
/// @brief vitreo::Guid layout and byte round trip (guiddef.h GUID).

#include <gtest/gtest.h>
#include <vitreo/com_iids.hpp>
#include <vitreo/guid.hpp>
#include <vitreo/guid_text.hpp>

#include <array>
#include <cstring>
#include <functional>

using namespace vitreo;

namespace {

// {00000000-0000-0000-C000-000000000046} as it sits in guest memory.
constexpr std::array<u8, 16> kIUnknownBytes{0, 0, 0, 0, 0, 0, 0, 0, 0xC0, 0, 0, 0, 0, 0, 0, 0x46};

// {6B29FC40-CA47-1067-B31D-00DD010662DA}, the GUID example on Learn's
// "GUID structure" page, with Data1..Data3 little-endian.
constexpr Guid kLearnExample{0x6B29FC40, 0xCA47, 0x1067, {0xB3, 0x1D, 0x00, 0xDD, 0x01, 0x06, 0x62, 0xDA}};
constexpr std::array<u8, 16> kLearnExampleBytes{0x40, 0xFC, 0x29, 0x6B, 0x47, 0xCA, 0x67, 0x10,
                                                0xB3, 0x1D, 0x00, 0xDD, 0x01, 0x06, 0x62, 0xDA};

TEST(Guid, IUnknownRoundTrips) {
    EXPECT_EQ(guid_to_le_bytes(kIID_IUnknown), kIUnknownBytes);
    EXPECT_EQ(guid_from_le_bytes(kIUnknownBytes), kIID_IUnknown);
}

TEST(Guid, FieldsAreLittleEndianInMemory) {
    EXPECT_EQ(guid_to_le_bytes(kLearnExample), kLearnExampleBytes);
    EXPECT_EQ(guid_from_le_bytes(kLearnExampleBytes), kLearnExample);

    Guid copied;
    std::memcpy(&copied, kLearnExampleBytes.data(), sizeof(copied));
    EXPECT_EQ(copied, kLearnExample);
}

TEST(Guid, TextUsesTheRequestedWindowsSpelling) {
    EXPECT_EQ(format_guid_text(kLearnExample, GuidTextForm::BracedUpper),
              "{6B29FC40-CA47-1067-B31D-00DD010662DA}");
    EXPECT_EQ(format_guid_text(kLearnExample, GuidTextForm::BracedLower),
              "{6b29fc40-ca47-1067-b31d-00dd010662da}");
    EXPECT_EQ(format_guid_text(kLearnExample, GuidTextForm::PlainUpper),
              "6B29FC40-CA47-1067-B31D-00DD010662DA");
    EXPECT_EQ(format_guid_text(kLearnExample, GuidTextForm::PlainLower),
              "6b29fc40-ca47-1067-b31d-00dd010662da");
}

TEST(Guid, EqualityOrderingAndHash) {
    Guid other = kLearnExample;
    EXPECT_EQ(other, kLearnExample);
    other.data4[7] ^= 1;
    EXPECT_NE(other, kLearnExample);
    EXPECT_TRUE(kIID_IUnknown < kLearnExample);
    EXPECT_EQ(std::hash<Guid>{}(kLearnExample), std::hash<Guid>{}(Guid{kLearnExample}));
}

} // namespace
