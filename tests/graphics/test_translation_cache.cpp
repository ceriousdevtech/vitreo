// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_translation_cache.cpp
/// @brief graphics::TranslationCache: entries round-trip, a damaged entry is
///        a miss and is removed, keys separate their inputs, and
///        compile_spirv_to_msl through the cache returns what it translated.

#include "graphics/shaders/translation_cache.hpp"
#include "graphics/common/background_work.hpp"
#include "graphics/shaders/compile_profile.hpp"
#include "graphics/shaders/glsl_to_spirv.hpp"
#include "graphics/shaders/spirv_to_msl.hpp"

#include <gtest/gtest.h>

#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#include <ctime>

#include <filesystem>
#include <string>
#include <fstream>

namespace vitreo::graphics {
namespace {

namespace fs = std::filesystem;

class TranslationCacheTest : public ::testing::Test {
protected:
    void SetUp() override {
        root = fs::temp_directory_path() /
               ("vitreo-translation-cache-" + std::to_string(::getpid()));
        fs::remove_all(root);
        TranslationCache::instance().reset_for_test(root.string());
    }
    void TearDown() override {
        TranslationCache::instance().reset_for_test("");
        fs::remove_all(root);
    }
    fs::path root;
};

std::vector<u8> bytes(const char* text) {
    return std::vector<u8>(text, text + std::strlen(text));
}

TEST_F(TranslationCacheTest, StoredEntryIsFoundAgain) {
    TranslationCache& cache = TranslationCache::instance();
    ASSERT_TRUE(cache.enabled());
    const auto key = TranslationKey(TranslationKind::SpirvToMsl).text("input").finish();
    std::vector<u8> out;
    EXPECT_FALSE(cache.lookup(key, out));
    cache.store(key, bytes("payload"));
    // Before and after the background worker has written it.
    ASSERT_TRUE(cache.lookup(key, out));
    EXPECT_EQ(out, bytes("payload"));
    cache.flush();
    out.clear();
    ASSERT_TRUE(cache.lookup(key, out));
    EXPECT_EQ(out, bytes("payload"));
    // Under this translator's own directory.
    EXPECT_EQ(cache.directory(), (root / TranslationCache::translator_hash()).string());
}

TEST_F(TranslationCacheTest, KeysSeparateKindsAndInputBoundaries) {
    const auto a = TranslationKey(TranslationKind::SpirvToMsl).text("ab").text("c").finish();
    const auto b = TranslationKey(TranslationKind::SpirvToMsl).text("a").text("bc").finish();
    const auto c = TranslationKey(TranslationKind::DxilToDxbc).text("ab").text("c").finish();
    const auto a2 = TranslationKey(TranslationKind::SpirvToMsl).text("ab").text("c").finish();
    EXPECT_NE(a, b);
    EXPECT_NE(a, c);
    EXPECT_EQ(a, a2);
}

TEST_F(TranslationCacheTest, DamagedEntryIsAMissAndIsRemoved) {
    TranslationCache& cache = TranslationCache::instance();
    const auto key = TranslationKey(TranslationKind::SpirvToMsl).text("torn").finish();
    cache.store(key, bytes("a whole payload"));
    cache.flush();
    fs::path file;
    for (const auto& e : fs::recursive_directory_iterator(root)) {
        if (e.is_regular_file()) file = e.path();
    }
    ASSERT_FALSE(file.empty());
    // A torn write: the header survives, the payload is cut short.
    fs::resize_file(file, fs::file_size(file) - 3);
    std::vector<u8> out;
    EXPECT_FALSE(cache.lookup(key, out));
    EXPECT_FALSE(fs::exists(file));
    // A flipped payload byte (checksum).
    cache.store(key, bytes("a whole payload"));
    cache.flush();
    {
        std::fstream f(file, std::ios::in | std::ios::out | std::ios::binary);
        f.seekp(-1, std::ios::end);
        f.put('X');
    }
    EXPECT_FALSE(cache.lookup(key, out));
    EXPECT_FALSE(fs::exists(file));
}

// Entries are stored LZ4-compressed (a translation is text that shrinks
// severalfold) and round-trip; an incompressible one is stored as is.
TEST_F(TranslationCacheTest, EntriesAreStoredCompressed) {
    TranslationCache& cache = TranslationCache::instance();
    std::string text;
    for (int i = 0; i < 4000; ++i) text += "float4 v" + std::to_string(i % 37) + " = in.p;\n";
    const std::vector<u8> msl(text.begin(), text.end());
    const auto key = TranslationKey(TranslationKind::SpirvToMsl).text("msl").finish();
    cache.store(key, msl);
    cache.flush();
    fs::path file;
    for (const auto& e : fs::recursive_directory_iterator(root)) {
        if (e.is_regular_file()) file = e.path();
    }
    ASSERT_FALSE(file.empty());
    EXPECT_LT(fs::file_size(file), msl.size() / 3);
    std::vector<u8> out;
    StoredSlice stored;
    ASSERT_TRUE(cache.lookup(key, out, &stored));
    EXPECT_EQ(out, msl);
    // The caller may keep the compressed block instead of the payload.
    EXPECT_EQ(stored.decoded, msl.size());
    EXPECT_EQ(intern_packed(text, stored)->str(), text);
    std::vector<u8> noise(4096);
    u32 x = 0x12345678u;
    for (u8& b : noise) {
        x = x * 1664525u + 1013904223u;
        b = static_cast<u8>(x >> 24);
    }
    const auto noisy = TranslationKey(TranslationKind::SpirvToMsl).text("noise").finish();
    cache.store(noisy, noise);
    cache.flush();
    ASSERT_TRUE(cache.lookup(noisy, out, &stored));
    EXPECT_EQ(out, noise);
    EXPECT_EQ(stored.decoded, 0u);
    const auto empty = TranslationKey(TranslationKind::SpirvToMsl).text("empty").finish();
    cache.store(empty, {});
    cache.flush();
    ASSERT_TRUE(cache.lookup(empty, out));
    EXPECT_TRUE(out.empty());
}

// A hit marks an entry used: pruning drops the least recently used first,
// so an entry read now outlives one only written long ago.
TEST_F(TranslationCacheTest, HitRefreshesAnEntryOlderThanTenMinutes) {
    TranslationCache& cache = TranslationCache::instance();
    const auto key = TranslationKey(TranslationKind::SpirvToMsl).text("used").finish();
    cache.store(key, bytes("in use"));
    cache.flush();
    fs::path file;
    for (const auto& e : fs::recursive_directory_iterator(root)) {
        if (e.is_regular_file()) file = e.path();
    }
    ASSERT_FALSE(file.empty());
    const time_t hour_ago = ::time(nullptr) - 3600;
    struct timeval times[2] = {{hour_ago, 0}, {hour_ago, 0}};
    ASSERT_EQ(::utimes(file.c_str(), times), 0);
    std::vector<u8> out;
    ASSERT_TRUE(cache.lookup(key, out));
    struct stat st {};
    ASSERT_EQ(::stat(file.c_str(), &st), 0);
    EXPECT_GT(st.st_mtimespec.tv_sec, hour_ago + 1800);
}

// An entry its reader could not use is gone, written or not.
TEST_F(TranslationCacheTest, RemovedEntryIsNotWrittenLater) {
    TranslationCache& cache = TranslationCache::instance();
    const auto key = TranslationKey(TranslationKind::SpirvToMsl).text("gone").finish();
    std::vector<u8> out;
    for (int i = 0; i < 50; ++i) {
        cache.store(key, bytes("unusable"));
        cache.remove(key);
        EXPECT_FALSE(cache.lookup(key, out));
        cache.flush();
        EXPECT_FALSE(cache.lookup(key, out));
    }
    cache.store(key, bytes("usable"));
    cache.flush();
    ASSERT_TRUE(cache.lookup(key, out));
    EXPECT_EQ(out, bytes("usable"));
}

// With no room to wait, the storing thread writes the entry.
TEST_F(TranslationCacheTest, StoreWritesItselfWhenTooMuchWaits) {
    const usize limit = set_background_limit_for_test(BackgroundWork::Store, 0);
    TranslationCache& cache = TranslationCache::instance();
    const auto key = TranslationKey(TranslationKind::SpirvToMsl).text("now").finish();
    cache.store(key, bytes("written now"));
    usize files = 0;
    for (const auto& e : fs::recursive_directory_iterator(root)) files += e.is_regular_file();
    EXPECT_EQ(files, 1u);
    std::vector<u8> out;
    ASSERT_TRUE(cache.lookup(key, out));
    EXPECT_EQ(out, bytes("written now"));
    (void)set_background_limit_for_test(BackgroundWork::Store, limit);
}

TEST_F(TranslationCacheTest, OffMeansNoEntries) {
    TranslationCache& cache = TranslationCache::instance();
    cache.reset_for_test("");
    EXPECT_FALSE(cache.enabled());
    const auto key = TranslationKey(TranslationKind::SpirvToMsl).text("x").finish();
    cache.store(key, bytes("y"));
    std::vector<u8> out;
    EXPECT_FALSE(cache.lookup(key, out));
}

TEST_F(TranslationCacheTest, SpirvToMslHitReturnsTheTranslation) {
    glsl_compiler_init();
    // Long enough that its entry is compressed.
    std::string source = R"(#version 450
layout(local_size_x = 8, local_size_y = 4) in;
layout(std430, binding = 0) buffer B { uint v[]; } b;
void main() {
)";
    for (int i = 0; i < 64; ++i) {
        source += "b.v[gl_GlobalInvocationID.x + " + std::to_string(i) +
                  "] = gl_GlobalInvocationID.y;\n";
    }
    source += "}";
    std::vector<u32> spirv;
    ASSERT_TRUE(compile_glsl_to_spirv(source.c_str(), ShaderStage::Compute, {}, spirv));
    namespace cp = compile_profile;
    const cp::Snapshot s0 = cp::snapshot();
    const CompiledShader first =
        compile_spirv_to_msl(spirv.data(), spirv.size(), ShaderStage::Compute, {});
    const cp::Snapshot s1 = cp::snapshot();
    TranslationCache::instance().flush();
    const CompiledShader second =
        compile_spirv_to_msl(spirv.data(), spirv.size(), ShaderStage::Compute, {});
    const cp::Snapshot s2 = cp::snapshot();
    ASSERT_TRUE(first.valid());
    EXPECT_EQ(s1.cache[cp::MslMiss] - s0.cache[cp::MslMiss], 1u);
    EXPECT_EQ(s2.cache[cp::MslHit] - s1.cache[cp::MslHit], 1u);
    EXPECT_EQ(std::string(first.msl_text()), std::string(second.msl_text()));
    // What a pipeline keeps of a hit is the entry's own block.
    EXPECT_EQ(first.stored_msl.decoded, 0u);
    ASSERT_NE(second.stored_msl.decoded, 0u);
    EXPECT_EQ(intern_packed(std::string_view(second.msl_text()), second.stored_msl)->str(),
              first.msl_text());
    EXPECT_EQ(second.workgroup_size_x, 8u);
    EXPECT_EQ(second.workgroup_size_y, 4u);
    EXPECT_EQ(second.bindings.size(), first.bindings.size());
    EXPECT_EQ(second.spirv_binary, first.spirv_binary);
    // Another option is another entry.
    MslCompileOptions other{};
    other.buffer_size_buffer_index = 24;
    (void)compile_spirv_to_msl(spirv.data(), spirv.size(), ShaderStage::Compute, other);
    EXPECT_EQ(cp::snapshot().cache[cp::MslMiss] - s2.cache[cp::MslMiss], 1u);
}

}  // namespace
}  // namespace vitreo::graphics
