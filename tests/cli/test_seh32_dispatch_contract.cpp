/// @file test_seh32_dispatch_contract.cpp
/// @brief x86 frame-based dispatch replayed against Windows: the handler
/// calls, ExceptionFlags and DispatcherContext of
/// tests/oracle_data/seh32_dispatch_contract_probe.expected, through the run
/// loop and through run_guest_callback.

#include <gtest/gtest.h>
#include "runtime/execution/guest_run_loop.hpp"
#include "runtime/execution/seh_dispatch32.hpp"
#include "core/cpu/seh/seh32.hpp"
#include "core/cpu/state/cpu_state.hpp"
#include "core/memory/guest_memory.hpp"
#include "winapi/kernel32/process/process.hpp"
#include "winapi/kernel32/process/vectored_exception.hpp"
#include "winapi/core/thunk_registry.hpp"
#include <array>
#include <cstdio>
#include <fstream>
#include <string>
#include <vector>

using namespace vitreo::cli;
using vitreo::GuestAddr;
using vitreo::u32;
using vitreo::u8;

namespace {

constexpr GuestAddr kTeb = 0x20000;
constexpr GuestAddr kCode = 0x21000;
constexpr GuestAddr kHandler = 0x21100;
constexpr GuestAddr kFilter = 0x21300;
constexpr GuestAddr kLog = 0x23000;
constexpr GuestAddr kFilterCalls = 0x23400;
constexpr GuestAddr kConfig = 0x23800;
constexpr GuestAddr kStackTop = 0x2ff00;
constexpr GuestAddr kStackBase = 0x30000;
constexpr GuestAddr kStackLimit = 0x28000;
// The outer thread-start registration; the inner one is 0x18 below it.
constexpr u32 kStartOuter = kStackBase - 0x10;
// F1 is the outermost guest registration; F4 the innermost when present.
constexpr std::array<u32, 5> kFrames = {0, 0x2ff80, 0x2ff60, 0x2ff40, 0x2ff20};

// The probe raises e0000001 and, from F3's handler, e0000002. Here they are
// an access violation in the guarded code and an invalid opcode in the
// handler.
constexpr u32 kCodeA = 0xC0000005u;
constexpr u32 kCodeB = 0xC000001Du;

// xor eax,eax ; mov eax,[eax] ; mov eax,42 ; ret
constexpr std::array<u8, 10> kGuarded = {
    0x31, 0xc0, 0x8b, 0x00, 0xb8, 0x2a, 0x00, 0x00, 0x00, 0xc3,
};

// int __cdecl handler(EXCEPTION_RECORD*, void* frame, CONTEXT*, void* disp):
// appends {frame id ([frame+8]), code, flags, *disp, chained code, chained
// flags} to the log at [0x23000], then acts per the frame's row at
// 0x23800 + id*16 {disposition, action, value, code (0: any)}. Action 1
// executes ud2 (a nested exception); action 2 stores value into *disp.
// ContinueExecution steps the CONTEXT past the 2-byte faulting instruction.
// Unwinding calls and other codes answer ContinueSearch.
constexpr std::array<u8, 157> kFrameHandler = {
    0x53, 0x56, 0x57, 0x8b, 0x74, 0x24, 0x10, 0x8b, 0x7c, 0x24, 0x14, 0x8b,
    0x1d, 0x00, 0x30, 0x02, 0x00, 0x8b, 0x47, 0x08, 0x89, 0x03, 0x8b, 0x06,
    0x89, 0x43, 0x04, 0x8b, 0x46, 0x04, 0x89, 0x43, 0x08, 0x8b, 0x54, 0x24,
    0x1c, 0x8b, 0x02, 0x89, 0x43, 0x0c, 0x8b, 0x4e, 0x08, 0x31, 0xc0, 0x31,
    0xd2, 0x85, 0xc9, 0x74, 0x05, 0x8b, 0x01, 0x8b, 0x51, 0x04, 0x89, 0x43,
    0x10, 0x89, 0x53, 0x14, 0x83, 0x05, 0x00, 0x30, 0x02, 0x00, 0x20, 0x8b,
    0x5f, 0x08, 0xc1, 0xe3, 0x04, 0x81, 0xc3, 0x00, 0x38, 0x02, 0x00, 0xf7,
    0x46, 0x04, 0x06, 0x00, 0x00, 0x00, 0x75, 0x38, 0x8b, 0x43, 0x0c, 0x85,
    0xc0, 0x74, 0x04, 0x3b, 0x06, 0x75, 0x2d, 0x8b, 0x43, 0x04, 0x83, 0xf8,
    0x01, 0x75, 0x04, 0x0f, 0x0b, 0xeb, 0x0e, 0x83, 0xf8, 0x02, 0x75, 0x09,
    0x8b, 0x43, 0x08, 0x8b, 0x54, 0x24, 0x1c, 0x89, 0x02, 0x8b, 0x03, 0x85,
    0xc0, 0x75, 0x12, 0x8b, 0x54, 0x24, 0x18, 0x83, 0x82, 0xb8, 0x00, 0x00,
    0x00, 0x02, 0xeb, 0x05, 0xb8, 0x01, 0x00, 0x00, 0x00, 0x5f, 0x5e, 0x5b,
    0xc3,
};

// LONG WINAPI filter(EXCEPTION_POINTERS*): inc dword [0x23400] ;
// mov eax,1 (EXCEPTION_EXECUTE_HANDLER) ; ret 4
constexpr std::array<u8, 14> kTopFilter = {
    0xff, 0x05, 0x00, 0x34, 0x02, 0x00, 0xb8, 0x01, 0x00, 0x00, 0x00,
    0xc2, 0x04, 0x00,
};

struct FrameConfig {
    u32 disposition = 1;
    u32 action = 0;
    u32 value = 0;
    u32 code = 0;
};

struct Scenario {
    const char* name;
    u32 frames;
    std::array<FrameConfig, 5> config;
    /// Windows resumed the guarded code; otherwise the dispatcher's own
    /// raise went unhandled (the probe's F1 ended the process there).
    bool resumes;
};

std::string classify_disp(u32 value) {
    for (u32 id = 1; id < kFrames.size(); ++id) {
        if (value == kFrames[id]) return "F" + std::to_string(id);
    }
    return "unset";
}

std::string format_row(u32 id, u32 code, u32 flags, const std::string& disp,
                       u32 chained_code, u32 chained_flags, bool chained) {
    char line[160];
    std::snprintf(line, sizeof line, "F%u code=%08x flags=%02x *disp=%s", id,
                  code, flags, disp.c_str());
    std::string row = line;
    if (chained) {
        std::snprintf(line, sizeof line, " chained=%08x/%02x", chained_code,
                      chained_flags);
        row += line;
    }
    return row;
}

u32 replay_code(u32 windows_code) {
    if (windows_code == 0xe0000001u) return kCodeA;
    if (windows_code == 0xe0000002u) return kCodeB;
    return windows_code;
}

/// The handler calls Windows made in @p scenario, with the probe's codes
/// replaced by the replay's.
std::vector<std::string> expected_rows(const std::string& scenario) {
    std::ifstream in(std::string(VITREO_ORACLE_PROBE_DIR) +
                     "/seh32_dispatch_contract_probe.expected");
    EXPECT_TRUE(in.is_open());
    std::vector<std::string> rows;
    std::string line;
    bool in_scenario = false;
    struct Pending {
        u32 id, code, flags;
        std::string disp;
        bool chained;
        u32 chained_code = 0, chained_flags = 0;
    };
    std::vector<Pending> calls;
    while (std::getline(in, line)) {
        if (!line.empty() && line[0] == '[') {
            if (in_scenario) break;
            in_scenario = line == "[" + scenario + "]";
            continue;
        }
        if (!in_scenario) continue;
        u32 id = 0, code = 0, flags = 0;
        char chained[8] = {}, disp[16] = {};
        if (std::sscanf(line.c_str(),
                        "  F%u code=%x flags=%x chained=%7s disp=%*s "
                        "same-disp=%*d *disp=%15s",
                        &id, &code, &flags, chained, disp) == 5) {
            calls.push_back({id, replay_code(code), flags, disp,
                             std::string(chained) == "yes"});
        } else if (std::sscanf(line.c_str(), "    chained code=%x flags=%x",
                               &code, &flags) == 2 && !calls.empty()) {
            calls.back().chained_code = replay_code(code);
            calls.back().chained_flags = flags;
        }
    }
    for (const Pending& c : calls) {
        rows.push_back(format_row(c.id, c.code, c.flags, c.disp,
                                  c.chained_code, c.chained_flags, c.chained));
    }
    return rows;
}

struct Guest {
    vitreo::GuestMemory memory;
    vitreo::cpu::CpuState cpu;
    vitreo::winapi::ProcessManager process_mgr;
    vitreo::winapi::ThunkRegistry registry{0x70000000};

