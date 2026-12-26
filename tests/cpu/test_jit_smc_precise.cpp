// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
//
// Precise self-modifying-code bookkeeping: a
// translation is a function of the guest bytes it was compiled from.
//  * A store of the bytes already there changes no translation.
//  * A store beside translated bytes (same page) leaves every thread's return
//    predictors alone; one into them still invalidates.
//  * VirtualProtect-to-executable / FlushInstructionCache (RevalidateScope)
//    keep a translation whose bytes are unchanged and retranslate one whose
//    bytes changed behind the store hooks.
//  * Translation churn history is forgotten when its memory is released.
// Intel SDM Vol. 3A 11.6: the processor executes the bytes in memory; Learn
// FlushInstructionCache: a process calls it after modifying code.

#include "jit_linear_fixture.hpp"

#include "core/cpu/jit/jit_compile_memo.hpp"
#include "core/cpu/jit/jit_block.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>

using namespace vitreo;
using namespace vitreo::cpu;
using namespace vitreo::cpu::jit;
using namespace vitreo::cpu::jit::test;

namespace {

// MOV EAX, imm32 ; RET
std::vector<u8> mov_eax_ret(u32 imm) {
    return {0xB8, static_cast<u8>(imm), static_cast<u8>(imm >> 8),
            static_cast<u8>(imm >> 16), static_cast<u8>(imm >> 24), 0xC3};
}

struct MemoOn {
    MemoOn() {
        JitCompileMemo::clear_compile_memo();
        JitCompileMemo::enable_compile_memo();
    }
    ~MemoOn() {
        JitCompileMemo::disable_compile_memo();
        JitCompileMemo::clear_compile_memo();
    }
};

class JitSmcPreciseTest : public JitLinearTest {
protected:
    // Far enough from kCode that the store is not "into running code"
    // (jit_store_rewrites_running_code: one block span around RIP).
    static constexpr GuestAddr kStoreSite = kCode + 0x3000;

    void cache_victim(const std::vector<u8>& bytes) {
        ASSERT_TRUE(m_memory->write_bytes(kCode, bytes.data(), bytes.size()));
        BasicBlock block = build_block(bytes);
        CompiledBlock* cb = m_jit->compile(block);
        ASSERT_NE(cb, nullptr);
        m_cache->insert(std::move(block));
        BasicBlock* cached = m_cache->lookup(kCode);
        ASSERT_NE(cached, nullptr);
        // As the dispatcher does: the cache entry carries the code.
        publish_compiled(*cached, *cb);
        ASSERT_EQ(m_cache->size(), 1u);
    }

    // Run MOV [EBX], EAX at kStoreSite through the JIT store helper path.
    void jit_store_u32(GuestAddr target, u32 value) {
        const std::vector<u8> code = {0x89, 0x03};
        ASSERT_TRUE(m_memory->write_bytes(kStoreSite, code.data(), code.size()));
        BasicBlock sblock;
        sblock.start_addr = kStoreSite;
        MemoryByteReader r(code.data(), code.size());
        DecodedInstruction i;
        ASSERT_EQ(decode_instruction(r, DecodeMode::Mode32, i), DecodeError::Success);
        sblock.instructions.push_back(i);
        sblock.byte_length = static_cast<u32>(r.position());
        sblock.instruction_count = 1;
        CpuState cpu;
        init_cpu(cpu);
        cpu.rip = kStoreSite;
        cpu.gpr.set32(EBX, static_cast<u32>(target));
        cpu.gpr.set32(EAX, value);
        CompiledBlock* cb = m_jit->compile(sblock);
        ASSERT_NE(cb, nullptr);
        (void)test::execute_like_dispatcher(*m_jit, *cb, cpu);
    }

    u32 run_victim(const std::vector<u8>& bytes) {
        BasicBlock block = build_block(bytes);
        CompiledBlock* cb = m_jit->compile(block);
        EXPECT_NE(cb, nullptr);
        if (cb == nullptr) return 0;
        CpuState cpu;
        init_cpu(cpu);
        (void)test::execute_like_dispatcher(*m_jit, *cb, cpu);
        return cpu.gpr.get32(EAX);
    }

