// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
// Persistent translation store (VITREO_TRANSLATION_STORE=warm): format,
// integrity, identity, invalidation and cold-vs-warm equivalence.

#include <sstream>
#include <cstring>
#include <vitreo/switch.hpp>
#include "jit_exec_test_fixture.hpp"
#include "jit_linear_fixture.hpp"

#include "core/cpu/interpreter/interpreter.hpp"
#include "core/cpu/jit/direct_access.hpp"
#include "core/cpu/jit/jit_compile_memo.hpp"
#include "core/cpu/jit/translation_store.hpp"
#include "core/cpu/jit/translation_store_index.hpp"
#include "core/cpu/jit/jit_helpers.hpp"
#include "core/cpu/jit/jit_host_helpers.hpp"
#include "core/cpu/jit/stencils_arm64_load_store.hpp"
#include "core/cpu/jit/stencils_arm64_immediates.hpp"
#include "core/cpu/jit/core_jit_switches.hpp"
#include "core/cpu/jit/translation_image.hpp"
#include "core/memory/guest_image_registry.hpp"
#include "runtime/execution/block_decoder.hpp"
#include <vitreo/hash.hpp>

#include <crt_externs.h>
#include <dirent.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <spawn.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <functional>
#include <cstdlib>
#include <initializer_list>
#include <limits>
#include <optional>
#include <filesystem>
#include <fstream>
#include <string>
#include <tuple>

namespace {

using tstats::Event;

// Intel SDM Vol. 2A, DIV r/m8: AL <- AX / r/m8, AH <- AX mod r/m8.
// 100 / 7 = 14 remainder 2, so AX = 0x020E. The 8-bit DIV lowering calls a
// host helper on its divide-error path, so the stored block carries a
// host-address relocation.
constexpr u8 kDivCode[] = {
    0xB8, 0x64, 0x00, 0x00, 0x00,  // mov eax, 100
    0xB1, 0x07,                    // mov cl, 7
    0xF6, 0xF1,                    // div cl
};
constexpr u16 kDivExpectedAx = 0x020E;
// The same instructions with mov eax, 101: AX = (3 << 8) | 14.
constexpr u8 kDivCode101[] = {
    0xB8, 0x65, 0x00, 0x00, 0x00, 0xB1, 0x07, 0xF6, 0xF1,
};
constexpr u16 kDiv101ExpectedAx = 0x030E;
constexpr u8 kDigestOf9090C3[32] = {
    0x39, 0xBE, 0x66, 0x7D, 0xF5, 0xC9, 0xE6, 0x06, 0x9F, 0x69, 0xC2, 0x6D,
    0x1D, 0x79, 0x23, 0xC4, 0x93, 0x9A, 0xD2, 0x4C, 0x9F, 0xE2, 0xA1, 0xB1,
    0x00, 0x37, 0xB3, 0x22, 0xBE, 0x44, 0x21, 0xB3,
};
// Intel SDM Vol. 2A, ADC: DEST <- DEST + SRC + CF. `adc eax, 5` (83 /2 ib)
// first in a block reads a CF nothing in the block produced, which the JIT
// answers by calling the process-wide capture-CF stub through JitContext.
constexpr u8 kAdcCode[] = {0x83, 0xD0, 0x05};
constexpr u32 kAdcEaxIn = 100;
constexpr u32 kAdcExpectedEax = 100 + 5 + 1;  // with CF = 1
constexpr GuestAddr kImageBase = 0x1000;
constexpr GuestAddr kImageEnd = 0x11000;
constexpr GuestAddr kX64Block = 0x3000;

u64 outcome_count(TranslationOutcome o) {
    return tstats::totals().compiles[static_cast<usize>(o)];
}

std::vector<std::string> segment_files(const std::string& dir) {
    std::vector<std::string> out;
    std::error_code ec;
    for (const auto& e : std::filesystem::directory_iterator(dir, ec)) {
        const std::string name = e.path().filename().string();
        if (name.starts_with("seg-") && name.ends_with(".tss")) out.push_back(e.path().string());
    }
    return out;
}

/// One store directory and warm mode for the life of a test. new_process()
/// models a later process: flushes, drops the store's activation, the
/// in-process memo and the first-translation set, and re-opens the store.
class StoreSession {
public:
    explicit StoreSession(const char* verify = nullptr, const char* dir = nullptr) {
        if (dir != nullptr) {
            m_dir = dir;
            m_owned = false;
        } else {
            char tmpl[] = "/tmp/vitreo-tstore-test-XXXXXX";
            const char* made = ::mkdtemp(tmpl);
            m_dir = made != nullptr ? made : "";
        }
        ::setenv("VITREO_TRANSLATION_STORE_DIR", m_dir.c_str(), 1);
        if (verify != nullptr) {
            ::setenv("VITREO_TRANSLATION_STORE_VERIFY", verify, 1);
        } else {
            ::unsetenv("VITREO_TRANSLATION_STORE_VERIFY");
        }
        set_translation_store_mode_for_test(true, TranslationStoreMode::Warm);
        // Not the machine's own free space.
        TranslationStore::set_free_bytes_for_test(100ull << 30);
        TranslationStore::reset_for_test();
        tstats::reset_for_test();
        JitCompileMemo::clear_compile_memo();
        // Blocks another test marked for eager slow paths are never stored.
        reset_cold_eager_for_test();
        JitCompileMemo::enable_compile_memo();
    }
    ~StoreSession() {
        TranslationStore::reset_for_test();
        JitCompileMemo::disable_compile_memo();
        JitCompileMemo::clear_compile_memo();
        set_translation_store_mode_for_test(false, TranslationStoreMode::Off);
        tstats::reset_for_test();
        ::unsetenv("VITREO_TRANSLATION_STORE_DIR");
        ::unsetenv("VITREO_TRANSLATION_STORE_VERIFY");
        if (m_owned && !m_dir.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(m_dir, ec);
        }
    }
    /// Open the store and wait for its index, eviction and compaction.
    bool open() {
        if (!TranslationStore::active()) return false;
        TranslationStore::wait_index_for_test();
        TranslationStore::wait_gc_for_test();
        return true;
    }
    void new_process() {
        TranslationStore::flush();
        TranslationStore::reset_for_test();
        JitCompileMemo::clear_compile_memo();
        reset_cold_eager_for_test();
        tstats::reset_for_test();
    }
    std::string store_dir() const { return TranslationStore::directory(); }
    const std::string& root() const { return m_dir; }

private:
    std::string m_dir;
    bool m_owned{true};
};

class TranslationStoreTest : public JitExecTest {
protected:
    void register_image(GuestAddr base, GuestAddr end, u64 id) {
        m_memory->images().register_image(GuestImageIdentity{base, end, id, base});
    }
    /// Compile with a fresh compiler (a new thread / process) and execute.
    u16 compile_and_run32(const u8* code, usize len, CompiledBlock** out = nullptr) {
        BasicBlock block = build_block(code, len);
        m_jit = std::make_unique<JitCompiler>(*m_memory);
        CompiledBlock* cb = m_jit->compile(block);
        EXPECT_NE(cb, nullptr);
        if (out) *out = cb;
        if (cb == nullptr) return 0xFFFF;
        m_cpu->rip = kImageBase;
        m_cpu->gpr.set32(EAX, 0);
        m_cpu->gpr.set32(ECX, 0);
        EXPECT_EQ(test::execute_like_dispatcher(*m_jit, *cb, *m_cpu), JitExecResult::Continue);
        return static_cast<u16>(m_cpu->gpr.get32(EAX));
    }
    struct ImageBlock {
        GuestAddr addr;
        std::vector<u8> bytes;
    };
    /// Builds one translation image over [kImageBase, kImageEnd) from @p code
    /// (one block per entry, written to guest memory at its address), writes
    /// it under @p session and loads it. Returns the image-mode emissions, in
    /// guest-address order, for inspection.
    /// @p after_write runs once every block's bytes are in guest memory and
    /// before any compiles -- where a loader registers per-module data (the
    /// volatile metadata) after its own writes.
    std::vector<JitCompiler::ImageBlockInput> build_image(
        StoreSession& session, std::vector<ImageBlock> code, u64 id, const char* file,
        const std::function<void()>& after_write = {}) {
        std::sort(code.begin(), code.end(),
                  [](const ImageBlock& a, const ImageBlock& b) { return a.addr < b.addr; });
        register_image(kImageBase, kImageEnd, id);
        EXPECT_TRUE(session.open());
        const u8* key = TranslationStore::mac_key_for_images();
        EXPECT_NE(key, nullptr);
        if (key == nullptr) return {};
        JitCompiler builder(*m_memory);
        std::vector<JitCompiler::ImageBlockInput> blocks;
        std::vector<BasicBlock> decoded;
        for (const ImageBlock& b : code) {
            decoded.push_back(build_block64_at(b.addr, b.bytes.data(), b.bytes.size()));
        }
        if (after_write) after_write();
        for (usize i = 0; i < code.size(); ++i) {
            const ImageBlock& b = code[i];
            BasicBlock& block = decoded[i];
            auto& input = blocks.emplace_back();
            input.addr = b.addr;
            EXPECT_TRUE(builder.compile_for_image(block, input.emission))
                << "decline " << builder.m_image_decline << " at 0x" << std::hex << b.addr;
            input.guest_bytes = b.bytes;
        }
        timage::TableHeader header{};
        header.is_64bit = 1;
        header.image_base = kImageBase;
        header.image_id = id;
        header.image_size = kImageEnd - kImageBase;
        builder.image_identity(true, header.cfg_hash, header.pin_layout, header.ir_policy,
                               header.flags);
        std::vector<u8> bytes, tables;
        EXPECT_TRUE(JitCompiler::build_image_payload(blocks, header, bytes, tables));
        std::string error;
        const std::string path = session.root() + "/" + file;
        EXPECT_TRUE(timage::write_image(path, bytes, tables, key, error)) << error;
        EXPECT_NE(timage::load_image(path, key, error), nullptr) << error;
        return blocks;
    }
    /// Runs from @p rip in a translation image the way the dispatcher does:
    /// each time the chain exits to a RIP inside the image it adopts that
    /// block and enters again, until it exits outside the image, raises, or
    /// @p max_entries is spent. Returns the last result.
    JitExecResult run_image_from(JitCompiler& runner, BlockCache& cache, CpuState& cpu,
                                 int max_entries = 1) {
        JitExecResult r = JitExecResult::Continue;
        for (int n = 0; n < max_entries; ++n) {
            BasicBlock* block = cache.lookup(cpu.rip);
            if (block == nullptr || block->compiled_code == nullptr) {
                BasicBlock adopted;
                CompiledBlock* cb = runner.adopt_from_image(cpu.rip, true, adopted);
                EXPECT_NE(cb, nullptr) << "no image block at 0x" << std::hex << cpu.rip;
                if (cb == nullptr) return JitExecResult::Unsupported;
                block = cache.insert(std::move(adopted));
                EXPECT_NE(block, nullptr);
                if (block == nullptr) return JitExecResult::Unsupported;
                runner.publish_adopted_block(*block, *cb);
            }
            CompiledBlock entry = compiled_from_cache(*block);
            r = test::execute_like_dispatcher(runner, entry, cpu);
            if (r != JitExecResult::Continue || cpu.pending_raise.active) return r;
            if (cpu.rip < kImageBase || cpu.rip >= kImageEnd) return r;
        }
        return r;
    }
    u16 compile_and_run64(const u8* code, usize len) {
        BasicBlock block = build_block64_at(kX64Block, code, len);
        m_jit = std::make_unique<JitCompiler>(*m_memory);
        CompiledBlock* cb = m_jit->compile(block);
        EXPECT_NE(cb, nullptr);
        if (cb == nullptr) return 0xFFFF;
        CpuState cpu;
        cpu.init_long_mode();
        cpu.rip = kX64Block;
        cpu.gpr.set64(static_cast<u8>(RegIndex::RSP), 0x10000);
        EXPECT_EQ(test::execute_like_dispatcher(*m_jit, *cb, cpu), JitExecResult::Continue);
        return static_cast<u16>(cpu.gpr.get64(static_cast<u8>(RegIndex::RAX)));
    }
    /// kAdcCode at kImageBase (x86) or kX64Block (x64), entered with
    /// EAX = kAdcEaxIn and CF = 1, with a fresh compiler. Returns EAX.
    u32 compile_and_run_adc(bool is64) {
        BasicBlock block = is64 ? build_block64_at(kX64Block, kAdcCode, sizeof kAdcCode)
                                : build_block(kAdcCode, sizeof kAdcCode);
        m_jit = std::make_unique<JitCompiler>(*m_memory);
        CompiledBlock* cb = m_jit->compile(block);
        EXPECT_NE(cb, nullptr);
        if (cb == nullptr) return 0xFFFFFFFFu;
        CpuState cpu64;
        if (is64) {
            cpu64.init_long_mode();
            cpu64.gpr.set64(static_cast<u8>(RegIndex::RSP), 0x10000);
        }
        CpuState& cpu = is64 ? cpu64 : *m_cpu;
        cpu.rip = is64 ? kX64Block : kImageBase;
        cpu.gpr.set32(EAX, kAdcEaxIn);
        cpu.flags.set_cf(true);
        EXPECT_EQ(test::execute_like_dispatcher(*m_jit, *cb, cpu), JitExecResult::Continue);
        return cpu.gpr.get32(EAX);
    }
    /// Write the code first, then register the image (a loader maps, then
    /// the image is clean).
    void place_image(const u8* code, usize len, u64 id = 0x1234) {
        ASSERT_TRUE(m_memory->write_bytes(kImageBase, code, len));
        register_image(kImageBase, kImageEnd, id);
    }
};

/// With false, code as the loader left it; with true, on pages the program
/// wrote itself.
class StoreKindsTest : public TranslationStoreTest, public ::testing::WithParamInterface<bool> {};
INSTANTIATE_TEST_SUITE_P(Pages, StoreKindsTest, ::testing::Bool(), [](const auto& info) {
    return std::string(info.param ? "Unpacked" : "Clean");
});

}  // namespace

// lookup_clean remembers the image-free range a thread last found. An image
// registered inside that range, one removed again, and a second registry must
// each be answered from their own current layout.
TEST(GuestImageRegistryTest, RememberedGapFollowsTheRegisteredImages) {
    GuestImageRegistry reg;
    GuestImageRegistry other;
    GuestImageIdentity out;
    reg.register_image({0x10000, 0x20000, 1, 0x10000});
    reg.register_image({0x80000, 0x90000, 2, 0x80000});
    other.register_image({0x40000, 0x50000, 3, 0x40000});
    EXPECT_FALSE(reg.lookup_clean(0x40000, 16, out));
    EXPECT_FALSE(reg.lookup_clean(0x40000, 16, out));  // from the kept range
    EXPECT_TRUE(other.lookup_clean(0x40000, 16, out));
    EXPECT_EQ(out.id, 3u);
    EXPECT_FALSE(reg.lookup_clean(0x40000, 16, out));
    EXPECT_TRUE(reg.lookup_clean(0x1FFF0, 16, out));   // both edges of the gap
    EXPECT_FALSE(reg.lookup_clean(0x1FFF8, 16, out));
    EXPECT_FALSE(reg.lookup_clean(0x20000, 1, out));
    EXPECT_FALSE(reg.lookup_clean(0x7FFFF, 1, out));
    EXPECT_TRUE(reg.lookup_clean(0x80000, 1, out));
    EXPECT_FALSE(reg.lookup_clean(0x90000, 1, out));   // above the last image
    EXPECT_FALSE(reg.lookup_clean(0x100, 1, out));     // below the first
    EXPECT_FALSE(reg.lookup_clean(0x40000, 16, out));
    reg.register_image({0x40000, 0x41000, 4, 0x40000});
    EXPECT_TRUE(reg.lookup_clean(0x40000, 16, out));
    EXPECT_EQ(out.id, 4u);
    reg.note_modified(0x40000, 1);
    EXPECT_FALSE(reg.lookup_clean(0x40000, 16, out));
    reg.unregister_overlapping(0x10000, 1);
    EXPECT_FALSE(reg.lookup_clean(0x10000, 1, out));
}

// A thread remembers the pages it has marked. The memory must end with the
// image set it was made under, belong to one registry, and never cover a page
// only part of which was an image's when it was marked.
TEST(GuestImageRegistryTest, RepeatedMarksOnOneThreadFollowTheLayout) {
    GuestImageRegistry reg;
    GuestImageRegistry other;
    GuestImageIdentity out;
    reg.register_image({0x10000, 0x20000, 1, 0x10000});
    other.register_image({0x10000, 0x20000, 2, 0x10000});
    for (int i = 0; i < 3; ++i) reg.note_modified(0x11008, 8);
    EXPECT_FALSE(reg.lookup_clean(0x11000, 1, out));
    EXPECT_TRUE(other.lookup_clean(0x11000, 1, out));
    other.note_modified(0x11008, 8);
    EXPECT_FALSE(other.lookup_clean(0x11000, 1, out));

    // The same image loaded again is clean, and the same store marks it again.
    reg.register_image({0x10000, 0x20000, 3, 0x10000});
    EXPECT_TRUE(reg.lookup_clean(0x11000, 1, out));
    reg.note_modified(0x11008, 8);
    EXPECT_FALSE(reg.lookup_clean(0x11000, 1, out));

    // A store crossing into the next page marks both, remembered or not.
    reg.note_modified(0x11FFC, 8);
    EXPECT_FALSE(reg.lookup_clean(0x12000, 1, out));

    // Between images, then an image arrives there.
    reg.register_image({0x80000, 0x90000, 4, 0x80000});
    reg.note_modified(0x40000, 8);
    reg.note_modified(0x40000, 8);
    reg.register_image({0x40000, 0x41000, 5, 0x40000});
    EXPECT_TRUE(reg.lookup_clean(0x40000, 1, out));
    reg.note_modified(0x40000, 8);
    EXPECT_FALSE(reg.lookup_clean(0x40000, 1, out));

    // An image ending inside a page: a store past its end leaves it clean,
    // and the next store inside it still counts.
    reg.register_image({0x50000, 0x50800, 6, 0x50000});
    reg.note_modified(0x50900, 8);
    EXPECT_TRUE(reg.lookup_clean(0x50000, 1, out));
    reg.note_modified(0x50100, 8);
    EXPECT_FALSE(reg.lookup_clean(0x50000, 1, out));
}

// Lookups inside an image: writes, removal, a new
// image at the same address and a second registry must show through at once.
TEST(GuestImageRegistryTest, ImageLookupFollowsItsPagesAndTheLayout) {
    GuestImageIdentity out;
    {
        GuestImageRegistry reg;
        GuestImageRegistry other;
        reg.register_image({0x10000, 0x20000, 1, 0x10000});
        other.register_image({0x10000, 0x18000, 2, 0x10000});
        EXPECT_TRUE(reg.lookup_clean(0x10000, 16, out));
        EXPECT_EQ(out.id, 1u);
        EXPECT_TRUE(other.lookup_clean(0x10000, 16, out));
        EXPECT_EQ(out.id, 2u);
        EXPECT_FALSE(other.lookup_clean(0x18000, 16, out));
        EXPECT_TRUE(reg.lookup_clean(0x18000, 16, out));
        EXPECT_EQ(out.id, 1u);
        EXPECT_FALSE(reg.lookup_clean(0x1FFF8, 16, out));  // runs past the end
        std::thread([&] { reg.note_modified(0x11000, 1); }).join();
        EXPECT_FALSE(reg.lookup_clean(0x11FFF, 1, out));
        EXPECT_FALSE(reg.lookup_clean(0x10FFF, 2, out));  // reaches the page
        EXPECT_TRUE(reg.lookup_clean(0x12000, 1, out));
        std::thread([&] { reg.register_image({0x10000, 0x20000, 3, 0x10000}); }).join();
        EXPECT_TRUE(reg.lookup_clean(0x11000, 1, out));
        EXPECT_EQ(out.id, 3u);
        reg.note_modified(0, 0);
        EXPECT_FALSE(reg.lookup_clean(0x12000, 1, out));
        std::thread([&] { reg.unregister_overlapping(0x10000, 1); }).join();
        EXPECT_FALSE(reg.lookup_clean(0x12000, 1, out));
        EXPECT_TRUE(other.lookup_clean(0x12000, 1, out));
    }
    GuestImageRegistry fresh;  // may take the storage of one that is gone
    fresh.register_image({0x90000, 0x91000, 4, 0x90000});
    EXPECT_FALSE(fresh.lookup_clean(0x12000, 1, out));
}

// The decoder and the store go by the page a block starts on: a block that
// starts on an unchanged page and runs into a changed one is neither.
TEST(GuestImageRegistryTest, PagesOfARangeFollowTheFirstPage) {
    using Pages = GuestImageRegistry::Pages;
    GuestImageRegistry reg;
    GuestImageIdentity out;
    EXPECT_EQ(reg.pages_at(0x10000, 16, out), Pages::None);
    reg.register_image({0x10000, 0x20000, 7, 0x10000});
    EXPECT_EQ(reg.pages_at(0x10000, 0x10000, out), Pages::Clean);
    EXPECT_EQ(out.id, 7u);
    reg.note_modified(0x12000, 1);
    out = {};
    EXPECT_EQ(reg.pages_at(0x12000, 0x2000, out), Pages::Modified);
    EXPECT_EQ(out.id, 7u);
    out = {};
    EXPECT_EQ(reg.pages_at(0x11FFF, 2, out), Pages::Mixed);
    EXPECT_EQ(out.id, 7u);
    EXPECT_EQ(reg.pages_at(0x13000, 0x1000, out), Pages::Clean);
    EXPECT_EQ(reg.pages_at(0x1FFFF, 2, out), Pages::None);
    EXPECT_EQ(reg.pages_at(0x12000, 0, out), Pages::None);
    EXPECT_EQ(reg.pages_at(0x20000, 1, out), Pages::None);
    reg.note_modified(0, 0);
    EXPECT_EQ(reg.pages_at(0x13000, 1, out), Pages::Modified);
}

// Which code is a program's own decides its tier policy as well, so an image
// is one with the store off too.
TEST(GuestImageRegistryTest, ImagesAreRegisteredWithTheStoreOff) {
    set_translation_store_mode_for_test(true, TranslationStoreMode::Off);
    GuestImageRegistry reg;
    GuestImageIdentity out;
    reg.register_image({0x10000, 0x14000, 7, 0x10000});
    EXPECT_TRUE(reg.contains(0x10000));
    EXPECT_TRUE(reg.lookup_clean(0x12000, 16, out));
    EXPECT_EQ(out.id, 7u);
    reg.note_modified(0x12000, 1);
    EXPECT_FALSE(reg.lookup_clean(0x12000, 1, out));
    EXPECT_TRUE(reg.contains(0x12000));
    set_translation_store_mode_for_test(false, TranslationStoreMode::Off);
}

TEST_F(TranslationStoreTest, SnapshotCompilePublishesOnlyMatchingGuestCode) {
    StoreSession session;
    ASSERT_TRUE(session.open());
    JitCompileMemo::enable_compile_memo();
    for (bool is_64bit : {false, true}) {
        const GuestAddr address = is_64bit ? kX64Block : kImageBase;
        SCOPED_TRACE(is_64bit);
        const BasicBlock stale = vitreo::cli::decode_basic_block_snapshot(
            kDivCode, address, is_64bit);
        ASSERT_EQ(stale.byte_length, sizeof kDivCode);
        ASSERT_TRUE(m_memory->write_bytes(address, kDivCode101, sizeof kDivCode101));
        ASSERT_TRUE(m_memory->protect_region(address, 0x1000, MemoryProtection::ReadExecute));
        {
            JitCompiler producer(*m_memory);
            EXPECT_EQ(producer.compile(stale, fnv1a64_bytes(kDivCode, sizeof kDivCode)), nullptr);
            EXPECT_TRUE(producer.compile_source_changed());
            const BasicBlock current = vitreo::cli::decode_basic_block_snapshot(
                kDivCode101, address, is_64bit);
            ASSERT_NE(producer.compile(current, fnv1a64_bytes(kDivCode101, sizeof kDivCode101)),
                      nullptr);
        }
        JitCompiler consumer(*m_memory);
        BasicBlock adopted;
        ASSERT_TRUE(consumer.try_adopt_shared_block(address, is_64bit, adopted));
        auto compiled = compiled_from_cache(adopted);
        CpuState cpu;
        if (is_64bit) {
            cpu.init_long_mode();
            cpu.gpr.set64(static_cast<u8>(RegIndex::RSP), 0x10000);
        } else {
            cpu = *m_cpu;
        }
        cpu.rip = address;
        EXPECT_EQ(test::execute_like_dispatcher(consumer, compiled, cpu), JitExecResult::Continue);
        EXPECT_EQ(cpu.gpr.get32(EAX), kDiv101ExpectedAx);
    }
}

// ---- format and primitives --------------------------------------------------

// SipHash-2-4 reference vector (Aumasson & Bernstein, "SipHash: a fast
// short-input PRF", Appendix A): key 00..0f, message 00..0e.
TEST(TranslationStoreFormat, SipHashReferenceVector) {
    u8 key[16];
    for (u8 i = 0; i < 16; ++i) key[i] = i;
    u8 msg[15];
    for (u8 i = 0; i < 15; ++i) msg[i] = i;
    EXPECT_EQ(TranslationStore::siphash24(key, msg, sizeof msg), 0xa129ca6149be45e5ull);
}

// Arm ARM C6.2: MOVZ (sf=1, opc=10) 0xD2800000, MOVN (opc=00) 0x92800000,
// MOVK (opc=11) 0xF2800000; hw in bits 22:21, imm16 in 20:5, Rd in 4:0.
TEST(TranslationStoreFormat, MovImm64EncodingFollowsTheArchitecture) {
    u32 w[4];
    ASSERT_EQ(encode_mov_imm64(16, 0, w), 1u);
    EXPECT_EQ(w[0], 0xD2800010u);
    ASSERT_EQ(encode_mov_imm64(16, ~u64{0}, w), 1u);
    EXPECT_EQ(w[0], 0x92800010u);
    ASSERT_EQ(encode_mov_imm64(16, 0x0000000100020003ull, w), 3u);
    EXPECT_EQ(w[0], 0xD2800070u);  // MOVZ X16, #3
    EXPECT_EQ(w[1], 0xF2A00050u);  // MOVK X16, #2, LSL #16
    EXPECT_EQ(w[2], 0xF2C00030u);  // MOVK X16, #1, LSL #32
}

TEST(TranslationStoreFormat, StoreRootCarriesASpotlightExclusionMarker) {
    StoreSession session;
    ASSERT_TRUE(session.open());
    const std::string marker = session.root() + "/.metadata_never_index";
    struct stat sb{};
    ASSERT_EQ(::lstat(marker.c_str(), &sb), 0);
    EXPECT_TRUE(S_ISREG(sb.st_mode));
}

TEST(TranslationStoreFormat, EmissionRoundTripsAndRejectsTruncation) {
    StoredEmission e;
    e.words = {0xD2800010u, 0xF2A00050u, 0xD503201Fu, 0xD65F03C0u};
    e.hot_end_pos = 4;
    e.link_entry_pos = 1;
    e.call_entry_pos = 0xFFFFFFFFu;
    e.insn_pos_count = 1;
    e.insn_arm_pos = {1};
    e.insn_arm_end = {3};
    e.insn_rips = {0x401000};
    e.insn_flag_recovery.resize(1);
    e.insn_rsp_undo = {0};
    e.raise_entry_plain_pos = ~u64{0};
    e.pin_layout = 7;
    e.instruction_count = 1;
    e.relocs.push_back(StoredHostReloc{0, 2, 16, 0x20000});
    e.process_stubs = stored_stub::kCaptureCf | stored_stub::kRaiseExit;
    e.mem_helpers.push_back(StoredMemHelper{0x40, 4, 1});
    std::vector<u8> bytes;
    encode_stored_emission(e, bytes);
    StoredEmission back;
    ASSERT_TRUE(decode_stored_emission(bytes.data(), bytes.size(), back));
    EXPECT_TRUE(stored_emission_equal(e, back));
    EXPECT_EQ(stored_emission_difference(e, back), nullptr);
    StoredEmission changed = back;
    changed.words.pop_back();
    EXPECT_STREQ(stored_emission_difference(e, changed), "words");
    changed = back;
    changed.insn_rsp_undo[0] = 1;
    EXPECT_STREQ(stored_emission_difference(e, changed), "insn_rsp_undo");
    StoredEmission no_stubs = back;
    no_stubs.process_stubs = 0;
    EXPECT_FALSE(stored_emission_equal(e, no_stubs));
    StoredEmission no_helpers = back;
    no_helpers.mem_helpers.clear();
    EXPECT_FALSE(stored_emission_equal(e, no_helpers));
    EXPECT_STREQ(stored_emission_difference(e, no_helpers), "mem_helpers");
    for (usize cut = 1; cut < bytes.size(); cut += 7) {
        StoredEmission partial;
        EXPECT_FALSE(decode_stored_emission(bytes.data(), bytes.size() - cut, partial))
            << "decode accepted a payload truncated by " << cut;
    }
}

TEST(TranslationStoreFormat, PartsCarryTheirBytesOrTheirDigest) {
    StoredEmission e;
    e.words = {0xD503201Fu, 0xD503201Fu, 0xD503201Fu, 0xD503201Fu};
    e.pin_arm.fill(0xFF);
    StoredPart clean;
    clean.start = 0x4000;
    clean.first_word = 1;
    clean.stub = 2;
    clean.size = 3;
    clean.bytes = {0x90, 0x90, 0xC3};
    StoredPart unpacked = clean;
    unpacked.start = 0x5000;
    unpacked.digest = true;
    const GuestCodeDigest digest = guest_code_digest(clean.bytes.data(), clean.bytes.size());
    // FIPS 180-4, checked with `printf '\x90\x90\xc3' | shasum -a 256`.
    EXPECT_TRUE(std::equal(digest.begin(), digest.end(), std::begin(kDigestOf9090C3)));
    unpacked.bytes.assign(digest.begin(), digest.end());
    e.parts = {clean, unpacked};
    ASSERT_TRUE(stored_emission_well_formed(e));
    std::vector<u8> bytes;
    encode_stored_emission(e, bytes);
    StoredEmission back;
    ASSERT_TRUE(decode_stored_emission(bytes.data(), bytes.size(), back));
    EXPECT_EQ(back.parts, e.parts);
    EXPECT_FALSE(decode_stored_emission(bytes.data(), bytes.size() - 1, back));
    StoredEmission other = e;
    other.parts[1].digest = false;
    EXPECT_FALSE(stored_emission_well_formed(other));
    EXPECT_FALSE(stored_parts_match(e, other));
    other = e;
    other.parts[1].size = 4;
    EXPECT_TRUE(stored_emission_well_formed(other));
    EXPECT_FALSE(stored_parts_match(e, other));
}

TEST(TranslationStoreFormat, ReusedRecoveryStorageKeepsIndependentUndoAndVectorState) {
    StoredEmission source;
    source.insn_pos_count = source.instruction_count = 3;
    source.insn_arm_pos = {0, 1, 2};
    source.insn_arm_end = {1, 2, 3};
    source.insn_rips = {0x401000, 0x401002, 0x401003};
    source.insn_flag_recovery.resize(3);
    source.insn_rsp_undo = {8, -8, 0};
    source.insn_flag_recovery[1].xmm_in_v = 0x8000;
    std::vector<u8> bytes;
    encode_stored_emission(source, bytes);

    StoredEmission out = source;
    for (auto& recovery : out.insn_flag_recovery) {
        recovery.rsp_undo = 8;
        recovery.xmm_in_v = 1;
    }
    ASSERT_TRUE(decode_stored_emission(bytes.data(), bytes.size(), out));
    EXPECT_TRUE(stored_emission_equal(source, out));
    for (usize size = 0; size < bytes.size(); ++size) {
        EXPECT_FALSE(decode_stored_emission(bytes.data(), size, out)) << size;
    }
    ASSERT_TRUE(decode_stored_emission(bytes.data(), bytes.size(), out));
    EXPECT_TRUE(stored_emission_equal(source, out));
}

