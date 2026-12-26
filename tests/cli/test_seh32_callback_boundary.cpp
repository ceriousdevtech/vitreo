/// @file test_seh32_callback_boundary.cpp
/// @brief x86: an exception raised in a guest callback that host code entered
/// (DispatchMessage, a TIMERPROC, WM_CREATE under CreateWindowEx) replayed
/// against tests/oracle_data/seh_callback_unhandled_probe.expected: which of
/// the caller's frames are searched, whether the top-level filter runs, the
/// exit code, and the caller's __except resuming below the host frame, for a
/// faulting callback. test_seh_callback_unwind_rows.cpp replays the ordered
/// rows, unwind calls included, for RaiseException.

#include <gtest/gtest.h>
#include "runtime/execution/guest_run_loop.hpp"
#include "core/cpu/seh/seh32.hpp"
#include "core/cpu/state/cpu_state.hpp"
#include "core/memory/guest_memory.hpp"
#include "vitreo/guest_callback_entry.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/core/thunk_registry.hpp"
#include "winapi/kernel32/process/process.hpp"
#include "winapi/kernel32/process/vectored_exception.hpp"
#include <array>
#include <cstdio>
#include <fstream>
#include <string>
#include <vector>

using namespace vitreo::cli;
using vitreo::CallbackExceptionPolicy;
using vitreo::GuestAddr;
using vitreo::u32;
using vitreo::u8;

