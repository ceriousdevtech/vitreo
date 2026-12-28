// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_decode_memo.cpp
/// @brief Process-wide decoded-block memo: cross-thread sharing, budget, and
///        self-modified-code invalidation.
///
/// A memo entry must hold a strong reference. `publish_compiled` releases the
/// IR of a FULLY-NATIVE block, so an entry with only a weak reference expires
/// the instant the first thread finishes compiling, and every other guest
/// thread decodes again from scratch: `decode_basic_block` is then 30.5% of the
/// execution loop in a program with 40 threads.
/// `MemoHitsAfterFullyNativePublishOnAnotherThread` fails without the strong
/// reference.

#include <gtest/gtest.h>

#include <atomic>
#include <thread>
#include <vector>

#include "core/cpu/decode/guest_mapped_reader.hpp"
#include "core/cpu/jit/jit_compiler.hpp"
#include "core/memory/guest_memory.hpp"
#include "runtime/execution/block_decoder.hpp"
#include <vitreo/hash.hpp>

using namespace vitreo;
using namespace vitreo::cpu;
using namespace vitreo::cli;

namespace {

constexpr GuestAddr kBase = 0x140200000;

/// `xor eax,eax ; ret` -- decodes to two instructions and compiles fully
/// native, which is exactly the class of block a weak reference would lose.
const std::vector<u8> kNativeBlock = {0x31, 0xC0, 0xC3};

class DecodeMemoTest : public ::testing::Test {
protected:
    void SetUp() override {
        reset_decode_memo();
        ASSERT_TRUE(m_memory.map_region(kBase, 0x1000,
                                        MemoryProtection::ReadWriteExecute));
    }
    void TearDown() override {
        set_decode_memo_out_of_sight(false);
        reset_decode_memo();
    }

    void write(GuestAddr addr, const std::vector<u8>& bytes) {
        ASSERT_TRUE(m_memory.write_bytes(addr, bytes.data(), bytes.size()));
    }

    GuestMemory m_memory;
};

/// Release the block's IR exactly as publish_compiled does for a block whose
/// every instruction got a native lowering.
void publish_fully_native(jit::BasicBlock& block) {
    jit::CompiledBlock compiled;
    compiled.guest_addr = block.start_addr;
    compiled.guest_size = block.byte_length;
    compiled.native_insns = block.instruction_count;
    jit::publish_compiled(block, compiled);
}

}  // namespace

// After a fully-native publish drops the compiling thread's IR, a second thread
// decoding the same address must still HIT the memo and receive the same array,
// not decode it again.
TEST_F(DecodeMemoTest, MemoHitsAfterFullyNativePublishOnAnotherThread) {
    write(kBase, kNativeBlock);

    auto first = decode_basic_block(m_memory, kBase, true);
    ASSERT_EQ(first.instruction_count, 2u);
    const DecodedInstruction* shared_array = first.instructions.data();
    ASSERT_NE(shared_array, nullptr);

    // This is what makes a weak reference expire.
    publish_fully_native(first);
    EXPECT_EQ(first.instructions.data(), nullptr);

    const auto before = decode_memo_stats();

    const DecodedInstruction* seen = nullptr;
    u32 count = 0;
    std::thread other([&] {
        auto second = decode_basic_block(m_memory, kBase, true);
        seen = second.instructions.data();
        count = second.instruction_count;
    });
    other.join();

    const auto after = decode_memo_stats();
    EXPECT_EQ(count, 2u);
    EXPECT_EQ(seen, shared_array)
        << "second thread re-decoded instead of reusing the memoized array";
    EXPECT_EQ(after.hits, before.hits + 1);
    EXPECT_EQ(after.miss_expired, before.miss_expired)
        << "the memo's reference expired — the strong retention is gone";
}

TEST_F(DecodeMemoTest, StrongRetentionIsChargedAndReleased) {
    write(kBase, kNativeBlock);
    ASSERT_EQ(decode_memo_stats().retained_bytes, 0u);

    auto block = decode_basic_block(m_memory, kBase, true);
    publish_fully_native(block);

    const auto stats = decode_memo_stats();
    EXPECT_EQ(stats.strong_retained, 1u);
    EXPECT_EQ(stats.strong_entries, 1u);
    EXPECT_EQ(stats.retained_bytes, 2u * sizeof(DecodedInstruction));

    reset_decode_memo();
    EXPECT_EQ(decode_memo_stats().retained_bytes, 0u);
    EXPECT_EQ(decode_memo_stats().strong_entries, 0u);
}

