// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
//
// Tier-1 compiles by helper threads (core/cpu/jit/jit_tier_queue.hpp,
// runtime/execution/tier1_helpers.hpp). A guest thread whose block became hot
// goes on with tier 0 until a helper has published the optimized translation.
//
// The programs run through the real run loop. What they return is known from
// the program text (Intel SDM Vol. 2: MOV, ADD, CALL, RET), never from another
// translator tier. The racing tests rewrite, protect and unmap code while it
// runs, and every version of a function returns a higher number than the one
// before. The writer announces a version in memory once its write is over, and a
// thread that has read the announcement counts every lower number it still gets.
//
// That count has to come to a stand after every write. It is not required to
// stay at zero: a thread hears of another thread's write at its next dispatch,
// with or without helpers, and runs the old version until then. (The Intel SDM,
// Vol. 3, "Handling Self- and Cross-Modifying Code", allows that only up to the
// thread's next serializing instruction; Vitreo runs CPUID without a dispatch.)

#include <gtest/gtest.h>
#include <pthread.h>

#include "core/cpu/jit/jit_compiler.hpp"
#include "core/cpu/jit/jit_tier_queue.hpp"
#include "core/cpu/jit/linear_fault.hpp"
#include "core/cpu/state/cpu_state.hpp"
#include "core/memory/guest_memory.hpp"
#include "jit_dispatch_execute.hpp"
#include "runtime/execution/block_decoder.hpp"
#include "runtime/execution/guest_run_loop.hpp"
#include "runtime/execution/launch_request.hpp"
#include "runtime/execution/tier1_helpers.hpp"
#include "winapi/core/thunk_registry.hpp"
#include "winapi/kernel32/process/process.hpp"

#include <vitreo/hash.hpp>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace vitreo;
using namespace vitreo::cli;
using cpu::jit::JitCompileMemo;
using cpu::jit::JitCompiler;
using cpu::jit::QueuedTier1;
using cpu::jit::Tier1Queue;

namespace {

using Clock = std::chrono::steady_clock;

bool jit_backend_present() {
#if defined(__aarch64__)
    return true;
#else
    return false;
#endif
}

/// Every block begins at tier 0. Without the override the run loop's own rules
/// send short calls and returns outside an image to their final code at once.
struct FreshTranslator {
    static constexpr int kThreshold = 64;
    FreshTranslator() {
        JitCompiler::set_ir_tier_threshold_for_test(kThreshold);
        reset();
    }
    ~FreshTranslator() {
        reset();
        JitCompiler::set_ir_tier_threshold_for_test(-1);
        JitCompileMemo::disable_compile_memo();
    }
    static void reset() {
        JitCompileMemo::clear_compile_memo();
        JitCompiler::reset_ir_tier_for_test();
        reset_decode_memo();
    }
};

void append(std::vector<u8>& out, std::initializer_list<int> bytes) {
    for (int b : bytes) out.push_back(static_cast<u8>(b));
}
void append32(std::vector<u8>& out, u32 v) {
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<u8>(v >> (8 * i)));
}

/// A guest thread's own memory: [ebp+0] last result, +4 stop flag, +8 the
/// version announced to it, +0xC results below that, +0x10 the function to call.
constexpr usize kLast = 0, kStop = 4, kAnnounced = 8, kStale = 0xC, kFunction = 0x10;

// The same bytes mean the same in both modes: EBP addresses the data block,
// an eight-byte function pointer reads as four in 32-bit code.
std::vector<u8> caller_program() {
    std::vector<u8> c;
    append(c, {0x8B, 0x75, kAnnounced});  // loop: mov esi, [ebp+8]
    append(c, {0xFF, 0x55, kFunction});   // call [ebp+0x10]
    append(c, {0x39, 0xF0, 0x73, 0x03, 0xFF, 0x45, kStale});  // eax >= esi or ++[ebp+0xC]
    append(c, {0x39, 0xF2, 0x73, 0x03, 0xFF, 0x45, kStale});  // edx >= esi or ++[ebp+0xC]
    append(c, {0x89, 0x45, kLast});       // mov [ebp], eax
    append(c, {0x83, 0x7D, kStop, 0x00}); // cmp dword [ebp+4], 0
    append(c, {0x74, 0x00});              // je loop
    c.back() = static_cast<u8>(-static_cast<int>(c.size()));
    append(c, {0xB8, 0x77, 0, 0, 0, 0xC3});
    return c;
}

