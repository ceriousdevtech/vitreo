// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_jit_translation_image.cpp
/// @brief Translation image container: a signed, immutable code file that a
///        process maps R|X MAP_SHARED and runs; tampering is refused.

#include "core/cpu/jit/translation_image.hpp"
#include "core/cpu/jit/translation_image_journal.hpp"

#include <gtest/gtest.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace vitreo;
using namespace vitreo::cpu::jit;

namespace {

constexpr u8 kKey[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};

/// Code: page 0 `mov x0,#42; ret`, page 1 (offset 16 KiB) `mov x0,#7; ret`.
std::vector<u8> sample_code() {
    std::vector<u8> code(timage::kPageSize + 8, 0);
    const u32 a[2] = {0xD2800540u, 0xD65F03C0u};
    const u32 b[2] = {0xD28000E0u, 0xD65F03C0u};
    std::memcpy(code.data(), a, sizeof a);
    std::memcpy(code.data() + timage::kPageSize, b, sizeof b);
    return code;
}

std::string temp_path(const char* tag) {
    return "/tmp/vitreo-timage-test-" + std::to_string(::getpid()) + "-" + tag + ".tci";
}

int call(const u8* entry) {
    return reinterpret_cast<int (*)()>(const_cast<u8*>(entry))();
}

/// Run @p fn in a forked child; its exit status (or 128 + signal).
template <typename F>
int in_child(F fn) {
    const pid_t pid = ::fork();
    if (pid == 0) ::_exit(fn());
    int status = 0;
    ::waitpid(pid, &status, 0);
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

class TranslationImageTest : public ::testing::Test {
protected:
    void TearDown() override {
        for (const auto& p : m_paths) ::unlink(p.c_str());
    }
    std::string make(const char* tag, const std::vector<u8>& code, const std::vector<u8>& tables) {
        std::string path = temp_path(tag);
        m_paths.push_back(path);
        std::string error;
        EXPECT_TRUE(timage::write_image(path, code, tables, kKey, error)) << error;
        return path;
    }
    std::vector<std::string> m_paths;
};

TEST_F(TranslationImageTest, MapsSignedCodeAndRunsIt) {
    const std::vector<u8> tables = {9, 8, 7, 6, 5};
    const std::string path = make("run", sample_code(), tables);
    std::string error;
    auto img = timage::map_image(path, kKey, error);
    ASSERT_NE(img, nullptr) << error;
    EXPECT_EQ(img->code_size(), 2 * timage::kPageSize);
    EXPECT_EQ(call(img->code()), 42);
    EXPECT_EQ(call(img->code() + timage::kPageSize), 7);
    ASSERT_EQ(img->tables().size(), tables.size());
    EXPECT_EQ(std::memcmp(img->tables().data(), tables.data(), tables.size()), 0);
    // A second mapping (what another process does) runs the same code.
    auto again = timage::map_image(path, kKey, error);
    ASSERT_NE(again, nullptr) << error;
    EXPECT_EQ(call(again->code()), 42);
}

TEST_F(TranslationImageTest, AnotherProcessMapsAndRunsTheImage) {
    const std::string path = make("child", sample_code(), {});
    const int status = in_child([&] {
        std::string error;
        auto img = timage::map_image(path, kKey, error);
        return img ? call(img->code() + timage::kPageSize) : 99;
    });
    EXPECT_EQ(status, 7);
}

TEST_F(TranslationImageTest, WrongKeyOrTamperedTablesAreRefused) {
    const std::string path = make("mac", sample_code(), {1, 2, 3, 4});
    std::string error;
    u8 other[16] = {};
    EXPECT_EQ(timage::map_image(path, other, error), nullptr);
    EXPECT_EQ(error, "bad image header");
    // Flip a table byte (tables follow the two code pages and the header page).
    const int fd = ::open(path.c_str(), O_RDWR);
    ASSERT_GE(fd, 0);
    const u8 x = 0xFF;
    ASSERT_EQ(::pwrite(fd, &x, 1, static_cast<off_t>(3 * timage::kPageSize + 1)), 1);
    ::close(fd);
    EXPECT_EQ(timage::map_image(path, kKey, error), nullptr);
    EXPECT_EQ(error, "table MAC mismatch");
}

TEST_F(TranslationImageTest, TamperedCodePageNeverRuns) {
    const std::string path = make("code", sample_code(), {});
    // Change `mov x0,#42` to `mov x0,#43` in the file after signing.
    const int fd = ::open(path.c_str(), O_RDWR);
    ASSERT_GE(fd, 0);
    const u32 w = 0xD2800560u;
    ASSERT_EQ(::pwrite(fd, &w, 4, static_cast<off_t>(timage::kPageSize)), 4);
    ::close(fd);
    // The kernel checks the page against its hash at page-in: the tampered
    // page either is not mapped or kills the process; it never returns 43.
    const int status = in_child([&] {
        std::string error;
        auto img = timage::map_image(path, kKey, error);
        if (!img) return 98;
        return call(img->code());
    });
    EXPECT_NE(status, 43);
    EXPECT_NE(status, 42);
}

TEST(TranslationImageSignature, CodeDirectoryHashesEveryPage) {
    std::vector<u8> code(2 * timage::kPageSize, 0xAB);
    const auto sb = timage::adhoc_signature(code, "t");
    // SuperBlob magic, one CodeDirectory, two 32-byte page hashes.
    ASSERT_GE(sb.size(), 20u + 88u + 2u + 64u);
    EXPECT_EQ(sb[0], 0xfa);
    EXPECT_EQ(sb[1], 0xde);
    EXPECT_EQ(sb[2], 0x0c);
    EXPECT_EQ(sb[3], 0xc0);
    const u8* cd = sb.data() + 20;
    EXPECT_EQ(cd[3], 0x02);   // CSMAGIC_CODEDIRECTORY low byte
    EXPECT_EQ(cd[31], 2);     // nCodeSlots
    EXPECT_EQ(cd[39], 14);    // pageSize log2
}

/// A build that is cut short leaves its finished blocks to the next one.
class ImageJournalTest : public ::testing::Test {
protected:
    using Block = timage::ImageJournal::Block;
    void SetUp() override {
        m_path = temp_path("journal");
        ::unlink(m_path.c_str());
        m_identity.image_base = 0x180000000;
        m_identity.image_id = 7;
        m_identity.cfg_hash = 9;
    }
    void TearDown() override { ::unlink(m_path.c_str()); }
    static Block block(u64 addr, u32 word) {
        Block b;
        b.addr = addr;
        b.guest_bytes = {0x90, 0xC3, static_cast<u8>(word)};
        b.emission.words = {word, 0xD65F03C0u};
        b.emission.instruction_count = 2;
        b.emission.links = {{4, 4, addr + 16}};
        return b;
    }
    auto open() { return timage::ImageJournal::open(m_path, kKey, m_identity); }
    void write(const std::vector<std::vector<Block>>& frames) {
        auto j = open();
        ASSERT_NE(j, nullptr);
        for (const auto& f : frames) j->append(f);
    }
    off_t size() const {
        struct stat st{};
        return ::stat(m_path.c_str(), &st) == 0 ? st.st_size : -1;
    }
    void flip(off_t at) {
        const int fd = ::open(m_path.c_str(), O_RDWR);
        ASSERT_GE(fd, 0);
        u8 x = 0;
        ASSERT_EQ(::pread(fd, &x, 1, at), 1);
        x ^= 0xFF;
        ASSERT_EQ(::pwrite(fd, &x, 1, at), 1);
        ::close(fd);
    }
    std::string m_path;
    timage::TableHeader m_identity{};
};

TEST_F(ImageJournalTest, NextBuildReadsWhatEarlierBuildsFinished) {
    // A slot without code (declined, or not reached) is not recorded.
    write({{block(0x1000, 1), Block{}, block(0x2000, 2)}, {Block{}}});
    write({{block(0x3000, 3)}});
    auto j = open();
    ASSERT_NE(j, nullptr);
    ASSERT_EQ(j->frames(), 2u);
    const auto first = j->read(0);
    ASSERT_EQ(first.size(), 2u);
    EXPECT_EQ(first[1].addr, 0x2000u);
    EXPECT_EQ(first[1].guest_bytes, block(0x2000, 2).guest_bytes);
    EXPECT_TRUE(stored_emission_equal(first[1].emission, block(0x2000, 2).emission));
    const auto second = j->read(1);
    ASSERT_EQ(second.size(), 1u);
    EXPECT_EQ(second[0].addr, 0x3000u);
    j->discard();
    EXPECT_EQ(size(), -1);
}

TEST_F(ImageJournalTest, FrameCutShortIsDroppedAndOverwritten) {
    write({{block(0x1000, 1)}});
    const off_t one = size();
    write({{block(0x2000, 2)}});
    const off_t two = size();
    for (const off_t cut : {two - 1, one + 30, one + 1}) {
        ASSERT_EQ(::truncate(m_path.c_str(), cut), 0);
        auto j = open();
        ASSERT_NE(j, nullptr);
        ASSERT_EQ(j->frames(), 1u) << cut;
        EXPECT_EQ(j->read(0).size(), 1u);
        const std::vector<Block> again{block(0x2000, 2)};
        j->append(again);
        j.reset();
        EXPECT_EQ(size(), two);
        j = open();
        ASSERT_EQ(j->frames(), 2u);
        EXPECT_EQ(j->read(1).size(), 1u);
    }
}

TEST_F(ImageJournalTest, AlteredFrameIsSkippedAndTheRestKept) {
    write({{block(0x1000, 1)}});
    const off_t one = size();
    write({{block(0x2000, 2)}});
    flip(one - 12);  // inside the first frame's last block
    auto j = open();
    ASSERT_NE(j, nullptr);
    ASSERT_EQ(j->frames(), 2u);
    EXPECT_TRUE(j->read(0).empty());
    EXPECT_EQ(j->read(1).size(), 1u);
}

TEST_F(ImageJournalTest, AnotherIdentityOrKeyStartsOver) {
    write({{block(0x1000, 1)}});
    m_identity.cfg_hash = 10;
    EXPECT_EQ(open()->frames(), 0u);
    write({{block(0x1000, 1)}});
    EXPECT_EQ(open()->frames(), 1u);
    u8 other[16] = {};
    EXPECT_EQ(timage::ImageJournal::open(m_path, other, m_identity)->frames(), 0u);
}

}  // namespace
