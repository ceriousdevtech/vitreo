// SPDX-License-Identifier: LGPL-2.1-only
//
// The crossings of one dispatch loop share a CrossingThread
// (runtime/execution/crossing_thread.hpp): what it keeps located -- the TEB's
// last error, the guest's stack page -- and what it leaves out must never show
// in what the guest or the export sees.
//
// Expected values come from the ABI and from Windows:
//   * the thread's last error is TEB.LastErrorValue, gs:[0x68] on x64 and
//     fs:[0x34] on x86, which guest code may read and write directly;
//   * RBX RBP RDI RSI R12-R15 XMM6-XMM15 and MXCSR's control bits (x64), EBX
//     EBP EDI ESI (x86) are the caller's (Learn, "x64 ABI conventions" and
//     "__stdcall").

#include <gtest/gtest.h>

#include "core/cpu/state/cpu_state.hpp"
#include "core/math/host_fenv.hpp"
#include "core/memory/guest_memory.hpp"
#include "runtime/execution/crossing_thread.hpp"
#include "runtime/execution/guest_run_loop.hpp"
#include "runtime/execution/thunk_direct.hpp"
#include "winapi/core/host_in_chain.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/core/thunk_registry.hpp"
#include "winapi/kernel32/process/process.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/thread/thread_suspend.hpp"

#include <array>
#include <cfenv>
#include <functional>
#include <limits>
#include <vector>

using namespace vitreo;
using namespace vitreo::cli;

namespace {

constexpr GuestAddr kCode = 0x20000;    // the nested guest function
constexpr GuestAddr kTeb = 0x30000;     // a region of its own
constexpr GuestAddr kStack = 0x40000;   // two pages
constexpr GuestAddr kReturn = 0x401000;
constexpr usize kPage = 0x1000;

class CrossingThreadTest : public ::testing::TestWithParam<bool> {
protected:
    void SetUp() override {
        ASSERT_TRUE(memory.map_region(kCode, 0x4000, MemoryProtection::ReadWrite).is_ok());
        ASSERT_TRUE(memory.map_region(kTeb, 0x4000, MemoryProtection::ReadWrite).is_ok());
        ASSERT_TRUE(memory.map_region(kStack, 0x4000, MemoryProtection::ReadWrite).is_ok());
        entry.handler = {&CrossingThreadTest::serve, this, 0};
        entry.stdcall_bytes = 24;  // six x86 slots; two stack arguments on x64
        entry.in_chain = winapi::InChainClass::A;
        entry.in_chain_only = true;
        entry.sync_last_error = true;
        winapi::set_last_error(0);
    }

    static void serve(void* self, winapi::Marshaler& m, u32) {
        static_cast<CrossingThreadTest*>(self)->body(m);
    }
    [[nodiscard]] bool is64() const { return GetParam(); }
    [[nodiscard]] GuestAddr last_error() const { return teb + (is64() ? 0x68 : 0x34); }

    void push_call(GuestAddr sp, u32 first) {
        const usize slot = is64() ? 8 : 4;
        const auto put = [&](GuestAddr at, u64 v) {
            ASSERT_TRUE((is64() ? memory.write_u64(at, v)
                                : memory.write_u32(at, static_cast<u32>(v))).is_ok());
        };
        put(sp, kReturn);
        for (u32 i = 0; i < 6; ++i) put(sp + slot * (1 + i), first + i);
    }
    void init(cpu::CpuState& cpu, GuestAddr sp) const {
        if (is64()) {
            cpu.init_long_mode();
            cpu.seg.gs_desc.base = teb;
        } else {
            cpu.init_protected_mode();
            cpu.seg.fs_desc.base = teb;
        }
        cpu.set_sp(sp);
        cpu.rip = 0x70000010;
    }
    DirectThunkResult cross(cpu::CpuState& cpu) {
        winapi::Marshaler marshaler(memory);
        marshaler.attach_cpu(cpu);
        winapi::ThreadSuspendRegistry::PublishGuard guard(0x7301, &cpu);
        return run_direct_thunk(entry, cpu, memory, marshaler, guard, nullptr, thread);
    }
    DirectThunkResult cross_briefly(cpu::CpuState& cpu) {
        winapi::Marshaler marshaler(memory);
        marshaler.attach_cpu(cpu);
        return run_brief_thunk(entry, cpu, memory, marshaler, thread);
    }
    DirectThunkResult cross_at(GuestAddr sp) {
        cpu::CpuState cpu;
        init(cpu, sp);
        return cross(cpu);
    }

