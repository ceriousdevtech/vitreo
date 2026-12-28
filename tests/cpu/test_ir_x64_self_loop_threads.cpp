// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file test_ir_x64_self_loop_threads.cpp
/// @brief A guest thread in a block that branches back to its own start, and
///        what another thread does to it: SuspendThread, GetThreadContext,
///        SetThreadContext, and a write to the loop's code.
///
/// The loop keeps its state in host registers while it runs
/// (test_ir_x64_self_loop.cpp). Both sides are the runtime's own here: the
/// thread is in run_execution_loop, and the other one goes through
/// ThreadSuspendRegistry and GuestMemory.

#if defined(__aarch64__)
#include "core/cpu/jit/jit_compile_memo.hpp"
#include "ir_x64_self_loop_fixture.hpp"
#include "runtime/execution/guest_run_loop.hpp"
#include "runtime/execution/launch_request.hpp"
#include "winapi/core/thunk_registry.hpp"
#include "winapi/kernel32/process/process.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "winapi/system/ntdll/thread/thread_suspend.hpp"

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

using namespace vitreo;
using namespace vitreo::cpu;
using namespace vitreo::cpu::jit;
using namespace vitreo::cpu::jit::test::ir_x64_self_loop;

namespace {

using IrX64SelfLoopThreads = IrX64SelfLoop;

/// Ends the program with a message if its scope lasts longer than this: a guest
/// loop that nothing can stop cannot be joined either.
class TimeLimit {
public:
    TimeLimit(const char* what, std::chrono::seconds limit)
        : m_thread([this, what, limit] {
              std::unique_lock lock(m_mutex);
              if (m_changed.wait_for(lock, limit, [this] { return m_done; })) return;
              std::fprintf(stderr, "FATAL: %s: not finished after %lld s\n", what,
                           static_cast<long long>(limit.count()));
              std::abort();
          }) {}
    ~TimeLimit() {
        {
            const std::lock_guard lock(m_mutex);
            m_done = true;
        }
        m_changed.notify_one();
        m_thread.join();
    }
    TimeLimit(const TimeLimit&) = delete;
    TimeLimit& operator=(const TimeLimit&) = delete;

private:
    std::mutex m_mutex;
    std::condition_variable m_changed;
    bool m_done{false};
    std::thread m_thread;
};

/// A guest thread: the run loop on a host thread of its own. It is suspended
/// before its first instruction.
class GuestThread {
public:
    GuestThread(GuestMemory& memory, const CpuState& start) : m_cpu(start), m_tid(next_tid()) {
        registry().request_suspend(m_tid);
        m_thread = std::thread([this, &memory] {
            winapi::ThreadManager::set_current_thread_id(m_tid);
            winapi::ProcessManager process;
            winapi::ThunkRegistry thunks(0x70000000);
            m_result = cli::run_execution_loop(m_cpu, memory, thunks, process, cli::RunConfig{});
        });
        while (!parked()) std::this_thread::yield();
    }
    ~GuestThread() {
        if (m_thread.joinable()) (void)leave();
    }
    GuestThread(const GuestThread&) = delete;
    GuestThread& operator=(const GuestThread&) = delete;

    /// SuspendThread and GetThreadContext.
    CpuState suspend() {
        CpuState state;
        EXPECT_TRUE(registry().request_suspend(m_tid));
        EXPECT_TRUE(parked());
        EXPECT_TRUE(registry().capture(m_tid, state));
        return state;
    }
    /// SetThreadContext, on a suspended thread.
    void set(const CpuState& state) { EXPECT_TRUE(registry().apply(m_tid, state)); }
    void resume() { registry().request_resume(m_tid); }
    /// Send the thread back to its creator, wherever it is, and wait for it.
    const cli::RunResult& leave() {
        CpuState state = suspend();
        state.rip = cli::PROCESS_RETURN_SENTINEL;
        set(state);
        resume();
        resume();   // it may have been suspended already
        return join();
    }
    /// Wait for the thread to return from its first function.
    const cli::RunResult& join() {
        m_thread.join();
        return m_result;
    }
    [[nodiscard]] const CpuState& cpu() const { return m_cpu; }

private:
    static winapi::ThreadSuspendRegistry& registry() {
        return winapi::ThreadSuspendRegistry::instance();
    }
    static u32 next_tid() {
        static u32 last = 0x5E1F000;
        return last += 4;
    }
    [[nodiscard]] bool parked() const {
        for (const auto& sample : registry().sample_threads())
            if (sample.tid == m_tid) return sample.parked;
        return false;
    }