/// callee: mov edx, VERSION ; ret. function: call callee ; mov eax, VERSION ;
/// FILLER x add ecx, k ; ret. The callee is what a tier-1 trace inlines.
constexpr usize kCalleeOffset = 0x800, kVersionInFunction = 6, kVersionInCallee = 1;
std::vector<u8> function_bytes(u32 version, u32 filler) {
    std::vector<u8> c;
    append(c, {0xE8});
    append32(c, kCalleeOffset - 5);
    append(c, {0xB8});
    append32(c, version);
    for (u32 i = 0; i < filler; ++i) {
        append(c, {0x81, 0xC1});
        append32(c, 0x01010101u * (i + 1));
    }
    append(c, {0xC3});
    return c;
}
std::vector<u8> callee_bytes(u32 version) {
    std::vector<u8> c;
    append(c, {0xBA});
    append32(c, version);
    append(c, {0xC3});
    return c;
}

class Tier1HelpersTest : public ::testing::TestWithParam<bool> {
protected:
    static constexpr GuestAddr kBase = 0x00A00000;
    static constexpr GuestAddr kCaller = kBase + 0x1000;
    static constexpr GuestAddr kData = kBase + 0x4000;
    static constexpr GuestAddr kStacks = kBase + 0x10000;
    static constexpr GuestAddr kFunctions = 0x00B00000;
    static constexpr usize kFunctionBytes = 0x10000;

    void SetUp() override {
        if (!jit_backend_present()) GTEST_SKIP() << "no ARM64 JIT backend";
        if (!GetParam()) {
            // Tier 1 of 32-bit code needs the linear window every program has.
            constexpr usize kWindow = usize{4} << 30;
            setenv("VITREO_JIT_LINEAR", "1", 1);
            ASSERT_TRUE(cpu::jit::install_linear_fault_handler());
            ASSERT_TRUE(m_memory.enable_linear_reservation(kWindow));
            ASSERT_TRUE(cpu::jit::register_linear_reservation(m_memory.linear_base(), kWindow));
        }
        ASSERT_TRUE(m_memory.map_region(kBase, 0x40000, MemoryProtection::ReadWrite).is_ok());
        const auto caller = caller_program();
        ASSERT_TRUE(m_memory.write_bytes(kCaller, caller.data(), caller.size()).is_ok());
        ASSERT_TRUE(m_memory.protect_region(kCaller, 0x1000, MemoryProtection::ReadExecute)
                        .is_ok());
    }

    void TearDown() override {
        if (m_memory.is_linear()) {
            cpu::jit::unregister_linear_reservation(m_memory.linear_base());
        }
    }

    static GuestAddr data(u32 thread) { return kData + thread * 0x100; }

    void place_function(GuestAddr at, u32 version, u32 filler = 40) {
        ASSERT_TRUE(m_memory.map_region(at, kFunctionBytes, MemoryProtection::ReadWrite).is_ok());
        const auto f = function_bytes(version, filler);
        const auto g = callee_bytes(version);
        ASSERT_LT(f.size(), kCalleeOffset);
        ASSERT_TRUE(m_memory.write_bytes(at, f.data(), f.size()).is_ok());
        ASSERT_TRUE(m_memory.write_bytes(at + kCalleeOffset, g.data(), g.size()).is_ok());
        ASSERT_TRUE(m_memory.protect_region(at, kFunctionBytes, MemoryProtection::ReadExecute)
                        .is_ok());
    }

    /// What VirtualProtect, WriteProcessMemory, VirtualProtect do.
    void rewrite(GuestAddr at, u32 version) {
        const auto rw = MemoryProtection::ReadWrite;
        ASSERT_TRUE(m_memory.protect_region(at, kFunctionBytes, rw | MemoryProtection::Execute)
                        .is_ok());
        ASSERT_TRUE(m_memory.write_u32(at + kCalleeOffset + kVersionInCallee, version).is_ok());
        ASSERT_TRUE(m_memory.write_u32(at + kVersionInFunction, version).is_ok());
        ASSERT_TRUE(m_memory.protect_region(at, kFunctionBytes, MemoryProtection::ReadExecute)
                        .is_ok());
    }