    GuestMemory memory;
    winapi::DirectThunk entry{};
    GuestAddr teb{kTeb};
    std::function<void(winapi::Marshaler&)> body = [](winapi::Marshaler&) {};
    CrossingThread thread;
};

}  // namespace

TEST_P(CrossingThreadTest, LastErrorGoesInAndOutAtEveryCall) {
    push_call(kStack + 0x800, 0);
    u32 seen = 0, leave = 0;
    bool set = false;
    body = [&](winapi::Marshaler&) {
        seen = winapi::get_last_error();
        if (set) winapi::set_last_error(leave);
    };
    const auto teb_value = [&] { return memory.read_u32(last_error()).value_or(~0u); };
    // What the guest stored itself is what the export finds, and an export
    // that sets none leaves it.
    for (const u32 stored : {5u, 0u, 0x20000001u}) {
        ASSERT_TRUE(memory.write_u32(last_error(), stored).is_ok());
        ASSERT_EQ(cross_at(kStack + 0x800), DirectThunkResult::Returned);
        EXPECT_EQ(seen, stored);
        EXPECT_EQ(teb_value(), stored);
        EXPECT_EQ(winapi::get_last_error(), stored);
    }
    set = true;
    for (const u32 stored : {87u, 87u, 0u, 1450u}) {
        leave = stored;
        ASSERT_EQ(cross_at(kStack + 0x800), DirectThunkResult::Returned);
        EXPECT_EQ(teb_value(), stored);
    }
    EXPECT_EQ(seen, 0u) << "the value of the call before the last";
}

TEST_P(CrossingThreadTest, LastErrorFollowsTheMappingOfTheTeb) {
    push_call(kStack + 0x800, 0);
    u32 seen = 0, leave = 0;
    body = [&](winapi::Marshaler&) {
        seen = winapi::get_last_error();
        winapi::set_last_error(leave);
    };
    const auto call = [&](u32 value) {
        leave = value;
        ASSERT_EQ(cross_at(kStack + 0x800), DirectThunkResult::Returned);
    };
    ASSERT_TRUE(memory.write_u32(last_error(), 1).is_ok());
    call(2);
    ASSERT_EQ(seen, 1u);

    // Unreadable: the export finds the host's copy, and nothing is stored.
    ASSERT_TRUE(memory.protect_region(teb, kPage, MemoryProtection::None).is_ok());
    winapi::set_last_error(3);
    call(4);
    EXPECT_EQ(seen, 3u);
    ASSERT_TRUE(memory.protect_region(teb, kPage, MemoryProtection::Read).is_ok());
    EXPECT_EQ(memory.read_u32(last_error()).value_or(0), 2u);

    // Readable but not writable: in, not out.
    call(5);
    EXPECT_EQ(seen, 2u);
    EXPECT_EQ(memory.read_u32(last_error()).value_or(0), 2u);
    ASSERT_TRUE(memory.protect_region(teb, kPage, MemoryProtection::ReadWrite).is_ok());
    call(6);
    EXPECT_EQ(memory.read_u32(last_error()).value_or(0), 6u);

    // Gone, and another page in its place.
    ASSERT_TRUE(memory.unmap_region(kTeb, 0x4000).is_ok());
    winapi::set_last_error(7);
    call(8);
    EXPECT_EQ(seen, 7u);
    ASSERT_TRUE(memory.map_region(kTeb, 0x4000, MemoryProtection::ReadWrite).is_ok());
    ASSERT_TRUE(memory.write_u32(last_error(), 9).is_ok());
    call(10);
    EXPECT_EQ(seen, 9u);
    EXPECT_EQ(memory.read_u32(last_error()).value_or(0), 10u);

    // The export itself takes the page away and gives it back.
    body = [&](winapi::Marshaler&) {
        ASSERT_TRUE(memory.unmap_region(kTeb, 0x4000).is_ok());
        ASSERT_TRUE(memory.map_region(kTeb, 0x4000, MemoryProtection::ReadWrite).is_ok());
        winapi::set_last_error(11);
    };
    ASSERT_EQ(cross_at(kStack + 0x800), DirectThunkResult::Returned);
    EXPECT_EQ(memory.read_u32(last_error()).value_or(0), 11u);

    // Another TEB, the value in the last bytes before an unmapped page.
    teb = kTeb + 0x4000 - 4 - (is64() ? 0x68 : 0x34);
    ASSERT_TRUE(memory.write_u32(last_error(), 12).is_ok());
    body = [&](winapi::Marshaler&) { seen = winapi::get_last_error(); };
    ASSERT_EQ(cross_at(kStack + 0x800), DirectThunkResult::Returned);
    EXPECT_EQ(seen, 12u);
}