    /// F1..F@p frames above the two registrations a thread starts with
    /// (seh32_dispatch_contract_probe start-chain), unless @p start_frames
    /// is false.
    Guest(u32 frames, const std::array<FrameConfig, 5>& config,
          bool start_frames = true) {
        EXPECT_TRUE(memory.map_region(0x20000, 0x10000,
                                      vitreo::MemoryProtection::ReadWrite)
                        .is_ok());
        EXPECT_TRUE(memory.write_bytes(kCode, kGuarded.data(),
                                       kGuarded.size()).is_ok());
        EXPECT_TRUE(memory.write_bytes(kHandler, kFrameHandler.data(),
                                       kFrameHandler.size()).is_ok());
        EXPECT_TRUE(memory.write_bytes(kFilter, kTopFilter.data(),
                                       kTopFilter.size()).is_ok());
        EXPECT_TRUE(memory.write_u32(kLog, kLog + 0x10).is_ok());
        u32 next = 0xFFFFFFFFu;
        if (start_frames) {
            const auto inner = vitreo::cpu::write_seh32_thread_start_frames(
                memory, kStartOuter);
            EXPECT_TRUE(inner.is_ok());
            next = inner.value_or(next);
        }
        for (u32 id = 1; id <= frames; ++id) {
            const u32 reg = kFrames[id];
            EXPECT_TRUE(memory.write_u32(reg, next).is_ok());
            EXPECT_TRUE(memory.write_u32(reg + 4, kHandler).is_ok());
            EXPECT_TRUE(memory.write_u32(reg + 8, id).is_ok());
            const GuestAddr row = kConfig + id * 16;
            EXPECT_TRUE(memory.write_u32(row, config[id].disposition).is_ok());
            EXPECT_TRUE(memory.write_u32(row + 4, config[id].action).is_ok());
            EXPECT_TRUE(memory.write_u32(row + 8, config[id].value).is_ok());
            EXPECT_TRUE(memory.write_u32(row + 12, config[id].code).is_ok());
            next = reg;
        }
        EXPECT_TRUE(memory.write_u32(kTeb + 0x0, next).is_ok());
        EXPECT_TRUE(memory.write_u32(kTeb + 0x4, kStackBase).is_ok());
        EXPECT_TRUE(memory.write_u32(kTeb + 0x8, kStackLimit).is_ok());
        cpu.init_protected_mode();
        cpu.seg.fs_desc.base = kTeb;
        cpu.set_sp(kStackTop);
    }

