/// @file test_critical_section_x86_guest_stress.cpp
/// @brief The x86 guest critical-section fast paths and the host halves of the
///        accelerated protocol, contending on one section from many threads.
///
/// The 32-bit half of test_critical_section_x64_guest_stress.cpp: the bytes
/// guest_accel.cpp emits run through the JIT on several threads at once, their
/// tail-jumps calling the real host halves, while another thread uses the host
/// API on the same section. An aligned section is the guest's LockCount word;
/// a misaligned one (a packed structure, which Windows permits) is the host's
/// own mutex, and every caller has to take that same route: a guest that takes
/// the word while the host takes the mutex owns the section beside another
/// thread, and a mutex the guest's release never unlocks strands every later
/// waiter.

#include <gtest/gtest.h>
#include <vitreo/common.hpp>
#include <winapi/system/ntdll/sync/critical_section.hpp>
#include <winapi/system/ntdll/thread/thread.hpp>
#include <winapi/msvcrt/guest_accel.hpp>
#include <core/cpu/state/cpu_state.hpp>
#include <core/cpu/jit/jit_compiler.hpp>
#include <core/memory/guest_memory.hpp>
#include "../cpu/jit_dispatch_execute.hpp"
#include "runtime/execution/block_decoder.hpp"

#include <atomic>
#include <chrono>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

using namespace vitreo;
using namespace vitreo::winapi;

namespace {

constexpr GuestAddr kCode = 0x00100000;
constexpr GuestAddr kSections = 0x00200000;
constexpr GuestAddr kTebs = 0x00300000;    // one 0x1000 TEB per thread
constexpr GuestAddr kStacks = 0x00400000;  // one 0x1000 stack per thread
// Never mapped: the host takes over where a tail-jump lands.
constexpr u32 kEnterSlow = 0x00180000;
constexpr u32 kLeaveWake = 0x00180010;
constexpr u32 kLeaveHost = 0x00180020;
constexpr u32 kOther = 0x00180030;
constexpr u32 kRet = 0x00180040;
constexpr u32 kGuestThreads = 4;
constexpr u32 kIters = 20000;

class CsX86GuestStress : public ::testing::Test {
protected:
    static void SetUpTestSuite() { unsetenv("VITREO_NO_CS_ACCEL"); }

    void SetUp() override {
        ASSERT_TRUE(memory.enable_linear_reservation(0x1000000));
        ASSERT_TRUE(memory.map_region(kCode, 0x1000,
                                      MemoryProtection::ReadWriteExecute).is_ok());
        ASSERT_TRUE(memory.map_region(kSections, 0x1000,
                                      MemoryProtection::ReadWrite).is_ok());
        ASSERT_TRUE(memory.map_region(kTebs, 0x1000 * kGuestThreads,
                                      MemoryProtection::ReadWrite).is_ok());
        ASSERT_TRUE(memory.map_region(kStacks, 0x1000 * kGuestThreads,
                                      MemoryProtection::ReadWrite).is_ok());
        blob = build_guest_crt_code(kCode, /*include_critical_sections=*/true);
        for (const auto& [slot, name] : blob.extern_fixups) {
            const u32 target =
                name == "kernel32.dll!__vitreo_cs_enter_slow"   ? kEnterSlow
                : name == "kernel32.dll!__vitreo_cs_leave_wake" ? kLeaveWake
                : name == "kernel32.dll!__vitreo_cs_leave"      ? kLeaveHost
                                                                : kOther;
            const u32 rel = target - (static_cast<u32>(kCode + slot) + 4u);
            std::memcpy(blob.code.data() + slot, &rel, sizeof(rel));
        }
        ASSERT_TRUE(memory.write_bytes(kCode, blob.code.data(),
                                       blob.code.size()).is_ok());
        mgr = std::make_unique<CriticalSectionManager>(memory);
        mgr->note_bitness(false);
    }

    [[nodiscard]] u32 entry(const char* name) const {
        for (const auto& [n, address] : blob.entries) {
            if (n == name) return address;
        }
        return 0;
    }

    /// One guest thread: its own TEB (ClientId.UniqueThread = tid, the id
    /// the host side also uses), stack, CPU and JIT.
    struct GuestThread {
        CsX86GuestStress* t;
        u32 index;
        u32 tid;
        cpu::jit::JitCompiler jit;
        std::unordered_map<GuestAddr, cpu::jit::CompiledBlock*> blocks;
        cpu::CpuState cpu;
        GuestThread(CsX86GuestStress* test, u32 i)
            : t(test), index(i), tid(0x100 + 4 * i), jit(test->memory) {}