    void start(u32 threads, GuestAddr function) {
        for (u32 t = 0; t < threads; ++t) {
            ASSERT_TRUE(m_memory.write_u64(data(t) + kFunction, function).is_ok());
            ASSERT_TRUE(m_memory.write_u32(data(t) + kStop, 0).is_ok());
            ASSERT_TRUE(m_memory.write_u32(data(t) + kAnnounced, 0).is_ok());
            ASSERT_TRUE(m_memory.write_u32(data(t) + kStale, 0).is_ok());
        }
        for (u32 t = 0; t < threads; ++t) m_guests.emplace_back([this, t] { run_guest(t); });
    }
    void run_guest(u32 thread) {
        const GuestAddr stack = kStacks + (thread + 1) * 0x2000 - 0x100;
        cpu::CpuState cpu;
        if (GetParam()) {
            cpu.init_long_mode();
            (void)m_memory.write_u64(stack, PROCESS_RETURN_SENTINEL);
        } else {
            cpu.init_protected_mode();
            (void)m_memory.write_u32(stack, static_cast<u32>(PROCESS_RETURN_SENTINEL));
        }
        cpu.rip = kCaller;
        cpu.set_sp(stack);
        cpu.gpr.rbp = data(thread);
        const RunConfig config;
        const RunResult r = run_execution_loop(cpu, m_memory, m_thunks, m_process, config);
        if (!r.success || r.exit_code != 0x77) m_failed.fetch_add(1);
    }
    /// The write of @p version is over.
    void announce(u32 version) {
        for (u32 t = 0; t < m_guests.size(); ++t) {
            ASSERT_TRUE(m_memory.write_u32(data(t) + kAnnounced, version).is_ok());
        }
    }
    void stop() {
        for (u32 t = 0; t < m_guests.size(); ++t) {
            (void)m_memory.write_u32(data(t) + kStop, 1);
        }
        for (std::thread& guest : m_guests) guest.join();
        m_guests.clear();
        EXPECT_EQ(m_failed.load(), 0u);
    }
    /// Every thread has returned from version @p version.
    [[nodiscard]] bool all_reach(u32 version) {
        const auto until = Clock::now() + std::chrono::seconds(5);
        for (u32 t = 0; t < m_guests.size(); ++t) {
            while (m_memory.read_u32(data(t) + kLast).value_or(0) != version) {
                if (Clock::now() > until || m_failed.load() != 0) return false;
                std::this_thread::yield();
            }
        }
        return true;
    }
    [[nodiscard]] static bool eventually(auto&& condition) {
        const auto until = Clock::now() + std::chrono::seconds(5);
        while (!condition()) {
            if (Clock::now() > until) return false;
            std::this_thread::sleep_for(std::chrono::microseconds(100));
        }
        return true;
    }

    /// Every thread runs @p version, which was announced, and none a lower one
    /// any more: a path that still led to replaced code would go on counting.
    [[nodiscard]] bool all_settle(u32 version) {
        if (!all_reach(version)) return false;
        u64 seen = ~u64{0};
        return eventually([&] {
            const u64 before = std::exchange(seen, 0);
            for (u32 t = 0; t < m_guests.size(); ++t) {
                seen += m_memory.read_u32(data(t) + kStale).value_or(0);
            }
            return seen == before;
        });
    }

    FreshTranslator m_fresh;
    GuestMemory m_memory;
    winapi::ProcessManager m_process;
    winapi::ThunkRegistry m_thunks{0x70000000};
    std::vector<std::thread> m_guests;
    std::atomic<u32> m_failed{0};
};

INSTANTIATE_TEST_SUITE_P(Modes, Tier1HelpersTest, ::testing::Bool(),
                         [](const auto& p) { return p.param ? "x64" : "x86"; });

}  // namespace