    CpuState m_cpu;
    u32 m_tid;
    cli::RunResult m_result;
    std::thread m_thread;
};

const Bytes kLoadOut{0x49, 0x8B, 0x01};   // mov rax, [r9]
/// movdqu xmm2, [r9] ; paddd xmm1, xmm2 ; pxor xmm9, xmm1
const Bytes kXmmCount{0xF3, 0x41, 0x0F, 0x6F, 0x11, 0x66, 0x0F, 0xFE, 0xCA,
                      0x66, 0x44, 0x0F, 0xEF, 0xC9};
/// mov eax, 0x77 ; ret: what the thread runs behind the loop.
const Bytes kReturn77{0xB8, 0x77, 0x00, 0x00, 0x00, 0xC3};

constexpr u64 kEndless = u64{1} << 62;

/// How often an endless loop went round, by its count.
u64 iterations(const CpuState& from, const CpuState& to) {
    const i64 n = static_cast<i64>(to.gpr.rcx - from.gpr.rcx);
    return static_cast<u64>(n < 0 ? -n : n);
}

// Another thread suspends one that is in a loop without an end. It has to come
// back to the dispatcher for that, within 65536 iterations, and GetThreadContext
// then shows what the interpreter has after as many of them.
TEST_P(IrX64SelfLoopThreads, AnotherThreadSuspendsAnEndlessLoop) {
    const std::vector<Loop> endless{
        {"xmm ; sub", kLoadOut + kXmmCount + kSub1, kJne},
        {"add ; lea ; cmp", kLoadOut + kXmmCount + kNext + kUp + kCmpRdx, kJne},
        // SETB reads the flags of the iteration before, in a counted cold piece.
        {"setb ; xmm ; add ; sub",
         kLoadOut + Bytes{0x0F, 0x92, 0xC3} + kXmmCount + kNext + kSub1, kJne},
        {"inc ; xmm ; add ; sub",
         Bytes{0x48, 0xFF, 0xC3} + kLoadOut + kXmmCount + kNext + kSub1, kJne},
        {"xmm ; add ; dec", kLoadOut + kXmmCount + kNext + Bytes{0x48, 0xFF, 0xC9}, kJne},
        {"r12 ; r13 ; r15 ; sub",
         kLoadOut + Bytes{0x49, 0x01, 0xC4, 0x4D, 0x31, 0xE5, 0x4F, 0x8D, 0x3C, 0x2E} +
             kXmmCount + kSub1, kJne},
        // cmp rax, rdx ; je out: never taken.
        {"side exit ; xmm ; sub",
         kLoadOut + Bytes{0x48, 0x39, 0xD0, 0x74, 0x40} + kXmmCount + kSub1, kJne},
        {"store ; sub",
         kLoadOut + kXmmCount + Bytes{0x49, 0x89, 0x49, 0x20} + kNext + kSub1, kJne},
    };
    const auto suspend_and_compare = [&](const Bytes& code) {
        ASSERT_TRUE(memory.write_bytes(kCode, code.data(), code.size()).is_ok());
        const CpuState start = seed(0, kEndless, false);
        ASSERT_TRUE(memory.write_u64(start.sp(), cli::PROCESS_RETURN_SENTINEL).is_ok());
        GuestThread guest(memory, start);
        CpuState parked = guest.suspend();   // twice now: both are undone below
        guest.resume();
        u32 compared = 0;
        for (u32 round = 0; round < 400 && compared < 6 && !HasFailure(); ++round) {
            CpuState from = parked;
            from.gpr = start.gpr;
            from.sse = start.sse;
            from.flags = start.flags;
            from.rip = start.rip;
            guest.set(from);
            guest.resume();
            std::this_thread::sleep_for(std::chrono::microseconds(20 * (round % 12)));
            parked = guest.suspend();
            const u64 n = iterations(from, parked);
            // Not started yet, or too far for the interpreter.
            if (n == 0 || n > 300000) continue;
            SCOPED_TRACE(testing::Message() << "suspended after " << n << " iterations");
            CpuState oracle = from;
            Interpreter interpreter(oracle, memory);
            // Tier 0 may stop in front of the branch as well as behind it.
            for (u64 i = 0; oracle.gpr.rcx != parked.gpr.rcx || oracle.rip != parked.rip; ++i) {
                ASSERT_LT(i, 32 * (n + 1)) << "stopped where the interpreter never is";
                ASSERT_TRUE(stepped(interpreter));
            }
            expect_same(parked, oracle);
            ++compared;
        }
        EXPECT_EQ(compared, 6u);
        EXPECT_TRUE(guest.leave().success);
    };
    for (const Loop& loop : endless) {
        SCOPED_TRACE(loop.what);
        const TimeLimit limit(loop.what, std::chrono::seconds(60));
        CompiledBlock* native = compile(with_branch(loop));
        ASSERT_NE(native, nullptr);
        ASSERT_TRUE(memory.write_u64(kOut, 0x0000000500000003ull).is_ok());
        ASSERT_TRUE(memory.write_u64(kOut + 8, 0x0000000B00000007ull).is_ok());

        CpuState state = seed(0, kEndless, true);
        for (u32 i = 0; i < 40; ++i) {
            const CpuState before = state;
            (void)test::execute_like_dispatcher(*jit, *native, state);
            ASSERT_EQ(state.rip, kCode);
            ASSERT_GT(iterations(before, state), 0u);
            ASSERT_LE(iterations(before, state), 65536u) << "return " << i;
        }

        for (const bool tier0_first : {false, true}) {
            SCOPED_TRACE(tier0_first ? "tier 0, then tier 1 while it runs" : "tier 1");
            if (tier0_first) {
                JitCompiler::set_ir_tier_threshold_for_test(test::IrTier0FirstCompile::kTieredThreshold);
                JitCompileMemo::clear_compile_memo();
            }
            suspend_and_compare(with_branch(loop) + kReturn77);
            JitCompiler::set_ir_tier_threshold_for_test(0);
            if (HasFailure()) return;
        }
    }
}

// Another thread rewrites an instruction of a loop that is running. A thread
// that was suspended and resumed since has executed a serializing instruction,
// so the new bytes are what it runs; and a loop that never stops by itself still
// gets to see them. The bytes come from the host (WriteProcessMemory) or from
// translated code of another guest thread.
TEST_P(IrX64SelfLoopThreads, AnotherThreadRewritesARunningLoop) {
    constexpr GuestAddr kWriter = 0x220010000ull;
    ASSERT_TRUE(memory.map_region(kWriter, 0x1000, MemoryProtection::ReadWriteExecute));
    const Bytes writer{0x88, 0x10, 0xB8, 0x77, 0x00, 0x00, 0x00, 0xC3};   // mov [rax], dl ; ...
    ASSERT_TRUE(memory.write_bytes(kWriter, writer.data(), writer.size()).is_ok());
    const Loop loop{"lea r8, [r8+1] ; xmm ; sub",
                    Bytes{0x4D, 0x8D, 0x40, 0x01} + kLoadOut + kXmmCount + kSub1, kJne};
    const Bytes code = with_branch(loop) + kReturn77;
    const GuestAddr step = kCode + 3, branch = kCode + loop.body.size();
    // A block that is rewritten again and again is interpreted from then on.
    // Each case forgets the writes before it, so that it meets a translated loop.
    for (const auto& [by_guest, steps] : std::vector<std::pair<bool, Bytes>>{
             {false, {}}, {true, {}}, {false, {3}}, {true, {3}}, {false, {3, 7, 2, 5}},
             {true, {3, 7, 2, 5}}}) {
        SCOPED_TRACE(testing::Message() << steps.size() << " steps written by "
                                        << (by_guest ? "a guest thread" : "the host"));
        const TimeLimit limit("a rewritten loop", std::chrono::seconds(60));
        JitCompileMemo::clear_compile_memo();
        ASSERT_NE(compile(with_branch(loop)), nullptr);
        ASSERT_TRUE(memory.write_bytes(kCode, code.data(), code.size()).is_ok());
        ASSERT_TRUE(memory.write_u64(kOut, 0x0000000500000003ull).is_ok());
        ASSERT_TRUE(memory.write_u64(kOut + 8, 0x0000000B00000007ull).is_ok());
        const CpuState start = seed(0, kEndless, false);
        ASSERT_TRUE(memory.write_u64(start.sp(), cli::PROCESS_RETURN_SENTINEL).is_ok());
        const auto rewrite = [&, guest_writes = by_guest](GuestAddr at, u8 byte) {
            if (!guest_writes) {
                ASSERT_TRUE(memory.write_u8(at, byte).is_ok());
                return;
            }
            CpuState cpu = seed(0, 0, false);
            cpu.rip = kWriter;
            cpu.set_sp(kOut + 0xF00);
            cpu.gpr.rax = at;
            cpu.gpr.rdx = byte;
            ASSERT_TRUE(memory.write_u64(cpu.sp(), cli::PROCESS_RETURN_SENTINEL).is_ok());
            GuestThread other(memory, cpu);
            other.resume();
            ASSERT_EQ(other.join().exit_code, 0x77);
        };
        GuestThread guest(memory, start);
        guest.resume();
        Bytes sequence = steps;
        sequence.push_back(0);   // the last one stays
        u8 by = 1;
        for (const u8 next : sequence) {
            SCOPED_TRACE(testing::Message() << "step " << unsigned(by));
            // It is in the loop, and that is the one with the present bytes.
            CpuState a = guest.suspend(), b = a;
            for (u32 i = 0; i < 2000 && b.gpr.rcx + 200000 > a.gpr.rcx; ++i) {
                guest.resume();
                std::this_thread::sleep_for(std::chrono::microseconds(200));
                b = guest.suspend();
            }
            guest.resume();
            EXPECT_LT(b.gpr.rcx, a.gpr.rcx) << "the loop does not run";
            EXPECT_EQ(b.gpr.r8 - a.gpr.r8, by * (a.gpr.rcx - b.gpr.rcx));
            if (next == 0) break;
            rewrite(step, next);   // while it runs
            by = next;
        }
        // JNE becomes JE: the way out, and nobody suspends the thread for it.
        rewrite(branch, 0x74);
        const cli::RunResult& result = guest.join();
        EXPECT_TRUE(result.success);
        EXPECT_EQ(result.exit_code, 0x77);
        // XMM1 has the sum of every iteration, by whichever bytes it was made.
        const u32 n = static_cast<u32>(start.gpr.rcx - guest.cpu().gpr.rcx);
        u32 first[4], last[4];
        std::memcpy(first, &start.sse.xmm[1], sizeof first);
        std::memcpy(last, &guest.cpu().sse.xmm[1], sizeof last);
        constexpr u32 add[4] = {3, 5, 7, 11};
        for (u32 lane = 0; lane < 4; ++lane)
            EXPECT_EQ(last[lane], first[lane] + n * add[lane]) << "lane " << lane;
        if (HasFailure()) return;
    }
}

INSTANTIATE_TEST_SUITE_P(MemoryModel, IrX64SelfLoopThreads, ::testing::Bool(),
                         [](const ::testing::TestParamInfo<bool>& info) {
                             return info.param ? std::string("Linear")
                                               : std::string("RegionCache");
                         });

}  // namespace
#endif  // defined(__aarch64__)