TEST_P(CrossingThreadTest, StackArgumentsAreTheOnesInMemoryNow) {
    std::array<u64, 2> last{};
    body = [&](winapi::Marshaler& m) { last = {m.arg(4), m.arg(5)}; };
    const auto expect = [&](GuestAddr sp, u32 first) {
        cpu::CpuState cpu;
        init(cpu, sp);
        ASSERT_EQ(cross(cpu), DirectThunkResult::Returned);
        // x64 has four register arguments; slot n of either ABI is n here.
        EXPECT_EQ(last, (std::array<u64, 2>{first + 4u, first + 5u}));
        EXPECT_EQ(cpu.rip, kReturn);
        EXPECT_EQ(cpu.sp(), sp + (is64() ? 8 : 4 + 24));
    };
    const GuestAddr low = kStack + 0x800;
    push_call(low, 0x10);
    expect(low, 0x10);
    push_call(low, 0x20);  // the same page, new contents
    expect(low, 0x20);
    const GuestAddr across = kStack + kPage - (is64() ? 0x28 : 12);
    push_call(across, 0x30);
    expect(across, 0x30);
    push_call(low + kPage, 0x40);  // the next page
    expect(low + kPage, 0x40);
    // The page replaced under the same address.
    ASSERT_TRUE(memory.unmap_region(kStack, 0x4000).is_ok());
    ASSERT_TRUE(memory.map_region(kStack, 0x4000, MemoryProtection::ReadWrite).is_ok());
    push_call(low + kPage, 0x50);
    expect(low + kPage, 0x50);
    // An argument on a page that became unreadable reads as it does through
    // the full path: 0, the readable ones unchanged.
    push_call(across, 0x60);
    expect(across, 0x60);
    ASSERT_TRUE(memory.protect_region(kStack + kPage, kPage, MemoryProtection::None).is_ok());
    ASSERT_EQ(cross_at(across), DirectThunkResult::Returned);
    EXPECT_EQ(last[1], 0u);
}

TEST_P(CrossingThreadTest, NonvolatileRegistersAreTheCallersEvenAfterGuestCode) {
    // The export calls a guest function that breaks the ABI:
    //   mov ebx, 0xBAD ; mov edi, 0xBAD ; pxor xmm6, xmm6 ; ret
    const u8 code[] = {0xBB, 0xAD, 0x0B, 0, 0, 0xBF, 0xAD, 0x0B, 0, 0,
                       0x66, 0x0F, 0xEF, 0xF6, 0xC3};
    ASSERT_TRUE(memory.write_bytes(kCode, code, sizeof code).is_ok());
    winapi::ThunkRegistry registry{0x70000000};
    winapi::ProcessManager process;
    push_call(kStack + 0x800, 0);
    for (const bool runs_guest_code : {false, true}) {
        SCOPED_TRACE(runs_guest_code ? "with guest code" : "without");
        bool completed = false;
        body = [&](winapi::Marshaler& m) {
            if (runs_guest_code) {
                (void)run_guest_callback(*m.cpu(), memory, registry, process, kCode,
                                         nullptr, 0, is64(), &completed);
                // ...and an export that leaves its own mark on two of them.
                m.cpu()->gpr.rbx = 0xBAD;
                m.cpu()->sse.xmm[15].u64_[1] = 0xBAD;
            }
            m.cpu()->sse.mxcsr = 0x3FA0u;  // rounding down, and PE raised
            m.set_return(0x55);
        };
        cpu::CpuState cpu;
        init(cpu, kStack + 0x800);
        cpu.gpr.rbx = 1;
        cpu.gpr.rbp = 2;
        cpu.gpr.rsi = 3;
        cpu.gpr.rdi = 4;
        if (is64()) {
            for (u32 r = 12; r < 16; ++r) cpu.gpr.set64(static_cast<u8>(r), r);
        }
        for (u32 x = 6; x < 16; ++x) {
            cpu.sse.xmm[x].u64_[0] = x;
            cpu.sse.xmm[x].u64_[1] = 0x100u + x;
        }
        cpu.sse.mxcsr = 0x1F80u;
        ASSERT_EQ(cross(cpu), DirectThunkResult::Returned);
        EXPECT_EQ(completed, runs_guest_code);
        EXPECT_EQ(cpu.gpr.rax, 0x55u);
        EXPECT_EQ(cpu.gpr.rbx, 1u);
        EXPECT_EQ(cpu.gpr.rbp, 2u);
        EXPECT_EQ(cpu.gpr.rsi, 3u);
        EXPECT_EQ(cpu.gpr.rdi, 4u);
        if (is64()) {
            for (u32 r = 12; r < 16; ++r) {
                EXPECT_EQ(cpu.gpr.get64(static_cast<u8>(r)), r);
            }
            for (u32 x = 6; x < 16; ++x) {
                EXPECT_EQ(cpu.sse.xmm[x].u64_[0], x);
                EXPECT_EQ(cpu.sse.xmm[x].u64_[1], 0x100u + x);
            }
            EXPECT_EQ(cpu.sse.mxcsr, 0x1FA0u) << "control kept, status passed on";
        }
    }
}