// Blocks become hot, a helper compiles them, and the threads go over to the
// helper's code. On a full machine the threads may take back every request
// before a helper gets a core, so there is new code until a helper had one.
TEST_P(Tier1HelpersTest, AHelperCompilesWhatBecameHot) {
    place_function(kFunctions, 7);
    const auto before = Tier1Queue::stats();
    {
        const Tier1Helpers helpers(m_memory, m_thunks);
        start(3, kFunctions);
        EXPECT_TRUE(all_reach(7));
        const auto over = [](const Tier1Queue::Stats& s) {
            return s.ready + s.retried + s.taken_back;
        };
        const auto nothing_open = [&] {
            const auto now = Tier1Queue::stats();
            return over(now) - over(before) == now.queued - before.queued;
        };
        for (u32 n = 1; n < 500 && Tier1Queue::stats().ready == before.ready; ++n) {
            const GuestAddr at = kFunctions + n * kFunctionBytes;
            place_function(at, 7 + n);
            for (u32 t = 0; t < 3; ++t) {
                ASSERT_TRUE(m_memory.write_u64(data(t) + kFunction, at).is_ok());
            }
            EXPECT_TRUE(all_reach(7 + n));
            EXPECT_TRUE(eventually(nothing_open)) << "a request is neither done nor taken back";
        }
        EXPECT_GT(Tier1Queue::stats().ready, before.ready);
        // A hot identity whose tier-0 code nobody asks about any more.
        const auto quiet = [&] {
            const u64 asked = JitCompiler::ir_tier_stats().requests;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            return JitCompiler::ir_tier_stats().requests == asked;
        };
        EXPECT_TRUE(eventually(quiet)) << "a tier-0 translation keeps asking";
        stop();
    }
    const auto after = Tier1Queue::stats();
    EXPECT_GT(after.queued, before.queued);
    EXPECT_EQ(after.refused, before.refused);
}

// The translation a helper makes is the one the guest thread would have made,
// and so is the one that thread makes itself after it waited for a helper.
TEST_P(Tier1HelpersTest, TheCodeIsTheGuestThreadsOwn) {
    const auto tier1_of = [&](GuestAddr at) {
        std::string out;
        auto& shard = JitCompileMemo::shard_for(at);
        std::shared_lock lock(shard.lock);
        shard.compiled.for_each_at(at, [&](const JitCompileMemo::CompiledEntry& e) {
            if ((e.key.ir_policy & JitCompiler::kIrKeyTier0) != 0) return;
            std::vector<JitCompileMemo::DirectLinkMeta> links;
            shard.compiled.copy_links(e, links);
            std::ostringstream text;
            text << "code " << e.record.code_size << ", cold " << e.record.cold_size
                 << ", native " << e.record.native_insns << ", entries "
                 << e.record.link_code_offset << " and " << e.record.call_code_offset
                 << ", links " << links.size() << ", policy " << e.key.ir_policy
                 << ", residency " << e.key.cold_residency;
            out = text.str();
        });
        return out;
    };
    enum Arm { kNoHelpers, kHelpers, kHelpersNeverCome, kArms };
    std::string shapes[kArms][3];
    const GuestAddr blocks[3] = {kFunctions, kFunctions + 5, kFunctions + kCalleeOffset};
    place_function(kFunctions, 7);
    for (int arm = kNoHelpers; arm < kArms; ++arm) {
        FreshTranslator::reset();
        std::optional<Tier1Helpers> helpers;
        if (arm == kHelpers) helpers.emplace(m_memory, m_thunks);
        if (arm == kHelpersNeverCome) Tier1Queue::open(m_memory);
        start(1, kFunctions);
        EXPECT_TRUE(all_reach(7));
        for (const GuestAddr at : blocks) {
            // Called on its own: the function's final code covers the others.
            ASSERT_TRUE(m_memory.write_u64(data(0) + kFunction, at).is_ok());
            EXPECT_TRUE(eventually([&] { return !tier1_of(at).empty(); })) << std::hex << at;
        }
        for (usize i = 0; i < 3; ++i) shapes[arm][i] = tier1_of(blocks[i]);
        stop();
        if (arm == kHelpersNeverCome) Tier1Queue::close();
    }
    for (usize i = 0; i < 3; ++i) {
        EXPECT_EQ(shapes[kNoHelpers][i], shapes[kHelpers][i]) << "block " << i;
        EXPECT_EQ(shapes[kNoHelpers][i], shapes[kHelpersNeverCome][i]) << "block " << i;
    }
}

