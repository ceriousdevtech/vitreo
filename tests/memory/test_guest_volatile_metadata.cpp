// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
//
// MSVC volatile metadata: parsing and the per-module relaxation registry.
// Layout and table meaning: IMAGE_LOAD_CONFIG_DIRECTORY64::
// VolatileMetadataPointer at 0x100 (Windows SDK 10.0.26100 winnt.h); the
// record measured on MSVC 19.44 output (tools/oracle_probe/
// volatile_metadata_probe.expected): Size 0x18, Version, AccessTable RVA,
// AccessTable bytes, InfoRangeTable RVA, InfoRangeTable bytes.

#include <gtest/gtest.h>

#include <vitreo/common.hpp>
#include <core/memory/guest_volatile_metadata.hpp>

#include <cstring>
#include <string>
#include <utility>
#include <vector>

using namespace vitreo;

namespace {

constexpr GuestAddr kBase = 0x180000000ull;
constexpr u32 kImageSize = 0x4000;
constexpr u32 kLoadConfig = 0x1000;
constexpr u32 kRecord = 0x2000;
constexpr u32 kAccessTable = 0x2100;
constexpr u32 kRangeTable = 0x2200;

struct Image {
    std::vector<u8> bytes = std::vector<u8>(kImageSize, 0);
    template <typename T>
    void put(u32 rva, T v) { std::memcpy(bytes.data() + rva, &v, sizeof v); }

    // A well-formed image: load config Size 0x140 (MSVC 19.44's), the
    // record, and the given tables.
    Image(std::vector<u32> accesses, std::vector<std::pair<u32, u32>> ranges) {
        put<u32>(kLoadConfig, 0x140);
        put<u64>(kLoadConfig + 0x100, kBase + kRecord);
        put<u32>(kRecord + 0, 0x18);
        put<u32>(kRecord + 4, 0x80038003u);
        put<u32>(kRecord + 8, kAccessTable);
        put<u32>(kRecord + 12, static_cast<u32>(accesses.size() * 4));
        put<u32>(kRecord + 16, kRangeTable);
        put<u32>(kRecord + 20, static_cast<u32>(ranges.size() * 8));
        for (usize i = 0; i < accesses.size(); ++i) {
            put<u32>(kAccessTable + static_cast<u32>(i) * 4, accesses[i]);
        }
        for (usize i = 0; i < ranges.size(); ++i) {
            put<u32>(kRangeTable + static_cast<u32>(i) * 8, ranges[i].first);
            put<u32>(kRangeTable + static_cast<u32>(i) * 8 + 4, ranges[i].second);
        }
    }
    bool parse(VolatileMetadataModule& out, std::string& why) const {
        return parse_volatile_metadata_bytes(bytes, kBase, kLoadConfig, 0x140, out, why);
    }
};

}  // namespace

TEST(VolatileMetadataParse, ReadsTheRecordMsvcEmits) {
    // Unsorted, duplicated and touching ranges, as a linker may lay them out.
    const Image img({0x0130, 0x0110, 0x0130}, {{0x0400, 0x100}, {0x0100, 0x100},
                                               {0x0200, 0x80}});
    VolatileMetadataModule m;
    std::string why;
    ASSERT_TRUE(img.parse(m, why)) << why;
    EXPECT_EQ(m.base, kBase);
    EXPECT_EQ(m.end, kBase + kImageSize);
    EXPECT_EQ(m.accesses, (std::vector<u32>{0x0110, 0x0130}));
    EXPECT_EQ(m.ranges, (std::vector<std::pair<u32, u32>>{{0x0100, 0x180}, {0x0400, 0x100}}));
}

