// SPDX-License-Identifier: LGPL-2.1-only
//
// What a call from translated code into a Windows API costs before and after
// the API's own work, in the memory model a game runs in (x64: the 2^40 linear
// window with hardware protection; x86: the 4 GiB one):
//   VITREO_CROSSING_BENCH=1 vitreo_integration_tests --gtest_filter=CrossingCostTest.*
// The exports do next to nothing, so the numbers are the crossing.

#include <gtest/gtest.h>

#include "core/cpu/jit/jit_compiler.hpp"
#include "core/cpu/jit/linear_fault.hpp"
#include "core/cpu/state/cpu_state.hpp"
#include "core/memory/guest_memory.hpp"
#include "runtime/execution/guest_run_loop.hpp"
#include "runtime/execution/thunk_fast_path.hpp"
#include "runtime/execution/thunk_inchain.hpp"
#include "runtime/process/runtime_context.hpp"
#include "winapi/core/host_in_chain.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/core/thunk_registry.hpp"
#include "winapi/kernel32/kernel32_in_chain.hpp"
#include "winapi/kernel32/process/process.hpp"
#include "winapi/kernel32/synchronization/sync_exports.hpp"
#include "winapi/system/ntdll/object/handle.hpp"
#include "winapi/system/ntdll/sync/sync.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

using namespace vitreo;
using namespace vitreo::cli;
using vitreo::cpu::jit::JitCompiler;

namespace {

constexpr GuestAddr kBase = 0x80000, kCode = 0x81000, kIat = 0x85000, kTeb = 0x88000;
constexpr usize kBytes = 0x40000;
constexpr GuestAddr kStack = kBase + kBytes - 0x1000;
constexpr GuestAddr kThunks = 0x70000000;
constexpr u32 kUnroll = 8;

enum class Call : u32 { FourArgs, SixArgs, ThreadId, SignaledWait, SetThenWait };
constexpr const char* kCallNames[] = {"4 arguments", "6 arguments", "GetCurrentThreadId",
                                      "WaitForSingleObject (signaled)", "SetEvent + WaitForSingleObject"};

u64 g_sum = 0;

class CrossingCostTest : public ::testing::Test {
protected:
    void SetUp() override {
        if (std::getenv("VITREO_CROSSING_BENCH") == nullptr) GTEST_SKIP() << "a measurement";
        winapi::host_in_chain::force_for_test(winapi::host_in_chain::Force::On);
        if (const char* off = in_chain_full_path_diagnostic()) {
            GTEST_SKIP() << "in-chain crossings off in this process: " << off;
        }
    }
    void TearDown() override {
        winapi::host_in_chain::force_for_test(winapi::host_in_chain::Force::None);
        JitCompiler::set_inchain_thunks_codegen_for_test(-1);
        JitCompiler::set_jit_hot_threshold_for_test(0);
    }

    struct Code {
        std::vector<u8> bytes;
        void raw(std::initializer_list<u8> b) { bytes.insert(bytes.end(), b); }
        void u32le(u64 v) {
            for (int i = 0; i < 4; ++i) bytes.push_back(static_cast<u8>(v >> (8 * i)));
        }
        void rel32(GuestAddr target) { u32le(target - (kCode + bytes.size() + 4)); }
        void call(bool is64, u32 slot) {
            raw({0xFF, 0x15});  // call [rip+disp32] / call [disp32]
            if (is64) rel32(kIat + slot * 8);
            else u32le(kIat + slot * 4);
        }
    };
    enum Slot : u32 { kFour, kSix, kThreadId, kWait, kSetEvent, kSlots };