// Code is rewritten, protected and unmapped while helpers translate it, and
// other code takes its address. Each address is rewritten less often than the
// limit that sends a block to the interpreter.
//
// A guest thread that writes code fails the links into it itself. A writer
// without a translator (another process) leaves that to the other threads.
TEST_P(Tier1HelpersTest, RewrittenAndUnmappedCodeNeverRunsAgain) {
    constexpr u32 kThreads = 3, kRounds = 60, kRewrites = 4, kAddresses = 3;
    for (const bool guest_writer : {true, false}) {
        SCOPED_TRACE(guest_writer ? "written by a guest thread" : "written from outside");
        FreshTranslator::reset();
        const auto before = Tier1Queue::stats();
        const Tier1Helpers helpers(m_memory, m_thunks);
        cpu::jit::BlockCache writer_cache;
        JitCompiler writer(m_memory);
        if (guest_writer) writer.set_block_cache(&writer_cache);
        const auto address = [](u32 round) {
            return kFunctions + (round % kAddresses) * kFunctionBytes;
        };
        u32 version = 1;
        place_function(address(0), version);
        start(kThreads, address(0));
        bool ok = all_reach(version);
        for (u32 round = 0; ok && round < kRounds; ++round) {
            if (round != 0) {
                place_function(address(round), ++version);
                for (u32 t = 0; t < kThreads; ++t) {
                    ASSERT_TRUE(m_memory.write_u64(data(t) + kFunction, address(round)).is_ok());
                }
                announce(version);
                ok = all_settle(version);
                // Nobody calls it any more; a helper may still be at it.
                ASSERT_TRUE(m_memory.unmap_region(address(round - 1), kFunctionBytes).is_ok());
            }
            for (u32 i = 0; ok && i < kRewrites; ++i) {
                // From "the request was just made" to "long since adopted".
                std::this_thread::sleep_for(std::chrono::microseconds(20u << (round % 6)));
                rewrite(address(round), ++version);
                announce(version);
                if (i % 2 == 1) ok = all_settle(version);
            }
        }
        EXPECT_TRUE(ok) << "a thread stays on code that version " << version << " replaced";
        stop();
        writer.set_block_cache(nullptr);
        EXPECT_GT(Tier1Queue::stats().queued, before.queued);
        ASSERT_TRUE(m_memory.unmap_region(address(kRounds - 1), kFunctionBytes).is_ok());
        if (HasFailure()) return;
    }
}

// The helpers go while the program runs: what they had not begun is compiled
// by the threads that need it.
TEST_P(Tier1HelpersTest, TheProgramOutlivesItsHelpers) {
    u32 version = 1;
    place_function(kFunctions, version);
    for (int round = 0; round < 3; ++round) {
        std::optional<Tier1Helpers> helpers;
        helpers.emplace(m_memory, m_thunks);
        if (round == 0) start(2, kFunctions);
        std::this_thread::sleep_for(std::chrono::microseconds(100 * round));
        helpers.reset();
        rewrite(kFunctions, ++version);
        EXPECT_TRUE(all_reach(version));
    }
    // Without them a block that becomes hot is still compiled.
    const u64 promoted = JitCompiler::ir_tier_stats().promotions;
    rewrite(kFunctions, ++version);
    EXPECT_TRUE(all_reach(version));
    EXPECT_TRUE(eventually([&] { return JitCompiler::ir_tier_stats().promotions > promoted; }));
    stop();
}

// The code changes after the request was made, and once more after a helper
// decoded it: neither request may leave a translation or a hot identity.
TEST_P(Tier1HelpersTest, ARequestForReplacedCodeCompilesNothing) {
    place_function(kFunctions, 1);
    const GuestAddr at = kFunctions + 5;
    JitCompileMemo::enable_compile_memo();
    // A thread of its own: the compile leaves its thread at a helper's class.
    std::thread([&] {
        const auto decoded = [&] { return decode_basic_block(m_memory, at, GetParam()); };
        const auto hash_of = [&](const cpu::jit::BasicBlock& block) {
            std::vector<u8> bytes(block.byte_length);
            EXPECT_TRUE(m_memory.read_bytes(at, bytes.data(), bytes.size()).is_ok());
            return fnv1a64_bytes(bytes.data(), bytes.size());
        };
        const u64 promoted = JitCompiler::ir_tier_stats().promotions;
        JitCompiler compiler(m_memory);
        const auto old_block = decoded();
        const QueuedTier1 old_job{at, hash_of(old_block), 0, GetParam()};
        rewrite(kFunctions, 2);
        EXPECT_FALSE(compiler.compile_queued_tier1(decoded(), old_job)) << "decoded after";
        EXPECT_FALSE(compiler.compile_queued_tier1(old_block, old_job)) << "decoded before";
        EXPECT_EQ(JitCompiler::ir_tier_stats().promotions, promoted);

        const auto block = decoded();
        const QueuedTier1 job{at, hash_of(block), 0, GetParam()};
        EXPECT_NE(job.code_hash, old_job.code_hash);
        EXPECT_TRUE(compiler.compile_queued_tier1(block, job)) << "the same request, in time";
        EXPECT_EQ(JitCompiler::ir_tier_stats().promotions, promoted + 1);
    }).join();
}