namespace {

constexpr GuestAddr kTeb = 0x20000;
constexpr GuestAddr kMain = 0x21000;
constexpr GuestAddr kCallerHandler = 0x21100;
constexpr GuestAddr kCallback = 0x21200;
constexpr GuestAddr kSecondCallback = 0x21240;
constexpr GuestAddr kFilter = 0x21300;
constexpr GuestAddr kFilterCalls = 0x23400;
constexpr GuestAddr kCallerCalls = 0x23410;
constexpr GuestAddr kCallerCode = 0x23414;
constexpr GuestAddr kCatchMode = 0x23418;
constexpr GuestAddr kSecondRuns = 0x2341c;
constexpr GuestAddr kThunkBase = 0x70000000;
constexpr GuestAddr kStackBase = 0x30000;
constexpr GuestAddr kStackLimit = 0x28000;
constexpr u32 kStartOuter = kStackBase - 0x10;
constexpr u32 kCallerRegistration = 0x2ff80;
constexpr u32 kCallerEsp = 0x2ff00;

// The probe raises e0000004; here the callback faults.
constexpr u32 kRaised = 0xC0000005u;

// mov eax,<dispatch thunk> ; call eax ; mov eax,7 ; ret
std::array<u8, 13> main_code(u32 thunk) {
    return {0xb8, static_cast<u8>(thunk), static_cast<u8>(thunk >> 8),
            static_cast<u8>(thunk >> 16), static_cast<u8>(thunk >> 24),
            0xff, 0xd0, 0xb8, 0x07, 0x00, 0x00, 0x00, 0xc3};
}

// xor eax,eax ; mov eax,[eax] ; mov eax,42 ; ret
constexpr std::array<u8, 10> kFaultingCallback = {
    0x31, 0xc0, 0x8b, 0x00, 0xb8, 0x2a, 0x00, 0x00, 0x00, 0xc3,
};

// inc dword [kSecondRuns] ; ret
constexpr std::array<u8, 7> kCountingCallback = {
    0xff, 0x05, 0x1c, 0x34, 0x02, 0x00, 0xc3,
};

// The caller's registration around the host call. Unwinding calls answer
// ContinueSearch. Otherwise it counts the call and records the code; with
// [kCatchMode] set it acts as __except does: fs:[0] back to its own record,
// ESP back to the caller's, and the guarded block's continuation (eax = 42,
// return); without, ContinueSearch.
constexpr std::array<u8, 63> kCallerFrameHandler = {
    0x8b, 0x44, 0x24, 0x04,                   // mov eax,[esp+4]
    0x8b, 0x08,                               // mov ecx,[eax]
    0xf7, 0x40, 0x04, 0x06, 0x00, 0x00, 0x00, // test dword [eax+4],6
    0x75, 0x2a,                               // jnz search
    0xff, 0x05, 0x10, 0x34, 0x02, 0x00,       // inc dword [kCallerCalls]
    0x89, 0x0d, 0x14, 0x34, 0x02, 0x00,       // mov [kCallerCode],ecx
    0x83, 0x3d, 0x18, 0x34, 0x02, 0x00, 0x00, // cmp dword [kCatchMode],0
    0x74, 0x15,                               // je search
    0x8b, 0x44, 0x24, 0x08,                   // mov eax,[esp+8]
    0x64, 0xa3, 0x00, 0x00, 0x00, 0x00,       // mov fs:[0],eax
    0xbc, 0x00, 0xff, 0x02, 0x00,             // mov esp,kCallerEsp
    0xb8, 0x2a, 0x00, 0x00, 0x00,             // mov eax,42
    0xc3,                                     // ret
    0xb8, 0x01, 0x00, 0x00, 0x00,             // search: mov eax,1
    0xc3,                                     // ret
};

// LONG WINAPI filter(EXCEPTION_POINTERS*): inc dword [kFilterCalls] ;
// mov eax,1 (EXCEPTION_EXECUTE_HANDLER) ; ret 4
constexpr std::array<u8, 14> kTopFilter = {
    0xff, 0x05, 0x00, 0x34, 0x02, 0x00, 0xb8, 0x01, 0x00, 0x00, 0x00,
    0xc2, 0x04, 0x00,
};

/// What Windows did in one [kind+variant] section of the probe.
struct WindowsRow {
    bool found = false;
    u32 caller_searches = 0;
    u32 filter_calls = 0;
    u32 exit_code = 0;
    bool recovered = false;
};

WindowsRow windows_row(const std::string& section) {
    std::ifstream in(std::string(VITREO_ORACLE_PROBE_DIR) +
                     "/seh_callback_unhandled_probe.expected");
    EXPECT_TRUE(in.is_open());
    WindowsRow row;
    std::string line;
    bool in_section = false;
    while (std::getline(in, line)) {
        if (!line.empty() && line[0] == '[') {
            if (in_section) break;
            in_section = line == "[" + section + "]";
            row.found = row.found || in_section;
            continue;
        }
        if (!in_section) continue;
        u32 code = 0, flags = 0;
        if (std::sscanf(line.c_str(), "  outer frame code=%x flags=%x",
                        &code, &flags) == 2) {
            if ((flags & 6u) == 0) ++row.caller_searches;
        } else if (line.rfind("  top filter code=", 0) == 0) {
            ++row.filter_calls;
        } else if (line == "  outer recovered") {
            row.recovered = true;
        } else if (std::sscanf(line.c_str(), "  exit=%x", &code) == 1) {
            row.exit_code = code == 0xe0000004u ? kRaised : code;
        }
    }
    return row;
}

/// The host side of the dispatch export, as the guest's call reaches it.
struct HostDispatch {
    vitreo::GuestMemory* memory = nullptr;
    vitreo::winapi::ThunkRegistry* registry = nullptr;
    vitreo::winapi::ProcessManager* process_mgr = nullptr;
    CallbackExceptionPolicy policy = CallbackExceptionPolicy::PassToCaller;
    u32 locks_released = 0;
    u32 host_resumed = 0;
    vitreo::u64 callback_result = ~0ull;
    bool callback_completed = true;
};
HostDispatch g_host;

/// Holds a host lock across the callback, as DispatchMessage's own frame
/// would; leaving the callback must release it.
struct HostLock {
    ~HostLock() { ++g_host.locks_released; }
};

void dispatch_export(vitreo::winapi::Marshaler& m) {
    vitreo::cpu::CpuState& cpu = *m.cpu();
    {
        const vitreo::CallbackExceptionPolicyScope entry(g_host.policy);
        const HostLock lock;
        g_host.callback_result = run_guest_callback(
            cpu, *g_host.memory, *g_host.registry, *g_host.process_mgr,
            kCallback, nullptr, 0, false, &g_host.callback_completed);
    }
    ++g_host.host_resumed;
    (void)run_guest_callback(cpu, *g_host.memory, *g_host.registry,
                             *g_host.process_mgr, kSecondCallback, nullptr, 0,
                             false);
    m.set_return(0);
}

struct Guest {
    vitreo::GuestMemory memory;
    vitreo::cpu::CpuState cpu;
    vitreo::winapi::ProcessManager process_mgr;
    vitreo::winapi::ThunkRegistry registry{kThunkBase};
    RunResult last{};

    Guest(CallbackExceptionPolicy policy, bool caller_frame, bool catches) {
        EXPECT_TRUE(memory.map_region(0x20000, 0x10000,
                                      vitreo::MemoryProtection::ReadWrite)
                        .is_ok());
        vitreo::winapi::DllExports exports;
        exports.entries.push_back(
            vitreo::winapi::ExportEntry{"DispatchProbe", 1, &dispatch_export});
        EXPECT_TRUE(registry.register_dll("probe.dll", std::move(exports))
                        .is_ok());
        map_thunk_slab();
        const u32 thunk = static_cast<u32>(
            registry.get_thunk_address("probe.dll", "DispatchProbe").value());
        const auto main = main_code(thunk);
        EXPECT_TRUE(memory.write_bytes(kMain, main.data(), main.size()).is_ok());
        EXPECT_TRUE(memory.write_bytes(kCallerHandler,
                                       kCallerFrameHandler.data(),
                                       kCallerFrameHandler.size()).is_ok());
        EXPECT_TRUE(memory.write_bytes(kCallback, kFaultingCallback.data(),
                                       kFaultingCallback.size()).is_ok());
        EXPECT_TRUE(memory.write_bytes(kSecondCallback,
                                       kCountingCallback.data(),
                                       kCountingCallback.size()).is_ok());
        EXPECT_TRUE(memory.write_bytes(kFilter, kTopFilter.data(),
                                       kTopFilter.size()).is_ok());
        EXPECT_TRUE(memory.write_u32(kCatchMode, catches ? 1u : 0u).is_ok());

        const auto start = vitreo::cpu::write_seh32_thread_start_frames(
            memory, kStartOuter);
        EXPECT_TRUE(start.is_ok());
        u32 head = start.value_or(0xFFFFFFFFu);
        if (caller_frame) {
            EXPECT_TRUE(memory.write_u32(kCallerRegistration, head).is_ok());
            EXPECT_TRUE(memory.write_u32(kCallerRegistration + 4,
                                         kCallerHandler).is_ok());
            head = kCallerRegistration;
        }
        EXPECT_TRUE(memory.write_u32(kTeb + 0x0, head).is_ok());
        EXPECT_TRUE(memory.write_u32(kTeb + 0x4, kStackBase).is_ok());
        EXPECT_TRUE(memory.write_u32(kTeb + 0x8, kStackLimit).is_ok());
        cpu.init_protected_mode();
        cpu.seg.fs_desc.base = kTeb;
        cpu.set_sp(kCallerEsp);

        g_host = HostDispatch{};
        g_host.memory = &memory;
        g_host.registry = &registry;
        g_host.process_mgr = &process_mgr;
        g_host.policy = policy;
    }