// Format 10: LEB128 integers (zigzag for signed), RIP deltas, raw words.
TEST(TranslationStoreFormat, CompactEncodingKeepsEveryExtremeValue) {
    StoredEmission e;
    e.words = {0xFFFFFFFFu, 0u, 0x80000000u};
    e.hot_end_pos = 0xFFFFFFFFu;
    e.call_entry_pos = 0;
    e.insn_pos_count = 3;
    e.insn_arm_pos = {0, 1, 0xFFFFFFFFu};
    e.insn_arm_end = {1, 0xFFFFFFFFu, 0};
    // Increasing, then a backward step (wraps the delta), then the top.
    e.insn_rips = {0x3ffa00001000ull, 0x10ull, ~u64{0}};
    e.insn_flag_recovery.resize(3);
    e.insn_flag_recovery[0].src_imm = ~u64{0};
    e.insn_flag_recovery[1].rsp_undo = -128;
    e.insn_flag_recovery[2].rsp_undo = 127;
    e.insn_rsp_undo = {-128, 127, -1};
    e.cold_lazy.push_back({~u64{0}, 0, 1, 0x7F, 0xFF, 0xFFFFFFFFu, 0x80u});
    e.raise_entry_plain_pos = ~u64{0};
    e.raise_entry_restore_pos = {0, 0x7F, 0x80, 0x3FFF, ~u64{0}};
    e.terminal_opcode = 0xFFFF;
    e.instruction_count = 3;
    e.relocs.push_back(StoredHostReloc{0xFFFFFFFFu, 0xFF, 0xFF, ~u64{0}});
    std::vector<u8> bytes;
    encode_stored_emission(e, bytes);
    StoredEmission back;
    ASSERT_TRUE(decode_stored_emission(bytes.data(), bytes.size(), back));
    EXPECT_TRUE(stored_emission_equal(e, back));
    EXPECT_EQ(back.insn_rips, e.insn_rips);
    EXPECT_EQ(back.insn_rsp_undo, e.insn_rsp_undo);
    EXPECT_EQ(back.insn_flag_recovery[1].rsp_undo, -128);
}

TEST(TranslationStoreFormat, CompactEncodingShrinksATypicalRecord) {
    // A 7-instruction block's metadata: small positions and RIP steps.
    StoredEmission e;
    e.words.assign(140, 0xD503201Fu);
    e.insn_pos_count = 7;
    for (u32 i = 0; i < 7; ++i) {
        e.insn_arm_pos.push_back(i * 20);
        e.insn_arm_end.push_back(i * 20 + 18);
        e.insn_rips.push_back(0x3ffa00401000ull + i * 4);
        e.insn_rsp_undo.push_back(0);
    }
    e.insn_flag_recovery.resize(7);
    e.instruction_count = 7;
    std::vector<u8> bytes;
    encode_stored_emission(e, bytes);
    const usize code = e.words.size() * sizeof(u32);
    // Fixed-width format 9 spent 34 bytes per instruction site; now ~10.
    EXPECT_LT(bytes.size() - code, 7u * 14u + 64u);
}

TEST(TranslationStoreFormat, CompactEncodingRejectsOverlongAndOutOfRangeIntegers) {
    StoredEmission e;
    e.words = {0xD65F03C0u};
    e.instruction_count = 1;
    std::vector<u8> good;
    encode_stored_emission(e, good);
    StoredEmission back;
    ASSERT_TRUE(decode_stored_emission(good.data(), good.size(), back));
    // The word count is the first integer: an 11-byte varint is not a u64.
    std::vector<u8> overlong(11, 0x80);
    overlong.back() = 0x01;
    overlong.insert(overlong.end(), good.begin() + 1, good.end());
    EXPECT_FALSE(decode_stored_emission(overlong.data(), overlong.size(), back));
    // hot_end_pos (a u32) follows the one raw word: 2^32 does not fit.
    std::vector<u8> wide(good.begin(), good.begin() + 1 + 4);
    const u8 too_big[] = {0x80, 0x80, 0x80, 0x80, 0x10};
    wide.insert(wide.end(), std::begin(too_big), std::end(too_big));
    wide.insert(wide.end(), good.begin() + 1 + 4 + 1, good.end());
    EXPECT_FALSE(decode_stored_emission(wide.data(), wide.size(), back));
}

// ---- end to end in one test process ----------------------------------------

TEST_F(TranslationStoreTest, WarmAdoptionMatchesColdAndRelocatesHelpers) {
    StoreSession session;
    place_image(kDivCode, sizeof kDivCode);
    ASSERT_TRUE(session.open());
    EXPECT_EQ(compile_and_run32(kDivCode, sizeof kDivCode), kDivExpectedAx);
    EXPECT_EQ(outcome_count(TranslationOutcome::Fresh), 1u);
    EXPECT_EQ(tstats::count(Event::Produced), 1u);
    EXPECT_GE(tstats::count(Event::ProducedRelocs), 1u);

    session.new_process();
    ASSERT_TRUE(session.open());
    EXPECT_EQ(compile_and_run32(kDivCode, sizeof kDivCode), kDivExpectedAx);
    EXPECT_EQ(outcome_count(TranslationOutcome::StoreHit), 1u);
    EXPECT_EQ(outcome_count(TranslationOutcome::Fresh), 0u);
    EXPECT_EQ(tstats::count(Event::Hit), 1u);
}

TEST_F(TranslationStoreTest, NothingIsStoredOnAVolumeShortOfSpace) {
    StoreSession session;
    TranslationStore::set_free_bytes_for_test(1ull << 30);
    place_image(kDivCode, sizeof kDivCode);
    ASSERT_TRUE(session.open());
    EXPECT_EQ(compile_and_run32(kDivCode, sizeof kDivCode), kDivExpectedAx);
    EXPECT_EQ(outcome_count(TranslationOutcome::Fresh), 1u);
    EXPECT_EQ(tstats::count(Event::Produced), 0u);
    EXPECT_EQ(tstats::count(Event::SkipFull), 1u);
}

TEST_F(TranslationStoreTest, AFullStoreStillTakesAShareOfEachProcess) {
    StoreSession session;
    ASSERT_TRUE(session.open());
    const std::string dir = session.store_dir();
    session.new_process();
    // 3 MB of a live writer (its lock keeps them) in a store capped at 2 MB.
    const std::string path = dir + "/seg-1000-1-00000000.tss";
    const int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0600);
    ASSERT_GE(fd, 0);
    ASSERT_EQ(::flock(fd, LOCK_EX), 0);
    const std::string blob(3u << 20, 'x');
    ASSERT_EQ(::write(fd, blob.data(), blob.size()), static_cast<ssize_t>(blob.size()));
    ::setenv("VITREO_TRANSLATION_STORE_MAX_MB", "2", 1);
    const bool opened = session.open();
    ::unsetenv("VITREO_TRANSLATION_STORE_MAX_MB");
    ASSERT_TRUE(opened);

    // Records of 32 KB each: an eighth of the cap holds seven of them.
    StoredEmission e;
    e.words.assign(8192, 0xD503201Fu);  // NOP
    const u8 code[4] = {0x90, 0x90, 0x90, 0x90};
    StoredKey key;
    key.guest_size = sizeof code;
    for (u64 i = 0; i < 12; ++i) {
        key.start_addr = 0x1000 + 0x10 * i;
        TranslationStore::offer(key, code, e);
    }
    EXPECT_EQ(tstats::count(Event::Produced), 7u);
    EXPECT_EQ(tstats::count(Event::SkipFull), 5u);
    ::close(fd);
}

TEST_F(TranslationStoreTest, X64BlockIsStoredAndAdopted) {
    StoreSession session;
    ASSERT_TRUE(m_memory->write_bytes(kX64Block, kDivCode, sizeof kDivCode));
    register_image(kImageBase, kImageEnd, 0x64);
    ASSERT_TRUE(session.open());
    EXPECT_EQ(compile_and_run64(kDivCode, sizeof kDivCode), kDivExpectedAx);
    EXPECT_EQ(tstats::count(Event::Produced), 1u);
    session.new_process();
    ASSERT_TRUE(session.open());
    EXPECT_EQ(compile_and_run64(kDivCode, sizeof kDivCode), kDivExpectedAx);
    EXPECT_EQ(outcome_count(TranslationOutcome::StoreHit), 1u);
}

// The store directory is keyed on the JIT's sources (VITREO_JIT_SOURCE_
// IDENTITY), not the binary, so a rebuild keeps it. A record that bakes no
// host address is adopted by another build; one that bakes host addresses
// (relocations, valid only for the build that wrote them) is refused and
// compiled fresh.
TEST_F(TranslationStoreTest, AnotherBuildAdoptsOnlyRecordsWithoutHostAddresses) {
    StoreSession session;
    struct Restore {
        ~Restore() { TranslationStore::set_build_tag_for_test(0); }
    } restore;
    ASSERT_TRUE(m_memory->write_bytes(kX64Block, kDivCode, sizeof kDivCode));
    ASSERT_TRUE(m_memory->write_bytes(kImageBase, kAdcCode, sizeof kAdcCode));
    register_image(kImageBase, kImageEnd, 0x5150);
    ASSERT_TRUE(session.open());
    // compile_and_run_adc(false) runs on the fixture's CpuState: start each
    // run from the same fresh state (a previous run's lazy flags would
    // otherwise decide the incoming CF).
    const CpuState fresh = *m_cpu;
    EXPECT_EQ(compile_and_run64(kDivCode, sizeof kDivCode), kDivExpectedAx);
    EXPECT_EQ(compile_and_run_adc(false), kAdcExpectedEax);
    EXPECT_EQ(tstats::count(Event::Produced), 2u);

    // "Rebuild": same JIT sources, another binary. With helper mapping by
    // symbol off (VITREO_TRANSLATION_STORE_XBUILD=0), only the record that
    // bakes no host address is adoptable.
    session.new_process();
    TranslationStore::set_build_tag_for_test(0x0BADC0DEu);
    ::setenv("VITREO_TRANSLATION_STORE_XBUILD", "0", 1);
    ASSERT_TRUE(session.open());
    *m_cpu = fresh;
    EXPECT_EQ(compile_and_run_adc(false), kAdcExpectedEax);
    EXPECT_EQ(outcome_count(TranslationOutcome::StoreHit), 1u);
    EXPECT_EQ(compile_and_run64(kDivCode, sizeof kDivCode), kDivExpectedAx);
    ::unsetenv("VITREO_TRANSLATION_STORE_XBUILD");
    EXPECT_EQ(outcome_count(TranslationOutcome::StoreHit), 1u);  // div compiled fresh
    EXPECT_GE(tstats::count(Event::RejectReloc), 1u);
    EXPECT_EQ(tstats::count(Event::Produced), 1u);

    // A sibling of the new build can reuse the replacement even while the
    // previous build's record for the same guest bytes remains in the index.
    session.new_process();
    ASSERT_TRUE(session.open());
    EXPECT_EQ(compile_and_run64(kDivCode, sizeof kDivCode), kDivExpectedAx);
    EXPECT_EQ(outcome_count(TranslationOutcome::StoreHit), 1u);
    EXPECT_EQ(tstats::count(Event::Produced), 0u);
}

TEST_F(TranslationStoreTest, AnotherBuildMapsHelperAddressesBySymbolName) {
    StoreSession session;
    struct Restore {
        ~Restore() { TranslationStore::set_build_tag_for_test(0); }
    } restore;
    ASSERT_TRUE(m_memory->write_bytes(kX64Block, kDivCode, sizeof kDivCode));
    place_image(kDivCode, sizeof kDivCode);
    ASSERT_TRUE(session.open());
    EXPECT_EQ(compile_and_run64(kDivCode, sizeof kDivCode), kDivExpectedAx);
    ASSERT_EQ(tstats::count(Event::Produced), 1u);
    ASSERT_GE(tstats::count(Event::ProducedRelocs), 1u) << "kDivCode must bake a helper";
    TranslationStore::flush();
    const std::string dir = session.store_dir();
    // The producing build entered its helpers in its symbol map.
    std::string map_path;
    for (const auto& entry : std::filesystem::directory_iterator(dir)) {
        if (entry.path().filename().string().starts_with("syms-")) map_path = entry.path();
    }
    ASSERT_FALSE(map_path.empty()) << "no syms-<build>.map in " << dir;

    // Another build of the same JIT sources adopts the helper-baking block,
    // its helper addresses mapped by name, and it runs to the same result.
    session.new_process();
    TranslationStore::set_build_tag_for_test(0x0BADC0DEu);
    ::setenv("VITREO_TRANSLATION_STORE_VERIFY", "all", 1);
    ASSERT_TRUE(session.open());
    EXPECT_EQ(compile_and_run64(kDivCode, sizeof kDivCode), kDivExpectedAx);
    ::unsetenv("VITREO_TRANSLATION_STORE_VERIFY");
    EXPECT_GE(tstats::count(Event::XbuildReloc), 1u);
    EXPECT_EQ(tstats::count(Event::RejectReloc), 0u);
    EXPECT_EQ(tstats::count(Event::VerifyMismatch), 0u);
    EXPECT_EQ(tstats::count(Event::Produced), 0u);

    // A map line whose MAC does not verify is ignored: the block compiles
    // fresh instead.
    {
        std::ifstream in(map_path);
        std::stringstream text;
        text << in.rdbuf();
        std::string s = text.str();
        ASSERT_FALSE(s.empty());
        const usize sp = s.rfind(' ', s.size() - 2);
        ASSERT_NE(sp, std::string::npos);
        s[sp + 1] = s[sp + 1] == '0' ? '1' : '0';  // flip the MAC's first digit
        std::ofstream out(map_path, std::ios::trunc);
        out << s;
    }
    session.new_process();
    TranslationStore::set_build_tag_for_test(0x0DDBA11u);
    ASSERT_TRUE(session.open());
    EXPECT_EQ(compile_and_run64(kDivCode, sizeof kDivCode), kDivExpectedAx);
    EXPECT_EQ(tstats::count(Event::XbuildReloc), 0u);
    EXPECT_GE(tstats::count(Event::RejectReloc), 1u);
}

// Shared translation images (translation_image.hpp): a block compiled in
// image mode, laid out, signed, written and mapped is adopted by a fresh
// compiler without a copy -- its code pointer is inside the mapping -- and
// runs to the same result as an ordinary compile. Withdrawing images stops
// adoption.
TEST_F(TranslationStoreTest, X64BlockAdoptedFromAnImageRunsLikeACompile) {
    StoreSession session;
    timage::reset_for_test();
    ASSERT_TRUE(m_memory->write_bytes(kX64Block, kAdcCode, sizeof kAdcCode));
    ASSERT_TRUE(m_memory->write_bytes(kImageBase, kAdcCode, sizeof kAdcCode));
    register_image(kImageBase, kImageEnd, 0x64);
    ASSERT_TRUE(session.open());
    const u8* key = TranslationStore::mac_key_for_images();
    ASSERT_NE(key, nullptr);

    // Build: image-mode emission of the one block.
    JitCompiler builder(*m_memory);
    std::vector<JitCompiler::ImageBlockInput> blocks;
    for (GuestAddr address : {kImageBase, kX64Block}) {
        BasicBlock block = build_block64_at(address, kAdcCode, sizeof kAdcCode);
        auto& input = blocks.emplace_back();
        input.addr = address;
        // Offline rebuilds of the same bytes are not executable rewrites.
        // Adopt and execute the last emission after crossing the churn limit.
        for (u32 pass = 0; pass <= JitCompileMemo::kChurnRecompileLimit; ++pass) {
            ASSERT_TRUE(builder.compile_for_image(block, input.emission))
                << builder.m_image_decline;
        }
        EXPECT_TRUE(input.emission.cold_lazy.empty());
        EXPECT_TRUE(input.emission.relocs.empty());
        input.guest_bytes.assign(kAdcCode, kAdcCode + sizeof kAdcCode);
    }
    timage::TableHeader header{};
    header.is_64bit = 1;
    header.image_base = kImageBase;
    header.image_id = 0x64;
    header.image_size = kImageEnd - kImageBase;
    builder.image_identity(true, header.cfg_hash, header.pin_layout, header.ir_policy,
                           header.flags);
    std::vector<u8> code, tables;
    ASSERT_TRUE(JitCompiler::build_image_payload(blocks, header, code, tables));
    const std::string path = session.root() + "/test-image.tci";
    std::string error;
    ASSERT_TRUE(timage::write_image(path, code, tables, key, error)) << error;
    EXPECT_EQ(timage::image_block_count(path, key), 2u);
    const timage::LoadedImage* img = timage::load_image(path, key, error);
    ASSERT_NE(img, nullptr) << error;

    // Adopt in a fresh compiler and run.
    BlockCache cache;
    JitCompiler runner(*m_memory);
    runner.set_block_cache(&cache);
    BasicBlock adopted;
    const u64 diag_before =
        JitCompiler::tier_diag_value(JitCompiler::kDiagImgAdoptUncounted) +
        JitCompiler::tier_diag_value(JitCompiler::kDiagImgAdoptOther);
    CompiledBlock* cb = runner.adopt_from_image(kX64Block, true, adopted);
    ASSERT_NE(cb, nullptr);
    // VITREO_JIT_TIER_DIAG counts every adoption, as uncounted tier 0 or other.
    EXPECT_EQ(JitCompiler::tier_diag_value(JitCompiler::kDiagImgAdoptUncounted) +
                  JitCompiler::tier_diag_value(JitCompiler::kDiagImgAdoptOther),
              diag_before + (JitCompiler::s_tier_diag ? 1u : 0u));
    BasicBlock* cached = cache.insert(std::move(adopted));
    ASSERT_NE(cached, nullptr);
    runner.publish_adopted_block(*cached, *cb);
    const u8* lo = img->map->code();
    EXPECT_GE(static_cast<const u8*>(cb->code), lo);
    EXPECT_LT(static_cast<const u8*>(cb->code), lo + img->map->code_size());
    EXPECT_EQ(cb->arena_generation, kImageCodeGeneration);
    EXPECT_TRUE(JitCodeArena::arena_code_live(cb->code, cb->arena_generation));
    CpuState cpu;
    cpu.init_long_mode();
    cpu.rip = kX64Block;
    cpu.gpr.set64(static_cast<u8>(RegIndex::RSP), 0x10000);
    cpu.gpr.set32(EAX, kAdcEaxIn);
    cpu.flags.set_cf(true);
    const CpuState initial = cpu;
    EXPECT_EQ(test::execute_like_dispatcher(runner, *cb, cpu), JitExecResult::Continue);
    EXPECT_EQ(cpu.gpr.get32(EAX), kAdcExpectedEax);

    // Changing a different page withdraws the whole image. The dispatcher
    // must retire even the unaffected cached translation and compile it again.
    m_memory->images().note_modified(kImageBase, 1);
    BasicBlock again;
    EXPECT_EQ(runner.adopt_from_image(kX64Block, true, again), nullptr);
    EXPECT_FALSE(JitCodeArena::arena_code_live(cb->code, cb->arena_generation));
    EXPECT_NE(timage::current_link_token(), timage::kImageLinkTokenValid);
    EXPECT_TRUE(runner.synchronize_arena_generation());
    cached = cache.lookup(kX64Block);
    ASSERT_TRUE(cached == nullptr || cached->compiled_code == nullptr);
    BasicBlock decoded = build_block64_at(kX64Block, kAdcCode, sizeof kAdcCode);
    CompiledBlock* fresh = runner.compile(decoded);
    ASSERT_NE(fresh, nullptr);
    EXPECT_NE(fresh->arena_generation, kImageCodeGeneration);
    cpu = initial;
    EXPECT_EQ(test::execute_like_dispatcher(runner, *fresh, cpu), JitExecResult::Continue);
    EXPECT_EQ(cpu.gpr.get32(EAX), kAdcExpectedEax);
}

// An arena-compiled cache entry for a RIP that a later-mapped translation
// image also holds must be replaceable by adopt_from_image (the dispatch
// upgrade path). Without that, processes that compile during the image build
// delay stay on private MAP_JIT code forever.
TEST_F(TranslationStoreTest, ArenaCompiledBlockYieldsToALaterMappedImage) {
    StoreSession session;
    timage::reset_for_test();
    ASSERT_TRUE(m_memory->write_bytes(kX64Block, kAdcCode, sizeof kAdcCode));
    ASSERT_TRUE(m_memory->write_bytes(kImageBase, kAdcCode, sizeof kAdcCode));
    register_image(kImageBase, kImageEnd, 0x64);
    ASSERT_TRUE(session.open());
    const u8* key = TranslationStore::mac_key_for_images();
    ASSERT_NE(key, nullptr);

    BlockCache cache;
    JitCompiler compiler(*m_memory);
    compiler.set_block_cache(&cache);
    BasicBlock* cached =
        cache.insert(build_block64_at(kX64Block, kAdcCode, sizeof kAdcCode));
    ASSERT_NE(cached, nullptr);
    CompiledBlock* arena = compiler.compile(*cached);
    ASSERT_NE(arena, nullptr);
    compiler.publish_compiled_block(*cached, *arena);
    ASSERT_NE(cached->compiled_code, nullptr);
    EXPECT_NE(cached->compiled_arena_generation, kImageCodeGeneration);

    JitCompiler builder(*m_memory);
    BasicBlock image_src = build_block64_at(kX64Block, kAdcCode, sizeof kAdcCode);
    JitCompiler::ImageBlockInput in;
    in.addr = kX64Block;
    ASSERT_TRUE(builder.compile_for_image(image_src, in.emission)) << builder.m_image_decline;
    in.guest_bytes.assign(kAdcCode, kAdcCode + sizeof kAdcCode);
    timage::TableHeader header{};
    header.is_64bit = 1;
    header.image_base = kImageBase;
    header.image_id = 0x64;
    header.image_size = kImageEnd - kImageBase;
    builder.image_identity(true, header.cfg_hash, header.pin_layout, header.ir_policy,
                           header.flags);
    std::vector<JitCompiler::ImageBlockInput> image_blocks{std::move(in)};
    std::vector<u8> code, tables;
    ASSERT_TRUE(JitCompiler::build_image_payload(image_blocks, header, code, tables));
    const std::string path = session.root() + "/arena-then-image.tci";
    std::string error;
    ASSERT_TRUE(timage::write_image(path, code, tables, key, error)) << error;
    const timage::LoadedImage* img = timage::load_image(path, key, error);
    ASSERT_NE(img, nullptr) << error;
    EXPECT_TRUE(timage::any_images_mapped());
    EXPECT_EQ(timage::image_for(kX64Block, true), img);

    BasicBlock shared;
    CompiledBlock* from_image = compiler.adopt_from_image(kX64Block, true, shared);
    ASSERT_NE(from_image, nullptr);
    EXPECT_EQ(from_image->arena_generation, kImageCodeGeneration);
    ASSERT_TRUE(cache.invalidate(kX64Block));
    cached = cache.insert(std::move(shared));
    ASSERT_NE(cached, nullptr);
    compiler.publish_adopted_block(*cached, *from_image);
    EXPECT_EQ(cached->compiled_arena_generation, kImageCodeGeneration);
    const u8* lo = img->map->code();
    EXPECT_GE(static_cast<const u8*>(cached->compiled_code), lo);
    EXPECT_LT(static_cast<const u8*>(cached->compiled_code), lo + img->map->code_size());

    CpuState cpu;
    cpu.init_long_mode();
    cpu.rip = kX64Block;
    cpu.gpr.set64(static_cast<u8>(RegIndex::RSP), 0x10000);
    cpu.gpr.set32(EAX, kAdcEaxIn);
    cpu.flags.set_cf(true);
    EXPECT_EQ(test::execute_like_dispatcher(compiler, *from_image, cpu),
              JitExecResult::Continue);
    EXPECT_EQ(cpu.gpr.get32(EAX), kAdcExpectedEax);
}

// A rebuilt .tci registered beside an older mapping of the same PE must be
// the one image_for returns (newest registration wins).
TEST_F(TranslationStoreTest, ImageForPrefersTheNewestRegistration) {
    StoreSession session;
    timage::reset_for_test();
    ASSERT_TRUE(m_memory->write_bytes(kX64Block, kAdcCode, sizeof kAdcCode));
    ASSERT_TRUE(m_memory->write_bytes(kImageBase, kAdcCode, sizeof kAdcCode));
    register_image(kImageBase, kImageEnd, 0x64);
    ASSERT_TRUE(session.open());
    const u8* key = TranslationStore::mac_key_for_images();
    ASSERT_NE(key, nullptr);

    auto write_one = [&](const char* name,
                         std::vector<GuestAddr> addrs) -> const timage::LoadedImage* {
        JitCompiler builder(*m_memory);
        std::vector<JitCompiler::ImageBlockInput> blocks;
        for (GuestAddr address : addrs) {
            BasicBlock block = build_block64_at(address, kAdcCode, sizeof kAdcCode);
            auto& input = blocks.emplace_back();
            input.addr = address;
            if (!builder.compile_for_image(block, input.emission)) return nullptr;
            input.guest_bytes.assign(kAdcCode, kAdcCode + sizeof kAdcCode);
        }
        timage::TableHeader header{};
        header.is_64bit = 1;
        header.image_base = kImageBase;
        header.image_id = 0x64;
        header.image_size = kImageEnd - kImageBase;
        builder.image_identity(true, header.cfg_hash, header.pin_layout, header.ir_policy,
                               header.flags);
        std::vector<u8> code, tables;
        if (!JitCompiler::build_image_payload(blocks, header, code, tables)) return nullptr;
        const std::string path = session.root() + "/" + name;
        std::string error;
        if (!timage::write_image(path, code, tables, key, error)) return nullptr;
        return timage::load_image(path, key, error);
    };

    const timage::LoadedImage* older = write_one("older.tci", {kImageBase});
    const timage::LoadedImage* newer =
        write_one("newer.tci", {kImageBase, kX64Block});
    ASSERT_NE(older, nullptr);
    ASSERT_NE(newer, nullptr);
    ASSERT_NE(older, newer);
    EXPECT_EQ(older->header.count, 1u);
    EXPECT_EQ(newer->header.count, 2u);
    EXPECT_EQ(timage::image_for(kX64Block, true), newer);
    EXPECT_EQ(timage::image_for_identity(0x64, kImageBase, true), newer);
}

// The same for a 32-bit (x86) guest block, which runs on the 32-bit JIT:
// the image is keyed by mode, built and adopted in 32-bit mode, and its
// withdrawal drops every thread's return predictors (the 32-bit RSB holds
// host entries that can lie in image code).
TEST_F(TranslationStoreTest, X86BlockAdoptedFromAnImageRunsLikeACompile) {
    StoreSession session;
    timage::reset_for_test();
    place_image(kAdcCode, sizeof kAdcCode, 0x86);
    ASSERT_TRUE(session.open());
    const u8* key = TranslationStore::mac_key_for_images();
    ASSERT_NE(key, nullptr);

    JitCompiler builder(*m_memory);
    BasicBlock block = build_block(kAdcCode, sizeof kAdcCode);
    ASSERT_FALSE(block.is_64bit);
    JitCompiler::ImageBlockInput in;
    in.addr = kImageBase;
    // Offline rebuilds of the same bytes are not executable rewrites.
    // Adopt and execute the last emission after crossing the churn limit.
    for (u32 pass = 0; pass <= JitCompileMemo::kChurnRecompileLimit; ++pass) {
        ASSERT_TRUE(builder.compile_for_image(block, in.emission))
            << builder.m_image_decline;
    }
    in.guest_bytes.assign(kAdcCode, kAdcCode + sizeof kAdcCode);
    timage::TableHeader header{};
    header.is_64bit = 0;
    header.image_base = kImageBase;
    header.image_id = 0x86;
    header.image_size = kImageEnd - kImageBase;
    builder.image_identity(false, header.cfg_hash, header.pin_layout, header.ir_policy,
                           header.flags);
    std::vector<JitCompiler::ImageBlockInput> blocks;
    blocks.push_back(std::move(in));
    std::vector<u8> code, tables;
    ASSERT_TRUE(JitCompiler::build_image_payload(blocks, header, code, tables));
    const std::string path = session.root() + "/test-image32.tci";
    std::string error;
    ASSERT_TRUE(timage::write_image(path, code, tables, key, error)) << error;
    const timage::LoadedImage* img = timage::load_image(path, key, error);
    ASSERT_NE(img, nullptr) << error;

    m_jit = std::make_unique<JitCompiler>(*m_memory);
    BasicBlock adopted;
    // Not served to a 64-bit lookup of the same address.
    EXPECT_EQ(m_jit->adopt_from_image(kImageBase, true, adopted), nullptr);
    CompiledBlock* cb = m_jit->adopt_from_image(kImageBase, false, adopted);
    ASSERT_NE(cb, nullptr);
    const u8* lo = img->map->code();
    EXPECT_GE(static_cast<const u8*>(cb->code), lo);
    EXPECT_LT(static_cast<const u8*>(cb->code), lo + img->map->code_size());
    m_cpu->rip = kImageBase;
    m_cpu->gpr.set32(EAX, kAdcEaxIn);
    m_cpu->flags.set_cf(true);
    EXPECT_EQ(test::execute_like_dispatcher(*m_jit, *cb, *m_cpu), JitExecResult::Continue);
    EXPECT_EQ(m_cpu->gpr.get32(EAX), kAdcExpectedEax);

    const u32 epoch = JitCompiler::predictor_epoch_for_test();
    m_memory->images().note_modified(kImageBase, 1);
    BasicBlock again;
    EXPECT_EQ(m_jit->adopt_from_image(kImageBase, false, again), nullptr);
    EXPECT_NE(JitCompiler::predictor_epoch_for_test(), epoch);
}

// Cold-entry counter sites (jit_compiler_cold_residency.hpp) are stored with
// raw ordinals and bound to a counter run by each adopting process's
// finalize_code, through the cold-counter dispatch tail the record names.
TEST_F(TranslationStoreTest, X64ColdCounterSitesAreStoredUnboundAndBoundOnAdoption) {
    JitCompiler::set_cold_residency_for_test(1);
    struct Restore {
        ~Restore() { JitCompiler::set_cold_residency_for_test(-1); }
    } restore;
    const auto bound_sites = [](const CompiledBlock& cb) {
        std::vector<u32> data;
        for (const WordRange& r : block_word_ranges(cb)) {
            for (const u32* w = r.begin; w + 2 < r.end; ++w) {
                if (w[0] == JitCompiler::cold_counter_site_word() &&
                    w[1] == 0xD63F03C0u /* BLR X30 */) {
                    data.push_back(w[2]);
                }
            }
        }
        return data;
    };
    // mov rax, [rbx]: one memory access, whose slow path is a cold stub.
    constexpr u8 kLoad[] = {0x48, 0x8B, 0x03};
    constexpr GuestAddr kData = 0x8000;
    constexpr u64 kValue = 0x0123456789ABCDEFull;
    const auto run = [&](std::vector<u32>& sites) {
        BasicBlock block = build_block64_at(kX64Block, kLoad, sizeof kLoad);
        m_jit = std::make_unique<JitCompiler>(*m_memory);
        CompiledBlock* cb = m_jit->compile(block);
        if (cb == nullptr) return u64{0};
        sites = bound_sites(*cb);
        CpuState cpu;
        cpu.init_long_mode();
        cpu.rip = kX64Block;
        cpu.gpr.set64(static_cast<u8>(RegIndex::RSP), 0x10000);
        cpu.gpr.set64(static_cast<u8>(RegIndex::RBX), kData);
        EXPECT_EQ(test::execute_like_dispatcher(*m_jit, *cb, cpu),
                  JitExecResult::Continue);
        return cpu.gpr.get64(static_cast<u8>(RegIndex::RAX));
    };
    StoreSession session("all");
    ASSERT_TRUE(m_memory->write_bytes(kX64Block, kLoad, sizeof kLoad));
    ASSERT_TRUE(m_memory->write_u64(kData, kValue));
    register_image(kImageBase, kImageEnd, 0x64);
    ASSERT_TRUE(session.open());
    std::vector<u32> fresh;
    EXPECT_EQ(run(fresh), kValue);
    EXPECT_EQ(tstats::count(Event::Produced), 1u);
    if (fresh.empty()) GTEST_SKIP() << "the block has no counted cold piece";

    session.new_process();
    ASSERT_TRUE(session.open());
    std::vector<u32> adopted;
    EXPECT_EQ(run(adopted), kValue);
    EXPECT_EQ(outcome_count(TranslationOutcome::StoreVerified), 1u);
    EXPECT_EQ(tstats::count(Event::VerifyMismatch), 0u);
    ASSERT_EQ(adopted.size(), fresh.size());
    for (usize i = 0; i < adopted.size(); ++i) {
        EXPECT_EQ(adopted[i] & 63u, fresh[i] & 63u) << "ordinal " << i;
        EXPECT_NE(adopted[i] >> 6, 0u) << "site " << i << " left unbound";
        EXPECT_NE(adopted[i] >> 6, fresh[i] >> 6)
            << "site " << i << " shares the producer's counter run";
    }
}