// A 32-bit program may run code from a page that only allows reading and
// writing: a helper then compiles it as the program's own thread would.
TEST_P(Tier1HelpersTest, AHelperCompilesWhatTheProgramMayRun) {
    GuestMemory memory(/*require_execute_permission=*/GetParam());
    const auto function = function_bytes(1, 40);
    ASSERT_TRUE(memory.map_region(kFunctions, kFunctionBytes, MemoryProtection::ReadWrite).is_ok());
    ASSERT_TRUE(memory.write_bytes(kFunctions, function.data(), function.size()).is_ok());
    JitCompileMemo::enable_compile_memo();
    std::thread([&] {
        const GuestAddr at = kFunctions + 5;
        const auto block = decode_basic_block(memory, at, GetParam());
        if (GetParam()) {
            EXPECT_EQ(block.instruction_count, 0u);
            return;
        }
        ASSERT_NE(block.byte_length, 0u);
        const QueuedTier1 job{at, fnv1a64_bytes(function.data() + 5, block.byte_length), 0, false};
        JitCompiler compiler(memory);
        EXPECT_TRUE(compiler.compile_queued_tier1(block, job));
    }).join();
}

// The process ends while many requests are open: the helpers drop them.
TEST_P(Tier1HelpersTest, AnExitDoesNotWaitForOpenRequests) {
    place_function(kFunctions, 1);
    start(2, kFunctions);
    std::optional<Tier1Helpers> helpers;
    helpers.emplace(m_memory, m_thunks);
    for (u32 i = 0; i < 200; ++i) {
        const QueuedTier1 job{kFunctions + 10 + i % 40 * 6, u64{i} + 1, 0, GetParam()};
        (void)Tier1Queue::ask(m_memory, job, 0);
    }
    const auto begin = Clock::now();
    helpers.reset();
    EXPECT_LT(Clock::now() - begin, std::chrono::seconds(1));
    EXPECT_EQ(Tier1Queue::ask(m_memory, {kFunctions, 1, 0, GetParam()}, 0),
              Tier1Queue::Answer::Compile);
    EXPECT_TRUE(all_reach(1));
    stop();
}

namespace {

QueuedTier1 job_at(GuestAddr start) { return {start, start * 3, 0, true}; }

}  // namespace

TEST(Tier1QueueTest, WithoutHelpersTheCallerCompiles) {
    GuestMemory memory;
    EXPECT_EQ(Tier1Queue::ask(memory, job_at(0x1000), 1), Tier1Queue::Answer::Compile);
    Tier1Queue::open(memory);
    GuestMemory other;
    EXPECT_EQ(Tier1Queue::ask(other, job_at(0x1000), 1), Tier1Queue::Answer::Compile);
    EXPECT_EQ(Tier1Queue::ask(memory, job_at(0x1000), 1), Tier1Queue::Answer::Wait);
    Tier1Queue::close();
    EXPECT_EQ(Tier1Queue::ask(memory, job_at(0x1000), 1), Tier1Queue::Answer::Compile);
    QueuedTier1 job;
    EXPECT_FALSE(Tier1Queue::take(job));
    EXPECT_FALSE(Tier1Queue::take(job)) << "every helper has to hear of the end";
}

void pass(u32 microseconds) {
    std::this_thread::sleep_for(std::chrono::microseconds(microseconds));
}

// On a full machine a new helper may not have had a core at all.
TEST(Tier1QueueTest, AHelperThatHasNotRunYetIsRaisedToo) {
    GuestMemory memory;
    Tier1Queue::open(memory);
    Tier1Queue::enlist(pthread_self());
    const auto before = Tier1Queue::stats();
    ASSERT_EQ(Tier1Queue::ask(memory, job_at(0x1000), 1), Tier1Queue::Answer::Wait);
    pass(Tier1Queue::kPatienceUs + 100);
    EXPECT_EQ(Tier1Queue::ask(memory, job_at(0x1000), 1), Tier1Queue::Answer::Wait);
    EXPECT_EQ(Tier1Queue::stats().raised, before.raised + 1);
    Tier1Queue::close();
    QueuedTier1 job;
    EXPECT_FALSE(Tier1Queue::take(job));
}