        /// stdcall fn(cs); the host serves its tail-jumps.
        [[nodiscard]] bool call(u32 fn, u32 cs) {
            cpu.init_protected_mode();
            cpu.seg.fs_desc.base = kTebs + 0x1000ull * index;
            const u32 sp = static_cast<u32>(kStacks + 0x1000ull * index + 0xF00);
            (void)t->memory.write_u32(sp, kRet);
            (void)t->memory.write_u32(sp + 4, cs);
            cpu.set_sp(sp);
            cpu.rip = fn;
            for (int hops = 0; hops < 64; ++hops) {
                const u32 rip = static_cast<u32>(cpu.rip);
                if (rip == kRet) {
                    // The callee pops its argument.
                    EXPECT_EQ(static_cast<u32>(cpu.sp()), sp + 8);
                    return true;
                }
                if (rip >= kEnterSlow && rip < kRet) {
                    if (rip == kEnterSlow) t->mgr->enter_slow(cs);
                    else if (rip == kLeaveWake) t->mgr->leave_wake(cs);
                    else if (rip == kLeaveHost) t->mgr->leave(cs);
                    else break;
                    cpu.rip = t->memory.read_u32(sp).value_or(0);
                    cpu.set_sp(sp + 8);
                    continue;
                }
                auto& compiled = blocks[rip];
                if (compiled == nullptr) {
                    cpu::jit::BasicBlock block =
                        cli::decode_basic_block(t->memory, rip, /*is_64bit=*/false);
                    compiled = jit.compile(block);
                    if (compiled == nullptr) break;
                }
                if (cpu::jit::test::execute_like_dispatcher(jit, *compiled, cpu) !=
                    cpu::jit::JitExecResult::Continue) {
                    break;
                }
            }
            ADD_FAILURE() << "guest call stopped at 0x" << std::hex << cpu.rip;
            return false;
        }
    };

    void run(GuestAddr cs);

    GuestMemory memory;
    CrtAccelBlob blob;
    std::unique_ptr<CriticalSectionManager> mgr;
};

void CsX86GuestStress::run(GuestAddr cs) {
    ASSERT_FALSE(mgr->initialize(cs).has_value());
    const u32 enter = entry("kernel32.dll!EnterCriticalSection");
    const u32 leave = entry("kernel32.dll!LeaveCriticalSection");
    ASSERT_NE(enter, 0u);
    ASSERT_NE(leave, 0u);

    std::atomic<int> inside{0};
    std::atomic<u32> overlaps{0};
    std::atomic<u32> finished{0};
    long long counter = 0;  // guarded by the section alone
    std::atomic<bool> go{false};
    const auto critical = [&] {
        if (inside.fetch_add(1, std::memory_order_acq_rel) != 0) overlaps.fetch_add(1);
        ++counter;
        inside.fetch_sub(1, std::memory_order_acq_rel);
    };

    std::vector<std::thread> threads;
    for (u32 i = 0; i < kGuestThreads; ++i) {
        threads.emplace_back([&, i] {
            GuestThread g(this, i);
            ThreadManager::set_current_thread_id(g.tid);
            (void)memory.write_u32(kTebs + 0x1000ull * i + 0x24, g.tid);
            while (!go.load(std::memory_order_acquire)) {}
            const u32 section = static_cast<u32>(cs);
            bool ok = true;
            for (u32 k = 0; ok && k < kIters; ++k) {
                ok = g.call(enter, section);
                const bool twice = (k & 15) == 5;  // recursion by the owner
                if (twice) ok = ok && g.call(enter, section);
                critical();
                if (twice) ok = ok && g.call(leave, section);
                ok = ok && g.call(leave, section);
            }
            finished.fetch_add(1);
        });
    }
    threads.emplace_back([&] {
        ThreadManager::set_current_thread_id(0x900);
        while (!go.load(std::memory_order_acquire)) {}
        for (u32 k = 0; k < kIters; ++k) {
            mgr->enter(cs);
            critical();
            mgr->leave(cs);
        }
        finished.fetch_add(1);
    });
    go.store(true, std::memory_order_release);
    // A stranded waiter fails the test instead of hanging it.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (finished.load() != kGuestThreads + 1 &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_EQ(finished.load(), kGuestThreads + 1) << "a waiter was stranded";
    if (finished.load() != kGuestThreads + 1) mgr->begin_shutdown();
    for (auto& th : threads) th.join();

    EXPECT_EQ(overlaps.load(), 0u) << "two threads owned the section at once";
    EXPECT_EQ(counter, static_cast<long long>(kGuestThreads + 1) * kIters);
    EXPECT_EQ(memory.read_u32(cs + 0x04).value_or(0), 0xFFFFFFFFu) << "LockCount free";
    EXPECT_EQ(memory.read_u32(cs + 0x08).value_or(9), 0u) << "RecursionCount";
    EXPECT_EQ(memory.read_u32(cs + 0x0C).value_or(9), 0u) << "OwningThread";
}

}  // namespace

TEST_F(CsX86GuestStress, GuestAndHostHalvesExclude) { run(kSections); }

TEST_F(CsX86GuestStress, MisalignedSectionStillExcludes) {
    run(kSections + 0x32);  // LockCount at +0x36: 2-byte aligned only
}