// IR tier-up (jit_compiler_cold_residency.hpp): a tier-0 record is stored
// with its tier counter site unbound and bound to a fresh slot on adoption;
// the tier-1 compile that follows stores its own record, and a later process
// adopts that record as the block's first translation.
TEST_P(StoreKindsTest, X64TierZeroAndTierOneRecordsRoundTrip) {
    const char* ir_env = std::getenv("VITREO_JIT_IR");
    if (!(ir_env == nullptr || ir_env[0] == '\0' || JitCompiler::ir_enabled_for(true))) {
        GTEST_SKIP() << "VITREO_JIT_IR excludes 64-bit blocks";
    }
    constexpr u32 kThreshold = 4;
    JitCompiler::set_ir_tier_threshold_for_test(kThreshold);
    JitCompiler::reset_ir_tier_for_test();
    struct Restore {
        ~Restore() {
            JitCompiler::reset_ir_tier_for_test();
            JitCompiler::set_ir_tier_threshold_for_test(-1);
        }
    } restore;
    // mov eax, 7 ; add eax, 5
    constexpr u8 kCode[] = {0xB8, 0x07, 0x00, 0x00, 0x00, 0x83, 0xC0, 0x05};
    const auto fresh_cpu = [] {
        CpuState cpu;
        cpu.init_long_mode();
        cpu.rip = kX64Block;
        cpu.gpr.set64(static_cast<u8>(RegIndex::RSP), 0x10000);
        cpu.gpr.set64(static_cast<u8>(RegIndex::RAX), 0xFFFFFFFF00000000ull);
        return cpu;
    };
    const auto tier_data = [](const CompiledBlock& cb) {
        std::vector<u32> data;
        for (const WordRange& r : block_word_ranges(cb)) {
            for (const u32* w = r.begin; w + 2 < r.end; ++w) {
                if (w[0] == JitCompiler::tier_counter_site_word() &&
                    w[1] == 0xD63F03C0u /* BLR X30 */) {
                    data.push_back(w[2]);
                }
            }
        }
        return data;
    };
    StoreSession session("all");
    ASSERT_TRUE(m_memory->write_bytes(kX64Block, kCode, sizeof kCode));
    register_image(kImageBase, kImageEnd, 0x64);
    const bool unpacked = GetParam();
    if (unpacked) m_memory->images().note_modified(kX64Block, sizeof kCode);
    CpuState expected = fresh_cpu();
    {
        Interpreter interp(expected, *m_memory);
        for (usize i = 0; i < 2; ++i) ASSERT_EQ(interp.step(), ExecResult::Continue);
    }
    const BasicBlock block = build_block64_at(kX64Block, kCode, sizeof kCode);
    const auto run = [&](CompiledBlock& cb) {
        CpuState cpu = fresh_cpu();
        EXPECT_EQ(test::execute_like_dispatcher(*m_jit, cb, cpu), JitExecResult::Continue);
        EXPECT_EQ(cpu.gpr.get64(static_cast<u8>(RegIndex::RAX)),
                  expected.gpr.get64(static_cast<u8>(RegIndex::RAX)));
        EXPECT_EQ(cpu.rip, expected.rip);
    };

    // Process 1: tier 0, stored unbound.
    ASSERT_TRUE(session.open());
    m_jit = std::make_unique<JitCompiler>(*m_memory);
    BasicBlock b1 = block;
    CompiledBlock* cb = m_jit->compile(b1);
    ASSERT_NE(cb, nullptr);
    EXPECT_TRUE(m_jit->last_compile_was_tier0());
    const std::vector<u32> p1 = tier_data(*cb);
    ASSERT_EQ(p1.size(), 1u);
    EXPECT_NE(p1[0], 0u);
    // Unpacked code's counted tier 0 is compiled again in every process.
    EXPECT_EQ(tstats::count(Event::Produced), unpacked ? 0u : 1u);
    EXPECT_EQ(tstats::count(Event::SkipTier0), unpacked ? 1u : 0u);
    run(*cb);

    // Process 2: the tier-0 record, if there is one, is adopted with a fresh
    // slot ...
    session.new_process();
    JitCompiler::reset_ir_tier_for_test();
    ASSERT_TRUE(session.open());
    m_jit = std::make_unique<JitCompiler>(*m_memory);
    BasicBlock b2 = block;
    cb = m_jit->compile(b2);
    ASSERT_NE(cb, nullptr);
    EXPECT_TRUE(m_jit->last_compile_was_tier0());
    EXPECT_EQ(outcome_count(TranslationOutcome::StoreVerified), unpacked ? 0u : 1u);
    EXPECT_EQ(tstats::count(Event::VerifyMismatch), 0u);
    const std::vector<u32> p2 = tier_data(*cb);
    ASSERT_EQ(p2.size(), 1u);
    EXPECT_NE(p2[0], 0u);
    EXPECT_NE(p2[0], p1[0]) << "the adoption shares the producer's slot";
    CompiledBlock tier0 = *cb;
    // ... tiers up, and its tier-1 compile is stored as its own record.
    const auto s0 = JitCompiler::ir_tier_stats();
    for (u32 k = 0; k < kThreshold; ++k) {
        run(tier0);
        m_jit->service_cold_residency();
    }
    EXPECT_EQ(JitCompiler::ir_tier_stats().promotions - s0.promotions, 1u);
    BasicBlock b3 = block;
    cb = m_jit->compile(b3);
    ASSERT_NE(cb, nullptr);
    EXPECT_FALSE(m_jit->last_compile_was_tier0());
    EXPECT_TRUE(m_jit->ir_emit_active());
    EXPECT_TRUE(tier_data(*cb).empty());
    EXPECT_EQ(tstats::count(Event::Produced), 1u) << "the tier-1 record";
    run(*cb);

    // Process 3: the tier-1 record is the first translation.
    session.new_process();
    JitCompiler::reset_ir_tier_for_test();
    ASSERT_TRUE(session.open());
    m_jit = std::make_unique<JitCompiler>(*m_memory);
    const auto s1 = JitCompiler::ir_tier_stats();
    BasicBlock b4 = block;
    cb = m_jit->compile(b4);
    ASSERT_NE(cb, nullptr);
    EXPECT_FALSE(m_jit->last_compile_was_tier0());
    EXPECT_EQ(JitCompiler::ir_tier_stats().store_tier1 - s1.store_tier1, 1u);
    EXPECT_EQ(outcome_count(TranslationOutcome::StoreVerified), 1u);
    EXPECT_EQ(tstats::count(Event::VerifyMismatch), 0u);
    EXPECT_TRUE(tier_data(*cb).empty());
    run(*cb);
}

TEST_F(TranslationStoreTest, ShadowVerificationComparesEveryAdoption) {
    StoreSession session("all");
    place_image(kDivCode, sizeof kDivCode);
    ASSERT_TRUE(session.open());
    EXPECT_EQ(compile_and_run32(kDivCode, sizeof kDivCode), kDivExpectedAx);
    session.new_process();
    ASSERT_TRUE(session.open());
    EXPECT_EQ(compile_and_run32(kDivCode, sizeof kDivCode), kDivExpectedAx);
    EXPECT_EQ(outcome_count(TranslationOutcome::StoreVerified), 1u);
    EXPECT_EQ(tstats::count(Event::VerifyMatch), 1u);
    EXPECT_EQ(tstats::count(Event::VerifyMismatch), 0u);
    EXPECT_FALSE(std::filesystem::exists(session.store_dir() + "/poison"));
}

TEST_F(TranslationStoreTest, CorruptRecordIsRejectedAndCompiledFresh) {
    StoreSession session;
    place_image(kDivCode, sizeof kDivCode);
    ASSERT_TRUE(session.open());
    EXPECT_EQ(compile_and_run32(kDivCode, sizeof kDivCode), kDivExpectedAx);
    const std::string dir = session.store_dir();
    session.new_process();
    const auto segs = segment_files(dir);
    ASSERT_EQ(segs.size(), 1u);
    {
        // Flip one byte inside the record payload (the last 8-byte group).
        const int fd = ::open(segs[0].c_str(), O_RDWR);
        ASSERT_GE(fd, 0);
        struct stat sb{};
        ASSERT_EQ(::fstat(fd, &sb), 0);
        u8 b = 0;
        ASSERT_EQ(::pread(fd, &b, 1, sb.st_size - 12), 1);
        b ^= 0x40;
        ASSERT_EQ(::pwrite(fd, &b, 1, sb.st_size - 12), 1);
        ::close(fd);
    }
    ASSERT_TRUE(session.open());
    EXPECT_EQ(compile_and_run32(kDivCode, sizeof kDivCode), kDivExpectedAx);
    EXPECT_EQ(tstats::count(Event::RejectMac), 1u);
    EXPECT_EQ(outcome_count(TranslationOutcome::StoreHit), 0u);
    EXPECT_EQ(outcome_count(TranslationOutcome::Fresh), 1u);
}

TEST_F(TranslationStoreTest, TornTailIsIgnored) {
    StoreSession session;
    place_image(kDivCode, sizeof kDivCode);
    ASSERT_TRUE(session.open());
    EXPECT_EQ(compile_and_run32(kDivCode, sizeof kDivCode), kDivExpectedAx);
    const std::string dir = session.store_dir();
    session.new_process();
    const auto segs = segment_files(dir);
    ASSERT_EQ(segs.size(), 1u);
    struct stat sb{};
    ASSERT_EQ(::stat(segs[0].c_str(), &sb), 0);
    ASSERT_EQ(::truncate(segs[0].c_str(), sb.st_size - 20), 0);
    ASSERT_TRUE(session.open());
    EXPECT_EQ(compile_and_run32(kDivCode, sizeof kDivCode), kDivExpectedAx);
    EXPECT_EQ(outcome_count(TranslationOutcome::StoreHit), 0u);
    EXPECT_EQ(tstats::count(Event::MissNoRecord), 1u);
}

std::string sidecar_of(const std::string& seg) { return seg.substr(0, seg.size() - 4) + ".tsi"; }

TEST_F(TranslationStoreTest, SidecarIndexesEveryRecordAndServesTheNextProcess) {
    StoreSession session;
    place_image(kDivCode, sizeof kDivCode);
    ASSERT_TRUE(session.open());
    EXPECT_EQ(compile_and_run32(kDivCode, sizeof kDivCode), kDivExpectedAx);
    const std::string dir = session.store_dir();
    session.new_process();
    const auto segs = segment_files(dir);
    ASSERT_EQ(segs.size(), 1u);
    struct stat sb{};
    ASSERT_EQ(::stat(sidecar_of(segs[0]).c_str(), &sb), 0) << "no sidecar beside the segment";
    EXPECT_EQ(sb.st_size, 16 + 32) << "header + one 32-byte entry";
    EXPECT_EQ(sb.st_mode & 0777, 0600u);
    ASSERT_TRUE(session.open());
    EXPECT_EQ(TranslationStore::indexed_records_for_test(), 1u);
    EXPECT_EQ(compile_and_run32(kDivCode, sizeof kDivCode), kDivExpectedAx);
    EXPECT_EQ(outcome_count(TranslationOutcome::StoreHit), 1u);
}

TEST_F(TranslationStoreTest, GarbageSidecarFallsBackToTheScan) {
    StoreSession session;
    place_image(kDivCode, sizeof kDivCode);
    ASSERT_TRUE(session.open());
    EXPECT_EQ(compile_and_run32(kDivCode, sizeof kDivCode), kDivExpectedAx);
    const std::string dir = session.store_dir();
    session.new_process();
    const auto segs = segment_files(dir);
    ASSERT_EQ(segs.size(), 1u);
    // Keep the header, replace the entry with one at a wrong offset.
    const int fd = ::open(sidecar_of(segs[0]).c_str(), O_WRONLY);
    ASSERT_GE(fd, 0);
    const unsigned char junk[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 0, 0, 0, 0x70, 0, 0, 0};
    ASSERT_EQ(::pwrite(fd, junk, sizeof junk, 16), 16);
    ::close(fd);
    ASSERT_TRUE(session.open());
    EXPECT_EQ(TranslationStore::indexed_records_for_test(), 1u) << "the scan found it";
    EXPECT_EQ(compile_and_run32(kDivCode, sizeof kDivCode), kDivExpectedAx);
    EXPECT_EQ(outcome_count(TranslationOutcome::StoreHit), 1u);
}

// Every process of a guest maps one index.tsx instead of building its own
// tables over the whole store.
class SharedIndexTest : public TranslationStoreTest {
protected:
    void SetUp() override {
        TranslationStoreTest::SetUp();
        TranslationStore::set_shared_index_min_for_test(1);
    }
    void TearDown() override {
        TranslationStore::set_shared_index_min_for_test(0);
        TranslationStoreTest::TearDown();
    }
    /// Compile a whole decode in a fresh compiler: only such a block's shape is
    /// indexed by address.
    void compile_whole(BasicBlock block) {
        block.decode_complete = true;
        m_jit = std::make_unique<JitCompiler>(*m_memory);
        ASSERT_NE(m_jit->compile(block), nullptr);
    }
    /// A store holding kDivCode, closed. Returns its directory.
    std::string stored_div(StoreSession& session) {
        place_image(kDivCode, sizeof kDivCode);
        EXPECT_TRUE(session.open());
        compile_whole(build_block(kDivCode, sizeof kDivCode));
        const std::string dir = session.store_dir();
        session.new_process();
        return dir;
    }
    static std::string bytes_of(const std::string& path) {
        std::ifstream in(path, std::ios::binary);
        return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    }
};

TEST_F(SharedIndexTest, OneProcessWritesItAndTheNextMapsIt) {
    StoreSession session;
    const std::string dir = stored_div(session);
    const std::string path = dir + "/index.tsx";
    EXPECT_FALSE(std::filesystem::exists(path)) << "nothing was stored when it started";
    ASSERT_TRUE(session.open());
    const std::string first = bytes_of(path);
    ASSERT_FALSE(first.empty());
    struct stat sb{};
    ASSERT_EQ(::stat(path.c_str(), &sb), 0);
    EXPECT_EQ(sb.st_mode & 0777, 0600u);
    EXPECT_EQ(TranslationStore::indexed_records_for_test(), 1u);
    compile_whole(build_block(kDivCode, sizeof kDivCode));
    EXPECT_EQ(outcome_count(TranslationOutcome::StoreHit), 1u);

    session.new_process();
    ASSERT_TRUE(session.open());
    EXPECT_EQ(bytes_of(path), first) << "it covers the store: not written again";
    EXPECT_EQ(TranslationStore::indexed_records_for_test(), 1u);
    TranslationStore::StoredShape shapes[4];
    EXPECT_EQ(TranslationStore::shapes_at(kImageBase, false, shapes, 4), 1u);
    std::vector<u64> addresses;
    EXPECT_EQ(TranslationStore::addresses_in(kImageBase, kImageEnd, false, addresses), 1u);
    compile_whole(build_block(kDivCode, sizeof kDivCode));
    EXPECT_EQ(outcome_count(TranslationOutcome::StoreHit), 1u);
}

TEST_F(SharedIndexTest, RecordsNewerThanItAreIndexedPrivately) {
    StoreSession session;
    const std::string dir = stored_div(session);
    ASSERT_TRUE(session.open());  // writes index.tsx over the first record
    static constexpr u8 kOther[] = {0xB8, 0x07, 0x00, 0x00, 0x00, 0xC3};  // MOV EAX,7; RET
    BasicBlock other = build_block64_at(kImageBase + 0x400, kOther, sizeof kOther);
    compile_whole(other);
    session.new_process();
    TranslationStore::set_shared_index_min_for_test(64);
    const std::string before = bytes_of(dir + "/index.tsx");
    ASSERT_TRUE(session.open());
    EXPECT_EQ(bytes_of(dir + "/index.tsx"), before);
    EXPECT_EQ(TranslationStore::indexed_records_for_test(), 2u);
    std::vector<u64> addresses;
    EXPECT_EQ(TranslationStore::addresses_in(kImageBase, kImageEnd, false, addresses), 1u);
    EXPECT_EQ(TranslationStore::addresses_in(kImageBase, kImageEnd, true, addresses), 1u);
    compile_whole(build_block(kDivCode, sizeof kDivCode));
    compile_whole(other);
    EXPECT_EQ(outcome_count(TranslationOutcome::StoreHit), 2u);
}

TEST_F(SharedIndexTest, ASegmentThatIsGoneCostsMissesOnly) {
    StoreSession session;
    const std::string dir = stored_div(session);
    ASSERT_TRUE(session.open());
    session.new_process();
    for (const std::string& seg : segment_files(dir)) ASSERT_EQ(::unlink(seg.c_str()), 0);
    TranslationStore::set_shared_index_min_for_test(64);
    ASSERT_TRUE(session.open());
    EXPECT_EQ(TranslationStore::indexed_records_for_test(), 0u);
    compile_whole(build_block(kDivCode, sizeof kDivCode));
    EXPECT_EQ(outcome_count(TranslationOutcome::StoreHit), 0u);
}

TEST_F(SharedIndexTest, ADamagedFileCostsMissesOnly) {
    StoreSession session;
    const std::string dir = stored_div(session);
    ASSERT_TRUE(session.open());
    session.new_process();
    const std::string path = dir + "/index.tsx";
    const std::string good = bytes_of(path);
    TranslationStore::set_shared_index_min_for_test(64);
    const auto segments = segment_files(dir);
    // Every table word nonzero: no probe finds an empty slot to stop at.
    for (const char fill : {'\x5A', '\xFF', '\x01'}) {
        std::string bad = good;
        std::fill(bad.begin() + 64 + 16, bad.end(), fill);
        std::ofstream(path, std::ios::binary | std::ios::trunc) << bad;
        ASSERT_TRUE(session.open());
        compile_whole(build_block(kDivCode, sizeof kDivCode));
        EXPECT_EQ(outcome_count(TranslationOutcome::StoreHit), 0u);
        session.new_process();
        // The block stored again just now would be indexed privately.
        for (const std::string& seg : segment_files(dir)) {
            if (std::find(segments.begin(), segments.end(), seg) == segments.end()) {
                ASSERT_EQ(::unlink(seg.c_str()), 0);
            }
        }
    }
    // Cut short: not used, and the segment is indexed as if it were absent.
    std::ofstream(path, std::ios::binary | std::ios::trunc) << good.substr(0, good.size() - 8);
    ASSERT_TRUE(session.open());
    compile_whole(build_block(kDivCode, sizeof kDivCode));
    EXPECT_EQ(outcome_count(TranslationOutcome::StoreHit), 1u);
}

TEST(TranslationStoreIndex, FindsEveryRecordAndEveryShape) {
    std::vector<tstore::IndexRecord> records;
    u64 x = 1;
    for (u32 i = 0; i < 50000; ++i) {
        x = x * 6364136223846793005ull + 1442695040888963407ull;
        records.push_back({x, 0x140000000ull + i / 2 * 16, (i + 8) * 8, i % 4094, 16 + (i & 1), 1u << 31});
    }
    const tstore::IndexTables tables(records);
    const tstore::IndexView view = tables.view();
    EXPECT_LE(view.slots.size_bytes() + view.shapes.size_bytes(), records.size() * 64);
    for (const tstore::IndexRecord& r : records) {
        ASSERT_TRUE(view.for_tag(r.tag, [&](u32 segment, u32 offset) {
            return segment == r.segment && offset == r.offset;
        }));
        ASSERT_TRUE(view.for_shapes_at(r.start_addr, [&](const tstore::IndexShape& s) {
            return s.guest_size == r.guest_size && s.shape == r.shape;
        }));
    }
    usize probes = 0;
    EXPECT_FALSE(view.for_tag(x ^ 0x5555, [&](u32, u32) { ++probes; return false; }));
    EXPECT_LE(probes, 1u);
    EXPECT_FALSE(tstore::IndexTables{}.view().for_tag(1, [](u32, u32) { return true; }));
}

TEST_F(TranslationStoreTest, SidecarEntryOverACorruptRecordNeverHits) {
    StoreSession session;
    place_image(kDivCode, sizeof kDivCode);
    ASSERT_TRUE(session.open());
    EXPECT_EQ(compile_and_run32(kDivCode, sizeof kDivCode), kDivExpectedAx);
    const std::string dir = session.store_dir();
    session.new_process();
    const auto segs = segment_files(dir);
    ASSERT_EQ(segs.size(), 1u);
    // The sidecar still names the record; its header no longer checks out.
    const int fd = ::open(segs[0].c_str(), O_WRONLY);
    ASSERT_GE(fd, 0);
    const unsigned char bad[4] = {0xde, 0xad, 0xbe, 0xef};
    ASSERT_EQ(::pwrite(fd, bad, sizeof bad, 64), 4);  // first record's magic
    ::close(fd);
    ASSERT_TRUE(session.open());
    EXPECT_EQ(compile_and_run32(kDivCode, sizeof kDivCode), kDivExpectedAx);
    EXPECT_EQ(outcome_count(TranslationOutcome::StoreHit), 0u);
    EXPECT_EQ(outcome_count(TranslationOutcome::Fresh), 1u);
}

TEST_F(TranslationStoreTest, ChangedImageBytesMiss) {
    StoreSession session;
    place_image(kDivCode, sizeof kDivCode);
    ASSERT_TRUE(session.open());
    EXPECT_EQ(compile_and_run32(kDivCode, sizeof kDivCode), kDivExpectedAx);
    session.new_process();
    ASSERT_TRUE(session.open());
    EXPECT_EQ(compile_and_run32(kDivCode101, sizeof kDivCode101), kDiv101ExpectedAx);
    EXPECT_EQ(outcome_count(TranslationOutcome::StoreHit), 0u);
    EXPECT_EQ(outcome_count(TranslationOutcome::Fresh), 1u);
}

TEST_F(TranslationStoreTest, DifferentImageIdentityMisses) {
    StoreSession session;
    place_image(kDivCode, sizeof kDivCode, 0x1111);
    ASSERT_TRUE(session.open());
    EXPECT_EQ(compile_and_run32(kDivCode, sizeof kDivCode), kDivExpectedAx);
    session.new_process();
    m_memory->images().unregister_overlapping(kImageBase, kImageEnd - kImageBase);
    register_image(kImageBase, kImageEnd, 0x2222);
    ASSERT_TRUE(session.open());
    EXPECT_EQ(compile_and_run32(kDivCode, sizeof kDivCode), kDivExpectedAx);
    EXPECT_EQ(outcome_count(TranslationOutcome::StoreHit), 0u);
}

TEST_F(TranslationStoreTest, DifferentImageBaseMisses) {
    StoreSession session;
    place_image(kDivCode, sizeof kDivCode);
    ASSERT_TRUE(session.open());
    EXPECT_EQ(compile_and_run32(kDivCode, sizeof kDivCode), kDivExpectedAx);
    session.new_process();
    // The same image identity and bytes mapped at another base: the record
    // names a different image base, so nothing is rebased or adopted.
    m_memory->images().unregister_overlapping(kImageBase, kImageEnd - kImageBase);
    ASSERT_TRUE(m_memory->map_region(0x20000, 0x10000, MemoryProtection::ReadWrite));
    ASSERT_TRUE(m_memory->write_bytes(0x20000, kDivCode, sizeof kDivCode));
    register_image(0x20000, 0x30000, 0x1234);
    ASSERT_TRUE(session.open());
    BasicBlock block = build_block(kDivCode, sizeof kDivCode);
    block.start_addr = 0x20000;
    m_jit = std::make_unique<JitCompiler>(*m_memory);
    ASSERT_NE(m_jit->compile(block), nullptr);
    EXPECT_EQ(outcome_count(TranslationOutcome::StoreHit), 0u);
    EXPECT_EQ(outcome_count(TranslationOutcome::Fresh), 1u);
}

TEST_F(TranslationStoreTest, ProtectionChangeAfterLoadLeavesThePagesOwnRecordsBehind) {
    StoreSession session;
    place_image(kDivCode, sizeof kDivCode);
    ASSERT_TRUE(session.open());
    EXPECT_EQ(compile_and_run32(kDivCode, sizeof kDivCode), kDivExpectedAx);
    session.new_process();
    // A guest VirtualProtect on the page (as an unpacker does before
    // rewriting it) makes the page dirty for the rest of the image's life.
    ASSERT_TRUE(m_memory->protect_region(kImageBase, 0x1000, MemoryProtection::ReadWrite));
    ASSERT_TRUE(session.open());
    EXPECT_EQ(compile_and_run32(kDivCode, sizeof kDivCode), kDivExpectedAx);
    EXPECT_EQ(outcome_count(TranslationOutcome::StoreHit), 0u);
    EXPECT_EQ(outcome_count(TranslationOutcome::Fresh), 1u);
    // It is code of a page the program can write from here on, and has a
    // record as such.
    EXPECT_EQ(tstats::count(Event::ProducedUnpacked), 1u);
    session.new_process();
    ASSERT_TRUE(session.open());
    EXPECT_EQ(compile_and_run32(kDivCode, sizeof kDivCode), kDivExpectedAx);
    EXPECT_EQ(tstats::count(Event::HitUnpacked), 1u);
}

// Code a program unpacked into its image is stored without a byte of it: the
// record names it by digest. Other bytes at the address do not match.
TEST_F(TranslationStoreTest, UnpackedCodeIsStoredByDigestOnly) {
    // Long enough that its bytes cannot turn up in a segment by chance.
    std::vector<u8> code;
    for (const u8 b : {0x11, 0x22, 0x33, 0x44, 0x55}) {
        code.insert(code.end(), {0x05, b, static_cast<u8>(b + 1), 0x5A, 0x01});  // add eax, imm32
    }
    code.insert(code.end(), std::begin(kDivCode), std::end(kDivCode));
    for (const bool unpacked : {false, true}) {
        SCOPED_TRACE(unpacked ? "unpacked" : "clean");
        StoreSession session;
        const auto process = [&](const std::vector<u8>& bytes, u16 ax) {
            session.new_process();
            place_image(bytes.data(), bytes.size());
            if (unpacked) m_memory->images().note_modified(kImageBase, bytes.size());
            ASSERT_TRUE(session.open());
            EXPECT_EQ(compile_and_run32(bytes.data(), bytes.size()), ax);
        };
        process(code, kDivExpectedAx);
        EXPECT_EQ(tstats::count(Event::Produced), 1u);
        EXPECT_EQ(tstats::count(Event::ProducedUnpacked), unpacked ? 1u : 0u);
        const std::string dir = session.store_dir();
        TranslationStore::flush();
        const std::vector<std::string> segments = segment_files(dir);
        ASSERT_EQ(segments.size(), 1u);
        std::ifstream in(segments[0], std::ios::binary);
        const std::vector<u8> file{std::istreambuf_iterator<char>(in), {}};
        const auto holds = [&](const auto& bytes, usize n) {
            return std::search(file.begin(), file.end(), bytes.begin(), bytes.begin() + n) !=
                   file.end();
        };
        EXPECT_EQ(holds(code, code.size()), !unpacked);
        EXPECT_EQ(holds(code, 8), !unpacked);
        EXPECT_EQ(holds(guest_code_digest(code.data(), code.size()), 32), unpacked);

        process(code, kDivExpectedAx);
        EXPECT_EQ(outcome_count(TranslationOutcome::StoreHit), 1u);
        EXPECT_EQ(tstats::count(Event::HitUnpacked), unpacked ? 1u : 0u);
        std::vector<u8> other = code;
        other[code.size() - sizeof kDivCode + 1] = 0x65;  // mov eax, 101
        process(other, kDiv101ExpectedAx);
        EXPECT_EQ(outcome_count(TranslationOutcome::StoreHit), 0u);
        EXPECT_EQ(outcome_count(TranslationOutcome::Fresh), 1u);
    }
}

// A clean page's record and an unpacked one's are different translations:
// neither is found for the other's page.
TEST_F(TranslationStoreTest, CleanAndUnpackedRecordsStayApart) {
    for (const bool first : {false, true}) {
        SCOPED_TRACE(first ? "unpacked first" : "clean first");
        StoreSession session;
        for (const bool unpacked : {first, !first}) {
            session.new_process();
            place_image(kDivCode, sizeof kDivCode);
            if (unpacked) m_memory->images().note_modified(kImageBase, sizeof kDivCode);
            ASSERT_TRUE(session.open());
            EXPECT_EQ(compile_and_run32(kDivCode, sizeof kDivCode), kDivExpectedAx);
            EXPECT_EQ(outcome_count(TranslationOutcome::StoreHit), 0u);
            EXPECT_EQ(tstats::count(Event::Produced), 1u);
        }
    }
}

// Nothing vouches for a page that can be written: when the program replaced
// the bytes after the decode, the translation is of code that is gone, and
// neither a record nor a verdict on one comes of it.
TEST_F(TranslationStoreTest, CodeRewrittenAfterItsDecodeIsNotStored) {
    StoreSession session{"all"};
    place_image(kDivCode, sizeof kDivCode);
    m_memory->images().note_modified(kImageBase, sizeof kDivCode);
    ASSERT_TRUE(session.open());
    const BasicBlock decoded = build_block(kDivCode, sizeof kDivCode);
    ASSERT_TRUE(m_memory->write_bytes(kImageBase, kDivCode101, sizeof kDivCode101));
    m_jit = std::make_unique<JitCompiler>(*m_memory);
    {
        BasicBlock block = decoded;
        ASSERT_NE(m_jit->compile(block), nullptr);
    }
    EXPECT_EQ(tstats::count(Event::Produced), 0u);
    EXPECT_EQ(tstats::count(Event::SkipRewritten), 1u);

    // The same with a record of the new bytes in the store, and every
    // adoption verified.
    session.new_process();
    ASSERT_TRUE(session.open());
    EXPECT_EQ(compile_and_run32(kDivCode101, sizeof kDivCode101), kDiv101ExpectedAx);
    EXPECT_EQ(tstats::count(Event::ProducedUnpacked), 1u);
    session.new_process();
    ASSERT_TRUE(session.open());
    m_jit = std::make_unique<JitCompiler>(*m_memory);
    {
        BasicBlock block = decoded;
        ASSERT_NE(m_jit->compile(block), nullptr);
    }
    EXPECT_EQ(tstats::count(Event::VerifyMismatch), 0u);
    session.new_process();
    ASSERT_TRUE(session.open());
    EXPECT_EQ(compile_and_run32(kDivCode101, sizeof kDivCode101), kDiv101ExpectedAx);
    EXPECT_EQ(tstats::count(Event::VerifyMatch), 1u);
}

TEST(TranslationStoreFormat, BytesDecodeToTheirOwnBlockOnly) {
    const auto block_of = [](const std::vector<u8>& code, bool is_64bit) {
        return vitreo::cli::decode_basic_block_snapshot(code, 0x3000, is_64bit);
    };
    const auto same = [](const std::vector<u8>& code, const BasicBlock& block) {
        return store_bytes_decode_to(code.data(), code.size(), block);
    };
    // mov rax, [rbx+rcx*4+0x10]; add eax, 5; lock xadd [rdx], ecx;
    // vpaddd ymm1, ymm2, ymm3; movabs rax, imm64; ret
    const std::vector<u8> code = {0x48, 0x8B, 0x44, 0x8B, 0x10, 0x83, 0xC0, 0x05, 0xF0,
                                  0x0F, 0xC1, 0x0A, 0xC5, 0xED, 0xFE, 0xCB, 0x48, 0xB8,
                                  1,    2,    3,    4,    5,    6,    7,    8,    0xC3};
    const BasicBlock block = block_of(code, true);
    ASSERT_EQ(block.byte_length, code.size());
    ASSERT_EQ(block.instruction_count, 6u);
    EXPECT_TRUE(same(code, block));
    for (usize i = 0; i < code.size(); ++i) {
        // Every byte of these forms means something, so every flip shows.
        std::vector<u8> other = code;
        other[i] ^= 1;
        EXPECT_FALSE(same(other, block)) << "byte " << i;
    }
    EXPECT_FALSE(store_bytes_decode_to(code.data(), code.size() - 1, block));
    BasicBlock released = block;
    released.instructions = {};
    EXPECT_FALSE(same(code, released));

    // A forward JMP the trace runs through is a NOP over the bytes it skips.
    const std::vector<u8> jump = {0x90, 0xEB, 0x03, 0xCC, 0xCC, 0xCC, 0x40, 0xC3};
    const BasicBlock traced = block_of({0x90, 0xEB, 0x03, 0xCC, 0xCC, 0xCC, 0xFF, 0xC0, 0xC3}, true);
    ASSERT_EQ(traced.instruction_count, 4u);
    ASSERT_EQ(traced.instructions[1].opcode, Opcode::NOP);
    EXPECT_TRUE(same({0x90, 0xEB, 0x03, 0xCC, 0xCC, 0xCC, 0xFF, 0xC0, 0xC3}, traced));
    EXPECT_FALSE(same({0x90, 0xEB, 0x02, 0xCC, 0xCC, 0xCC, 0xFF, 0xC0, 0xC3}, traced));
    EXPECT_FALSE(same({0x90, 0xEB, 0x03, 0xCC, 0xCC, 0xCC, 0xFF, 0xC1, 0xC3}, traced));
    EXPECT_FALSE(same({0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0xFF, 0xC0, 0xC3}, traced));
    EXPECT_FALSE(same(jump, traced));
}

TEST_F(TranslationStoreTest, OnlyTheFirstTranslationInAProcessUsesTheStore) {
    StoreSession session;
    place_image(kDivCode, sizeof kDivCode);
    ASSERT_TRUE(session.open());
    EXPECT_EQ(compile_and_run32(kDivCode, sizeof kDivCode), kDivExpectedAx);
    session.new_process();
    ASSERT_TRUE(session.open());
    EXPECT_EQ(compile_and_run32(kDivCode, sizeof kDivCode), kDivExpectedAx);
    EXPECT_EQ(outcome_count(TranslationOutcome::StoreHit), 1u);
    // A re-translation in the same process (after a retirement or a memo
    // flush) compiles fresh.
    JitCompileMemo::clear_compile_memo();
    EXPECT_EQ(compile_and_run32(kDivCode, sizeof kDivCode), kDivExpectedAx);
    EXPECT_EQ(tstats::count(Event::SkipSeen), 1u);
    EXPECT_EQ(outcome_count(TranslationOutcome::Fresh), 1u);
}