// A program out of sight on a machine short of memory gives back all but 8 MB
// of the arrays, keeps to that, and remembers the full budget afterwards.
TEST_F(DecodeMemoTest, OutOfSightShrinksTheRetainedArrays) {
    constexpr GuestAddr kManyBase = 0x150000000;
    constexpr usize kInsns = 100;  // 99 nops and a ret
    constexpr usize kFull = usize{16} << 20;
    constexpr usize kSmall = usize{8} << 20;
    const usize count = kFull / (kInsns * sizeof(DecodedInstruction));
    std::vector<u8> code(count * kInsns, 0x90);
    for (usize i = 0; i < count; ++i) code[i * kInsns + kInsns - 1] = 0xC3;
    ASSERT_TRUE(m_memory.map_region(kManyBase, (code.size() + 0xFFFF) & ~usize{0xFFFF},
                                    MemoryProtection::ReadWriteExecute));
    ASSERT_TRUE(m_memory.write_bytes(kManyBase, code.data(), code.size()));
    const auto decode_all = [&] {
        for (usize i = 0; i < count; ++i) {
            auto b = decode_basic_block(m_memory, kManyBase + i * kInsns, true);
            publish_fully_native(b);
        }
        return decode_memo_stats().retained_bytes;
    };
    ASSERT_GT(decode_all(), kSmall);
    set_decode_memo_out_of_sight(true);
    const auto small = decode_memo_stats();
    EXPECT_LE(small.retained_bytes, kSmall);
    EXPECT_GT(small.retained_bytes, kSmall / 2);
    EXPECT_EQ(small.strong_entries * kInsns * sizeof(DecodedInstruction),
              small.retained_bytes);
    EXPECT_LE(decode_all(), kSmall);
    set_decode_memo_out_of_sight(false);
    EXPECT_GT(decode_all(), kSmall);
}

// Correctness rests on decode being a pure function of (addr, mode, bytes).
// A strong reference must not turn the memo into a cache of stale code.
TEST_F(DecodeMemoTest, SelfModifiedCodeMissesAndReDecodes) {
    write(kBase, kNativeBlock);
    auto first = decode_basic_block(m_memory, kBase, true);
    ASSERT_EQ(first.instruction_count, 2u);
    const Opcode xor_opcode = first.instructions[0].opcode;
    publish_fully_native(first);

    // inc eax ; ret -- same length, different bytes.
    write(kBase, {0xFF, 0xC0, 0xC3});
    const auto before = decode_memo_stats();
    auto second = decode_basic_block(m_memory, kBase, true);
    const auto after = decode_memo_stats();

    ASSERT_EQ(second.instruction_count, 2u);
    EXPECT_NE(second.instructions[0].opcode, xor_opcode);
    EXPECT_EQ(after.hits, before.hits);
    EXPECT_EQ(after.miss_hash, before.miss_hash + 1);
    // The superseded entry must give its budget back rather than leak it.
    EXPECT_EQ(after.retained_bytes, 2u * sizeof(DecodedInstruction));
    EXPECT_EQ(after.strong_entries, 1u);
}

// Another thread can write the code between a thread's decode and what follows
// it. The decode goes by the bytes the reader took, never by what memory holds
// when the hash is needed.
TEST_F(DecodeMemoTest, TheReaderHashesWhatItReadNotWhatWasWrittenSince) {
    ASSERT_TRUE(m_memory.map_region(kBase + 0x1000, 0x1000,
                                    MemoryProtection::ReadWriteExecute));
    std::vector<u8> bytes(64);
    for (usize i = 0; i < bytes.size(); ++i) bytes[i] = static_cast<u8>(i * 7 + 1);
    // From one page, and across the window's refill at the page boundary.
    for (const GuestAddr start : {kBase, kBase + 0xFE0}) {
        write(start, bytes);
        GuestMappedByteReader reader(m_memory, start);
        for (const u8 want : bytes) {
            u8 got = 0;
            ASSERT_TRUE(reader.read_u8(got));
            ASSERT_EQ(got, want);
        }
        write(start, std::vector<u8>(bytes.size(), 0x90));
        u64 hash = 0;
        ASSERT_TRUE(reader.hash_read(bytes.size(), hash));
        EXPECT_EQ(hash, fnv1a64_bytes(bytes.data(), bytes.size()));
    }
    // Bytes that left the window without having been hashed: no answer.
    GuestMappedByteReader skipping(m_memory, kBase + 0xFE0);
    ASSERT_TRUE(skipping.skip(0x40));
    u8 byte = 0;
    ASSERT_TRUE(skipping.read_u8(byte));
    u64 hash = 0;
    EXPECT_FALSE(skipping.hash_read(0x41, hash));
}