TEST(Tier1QueueTest, AnOldRequestRaisesTheHelpersAndIsThenTakenBack) {
    GuestMemory memory;
    Tier1Queue::open(memory);
    Tier1Queue::enlist(pthread_self());  // this thread is a helper
    QueuedTier1 job;
    ASSERT_EQ(Tier1Queue::ask(memory, job_at(0x3000), 9), Tier1Queue::Answer::Wait);
    ASSERT_TRUE(Tier1Queue::take(job));
    const auto before = Tier1Queue::stats();
    EXPECT_EQ(Tier1Queue::ask(memory, job_at(0x1000), 1), Tier1Queue::Answer::Wait);
    EXPECT_EQ(Tier1Queue::ask(memory, job_at(0x2000), 2), Tier1Queue::Answer::Wait);
    pass(Tier1Queue::kPatienceUs + 100);
    EXPECT_EQ(Tier1Queue::ask(memory, job_at(0x3000), 9), Tier1Queue::Answer::Wait)
        << "a helper is at it";
    EXPECT_EQ(Tier1Queue::stats().raised, before.raised + 1);
    EXPECT_EQ(Tier1Queue::ask(memory, job_at(0x3000), 9), Tier1Queue::Answer::Wait);
    EXPECT_EQ(Tier1Queue::stats().raised, before.raised + 1) << "raised once";
    pass(Tier1Queue::kTakeOverUs);
    EXPECT_EQ(Tier1Queue::ask(memory, job_at(0x3000), 9), Tier1Queue::Answer::Wait)
        << "however long it runs, nobody compiles it a second time";
    // Another translation of the same block only joins the request.
    EXPECT_EQ(Tier1Queue::ask(memory, job_at(0x1000), 3), Tier1Queue::Answer::Wait);
    EXPECT_EQ(Tier1Queue::ask(memory, job_at(0x1000), 1), Tier1Queue::Answer::Compile);
    EXPECT_EQ(Tier1Queue::stats().taken_back, before.taken_back + 1);
    Tier1Queue::finished(job, false);
    ASSERT_TRUE(Tier1Queue::take(job));
    EXPECT_EQ(job.start, 0x2000u) << "a request that was taken back is not compiled again";
    Tier1Queue::finished(job, false);
    // Nothing old is left: the next old request raises again.
    ASSERT_EQ(Tier1Queue::ask(memory, job_at(0x4000), 4), Tier1Queue::Answer::Wait);
    ASSERT_TRUE(Tier1Queue::take(job));
    pass(Tier1Queue::kPatienceUs + 100);
    EXPECT_EQ(Tier1Queue::ask(memory, job_at(0x4000), 4), Tier1Queue::Answer::Wait);
    EXPECT_EQ(Tier1Queue::stats().raised, before.raised + 2);
    Tier1Queue::close();
    EXPECT_FALSE(Tier1Queue::take(job));
}

TEST(Tier1QueueTest, AFullQueueSendsTheCallerToCompile) {
    GuestMemory memory;
    Tier1Queue::open(memory);
    for (u32 i = 0; i < Tier1Queue::kMaxWaiting; ++i) {
        ASSERT_EQ(Tier1Queue::ask(memory, job_at(0x1000 + i * 16), i + 1),
                  Tier1Queue::Answer::Wait);
    }
    const GuestAddr late = 0x1000 + Tier1Queue::kMaxWaiting * 16;
    EXPECT_EQ(Tier1Queue::ask(memory, job_at(late), 999), Tier1Queue::Answer::Compile);
    QueuedTier1 job;
    ASSERT_TRUE(Tier1Queue::take(job));
    EXPECT_EQ(job.start, 0x1000u) << "the oldest first";
    EXPECT_EQ(Tier1Queue::ask(memory, job_at(late), 999), Tier1Queue::Answer::Wait);
    cpu::jit::JitCodeArena::set_behind_game(true);
    EXPECT_EQ(Tier1Queue::ask(memory, job_at(0x8000), 1000), Tier1Queue::Answer::Compile);
    cpu::jit::JitCodeArena::set_behind_game(false);
    Tier1Queue::close();
    EXPECT_FALSE(Tier1Queue::take(job));
}
