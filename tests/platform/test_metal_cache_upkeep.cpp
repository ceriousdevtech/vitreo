// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_metal_cache_upkeep.cpp
/// @brief drop_full_metal_cache: only a full pair of files goes, and the
///        libraries only when they are kept elsewhere. The last quarter is
///        kept for what is asked for, and a cache another version of the
///        translator began is started over from there on.

#include "platform/macos/metal_cache_upkeep.hpp"

#include <gtest/gtest.h>

#include <unistd.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

namespace {

namespace fs = std::filesystem;
using vitreo::platform::drop_full_metal_cache;
using vitreo::platform::metal_cache_has_spare_room;
using vitreo::platform::MetalCacheMark;

class MetalCacheUpkeep : public ::testing::Test {
protected:
    void SetUp() override {
        root = fs::temp_directory_path() / ("vitreo-metal-upkeep-" + std::to_string(::getpid()));
        fs::remove_all(root);
        fs::create_directories(root / "1_2");
        fs::create_directories(root / "3");
    }
    void TearDown() override { fs::remove_all(root); }
    void put(const char* name, size_t bytes) {
        std::ofstream(root / name, std::ios::binary) << std::string(bytes, 'x');
    }
    bool has(const char* name) const { return fs::exists(root / name); }
    /// Starts a program of version @p translator; the bytes freed.
    vitreo::u64 start(const char* translator) const {
        return drop_full_metal_cache(root.string(), true, 1000, MetalCacheMark{mark(), translator});
    }
    std::string mark() const { return (root / "ours/functions/program").string(); }
    std::string marked() const {
        std::ifstream in(mark(), std::ios::binary);
        return {std::istreambuf_iterator<char>(in), {}};
    }
    fs::path root;
};

TEST_F(MetalCacheUpkeep, OnlyAFullFileGoesAndItsIndexWithIt) {
    put("1_2/functions.data", 1000);
    put("1_2/functions.list", 10);
    put("3/libraries.data", 999);
    put("3/libraries.list", 10);
    EXPECT_EQ(drop_full_metal_cache(root.string(), true, 1000), 1000u);
    EXPECT_FALSE(has("1_2/functions.data") || has("1_2/functions.list"));
    EXPECT_TRUE(has("3/libraries.data") && has("3/libraries.list"));
    EXPECT_EQ(drop_full_metal_cache(root.string(), true, 1000), 0u);
}

TEST_F(MetalCacheUpkeep, LibrariesStayUntilTheyAreKeptElsewhere) {
    put("3/libraries.data", 2000);
    put("3/libraries.list", 10);
    EXPECT_EQ(drop_full_metal_cache(root.string(), false, 1000), 0u);
    EXPECT_TRUE(has("3/libraries.data") && has("3/libraries.list"));
    EXPECT_EQ(drop_full_metal_cache(root.string(), true, 1000), 2000u);
    EXPECT_FALSE(has("3/libraries.data") || has("3/libraries.list"));
}

TEST_F(MetalCacheUpkeep, NoDirectoryIsNoCache) {
    EXPECT_EQ(drop_full_metal_cache((root / "none").string(), true, 1000), 0u);
    EXPECT_TRUE(metal_cache_has_spare_room((root / "none").string(), 1000));
}

TEST_F(MetalCacheUpkeep, TheLastQuarterIsNotForWhatNobodyAskedFor) {
    EXPECT_TRUE(metal_cache_has_spare_room(root.string(), 1000));
    put("3/libraries.data", 2000);  // those are not what grows
    put("1_2/functions.data", 749);
    EXPECT_TRUE(metal_cache_has_spare_room(root.string(), 1000));
    put("1_2/functions.data", 750);
    EXPECT_FALSE(metal_cache_has_spare_room(root.string(), 1000));
    // Another compiler's: the one written last is in use.
    fs::create_directories(root / "1_3");
    put("1_3/functions.data", 10);
    const auto now = fs::file_time_type::clock::now();
    fs::last_write_time(root / "1_3/functions.data", now);
    fs::last_write_time(root / "1_2/functions.data", now - std::chrono::hours(1));
    EXPECT_TRUE(metal_cache_has_spare_room(root.string(), 1000));
    fs::last_write_time(root / "1_3/functions.data", now - std::chrono::hours(2));
    EXPECT_FALSE(metal_cache_has_spare_room(root.string(), 1000));
}

TEST_F(MetalCacheUpkeep, AnotherTranslatorsCacheIsStartedOverFromThereOn) {
    // Nothing compiled yet: this version begins it.
    EXPECT_EQ(start("one"), 0u);
    EXPECT_EQ(marked(), "one");
    put("1_2/functions.data", 999);
    put("1_2/functions.list", 10);
    EXPECT_EQ(start("one"), 0u);
    EXPECT_TRUE(has("1_2/functions.data") && has("1_2/functions.list"));
    // An update, with room left: it goes on in the same file, which stays
    // the first one's.
    put("1_2/functions.data", 749);
    EXPECT_EQ(start("two"), 0u);
    EXPECT_TRUE(has("1_2/functions.data"));
    EXPECT_EQ(marked(), "one");
    // None left: only the functions go.
    put("1_2/functions.data", 750);
    put("3/libraries.data", 999);
    EXPECT_EQ(start("two"), 750u);
    EXPECT_FALSE(has("1_2/functions.data") || has("1_2/functions.list"));
    EXPECT_TRUE(has("3/libraries.data"));
    EXPECT_EQ(marked(), "two");
    put("1_2/functions.data", 999);
    EXPECT_EQ(start("two"), 0u);
    // Full is full, whoever wrote it.
    put("1_2/functions.data", 1000);
    EXPECT_EQ(start("two"), 1000u);
}

TEST_F(MetalCacheUpkeep, ACacheFromBeforeTheMarkIsAnotherTranslators) {
    put("1_2/functions.data", 700);
    EXPECT_EQ(start("one"), 0u);
    EXPECT_FALSE(fs::exists(mark()));
    put("1_2/functions.data", 800);
    // Where no mark can be kept, only a full one goes.
    EXPECT_EQ(drop_full_metal_cache(root.string(), true, 1000), 0u);
    EXPECT_EQ(start("one"), 800u);
    EXPECT_EQ(marked(), "one");
}

}  // namespace