// A block whose bytes are replaced between its decode and its compile must not
// be filed under the hash of the new bytes: every thread would find its bytes
// unchanged, adopt the translation, and run the old code until the next rewrite.
TEST_F(DecodeMemoTest, ReplacedCodeIsNotAdoptedForTheCodeThatReplacedIt) {
    const auto returning = [](u8 value) {  // mov eax, value ; ret
        return std::vector<u8>{0xB8, value, 0, 0, 0, 0xC3};
    };
    for (const bool wide : {true, false}) {
        for (const bool replaced : {false, true}) {
            SCOPED_TRACE(testing::Message() << wide << replaced);
            jit::JitCompileMemo::clear_compile_memo();
            jit::JitCompileMemo::enable_compile_memo();
            write(kBase, returning(1));
            const jit::BasicBlock block = decode_basic_block(m_memory, kBase, wide);
            if (replaced) write(kBase, returning(2));
            jit::JitCompiler compiling(m_memory);
            EXPECT_NE(compiling.compile(block), nullptr);
            jit::JitCompiler adopting(m_memory);
            jit::BlockCache cache;
            adopting.set_block_cache(&cache);
            jit::BasicBlock shared;
            EXPECT_EQ(adopting.try_adopt_shared_block(kBase, wide, shared), !replaced);
        }
    }
    jit::JitCompileMemo::clear_compile_memo();
    jit::JitCompileMemo::disable_compile_memo();
}

// The same address decoded in the other mode is a different block. A hit here
// would execute 32-bit semantics for 64-bit code (or vice versa).
TEST_F(DecodeMemoTest, ModeMismatchDoesNotHit) {
    write(kBase, kNativeBlock);
    (void)decode_basic_block(m_memory, kBase, true);

    const auto before = decode_memo_stats();
    (void)decode_basic_block(m_memory, kBase, false);
    const auto after = decode_memo_stats();

    EXPECT_EQ(after.hits, before.hits);
    EXPECT_EQ(after.miss_key, before.miss_key + 1);
}

// Many threads hammering one address must produce one shared array and no
// torn bookkeeping: every thread sees the full instruction count, and the
// retained budget matches exactly one entry.
TEST_F(DecodeMemoTest, ConcurrentDecodersConvergeOnOneArray) {
    write(kBase, kNativeBlock);

    constexpr int kThreads = 8;
    std::atomic<int> ready{0};
    std::atomic<bool> go{false};
    std::vector<std::thread> threads;
    std::vector<u32> counts(kThreads, 0);
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t] {
            ready.fetch_add(1);
            while (!go.load()) {}
            for (int i = 0; i < 200; ++i) {
                auto b = decode_basic_block(m_memory, kBase, true);
                counts[static_cast<usize>(t)] = b.instruction_count;
                EXPECT_EQ(b.instructions.size(), b.instruction_count);
            }
        });
    }
    while (ready.load() != kThreads) {}
    go.store(true);
    for (auto& th : threads) th.join();

    for (int t = 0; t < kThreads; ++t) {
        EXPECT_EQ(counts[static_cast<usize>(t)], 2u);
    }
    const auto stats = decode_memo_stats();
    EXPECT_EQ(stats.entries, 1u);
    EXPECT_EQ(stats.strong_entries, 1u);
    EXPECT_EQ(stats.retained_bytes, 2u * sizeof(DecodedInstruction));
    EXPECT_GT(stats.hits, 0u);
}

// Distinct addresses accumulate distinct entries, and the budget tracks them.
TEST_F(DecodeMemoTest, DistinctAddressesEachRetainOnce) {
    for (u32 i = 0; i < 16; ++i) {
        write(kBase + i * 8, kNativeBlock);
        auto b = decode_basic_block(m_memory, kBase + i * 8, true);
        publish_fully_native(b);
    }
    const auto stats = decode_memo_stats();
    EXPECT_EQ(stats.entries, 16u);
    EXPECT_EQ(stats.strong_entries, 16u);
    EXPECT_EQ(stats.retained_bytes, 16u * 2u * sizeof(DecodedInstruction));
}

