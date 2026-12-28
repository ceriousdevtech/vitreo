// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_packed_bytes.cpp
/// @brief The packed copies of shader text and bytecode: exact content, one
///        copy per content, and the file that holds what memory should not.

#include "graphics/common/background_work.hpp"
#include "graphics/common/packed_bytes.hpp"

#include <gtest/gtest.h>

#include <compression.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace vitreo::graphics {
namespace {

/// Text that packs well, different for each @p seed.
std::string text_of(u32 seed, usize size) {
    std::string text;
    while (text.size() < size) {
        text += "float4 r" + std::to_string(seed) + "_" + std::to_string(text.size()) +
                " = fma(in.position.xyzw, buffers.scale, float4(0.0));\n";
    }
    text.resize(size);
    return text;
}

/// Bytes that do not pack.
std::string noise_of(u32 seed, usize size) {
    std::mt19937 rng(seed);
    std::string bytes(size, '\0');
    for (char& c : bytes) c = static_cast<char>(rng());
    return bytes;
}

/// While it lives, what is given to the background worker waits.
class HeldWorker {
public:
    HeldWorker() {
        EXPECT_TRUE(run_in_background(BackgroundWork::Pack, 0, [this] {
            std::unique_lock lock(m_mutex);
            m_running = true;
            m_changed.notify_all();
            m_changed.wait(lock, [this] { return m_go; });
        }));
        std::unique_lock lock(m_mutex);
        m_changed.wait(lock, [this] { return m_running; });
    }
    ~HeldWorker() {
        {
            std::lock_guard lock(m_mutex);
            m_go = true;
        }
        m_changed.notify_all();
        finish_background_work();
    }
    HeldWorker(const HeldWorker&) = delete;
    HeldWorker& operator=(const HeldWorker&) = delete;

private:
    std::mutex m_mutex;
    std::condition_variable m_changed;
    bool m_running{false};
    bool m_go{false};
};

/// The test's body with everything in memory, or everything in the file.
class PackedBytesTest : public ::testing::TestWithParam<bool> {
protected:
    void SetUp() override {
        finish_background_work();
        m_limit = set_packed_memory_limit_for_test(GetParam() ? 0 : ~u64{0});
        m_before = packed_usage();
    }
    void TearDown() override {
        finish_background_work();
        set_packed_memory_limit_for_test(m_limit);
    }
    u64 m_limit{0};
    PackedUsage m_before;
};

TEST_P(PackedBytesTest, GivesTheContentBackAndKeepsOneCopy) {
    for (const usize size : {usize{1}, usize{15}, usize{4096}, usize{100'000}, usize{3'000'000}}) {
        for (const std::string& content :
             {text_of(1, size), noise_of(static_cast<u32>(size), size)}) {
            const auto held = intern_packed(content);
            EXPECT_EQ(held->size(), size);
            EXPECT_EQ(held->str(), content);
            EXPECT_EQ(intern_packed(content), held);
            finish_background_work();
            EXPECT_LE(held->packed_size(), size);
            EXPECT_EQ(held->str(), content);
            EXPECT_EQ(held->bytes(), std::vector<u8>(content.begin(), content.end()));
            EXPECT_EQ(intern_packed(content), held);
            std::string other = content;
            other.back() = static_cast<char>(other.back() ^ 1);
            EXPECT_NE(intern_packed(other), held);
        }
    }
    const auto text = intern_packed(text_of(2, 100'000));
    finish_background_work();
    EXPECT_LT(text->packed_size(), 20'000u);
}

// A copy is there at once, plain, and the same copy once it is packed.
TEST_P(PackedBytesTest, IsPlainUntilTheWorkerPacksIt) {
    const std::string content = text_of(3, 100'000);
    std::shared_ptr<const PackedBytes> held;
    {
        const HeldWorker worker;
        held = intern_packed(std::string(content));
        EXPECT_EQ(held->packed_size(), content.size());
        EXPECT_EQ(packed_usage().plain_bytes - m_before.plain_bytes, content.size());
        EXPECT_EQ(held->str(), content);
        EXPECT_EQ(intern_packed(content), held);
        // One that nobody holds any more is not kept for the worker.
        (void)intern_packed(text_of(4, 100'000));
        EXPECT_EQ(packed_usage().plain_bytes - m_before.plain_bytes, content.size());
    }
    EXPECT_LT(held->packed_size(), 20'000u);
    EXPECT_EQ(packed_usage().plain_bytes, m_before.plain_bytes);
    EXPECT_EQ(held->str(), content);
    EXPECT_EQ(intern_packed(content), held);
}

// When too much waits, the thread that brings content in packs it.
TEST_P(PackedBytesTest, IsPackedAtOnceWhenTooMuchWaits) {
    const HeldWorker worker;
    const usize limit = set_background_limit_for_test(BackgroundWork::Pack, 250'000);
    std::vector<std::shared_ptr<const PackedBytes>> held;
    for (u32 i = 0; i < 4; ++i) held.push_back(intern_packed(text_of(10 + i, 100'000)));
    EXPECT_EQ(held[1]->packed_size(), 100'000u);
    EXPECT_LT(held[2]->packed_size(), 40'000u);
    EXPECT_LT(held[3]->packed_size(), 40'000u);
    EXPECT_EQ(packed_usage().plain_bytes - m_before.plain_bytes, 200'000u);
    for (u32 i = 0; i < 4; ++i) EXPECT_EQ(held[i]->str(), text_of(10 + i, 100'000));
    (void)set_background_limit_for_test(BackgroundWork::Pack, limit);
}

// Content that already lies in a compressed block keeps the block.
TEST_P(PackedBytesTest, KeepsTheBlockTheContentCameFrom) {
    const std::string content = text_of(5, 100'000);
    const std::string around = "head" + content + "the tail";
    StoredSlice stored;
    stored.lz4.resize(around.size());
    stored.lz4.resize(compression_encode_buffer(
        stored.lz4.data(), stored.lz4.size(), reinterpret_cast<const u8*>(around.data()),
        around.size(), nullptr, COMPRESSION_LZ4));
    ASSERT_FALSE(stored.lz4.empty());
    stored.decoded = around.size();
    stored.offset = 4;
    const HeldWorker worker;
    const auto held = intern_packed(content, stored);
    EXPECT_EQ(held->size(), content.size());
    EXPECT_EQ(held->packed_size(), stored.lz4.size());
    EXPECT_EQ(packed_usage().plain_bytes, m_before.plain_bytes);
    EXPECT_EQ(held->str(), content);
    EXPECT_EQ(held->bytes(), std::vector<u8>(content.begin(), content.end()));
    EXPECT_EQ(intern_packed(content), held);
    EXPECT_EQ(intern_packed(content, stored), held);
}

TEST_P(PackedBytesTest, IsHeldWhereTheLimitSaysAndFreedWithItsLastHolder) {
    {
        std::vector<std::shared_ptr<const PackedBytes>> held;
        u64 packed = 0;
        for (u32 i = 0; i < 50; ++i) {
            held.push_back(intern_packed(noise_of(i, 10'000)));
        }
        finish_background_work();
        for (const auto& copy : held) packed += copy->packed_size();
        const PackedUsage now = packed_usage();
        if (GetParam()) {
            EXPECT_EQ(now.memory_bytes, m_before.memory_bytes);
            EXPECT_EQ(now.file_bytes - m_before.file_bytes, 50u * 12'288u);
        } else {
            EXPECT_EQ(now.memory_bytes - m_before.memory_bytes, packed);
            EXPECT_EQ(now.file_bytes, m_before.file_bytes);
        }
    }
    const PackedUsage after = packed_usage();
    EXPECT_EQ(after.memory_bytes, m_before.memory_bytes);
    EXPECT_EQ(after.file_bytes, m_before.file_bytes);
}

TEST_P(PackedBytesTest, UsesFreedSpaceAgain) {
    std::vector<std::shared_ptr<const PackedBytes>> held(64);
    std::vector<std::string> contents(64);
    std::mt19937 rng(7);
    u64 largest = 0;
    for (u32 round = 0; round < 40; ++round) {
        for (usize i = 0; i < held.size(); ++i) {
            if (round != 0 && rng() % 3u != 0) continue;
            held[i].reset();
            contents[i] = noise_of(rng(), 1 + rng() % 40'000u);
            held[i] = intern_packed(contents[i]);
        }
        finish_background_work();
        for (usize i = 0; i < held.size(); ++i) ASSERT_EQ(held[i]->str(), contents[i]);
        largest = std::max(largest, packed_usage().file_bytes - m_before.file_bytes);
    }
    // 40 rounds wrote 13 times what is live at once.
    EXPECT_LE(packed_usage().file_size, m_before.file_size + 2 * largest);
}

TEST_P(PackedBytesTest, ThreadsShareTheCopies) {
    std::vector<std::thread> threads;
    std::atomic<u32> wrong{0};
    for (u32 t = 0; t < 8; ++t) {
        threads.emplace_back([&, t] {
            std::mt19937 rng(t);
            std::vector<std::shared_ptr<const PackedBytes>> mine(8);
            for (u32 i = 0; i < 400; ++i) {
                const u32 which = rng() % 24u;
                const std::string content = text_of(which, 2000 + which * 500);
                auto& slot = mine[rng() % mine.size()];
                slot = intern_packed(content);
                if (slot->str() != content) ++wrong;
            }
        });
    }
    for (std::thread& thread : threads) thread.join();
    EXPECT_EQ(wrong.load(), 0u);
    finish_background_work();
    const PackedUsage after = packed_usage();
    EXPECT_EQ(after.memory_bytes, m_before.memory_bytes);
    EXPECT_EQ(after.file_bytes, m_before.file_bytes);
}

INSTANTIATE_TEST_SUITE_P(Where, PackedBytesTest, ::testing::Bool(),
                         [](const auto& info) { return info.param ? "File" : "Memory"; });

}  // namespace
}  // namespace vitreo::graphics