    void map_thunk_slab() {
        constexpr vitreo::usize size = 0x1000;
        ASSERT_TRUE(memory.map_region(kThunkBase, size,
                                      vitreo::MemoryProtection::ReadWrite)
                        .is_ok());
        std::vector<u8> slab(size, 0x90);
        ASSERT_TRUE(memory.write_bytes(kThunkBase, slab.data(), slab.size())
                        .is_ok());
    }

    void run() {
        cpu.rip = kMain;
        EXPECT_TRUE(memory.write_u32(cpu.sp(),
            static_cast<u32>(PROCESS_RETURN_SENTINEL)).is_ok());
        RunConfig config;
        config.max_instructions = 100000;
        last = run_execution_loop(cpu, memory, registry, process_mgr, config);
    }

    u32 word(GuestAddr addr) { return memory.read_u32(addr).value_or(~0u); }
};

struct Entry {
    const char* kind;
    CallbackExceptionPolicy policy;
};

constexpr Entry kEntries[] = {
    {"wndproc-dispatch", CallbackExceptionPolicy::PassToCaller},
    {"timerproc", CallbackExceptionPolicy::Swallow},
    {"wndproc-create", CallbackExceptionPolicy::FatalUserCallback},
};

constexpr const char* kVariants[] = {
    "", "+filter", "+outer", "+outer+filter", "+catch",
};

} // namespace

TEST(Seh32CallbackBoundaryTest, HostEnteredCallbackExceptionsMatchWindows) {
    vitreo::winapi::clear_vectored_exception_handlers_for_test();
    for (const Entry& entry : kEntries) {
        for (const std::string variant : kVariants) {
            const std::string section = entry.kind + variant;
            SCOPED_TRACE(section);
            const WindowsRow windows = windows_row(section);
            ASSERT_TRUE(windows.found);
            const bool caller_frame =
                variant.find("+outer") != std::string::npos ||
                variant == "+catch";
            Guest guest(entry.policy, caller_frame, variant == "+catch");
            const vitreo::u64 previous_filter =
                vitreo::winapi::set_unhandled_exception_filter_guest(
                    variant.find("+filter") != std::string::npos ? kFilter
                                                                 : 0);
            guest.run();
            (void)vitreo::winapi::set_unhandled_exception_filter_guest(
                previous_filter);

            EXPECT_EQ(guest.word(kCallerCalls), windows.caller_searches);
            if (windows.caller_searches != 0) {
                EXPECT_EQ(guest.word(kCallerCode), kRaised);
            }
            EXPECT_EQ(guest.word(kFilterCalls), windows.filter_calls);
            const u32 exit_code = guest.process_mgr.has_exited()
                ? guest.process_mgr.exit_code() : 0u;
            EXPECT_EQ(exit_code, windows.exit_code);
            if (windows.exit_code == 0) {
                EXPECT_TRUE(guest.last.success) << guest.last.error_message;
                // The caller's continuation returns 42; past a host call
                // that returned, the caller returns 7.
                EXPECT_EQ(guest.last.exit_code, windows.recovered ? 42 : 7);
            }
            // The host frame the exception passed over unwound normally.
            EXPECT_EQ(g_host.locks_released, 1u);
            EXPECT_EQ(g_host.host_resumed, 1u);
            EXPECT_FALSE(g_host.callback_completed);
            if (windows.exit_code == 0) {
                EXPECT_EQ(g_host.callback_result, 0u);
            }
            if (windows.recovered) {
                // Host code being left runs no more guest code.
                EXPECT_EQ(guest.word(kSecondRuns), 0u);
            } else if (windows.exit_code == 0) {
                EXPECT_EQ(guest.word(kSecondRuns), 1u);
            }
        }
    }
}