// The unreadable suffix is not covered by the successful prefix's hash.
// Mapping it later must extend the decode even though that prefix is unchanged.
TEST_F(DecodeMemoTest, FailedFetchIsNotMemoized) {
    for (const bool wide : {false, true}) {
        reset_decode_memo();
        const GuestAddr start = kBase + 0xFFF;
        write(start, {0x90}); // nop; next instruction is initially unmapped
        auto first = decode_basic_block(m_memory, start, wide);
        ASSERT_EQ(first.instruction_count, 1u);
        EXPECT_EQ(decode_memo_stats().entries, 0u);

        ASSERT_TRUE(m_memory.map_region(kBase + 0x1000, 0x1000,
                                        MemoryProtection::ReadWriteExecute));
        write(kBase + 0x1000, {0xC3}); // ret
        auto second = decode_basic_block(m_memory, start, wide);
        ASSERT_EQ(second.instruction_count, 2u);
        EXPECT_EQ(second.byte_length, 2u);
        EXPECT_TRUE(second.ends_with_branch);
        EXPECT_EQ(second.instructions[1].opcode, Opcode::RET_NEAR);
        ASSERT_TRUE(m_memory.unmap_region(kBase + 0x1000, 0x1000));
    }
}

TEST_F(DecodeMemoTest, FailedMidInstructionFetchIsNotMemoized) {
    for (const bool wide : {false, true}) {
        reset_decode_memo();
        const GuestAddr start = kBase + 0xFFE;
        write(start, {0x90, 0xB8}); // nop; mov eax,imm32 straddles the boundary
        auto first = decode_basic_block(m_memory, start, wide);
        ASSERT_EQ(first.instruction_count, 1u);
        EXPECT_EQ(first.byte_length, 1u);
        EXPECT_EQ(decode_memo_stats().entries, 0u);

        ASSERT_TRUE(m_memory.map_region(kBase + 0x1000, 0x1000,
                                        MemoryProtection::ReadWriteExecute));
        write(kBase + 0x1000, {0x78, 0x56, 0x34, 0x12, 0xC3});
        auto second = decode_basic_block(m_memory, start, wide);
        ASSERT_EQ(second.instruction_count, 3u);
        EXPECT_EQ(second.byte_length, 7u);
        EXPECT_EQ(second.instructions[1].operands[1].imm, 0x12345678u);
        EXPECT_EQ(second.instructions[2].opcode, Opcode::RET_NEAR);
        ASSERT_TRUE(m_memory.unmap_region(kBase + 0x1000, 0x1000));
    }
}

TEST_F(DecodeMemoTest, RepairedMalformedSuffixIsDecodedAgain) {
    for (const bool wide : {false, true}) {
        reset_decode_memo();
        // 0F 38 FF has no legacy instruction in the SDM opcode map. This
        // undecodable suffix is readable but outside the NOP prefix's hash.
        write(kBase, {0x90, 0x0F, 0x38, 0xFF});
        auto first = decode_basic_block(m_memory, kBase, wide);
        ASSERT_EQ(first.instruction_count, 1u);
        EXPECT_EQ(decode_memo_stats().entries, 0u);

        write(kBase + 1, {0xC3});
        auto second = decode_basic_block(m_memory, kBase, wide);
        ASSERT_EQ(second.instruction_count, 2u);
        EXPECT_TRUE(second.ends_with_branch);
        EXPECT_EQ(second.instructions[1].opcode, Opcode::RET_NEAR);
    }
}

TEST_F(DecodeMemoTest, EmptyFetchAndInstructionCapPreserveMemoRules) {
    for (const bool wide : {false, true}) {
        reset_decode_memo();
        auto empty = decode_basic_block(m_memory, kBase + 0x1000, wide);
        EXPECT_EQ(empty.instruction_count, 0u);
        EXPECT_TRUE(empty.instructions.empty());
        EXPECT_EQ(decode_memo_stats().entries, 0u);

        // A deliberate instruction cap, unlike an error, is fully determined
        // by the retained bytes. A suffix change must not discard this hit.
        std::vector<u8> bytes(193, 0x90);
        write(kBase, bytes);
        auto capped = decode_basic_block(m_memory, kBase, wide);
        ASSERT_EQ(capped.instruction_count, 192u);
        EXPECT_EQ(capped.byte_length, 192u);
        EXPECT_FALSE(capped.ends_with_branch);
        write(kBase + 192, {0xC3});
        auto hit = decode_basic_block(m_memory, kBase, wide);
        EXPECT_EQ(hit.instructions.data(), capped.instructions.data());
        EXPECT_EQ(hit.instruction_count, 192u);
        EXPECT_FALSE(hit.ends_with_branch);
    }
}