    /// Run the guarded code; true when it returned 42.
    bool run(bool callback) {
        if (callback) {
            bool completed = false;
            const auto value = run_guest_callback(cpu, memory, registry,
                                                  process_mgr, kCode, nullptr,
                                                  0, false, &completed);
            return completed && value == 42u;
        }
        cpu.rip = kCode;
        EXPECT_TRUE(memory.write_u32(cpu.sp(),
            static_cast<u32>(PROCESS_RETURN_SENTINEL)).is_ok());
        RunConfig config;
        config.max_instructions = 10000;
        last = run_execution_loop(cpu, memory, registry, process_mgr, config);
        return last.success && last.exit_code == 42;
    }

    std::vector<std::string> rows() {
        std::vector<std::string> out;
        const u32 end = memory.read_u32(kLog).value_or(kLog + 0x10);
        for (u32 entry = kLog + 0x10; entry < end; entry += 32) {
            auto word = [&](u32 off) {
                return memory.read_u32(entry + off).value_or(0xDEADBEEFu);
            };
            out.push_back(format_row(word(0), word(4), word(8),
                                     classify_disp(word(12)), word(16),
                                     word(20), word(16) != 0));
        }
        return out;
    }

    RunResult last{};
};

FrameConfig handles(u32 code) { return {0, 0, 0, code}; }
FrameConfig nested(u32 disposition, u32 frame_id) {
    return {disposition, 2, frame_id == 0 ? 0 : kFrames[frame_id], kCodeA};
}

const Scenario kScenarios[] = {
    {"normal", 3, {{{}, handles(kCodeA), {}, {}, {}}}, true},
    {"nested-raise", 3,
     {{{}, handles(kCodeB), {}, {0, 1, 0, kCodeA}, {}}}, true},
    {"ret2-f1", 3, {{{}, handles(kCodeA), {}, nested(2, 1), {}}}, true},
    {"ret2-f2", 3, {{{}, handles(kCodeA), {}, nested(2, 2), {}}}, true},
    {"ret2-null", 3, {{{}, handles(kCodeA), {}, nested(2, 0), {}}}, true},
    {"ret2-self", 3, {{{}, handles(kCodeA), {}, nested(2, 3), {}}}, true},
    {"ret2-f1-then-f2", 3,
     {{{}, handles(kCodeA), nested(2, 2), nested(2, 1), {}}}, true},
    {"ret2-f1-then-f2-four", 4,
     {{{}, handles(kCodeA), {}, nested(2, 2), nested(2, 1)}}, true},
    {"ret3", 3, {{{}, {1, 0, 0, kCodeA}, {}, {3, 0, 0, kCodeA}, {}}}, false},
    {"ret7", 3, {{{}, {1, 0, 0, kCodeA}, {}, {7, 0, 0, kCodeA}, {}}}, false},
};

} // namespace