    /// ebx = loops; do { kUnroll calls } while (--ebx).
    static Code program(bool is64, Call what, u32 loops, u32 event) {
        Code c;
        if (is64) c.raw({0x48, 0x83, 0xEC, 0x38});  // sub rsp, 0x38
        c.raw({0xBB}); c.u32le(loops);
        const GuestAddr loop = kCode + c.bytes.size();
        const auto wait = [&] {
            if (is64) {
                c.raw({0xB9}); c.u32le(event);                // mov ecx, event
                c.raw({0xBA, 0xFF, 0xFF, 0xFF, 0xFF});        // mov edx, INFINITE
            } else {
                c.raw({0x6A, 0xFF, 0x68}); c.u32le(event);    // push -1; push event
            }
            c.call(is64, kWait);
        };
        for (u32 i = 0; i < kUnroll; ++i) {
            switch (what) {
            case Call::FourArgs:
            case Call::SixArgs:
                if (is64) {
                    c.raw({0x89, 0xD9, 0x89, 0xDA, 0x41, 0x89, 0xD8, 0x41, 0x89, 0xD9});  // ecx=edx=r8d=r9d=ebx
                    if (what == Call::SixArgs) {
                        c.raw({0x48, 0x89, 0x5C, 0x24, 0x20, 0x48, 0x89, 0x5C, 0x24, 0x28});  // [rsp+20h]=[rsp+28h]=rbx
                    }
                } else {
                    for (int a = 0; a < (what == Call::SixArgs ? 6 : 4); ++a) c.raw({0x53});  // push ebx
                }
                c.call(is64, what == Call::SixArgs ? kSix : kFour);
                break;
            case Call::ThreadId: c.call(is64, kThreadId); break;
            case Call::SignaledWait: wait(); break;
            case Call::SetThenWait:
                c.raw({static_cast<u8>(is64 ? 0xB9 : 0x68)}); c.u32le(event);
                c.call(is64, kSetEvent);
                wait();
                break;
            }
        }
        if (is64) c.raw({0xFF, 0xCB}); else c.raw({0x4B});  // dec ebx
        c.raw({0x0F, 0x85}); c.rel32(loop);
        if (is64) c.raw({0x48, 0x83, 0xC4, 0x38});
        c.raw({0xC3});
        return c;
    }

    /// Nanoseconds a crossing.
    static double run(bool is64, Call what, u32 loops) {
        JitCompiler::set_inchain_thunks_codegen_for_test(1);
        JitCompiler::set_jit_hot_threshold_for_test(1);
        vitreo::GuestMemory memory;
        const usize window = is64 ? usize{1} << 40 : usize{1} << 32;
        EXPECT_TRUE(memory.enable_linear_reservation(window));
        if (is64) EXPECT_TRUE(memory.enable_linear_hardware_protection());
        cpu::jit::LinearReservationRegistration faults;
        EXPECT_TRUE(faults.acquire(memory.linear_base(), memory.linear_size()));
        EXPECT_TRUE(memory.map_region(kBase, kBytes, MemoryProtection::ReadWrite).is_ok());

        winapi::HandleTable handles;
        winapi::SyncManager sync{handles};
        const winapi::Handle event =
            sync.create_event(what == Call::SignaledWait, what == Call::SignaledWait, "");
        winapi::DllExports exports = winapi::kernel32::create_sync_thunks(sync);
        const auto add = [&](const char* name, u16 bytes, winapi::ApiHandler handler) {
            winapi::ExportEntry entry{name, 0, std::move(handler), bytes};
            entry.in_chain = winapi::InChainClass::A;
            entry.brief = entry.name.starts_with("vkCmd");
            exports.entries.push_back(std::move(entry));
        };
        add("FourArguments", 16, [](winapi::Marshaler& m) { g_sum += m.arg(3); m.set_return(0); });
        // A recording command: DirectThunk::brief.
        add("vkCmdSixArguments", 24, [](winapi::Marshaler& m) { g_sum += m.arg(5); m.set_return(0); });
        add("GetCurrentThreadId", 0, [](winapi::Marshaler& m) { m.set_return(1); });
        winapi::kernel32::apply_in_chain_classes(exports);
        winapi::ThunkRegistry registry{kThunks};
        EXPECT_TRUE(registry.register_dll("kernel32.dll", std::move(exports)).is_ok());
        EXPECT_TRUE(memory.map_region(registry.thunk_base(), 0x4000, MemoryProtection::ReadWrite).is_ok());
        std::vector<u8> slab(0x4000, 0);
        for (usize at = 0; at < slab.size(); at += 16) {
            std::fill_n(slab.begin() + static_cast<std::ptrdiff_t>(at), winapi::ThunkRegistry::STUB_SIZE, u8{0x90});
        }
        EXPECT_TRUE(memory.write_bytes(registry.thunk_base(), slab.data(), slab.size()).is_ok());
        const char* const names[kSlots] = {"FourArguments", "vkCmdSixArguments", "GetCurrentThreadId",
                                           "WaitForSingleObject", "SetEvent"};
        for (u32 i = 0; i < kSlots; ++i) {
            const GuestAddr stub = registry.get_thunk_address("kernel32.dll", names[i]).value();
            if (is64) EXPECT_TRUE(memory.write_u64(kIat + i * 8, stub).is_ok());
            else EXPECT_TRUE(memory.write_u32(kIat + i * 4, static_cast<u32>(stub)).is_ok());
        }
        const Code code = program(is64, what, loops, static_cast<u32>(event));
        EXPECT_TRUE(memory.write_bytes(kCode, code.bytes.data(), code.bytes.size()).is_ok());

        cpu::CpuState cpu;
        if (is64) {
            cpu.init_long_mode();
            cpu.seg.gs_desc.base = kTeb;
            cpu.set_sp(kStack - 8);
            EXPECT_TRUE(memory.write_u64(kStack - 8, PROCESS_RETURN_SENTINEL).is_ok());
        } else {
            cpu.init_protected_mode();
            cpu.seg.fs_desc.base = kTeb;
            cpu.set_sp(kStack);
            EXPECT_TRUE(memory.write_u32(kStack, static_cast<u32>(PROCESS_RETURN_SENTINEL)).is_ok());
        }
        cpu.rip = kCode;
        winapi::ProcessManager process;
        RunConfig config;
        config.max_instructions = ~u64{0};
        const auto start = std::chrono::steady_clock::now();
        const RunResult result = run_execution_loop(cpu, memory, registry, process, config);
        const double ns = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - start).count();
        EXPECT_TRUE(result.success);
        const u32 calls = kUnroll * (what == Call::SetThenWait ? 2 : 1);
        return ns / (static_cast<double>(loops) * calls);
    }
};