TEST_F(TranslationStoreTest, CodeOutsideImagesIsNeverStored) {
    StoreSession session;
    ASSERT_TRUE(session.open());
    EXPECT_EQ(compile_and_run32(kDivCode, sizeof kDivCode), kDivExpectedAx);
    EXPECT_EQ(tstats::count(Event::SkipNotImage), 1u);
    EXPECT_EQ(tstats::count(Event::Produced), 0u);
}

// A pre-decoded delegate bakes &instructions[i], a heap pointer of this
// process: never stored.
TEST_F(TranslationStoreTest, DelegateBlocksAreNeverStored) {
    StoreSession session;
    const u8 cpuid[] = {0x0F, 0xA2};
    place_image(cpuid, sizeof cpuid);
    ASSERT_TRUE(session.open());
    BasicBlock block = build_block(cpuid, sizeof cpuid);
    ASSERT_NE(m_jit->compile(block), nullptr);
    EXPECT_EQ(tstats::count(Event::Produced), 0u);
    EXPECT_GE(tstats::count(Event::SkipDelegate) + tstats::count(Event::SkipUnrelocatable), 1u);
}

TEST_F(TranslationStoreTest, PoisonStopsAdoptionAndProduction) {
    StoreSession session;
    place_image(kDivCode, sizeof kDivCode);
    ASSERT_TRUE(session.open());
    EXPECT_EQ(compile_and_run32(kDivCode, sizeof kDivCode), kDivExpectedAx);
    TranslationStore::note_verification(StoredKey{}, false);
    const std::string dir = session.store_dir();
    EXPECT_TRUE(std::filesystem::exists(dir + "/poison"));
    session.new_process();
    ASSERT_TRUE(session.open());
    EXPECT_FALSE(TranslationStore::producing());
    EXPECT_EQ(compile_and_run32(kDivCode, sizeof kDivCode), kDivExpectedAx);
    EXPECT_EQ(outcome_count(TranslationOutcome::StoreHit), 0u);
}

TEST_F(TranslationStoreTest, StoreFilesAreOwnerOnly) {
    StoreSession session;
    place_image(kDivCode, sizeof kDivCode);
    ASSERT_TRUE(session.open());
    EXPECT_EQ(compile_and_run32(kDivCode, sizeof kDivCode), kDivExpectedAx);
    const std::string dir = session.store_dir();
    TranslationStore::flush();
    struct stat sb{};
    ASSERT_EQ(::stat(session.root().c_str(), &sb), 0);
    EXPECT_EQ(sb.st_mode & 0777, 0700u);
    ASSERT_EQ(::stat(dir.c_str(), &sb), 0);
    EXPECT_EQ(sb.st_mode & 0777, 0700u);
    ASSERT_EQ(::stat((session.root() + "/key").c_str(), &sb), 0);
    EXPECT_EQ(sb.st_mode & 0777, 0600u);
    for (const std::string& seg : segment_files(dir)) {
        ASSERT_EQ(::stat(seg.c_str(), &sb), 0);
        EXPECT_EQ(sb.st_mode & 0777, 0600u);
    }
}

TEST_F(TranslationStoreTest, EvictionKeepsTheStoreUnderItsCap) {
    StoreSession session;
    ASSERT_TRUE(session.open());
    const std::string dir = session.store_dir();
    session.new_process();
    // Three dead 1 MB segments (garbage content; eviction is by size and
    // age, and the index refuses them by MAC).
    const std::string blob(1u << 20, 'x');
    for (int i = 0; i < 3; ++i) {
        const std::string path = dir + "/seg-" + std::to_string(1000 + i) + "-1-0000000" +
                                 std::to_string(i) + ".tss";
        const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
        ASSERT_GE(fd, 0);
        ASSERT_EQ(::write(fd, blob.data(), blob.size()), static_cast<ssize_t>(blob.size()));
        ::close(fd);
        struct timeval tv[2] = {{1000 + i, 0}, {1000 + i, 0}};
        ::utimes(path.c_str(), tv);
    }
    ::setenv("VITREO_TRANSLATION_STORE_MAX_MB", "2", 1);
    ASSERT_TRUE(session.open());
    ::unsetenv("VITREO_TRANSLATION_STORE_MAX_MB");
    u64 total = 0;
    const auto segs = segment_files(dir);
    for (const std::string& seg : segs) {
        struct stat sb{};
        ASSERT_EQ(::stat(seg.c_str(), &sb), 0);
        total += static_cast<u64>(sb.st_size);
    }
    EXPECT_LE(total, (2u << 20) / 4 * 3);
    // The oldest went first.
    EXPECT_FALSE(std::filesystem::exists(dir + "/seg-1000-1-00000000.tss"));
}

TEST_F(TranslationStoreTest, ProcessIdentityEnvDoesNotSplitTheStore) {
    // Every process of a multi-process guest carries its own id, foreground
    // grant and (for sandboxed children) token variables. None reaches the
    // emitter, so all of them must land in one store directory.
    StoreSession session;
    ASSERT_TRUE(session.open());
    const std::string base_dir = session.store_dir();
    const char* const kIdentity[][2] = {
        {"VITREO_GUEST_PROCESS_ID", "4242"},
        {"VITREO_FOREGROUND_GRANT", "1"},
        {"VITREO_CHILD_PROCESS_RESTRICTED", "1"},
        {"VITREO_TOKEN_RESTRICTED", "1"},
        {"VITREO_TOKEN_INTEGRITY_RID", "4096"},
    };
    for (const auto& kv : kIdentity) {
        session.new_process();
        ::setenv(kv[0], kv[1], 1);
        const bool opened = session.open();
        const std::string dir = session.store_dir();
        ::unsetenv(kv[0]);
        ASSERT_TRUE(opened) << kv[0];
        EXPECT_EQ(dir, base_dir) << kv[0] << " split the store";
    }
    // A knob that is not process identity still gets its own store.
    session.new_process();
    ::setenv("VITREO_TSTORE_TEST_KNOB", "1", 1);
    const bool opened = session.open();
    const std::string knob_dir = session.store_dir();
    ::unsetenv("VITREO_TSTORE_TEST_KNOB");
    ASSERT_TRUE(opened);
    EXPECT_NE(knob_dir, base_dir);
}

namespace {
/// Whether @p name is a registered switch row in this test binary.
bool switch_registered(const char* name) {
    struct Probe {
        const char* name;
        bool found;
    } probe{name, false};
    vitreo::switches::for_each(
        [](const vitreo::switches::Switch& sw, const char*, void* user) {
            auto* p = static_cast<Probe*>(user);
            if (sw.info().name != nullptr && std::strcmp(sw.info().name, p->name) == 0) {
                p->found = true;
            }
        },
        &probe);
    return probe.found;
}
}  // namespace

TEST_F(TranslationStoreTest, TheComparisonCycleKeepsTheStore) {
    StoreSession session;
    ASSERT_TRUE(session.open());
    const std::string base_dir = session.store_dir();
    session.new_process();
    ::setenv("VITREO_AB_CYCLE_S", "10", 1);
    ::setenv("VITREO_AB_CYCLE_ONLY", "vertex-waits", 1);
    const bool opened = session.open();
    const std::string dir = session.store_dir();
    ::unsetenv("VITREO_AB_CYCLE_S");
    ::unsetenv("VITREO_AB_CYCLE_ONLY");
    ASSERT_TRUE(opened);
    EXPECT_EQ(dir, base_dir);
}

TEST_F(TranslationStoreTest, RegisteredNonEmitterEnvDoesNotSplitTheStore) {
    // VITREO_RESULT_FILE is a per-launch path (the app sets it to the run's log
    // directory). Keyed, it gave every app launch its own, cold store. It is a
    // registered NoEmitter row that no JIT source reads, so it must not key.
    if (!switch_registered("VITREO_RESULT_FILE")) {
        GTEST_SKIP() << "VITREO_RESULT_FILE's table is not linked into this binary";
    }
    StoreSession session;
    ASSERT_TRUE(session.open());
    const std::string base_dir = session.store_dir();
    for (const char* value : {"/tmp/vitreo-a/result-code.txt", "/tmp/vitreo-b/result-code.txt"}) {
        SCOPED_TRACE(value);
        session.new_process();
        ::setenv("VITREO_RESULT_FILE", value, 1);
        const bool opened = session.open();
        const std::string dir = session.store_dir();
        ::unsetenv("VITREO_RESULT_FILE");
        ASSERT_TRUE(opened);
        EXPECT_EQ(dir, base_dir);
    }
    // A NoEmitter row the JIT reads stays keyed: the column alone is not
    // trusted.
    ASSERT_TRUE(switch_registered("VITREO_JIT_INVAL_STATS"));
    {
        session.new_process();
        ::setenv("VITREO_JIT_INVAL_STATS", "1", 1);
        const bool opened = session.open();
        const std::string dir = session.store_dir();
        ::unsetenv("VITREO_JIT_INVAL_STATS");
        ASSERT_TRUE(opened);
        EXPECT_NE(dir, base_dir);
    }
    // VITREO_TRANSLATION_STORE_ENV_REGISTRY=0 restores the old key.
    {
        session.new_process();
        ::setenv("VITREO_TRANSLATION_STORE_ENV_REGISTRY", "0", 1);
        ::setenv("VITREO_RESULT_FILE", "/tmp/vitreo-c/result-code.txt", 1);
        const bool opened = session.open();
        const std::string dir = session.store_dir();
        ::unsetenv("VITREO_RESULT_FILE");
        ::unsetenv("VITREO_TRANSLATION_STORE_ENV_REGISTRY");
        ASSERT_TRUE(opened);
        EXPECT_NE(dir, base_dir);
    }
}

TEST_F(TranslationStoreTest, RuntimeDiagnosticEnvReusesX86AndX64Translations) {
    StoreSession session;
    ASSERT_TRUE(m_memory->write_bytes(kX64Block, kDivCode, sizeof kDivCode));
    place_image(kDivCode, sizeof kDivCode);
    ASSERT_TRUE(session.open());
    const std::string base_dir = session.store_dir();
    EXPECT_EQ(compile_and_run32(kDivCode, sizeof kDivCode), kDivExpectedAx);
    EXPECT_EQ(compile_and_run64(kDivCode, sizeof kDivCode), kDivExpectedAx);
    ASSERT_EQ(tstats::count(Event::Produced), 2u);

    const char* const diagnostics[] = {
        "VITREO_INPUT_LATENCY",
        "VITREO_INPUT_LATENCY_ALL",
        "VITREO_INPUT_LATENCY_TRACE",
        "VITREO_WAKE_LATENCY",
        "VITREO_LOG_PRESENT_VIEW",
        "VITREO_WINHTTP_DIAG",
        "VITREO_IOCP_DIAG",
        "VITREO_IOCP_DIAG_POSTS",
        "VITREO_IOCP_DIAG_PID",
        "VITREO_IOCP_DIAG_OBJECT",
        "VITREO_IOCP_DIAG_OV",
        "VITREO_IOCP_DIAG_DUMP_PING_CALLBACK",
    };
    for (const char* name : diagnostics) {
        const char* prior = std::getenv(name);
        const bool had_prior = prior != nullptr;
        const std::string saved = had_prior ? prior : "";
        for (const char* value : {"1", "2"}) {
            SCOPED_TRACE(std::string(name) + '=' + value);
            session.new_process();
            ::setenv(name, value, 1);
            const bool opened = session.open();
            const std::string dir = session.store_dir();
            if (opened) {
                EXPECT_EQ(compile_and_run32(kDivCode, sizeof kDivCode), kDivExpectedAx);
                EXPECT_EQ(compile_and_run64(kDivCode, sizeof kDivCode), kDivExpectedAx);
                EXPECT_EQ(outcome_count(TranslationOutcome::StoreHit), 2u);
                EXPECT_EQ(outcome_count(TranslationOutcome::Fresh), 0u);
            }
            if (had_prior) ::setenv(name, saved.c_str(), 1);
            else ::unsetenv(name);
            ASSERT_TRUE(opened);
            EXPECT_EQ(dir, base_dir);
        }
    }

    for (const char* name : {"VITREO_JIT_INCHAIN_THUNKS",
                             "VITREO_PERF_WINDOW",
                             "VITREO_IOCP_DIAG_UNKNOWN_KNOB"}) {
        SCOPED_TRACE(name);
        session.new_process();
        const char* prior = std::getenv(name);
        const bool had_prior = prior != nullptr;
        const std::string saved = had_prior ? prior : "";
        ::setenv(name, saved == "1" ? "0" : "1", 1);
        const bool opened = session.open();
        const std::string dir = session.store_dir();
        if (opened) {
            // A switch that may reach the emitter never adopts the other
            // setting's translation: it compiles fresh.
            EXPECT_EQ(compile_and_run32(kDivCode, sizeof kDivCode), kDivExpectedAx);
            EXPECT_EQ(compile_and_run64(kDivCode, sizeof kDivCode), kDivExpectedAx);
            EXPECT_EQ(outcome_count(TranslationOutcome::StoreHit), 0u);
        }
        if (had_prior) ::setenv(name, saved.c_str(), 1);
        else ::unsetenv(name);
        ASSERT_TRUE(opened);
        EXPECT_NE(dir, base_dir);
    }
}

namespace {
struct IdentityOut {
    bool ok{false};
    std::string identity;
    std::string switch_refs;
    std::string env_refs;
};

/// Runs cmake/JitSourceIdentity.cmake (the generator the build uses for the
/// store key) on @p list and returns the header's three values.
IdentityOut run_identity_script(const std::filesystem::path& dir, const std::string& list,
                                const std::string& extra) {
    IdentityOut out;
    const auto header = dir / "identity.hpp";
    std::filesystem::remove(header);
    const std::string cmd = std::string("'") + VITREO_TEST_CMAKE_COMMAND + "' -DLIST='" + list +
                            "' -DROOT='" + dir.string() + "' '-DEXTRA=" + extra + "' -DOUT='" +
                            header.string() + "' -DSTAMP='" + (dir / "stamp").string() +
                            "' -P '" + VITREO_TEST_JIT_IDENTITY_SCRIPT + "' >/dev/null 2>&1";
    if (std::system(cmd.c_str()) != 0) return out;
    std::ifstream in(header);
    std::string line;
    const auto value = [](const std::string& l, const char* macro, std::string& dst) {
        const std::string prefix = std::string("#define ") + macro + " \"";
        if (l.rfind(prefix, 0) == 0 && l.size() > prefix.size()) {
            dst = l.substr(prefix.size(), l.size() - prefix.size() - 1);
        }
    };
    while (std::getline(in, line)) {
        value(line, "VITREO_JIT_SOURCE_IDENTITY", out.identity);
        value(line, "VITREO_JIT_SWITCH_REFS", out.switch_refs);
        value(line, "VITREO_JIT_ENV_REFS", out.env_refs);
    }
    out.ok = !out.identity.empty();
    return out;
}

void write_file(const std::filesystem::path& path, const std::string& text) {
    std::ofstream(path, std::ios::trunc) << text;
}
}  // namespace

// The hard rule behind every warm-store fix: translations made by one emitter
// are never served by another. The store directory is keyed on
// VITREO_JIT_SOURCE_IDENTITY; this runs its generator on scratch sources and
// proves that a switch Default changed in a .def table, an emitter source edit
// and a compiler-flag change each give a new key, while an unchanged tree gives
// the same one. It also checks the real list feeds the JIT and its tables in.
TEST(JitSourceIdentity, EveryCodegenInputChangesTheStoreKey) {
    {
        std::ifstream in(VITREO_TEST_JIT_IDENTITY_SOURCES);
        ASSERT_TRUE(in.good()) << VITREO_TEST_JIT_IDENTITY_SOURCES;
        std::stringstream text;
        text << in.rdbuf();
        const std::string list = text.str();
        for (const char* must : {"/src/core/cpu/jit/core_jit_switches.def\n",
                                 "/src/core/cpu/core_cpu_switches.def\n",
                                 "/src/core/cpu/jit/translation_store.cpp\n",
                                 "/src/runtime/execution/block_decoder.cpp\n"}) {
            EXPECT_NE(list.find(must), std::string::npos) << must << " is not hashed";
        }
    }

    const auto dir = std::filesystem::temp_directory_path() /
                     ("vitreo-jit-identity-" + std::to_string(::getpid()));
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    struct Cleanup {
        std::filesystem::path p;
        ~Cleanup() { std::filesystem::remove_all(p); }
    } cleanup{dir};
    const auto emit = dir / "emit.cpp";
    const auto table = dir / "knobs.def";
    const std::string emit_text =
        "int pick() { return switches::core_jit::fast_path.enabled() ? 1 : 2; }\n"
        "const char* raw() { return std::getenv(\"VITREO_RAW_EMITTER_KNOB\"); }\n";
    const std::string table_text =
        "VITREO_SWITCH(fast_path, \"VITREO_TEST_FAST_PATH\", Bool, Bool, \"0\",\n"
        "              Not0Exact, On, FirstUse, NoMarker, User, NoEmitter, \"\")\n";
    write_file(emit, emit_text);
    write_file(table, table_text);
    const std::string list = (dir / "sources.txt").string();
    write_file(list, emit.string() + "\n" + table.string() + "\n");

    const IdentityOut base = run_identity_script(dir, list, "clang 17 -O2");
    ASSERT_TRUE(base.ok) << "generator failed: " << VITREO_TEST_CMAKE_COMMAND;
    EXPECT_NE(base.switch_refs.find("\\nfast_path\\n"), std::string::npos) << base.switch_refs;
    EXPECT_NE(base.env_refs.find("\\nVITREO_RAW_EMITTER_KNOB\\n"), std::string::npos)
        << base.env_refs;
    // Names only declared in a table are not reads.
    EXPECT_EQ(base.env_refs.find("VITREO_TEST_FAST_PATH"), std::string::npos) << base.env_refs;

    // Unchanged tree: same key (a rebuild keeps the store warm).
    EXPECT_EQ(run_identity_script(dir, list, "clang 17 -O2").identity, base.identity);

    // A switch Default flipped in its table: new key.
    std::string flipped = table_text;
    flipped.replace(flipped.find("\"0\""), 3, "\"1\"");
    write_file(table, flipped);
    EXPECT_NE(run_identity_script(dir, list, "clang 17 -O2").identity, base.identity);
    write_file(table, table_text);
    EXPECT_EQ(run_identity_script(dir, list, "clang 17 -O2").identity, base.identity);

    // An emitter source edit: new key.
    write_file(emit, emit_text + "int extra() { return 3; }\n");
    EXPECT_NE(run_identity_script(dir, list, "clang 17 -O2").identity, base.identity);
    write_file(emit, emit_text);

    // Compiler or flags: new key.
    EXPECT_NE(run_identity_script(dir, list, "clang 17 -O3").identity, base.identity);
}

TEST_F(TranslationStoreTest, GcKeepsSameBuildSiblingsAndEvictsOldBuilds) {
    StoreSession session;
    ASSERT_TRUE(session.open());
    const std::string own = session.store_dir();
    const std::string build = [&] {
        std::ifstream in(own + "/build");
        std::string tag;
        std::getline(in, tag);
        return tag;
    }();
    ASSERT_EQ(build.size(), 32u) << "the store records the build it belongs to";
    session.new_process();
    const auto make_dir = [&](const std::string& name, const std::string& tag, time_t age) {
        const std::string path = session.root() + "/" + name;
        std::filesystem::create_directories(path);
        std::ofstream(path + "/build") << tag;
        struct timeval tv[2] = {{age, 0}, {age, 0}};
        ::utimes(path.c_str(), tv);
        return path;
    };
    // Two dead siblings of this build (other knob sets), three dead stores
    // of other builds: the siblings stay, only the newest old build stays.
    const std::string sib_a = make_dir(std::string(32, 'a'), build, 3000);
    const std::string sib_b = make_dir(std::string(32, 'b'), build, 1000);
    const std::string old_new = make_dir(std::string(32, 'c'), std::string(32, '0'), 2000);
    const std::string old_mid = make_dir(std::string(32, 'd'), std::string(32, '1'), 1500);
    const std::string old_untagged = make_dir(std::string(32, 'e'), "", 500);
    ASSERT_TRUE(session.open());
    EXPECT_TRUE(std::filesystem::exists(sib_a));
    EXPECT_TRUE(std::filesystem::exists(sib_b));
    EXPECT_TRUE(std::filesystem::exists(old_new));
    EXPECT_FALSE(std::filesystem::exists(old_mid));
    EXPECT_FALSE(std::filesystem::exists(old_untagged));
    EXPECT_TRUE(std::filesystem::exists(own));
}

TEST_F(TranslationStoreTest, GcKeepsAllStoresTogetherUnderTheSizeLimit) {
    StoreSession session;
    ASSERT_TRUE(session.open());
    const std::string own = session.store_dir();
    std::string build;
    {
        std::ifstream in(own + "/build");
        std::getline(in, build);
    }
    session.new_process();
    const auto make_dir = [&](char name, time_t age) {
        const std::string path = session.root() + "/" + std::string(32, name);
        std::filesystem::create_directories(path);
        std::ofstream(path + "/build") << build;
        std::ofstream(path + "/seg-1-1-00000000.tss") << std::string(1536u << 10, 'x');
        struct timeval tv[2] = {{age, 0}, {age, 0}};
        ::utimes(path.c_str(), tv);
        return path;
    };
    // 1.5 MB each, all of this build; a 2 MB cap lets the root hold 4 MB.
    const std::string oldest = make_dir('a', 1000);
    const std::string middle = make_dir('b', 2000);
    const std::string newest = make_dir('c', 3000);
    ::setenv("VITREO_TRANSLATION_STORE_MAX_MB", "2", 1);
    ASSERT_TRUE(session.open());
    ::unsetenv("VITREO_TRANSLATION_STORE_MAX_MB");
    EXPECT_TRUE(std::filesystem::exists(newest));
    EXPECT_TRUE(std::filesystem::exists(middle));
    EXPECT_FALSE(std::filesystem::exists(oldest));
    EXPECT_TRUE(std::filesystem::exists(own));

    // Short of space: every dead store goes.
    session.new_process();
    TranslationStore::set_free_bytes_for_test(1ull << 30);
    ASSERT_TRUE(session.open());
    EXPECT_FALSE(std::filesystem::exists(newest));
    EXPECT_FALSE(std::filesystem::exists(middle));
    EXPECT_TRUE(std::filesystem::exists(own));
}

// ---- across real processes (a fresh host ASLR slide each) -------------------