TEST(Seh32DispatchContractTest, HandlerCallsMatchWindowsInLoopAndCallback) {
    vitreo::winapi::clear_vectored_exception_handlers_for_test();
    const vitreo::u64 previous_filter =
        vitreo::winapi::set_unhandled_exception_filter_guest(0);
    for (const Scenario& s : kScenarios) {
        const std::vector<std::string> expected = expected_rows(s.name);
        ASSERT_FALSE(expected.empty()) << s.name;
        for (const bool callback : {false, true}) {
            SCOPED_TRACE(std::string(s.name) +
                         (callback ? " callback" : " loop"));
            Guest guest(s.frames, s.config);
            EXPECT_EQ(guest.run(callback), s.resumes);
            EXPECT_EQ(guest.rows(), expected);
            if (!s.resumes && !callback) {
                EXPECT_EQ(static_cast<u32>(guest.last.exit_code),
                          vitreo::cpu::STATUS_INVALID_DISPOSITION);
            }
        }
    }
    (void)vitreo::winapi::set_unhandled_exception_filter_guest(previous_filter);
}

// No guest frame handled it: the thread-start frame calls the top-level
// filter once and, on EXCEPTION_EXECUTE_HANDLER, the process ends with the
// code (seh32_dispatch_contract_probe full-chain-raise+filter).
TEST(Seh32DispatchContractTest, ExhaustedChainRunsTopLevelFilterOnce) {
    vitreo::winapi::clear_vectored_exception_handlers_for_test();
    for (const bool callback : {false, true}) {
        SCOPED_TRACE(callback ? "callback" : "loop");
        Guest guest(2, {});
        const vitreo::u64 previous_filter =
            vitreo::winapi::set_unhandled_exception_filter_guest(kFilter);
        EXPECT_FALSE(guest.run(callback));
        (void)vitreo::winapi::set_unhandled_exception_filter_guest(
            previous_filter);
        EXPECT_EQ(guest.memory.read_u32(kFilterCalls).value_or(0), 1u);
        EXPECT_EQ(guest.rows().size(), 2u);
        if (!callback) {
            EXPECT_EQ(static_cast<u32>(guest.last.exit_code), kCodeA);
            EXPECT_TRUE(guest.process_mgr.has_exited());
        }
    }
}