TEST_F(DecodeMemoTest, ScratchBoundaryAndInstructionLimitPreserveDecode) {
    for (const bool wide : {false, true}) {
        for (const u32 count : {1u, 2u, 16u, 17u, 64u, 192u}) {
            reset_decode_memo();
            std::vector<u8> bytes(count - 1, 0x90);
            bytes.push_back(0xC3); // NOPs followed by RET, per Intel SDM Vol. 2
            write(kBase, bytes);
            auto block = decode_basic_block(m_memory, kBase, wide);
            ASSERT_EQ(block.instruction_count, count);
            ASSERT_EQ(block.instructions.size(), count);
            EXPECT_EQ(block.byte_length, count);
            EXPECT_EQ(block.instructions[count - 1].opcode, Opcode::RET_NEAR);
            EXPECT_TRUE(block.ends_with_branch);
            EXPECT_EQ(block.instructions.capacity(), count);
            auto hit = decode_basic_block(m_memory, kBase, wide);
            EXPECT_EQ(hit.instructions.data(), block.instructions.data());
        }
    }
}

// The env-flag cache must still be A/B-able in one process, or the guarded
// terminal-island tests silently stop testing what they name.
TEST_F(DecodeMemoTest, EnvFlagCacheIsRefreshable) {
    write(kBase, {0x0F, 0x84, 0x02, 0x00, 0x00, 0x00, 0x0F, 0x0B, 0x90, 0xC3});

    setenv("VITREO_JIT_GUARDED_TERMINAL_TRACES", "0", 1);
    refresh_decode_env_flags();
    reset_decode_memo();
    const auto off = decode_basic_block(m_memory, kBase, true);

    setenv("VITREO_JIT_GUARDED_TERMINAL_TRACES", "1", 1);
    refresh_decode_env_flags();
    reset_decode_memo();
    const auto on = decode_basic_block(m_memory, kBase, true);

    unsetenv("VITREO_JIT_GUARDED_TERMINAL_TRACES");
    refresh_decode_env_flags();

    EXPECT_LT(off.instruction_count, on.instruction_count)
        << "cached decode flags ignored a same-process environment change";
}

TEST_F(DecodeMemoTest, InstructionReuseChecksModeAndEntireImmediateAcrossAddresses) {
    // Same encoding as the mov fixture in test_jit_shadow_ret.cpp.
    std::vector<u8> bytes = {0x48, 0xB8, 0x00, 0x30, 0, 0, 0, 0, 0, 0};
    for (auto mode : {DecodeMode::Mode64, DecodeMode::Mode32, DecodeMode::Mode64}) {
        for (GuestAddr addr : {kBase, kBase + 64, kBase}) {
            write(addr, bytes);
            GuestMappedByteReader reader(m_memory, addr);
            MemoryByteReader reference(bytes.data(), bytes.size());
            DecodedInstruction actual, expected;
            ASSERT_EQ(decode_instruction(reference, mode, expected), DecodeError::Success);
            ASSERT_EQ(reader.decode_cached(mode, actual), DecodeError::Success);
            EXPECT_EQ(reader.position(), reference.position());
            EXPECT_EQ(actual.opcode, expected.opcode);
            EXPECT_EQ(actual.length, expected.length);
            ASSERT_EQ(actual.operand_count, expected.operand_count);
            if (mode == DecodeMode::Mode64)
                EXPECT_EQ(actual.operands[1].imm, expected.operands[1].imm);
            if (addr != kBase) ++bytes.back();
        }
    }
}

TEST_F(DecodeMemoTest, CachedInstructionCannotSupplyMissingSuffix) {
    for (auto mode : {DecodeMode::Mode32, DecodeMode::Mode64}) {
        write(kBase, {0xB8, 0x78, 0x56, 0x34, 0x12});
        GuestMappedByteReader full(m_memory, kBase);
        DecodedInstruction instr;
        ASSERT_EQ(full.decode_cached(mode, instr), DecodeError::Success);
        const auto edge = kBase + 0xFFC;
        write(edge, {0xB8, 0x78, 0x56, 0x34});
        GuestMappedByteReader cached(m_memory, edge), reference(m_memory, edge);
        const auto error = decode_instruction(reference, mode, instr);
        ASSERT_NE(error, DecodeError::Success);
        EXPECT_EQ(cached.decode_cached(mode, instr), error);
        EXPECT_EQ(cached.position(), reference.position());
    }
}