namespace {

int run_child(const char* role, const std::string& dir, const char* verify,
              const char* test = "TranslationStoreTest.ChildRole",
              const std::vector<std::string>& extra_env = {}) {
    char self[4096];
    u32 size = sizeof self;
    if (_NSGetExecutablePath(self, &size) != 0) return -1;
    std::vector<std::string> env_storage;
    for (char** e = *_NSGetEnviron(); *e != nullptr; ++e) {
        const std::string_view v(*e);
        if (v.starts_with("TSTORE_TEST_CHILD_") ||
            v.starts_with("VITREO_TRANSLATION_STORE") ||
            // The child runs one named test: under the parent's shard it
            // would select nothing and still exit 0.
            v.starts_with("GTEST_TOTAL_SHARDS") || v.starts_with("GTEST_SHARD_")) {
            continue;
        }
        env_storage.emplace_back(*e);
    }
    env_storage.push_back(std::string("TSTORE_TEST_CHILD_ROLE=") + role);
    env_storage.push_back("TSTORE_TEST_CHILD_DIR=" + dir);
    if (verify != nullptr) {
        env_storage.push_back(std::string("TSTORE_TEST_CHILD_VERIFY=") + verify);
    }
    for (const std::string& kv : extra_env) env_storage.push_back(kv);
    std::vector<char*> envp;
    for (std::string& s : env_storage) envp.push_back(s.data());
    envp.push_back(nullptr);
    std::string filter = std::string("--gtest_filter=") + test;
    char* argv[] = {self, filter.data(), nullptr};
    pid_t pid = 0;
    if (posix_spawn(&pid, self, nullptr, nullptr, argv, envp.data()) != 0) return -1;
    int status = 0;
    if (::waitpid(pid, &status, 0) != pid) return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

/// A child opens the store as the runtime does (TSTORE_TEST_CHILD_NOWAIT:
/// activation only, no test wait for the index or compaction).
bool child_open(StoreSession& session) {
    if (std::getenv("TSTORE_TEST_CHILD_NOWAIT") != nullptr) return TranslationStore::active();
    return session.open();
}

/// TSTORE_TEST_CHILD_RECORDS=n: the index holds exactly n records.
void child_check_records() {
    if (const char* n = std::getenv("TSTORE_TEST_CHILD_RECORDS")) {
        TranslationStore::wait_index_for_test();
        EXPECT_EQ(TranslationStore::indexed_records_for_test(), std::strtoull(n, nullptr, 10));
    }
}

usize count_segments(const std::string& root) {
    usize n = 0;
    std::error_code ec;
    for (const auto& d : std::filesystem::directory_iterator(root, ec)) {
        if (d.is_directory()) n += segment_files(d.path().string()).size();
    }
    return n;
}

}  // namespace

// Runs only when spawned by CrossProcessColdWarmEquivalence.
TEST_F(TranslationStoreTest, ChildRole) {
    const char* role = std::getenv("TSTORE_TEST_CHILD_ROLE");
    const char* dir = std::getenv("TSTORE_TEST_CHILD_DIR");
    if (role == nullptr || dir == nullptr) GTEST_SKIP() << "spawned by the cross-process test";
    StoreSession session(std::getenv("TSTORE_TEST_CHILD_VERIFY"), dir);
    place_image(kDivCode, sizeof kDivCode);
    ASSERT_TRUE(m_memory->write_bytes(kX64Block, kDivCode, sizeof kDivCode));
    if (std::getenv("TSTORE_TEST_CHILD_UNPACKED") != nullptr) {
        m_memory->images().note_modified(kImageBase, kImageEnd - kImageBase);
        // Unpacked code is stored once it is finished: compile that at once.
        JitCompiler::set_ir_tier_threshold_for_test(1);
        JitCompiler::reset_ir_tier_for_test();
    }
    ASSERT_TRUE(child_open(session));
    u64 lo = 0, hi = 0;
    TranslationStore::host_image_range(lo, hi);
    std::fprintf(stderr, "[ts-child] role=%s host_image=0x%llx\n", role,
                 static_cast<unsigned long long>(lo));
    EXPECT_EQ(compile_and_run32(kDivCode, sizeof kDivCode), kDivExpectedAx);
    EXPECT_EQ(compile_and_run64(kDivCode, sizeof kDivCode), kDivExpectedAx);
    const std::string_view r(role);
    if (r == "produce") {
        EXPECT_EQ(tstats::count(Event::Produced), 2u);
        EXPECT_GE(tstats::count(Event::ProducedRelocs), 2u);
    } else if (r == "verify") {
        EXPECT_EQ(outcome_count(TranslationOutcome::StoreVerified), 2u);
        EXPECT_EQ(tstats::count(Event::VerifyMatch), 2u);
        EXPECT_EQ(tstats::count(Event::VerifyMismatch), 0u);
    } else {
        EXPECT_EQ(outcome_count(TranslationOutcome::StoreHit), 2u);
        EXPECT_EQ(outcome_count(TranslationOutcome::Fresh), 0u);
        EXPECT_EQ(tstats::count(Event::Produced), 0u);
    }
    child_check_records();
    TranslationStore::flush();
}

TEST(TranslationStoreCrossProcess, ColdWarmEquivalence) {
    constexpr const char* kChild = "TranslationStoreTest.ChildRole";
    for (const bool unpacked : {false, true}) {
        SCOPED_TRACE(unpacked ? "unpacked" : "clean");
        char tmpl[] = "/tmp/vitreo-tstore-xproc-XXXXXX";
        const char* made = ::mkdtemp(tmpl);
        ASSERT_NE(made, nullptr);
        const std::string dir = made;
        std::vector<std::string> env;
        if (unpacked) env.push_back("TSTORE_TEST_CHILD_UNPACKED=1");
        EXPECT_EQ(run_child("produce", dir, nullptr, kChild, env), 0);
        EXPECT_EQ(run_child("verify", dir, "all", kChild, env), 0);
        EXPECT_EQ(run_child("adopt", dir, nullptr, kChild, env), 0);
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
}

// Runs only when spawned by TranslationStoreCrossProcess.AdoptionPublishesProcessStubs.
TEST_F(TranslationStoreTest, StubChildRole) {
    const char* role = std::getenv("TSTORE_TEST_CHILD_ROLE");
    const char* dir = std::getenv("TSTORE_TEST_CHILD_DIR");
    if (role == nullptr || dir == nullptr) GTEST_SKIP() << "spawned by the cross-process test";
    StoreSession session(nullptr, dir);
    ASSERT_TRUE(m_memory->write_bytes(kImageBase, kAdcCode, sizeof kAdcCode));
    ASSERT_TRUE(m_memory->write_bytes(kX64Block, kAdcCode, sizeof kAdcCode));
    register_image(kImageBase, kImageEnd, 0xADC);
    ASSERT_TRUE(child_open(session));
    EXPECT_EQ(compile_and_run_adc(false), kAdcExpectedEax);
    EXPECT_EQ(compile_and_run_adc(true), kAdcExpectedEax);
    if (std::string_view(role) == "produce") {
        EXPECT_EQ(tstats::count(Event::Produced), 2u);
    } else {
        EXPECT_EQ(outcome_count(TranslationOutcome::StoreHit), 2u);
        EXPECT_EQ(outcome_count(TranslationOutcome::Fresh), 0u);
        EXPECT_EQ(tstats::count(Event::Produced), 0u);
    }
    child_check_records();
    TranslationStore::flush();
}

// The process-wide stubs a block calls through JitContext are published by
// the emitter on first use. A process whose first translation of such a block
// is an adoption never ran the emitter: adoption must publish them, or the
// block's BLR X16 jumps to a null slot (SIGSEGV at PC 0).
TEST(TranslationStoreCrossProcess, AdoptionPublishesProcessStubs) {
    char tmpl[] = "/tmp/vitreo-tstore-stubs-XXXXXX";
    const char* made = ::mkdtemp(tmpl);
    ASSERT_NE(made, nullptr);
    const std::string dir = made;
    constexpr const char* kTest = "TranslationStoreTest.StubChildRole";
    EXPECT_EQ(run_child("produce", dir, nullptr, kTest), 0);
    EXPECT_EQ(run_child("adopt", dir, nullptr, kTest), 0);
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

class TranslationStoreCrossingTest : public vitreo::cpu::jit::test::JitLinear64HighTest {
protected:
    bool use_view() const override {
        const char* value = std::getenv("VITREO_JIT_VIEW");
        return value != nullptr && value[0] == '1';
    }
};

/// The view is on for the life of a test, and no refusal is remembered.
class TranslationStoreViewTest : public vitreo::cpu::jit::test::JitLinear64HighTest {
protected:
    bool use_view() const override { return true; }
    void SetUp() override {
        reset_direct_refusals_for_test();
        JitLinear64HighTest::SetUp();
    }
    void TearDown() override {
        JitLinear64HighTest::TearDown();
        reset_direct_refusals_for_test();
    }
};

// A process that went back to checked accesses (direct_access_given_up())
// emits other code for the same bytes. That code has a record of its own: it
// neither adopts a direct translation nor calls one wrong, which would end the
// store for every later process.
TEST_F(TranslationStoreViewTest, CheckedTranslationsHaveTheirOwnRecords) {
    StoreSession session("all");
    const std::vector<u8> code = {0x48, 0x89, 0x03};  // mov [rbx],rax
    ASSERT_TRUE(m_memory->write_bytes(kCode64, code.data(), code.size()));
    m_memory->images().register_image(
        GuestImageIdentity{kCode64, kCode64 + 0x4000, 0xD1, kCode64});
    const auto compile = [&] {
        m_jit = std::make_unique<JitCompiler>(*m_memory);
        m_jit->set_block_cache(m_cache.get());
        EXPECT_NE(m_jit->compile(build64(code)), nullptr);
    };
    for (int pass = 0; pass < 4; ++pass) {
        SCOPED_TRACE(pass);
        const bool given_up = (pass & 1) != 0;
        reset_direct_refusals_for_test(given_up);
        ASSERT_TRUE(session.open());
        compile();
        // The first of each form is new; the second meets its own record.
        const bool known = pass >= 2;
        EXPECT_EQ(outcome_count(TranslationOutcome::Fresh), known ? 0u : 1u);
        EXPECT_EQ(outcome_count(TranslationOutcome::StoreVerified), known ? 1u : 0u);
        EXPECT_FALSE(std::filesystem::exists(session.store_dir() + "/poison"));
        session.new_process();
    }
}

TEST_F(TranslationStoreCrossingTest, ChildRole) {
    // Pin the tier-up threshold out of reach: with VITREO_JIT_TIERUP_DRAIN
    // the entry that crosses it ends the chain at its next counted hop
    // (test_jit_ir_tier.cpp covers that); this test measures the hop cap.
    JitCompiler::set_ir_tier_threshold_for_test(
        static_cast<int>(JitCompiler::kMaxIrTierThreshold));
    struct TierRestore {
        ~TierRestore() { JitCompiler::set_ir_tier_threshold_for_test(-1); }
    } tier_restore;
    const char* role = std::getenv("TSTORE_TEST_CHILD_ROLE");
    const char* dir = std::getenv("TSTORE_TEST_CHILD_DIR");
    if (role == nullptr || dir == nullptr) GTEST_SKIP() << "spawned by the cross-process test";
    struct Restore {
        ~Restore() {
            JitCompiler::disable_jit_link();
            JitCompiler::set_inchain_thunks_codegen_for_test(-1);
            JitCompiler::set_shared_exit_stubs_for_test(-1);
        }
    } restore;
    JitCompiler::enable_jit_link();
    JitCompiler::set_inchain_thunks_codegen_for_test(1);
    JitCompiler::set_shared_exit_stubs_for_test(1);
    StoreSession session(nullptr, dir);
    const std::vector<u8> code = {
        0x48, 0x83, 0xD6, 0x00, // adc rsi,0
        0x48, 0x39, 0xD1,       // cmp rcx,rdx
        0xFF, 0xE0              // jmp rax
    };
    ASSERT_TRUE(m_memory->write_bytes(kCode64, code.data(), code.size()));
    m_memory->images().register_image(
        GuestImageIdentity{kCode64, kCode64 + 0x4000, 0xADC, kCode64});
    ASSERT_TRUE(child_open(session));
    constexpr GuestAddr thunk = 0x70000000u;
    struct alignas(8) SlotMap {
        u64 count{1};
        u8 eligible{1};
    } slots;
    m_jit->set_thunk_region(thunk, thunk + (1u << kInChainSlotShift));
    m_jit->set_inchain_slot_map(reinterpret_cast<const u8*>(&slots));
    auto* cached = m_cache->insert(build64(code));
    ASSERT_NE(cached, nullptr);
    auto* compiled = m_jit->compile(*cached);
    ASSERT_NE(compiled, nullptr);
    CompiledBlock entry = *compiled;
    m_jit->publish_compiled_block(*cached, *compiled);
    CpuState cpu = cpu64(kData64);
    cpu.gpr.r[0] = thunk;
    cpu.gpr.r[1] = 1;
    cpu.gpr.r[2] = 2;
    cpu.flags.set_cf(true);
    u32 calls = 0;
    const auto hook = [](CpuState& current, void* raw) {
        ++*static_cast<u32*>(raw);
        current.rip = kCode64;
        return InChainThunkResult::Returned;
    };
    JitCompiler::InChainScope crossing(m_jit.get(), hook, &calls);
    EXPECT_EQ(test::execute_like_dispatcher(*m_jit, entry, cpu),
              JitExecResult::Continue);
    // Intel SDM ADC: RSI adds the preceding CMP's carry once per crossing.
    // execute() seeds W22 with the initial dispatched block.
    EXPECT_EQ(cpu.jit_iters, 4096u);
    EXPECT_EQ(calls + 1, cpu.jit_iters);
    EXPECT_EQ(cpu.gpr.r[static_cast<u8>(RegIndex::RSI)], calls);
    if (std::string_view(role) == "produce") {
        EXPECT_EQ(tstats::count(Event::Produced), 1u);
    } else {
        EXPECT_EQ(outcome_count(TranslationOutcome::StoreHit), 1u);
        EXPECT_EQ(outcome_count(TranslationOutcome::Fresh), 0u);
    }
    TranslationStore::flush();
}

TEST(TranslationStoreCrossProcess, AdoptionPublishesApiCrossingsForBothMaps) {
    for (bool view : {false, true}) {
        SCOPED_TRACE(view);
        char tmpl[] = "/tmp/vitreo-tstore-crossing-XXXXXX";
        const char* made = ::mkdtemp(tmpl);
        ASSERT_NE(made, nullptr);
        const std::string dir = made;
        const std::vector<std::string> env = {
            view ? "VITREO_JIT_VIEW=1" : "VITREO_JIT_VIEW=0"};
        constexpr const char* test = "TranslationStoreCrossingTest.ChildRole";
        EXPECT_EQ(run_child("produce", dir, nullptr, test, env), 0);
        EXPECT_EQ(run_child("adopt", dir, nullptr, test, env), 0);
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
}

// A process's first compiles run before a cold index would be built; the
// activating compile waits for it (bounded), so the second run of a program
// adopts every block the first stored and writes nothing.
TEST(TranslationStoreCrossProcess, SecondRunAdoptsEverythingAndAddsNoSegment) {
    char tmpl[] = "/tmp/vitreo-tstore-second-XXXXXX";
    const char* made = ::mkdtemp(tmpl);
    ASSERT_NE(made, nullptr);
    const std::string dir = made;
    const std::vector<std::string> nowait = {"TSTORE_TEST_CHILD_NOWAIT=1"};
    EXPECT_EQ(run_child("produce", dir, nullptr, "TranslationStoreTest.ChildRole", nowait), 0);
    EXPECT_EQ(count_segments(dir), 1u);
    // adopt: StoreHit == 2 of the 2 produced, Fresh == 0, Produced == 0.
    std::vector<std::string> adopt = nowait;
    adopt.push_back("TSTORE_TEST_CHILD_RECORDS=2");
    for (int run = 0; run < 3; ++run) {
        EXPECT_EQ(run_child("adopt", dir, nullptr, "TranslationStoreTest.ChildRole", adopt), 0);
        EXPECT_EQ(count_segments(dir), 1u) << "adopting run " << run << " wrote a segment";
    }
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

// Duplicate records (two processes that stored the same blocks) and many
// small dead segments are merged into one segment holding one copy each,
// relocated from each producer's host slide; later processes adopt from it.
TEST(TranslationStoreCrossProcess, CompactionMergesSegmentsAndDropsDuplicates) {
    char tmpl[] = "/tmp/vitreo-tstore-compact-XXXXXX";
    const char* made = ::mkdtemp(tmpl);
    ASSERT_NE(made, nullptr);
    const std::string dir = made;
    constexpr const char* kDiv = "TranslationStoreTest.ChildRole";
    constexpr const char* kAdc = "TranslationStoreTest.StubChildRole";
    // Unpacked records hold a digest where the others hold their bytes.
    const std::string unpacked = "TSTORE_TEST_CHILD_UNPACKED=1";
    EXPECT_EQ(run_child("produce", dir, nullptr, kDiv), 0);
    EXPECT_EQ(run_child("produce", dir, nullptr, kDiv, {unpacked}), 0);
    EXPECT_EQ(run_child("produce", dir, nullptr, kAdc), 0);
    ASSERT_EQ(count_segments(dir), 3u);
    // Second copies, as concurrent producers of the same blocks would leave.
    std::error_code ec;
    for (const auto& d : std::filesystem::directory_iterator(dir, ec)) {
        if (!d.is_directory()) continue;
        int i = 0;
        for (const std::string& seg : segment_files(d.path().string())) {
            const std::string copy =
                d.path().string() + "/seg-1-1-0000000" + std::to_string(i++) + ".tss";
            std::filesystem::copy_file(seg, copy, ec);
            ASSERT_FALSE(ec) << ec.message();
            ::chmod(copy.c_str(), 0600);
        }
    }
    ASSERT_EQ(count_segments(dir), 6u);
    // This process compacts at activation (6 dead segments, more than the
    // default minimum) and adopts from the index it built before compacting.
    EXPECT_EQ(run_child("adopt", dir, nullptr, kDiv, {"TSTORE_TEST_CHILD_RECORDS=12"}), 0);
    EXPECT_EQ(count_segments(dir), 1u);
    // The merged segment: 6 records, relocated to the compactor's slide and
    // adopted by processes with their own.
    std::vector<std::string> six = {"TSTORE_TEST_CHILD_RECORDS=6",
                                    "TSTORE_TEST_CHILD_NOWAIT=1"};
    EXPECT_EQ(run_child("adopt", dir, nullptr, kDiv, six), 0);
    EXPECT_EQ(run_child("adopt", dir, nullptr, kAdc, six), 0);
    six.push_back(unpacked);
    EXPECT_EQ(run_child("adopt", dir, nullptr, kDiv, six), 0);
    EXPECT_EQ(count_segments(dir), 1u);
    std::filesystem::remove_all(dir, ec);
}

// A block compiled before the index was ready is stored only when the index,
// once ready, does not already hold it.
TEST_F(TranslationStoreTest, LateIndexMissIsNotWrittenTwice) {
    StoreSession session;
    place_image(kDivCode, sizeof kDivCode);
    ASSERT_TRUE(session.open());
    EXPECT_EQ(compile_and_run32(kDivCode, sizeof kDivCode), kDivExpectedAx);
    EXPECT_EQ(tstats::count(Event::Produced), 1u);
    const std::string dir = session.store_dir();
    session.new_process();
    ASSERT_EQ(segment_files(dir).size(), 1u);
    ::setenv("VITREO_TRANSLATION_STORE_INDEX_WAIT_MS", "0", 1);
    TranslationStore::set_index_delay_for_test(300);
    ASSERT_TRUE(TranslationStore::active());
    ::unsetenv("VITREO_TRANSLATION_STORE_INDEX_WAIT_MS");
    EXPECT_EQ(compile_and_run32(kDivCode, sizeof kDivCode), kDivExpectedAx);
    EXPECT_EQ(tstats::count(Event::MissIndexNotReady), 1u);
    TranslationStore::wait_index_for_test();
    TranslationStore::set_index_delay_for_test(0);
    TranslationStore::flush();
    EXPECT_EQ(tstats::count(Event::SkipDuplicate), 1u);
    EXPECT_EQ(segment_files(dir).size(), 1u);
}

// The activating compile waits for an index that is slower than the compile
// but inside the budget, and adopts.
TEST_F(TranslationStoreTest, FirstCompileWaitsForTheIndex) {
    StoreSession session;
    place_image(kDivCode, sizeof kDivCode);
    ASSERT_TRUE(session.open());
    EXPECT_EQ(compile_and_run32(kDivCode, sizeof kDivCode), kDivExpectedAx);
    session.new_process();
    TranslationStore::set_index_delay_for_test(30);
    ASSERT_TRUE(TranslationStore::active());
    TranslationStore::set_index_delay_for_test(0);
    EXPECT_EQ(compile_and_run32(kDivCode, sizeof kDivCode), kDivExpectedAx);
    EXPECT_EQ(tstats::count(Event::MissIndexNotReady), 0u);
    EXPECT_EQ(outcome_count(TranslationOutcome::StoreHit), 1u);
}

// ---- store-only adoption (JitCompiler::compile_stored) ----------------------
//
// A dispatcher cache miss asks the store before decoding: the sidecar index
// names the shape of each CompleteShape record at the address, and the
// ordinary adoption (key, guest bytes, MAC, relocation, finalize) runs on a
// block rebuilt from that shape. Expected guest state is always the
// interpreter's for the same bytes and inputs.

namespace {

struct IrTierThreshold {
    explicit IrTierThreshold(int threshold) {
        JitCompiler::set_ir_tier_threshold_for_test(threshold);
        JitCompiler::reset_ir_tier_for_test();
    }
    ~IrTierThreshold() {
        JitCompiler::reset_ir_tier_for_test();
        JitCompiler::set_ir_tier_threshold_for_test(-1);
    }
};

std::vector<u32> tier_counter_sites(const CompiledBlock& cb) {
    std::vector<u32> out;
    for (const WordRange& r : block_word_ranges(cb)) {
        for (const u32* w = r.begin; w + 2 < r.end; ++w) {
            if (w[0] == JitCompiler::tier_counter_site_word() && w[1] == 0xD63F03C0u) {
                out.push_back(w[2]);
            }
        }
    }
    return out;
}

// add rax, rbx ; xor rcx, rax ; sub rdx, rcx ; jmp +0x100
const std::vector<u8> kAluJmp = {0x48, 0x01, 0xD8, 0x48, 0x31, 0xC1, 0x48, 0x29,
                                 0xCA, 0xE9, 0x00, 0x01, 0x00, 0x00};

class StoreOnlyAdoptionTest : public vitreo::cpu::jit::test::JitLinear64Test {
protected:
    void place(GuestAddr at, const std::vector<u8>& code, u64 id = 0x5151) {
        ASSERT_TRUE(m_memory->write_bytes(at, code.data(), code.size()));
        m_memory->images().register_image(
            GuestImageIdentity{kCode64, kCode64 + kImageSize, id, kCode64});
        // As a program that unpacks itself leaves its pages.
        if (m_unpacked != 0) m_memory->images().note_modified(kCode64, m_unpacked);
    }
    usize m_unpacked{0};  ///< bytes from kCode64 the program wrote itself
    /// The production decode (sets decode_complete).
    BasicBlock decode(GuestAddr at) {
        return vitreo::cli::decode_basic_block(*m_memory, at, true);
    }
    CpuState seeded(GuestAddr at, u64 k) {
        CpuState cpu = cpu64(0);
        cpu.rip = at;
        cpu.gpr.set64(0, 0x0123456789ABCDEFull ^ (k * 0x9E3779B97F4A7C15ull));
        cpu.gpr.set64(1, 0xFEDCBA9876543210ull + k);
        cpu.gpr.set64(2, 0x8000000000000000ull >> (k & 63));
        cpu.gpr.set64(3, k * 0x10001ull);
        return cpu;
    }
    /// Execute @p cb from @p in and compare GPRs, RIP and RFLAGS with the
    /// interpreter stepping from the same state until RIP reaches @p stop.
    void run_and_compare(JitCompiler& jit, CompiledBlock& cb, const CpuState& in,
                         GuestAddr stop, const char* what) {
        CpuState ref = in;
        {
            Interpreter interp(ref, *m_memory);
            for (u32 n = 0; ref.rip != stop && n < 1000; ++n) {
                const ExecResult r = interp.step();
                ASSERT_TRUE(r == ExecResult::Continue || r == ExecResult::Branch) << what;
            }
        }
        CpuState got = in;
        ASSERT_EQ(vitreo::cpu::jit::test::execute_like_dispatcher(jit, cb, got),
                  JitExecResult::Continue)
            << what;
        ASSERT_FALSE(got.pending_raise.active) << what;
        for (u8 r = 0; r < 16; ++r) {
            EXPECT_EQ(got.gpr.get64(r), ref.gpr.get64(r)) << what << ": GPR " << unsigned(r);
        }
        EXPECT_EQ(got.rip, ref.rip) << what << ": RIP";
        got.materialize_lazy_flags();
        ref.materialize_lazy_flags();
        EXPECT_EQ(got.flags.rflags, ref.flags.rflags) << what << ": RFLAGS";
    }
    static constexpr usize kImageSize = 0x4000;
};

/// The parameter is what the program unpacked itself: nothing, the whole
/// image, or its first page only (a function beside it stays clean).
class StoreOnlyKindsTest : public StoreOnlyAdoptionTest,
                           public ::testing::WithParamInterface<usize> {
protected:
    void SetUp() override {
        StoreOnlyAdoptionTest::SetUp();
        m_unpacked = GetParam();
        // Unpacked code is stored once it is finished: compile that at once.
        if (m_unpacked != 0) m_finished.emplace(1);
    }
    void TearDown() override {
        m_finished.reset();
        StoreOnlyAdoptionTest::TearDown();
    }
    std::optional<IrTierThreshold> m_finished;
};
INSTANTIATE_TEST_SUITE_P(Pages, StoreOnlyKindsTest,
                         ::testing::Values(usize{0}, usize{0x4000}, usize{0x1000}),
                         [](const auto& info) {
                             return std::string(info.param == 0        ? "Clean"
                                                : info.param == 0x1000 ? "FirstPageUnpacked"
                                                                       : "Unpacked");
                         });

}  // namespace

// The record a decoded compile stored is found from the address alone, the
// block it yields has the decoded shape with no decoded array, it runs as the
// interpreter does, and the array rebuilds on demand.
TEST_P(StoreOnlyKindsTest, AdoptsWithoutADecodeAndMatchesTheDecodedAdoption) {
    const bool unpacked = GetParam() != 0;
    StoreSession session;
    place(kCode64, kAluJmp);
    const GuestAddr stop = kCode64 + kAluJmp.size() + 0x100;
    ASSERT_TRUE(session.open());
    const BasicBlock decoded = decode(kCode64);
    ASSERT_EQ(decoded.instruction_count, 4u);
    ASSERT_TRUE(decoded.decode_complete);
    ASSERT_TRUE(decoded.ends_with_branch);
    {
        BasicBlock b = decoded;
        ASSERT_NE(m_jit->compile(b), nullptr);
        EXPECT_EQ(tstats::count(Event::Produced), 1u);
    }

    session.new_process();
    ASSERT_TRUE(session.open());
    {
        JitCompiler jit(*m_memory);
        BlockCache cache;
        cache.bind_guest_memory(m_memory.get());
        jit.set_block_cache(&cache);
        BasicBlock out;
        CompiledBlock* cb = jit.compile_stored(kCode64, true, out);
        ASSERT_NE(cb, nullptr);
        EXPECT_EQ(tstats::count(Event::FastAdopt), 1u);
        EXPECT_EQ(tstats::count(Event::FastMiss), 0u);
        EXPECT_EQ(outcome_count(TranslationOutcome::StoreHit), 1u);
        EXPECT_EQ(outcome_count(TranslationOutcome::Fresh), 0u);
        EXPECT_EQ(out.start_addr, kCode64);
        EXPECT_EQ(out.byte_length, decoded.byte_length);
        EXPECT_EQ(out.instruction_count, decoded.instruction_count);
        EXPECT_EQ(out.ends_with_branch, decoded.ends_with_branch);
        EXPECT_TRUE(out.instructions.empty());
        EXPECT_TRUE(out.instructions_released);
        CompiledBlock adopted = *cb;
        BasicBlock* cached = cache.insert(std::move(out));
        jit.publish_adopted_block(*cached, *cb);
        jit.link_adopted_block(*cached);
        EXPECT_EQ(cached->compiled_code, adopted.code);
        for (u64 k = 0; k < 4; ++k) {
            run_and_compare(jit, adopted, seeded(kCode64, k), stop, "store-only adoption");
        }
        // The first translation rule: a second attempt is the decode's.
        BasicBlock again;
        EXPECT_EQ(jit.compile_stored(kCode64, true, again), nullptr);
        // Readers that need the array get it back, with the stored shape.
        ASSERT_TRUE(vitreo::cli::rematerialize_block_instructions(*m_memory, *cached));
        EXPECT_EQ(cached->instructions.size(), decoded.instruction_count);
        EXPECT_TRUE(cached->decode_complete);
        // The images are made from the file, where unpacked code is not.
        std::vector<u64> addresses;
        EXPECT_EQ(TranslationStore::addresses_in(kCode64, kCode64 + kImageSize, true, addresses),
                  unpacked ? 0u : 1u);
    }
    // The other state of the page: the shape is there, the record is not.
    session.new_process();
    m_unpacked = unpacked ? 0 : kAluJmp.size();
    place(kCode64, kAluJmp);
    ASSERT_TRUE(session.open());
    JitCompiler jit(*m_memory);
    BasicBlock none;
    EXPECT_EQ(jit.compile_stored(kCode64, true, none), nullptr);
    EXPECT_EQ(tstats::count(Event::FastMiss), 0u) << "tried a record of the other state";
}

// Every way the store-only attempt can fail leaves the block to the decoded
// compile: changed guest bytes (a clean image with other contents), a record
// whose MAC no longer verifies, and a hit sampled for shadow verification,
// which the decoded compile then verifies.
TEST_F(StoreOnlyAdoptionTest, FallsBackToTheDecodeOnEveryMiss) {
    const GuestAddr stop = kCode64 + kAluJmp.size() + 0x100;
    {
        StoreSession session;
        place(kCode64, kAluJmp);
        ASSERT_TRUE(session.open());
        BasicBlock b = decode(kCode64);
        ASSERT_NE(m_jit->compile(b), nullptr);
        const std::string dir = session.store_dir();

        // Changed bytes: sub rdx, rcx -> add rdx, rcx, image re-registered.
        session.new_process();
        std::vector<u8> changed = kAluJmp;
        changed[6 + 1] = 0x01;
        place(kCode64, changed);
        ASSERT_TRUE(session.open());
        {
            JitCompiler jit(*m_memory);
            BasicBlock out;
            EXPECT_EQ(jit.compile_stored(kCode64, true, out), nullptr);
            EXPECT_EQ(tstats::count(Event::FastMiss), 1u);
            EXPECT_EQ(outcome_count(TranslationOutcome::StoreHit), 0u);
            BasicBlock d = decode(kCode64);
            CompiledBlock* cb = jit.compile(d);
            ASSERT_NE(cb, nullptr);
            EXPECT_EQ(outcome_count(TranslationOutcome::Fresh), 1u);
            CompiledBlock fresh = *cb;
            run_and_compare(jit, fresh, seeded(kCode64, 3), stop, "changed bytes");
        }

        // Corrupt record: the original bytes again, one payload byte flipped.
        session.new_process();
        place(kCode64, kAluJmp);
        for (const std::string& seg : segment_files(dir)) {
            const int fd = ::open(seg.c_str(), O_RDWR);
            ASSERT_GE(fd, 0);
            struct stat sb{};
            ASSERT_EQ(::fstat(fd, &sb), 0);
            // Each segment holds one record (this one's, or the changed
            // bytes'); flip a byte inside it, past its 112-byte header and
            // 16 guest bytes.
            u8 byte = 0;
            ASSERT_EQ(::pread(fd, &byte, 1, 64 + 112 + 16 + 40), 1);
            byte ^= 0x20;
            ASSERT_EQ(::pwrite(fd, &byte, 1, 64 + 112 + 16 + 40), 1);
            ::close(fd);
        }
        ASSERT_TRUE(session.open());
        {
            JitCompiler jit(*m_memory);
            BasicBlock out;
            EXPECT_EQ(jit.compile_stored(kCode64, true, out), nullptr);
            EXPECT_GE(tstats::count(Event::RejectMac), 1u);
            EXPECT_EQ(tstats::count(Event::FastMiss), 1u);
            BasicBlock d = decode(kCode64);
            CompiledBlock* cb = jit.compile(d);
            ASSERT_NE(cb, nullptr);
            EXPECT_EQ(outcome_count(TranslationOutcome::StoreHit), 0u);
            CompiledBlock fresh = *cb;
            run_and_compare(jit, fresh, seeded(kCode64, 4), stop, "corrupt record");
        }
    }
    {
        // Shadow verification of every hit: the store-only attempt hands
        // the sample to the decoded compile, which compiles fresh and
        // compares.
        StoreSession session("all");
        place(kCode64, kAluJmp);
        ASSERT_TRUE(session.open());
        BasicBlock b = decode(kCode64);
        ASSERT_NE(m_jit->compile(b), nullptr);
        session.new_process();
        ASSERT_TRUE(session.open());
        JitCompiler jit(*m_memory);
        BasicBlock out;
        EXPECT_EQ(jit.compile_stored(kCode64, true, out), nullptr);
        EXPECT_EQ(tstats::count(Event::FastMiss), 1u);
        BasicBlock d = decode(kCode64);
        CompiledBlock* cb = jit.compile(d);
        ASSERT_NE(cb, nullptr);
        EXPECT_EQ(outcome_count(TranslationOutcome::StoreVerified), 1u);
        EXPECT_EQ(tstats::count(Event::VerifyMatch), 1u);
        EXPECT_EQ(tstats::count(Event::VerifyMismatch), 0u);
        CompiledBlock verified = *cb;
        run_and_compare(jit, verified, seeded(kCode64, 5), stop, "verified");
    }
}

// A block whose decode stopped at an instruction it could not decode has a
// shape that depends on bytes outside the record, so it is never adopted
// without a decode (the decoded lookup still serves it).
TEST_F(StoreOnlyAdoptionTest, AnIncompleteDecodeIsNeverServedWithoutADecode) {
    StoreSession session;
    // add rax, rbx as the last bytes of the mapping: the next instruction is
    // unreadable, so the decode stops there without a branch.
    const GuestAddr at = kCode64 + kImageSize - 3;
    place(at, {0x48, 0x01, 0xD8});
    ASSERT_TRUE(session.open());
    BasicBlock b = decode(at);
    ASSERT_EQ(b.instruction_count, 1u);
    ASSERT_FALSE(b.decode_complete);
    ASSERT_NE(m_jit->compile(b), nullptr);
    EXPECT_EQ(tstats::count(Event::Produced), 1u);
    session.new_process();
    ASSERT_TRUE(session.open());
    JitCompiler jit(*m_memory);
    BasicBlock out;
    EXPECT_EQ(jit.compile_stored(at, true, out), nullptr);
    EXPECT_EQ(tstats::count(Event::FastMiss), 0u) << "no shape is indexed for it";
    BasicBlock d = decode(at);
    ASSERT_NE(jit.compile(d), nullptr);
    EXPECT_EQ(outcome_count(TranslationOutcome::StoreHit), 1u);
}

// SMC: a store onto the code of a block adopted without a decode
// invalidates it like any other translation, and the next adoption of the
// address sees the new bytes (the store record no longer matches).
TEST_P(StoreOnlyKindsTest, SelfModifyingWriteInvalidatesAStoreOnlyAdoption) {
    StoreSession session;
    place(kCode64, kAluJmp);
    ASSERT_TRUE(session.open());
    {
        BasicBlock b = decode(kCode64);
        ASSERT_NE(m_jit->compile(b), nullptr);
    }
    session.new_process();
    ASSERT_TRUE(session.open());
    JitCompiler jit(*m_memory);
    BlockCache cache;
    cache.bind_guest_memory(m_memory.get());
    jit.set_block_cache(&cache);
    BasicBlock out;
    CompiledBlock* cb = jit.compile_stored(kCode64, true, out);
    ASSERT_NE(cb, nullptr);
    BasicBlock* cached = cache.insert(std::move(out));
    jit.publish_adopted_block(*cached, *cb);
    jit.link_adopted_block(*cached);
    ASSERT_EQ(cache.size(), 1u);

    // mov dword [rbx], eax from a separate compiled block, onto the code.
    constexpr GuestAddr kWriter = kCode64 + 0x800;
    const std::vector<u8> writer = {0x89, 0x03};
    ASSERT_TRUE(m_memory->write_bytes(kWriter, writer.data(), writer.size()));
    BasicBlock wb = decode(kWriter);
    CompiledBlock* wcb = jit.compile(wb);
    ASSERT_NE(wcb, nullptr);
    CompiledBlock wcopy = *wcb;
    CpuState cpu = cpu64(kCode64);
    cpu.rip = kWriter;
    cpu.gpr.rax = 0x90909090u;
    (void)vitreo::cpu::jit::test::execute_like_dispatcher(jit, wcopy, cpu);
    ASSERT_FALSE(cpu.pending_raise.active);
    EXPECT_EQ(m_memory->read_u32(kCode64).value_or(0), 0x90909090u);
    (void)jit.synchronize_executable_writes();
    EXPECT_EQ(cache.lookup(kCode64), nullptr) << "the adopted block survived a write onto it";
    BasicBlock again;
    EXPECT_EQ(jit.compile_stored(kCode64, true, again), nullptr)
        << "a store-only adoption ignored the new bytes";
}

// A fault inside a block adopted without a decode raises the access
// violation at the faulting instruction, with the instructions before it
// committed: the precise-RIP map came from the record.
TEST_P(StoreOnlyKindsTest, FaultInsideAStoreOnlyAdoptionReportsItsInstruction) {
    // mov eax, 7 ; mov rcx, [rbx] ; jmp +0x100
    const std::vector<u8> code = {0xB8, 0x07, 0x00, 0x00, 0x00, 0x48, 0x8B,
                                  0x0B, 0xE9, 0x00, 0x01, 0x00, 0x00};
    StoreSession session;
    place(kCode64, code);
    ASSERT_TRUE(session.open());
    const auto run = [&](JitCompiler& jit, CompiledBlock cb) {
        CpuState cpu = cpu64(kUnmapped64 + 0x40);
        cpu.gpr.rax = 0x1111;
        cpu.gpr.rcx = 0x2222;
        EXPECT_EQ(vitreo::cpu::jit::test::execute_like_dispatcher(jit, cb, cpu),
                  JitExecResult::Continue);
        EXPECT_TRUE(cpu.pending_raise.active);
        EXPECT_EQ(cpu.pending_raise.code, 0xC0000005u);
        EXPECT_EQ(cpu.pending_raise.args[0], 0u);
        EXPECT_EQ(cpu.pending_raise.args[1], kUnmapped64 + 0x40);
        EXPECT_EQ(cpu.gpr.get32(EAX), 7u) << "the instruction before the fault";
        EXPECT_EQ(cpu.gpr.rcx, 0x2222u) << "the faulting load wrote its destination";
        return cpu.rip;
    };
    GuestAddr fresh_rip = 0;
    {
        BasicBlock b = decode(kCode64);
        CompiledBlock* cb = m_jit->compile(b);
        ASSERT_NE(cb, nullptr);
        fresh_rip = run(*m_jit, *cb);
    }
    EXPECT_EQ(fresh_rip, kCode64 + 5);
    session.new_process();
    ASSERT_TRUE(session.open());
    JitCompiler jit(*m_memory);
    BasicBlock out;
    CompiledBlock* cb = jit.compile_stored(kCode64, true, out);
    ASSERT_NE(cb, nullptr);
    EXPECT_EQ(outcome_count(TranslationOutcome::StoreHit), 1u);
    EXPECT_EQ(run(jit, *cb), fresh_rip);
}

// IR tier-up of a stored tier-0 block whose IR declines: the uncounted tier 0
// the decline converges on is stored as the identity's final translation
// (TierDeclined), and the next process adopts it as the first translation,
// with no counter and no second IR attempt, through the decode and without
// one.
TEST_P(StoreOnlyKindsTest, TierDeclinedRecordIsStoredAndAdoptedFirst) {
    const char* ir_env = std::getenv("VITREO_JIT_IR");
    if (!(ir_env == nullptr || ir_env[0] == '\0' || JitCompiler::ir_enabled_for(true))) {
        GTEST_SKIP() << "VITREO_JIT_IR excludes 64-bit blocks";
    }
    // Candidates the Tier-1 IR may not lower (the first one it declines is
    // used), each followed by jmp +0x100.
    const std::vector<std::vector<u8>> candidates = {
        {0xD9, 0xE8},                    // fld1
        {0xF2, 0x0F, 0x38, 0xF1, 0xC3},  // crc32 eax, ebx
        {0x66, 0x0F, 0x38, 0x00, 0xC1},  // pshufb xmm0, xmm1
        {0x48, 0x0F, 0xC8},              // bswap rax
        {0xF3, 0x48, 0x0F, 0xB8, 0xC3},  // popcnt rax, rbx
    };
    std::vector<u8> code;
    {
        IrTierThreshold untiered(0);
        JitCompileMemo::clear_compile_memo();
        for (std::vector<u8> c : candidates) {
            c.insert(c.end(), {0xE9, 0x00, 0x01, 0x00, 0x00});
            ASSERT_TRUE(m_memory->write_bytes(kCode64, c.data(), c.size()));
            BasicBlock b = decode(kCode64);
            if (b.instruction_count != 2) continue;
            JitCompiler probe(*m_memory);
            CompiledBlock* cb = probe.compile(b);
            if (cb != nullptr && !probe.ir_emit_active()) {
                code = c;
                break;
            }
        }
        vitreo::cli::reset_decode_memo();
    }
    if (code.empty()) GTEST_SKIP() << "the IR lowers every candidate";
    const GuestAddr stop = kCode64 + code.size() + 0x100;
    constexpr u32 kThreshold = 4;
    IrTierThreshold tier(kThreshold);
    const bool unpacked = GetParam() != 0;
    StoreSession session("all");
    place(kCode64, code);

    // Process 1: counted tier 0, tier-up, decline, uncounted retry.
    ASSERT_TRUE(session.open());
    {
        JitCompiler jit(*m_memory);
        BlockCache cache;
        cache.bind_guest_memory(m_memory.get());
        jit.set_block_cache(&cache);
        BasicBlock* cached = cache.insert(decode(kCode64));
        CompiledBlock* cb = jit.compile(*cached);
        ASSERT_NE(cb, nullptr);
        ASSERT_TRUE(jit.last_compile_was_tier0());
        CompiledBlock tier0 = *cb;
        ASSERT_EQ(tier_counter_sites(tier0).size(), 1u);
        jit.publish_compiled_block(*cached, *cb);
        for (u64 k = 0; k < kThreshold; ++k) {
            run_and_compare(jit, tier0, seeded(kCode64, k), stop, "counted tier 0");
            jit.service_cold_residency();
        }
        ASSERT_EQ(cached->compiled_code, nullptr) << "the threshold must withdraw";
        // As the dispatcher does before compiling a withdrawn entry.
        ASSERT_TRUE(vitreo::cli::rematerialize_block_instructions(*m_memory, *cached));
        const auto s0 = JitCompiler::ir_tier_stats();
        cb = jit.compile(*cached);
        ASSERT_NE(cb, nullptr);
        EXPECT_EQ(JitCompiler::ir_tier_stats().declines - s0.declines, 1u);
        EXPECT_TRUE(jit.last_compile_was_tier0());
        EXPECT_TRUE(tier_counter_sites(*cb).empty());
        // Unpacked code's counted tier 0 is not stored, only this one.
        EXPECT_EQ(tstats::count(Event::Produced), unpacked ? 1u : 2u) << "the declined record";
        EXPECT_EQ(tstats::count(Event::SkipTier0), unpacked ? 1u : 0u);
        CompiledBlock uncounted = *cb;
        run_and_compare(jit, uncounted, seeded(kCode64, 20), stop, "declined retry");
    }

    // Process 2: the declined record is the first translation, without a
    // decode, verified against a fresh compile of the same policy.
    session.new_process();
    JitCompiler::reset_ir_tier_for_test();
    ASSERT_TRUE(session.open());
    {
        JitCompiler jit(*m_memory);
        BasicBlock out;
        const auto s0 = JitCompiler::ir_tier_stats();
        // The hit is sampled for verification: handed to the decode (the
        // attempt has already settled the identity as declined).
        EXPECT_EQ(jit.compile_stored(kCode64, true, out), nullptr);
        BasicBlock d = decode(kCode64);
        CompiledBlock* cb = jit.compile(d);
        ASSERT_NE(cb, nullptr);
        EXPECT_TRUE(jit.last_compile_was_tier0());
        EXPECT_FALSE(jit.ir_emit_active()) << "the IR was attempted again";
        EXPECT_TRUE(tier_counter_sites(*cb).empty());
        EXPECT_EQ(outcome_count(TranslationOutcome::StoreVerified), 1u);
        EXPECT_EQ(tstats::count(Event::VerifyMismatch), 0u);
        EXPECT_EQ(JitCompiler::ir_tier_stats().declines - s0.declines, 1u)
            << "the identity was settled as declined";
        CompiledBlock adopted = *cb;
        run_and_compare(jit, adopted, seeded(kCode64, 30), stop, "declined adoption");
    }
    // Same, without verification and without a decode.
    {
        StoreSession plain(nullptr, session.root().c_str());
        JitCompiler::reset_ir_tier_for_test();
        ASSERT_TRUE(plain.open());
        JitCompiler jit(*m_memory);
        BasicBlock out;
        CompiledBlock* cb = jit.compile_stored(kCode64, true, out);
        ASSERT_NE(cb, nullptr);
        EXPECT_TRUE(jit.last_compile_was_tier0());
        EXPECT_TRUE(tier_counter_sites(*cb).empty());
        EXPECT_EQ(outcome_count(TranslationOutcome::StoreHit), 1u);
        CompiledBlock adopted = *cb;
        run_and_compare(jit, adopted, seeded(kCode64, 31), stop, "declined, no decode");
    }
}

// Microbenchmark, not a test: VITREO_TS_ADOPT_BENCH=1 to run. Stores N
// distinct x64 blocks, then adopts all of them in fresh "processes" through
// the dispatcher's path -- compile_stored + publish, with decode + compile +
// publish on a miss -- and prints the mean cost per block of each repetition.
TEST_F(StoreOnlyAdoptionTest, AdoptionCostBenchmark) {
    const char* on = std::getenv("VITREO_TS_ADOPT_BENCH");
    if (on == nullptr || on[0] != '1') GTEST_SKIP() << "VITREO_TS_ADOPT_BENCH=1 to run";
    constexpr usize kBlocks = 16384;
    constexpr usize kStride = 32;
    constexpr usize kSpan = kBlocks * kStride;
    ASSERT_TRUE(m_memory->map_region(kCode64 + 0x4000, kSpan, MemoryProtection::ReadWrite));
    // Each block: four ALU instructions with per-block immediates, a load,
    // and a jmp to the next block.
    std::vector<u8> image(kSpan + 0x4000, 0xCC);
    for (usize i = 0; i < kBlocks; ++i) {
        u8* p = image.data() + 0x4000 + i * kStride;
        const u8 body[] = {0x48, 0x01, 0xD8,                          // add rax, rbx
                           0x48, 0x83, 0xC1, static_cast<u8>(i),      // add rcx, imm8
                           0x48, 0x31, 0xC1,                          // xor rcx, rax
                           0x48, 0x8B, 0x53, static_cast<u8>(i & 0x78),  // mov rdx, [rbx+d8]
                           0x48, 0x29, 0xCA,                          // sub rdx, rcx
                           0xE9, 0x00, 0x00, 0x00, 0x00};             // jmp rel32
        std::memcpy(p, body, sizeof body);
        const i32 rel = static_cast<i32>(kStride - sizeof body);
        std::memcpy(p + sizeof body - 4, &rel, 4);
    }
    ASSERT_TRUE(m_memory->write_bytes(kCode64, image.data(), image.size()));
    m_memory->images().register_image(
        GuestImageIdentity{kCode64, kCode64 + image.size(), 0xBE4C, kCode64});
    const auto addr_of = [](usize i) { return kCode64 + 0x4000 + i * kStride; };

    StoreSession session;
    ASSERT_TRUE(session.open());
    {
        JitCompiler jit(*m_memory);
        for (usize i = 0; i < kBlocks; ++i) {
            BasicBlock b = decode(addr_of(i));
            ASSERT_NE(jit.compile(b), nullptr);
        }
    }
    ASSERT_EQ(tstats::count(Event::Produced), kBlocks);
    const auto now_ns = [] {
        return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                    std::chrono::steady_clock::now().time_since_epoch())
                                    .count());
    };
    const char* reps_env = std::getenv("VITREO_TS_ADOPT_BENCH_REPS");
    const int reps = reps_env != nullptr ? std::atoi(reps_env) : 5;
    for (int rep = 0; rep < reps; ++rep) {
        {
            session.new_process();
            vitreo::cli::reset_decode_memo();
            JitCompiler::reset_ir_tier_for_test();
            ASSERT_TRUE(session.open());
            JitCompiler jit(*m_memory);
            BlockCache cache(kBlocks * 2);
            cache.bind_guest_memory(m_memory.get());
            jit.set_block_cache(&cache);
            const u64 t0 = now_ns();
            for (usize i = 0; i < kBlocks; ++i) {
                const GuestAddr a = addr_of(i);
                BasicBlock out;
                if (CompiledBlock* cb = jit.compile_stored(a, true, out)) {
                    BasicBlock* cached = cache.insert(std::move(out));
                    jit.publish_adopted_block(*cached, *cb);
                    jit.link_adopted_block(*cached);
                    continue;
                }
                // compile_and_publish_dispatch_block's published path.
                BasicBlock* cached = cache.insert(decode(a));
                CompiledBlock* cb = jit.compile(*cached);
                ASSERT_NE(cb, nullptr);
                jit.publish_compiled_block(*cached, *cb);
                (void)release_block_decoded(*cached);
            }
            const u64 t1 = now_ns();
            const auto t = tstats::totals();
            std::printf("[adopt-bench] rep=%d blocks=%zu total_us_per_block=%.3f "
                        "store_hits=%llu store_us_per_hit=%.3f fast_adopt=%llu fast_miss=%llu\n",
                        rep, kBlocks, static_cast<double>(t1 - t0) / 1e3 / kBlocks,
                        static_cast<unsigned long long>(t.compiles[2]),
                        t.compiles[2] ? static_cast<double>(t.compile_ns[2]) / 1e3 /
                                            static_cast<double>(t.compiles[2])
                                      : 0.0,
                        static_cast<unsigned long long>(tstats::count(Event::FastAdopt)),
                        static_cast<unsigned long long>(tstats::count(Event::FastMiss)));
            // 1 in 256 hits is sampled for shadow verification (compiled
            // fresh and compared): store + verified covers every block.
            EXPECT_EQ(t.compiles[2] + t.compiles[3], kBlocks);
            EXPECT_EQ(tstats::count(Event::VerifyMismatch), 0u);
        }
    }
}

namespace {

// An image block whose word stream holds one unpatched direct-link site in
// emit_direct_link_slot's shape: generation load, MOVZ W3,#0, then the slot.
JitCompiler::ImageBlockInput linked_image_block(u64 addr, u64 target) {
    JitCompiler::ImageBlockInput in;
    in.addr = addr;
    in.guest_bytes = {0x90};
    in.emission.words = {
        arm64::ldr_w_uoff(17, REG_JIT_CTX,
                          static_cast<u32>(offsetof(JitContext, link_generation)) >> 2),
        arm64::movz_w(3, 0),
        0x14000000u,  // B . (unpatched)
        0xD65F03C0u,  // RET
    };
    if (target != 0) {
        JitCompileMemo::DirectLinkMeta link;
        link.target = target;
        link.gen_offset = 4;
        link.patch_offset = 8;
        in.emission.links.push_back(link);
    }
    in.emission.link_entry_pos = 0;
    return in;
}

}  // namespace

// A block entered through an intra-image link is never adopted in the process
// that runs it, so the block that links to it carries its process-wide stubs
// and memory helpers: adopting the entry block publishes them all. Without
// this, a 256-bit load in the linked block calls through a null helper slot
// (BLR X16 to 0).
TEST(TranslationImageLayout, LinkedBlocksCarryTheirTargetsPrerequisites) {
    constexpr u64 kA = 0x140001000, kB = 0x140001010, kC = 0x140001020, kD = 0x140001030;
    std::vector<JitCompiler::ImageBlockInput> blocks;
    blocks.push_back(linked_image_block(kA, kB));   // A -> B -> C (a chain)
    blocks.push_back(linked_image_block(kB, kC));
    blocks.push_back(linked_image_block(kC, 0));
    blocks.push_back(linked_image_block(kD, 0));    // D: not reachable from A
    const u32 hot_wide = 1u << (stored_stub::kHotWideShift + 2);
    const u32 tail = 1u << (stored_stub::kDispatchTailShift + 4);
    blocks[1].emission.process_stubs = tail;
    blocks[2].emission.process_stubs = hot_wide;
    blocks[2].emission.mem_helpers.push_back(StoredMemHelper{0x40, 8, 0});
    blocks[3].emission.process_stubs = stored_stub::kRsbPush;

    timage::TableHeader header{};
    header.is_64bit = 1;
    std::vector<u8> code, tables;
    ASSERT_TRUE(JitCompiler::build_image_payload(blocks, header, code, tables));
    const auto* h = reinterpret_cast<const timage::TableHeader*>(tables.data());
    ASSERT_EQ(h->count, 4u);
    const auto* entries = reinterpret_cast<const timage::BlockEntry*>(tables.data() + sizeof *h);
    const auto meta = [&](usize i) {
        StoredEmission e;
        EXPECT_TRUE(decode_stored_emission(tables.data() + entries[i].meta_offset,
                                           entries[i].meta_len, e));
        return e;
    };
    // The links were patched (B to the target), so the edges exist.
    const auto* words = reinterpret_cast<const u32*>(code.data());
    EXPECT_EQ(words[(entries[0].code_offset + 8) / 4] & 0xFC000000u, 0x14000000u);
    EXPECT_NE(words[(entries[0].code_offset + 8) / 4], 0x14000000u);

    const StoredEmission a = meta(0), b = meta(1), c = meta(2), d = meta(3);
    EXPECT_EQ(a.process_stubs, tail | hot_wide) << "A reaches B and C";
    EXPECT_EQ(b.process_stubs, tail | hot_wide) << "B reaches C";
    EXPECT_EQ(c.process_stubs, hot_wide);
    EXPECT_EQ(d.process_stubs, stored_stub::kRsbPush) << "nothing links D's needs elsewhere";
    ASSERT_EQ(a.mem_helpers.size(), 1u);
    EXPECT_EQ(a.mem_helpers[0], (StoredMemHelper{0x40, 8, 0}));
    EXPECT_EQ(b.mem_helpers.size(), 1u);
    EXPECT_TRUE(d.mem_helpers.empty());
}

// Split placement in images (jit_split_layout.hpp, as the arena places
// blocks): the hot parts of consecutive blocks are packed from the bottom of
// a 32 KiB window, their cold parts from its top; a branch from a hot part
// into its cold part is re-targeted, and an intra-image link whose slot sits
// in the cold part is patched at its placed address.
TEST(TranslationImageLayout, SplitBlocksPackHotPartsAndKeepCrossingBranches) {
    if (!JitCompiler::image_split_enabled()) GTEST_SKIP() << "VITREO_JIT_IMAGE_SPLIT=0";
    constexpr u64 kA = 0x140001000, kB = 0x140001010;
    const u32 ldr_gen = arm64::ldr_w_uoff(
        17, REG_JIT_CTX, static_cast<u32>(offsetof(JitContext, link_generation)) >> 2);
    const auto split_block = [&](u64 addr, u64 target) {
        JitCompiler::ImageBlockInput in;
        in.addr = addr;
        in.guest_bytes = {0x90};
        in.emission.words = {
            arm64::cbz_x(0, 3 * 4),  // hot: CBZ X0 -> cold word 3
            0xD503201Fu,             // NOP
            0xD65F03C0u,             // RET (the hot part ends in control flow)
            ldr_gen,                 // cold: unpatched direct-link slot
            arm64::movz_w(3, 0),
            0x14000000u,             // B . (unpatched)
            0xD65F03C0u,             // RET
        };
        in.emission.hot_end_pos = 3;
        in.emission.link_entry_pos = 0;
        if (target != 0) {
            JitCompileMemo::DirectLinkMeta link;
            link.target = target;
            link.gen_offset = 16;
            link.patch_offset = 20;
            in.emission.links.push_back(link);
        }
        return in;
    };
    std::vector<JitCompiler::ImageBlockInput> blocks;
    blocks.push_back(split_block(kA, kB));
    blocks.push_back(split_block(kB, 0));
    timage::TableHeader header{};
    header.is_64bit = 1;
    std::vector<u8> code, tables;
    ASSERT_TRUE(JitCompiler::build_image_payload(blocks, header, code, tables));
    const auto* h = reinterpret_cast<const timage::TableHeader*>(tables.data());
    ASSERT_EQ(h->count, 2u);
    const auto* e = reinterpret_cast<const timage::BlockEntry*>(tables.data() + sizeof *h);
    const auto* words = reinterpret_cast<const u32*>(code.data());

    // Hot parts packed: 12 bytes each, 16-byte aligned, one after the other.
    EXPECT_EQ(e[0].code_offset, 0u);
    EXPECT_EQ(e[0].code_size, 12u);
    EXPECT_EQ(e[1].code_offset, 16u);
    EXPECT_EQ(e[1].code_size, 12u);
    // Cold parts from the window's top down: A's highest, B's below it.
    EXPECT_EQ(e[0].cold_size, 16u);
    EXPECT_EQ(e[0].code_offset + e[0].cold_offset, JitCodeArena::kSplitWindow - 16);
    EXPECT_EQ(e[1].cold_size, 16u);
    EXPECT_EQ(e[1].code_offset + e[1].cold_offset, JitCodeArena::kSplitWindow - 32);
    EXPECT_EQ(code.size(), JitCodeArena::kSplitWindow);

    // A's CBZ reaches A's placed cold part.
    const u32 cbz = words[e[0].code_offset / 4];
    ASSERT_EQ(cbz & 0xFF000000u, 0xB4000000u);
    const i64 imm19 = static_cast<i64>(static_cast<i32>((cbz >> 5) << 13) >> 13);
    EXPECT_EQ(imm19 * 4, static_cast<i64>(e[0].cold_offset));

    // A's link slot (in its cold part) was patched to B's linked entry.
    const usize cold_a = (e[0].code_offset + e[0].cold_offset) / 4;
    EXPECT_EQ(words[cold_a], arm64::ldr_w_uoff(17, REG_JIT_CTX, JIT_CTX_OFF_IMAGE_LINK_TOKEN >> 2));
    EXPECT_EQ(words[cold_a + 1], arm64::movz_w(3, timage::kImageLinkTokenValid));
    const u32 b = words[cold_a + 2];
    ASSERT_EQ(b & 0xFC000000u, 0x14000000u);
    const i64 imm26 = static_cast<i64>(static_cast<i32>(b << 6) >> 6);
    EXPECT_EQ(static_cast<i64>((cold_a + 2) * 4) + imm26 * 4, static_cast<i64>(e[1].code_offset));
    // B's slot has no target: left unpatched.
    EXPECT_EQ(words[(e[1].code_offset + e[1].cold_offset) / 4 + 2], 0x14000000u);
}

// Image-mode direct-link slots (emit_image_link_slot): an image is never
// patched after it is built, so a slot guards on the image token alone (LDR
// + CBZ W17 + the B site), and its unlinked path -- RIP publication and the
// L1 probe -- is a cold arm. Block A reaches B through a mid-block JNZ and
// through its terminal JMP, both linked inside the image; B's JMP leaves the
// image, so its slot stays unlinked and runs the cold fallback to the
// dispatcher with RIP = its target.
TEST_F(TranslationStoreTest, X64ImageLinkSlotsGuardOnTheTokenAndFallBackCold) {
    if (!JitCompiler::image_split_enabled()) GTEST_SKIP() << "VITREO_JIT_IMAGE_SPLIT=0";
    const bool was_linked = JitCompiler::jit_link_enabled();
    struct RestoreLinkMode {
        bool enabled;
        ~RestoreLinkMode() {
            if (enabled) JitCompiler::enable_jit_link();
            else JitCompiler::disable_jit_link();
        }
    } restore{was_linked};
    JitCompiler::enable_jit_link();
    constexpr GuestAddr kA = kX64Block, kB = kX64Block + 0x100, kOut = 0x12000;
    static_assert(kOut >= kImageEnd, "B's target must leave the image");
    // A: add eax,1 ; jnz B ; add eax,0x100 ; jmp B   (Intel SDM 83 /0 ib,
    // 0F 85 cd, 05 id, E9 cd). B: add eax,2 ; jmp kOut.
    const u8 a_code[] = {0x83, 0xC0, 0x01,
                         0x0F, 0x85, 0xF7, 0x00, 0x00, 0x00,   // -> 0x3009 + 0xF7
                         0x05, 0x00, 0x01, 0x00, 0x00,
                         0xE9, 0xED, 0x00, 0x00, 0x00};        // -> 0x3013 + 0xED
    const u8 b_code[] = {0x83, 0xC0, 0x02,
                         0xE9, 0xF8, 0xEE, 0x00, 0x00};        // -> 0x3108 + 0xEEF8
    static_assert(kA + 0x13 + 0xED == kB && kB + 8 + 0xEEF8 == kOut);
    StoreSession session;
    timage::reset_for_test();
    register_image(kImageBase, kImageEnd, 0x66);
    ASSERT_TRUE(session.open());
    const u8* key = TranslationStore::mac_key_for_images();
    ASSERT_NE(key, nullptr);

    JitCompiler builder(*m_memory);
    std::vector<JitCompiler::ImageBlockInput> blocks;
    for (const auto& [addr, code, len] :
         {std::tuple{kA, a_code, sizeof a_code}, std::tuple{kB, b_code, sizeof b_code}}) {
        BasicBlock block = build_block64_at(addr, code, len);
        auto& input = blocks.emplace_back();
        input.addr = addr;
        ASSERT_TRUE(builder.compile_for_image(block, input.emission)) << builder.m_image_decline;
        input.guest_bytes.assign(code, code + len);
    }
    const u32 ldr_gen = arm64::ldr_w_uoff(
        17, REG_JIT_CTX, static_cast<u32>(offsetof(JitContext, link_generation)) >> 2);
    const u32 ldr_token =
        arm64::ldr_w_uoff(17, REG_JIT_CTX, JIT_CTX_OFF_IMAGE_LINK_TOKEN >> 2);
    const bool token_form = switches::core_jit::jit_image_cold_link_fallback.read_now();
    for (const auto& input : blocks) {
        SCOPED_TRACE(input.addr == kA ? "block A" : "block B");
        const auto& w = input.emission.words;
        const usize hot = input.emission.hot_end_pos;
        ASSERT_GT(hot, 0u);
        ASSERT_FALSE(input.emission.links.empty());
        usize token_slots = 0;
        for (usize i = 0; i < hot; ++i) {
            if (!token_form) break;
            EXPECT_NE(w[i], ldr_gen) << "generation slot in the hot part at " << i;
            EXPECT_NE(w[i], 0xD61F0200u) << "L1 probe BR X16 in the hot part at " << i;
            if (w[i] == ldr_token) {
                ++token_slots;
                ASSERT_LT(i + 1, w.size());
                EXPECT_EQ(w[i + 1] & 0xFF00001Fu, 0x34000011u) << "CBZ W17 follows";
            }
        }
        if (token_form) EXPECT_EQ(token_slots, input.emission.links.size());
    }

    timage::TableHeader header{};
    header.is_64bit = 1;
    header.image_base = kImageBase;
    header.image_id = 0x66;
    header.image_size = kImageEnd - kImageBase;
    builder.image_identity(true, header.cfg_hash, header.pin_layout, header.ir_policy,
                           header.flags);
    std::vector<u8> code, tables;
    ASSERT_TRUE(JitCompiler::build_image_payload(blocks, header, code, tables));
    const std::string path = session.root() + "/test-link-image.tci";
    std::string error;
    ASSERT_TRUE(timage::write_image(path, code, tables, key, error)) << error;
    const timage::LoadedImage* img = timage::load_image(path, key, error);
    ASSERT_NE(img, nullptr) << error;

    BlockCache cache;
    JitCompiler runner(*m_memory);
    runner.set_block_cache(&cache);
    BasicBlock adopted;
    CompiledBlock* cb = runner.adopt_from_image(kA, true, adopted);
    ASSERT_NE(cb, nullptr);
    BasicBlock* cached = cache.insert(std::move(adopted));
    ASSERT_NE(cached, nullptr);
    runner.publish_adopted_block(*cached, *cb);
    struct Case { u32 eax_in, eax_out; const char* path; };
    for (const Case c : {Case{0x10, 0x13, "mid-block jnz taken"},
                         Case{0xFFFFFFFFu, 0x102, "terminal jmp"}}) {
        SCOPED_TRACE(c.path);
        CpuState cpu;
        cpu.init_long_mode();
        cpu.rip = kA;
        cpu.gpr.set64(static_cast<u8>(RegIndex::RSP), 0x10000);
        cpu.gpr.set32(EAX, c.eax_in);
        // Both of A's edges are linked in the image, so B runs without the
        // dispatcher (B was never adopted here) and its unlinked exit
        // publishes the out-of-image target.
        EXPECT_EQ(test::execute_like_dispatcher(runner, *cb, cpu), JitExecResult::Continue);
        EXPECT_EQ(cpu.gpr.get32(EAX), c.eax_out);
        EXPECT_EQ(cpu.rip, kOut);
    }
    timage::reset_for_test();
}

// An image's hop budget is one TBNZ W22, #12 (VITREO_JIT_IMAGE_HOP_CAP_TBNZ)
// instead of UBFX W4 + CBNZ W4, and still returns a self-chain to the
// dispatcher after exactly kMaxLinkedHops - 1 blocks: through a backward
// direct link (the image slot) and through the indirect tail's L1 probe.
TEST_F(TranslationStoreTest, X64ImageHopBudgetIsOneTbnzAndStillCaps) {
    if (!JitCompiler::image_split_enabled()) GTEST_SKIP() << "VITREO_JIT_IMAGE_SPLIT=0";
    const bool was_linked = JitCompiler::jit_link_enabled();
    struct RestoreLinkMode {
        bool enabled;
        ~RestoreLinkMode() {
            if (enabled) JitCompiler::enable_jit_link();
            else JitCompiler::disable_jit_link();
        }
    } restore{was_linked};
    JitCompiler::enable_jit_link();
    constexpr GuestAddr kDirect = kX64Block, kIndirect = kX64Block + 0x100;
    // add eax,1 ; jmp short -5 (to itself)   |   add eax,1 ; jmp rbx
    const u8 direct_code[] = {0x83, 0xC0, 0x01, 0xEB, 0xFB};
    const u8 indirect_code[] = {0x83, 0xC0, 0x01, 0xFF, 0xE3};
    StoreSession session;
    timage::reset_for_test();
    register_image(kImageBase, kImageEnd, 0x67);
    ASSERT_TRUE(session.open());
    const u8* key = TranslationStore::mac_key_for_images();
    ASSERT_NE(key, nullptr);

    JitCompiler builder(*m_memory);
    std::vector<JitCompiler::ImageBlockInput> blocks;
    const bool tbnz_form = switches::core_jit::jit_image_hop_cap_tbnz.read_now();
    for (const auto& [addr, code, len] :
         {std::tuple{kDirect, direct_code, sizeof direct_code},
          std::tuple{kIndirect, indirect_code, sizeof indirect_code}}) {
        SCOPED_TRACE(addr == kDirect ? "direct" : "indirect");
        BasicBlock block = build_block64_at(addr, code, len);
        auto& input = blocks.emplace_back();
        input.addr = addr;
        ASSERT_TRUE(builder.compile_for_image(block, input.emission)) << builder.m_image_decline;
        input.guest_bytes.assign(code, code + len);
        usize tbnz = 0, ubfx = 0;
        for (const u32 w : input.emission.words) {
            if ((w & 0xFFF8001Fu) == (0x37000000u | (12u << 19) | 22u)) ++tbnz;  // TBNZ W22, #12
            if (w == JitCompiler::kHopCapTestWord) ++ubfx;
        }
        // The backward slot / indirect L1 hit carries the budget; a cold
        // cont-tail stub keeps its UBFX form.
        EXPECT_GE(tbnz_form ? tbnz : ubfx, 1u) << "the block carries a hop budget";
        if (!tbnz_form) EXPECT_EQ(tbnz, 0u);
    }
    timage::TableHeader header{};
    header.is_64bit = 1;
    header.image_base = kImageBase;
    header.image_id = 0x67;
    header.image_size = kImageEnd - kImageBase;
    builder.image_identity(true, header.cfg_hash, header.pin_layout, header.ir_policy,
                           header.flags);
    std::vector<u8> code, tables;
    ASSERT_TRUE(JitCompiler::build_image_payload(blocks, header, code, tables));
    const std::string path = session.root() + "/test-hop-image.tci";
    std::string error;
    ASSERT_TRUE(timage::write_image(path, code, tables, key, error)) << error;
    ASSERT_NE(timage::load_image(path, key, error), nullptr) << error;

    BlockCache cache;
    JitCompiler runner(*m_memory);
    runner.set_block_cache(&cache);
    for (const GuestAddr addr : {kDirect, kIndirect}) {
        SCOPED_TRACE(addr == kDirect ? "direct" : "indirect");
        BasicBlock adopted;
        CompiledBlock* cb = runner.adopt_from_image(addr, true, adopted);
        ASSERT_NE(cb, nullptr);
        BasicBlock* cached = cache.insert(std::move(adopted));
        ASSERT_NE(cached, nullptr);
        runner.publish_adopted_block(*cached, *cb);
        ASSERT_NE(cache.lookup(addr), nullptr);  // seed the L1 slot
        CpuState cpu;
        cpu.init_long_mode();
        cpu.rip = addr;
        cpu.gpr.set64(static_cast<u8>(RegIndex::RSP), 0x10000);
        cpu.gpr.set64(static_cast<u8>(RegIndex::RBX), addr);
        cpu.gpr.set32(EAX, 0);
        ASSERT_EQ(test::execute_like_dispatcher(runner, *cb, cpu), JitExecResult::Continue);
        // The entry and 4094 hops (JitExecTest.BackwardChainStillHitsTheHopCap).
        EXPECT_EQ(cpu.gpr.get32(EAX), JitCompiler::kMaxLinkedHops - 1u);
        EXPECT_EQ(cpu.rip, addr);
    }
    runner.set_block_cache(nullptr);
    timage::reset_for_test();
}

// A translation image links its CALL rel exits (VITREO_JIT_IMAGE_CALL_LINK):
// the caller's CALL is the token slot, linked in-image to the callee, so the
// call runs without an L1 probe; the callee's RET to a block nothing has
// published takes its L1 miss to the dispatcher at the return address.
TEST_F(TranslationStoreTest, X64ImageCallRelIsLinkedInTheImage) {
    if (!JitCompiler::image_split_enabled()) GTEST_SKIP() << "VITREO_JIT_IMAGE_SPLIT=0";
    const bool was_linked = JitCompiler::jit_link_enabled();
    struct RestoreLinkMode {
        bool enabled;
        ~RestoreLinkMode() {
            if (enabled) JitCompiler::enable_jit_link();
            else JitCompiler::disable_jit_link();
        }
    } restore{was_linked};
    JitCompiler::enable_jit_link();
    constexpr GuestAddr kCaller = kX64Block, kCallee = kX64Block + 0x200;
    constexpr GuestAddr kReturn = kCaller + 8;
    constexpr GuestAddr kStackTop = 0x28000;
    ASSERT_TRUE(m_memory->map_region(0x20000, 0x10000, MemoryProtection::ReadWrite));
    // caller: add eax,1 ; call callee (E8 rel32 = 0x200 - 8)  |  callee: add eax,2 ; ret
    const u8 caller_code[] = {0x83, 0xC0, 0x01, 0xE8, 0xF8, 0x01, 0x00, 0x00};
    const u8 callee_code[] = {0x83, 0xC0, 0x02, 0xC3};
    static_assert(kCaller + 8 + 0x1F8 == kCallee);
    StoreSession session;
    timage::reset_for_test();
    register_image(kImageBase, kImageEnd, 0x68);
    ASSERT_TRUE(session.open());
    const u8* key = TranslationStore::mac_key_for_images();
    ASSERT_NE(key, nullptr);

    JitCompiler builder(*m_memory);
    std::vector<JitCompiler::ImageBlockInput> blocks;
    for (const auto& [addr, code, len] :
         {std::tuple{kCaller, caller_code, sizeof caller_code},
          std::tuple{kCallee, callee_code, sizeof callee_code}}) {
        BasicBlock block = build_block64_at(addr, code, len);
        auto& input = blocks.emplace_back();
        input.addr = addr;
        ASSERT_TRUE(builder.compile_for_image(block, input.emission)) << builder.m_image_decline;
        input.guest_bytes.assign(code, code + len);
    }
    const bool call_link = switches::core_jit::jit_image_call_link.read_now();
    // A native CALL (VITREO_JIT_NATIVE_CALLRET) is a BL to the callee's
    // landing pad plus its continuation at the return address: two slots.
    const bool native = switches::core_jit::jit_native_callret.read_now();
    EXPECT_EQ(blocks[0].emission.links.size(), native ? 2u : call_link ? 1u : 0u)
        << "the CALL rel exit carries a link slot";

    timage::TableHeader header{};
    header.is_64bit = 1;
    header.image_base = kImageBase;
    header.image_id = 0x68;
    header.image_size = kImageEnd - kImageBase;
    builder.image_identity(true, header.cfg_hash, header.pin_layout, header.ir_policy,
                           header.flags);
    std::vector<u8> code, tables;
    ASSERT_TRUE(JitCompiler::build_image_payload(blocks, header, code, tables));
    const std::string path = session.root() + "/test-call-image.tci";
    std::string error;
    ASSERT_TRUE(timage::write_image(path, code, tables, key, error)) << error;
    ASSERT_NE(timage::load_image(path, key, error), nullptr) << error;

    BlockCache cache;
    JitCompiler runner(*m_memory);
    runner.set_block_cache(&cache);
    BasicBlock adopted;
    CompiledBlock* cb = runner.adopt_from_image(kCaller, true, adopted);
    ASSERT_NE(cb, nullptr);
    BasicBlock* cached = cache.insert(std::move(adopted));
    ASSERT_NE(cached, nullptr);
    runner.publish_adopted_block(*cached, *cb);
    CpuState cpu;
    cpu.init_long_mode();
    cpu.rip = kCaller;
    cpu.gpr.set64(static_cast<u8>(RegIndex::RSP), kStackTop);
    cpu.gpr.set32(EAX, 10);
    ASSERT_EQ(test::execute_like_dispatcher(runner, *cb, cpu), JitExecResult::Continue);
    if (call_link || native) {
        // The linked call ran the callee and its RET popped the return address.
        EXPECT_EQ(cpu.gpr.get32(EAX), 13u);
        EXPECT_EQ(cpu.rip, kReturn);
        EXPECT_EQ(cpu.gpr.get64(static_cast<u8>(RegIndex::RSP)), kStackTop);
    } else {
        EXPECT_EQ(cpu.gpr.get32(EAX), 11u);
        EXPECT_EQ(cpu.rip, kCallee);
        EXPECT_EQ(cpu.gpr.get64(static_cast<u8>(RegIndex::RSP)), kStackTop - 8);
    }
    EXPECT_EQ(m_memory->read_u64(kStackTop - 8).value(), kReturn);
    runner.set_block_cache(nullptr);
    timage::reset_for_test();
}

// A real x64 block whose image-mode emission has a cold part is placed split,
// adopted with its cold range, and runs to the interpreter's result.
TEST_F(TranslationStoreTest, X64SplitImageBlockIsAdoptedAndRuns) {
    if (!JitCompiler::image_split_enabled()) GTEST_SKIP() << "VITREO_JIT_IMAGE_SPLIT=0";
    // mov eax, [rbx]; add eax, 1 (Intel SDM Vol. 2A MOV 8B /r, ADD 83 /0 ib).
    constexpr u8 kLoadAdd[] = {0x8B, 0x03, 0x83, 0xC0, 0x01};
    constexpr GuestAddr kData = 0xA000;
    StoreSession session;
    timage::reset_for_test();
    ASSERT_TRUE(m_memory->write_bytes(kX64Block, kLoadAdd, sizeof kLoadAdd));
    const u32 value = 41;
    ASSERT_TRUE(m_memory->write_bytes(kData, reinterpret_cast<const u8*>(&value), sizeof value));
    register_image(kImageBase, kImageEnd, 0x65);
    ASSERT_TRUE(session.open());
    const u8* key = TranslationStore::mac_key_for_images();
    ASSERT_NE(key, nullptr);

    JitCompiler builder(*m_memory);
    std::vector<JitCompiler::ImageBlockInput> blocks;
    BasicBlock block = build_block64_at(kX64Block, kLoadAdd, sizeof kLoadAdd);
    auto& input = blocks.emplace_back();
    input.addr = kX64Block;
    ASSERT_TRUE(builder.compile_for_image(block, input.emission)) << builder.m_image_decline;
    ASSERT_GT(input.emission.hot_end_pos, 0u);
    ASSERT_LT(input.emission.hot_end_pos, input.emission.words.size())
        << "the load's slow path should be cold";
    input.guest_bytes.assign(kLoadAdd, kLoadAdd + sizeof kLoadAdd);
    timage::TableHeader header{};
    header.is_64bit = 1;
    header.image_base = kImageBase;
    header.image_id = 0x65;
    header.image_size = kImageEnd - kImageBase;
    builder.image_identity(true, header.cfg_hash, header.pin_layout, header.ir_policy,
                           header.flags);
    std::vector<u8> code, tables;
    ASSERT_TRUE(JitCompiler::build_image_payload(blocks, header, code, tables));
    const std::string path = session.root() + "/test-split-image.tci";
    std::string error;
    ASSERT_TRUE(timage::write_image(path, code, tables, key, error)) << error;
    const timage::LoadedImage* img = timage::load_image(path, key, error);
    ASSERT_NE(img, nullptr) << error;

    BlockCache cache;
    JitCompiler runner(*m_memory);
    runner.set_block_cache(&cache);
    BasicBlock adopted;
    CompiledBlock* cb = runner.adopt_from_image(kX64Block, true, adopted);
    ASSERT_NE(cb, nullptr);
    EXPECT_NE(cb->cold_size, 0u);
    EXPECT_EQ(cb->code_size, input.emission.hot_end_pos * sizeof(u32));
    const u8* lo = img->map->code();
    ASSERT_NE(cb->cold_code(), nullptr);
    EXPECT_GE(cb->cold_code(), lo);
    EXPECT_LE(cb->cold_code() + cb->cold_size, lo + img->map->code_size());
    BasicBlock* cached = cache.insert(std::move(adopted));
    ASSERT_NE(cached, nullptr);
    runner.publish_adopted_block(*cached, *cb);
    for (int run = 0; run < 2; ++run) {
        CpuState cpu;
        cpu.init_long_mode();
        cpu.rip = kX64Block;
        cpu.gpr.set64(static_cast<u8>(RegIndex::RSP), 0x10000);
        cpu.gpr.set64(static_cast<u8>(RegIndex::RBX), kData);
        EXPECT_EQ(test::execute_like_dispatcher(runner, *cb, cpu), JitExecResult::Continue);
        EXPECT_EQ(cpu.gpr.get32(EAX), 42u) << "run " << run;
    }
    // Leave no image registered over the fixture's guest range: later tests
    // write code there and must not adopt from, or withdraw, this one.
    timage::reset_for_test();
}

// ---- Native CALL/RET in translation images ---------------------------------
// An image's CALL rel exit is a native call (a BL into the callee's landing
// pad, linked by build_image_payload) and its RET returns natively to the
// continuation frame of the CALL that pushed exactly the return RIP the guest
// pops; any other RET (an overwritten return address, a switched stack, a
// longjmp, a frame below the native floor) takes the L1 tail. Every test
// below must hold in both tiers (the suite also runs with VITREO_JIT_IR=64).
namespace {

struct ScopedNativeCallret {
    explicit ScopedNativeCallret(const char* value) {
        if (const char* old = std::getenv("VITREO_JIT_NATIVE_CALLRET")) {
            m_old = old;
            m_had = true;
        }
        ::setenv("VITREO_JIT_NATIVE_CALLRET", value, 1);
    }
    ~ScopedNativeCallret() {
        if (m_had) ::setenv("VITREO_JIT_NATIVE_CALLRET", m_old.c_str(), 1);
        else ::unsetenv("VITREO_JIT_NATIVE_CALLRET");
    }
    std::string m_old;
    bool m_had = false;
};

struct ScopedLinking {
    ScopedLinking() : m_was(JitCompiler::jit_link_enabled()) { JitCompiler::enable_jit_link(); }
    ~ScopedLinking() {
        if (m_was) JitCompiler::enable_jit_link();
        else JitCompiler::disable_jit_link();
    }
    bool m_was;
};

std::vector<u8> rel32(u8 op, GuestAddr at, usize len, GuestAddr target) {
    const i32 d = static_cast<i32>(static_cast<i64>(target) - static_cast<i64>(at + len));
    std::vector<u8> b{op};
    for (int i = 0; i < 4; ++i) b.push_back(static_cast<u8>(d >> (8 * i)));
    return b;
}
std::vector<u8> cat(std::initializer_list<std::vector<u8>> parts) {
    std::vector<u8> out;
    for (const auto& p : parts) out.insert(out.end(), p.begin(), p.end());
    return out;
}

constexpr GuestAddr kNcOut = 0x12000;      // outside the image: the chain exits there
constexpr GuestAddr kNcStack = 0x28000;    // top of a stack outside the image
constexpr GuestAddr kNcAltStack = 0x24000; // another stack (a fiber's)
const std::vector<u8> kMovEax42 = {0xB8, 0x2A, 0x00, 0x00, 0x00};
const std::vector<u8> kMovRdxRax = {0x48, 0x89, 0xC2};
const std::vector<u8> kRet = {0xC3};

}  // namespace

// Caller, continuation and callee in one image, only the caller adopted. The
// native RET returns into the caller's continuation, whose in-image link runs
// the continuation block (RDX = 42); a probing RET would miss L1 (the block
// was never published here) and stop at the return address with RDX = 0.
TEST_F(TranslationStoreTest, ImageNativeCallRetRoundTrips) {
    if (!JitCompiler::image_split_enabled()) GTEST_SKIP() << "VITREO_JIT_IMAGE_SPLIT=0";
    for (const char* native : {"1", "0"}) {
        SCOPED_TRACE(::testing::Message() << "VITREO_JIT_NATIVE_CALLRET=" << native);
        ScopedNativeCallret mode(native);
        ScopedLinking linking;
        ASSERT_TRUE(m_memory->map_region(0x20000, 0x10000, MemoryProtection::ReadWrite));
        constexpr GuestAddr kCaller = 0x3000, kCont = 0x3005, kCallee = 0x3200;
        StoreSession session;
        timage::reset_for_test();
        const auto blocks = build_image(
            session,
            {{kCaller, rel32(0xE8, kCaller, 5, kCallee)},
             {kCont, cat({kMovRdxRax, rel32(0xE9, kCont + 3, 5, kNcOut)})},
             {kCallee, cat({kMovEax42, kRet})}},
            0x70, "nc-roundtrip.tci");
        const bool on = native[0] == '1';
        if (on) {
            // The callee carries a landing pad and a RET frame check.
            EXPECT_NE(blocks[2].emission.call_entry_pos, std::numeric_limits<u32>::max());
        }
        BlockCache cache;
        JitCompiler runner(*m_memory);
        runner.set_block_cache(&cache);
        CpuState cpu;
        cpu.init_long_mode();
        cpu.rip = kCaller;
        cpu.gpr.set64(static_cast<u8>(RegIndex::RSP), kNcStack);
        cpu.gpr.rdx = 0;
        ASSERT_EQ(run_image_from(runner, cache, cpu), JitExecResult::Continue);
        ASSERT_FALSE(cpu.pending_raise.active);
        EXPECT_EQ(cpu.gpr.rax, 42u);
        EXPECT_EQ(m_memory->read_u64(kNcStack - 8).value_or(0), kCont);
        EXPECT_EQ(cpu.gpr.get64(static_cast<u8>(RegIndex::RSP)), kNcStack);
        if (on) {
            EXPECT_EQ(cpu.gpr.rdx, 42u) << "the RET did not return natively";
            EXPECT_EQ(cpu.rip, kNcOut);
        } else {
            EXPECT_EQ(cpu.gpr.rdx, 0u);
            EXPECT_EQ(cpu.rip, kCont);
        }
        ASSERT_TRUE(m_memory->unmap_region(0x20000, 0x10000));
        timage::reset_for_test();
    }
}

// The callee overwrites its return address (Intel SDM Vol. 2 RET: the target
// is the qword at [RSP], whatever was pushed): the frame's RIP no longer
// matches, so the RET probes and reaches the new target. A switched stack
// (a fiber, SwitchToFiber) is the same mismatch with a different RSP.
TEST_F(TranslationStoreTest, ImageNativeRetFollowsTheGuestStack) {
    if (!JitCompiler::image_split_enabled()) GTEST_SKIP() << "VITREO_JIT_IMAGE_SPLIT=0";
    ScopedNativeCallret mode("1");
    ScopedLinking linking;
    ASSERT_TRUE(m_memory->map_region(0x20000, 0x10000, MemoryProtection::ReadWrite));
    constexpr GuestAddr kCaller = 0x3000, kCont = 0x3005, kOverwrite = 0x3200,
                        kOther = 0x3400, kCaller2 = 0x3500, kCont2 = 0x3505,
                        kFiber = 0x3600;
    StoreSession session;
    timage::reset_for_test();
    // mov qword [rsp], kOther ; ret
    const std::vector<u8> overwrite = {0x48, 0xC7, 0x04, 0x24,
                                       static_cast<u8>(kOther), static_cast<u8>(kOther >> 8),
                                       0x00, 0x00, 0xC3};
    // mov rsp, rsi ; ret
    const std::vector<u8> fiber = {0x48, 0x89, 0xF4, 0xC3};
    build_image(session,
                {{kCaller, rel32(0xE8, kCaller, 5, kOverwrite)},
                 {kCont, cat({kMovRdxRax, rel32(0xE9, kCont + 3, 5, kNcOut)})},
                 {kOverwrite, overwrite},
                 {kOther, cat({{0xB9, 0x07, 0x00, 0x00, 0x00}, rel32(0xE9, kOther + 5, 5, kNcOut)})},
                 {kCaller2, rel32(0xE8, kCaller2, 5, kFiber)},
                 {kCont2, cat({kMovRdxRax, rel32(0xE9, kCont2 + 3, 5, kNcOut)})},
                 {kFiber, fiber}},
                0x71, "nc-stack.tci");
    BlockCache cache;
    JitCompiler runner(*m_memory);
    runner.set_block_cache(&cache);
    {
        SCOPED_TRACE("overwritten return address");
        CpuState cpu;
        cpu.init_long_mode();
        cpu.rip = kCaller;
        cpu.gpr.set64(static_cast<u8>(RegIndex::RSP), kNcStack);
        ASSERT_EQ(run_image_from(runner, cache, cpu, 4), JitExecResult::Continue);
        ASSERT_FALSE(cpu.pending_raise.active);
        EXPECT_EQ(cpu.rip, kNcOut);
        EXPECT_EQ(cpu.gpr.rcx, 7u) << "the RET went to the pushed RIP, not [RSP]";
        EXPECT_EQ(cpu.gpr.rdx, 0u);
        EXPECT_EQ(cpu.gpr.get64(static_cast<u8>(RegIndex::RSP)), kNcStack);
    }
    {
        SCOPED_TRACE("switched stack");
        ASSERT_TRUE(m_memory->write_u64(kNcAltStack, kOther));
        CpuState cpu;
        cpu.init_long_mode();
        cpu.rip = kCaller2;
        cpu.gpr.set64(static_cast<u8>(RegIndex::RSP), kNcStack);
        cpu.gpr.rsi = kNcAltStack;
        ASSERT_EQ(run_image_from(runner, cache, cpu, 4), JitExecResult::Continue);
        ASSERT_FALSE(cpu.pending_raise.active);
        EXPECT_EQ(cpu.rip, kNcOut);
        EXPECT_EQ(cpu.gpr.rcx, 7u);
        EXPECT_EQ(cpu.gpr.get64(static_cast<u8>(RegIndex::RSP)), kNcAltStack + 8);
    }
    timage::reset_for_test();
}

// RET imm16 returns natively and releases its bytes; a longjmp (RSP restored,
// a jump past the callee's RET) leaves the callee's frame behind, and the next
// native call above it still returns natively and exactly.
TEST_F(TranslationStoreTest, ImageNativeRetImm16AndLongjmp) {
    if (!JitCompiler::image_split_enabled()) GTEST_SKIP() << "VITREO_JIT_IMAGE_SPLIT=0";
    ScopedNativeCallret mode("1");
    ScopedLinking linking;
    ASSERT_TRUE(m_memory->map_region(0x20000, 0x10000, MemoryProtection::ReadWrite));
    // push 0x11 ; call callee8  |  callee8: mov eax,42 ; ret 8
    constexpr GuestAddr kCaller = 0x3000, kCont = 0x3007, kCallee8 = 0x3200;
    // mov rbx,rsp ; call jumper  |  jumper: mov rsp,rbx ; jmp kSet
    // kSet: call callee  |  kSetCont: mov rdx,rax ; jmp out  |  callee: mov eax,42 ; ret
    constexpr GuestAddr kLj = 0x3400, kLjCont = 0x3408, kJumper = 0x3500,
                        kSet = 0x3600, kSetCont = 0x3605, kCallee = 0x3700;
    StoreSession session;
    timage::reset_for_test();
    build_image(session,
                {{kCaller, cat({{0x6A, 0x11}, rel32(0xE8, kCaller + 2, 5, kCallee8)})},
                 {kCont, cat({kMovRdxRax, rel32(0xE9, kCont + 3, 5, kNcOut)})},
                 {kCallee8, cat({kMovEax42, {0xC2, 0x08, 0x00}})},
                 {kLj, cat({{0x48, 0x89, 0xE3}, rel32(0xE8, kLj + 3, 5, kJumper)})},
                 {kLjCont, cat({kMovRdxRax, rel32(0xE9, kLjCont + 3, 5, kNcOut)})},
                 {kJumper, cat({{0x48, 0x89, 0xDC}, rel32(0xE9, kJumper + 3, 5, kSet)})},
                 {kSet, rel32(0xE8, kSet, 5, kCallee)},
                 {kSetCont, cat({kMovRdxRax, rel32(0xE9, kSetCont + 3, 5, kNcOut)})},
                 {kCallee, cat({kMovEax42, kRet})}},
                0x72, "nc-imm16-longjmp.tci");
    BlockCache cache;
    JitCompiler runner(*m_memory);
    runner.set_block_cache(&cache);
    {
        SCOPED_TRACE("RET imm16");
        CpuState cpu;
        cpu.init_long_mode();
        cpu.rip = kCaller;
        cpu.gpr.set64(static_cast<u8>(RegIndex::RSP), kNcStack);
        ASSERT_EQ(run_image_from(runner, cache, cpu), JitExecResult::Continue);
        ASSERT_FALSE(cpu.pending_raise.active);
        EXPECT_EQ(cpu.rip, kNcOut);
        EXPECT_EQ(cpu.gpr.rdx, 42u) << "RET imm16 did not return natively";
        EXPECT_EQ(cpu.gpr.get64(static_cast<u8>(RegIndex::RSP)), kNcStack)
            << "push + call - (ret 8) leaves RSP where it started";
    }
    {
        SCOPED_TRACE("longjmp");
        CpuState cpu;
        cpu.init_long_mode();
        cpu.rip = kLj;
        cpu.gpr.set64(static_cast<u8>(RegIndex::RSP), kNcStack);
        ASSERT_EQ(run_image_from(runner, cache, cpu, 4), JitExecResult::Continue);
        ASSERT_FALSE(cpu.pending_raise.active);
        EXPECT_EQ(cpu.rip, kNcOut);
        EXPECT_EQ(cpu.gpr.rdx, 42u) << "the call after the longjmp did not return natively";
        EXPECT_EQ(cpu.gpr.get64(static_cast<u8>(RegIndex::RSP)), kNcStack);
        EXPECT_EQ(m_memory->read_u64(kNcStack - 8).value_or(0), kSetCont);
    }
    timage::reset_for_test();
}

// A chain that leaves mid-call -- a guest fault on a load or a store (SEH
// dispatch then unwinds through the translated frames in C++), or a plain
// exit to code outside the image (a thread exiting through an API thunk, any
// dispatcher exit) -- discards every native frame with it: the raise is
// precise, and the next entry on the same host thread runs and returns
// natively with the host stack exactly where it was.
TEST_F(TranslationStoreTest, ImageNativeFramesGoWithAChainThatLeavesMidCall) {
    if (!JitCompiler::image_split_enabled()) GTEST_SKIP() << "VITREO_JIT_IMAGE_SPLIT=0";
    ScopedNativeCallret mode("1");
    ScopedLinking linking;
    ASSERT_TRUE(m_memory->map_region(0x20000, 0x10000, MemoryProtection::ReadWrite));
    constexpr GuestAddr kCaller = 0x3000, kCont = 0x3005, kCallee = 0x3200,
                        kFaultCaller = 0x3400, kFaulter = 0x3500,
                        kBrkCaller = 0x3600, kBrk = 0x3700,
                        kExitCaller = 0x3800, kExiter = 0x3900;
    // mov rax, [0x50000] (unmapped) ; ret
    const std::vector<u8> faulter = {0x48, 0x8B, 0x04, 0x25, 0x00, 0x00, 0x05, 0x00, 0xC3};
    StoreSession session;
    timage::reset_for_test();
    build_image(session,
                {{kCaller, rel32(0xE8, kCaller, 5, kCallee)},
                 {kCont, cat({kMovRdxRax, rel32(0xE9, kCont + 3, 5, kNcOut)})},
                 {kCallee, cat({kMovEax42, kRet})},
                 {kFaultCaller, rel32(0xE8, kFaultCaller, 5, kFaulter)},
                 {kFaulter, faulter},
                 {kBrkCaller, rel32(0xE8, kBrkCaller, 5, kBrk)},
                 // mov [0x50000], rax (unmapped) ; ret
                 {kBrk, {0x48, 0x89, 0x04, 0x25, 0x00, 0x00, 0x05, 0x00, 0xC3}},
                 {kExitCaller, rel32(0xE8, kExitCaller, 5, kExiter)},
                 {kExiter, rel32(0xE9, kExiter, 5, kNcOut)}},
                0x73, "nc-leave.tci");
    BlockCache cache;
    JitCompiler runner(*m_memory);
    runner.set_block_cache(&cache);
    const auto round_trip = [&] {
        CpuState cpu;
        cpu.init_long_mode();
        cpu.rip = kCaller;
        cpu.gpr.set64(static_cast<u8>(RegIndex::RSP), kNcStack);
        ASSERT_EQ(run_image_from(runner, cache, cpu), JitExecResult::Continue);
        ASSERT_FALSE(cpu.pending_raise.active);
        EXPECT_EQ(cpu.gpr.rdx, 42u);
        EXPECT_EQ(cpu.rip, kNcOut);
        EXPECT_EQ(cpu.gpr.get64(static_cast<u8>(RegIndex::RSP)), kNcStack);
    };
    for (int round = 0; round < 3; ++round) {
        SCOPED_TRACE(round);
        {
            CpuState cpu;
            cpu.init_long_mode();
            cpu.rip = kFaultCaller;
            cpu.gpr.set64(static_cast<u8>(RegIndex::RSP), kNcStack);
            run_image_from(runner, cache, cpu, 3);
            ASSERT_TRUE(cpu.pending_raise.active);
            EXPECT_EQ(cpu.pending_raise.code, 0xC0000005u);
            EXPECT_EQ(cpu.rip, kFaulter) << "the fault is at the faulting instruction";
            EXPECT_EQ(cpu.gpr.get64(static_cast<u8>(RegIndex::RSP)), kNcStack - 8);
        }
        round_trip();
        {
            CpuState cpu;
            cpu.init_long_mode();
            cpu.rip = kBrkCaller;
            cpu.gpr.set64(static_cast<u8>(RegIndex::RSP), kNcStack);
            run_image_from(runner, cache, cpu, 3);
            ASSERT_TRUE(cpu.pending_raise.active);
            EXPECT_EQ(cpu.pending_raise.code, 0xC0000005u);
            EXPECT_EQ(cpu.pending_raise.args[0], 1u) << "a write";
            EXPECT_EQ(cpu.rip, kBrk);
            EXPECT_EQ(cpu.gpr.get64(static_cast<u8>(RegIndex::RSP)), kNcStack - 8);
        }
        round_trip();
        {
            CpuState cpu;
            cpu.init_long_mode();
            cpu.rip = kExitCaller;
            cpu.gpr.set64(static_cast<u8>(RegIndex::RSP), kNcStack);
            ASSERT_EQ(run_image_from(runner, cache, cpu, 3), JitExecResult::Continue);
            ASSERT_FALSE(cpu.pending_raise.active);
            EXPECT_EQ(cpu.rip, kNcOut);
            EXPECT_EQ(cpu.gpr.get64(static_cast<u8>(RegIndex::RSP)), kNcStack - 8);
            EXPECT_EQ(m_memory->read_u64(kNcStack - 8).value_or(0), kExitCaller + 5);
        }
        round_trip();
    }
    timage::reset_for_test();
}

// Recursion deeper than the native frame budget (kNativeCallMaxFrames): past
// the floor the landing pad pushes nothing and the deep RETs find an older
// frame with the same return RIP or none; every return still reaches its
// architectural target, and the result is exact.
TEST_F(TranslationStoreTest, ImageNativeRecursionPastTheFrameBudget) {
    if (!JitCompiler::image_split_enabled()) GTEST_SKIP() << "VITREO_JIT_IMAGE_SPLIT=0";
    ScopedNativeCallret mode("1");
    ScopedLinking linking;
    ASSERT_TRUE(m_memory->map_region(0x20000, 0x10000, MemoryProtection::ReadWrite));
    constexpr GuestAddr kCaller = 0x3000, kCont = 0x3005, kF = 0x3200, kFTail = 0x3209;
    // f: dec ecx ; jz tail ; call f  |  tail: add eax,1 ; ret
    StoreSession session;
    timage::reset_for_test();
    build_image(session,
                {{kCaller, rel32(0xE8, kCaller, 5, kF)},
                 {kCont, cat({kMovRdxRax, rel32(0xE9, kCont + 3, 5, kNcOut)})},
                 {kF, cat({{0xFF, 0xC9, 0x74, 0x05}, rel32(0xE8, kF + 4, 5, kF)})},
                 {kFTail, {0x83, 0xC0, 0x01, 0xC3}}},
                0x74, "nc-recursion.tci");
    BlockCache cache;
    JitCompiler runner(*m_memory);
    runner.set_block_cache(&cache);
    constexpr u32 kDepth = 3 * kNativeCallMaxFrames / 2;
    CpuState cpu;
    cpu.init_long_mode();
    cpu.rip = kCaller;
    cpu.gpr.set64(static_cast<u8>(RegIndex::RSP), kNcStack);
    cpu.gpr.rcx = kDepth;
    cpu.gpr.rax = 0;
    // Hop budgets return to the dispatcher mid-recursion; it resumes.
    ASSERT_EQ(run_image_from(runner, cache, cpu, 256), JitExecResult::Continue);
    ASSERT_FALSE(cpu.pending_raise.active);
    EXPECT_EQ(cpu.rip, kNcOut);
    EXPECT_EQ(cpu.gpr.rcx, 0u);
    EXPECT_EQ(cpu.gpr.rax, kDepth);
    EXPECT_EQ(cpu.gpr.rdx, kDepth);
    EXPECT_EQ(cpu.gpr.get64(static_cast<u8>(RegIndex::RSP)), kNcStack);
    timage::reset_for_test();
}

// ---- Native CALL r/m in translation images ----------------------------------
// A CALL r/m is a BL to a per-site stub that pushes the landing pad's frame and
// then takes the ordinary indirect tail, so the callee's native RET returns to
// the continuation right after the BL (VITREO_JIT_NATIVE_ICALL). As above, a
// native return runs the never-published continuation block through the
// caller's in-image link (RDX = 42); a probing RET stops at the return address.
namespace {

struct ScopedEnvVar {
    ScopedEnvVar(const char* name, const char* value) : m_name(name) {
        if (const char* old = std::getenv(name)) {
            m_old = old;
            m_had = true;
        }
        ::setenv(name, value, 1);
    }
    ~ScopedEnvVar() {
        if (m_had) ::setenv(m_name, m_old.c_str(), 1);
        else ::unsetenv(m_name);
    }
    const char* m_name;
    std::string m_old;
    bool m_had = false;
};

const std::vector<u8> kCallRbx = {0xFF, 0xD3};      // call rbx (FF /2)
const std::vector<u8> kCallMemRsi = {0xFF, 0x16};   // call qword [rsi] (FF /2)

}  // namespace

TEST_F(TranslationStoreTest, ImageNativeIndirectCallRoundTrips) {
    if (!JitCompiler::image_split_enabled()) GTEST_SKIP() << "VITREO_JIT_IMAGE_SPLIT=0";
    constexpr GuestAddr kSlot = 0x21000;
    for (const char* icall : {"1", "0"}) {
        for (const bool mem_form : {false, true}) {
            SCOPED_TRACE(::testing::Message() << "VITREO_JIT_NATIVE_ICALL=" << icall
                                              << (mem_form ? " call [rsi]" : " call rbx"));
            ScopedNativeCallret mode("1");
            ScopedEnvVar icall_mode("VITREO_JIT_NATIVE_ICALL", icall);
            // With the shadow table the inline cache's BLR is the native call.
            ScopedEnvVar ic_call("VITREO_JIT_SHADOW_CALL_IND", icall);
            ScopedLinking linking;
            ASSERT_TRUE(m_memory->map_region(0x20000, 0x10000, MemoryProtection::ReadWrite));
            constexpr GuestAddr kCaller = 0x3000, kCont = 0x3002, kCallee = 0x3200;
            StoreSession session;
            timage::reset_for_test();
            build_image(session,
                        {{kCaller, mem_form ? kCallMemRsi : kCallRbx},
                         {kCont, cat({kMovRdxRax, rel32(0xE9, kCont + 3, 5, kNcOut)})},
                         {kCallee, cat({kMovEax42, kRet})}},
                        0x75, "nc-icall.tci");
            BlockCache cache;
            JitCompiler runner(*m_memory);
            runner.set_block_cache(&cache);
            // Publish the callee only, so the indirect tail's L1 probe hits it
            // and the continuation block stays unpublished.
            BasicBlock adopted;
            CompiledBlock* callee = runner.adopt_from_image(kCallee, true, adopted);
            ASSERT_NE(callee, nullptr);
            BasicBlock* cached = cache.insert(std::move(adopted));
            ASSERT_NE(cached, nullptr);
            runner.publish_adopted_block(*cached, *callee);
            ASSERT_NE(cache.lookup(kCallee), nullptr);  // seed the L1 slot
            ASSERT_TRUE(m_memory->write_bytes(kSlot, reinterpret_cast<const u8*>(&kCallee),
                                              sizeof(u64)));
            CpuState cpu;
            cpu.init_long_mode();
            cpu.rip = kCaller;
            cpu.gpr.set64(static_cast<u8>(RegIndex::RSP), kNcStack);
            cpu.gpr.set64(static_cast<u8>(RegIndex::RBX), kCallee);
            cpu.gpr.set64(static_cast<u8>(RegIndex::RSI), kSlot);
            cpu.gpr.rdx = 0;
            ASSERT_EQ(run_image_from(runner, cache, cpu), JitExecResult::Continue);
            ASSERT_FALSE(cpu.pending_raise.active);
            EXPECT_EQ(cpu.gpr.rax, 42u);
            EXPECT_EQ(m_memory->read_u64(kNcStack - 8).value_or(0), kCont);
            EXPECT_EQ(cpu.gpr.get64(static_cast<u8>(RegIndex::RSP)), kNcStack);
            if (icall[0] == '1') {
                EXPECT_EQ(cpu.gpr.rdx, 42u) << "the RET did not return natively";
                EXPECT_EQ(cpu.rip, kNcOut);
            } else {
                EXPECT_EQ(cpu.gpr.rdx, 0u);
                EXPECT_EQ(cpu.rip, kCont);
            }
            ASSERT_TRUE(m_memory->unmap_region(0x20000, 0x10000));
            timage::reset_for_test();
        }
    }
}

// The indirect tail misses (the callee was never published): the chain exits
// to the dispatcher at the callee with the stub's frame discarded, and every
// later step takes its ordinary path to the same architectural result.
TEST_F(TranslationStoreTest, ImageNativeIndirectCallMissDiscardsItsFrame) {
    if (!JitCompiler::image_split_enabled()) GTEST_SKIP() << "VITREO_JIT_IMAGE_SPLIT=0";
    ScopedNativeCallret mode("1");
    ScopedEnvVar icall_mode("VITREO_JIT_NATIVE_ICALL", "1");
    ScopedLinking linking;
    ASSERT_TRUE(m_memory->map_region(0x20000, 0x10000, MemoryProtection::ReadWrite));
    constexpr GuestAddr kCaller = 0x3000, kCont = 0x3002, kCallee = 0x3200;
    StoreSession session;
    timage::reset_for_test();
    build_image(session,
                {{kCaller, kCallRbx},
                 {kCont, cat({kMovRdxRax, rel32(0xE9, kCont + 3, 5, kNcOut)})},
                 {kCallee, cat({kMovEax42, kRet})}},
                0x76, "nc-icall-miss.tci");
    BlockCache cache;
    JitCompiler runner(*m_memory);
    runner.set_block_cache(&cache);
    CpuState cpu;
    cpu.init_long_mode();
    cpu.rip = kCaller;
    cpu.gpr.set64(static_cast<u8>(RegIndex::RSP), kNcStack);
    cpu.gpr.set64(static_cast<u8>(RegIndex::RBX), kCallee);
    cpu.gpr.rdx = 0;
    // caller (exits at the callee), callee (its RET probes and exits at the
    // return address), continuation.
    ASSERT_EQ(run_image_from(runner, cache, cpu, 4), JitExecResult::Continue);
    ASSERT_FALSE(cpu.pending_raise.active);
    EXPECT_EQ(cpu.rip, kNcOut);
    EXPECT_EQ(cpu.gpr.rax, 42u);
    EXPECT_EQ(cpu.gpr.rdx, 42u);
    EXPECT_EQ(cpu.gpr.get64(static_cast<u8>(RegIndex::RSP)), kNcStack);
    ASSERT_TRUE(m_memory->unmap_region(0x20000, 0x10000));
    timage::reset_for_test();
}

// A CALL r/m to an API thunk served in-chain resumes at its return address
// through the stub's frame (emit_native_ret_or_br16_from_state), so no frame
// is left on top. The enclosing activation shows it: outer CALLs middle
// (direct, native), middle does `call rbx` into the API and then RETs. That
// RET returns natively to the never-published outer continuation only if
// the API's frame is gone; a leftover frame would make it probe and stop at
// the outer return address.
TEST_F(TranslationStoreTest, ImageNativeIndirectCallToApiLeavesNoFrameOnTop) {
    if (!JitCompiler::image_split_enabled()) GTEST_SKIP() << "VITREO_JIT_IMAGE_SPLIT=0";
    struct Restore {
        ~Restore() { JitCompiler::set_inchain_thunks_codegen_for_test(-1); }
    } restore;
    JitCompiler::set_inchain_thunks_codegen_for_test(1);
    constexpr GuestAddr kThunk = 0x70000000u;
    for (const char* icall : {"1", "0"}) {
        SCOPED_TRACE(::testing::Message() << "VITREO_JIT_NATIVE_ICALL=" << icall);
        ScopedNativeCallret mode("1");
        ScopedEnvVar icall_mode("VITREO_JIT_NATIVE_ICALL", icall);
        ScopedLinking linking;
        ASSERT_TRUE(m_memory->map_region(0x20000, 0x10000, MemoryProtection::ReadWrite));
        constexpr GuestAddr kOuter = 0x3000, kOuterCont = 0x3005, kMid = 0x3200,
                            kMidCont = 0x3202;
        StoreSession session;
        timage::reset_for_test();
        build_image(session,
                    {{kOuter, rel32(0xE8, kOuter, 5, kMid)},
                     {kOuterCont, cat({kMovRdxRax, rel32(0xE9, kOuterCont + 3, 5, kNcOut)})},
                     {kMid, kCallRbx},
                     {kMidCont, kRet}},
                    0x77, "nc-icall-api.tci");
        BlockCache cache;
        JitCompiler runner(*m_memory);
        runner.set_block_cache(&cache);
        // The thunk region is part of a stored translation's key and the
        // builder had none: adopt first, then give the runner the region its
        // API tail tests at run time. The middle's continuation is published
        // (a crossing resumes only into a published block); the outer's is not.
        for (const GuestAddr addr : {kOuter, kMidCont}) {
            BasicBlock adopted;
            CompiledBlock* cb = runner.adopt_from_image(addr, true, adopted);
            ASSERT_NE(cb, nullptr);
            BasicBlock* cached = cache.insert(std::move(adopted));
            ASSERT_NE(cached, nullptr);
            runner.publish_adopted_block(*cached, *cb);
        }
        struct alignas(8) SlotMap {
            u64 count{1};
            u8 eligible{1};
        } slots;
        runner.set_thunk_region(kThunk, kThunk + (1u << kInChainSlotShift));
        runner.set_inchain_slot_map(reinterpret_cast<const u8*>(&slots));
        struct Served {
            GuestMemory* memory;
            u32 calls;
        } served{m_memory.get(), 0};
        // The export: RAX = 42, then the thunk's RET (Intel SDM RET: RIP :=
        // [RSP], RSP += 8).
        const auto hook = [](CpuState& current, void* raw) {
            auto* s = static_cast<Served*>(raw);
            ++s->calls;
            const u64 rsp = current.gpr.get64(static_cast<u8>(RegIndex::RSP));
            current.gpr.rax = 42;
            current.rip = s->memory->read_u64(rsp).value_or(0);
            current.gpr.set64(static_cast<u8>(RegIndex::RSP), rsp + 8);
            return InChainThunkResult::Returned;
        };
        JitCompiler::InChainScope crossing(&runner, hook, &served);
        CpuState cpu;
        cpu.init_long_mode();
        cpu.rip = kOuter;
        cpu.gpr.set64(static_cast<u8>(RegIndex::RSP), kNcStack);
        cpu.gpr.set64(static_cast<u8>(RegIndex::RBX), kThunk);
        cpu.gpr.rdx = 0;
        ASSERT_EQ(run_image_from(runner, cache, cpu), JitExecResult::Continue);
        ASSERT_FALSE(cpu.pending_raise.active);
        EXPECT_EQ(served.calls, 1u);
        EXPECT_EQ(cpu.gpr.rax, 42u);
        EXPECT_EQ(cpu.gpr.get64(static_cast<u8>(RegIndex::RSP)), kNcStack);
        EXPECT_EQ(cpu.gpr.rdx, 42u) << "the middle's RET did not return natively";
        EXPECT_EQ(cpu.rip, kNcOut);
        ASSERT_TRUE(m_memory->unmap_region(0x20000, 0x10000));
        timage::reset_for_test();
    }
}

// ---- Host helpers in translation images -------------------------------------
// An image is shared by every process, so a block that calls a host helper
// used to be declined (a relocation: ASLR moves the binary). The call now goes
// through JitContext::host_helpers by stable ID (jit_host_helpers.def), and
// the image is stamped with host_helper_list_hash(): it survives vitreo
// rebuilds, and an image of another helper list or ABI is refused.
TEST_F(TranslationStoreTest, ImageBlockCallingAHostHelperIsAcceptedAndRuns) {
    if (!JitCompiler::image_split_enabled()) GTEST_SKIP() << "VITREO_JIT_IMAGE_SPLIT=0";
    ScopedLinking linking;
    ASSERT_TRUE(m_memory->map_region(0x20000, 0x10000, MemoryProtection::ReadWrite));
    constexpr GuestAddr kBlock = 0x3000;
    // div rcx ; jmp kNcOut   (Intel SDM DIV: #DE on a zero divisor)
    const std::vector<u8> code = cat({{0x48, 0xF7, 0xF1}, rel32(0xE9, kBlock + 3, 5, kNcOut)});
    StoreSession session;
    timage::reset_for_test();
    const auto blocks = build_image(session, {{kBlock, code}}, 0x7B, "host-helper.tci");
    ASSERT_EQ(blocks.size(), 1u);
    // The helper is loaded from the context's table by ID: no host immediate.
    u32 table_loads = 0;
    for (u32 id = 0; id < kHostHelperCount; ++id) {
        const u32 w = arm64::ldr_x_uoff(16, REG_JIT_CTX, (JIT_CTX_OFF_HOST_HELPERS >> 3) + id);
        table_loads += static_cast<u32>(std::count(blocks[0].emission.words.begin(),
                                                   blocks[0].emission.words.end(), w));
    }
    EXPECT_GE(table_loads, 1u) << "the helper is not called through host_helpers";
    BlockCache cache;
    JitCompiler runner(*m_memory);
    runner.set_block_cache(&cache);
    {
        CpuState cpu;
        cpu.init_long_mode();
        cpu.rip = kBlock;
        cpu.gpr.set64(static_cast<u8>(RegIndex::RSP), kNcStack);
        cpu.gpr.rax = 100;
        cpu.gpr.rdx = 0;
        cpu.gpr.rcx = 7;
        ASSERT_EQ(run_image_from(runner, cache, cpu), JitExecResult::Continue);
        ASSERT_FALSE(cpu.pending_raise.active);
        EXPECT_EQ(cpu.gpr.rax, 14u);
        EXPECT_EQ(cpu.gpr.rdx, 2u);
        EXPECT_EQ(cpu.rip, kNcOut);
    }
    {
        CpuState cpu;
        cpu.init_long_mode();
        cpu.rip = kBlock;
        cpu.gpr.set64(static_cast<u8>(RegIndex::RSP), kNcStack);
        cpu.gpr.rax = 100;
        cpu.gpr.rdx = 0;
        cpu.gpr.rcx = 0;
        ASSERT_EQ(run_image_from(runner, cache, cpu), JitExecResult::Continue);
        ASSERT_TRUE(cpu.pending_raise.active) << "the divide helper did not raise";
        EXPECT_EQ(cpu.pending_raise.code, 0xC0000094u);  // STATUS_INTEGER_DIVIDE_BY_ZERO
        EXPECT_EQ(cpu.rip, kBlock);
        EXPECT_EQ(cpu.gpr.rax, 100u);
    }
    runner.set_block_cache(nullptr);

    // A binary whose helper list (or helper ABI) differs refuses the image.
    struct Restore {
        ~Restore() { set_host_helper_list_hash_for_test(0); }
    } restore;
    timage::reset_for_test();
    set_host_helper_list_hash_for_test(0x5EEDF00Du);
    std::string error;
    EXPECT_EQ(timage::load_image(session.root() + "/host-helper.tci",
                                 TranslationStore::mac_key_for_images(), error),
              nullptr);
    EXPECT_EQ(error, "built against another host helper list");
    ASSERT_TRUE(m_memory->unmap_region(0x20000, 0x10000));
    timage::reset_for_test();
}

// An image block with an interpreter delegate is shared too: the delegate
// names its instruction by guest RIP (jit_interpret_step decodes it from the
// image's clean bytes) instead of baking this process's decoded array.
// ROL r/m32, imm8 (imm != 1) is delegated in a 64-bit block (its OF follows
// the by-CL rule only the interpreter models; test_jit_x64_inline_mem.cpp).
TEST_F(TranslationStoreTest, ImageBlockWithADelegateIsAcceptedAndRuns) {
    if (!JitCompiler::image_split_enabled()) GTEST_SKIP() << "VITREO_JIT_IMAGE_SPLIT=0";
    ScopedLinking linking;
    ASSERT_TRUE(m_memory->map_region(0x20000, 0x10000, MemoryProtection::ReadWrite));
    constexpr GuestAddr kBlock = 0x3000, kData = 0x21000;
    // rol dword [rbx], 3 ; jmp kNcOut
    const std::vector<u8> code = cat({{0xC1, 0x03, 0x03}, rel32(0xE9, kBlock + 3, 5, kNcOut)});
    StoreSession session;
    timage::reset_for_test();
    const auto blocks = build_image(session, {{kBlock, code}}, 0x7C, "delegate.tci");
    ASSERT_EQ(blocks.size(), 1u);
    const auto& words = blocks[0].emission.words;
    const u32 step = arm64::ldr_x_uoff(16, REG_JIT_CTX, JIT_CTX_OFF_INTERP_STEP >> 3);
    const u32 decoded = arm64::ldr_x_uoff(16, REG_JIT_CTX, JIT_CTX_OFF_INTERP_DECODED >> 3);
    EXPECT_EQ(std::find(words.begin(), words.end(), decoded), words.end())
        << "an image baked the decoded-array delegate";
    const bool delegated = std::find(words.begin(), words.end(), step) != words.end();
    SCOPED_TRACE(delegated ? "delegated by RIP" : "lowered natively in this tier");
    ASSERT_TRUE(m_memory->write_u32(kData, 0x80000001u).is_ok());
    BlockCache cache;
    JitCompiler runner(*m_memory);
    runner.set_block_cache(&cache);
    CpuState cpu;
    cpu.init_long_mode();
    cpu.rip = kBlock;
    cpu.gpr.set64(static_cast<u8>(RegIndex::RSP), kNcStack);
    cpu.gpr.set64(static_cast<u8>(RegIndex::RBX), kData);
    ASSERT_EQ(run_image_from(runner, cache, cpu), JitExecResult::Continue);
    ASSERT_FALSE(cpu.pending_raise.active);
    EXPECT_EQ(cpu.rip, kNcOut);
    EXPECT_EQ(m_memory->read_u32(kData).value_or(0), 0x0000000Cu);  // 0x80000001 rol 3
    runner.set_block_cache(nullptr);
    ASSERT_TRUE(m_memory->unmap_region(0x20000, 0x10000));
    timage::reset_for_test();
}

// ---- MSVC volatile metadata in translation images ---------------------------
// On the linear64 model production x64 guests run on, a signed-image scalar
// access its module's volatile metadata covers and does not list is emitted
// unordered (plain register-offset LDR/STR behind a host-page guard); a listed
// one, or any access with the metadata absent or VITREO_JIT_VOLATILE_METADATA=0,
// keeps x86-TSO acquire/release (LDAPR/STLR). Every form computes the same.
namespace {

bool is_ldapr_or_ldar(u32 w) {
    return (w & 0x3FFFFC00u) == 0x38BFC000u ||  // LDAPR{B,H,W,X}
           (w & 0x3FFFFC00u) == 0x08DFFC00u;    // LDAR{B,H,W,X}
}
bool is_stlr(u32 w) { return (w & 0x3FFFFC00u) == 0x089FFC00u; }
bool is_ldr_reg(u32 w) { return (w & 0x3FE0FC00u) == 0x38606800u; }  // LDR{B,H,W,X} [Xn,Xm]
bool is_str_reg(u32 w) { return (w & 0x3FE0FC00u) == 0x38206800u; }  // STR{B,H,W,X} [Xn,Xm]

class VolatileMetadataImageTest : public vitreo::cpu::jit::test::JitLinear64Test {
protected:
    static constexpr GuestAddr kModuleEnd = kCode64 + 0x4000;

    void register_module(std::vector<u32> listed) {
        VolatileMetadataModule mod;
        mod.base = kCode64;
        mod.end = kModuleEnd;
        mod.ranges = {{0, 0x4000}};
        std::sort(listed.begin(), listed.end());
        mod.accesses = std::move(listed);
        m_memory->volatile_metadata().register_module(std::move(mod));
    }

    /// Writes @p code at kCode64, runs @p after_write (the loader's
    /// registration point), compiles it for an image, builds, writes and
    /// loads the image, warms a runner the way the dispatcher does (a plain
    /// compile publishes the process-local helpers the image's memory forms
    /// use) and returns the emission. Same shape as
    /// JitLinear64Test.SignedImageCrossingsUseGuardWithoutRepeatedFaults.
    JitCompiler::ImageBlockInput build(const std::vector<u8>& code, u64 id,
                                       const std::function<void()>& after_write) {
        timage::reset_for_test();
        EXPECT_TRUE(m_memory->protect_region(kCode64, 0x4000, MemoryProtection::ReadWrite));
        EXPECT_TRUE(m_memory->write_bytes(kCode64, code.data(), code.size()));
        EXPECT_TRUE(m_memory->protect_region(kCode64, 0x4000, MemoryProtection::ReadExecute));
        m_memory->images().register_image(GuestImageIdentity{kCode64, kModuleEnd, id, kCode64});
        if (after_write) after_write();
        {
            // The process-wide helper pages exist before the first image is
            // built (in a process, the dispatcher has compiled long before).
            JitCompiler first(*m_memory);
            BasicBlock warm = build64(code);
            EXPECT_NE(first.compile(warm), nullptr);
        }
        JitCompiler builder(*m_memory);
        std::vector<JitCompiler::ImageBlockInput> blocks(1);
        blocks[0].addr = kCode64;
        BasicBlock block = build64(code);
        EXPECT_TRUE(builder.compile_for_image(block, blocks[0].emission))
            << builder.m_image_decline;
        blocks[0].guest_bytes = code;
        timage::TableHeader header{};
        header.is_64bit = 1;
        header.image_base = kCode64;
        header.image_id = id;
        header.image_size = kModuleEnd - kCode64;
        builder.image_identity(true, header.cfg_hash, header.pin_layout, header.ir_policy,
                               header.flags);
        std::vector<u8> bytes, tables;
        EXPECT_TRUE(JitCompiler::build_image_payload(blocks, header, bytes, tables));
        char path[] = "/tmp/vitreo-volatile-image.XXXXXX";
        const int fd = ::mkstemp(path);
        EXPECT_GE(fd, 0);
        if (fd >= 0) ::close(fd);
        constexpr u8 key[16]{};
        std::string error;
        EXPECT_TRUE(timage::write_image(path, bytes, tables, key, error)) << error;
        EXPECT_NE(timage::load_image(path, key, error), nullptr) << error;
        ::unlink(path);
        m_jit = std::make_unique<JitCompiler>(*m_memory);
        m_jit->set_block_cache(m_cache.get());
        BasicBlock warm = build64(code);
        EXPECT_NE(m_jit->compile(warm), nullptr);
        return blocks[0];
    }

    /// Adopts the image block at kCode64 and runs it once.
    JitExecResult run(CpuState& cpu) {
        BasicBlock adopted;
        CompiledBlock* cb = m_jit->adopt_from_image(kCode64, true, adopted);
        EXPECT_NE(cb, nullptr);
        if (cb == nullptr) return JitExecResult::Unsupported;
        return test::execute_like_dispatcher(*m_jit, *cb, cpu);
    }
};

}  // namespace

TEST_F(VolatileMetadataImageTest, RelaxesOnlyUnlistedAccesses) {
    constexpr GuestAddr kLoad = kCode64, kStore = kCode64 + 5;
    constexpr GuestAddr kOut = kData64 + 0x10;
    // mov eax,[rbx] ; add eax,1 ; mov [rcx],eax ; jmp kCode64+0x100
    const std::vector<u8> code = {0x8B, 0x03, 0x83, 0xC0, 0x01, 0x89, 0x01,
                                  0xE9, 0xF4, 0x00, 0x00, 0x00};
    struct Mode { const char* name; const char* sw; std::vector<u32> listed; bool meta;
                  bool load_relaxed; bool store_relaxed; };
    const std::vector<Mode> modes = {
        {"switch off", "0", {}, true, false, false},
        {"unlisted", "1", {}, true, true, true},
        {"load listed", "1", {static_cast<u32>(kLoad - kCode64)}, true, false, true},
        {"store listed", "1", {static_cast<u32>(kStore - kCode64)}, true, true, false},
        {"no metadata", "1", {}, false, false, false},
    };
    u64 id = 0x7A;
    for (const Mode& mode : modes) {
        SCOPED_TRACE(mode.name);
        ScopedEnvVar sw("VITREO_JIT_VOLATILE_METADATA", mode.sw);
        ScopedLinking linking;
        const auto block = build(code, ++id, [&] {
            if (mode.meta) register_module(mode.listed);
        });
        const usize hot = block.emission.hot_end_pos;
        u32 ordered_loads = 0, ordered_stores = 0, plain_loads = 0, plain_stores = 0;
        for (usize i = 0; i < hot; ++i) {
            const u32 w = block.emission.words[i];
            ordered_loads += is_ldapr_or_ldar(w);
            ordered_stores += is_stlr(w);
            // The check-map byte load is LDRB [Xmap, X3]: count only W/X.
            plain_loads += is_ldr_reg(w) && (w >> 30) >= 2;
            plain_stores += is_str_reg(w) && (w >> 30) >= 2;
        }
        EXPECT_EQ(ordered_loads, mode.load_relaxed ? 0u : 1u);
        EXPECT_EQ(plain_loads, mode.load_relaxed ? 1u : 0u);
        EXPECT_EQ(ordered_stores, mode.store_relaxed ? 0u : 1u);
        EXPECT_EQ(plain_stores, mode.store_relaxed ? 1u : 0u);

        ASSERT_TRUE(m_memory->write_u32(kData64, 41).is_ok());
        ASSERT_TRUE(m_memory->write_u32(kOut, 0).is_ok());
        CpuState cpu = cpu64(kData64);
        cpu.gpr.set64(static_cast<u8>(RegIndex::RCX), kOut);
        EXPECT_EQ(run(cpu), JitExecResult::Continue);
        ASSERT_FALSE(cpu.pending_raise.active);
        EXPECT_EQ(m_memory->read_u32(kOut).value_or(0), 42u);
        EXPECT_EQ(cpu.rip, kCode64 + 0x100);
        m_memory->volatile_metadata().unregister_overlapping(kCode64, 0x4000);
        timage::reset_for_test();
    }
}

// A relaxed access straddling a 16 KiB host page still takes the checked
// path (the guard tests the page bit) and reads both pages' bytes.
TEST_F(VolatileMetadataImageTest, RelaxedAccessAcrossAHostPage) {
    ScopedEnvVar sw("VITREO_JIT_VOLATILE_METADATA", "1");
    ScopedLinking linking;
    // mov rax,[rbx] ; jmp kCode64+0x100
    const std::vector<u8> code = {0x48, 0x8B, 0x03, 0xE9, 0xF8, 0x00, 0x00, 0x00};
    const auto block = build(code, 0x90, [&] { register_module({}); });
    u32 plain = 0;
    for (usize i = 0; i < block.emission.hot_end_pos; ++i) {
        plain += (block.emission.words[i] & 0xFFE0FC00u) == 0xF8606800u;  // LDR Xt,[Xn,Xm]
    }
    EXPECT_EQ(plain, 1u) << "the load was not relaxed";
    constexpr GuestAddr kEdge = kData64 + 0x4000 - 4;  // straddles into kData64 + 0x4000
    ASSERT_TRUE(m_memory->map_region(kData64 + 0x4000, 0x4000, MemoryProtection::ReadWrite));
    const u64 value = 0x1122334455667788ull;
    ASSERT_TRUE(m_memory->write_bytes(kEdge, reinterpret_cast<const u8*>(&value), 8));
    for (const GuestAddr ea : {kEdge, kData64 + 0x20}) {
        SCOPED_TRACE(ea == kEdge ? "straddling" : "inside a page");
        if (ea != kEdge) ASSERT_TRUE(m_memory->write_u64(ea, value).is_ok());
        CpuState cpu = cpu64(ea);
        EXPECT_EQ(run(cpu), JitExecResult::Continue);
        ASSERT_FALSE(cpu.pending_raise.active);
        EXPECT_EQ(cpu.gpr.rax, value);
    }
    // Faults stay precise: a relaxed load from a no-access page, or one
    // straddling into it, raises the access violation at the instruction.
    constexpr GuestAddr kDenied = kData64 + 0x8000;
    ASSERT_TRUE(m_memory->map_region(kDenied, 0x4000, MemoryProtection::None));
    for (const GuestAddr ea : {kDenied + 8, kDenied - 4}) {
        SCOPED_TRACE(ea == kDenied + 8 ? "no-access page" : "straddling into it");
        CpuState cpu = cpu64(ea);
        cpu.gpr.rax = 7;
        EXPECT_EQ(run(cpu), JitExecResult::Continue);
        ASSERT_TRUE(cpu.pending_raise.active);
        EXPECT_EQ(cpu.pending_raise.code, 0xC0000005u);
        EXPECT_EQ(cpu.rip, kCode64);
        EXPECT_EQ(cpu.pending_raise.args[0], 0u);
        EXPECT_EQ(cpu.pending_raise.args[1], ea < kDenied ? kDenied : ea);
        EXPECT_EQ(cpu.gpr.rax, 7u);
    }
    m_memory->volatile_metadata().unregister_overlapping(kCode64, 0x4000);
    timage::reset_for_test();
}

// VITREO_JIT_CALL_CONT_INLINE vs the translation store. A store hit runs
// finalize_code() before compile_reset_emit_state(), so it must first drop the
// inline CALL continuations the previous fresh compile on that thread left
// behind. Otherwise they are filed as fail-closed sites at those word offsets
// of the adopted block, and the next link-generation bump writes `B stub` into
// unrelated code (a SIGILL inside the JIT arena).
//   outer: call f ; mov rdx,rax ; add rdx,1 ; jmp x      f: mov eax,7 ; ret
TEST_F(StoreOnlyAdoptionTest, StoreHitDoesNotInheritInlineContinuationSites) {
    using vitreo::cpu::jit::test::ScopedEnvironmentFlag;
    ScopedEnvironmentFlag native{"VITREO_JIT_NATIVE_CALLRET", "1"};
    ScopedEnvironmentFlag arena{"VITREO_JIT_NATIVE_CALLRET_ARENA", "1"};
    ScopedEnvironmentFlag shadow{"VITREO_JIT_SHADOW_RET", "1"};
    ScopedEnvironmentFlag rspidx{"VITREO_JIT_SHADOW_RSPIDX", "1"};
    ScopedEnvironmentFlag cont{"VITREO_JIT_CALL_CONT_INLINE", "1"};
    ScopedEnvironmentFlag callee{"VITREO_JIT_CALLEE_INLINE", "0"};
    struct LinkOn {
        LinkOn() { JitCompiler::enable_jit_link(); }
        ~LinkOn() { JitCompiler::disable_jit_link(); }
    } link;
    if (!JitCompiler::link_edge_enabled(JitCompiler::LinkEdge::CallRel)) {
        GTEST_SKIP() << "CALL rel direct links are disabled";
    }
    StoreSession session;
    // INT3 everywhere else, so a continuation segment ends at its JMP.
    place(kCode64, std::vector<u8>(kImageSize, 0xCC));
    const GuestAddr outer = kCode64, f = kCode64 + 0x200, x = kCode64 + 0x300;
    const GuestAddr alu = kCode64 + 0x800;
    const auto rel5 = [](u8 op, GuestAddr at, GuestAddr to) {
        const i32 d = static_cast<i32>(static_cast<i64>(to) - static_cast<i64>(at + 5));
        return std::vector<u8>{op, static_cast<u8>(d), static_cast<u8>(d >> 8),
                               static_cast<u8>(d >> 16), static_cast<u8>(d >> 24)};
    };
    std::vector<u8> outer_code = rel5(0xE8, outer, f);
    const std::vector<u8> cont_body = {0x48, 0x89, 0xC2, 0x48, 0x83, 0xC2, 0x01};
    outer_code.insert(outer_code.end(), cont_body.begin(), cont_body.end());
    const std::vector<u8> jmp_x = rel5(0xE9, outer + outer_code.size(), x);
    outer_code.insert(outer_code.end(), jmp_x.begin(), jmp_x.end());
    place(outer, outer_code);
    place(f, {0xB8, 0x07, 0x00, 0x00, 0x00, 0xC3});
    place(alu, kAluJmp);
    const GuestAddr alu_stop = alu + kAluJmp.size() + 0x100;
    ASSERT_TRUE(session.open());
    {
        // Process 1 stores the ALU block (same configuration as process 2).
        JitCompiler jit(*m_memory);
        BasicBlock b = decode(alu);
        ASSERT_NE(jit.compile(b), nullptr);
        ASSERT_EQ(tstats::count(Event::Produced), 1u);
    }

    session.new_process();
    ASSERT_TRUE(session.open());
    JitCompiler jit(*m_memory);
    BlockCache cache;
    cache.bind_guest_memory(m_memory.get());
    jit.set_block_cache(&cache);
    const auto compile_publish = [&](GuestAddr at) -> CompiledBlock* {
        BasicBlock* cached = cache.insert(decode(at));
        if (cached == nullptr) return nullptr;
        CompiledBlock* cb = jit.compile(*cached);
        if (cb != nullptr) jit.publish_compiled_block(*cached, *cb);
        return cb;
    };
    ASSERT_NE(compile_publish(f), nullptr);
    const u64 produced_before = tstats::count(Event::Produced);
    const u64 filed_before = JitCompiler::inline_cont_registered_for_test();
    CompiledBlock* outer_cb = compile_publish(outer);
    ASSERT_NE(outer_cb, nullptr);
    // compile() hands out a pointer into a vector the next compile may
    // reallocate: keep a copy of the outer block's entry.
    CompiledBlock outer_entry = *outer_cb;
    const u64 filed = JitCompiler::inline_cont_registered_for_test();
    ASSERT_EQ(filed, filed_before + 1) << "the continuation was not compiled inline";
    EXPECT_EQ(tstats::count(Event::Produced), produced_before + 1);

    // A store hit on the same compiler, right after that compile.
    BasicBlock* alu_cached = cache.insert(decode(alu));
    ASSERT_NE(alu_cached, nullptr);
    CompiledBlock* alu_cb = jit.compile(*alu_cached);
    ASSERT_NE(alu_cb, nullptr);
    ASSERT_EQ(outcome_count(TranslationOutcome::StoreHit), 1u);
    EXPECT_EQ(JitCompiler::inline_cont_registered_for_test(), filed)
        << "the store hit filed the previous compile's inline continuations";
    CompiledBlock alu_entry = *alu_cb;
    jit.publish_compiled_block(*alu_cached, *alu_cb);

    // Every filed continuation fails closed; the adopted block must not move.
    JitCompiler::bump_link_generation_for_test();
    for (u64 k = 0; k < 3; ++k) {
        run_and_compare(jit, alu_entry, seeded(alu, k), alu_stop, "adopted after bump");
    }
    // The outer block still runs correctly: its failed-closed continuation
    // exits to the dispatcher at outer+5, which compiles and runs it there.
    CpuState cpu = cpu64(0);
    cpu.rip = outer;
    cpu.gpr.rsp = kData64 + 0x2000;
    for (int hop = 0; hop < 4 && cpu.rip != x; ++hop) {
        CompiledBlock entry = outer_entry;
        if (hop > 0) {
            ASSERT_EQ(cpu.rip, outer + 5) << "hop " << hop;
            CompiledBlock* next = compile_publish(cpu.rip);
            ASSERT_NE(next, nullptr);
            entry = *next;
        }
        ASSERT_EQ(vitreo::cpu::jit::test::execute_like_dispatcher(jit, entry, cpu),
                  JitExecResult::Continue);
    }
    EXPECT_EQ(cpu.gpr.rax, 7u);
    EXPECT_EQ(cpu.gpr.rdx, 8u);
    EXPECT_EQ(cpu.rip, x);
}

// A trace that holds the code after a CALL, or the called function as well, is
// stored with the bytes of every part. Another process adopts it whole, a
// write to a part retires that part, and other bytes in any part are a miss.
//   outer: call f ; mov rdx,rax ; add rdx,1 ; jmp x      f: mov eax,7 ; ret
TEST_P(StoreOnlyKindsTest, AdoptsATraceWithTheCodeAroundItsCall) {
    using vitreo::cpu::jit::test::ScopedEnvironmentFlag;
    ScopedEnvironmentFlag native{"VITREO_JIT_NATIVE_CALLRET", "1"};
    ScopedEnvironmentFlag arena{"VITREO_JIT_NATIVE_CALLRET_ARENA", "1"};
    ScopedEnvironmentFlag shadow{"VITREO_JIT_SHADOW_RET", "1"};
    ScopedEnvironmentFlag rspidx{"VITREO_JIT_SHADOW_RSPIDX", "1"};
    ScopedEnvironmentFlag cont{"VITREO_JIT_CALL_CONT_INLINE", "1"};
    struct LinkOn {
        LinkOn() { JitCompiler::enable_jit_link(); }
        ~LinkOn() { JitCompiler::disable_jit_link(); }
    } link;
    if (!JitCompiler::link_edge_enabled(JitCompiler::LinkEdge::CallRel)) {
        GTEST_SKIP() << "CALL rel direct links are disabled";
    }
    const GuestAddr outer = kCode64, f = kCode64 + 0x1200, x = kCode64 + 0x300;
    const auto rel5 = [](u8 op, GuestAddr at, GuestAddr to) {
        const i32 d = static_cast<i32>(static_cast<i64>(to) - static_cast<i64>(at + 5));
        return std::vector<u8>{op, static_cast<u8>(d), static_cast<u8>(d >> 8),
                               static_cast<u8>(d >> 16), static_cast<u8>(d >> 24)};
    };
    // Unpacked code starts at tier 0, which takes no function in.
    std::optional<IrTierThreshold> optimized;
    if (GetParam() != 0) optimized.emplace(0);
    for (const bool function_too : {false, true}) {
        SCOPED_TRACE(function_too ? "with the function" : "without the function");
        ScopedEnvironmentFlag callee{"VITREO_JIT_CALLEE_INLINE", function_too ? "1" : "0"};
        StoreSession session;
        ASSERT_TRUE(m_memory->protect_region(kCode64, kImageSize,
                                             MemoryProtection::ReadWriteExecute));
        place(kCode64, std::vector<u8>(kImageSize, 0xCC));
        place(outer, rel5(0xE8, outer, f));
        const auto place_rest = [&](u8 imm) {
            place(outer + 5, {0x48, 0x89, 0xC2, 0x48, 0x83, 0xC2, imm});
            place(outer + 12, rel5(0xE9, outer + 12, x));
        };
        place_rest(1);
        place(f, {0xB8, 0x07, 0x00, 0x00, 0x00, 0xC3});

        const u64 parts = function_too ? 2 : 1;
        const auto process = [&](u64 hits, u64 rax, u64 rdx, GuestAddr write) {
            session.new_process();
            ASSERT_TRUE(session.open());
            JitCompiler jit(*m_memory);
            BlockCache cache;
            cache.bind_guest_memory(m_memory.get());
            jit.set_block_cache(&cache);
            CompiledBlock entry;
            const u64 filed = JitCompiler::inline_cont_registered_for_test();
            for (const GuestAddr at : {f, outer}) {
                BasicBlock* cached = cache.insert(decode(at));
                ASSERT_NE(cached, nullptr);
                CompiledBlock* cb = jit.compile(*cached);
                ASSERT_NE(cb, nullptr);
                jit.publish_compiled_block(*cached, *cb);
                entry = vitreo::cpu::jit::compiled_from_cache(*cached);
            }
            EXPECT_EQ(outcome_count(TranslationOutcome::StoreHit), hits);
            EXPECT_EQ(JitCompiler::inline_cont_registered_for_test(), filed + parts);
            CpuState cpu = cpu64(0);
            cpu.rip = outer;
            cpu.gpr.rsp = kData64 + 0x2000;
            ASSERT_EQ(vitreo::cpu::jit::test::execute_like_dispatcher(jit, entry, cpu),
                      JitExecResult::Continue);
            EXPECT_EQ(cpu.rip, x);
            EXPECT_EQ(cpu.gpr.rax, rax);
            EXPECT_EQ(cpu.gpr.rdx, rdx);
            if (write == 0) return;
            const usize live = JitCompiler::inline_cont_live_for_test();
            const u8 was = m_memory->read_u8(write).value();
            ASSERT_TRUE(m_memory->write_u8(write, was ^ 1));
            ASSERT_TRUE(m_memory->write_u8(write, was));
            // In this process's trace and in those of the ones before it.
            EXPECT_LT(JitCompiler::inline_cont_live_for_test(), live);
            cpu = cpu64(0);
            cpu.rip = outer;
            cpu.gpr.rsp = kData64 + 0x2000;
            ASSERT_EQ(vitreo::cpu::jit::test::execute_like_dispatcher(jit, entry, cpu),
                      JitExecResult::Continue);
            EXPECT_NE(cpu.rip, x) << "the retired part ran";
            // As a new process loads it.
            place(f, {0xB8, 0x07, 0x00, 0x00, 0x00, 0xC3});
        };
        process(0, 7, 8, 0);
        process(2, 7, 8, 0);
        process(2, 7, 8, outer + 6);
        process(2, 7, 8, 0);
        place_rest(2);
        process(1, 7, 9, 0);  // f only
        place_rest(1);
        place(f, {0xB8, 0x05, 0x00, 0x00, 0x00, 0xC3});
        process(function_too ? 0 : 1, 5, 6, 0);
    }
}