// No room below ESP for the record: no frame handler and no filter runs, and
// the process ends with the exception code
// (seh32_dispatch_contract_probe readonly-stack-fault+filter).
TEST(Seh32DispatchContractTest, UnwritableStackRunsNoHandler) {
    vitreo::winapi::clear_vectored_exception_handlers_for_test();
    Guest guest(1, {{{}, handles(kCodeB), {}, {}, {}}});
    const u8 ud2[] = {0x0f, 0x0b};
    ASSERT_TRUE(guest.memory.write_bytes(kCode, ud2, sizeof(ud2)).is_ok());
    const vitreo::u64 previous_filter =
        vitreo::winapi::set_unhandled_exception_filter_guest(kFilter);
    guest.cpu.rip = kCode;
    guest.cpu.set_sp(0x50000);
    RunConfig config;
    config.max_instructions = 100;
    const RunResult result = run_execution_loop(
        guest.cpu, guest.memory, guest.registry, guest.process_mgr, config);
    (void)vitreo::winapi::set_unhandled_exception_filter_guest(previous_filter);
    EXPECT_FALSE(result.success);
    EXPECT_EQ(static_cast<u32>(result.exit_code), kCodeB);
    EXPECT_TRUE(guest.rows().empty());
    EXPECT_EQ(guest.memory.read_u32(kFilterCalls).value_or(0), 0u);
}

// int3_record_probe.x86.expected "cc": ExceptionAddress = EIP = the CC byte,
// one parameter, 0 -- for a breakpoint a JIT helper reports with EIP past it.
TEST(Seh32DispatchContractTest, HelperBreakpointReportsInstructionAddress) {
    vitreo::cpu::CpuState cpu;
    cpu.init_protected_mode();
    constexpr u32 site = 0x401000;
    cpu.rip = site + 1;
    u32 address = site + 1;
    u32 num_params = 0;
    u32 params[15] = {0xDEADBEEFu};
    adjust_seh32_helper_breakpoint(cpu, true, vitreo::cpu::STATUS_BREAKPOINT,
                                   address, num_params, params);
    EXPECT_EQ(address, site);
    EXPECT_EQ(cpu.rip, site);
    EXPECT_EQ(num_params, 1u);
    EXPECT_EQ(params[0], 0u);

    // A RaiseException(STATUS_BREAKPOINT) reports what the caller passed.
    cpu.rip = site + 1;
    address = site + 1;
    num_params = 0;
    adjust_seh32_helper_breakpoint(cpu, false, vitreo::cpu::STATUS_BREAKPOINT,
                                   address, num_params, params);
    EXPECT_EQ(address, site + 1);
    EXPECT_EQ(cpu.rip, site + 1);
    EXPECT_EQ(num_params, 0u);
}