    u32 read_u32(GuestAddr addr) {
        u32 v = 0;
        EXPECT_TRUE(m_memory->read_bytes(addr, reinterpret_cast<Byte*>(&v), 4).is_ok());
        return v;
    }
};

TEST_F(JitSmcPreciseTest, SameBytesStoreKeepsTranslationDifferentBytesInvalidates) {
    const auto victim = mov_eax_ret(0x44332211u);
    cache_victim(victim);
    const u32 first_word = read_u32(kCode);

    jit_store_u32(kCode, first_word);
    EXPECT_EQ(m_cache->size(), 1u)
        << "a store of the bytes already there invalidated their translation";
    EXPECT_EQ(read_u32(kCode), first_word);

    jit_store_u32(kCode, first_word ^ 0x00FF0000u);
    EXPECT_EQ(m_cache->size(), 0u)
        << "a store that changed translated bytes left the translation";
    EXPECT_EQ(read_u32(kCode), first_word ^ 0x00FF0000u);
}

TEST_F(JitSmcPreciseTest, InterpreterSameBytesStoreOnExecutablePageDoesNotNotify) {
    ASSERT_TRUE(m_memory->protect_region(kCode, 0x1000,
                                         MemoryProtection::ReadWriteExecute));
    cache_victim(mov_eax_ret(0x44332211u));
    const u64 before = m_memory->executable_generation();
    const u32 word = read_u32(kCode);
    ASSERT_TRUE(m_memory->write_u32(kCode, word));
    EXPECT_EQ(m_cache->size(), 1u);
    EXPECT_EQ(m_memory->executable_generation(), before);
    ASSERT_TRUE(m_memory->write_u32(kCode, word + 1));
    EXPECT_EQ(m_cache->size(), 0u);
    EXPECT_EQ(read_u32(kCode), word + 1);
}

// A data store beside translated bytes on the same 4 KiB page touches no
// translation: no predictor epoch move, and another thread keeps its block.
// A store into the bytes still invalidates both.
TEST_F(JitSmcPreciseTest, DataStoreBesideCodeLeavesPredictorsAndOtherThreads) {
    const auto victim = mov_eax_ret(0x44332211u);
    cache_victim(victim);
    JitCompiler other_jit(*m_memory);
    BlockCache other_cache;
    other_jit.set_block_cache(&other_cache);
    {
        BasicBlock block = build_block(victim);
        ASSERT_NE(other_jit.compile(block), nullptr);
        other_cache.insert(block);
    }
    // The executable-write observer is per thread: other_jit stands for a
    // second guest thread, so this thread's observer is m_jit's again.
    m_jit->set_block_cache(m_cache.get());
    ASSERT_TRUE(m_memory->jit_code_pages_overlap(kCode + 0x100, 4));

    const u32 epoch = JitCompiler::predictor_epoch_for_test();
    jit_store_u32(kCode + 0x100, 0x12345678u);
    EXPECT_EQ(JitCompiler::predictor_epoch_for_test(), epoch)
        << "a store beside code wiped every thread's return predictors";
    EXPECT_EQ(m_cache->size(), 1u);
    (void)other_jit.synchronize_executable_writes();
    EXPECT_EQ(other_cache.size(), 1u);

    jit_store_u32(kCode, read_u32(kCode) ^ 0x0000FF00u);
    EXPECT_EQ(m_cache->size(), 0u);
    (void)other_jit.synchronize_executable_writes();
    EXPECT_EQ(other_cache.size(), 0u)
        << "a store into translated bytes left another thread's translation";
}

// Data that shares pages with code. A store to a 64-byte line no translation
// was made from reaches no thread: no executable write is published, so no
// cache synchronizes, however many of them there are.
TEST_F(JitSmcPreciseTest, DataStoresBesideCodePublishNoExecutableWrite) {
    MemoOn memo;  // the storing block below is compiled again for each store
    cache_victim(mov_eax_ret(0x44332211u));
    ASSERT_TRUE(m_memory->jit_code_pages_overlap(kCode + 0x100, 4));
    EXPECT_FALSE(m_memory->jit_code_lines_overlap(kCode + 0x100, 4));
    EXPECT_TRUE(m_memory->jit_code_lines_overlap(kCode + 5, 1));
    // The far end of a line that holds code counts as code.
    EXPECT_TRUE(m_memory->jit_code_lines_overlap(kCode + 0x3F, 1));
    EXPECT_FALSE(m_memory->jit_code_lines_overlap(kCode + 0x40, 1));
    // Straddling into it does too.
    ASSERT_TRUE(m_memory->jit_code_lines_overlap(kCode + 0x3E, 4));

    const u64 before = m_memory->executable_generation();
    for (u32 i = 0; i < 64; ++i) jit_store_u32(kCode + 0x100 + 4 * i, i + 1);
    EXPECT_EQ(m_memory->executable_generation(), before);
    EXPECT_FALSE(m_jit->synchronize_executable_writes());
    EXPECT_EQ(m_cache->size(), 1u);
    EXPECT_EQ(read_u32(kCode + 0x104), 2u);

    // A translation made from such a line later on is reported again.
    const auto second = mov_eax_ret(0x55667788u);
    ASSERT_TRUE(m_memory->write_bytes(kCode + 0x100, second.data(), second.size()));
    BasicBlock block = build_block(second);
    block.start_addr = kCode + 0x100;
    m_cache->insert(std::move(block));
    EXPECT_TRUE(m_memory->jit_code_lines_overlap(kCode + 0x100, 4));
    EXPECT_EQ(m_cache->size(), 2u);
    jit_store_u32(kCode + 0x100, 0x90909090u);
    EXPECT_GT(m_memory->executable_generation(), before);
    EXPECT_EQ(m_cache->size(), 1u) << "the store left a translation of the old bytes";
    EXPECT_NE(m_cache->lookup(kCode), nullptr);
}

// The lines belong to whoever retains the page: they go with the last
// translation, and a direct link or a shared record keeps its own.
TEST_F(JitSmcPreciseTest, CodeLinesGoWithTheLastTranslationOfThePage) {
    cache_victim(mov_eax_ret(0x44332211u));
    ASSERT_TRUE(m_memory->jit_code_lines_overlap(kCode, 1));
    m_cache->clear();
    EXPECT_FALSE(m_memory->jit_code_lines_overlap(kCode, 1));
    EXPECT_FALSE(m_memory->jit_code_pages_overlap(kCode, 1));

    MemoOn memo;
    cache_victim(mov_eax_ret(0x44332211u));
    m_cache->clear();
    EXPECT_TRUE(m_memory->jit_code_lines_overlap(kCode, 1))
        << "the shared record is adoptable and its bytes are unguarded";
    JitCompileMemo::clear_compile_memo();
    EXPECT_FALSE(m_memory->jit_code_lines_overlap(kCode, 1));
}

// An exchange beside code runs as the locked instruction it is; one into
// translated bytes retires the translation.
TEST_F(JitSmcPreciseTest, ExchangeBesideCodeStaysNative) {
    cache_victim(mov_eax_ret(0x44332211u));
    CpuState cpu;
    init_cpu(cpu);
    cpu.gpr.set32(EBX, 7);
    ASSERT_TRUE(m_memory->write_u32(kCode + 0x200, 5));
    jit_atomic_xchg32(&cpu, m_memory.get(), kCode + 0x200, EBX);
    EXPECT_FALSE(cpu.pending_raise.active);
    EXPECT_EQ(cpu.gpr.get32(EBX), 5u);
    EXPECT_EQ(read_u32(kCode + 0x200), 7u);
    EXPECT_EQ(m_cache->size(), 1u);

    jit_atomic_xchg32(&cpu, m_memory.get(), kCode, EBX);
    EXPECT_TRUE(cpu.pending_raise.active);
    EXPECT_EQ(m_cache->size(), 0u);
}

// A thread that slept through more writes than the ring holds re-checks the
// written pages. It used to drop its whole cache and relink every block.
TEST_F(JitSmcPreciseTest, SleepingThroughABurstOfWritesKeepsTheOtherPages) {
    MemoOn memo;
    const auto victim = mov_eax_ret(0x44332211u);
    cache_victim(victim);
    const auto rewritten = mov_eax_ret(0x01020304u);
    ASSERT_TRUE(m_memory->write_bytes(kCode + 0x1000, rewritten.data(), rewritten.size()));
    {
        BasicBlock block = build_block(rewritten);
        block.start_addr = kCode + 0x1000;
        CompiledBlock* cb = m_jit->compile(block);
        ASSERT_NE(cb, nullptr);
        m_cache->insert(std::move(block));
        publish_compiled(*m_cache->lookup(kCode + 0x1000), *cb);
    }
    ASSERT_EQ(m_cache->size(), 2u);
    std::thread writer([&] {
        for (u32 i = 0; i < 6000; ++i) {
            // Byte by byte into translated bytes, as a decryptor does.
            ASSERT_TRUE(m_memory->write_u8(kCode + 0x1001, static_cast<u8>(i | 1)));
            m_memory->notify_executable_write(kCode + 0x1001, 1);
        }
    });
    writer.join();
    EXPECT_TRUE(m_jit->synchronize_executable_writes());
    EXPECT_NE(m_cache->lookup(kCode), nullptr)
        << "a page nobody wrote lost its translation";
    EXPECT_EQ(m_cache->lookup(kCode + 0x1000), nullptr)
        << "a rewritten block survived";
}

// RW -> RX with the bytes unchanged keeps the translation; bytes changed
// while the page was writable by a path with no store hook (here the
// interpreter's write to a non-executable page) are retranslated, and the
// new bytes run.
TEST_F(JitSmcPreciseTest, ProtectToExecuteRevalidatesAgainstCurrentBytes) {
    MemoOn memo;
    const auto v1 = mov_eax_ret(0x11111111u);
    cache_victim(v1);

    {
        GuestMemory::RevalidateScope revalidate;
        ASSERT_TRUE(m_memory->protect_region(kCode, 0x1000,
                                             MemoryProtection::ReadExecute));
    }
    EXPECT_EQ(m_cache->size(), 1u)
        << "an RX flip over unchanged bytes discarded their translation";

    ASSERT_TRUE(m_memory->protect_region(kCode, 0x1000, MemoryProtection::ReadWrite));
    const auto v2 = mov_eax_ret(0x22222222u);
    ASSERT_TRUE(m_memory->write_bytes(kCode, v2.data(), v2.size()));
    {
        GuestMemory::RevalidateScope revalidate;
        ASSERT_TRUE(m_memory->protect_region(kCode, 0x1000,
                                             MemoryProtection::ReadExecute));
    }
    EXPECT_EQ(m_cache->size(), 0u)
        << "an RX flip over changed bytes kept the stale translation";
    EXPECT_EQ(run_victim(v2), 0x22222222u);
}

// The same for FlushInstructionCache (VirtualQueryManager scopes the
// revalidation around this notification).
TEST_F(JitSmcPreciseTest, FlushRevalidatesAgainstCurrentBytes) {
    MemoOn memo;
    const auto v1 = mov_eax_ret(0x11111111u);
    cache_victim(v1);
    {
        GuestMemory::RevalidateScope revalidate;
        m_memory->notify_executable_write(kCode, v1.size());
    }
    EXPECT_EQ(m_cache->size(), 1u);

    const auto v2 = mov_eax_ret(0x33333333u);
    ASSERT_TRUE(m_memory->write_bytes(kCode, v2.data(), v2.size()));  // RW: no hook
    {
        GuestMemory::RevalidateScope revalidate;
        m_memory->notify_executable_write(kCode, v2.size());
    }
    EXPECT_EQ(m_cache->size(), 0u);
    EXPECT_EQ(run_victim(v2), 0x33333333u);
}

// Without a shared record nothing vouches for the bytes, so a revalidation
// falls back to discarding (memo off: the test default).
TEST_F(JitSmcPreciseTest, FlushWithoutSharedRecordDiscards) {
    const auto v1 = mov_eax_ret(0x11111111u);
    cache_victim(v1);
    GuestMemory::RevalidateScope revalidate;
    m_memory->notify_executable_write(kCode, v1.size());
    EXPECT_EQ(m_cache->size(), 0u);
}

// Cross-modifying code: thread B rewrites the bytes and flushes; thread A
// sees the change at its next safe point and runs the new bytes. A flush by
// B over unchanged bytes leaves A's translation.
TEST_F(JitSmcPreciseTest, CrossThreadFlushRunsNewBytesKeepsUnchanged) {
    MemoOn memo;
    ASSERT_TRUE(m_memory->protect_region(kCode, 0x1000,
                                         MemoryProtection::ReadWriteExecute));
    const auto v1 = mov_eax_ret(0x11111111u);
    cache_victim(v1);

    std::thread unchanged([&] {
        GuestMemory::RevalidateScope revalidate;
        m_memory->notify_executable_write(kCode, v1.size());
    });
    unchanged.join();
    (void)m_jit->synchronize_executable_writes();
    EXPECT_EQ(m_cache->size(), 1u)
        << "a foreign flush of unchanged bytes discarded the translation";

    const auto v2 = mov_eax_ret(0x44444444u);
    std::thread writer([&] {
        ASSERT_TRUE(m_memory->write_bytes(kCode, v2.data(), v2.size()));
        GuestMemory::RevalidateScope revalidate;
        m_memory->notify_executable_write(kCode, v2.size());
    });
    writer.join();
    EXPECT_TRUE(m_jit->synchronize_executable_writes());
    EXPECT_EQ(m_cache->size(), 0u);
    EXPECT_EQ(run_victim(v2), 0x44444444u);
}

// The per-compiler churn backstop (memo off: every compile counts) demotes an
// address to the interpreter; releasing the memory forgets that, so code a
// later allocation puts at the same address is compiled again.
TEST_F(JitSmcPreciseTest, ChurnHistoryResetsWhenMemoryIsReleased) {
    const auto v1 = mov_eax_ret(0x11111111u);
    ASSERT_TRUE(m_memory->write_bytes(kCode, v1.data(), v1.size()));
    bool demoted = false;
    for (u32 i = 0; i <= JitCompileMemo::kChurnRecompileLimit + 1; ++i) {
        BasicBlock block = build_block(v1);
        if (m_jit->compile(block) == nullptr) {
            demoted = true;
            break;
        }
    }
    ASSERT_TRUE(demoted) << "fixture: churn limit never tripped";

    ASSERT_TRUE(m_memory->unmap_region(kCode, 0x4000));
    ASSERT_TRUE(m_memory->map_region(kCode, 0x4000, MemoryProtection::ReadWrite));
    const auto v2 = mov_eax_ret(0x22222222u);
    ASSERT_TRUE(m_memory->write_bytes(kCode, v2.data(), v2.size()));
    EXPECT_EQ(run_victim(v2), 0x22222222u);
}

TEST_F(JitSmcPreciseTest, ChurnHistoryResetsWhenMemoryIsDecommitted) {
    const auto v1 = mov_eax_ret(0x11111111u);
    ASSERT_TRUE(m_memory->write_bytes(kCode, v1.data(), v1.size()));
    for (u32 i = 0; i <= JitCompileMemo::kChurnRecompileLimit + 1; ++i) {
        BasicBlock block = build_block(v1);
        (void)m_jit->compile(block);
    }
    {
        BasicBlock block = build_block(v1);
        ASSERT_EQ(m_jit->compile(block), nullptr);
    }
    ASSERT_TRUE(m_memory->decommit_region(kCode, 0x1000));
    ASSERT_TRUE(m_memory->commit_region(kCode, 0x1000, MemoryProtection::ReadWrite));
    const auto v2 = mov_eax_ret(0x22222222u);
    ASSERT_TRUE(m_memory->write_bytes(kCode, v2.data(), v2.size()));
    EXPECT_EQ(run_victim(v2), 0x22222222u);
}

// Microbenchmark (VITREO_SMC_BENCH=1): ns per executed store block for a
// same-bytes store into translated bytes and a data store beside them, with
// another thread's cache syncing after each.
TEST_F(JitSmcPreciseTest, Benchmark) {
    if (std::getenv("VITREO_SMC_BENCH") == nullptr) GTEST_SKIP();
    MemoOn memo;
    const auto victim = mov_eax_ret(0x44332211u);
    cache_victim(victim);
    JitCompiler other_jit(*m_memory);
    BlockCache other_cache;
    other_jit.set_block_cache(&other_cache);
    {
        BasicBlock block = build_block(victim);
        ASSERT_NE(other_jit.compile(block), nullptr);
        other_cache.insert(block);
    }
    // The executable-write observer is per thread: other_jit stands for a
    // second guest thread, so this thread's observer is m_jit's again.
    m_jit->set_block_cache(m_cache.get());
    const std::vector<u8> code = {0x89, 0x03};
    ASSERT_TRUE(m_memory->write_bytes(kStoreSite, code.data(), code.size()));
    BasicBlock sblock;
    sblock.start_addr = kStoreSite;
    MemoryByteReader r(code.data(), code.size());
    DecodedInstruction ins;
    ASSERT_EQ(decode_instruction(r, DecodeMode::Mode32, ins), DecodeError::Success);
    sblock.instructions.push_back(ins);
    sblock.byte_length = static_cast<u32>(r.position());
    sblock.instruction_count = 1;
    CompiledBlock* cb = m_jit->compile(sblock);
    ASSERT_NE(cb, nullptr);
    const u32 same = read_u32(kCode);
    constexpr int kIters = 200000;
    auto run = [&](GuestAddr target, u32 value) {
        CpuState cpu;
        init_cpu(cpu);
        const auto t0 = std::chrono::steady_clock::now();
        for (int i = 0; i < kIters; ++i) {
            cpu.rip = kStoreSite;
            cpu.gpr.set32(EBX, static_cast<u32>(target));
            cpu.gpr.set32(EAX, value);
            (void)test::execute_like_dispatcher(*m_jit, *cb, cpu);
            (void)other_jit.synchronize_executable_writes();
        }
        const auto t1 = std::chrono::steady_clock::now();
        return std::chrono::duration<double, std::nano>(t1 - t0).count() / kIters;
    };
    for (int rep = 0; rep < 5; ++rep) {
        const double same_ns = run(kCode, same);
        const double beside_ns = run(kCode + 0x100, 0x12345678u);
        std::printf("[smc-bench] rep=%d same_bytes_store=%.1f ns "
                    "beside_code_store=%.1f ns cache=%zu other=%zu\n",
                    rep, same_ns, beside_ns, m_cache->size(), other_cache.size());
    }
}

}  // namespace