TEST(VolatileMetadataParse, MissingMetadataIsNotAnError) {
    std::string why;
    VolatileMetadataModule m;
    {
        Image img({}, {{0x100, 0x100}});
        img.put<u64>(kLoadConfig + 0x100, 0);  // VolatileMetadataPointer = 0
        EXPECT_FALSE(img.parse(m, why));
        EXPECT_EQ(why, "no volatile metadata");
    }
    {
        Image img({}, {{0x100, 0x100}});
        img.put<u32>(kLoadConfig, 0xF8);  // a load config that predates the field
        EXPECT_FALSE(img.parse(m, why));
        EXPECT_EQ(why, "load config predates VolatileMetadataPointer");
    }
    {
        const Image img({}, {{0x100, 0x100}});
        EXPECT_FALSE(parse_volatile_metadata_bytes(img.bytes, kBase, 0, 0, m, why));
        EXPECT_EQ(why, "no load config");
    }
}

TEST(VolatileMetadataParse, MalformedRecordsAreRejectedWhole) {
    const auto rejects = [](const Image& img, const char* expect) {
        VolatileMetadataModule m;
        std::string why;
        EXPECT_FALSE(img.parse(m, why)) << expect;
        EXPECT_EQ(why, expect);
        EXPECT_TRUE(m.ranges.empty());
        EXPECT_TRUE(m.accesses.empty());
    };
    {
        Image img({}, {{0x100, 0x100}});
        img.put<u64>(kLoadConfig + 0x100, kBase + kImageSize + 0x1000);
        rejects(img, "VolatileMetadataPointer outside the image");
    }
    {
        Image img({}, {{0x100, 0x100}});
        img.put<u64>(kLoadConfig + 0x100, kBase + kImageSize - 8);  // record runs off the end
        rejects(img, "volatile metadata record outside the image");
    }
    {
        Image img({}, {{0x100, 0x100}});
        img.put<u32>(kRecord, 0x14);
        rejects(img, "volatile metadata record too small");
    }
    {
        Image img({0x110}, {{0x100, 0x100}});
        img.put<u32>(kRecord + 12, 6);  // not whole u32 entries
        rejects(img, "volatile metadata table size is not whole entries");
    }
    {
        Image img({0x110}, {{0x100, 0x100}});
        img.put<u32>(kRecord + 20, 12);  // not whole {rva, size} pairs
        rejects(img, "volatile metadata table size is not whole entries");
    }
    {
        Image img({0x110}, {{0x100, 0x100}});
        img.put<u32>(kRecord + 12, 0x7FFFFFFC);  // absurd size
        rejects(img, "volatile metadata table too large");
    }
    {
        Image img({0x110}, {{0x100, 0x100}});
        img.put<u32>(kRecord + 8, kImageSize - 2);
        rejects(img, "volatile metadata table outside the image");
    }
    {
        const Image img({kImageSize}, {{0x100, 0x100}});
        rejects(img, "volatile access outside the image");
    }
    {
        const Image img({}, {{kImageSize - 0x10, 0x11}});  // one byte past the end
        rejects(img, "volatile info range outside the image");
    }
}

TEST(VolatileMetadataRegistry, RelaxesOnlyCoveredUnlistedInstructions) {
    // Range [0x100, 0x200) plus a range ending exactly at the image end.
    const Image img({0x120, 0x143}, {{0x100, 0x100}, {kImageSize - 0x20, 0x20}});
    VolatileMetadataModule m;
    std::string why;
    ASSERT_TRUE(img.parse(m, why)) << why;
    GuestVolatileMetadata reg;
    reg.register_module(std::move(m));

    EXPECT_TRUE(reg.relaxed(kBase + 0x100, 3)) << "first byte of a range";
    EXPECT_FALSE(reg.relaxed(kBase + 0x0FF, 2)) << "starts before the range";
    EXPECT_FALSE(reg.relaxed(kBase + 0x120, 6)) << "a listed volatile access";
    EXPECT_FALSE(reg.relaxed(kBase + 0x142, 3)) << "a listed RVA inside it (after a prefix)";
    EXPECT_TRUE(reg.relaxed(kBase + 0x144, 3)) << "right after a listed access";
    EXPECT_TRUE(reg.relaxed(kBase + 0x1FA, 6)) << "ends at the range end";
    EXPECT_FALSE(reg.relaxed(kBase + 0x1FC, 6)) << "straddles the range end";
    EXPECT_FALSE(reg.relaxed(kBase + 0x300, 3)) << "outside every range";
    EXPECT_TRUE(reg.relaxed(kBase + kImageSize - 4, 4)) << "ends at the module end";
    EXPECT_FALSE(reg.relaxed(kBase + kImageSize - 2, 4)) << "runs past the module end";
    EXPECT_FALSE(reg.relaxed(kBase + kImageSize, 1)) << "past the module";
    EXPECT_FALSE(reg.relaxed(kBase - 0x10, 4)) << "before the module";
    EXPECT_FALSE(reg.relaxed(kBase + 0x100, 0)) << "no instruction";
}