// A chain the guest emptied, replaced or corrupted never reaches the
// thread-start frame: no top-level filter, and the process ends with the
// code (seh32_dispatch_contract_probe empty-raise+filter, zero-raise+filter,
// lone-frame-raise+filter, misaligned-raise+filter, nonstack-raise+filter,
// start-outer-only+filter).
TEST(Seh32DispatchContractTest, ChainWithoutThreadStartFrameRunsNoFilter) {
    vitreo::winapi::clear_vectored_exception_handlers_for_test();
    struct Head {
        const char* name;
        u32 head;
        bool lone_frame;
    };
    const Head heads[] = {
        {"empty", 0xFFFFFFFFu, false},
        {"zero", 0, false},
        {"lone-frame", kFrames[1], true},
        {"misaligned", kFrames[1] + 1, false},
        {"nonstack", kLog + 0x200, false},
        {"outer-only", kStartOuter, false},
    };
    for (const Head& h : heads) {
        for (const bool callback : {false, true}) {
            SCOPED_TRACE(std::string(h.name) + (callback ? " callback" : " loop"));
            Guest guest(h.lone_frame ? 1 : 0, {}, !h.lone_frame);
            if (!h.lone_frame) {
                const u32 reg = h.head == kStartOuter ? h.head : kLog + 0x200;
                if (h.head != kStartOuter) {
                    EXPECT_TRUE(guest.memory.write_u32(reg, 0xFFFFFFFFu).is_ok());
                    EXPECT_TRUE(guest.memory.write_u32(reg + 4, kHandler).is_ok());
                }
                EXPECT_TRUE(guest.memory.write_u32(kTeb, h.head).is_ok());
            }
            const vitreo::u64 previous_filter =
                vitreo::winapi::set_unhandled_exception_filter_guest(kFilter);
            EXPECT_FALSE(guest.run(callback));
            (void)vitreo::winapi::set_unhandled_exception_filter_guest(
                previous_filter);
            EXPECT_EQ(guest.memory.read_u32(kFilterCalls).value_or(0), 0u);
            EXPECT_EQ(guest.rows().size(), h.lone_frame ? 1u : 0u);
            if (!callback) {
                EXPECT_EQ(static_cast<u32>(guest.last.exit_code), kCodeA);
            }
        }
    }
}

// RtlUnwind's protector, called directly with each ExceptionFlags value
// (seh32_dispatch_contract_probe unwind-protector): 3 with the saved frame in
// *DispatcherContext while unwinding, else 1 with it untouched.
TEST(Seh32DispatchContractTest, UnwindProtectorDispositionsMatchWindows) {
    std::ifstream in(std::string(VITREO_ORACLE_PROBE_DIR) +
                     "/seh32_dispatch_contract_probe.expected");
    ASSERT_TRUE(in.is_open());
    struct Row { u32 flags, disposition, output; };
    std::vector<Row> rows;
    std::string line;
    bool in_scenario = false;
    while (std::getline(in, line)) {
        if (!line.empty() && line[0] == '[') {
            if (in_scenario) break;
            in_scenario = line == "[unwind-protector]";
            continue;
        }
        Row row{};
        if (in_scenario &&
            std::sscanf(line.c_str(), "    flags=%x disposition=%u output=%x",
                        &row.flags, &row.disposition, &row.output) == 3) {
            rows.push_back(row);
        }
    }
    ASSERT_EQ(rows.size(), 32u);

    Guest guest(0, {}, false);
    ASSERT_TRUE(vitreo::cpu::ensure_seh32_exception_protector(guest.memory).is_ok());
    constexpr GuestAddr record = 0x24000;
    constexpr GuestAddr registration = 0x24100;
    constexpr GuestAddr output = 0x24200;
    ASSERT_TRUE(guest.memory.write_u32(registration + 8, 0x12345678u).is_ok());
    for (const Row& row : rows) {
        SCOPED_TRACE(row.flags);
        ASSERT_TRUE(guest.memory.write_u32(record + vitreo::cpu::EREC32_FLAGS,
                                           row.flags).is_ok());
        ASSERT_TRUE(guest.memory.write_u32(output, 0xa5a5a5a5u).is_ok());
        const vitreo::u64 args[4] = {record, registration, 0, output};
        bool completed = false;
        const auto disposition = run_guest_callback(
            guest.cpu, guest.memory, guest.registry, guest.process_mgr,
            vitreo::cpu::seh32_unwind_protector_addr(), args, 4, false,
            &completed);
        EXPECT_TRUE(completed);
        EXPECT_EQ(static_cast<u32>(disposition), row.disposition);
        EXPECT_EQ(guest.memory.read_u32(output).value_or(0), row.output);
    }
}