TEST_P(CrossingThreadTest, ABriefCallTakesItsArgumentsAndReturns) {
    const usize slot = is64() ? 8 : 4;
    // The second stack straddles two pages.
    for (const GuestAddr sp : {kStack + 0x800, kStack + kPage - 2 * slot}) {
        push_call(sp, 0x100);
        ASSERT_TRUE(memory.write_u32(last_error(), 87).is_ok());
        cpu::CpuState cpu;
        init(cpu, sp);
        cpu.gpr.rbx = 0x11;
        cpu.gpr.rsi = 0x22;
        cpu.sse.mxcsr = 0x3f80;
        std::array<u64, 6> seen{};
        body = [&](winapi::Marshaler& m) {
            for (u32 i = is64() ? 4 : 0; i < 6; ++i) seen[i] = m.arg(i);
            m.set_return(0x1234);
        };
        ASSERT_EQ(cross_briefly(cpu), DirectThunkResult::Returned);
        // On x64 the first four are registers; slot 0 is the shadow space.
        for (u32 i = is64() ? 4 : 0; i < 6; ++i) EXPECT_EQ(seen[i], 0x100u + i) << i;
        EXPECT_EQ(cpu.gpr.rax, 0x1234u);
        EXPECT_EQ(cpu.rip, kReturn);
        EXPECT_EQ(cpu.sp(), sp + (is64() ? 8u : 4u + 24u));
        EXPECT_EQ(cpu.gpr.rbx, 0x11u);
        EXPECT_EQ(cpu.gpr.rsi, 0x22u);
        EXPECT_EQ(cpu.sse.mxcsr, 0x3f80u);
        EXPECT_EQ(memory.read_u32(last_error()).value_or(0), 87u);
    }
}

TEST_P(CrossingThreadTest, ABriefCallThatJumpsToALayerDoesNotReturn) {
    push_call(kStack + 0x800, 0);
    cpu::CpuState cpu;
    init(cpu, kStack + 0x800);
    body = [&](winapi::Marshaler& m) {
        m.cpu()->rip = kCode;
        m.cpu()->thunk_control_transfer = true;
    };
    ASSERT_EQ(cross_briefly(cpu), DirectThunkResult::ControlTransferred);
    EXPECT_FALSE(cpu.thunk_control_transfer);
    EXPECT_EQ(cpu.rip, kCode);
    EXPECT_EQ(cpu.sp(), kStack + 0x800);
}

// DirectHandler::brief makes the call or leaves everything to `fn`.
TEST_P(CrossingThreadTest, ADirectEntrysBriefFormMakesTheCallOrTouchesNothing) {
    const GuestAddr sp = kStack + 0x800;
    push_call(sp, 0x100);
    static u32 s_tries;
    s_tries = 0;
    entry.handler.brief = [](void* self, winapi::Marshaler& m, u32) {
        ++s_tries;
        if (m.arg32(5) != 0x105u) return false;
        serve(self, m, 0);
        return true;
    };
    body = [](winapi::Marshaler& m) { m.set_return(0x1234); };
    const auto try_at = [&](cpu::CpuState& cpu, DirectThunkResult& result) {
        winapi::Marshaler marshaler(memory);
        marshaler.set_stack_window({0x1234, 8, nullptr});
        marshaler.attach_cpu(cpu);
        const bool made = try_brief_direct_thunk(entry, cpu, memory, marshaler, thread, result);
        EXPECT_EQ(marshaler.stack_window().base, 0x1234u);
        return made;
    };
    cpu::CpuState cpu;
    init(cpu, sp);
    cpu.gpr.rax = 0x55;
    DirectThunkResult result = DirectThunkResult::Fatal;
    ASSERT_TRUE(try_at(cpu, result));
    EXPECT_EQ(result, DirectThunkResult::Returned);
    EXPECT_EQ(cpu.gpr.rax, 0x1234u);
    EXPECT_EQ(cpu.rip, kReturn);
    EXPECT_EQ(cpu.sp(), sp + (is64() ? 8u : 4u + 24u));

    push_call(sp, 0x200);
    init(cpu, sp);
    cpu.gpr.rax = 0x55;
    result = DirectThunkResult::Fatal;
    ASSERT_FALSE(try_at(cpu, result));
    EXPECT_EQ(result, DirectThunkResult::Fatal);
    EXPECT_EQ(cpu.gpr.rax, 0x55u);
    EXPECT_EQ(cpu.rip, 0x70000010u);
    EXPECT_EQ(cpu.sp(), sp);
    EXPECT_EQ(s_tries, 2u);
}