TEST_F(CrossingCostTest, NanosecondsACall) {
    // More loops give a profiler time to look at one row.
    const char* const more = std::getenv("VITREO_CROSSING_LOOPS");
    const u32 loops = more != nullptr ? static_cast<u32>(std::strtoul(more, nullptr, 10)) : 100'000;
    for (const bool is64 : {true, false}) {
        for (const Call what : {Call::FourArgs, Call::SixArgs, Call::ThreadId, Call::SignaledWait, Call::SetThenWait}) {
            (void)run(is64, what, 1000);  // compile, and settle the process-wide gates
            double best = 1e9;
            for (int i = 0; i < 3; ++i) best = std::min(best, run(is64, what, loops));
            std::printf("[crossing] %s %-32s %6.1f ns\n", is64 ? "x64" : "x86",
                        kCallNames[static_cast<u32>(what)], best);
        }
    }
}

// Job threads wait on objects of their own at the same time: what they share
// is the handle table and the object manager.
TEST_F(CrossingCostTest, NanosecondsAWaitOnManyThreads) {
    winapi::HandleTable handles;
    winapi::SyncManager sync{handles};
    for (const u32 threads : {1u, 4u, 8u}) {
        std::vector<std::thread> workers;
        std::vector<double> ns(threads);
        for (u32 t = 0; t < threads; ++t) {
            workers.emplace_back([&, t] {
                constexpr u32 kWaits = 200'000;
                const winapi::Handle event = sync.create_event(false, false, "");
                const auto start = std::chrono::steady_clock::now();
                for (u32 i = 0; i < kWaits; ++i) {
                    (void)sync.set_event(event);
                    (void)sync.wait_for_single_object(event, winapi::INFINITE_WAIT);
                }
                ns[t] = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - start).count() /
                        kWaits;
            });
        }
        double total = 0;
        for (u32 t = 0; t < threads; ++t) {
            workers[t].join();
            total += ns[t];
        }
        std::printf("[crossing] set + wait, %u threads: %6.1f ns\n", threads, total / threads);
    }
}

}  // namespace