TEST(VolatileMetadataRegistry, AWrittenPageStopsRelaxingAndOnlyThatPage) {
    const Image img({}, {{0x0000, 0x3000}});
    VolatileMetadataModule m;
    std::string why;
    ASSERT_TRUE(img.parse(m, why)) << why;
    GuestVolatileMetadata reg;
    reg.register_module(std::move(m));
    ASSERT_TRUE(reg.relaxed(kBase + 0x1010, 4));
    ASSERT_TRUE(reg.relaxed(kBase + 0x2010, 4));

    reg.note_modified(kBase + 0x1800, 1);  // one byte of page 1
    EXPECT_FALSE(reg.relaxed(kBase + 0x1010, 4));
    EXPECT_TRUE(reg.relaxed(kBase + 0x2010, 4));
    EXPECT_FALSE(reg.relaxed(kBase + 0x0FFE, 4)) << "an instruction reaching into page 1";

    reg.note_modified(0, 0);  // lost history: every page
    EXPECT_FALSE(reg.relaxed(kBase + 0x2010, 4));
}

TEST(VolatileMetadataRegistry, UnloadForgetsAndAReloadElsewhereRelaxesAtItsNewBase) {
    const auto parse_at = [](GuestAddr base) {
        Image img({0x120}, {{0x100, 0x100}});
        img.put<u64>(kLoadConfig + 0x100, base + kRecord);  // relocated VA
        VolatileMetadataModule m;
        std::string why;
        EXPECT_TRUE(parse_volatile_metadata_bytes(img.bytes, base, kLoadConfig, 0x140, m, why))
            << why;
        return m;
    };
    GuestVolatileMetadata reg;
    reg.register_module(parse_at(kBase));
    ASSERT_TRUE(reg.relaxed(kBase + 0x110, 4));

    reg.unregister_overlapping(kBase + 0x1000, 0x10);  // any overlap unloads it
    EXPECT_FALSE(reg.relaxed(kBase + 0x110, 4));
    EXPECT_TRUE(reg.empty());

    constexpr GuestAddr kOther = 0x7FF600000000ull;
    reg.register_module(parse_at(kOther));
    EXPECT_FALSE(reg.relaxed(kBase + 0x110, 4));
    EXPECT_TRUE(reg.relaxed(kOther + 0x110, 4));
    EXPECT_FALSE(reg.relaxed(kOther + 0x120, 4));

    // Reloaded in place over a still-registered copy: the new tables win and
    // no page carries over the old copy's modification.
    reg.note_modified(kOther + 0x110, 1);
    ASSERT_FALSE(reg.relaxed(kOther + 0x110, 4));
    reg.register_module(parse_at(kOther));
    EXPECT_TRUE(reg.relaxed(kOther + 0x110, 4));
    // The thread that marked the old copy's page marks the new one's too.
    reg.note_modified(kOther + 0x110, 1);
    EXPECT_FALSE(reg.relaxed(kOther + 0x110, 4));
}