// Intel SDM Vol. 1, 10.2.3: MXCSR selects the guest's rounding and collects
// its exceptions. An export runs in the host's environment instead, and what
// it raises is not the guest's.
TEST_P(CrossingThreadTest, ABriefCallRunsInTheHostsFpEnvironment) {
    push_call(kStack + 0x800, 0);
    constexpr u32 kDown = 0x1f80 | 0x2000, kInexact = 0x20, kOverflow = 0x08;
    volatile double one = 1, three = 3, large = std::numeric_limits<double>::max(), out = 0;
    int host_mode = -1;
    body = [&](winapi::Marshaler&) {
        host_mode = std::fegetround();
        out = large * three;  // overflows
    };
    const auto cross_with = [&](bool brief) {
        host_mode = -1;
        cpu::CpuState cpu;
        init(cpu, kStack + 0x800);
        cpu.sse.mxcsr = kDown;
        ASSERT_EQ(brief ? cross_briefly(cpu) : cross(cpu), DirectThunkResult::Returned);
        EXPECT_EQ(host_mode, FE_TONEAREST);
    };
    // Every order of the two crossings, with and without guest arithmetic
    // between them.
    for (u32 order = 0; order < 16; ++order) {
        SCOPED_TRACE(order);
        math::apply_sse_rounding(kDown);
        (void)math::harvest_sse_exceptions();
        ASSERT_EQ(std::fegetround(), FE_DOWNWARD);
        out = one / three;
        cross_with((order & 1) != 0);
        cross_with((order & 2) != 0);
        if ((order & 4) != 0) {
            math::apply_sse_rounding(kDown);
            EXPECT_EQ(std::fegetround(), FE_DOWNWARD);
        }
        cross_with((order & 8) != 0);
        math::apply_sse_rounding(kDown);
        EXPECT_EQ(std::fegetround(), FE_DOWNWARD);
        EXPECT_EQ(math::harvest_sse_exceptions() & (kInexact | kOverflow), kInexact);
    }
    // A mode somebody installed without this file's knowledge.
    cross_with(true);
    std::fesetround(FE_UPWARD);
    math::forget_host_rounding();
    cross_with(true);
    math::apply_sse_rounding(0x1f80);
    (void)math::harvest_sse_exceptions();
}

INSTANTIATE_TEST_SUITE_P(Bitness, CrossingThreadTest, ::testing::Bool(),
                         [](const auto& info) { return info.param ? "x64" : "x86"; });

TEST(SharedAutoreleasePoolTest, OnlyCallsThatHandNothingOutShareOne) {
    using winapi::host_in_chain::shares_autorelease_pool;
    for (const char* name :
         {"vkCmdDraw", "vkCmdBindPipeline", "vkCmdPipelineBarrier2KHR",
          "vkUpdateDescriptorSets", "vkAllocateDescriptorSets",
          "vkBeginCommandBuffer", "vkResetCommandBuffer", "SetEvent",
          "ResetEvent", "ReleaseSemaphore"}) {
        EXPECT_TRUE(shares_autorelease_pool(name)) << name;
    }
    for (const char* name :
         {"vkQueueSubmit", "vkQueuePresentKHR", "vkAcquireNextImageKHR",
          "vkWaitForFences", "vkEndCommandBuffer", "vkMapMemory",
          "vkCreateImage", "WaitForSingleObject", "Sleep",
          "EnterCriticalSection", "vk", "SetEventWhenCallbackReturns", ""}) {
        EXPECT_FALSE(shares_autorelease_pool(name)) << name;
    }
}
