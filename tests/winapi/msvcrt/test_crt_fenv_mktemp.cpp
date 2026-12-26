// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_crt_fenv_mktemp.cpp
/// @brief ucrtbase <fenv.h>, imaxabs/imaxdiv and the _mktemp family against
///        tests/oracle_data/crt_fenv_mktemp.{x64,x86}.expected (Windows 11,
///        tools/oracle_probe/crt_fenv_mktemp_probe.c). Every expected value
///        below is read from those files: the hardware state the probe
///        printed is loaded into the CPU, the function is called, and the
///        result and the hardware state after are compared with Windows'.

#include <gtest/gtest.h>
#include <vitreo/common.hpp>
#include "capsule/vfs/host_filesystem.hpp"
#include "capsule/vfs/vfs.hpp"
#include "core/cpu/state/cpu_state.hpp"
#include "core/math/host_fenv.hpp"
#include "core/memory/guest_memory.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/msvcrt/io/crt_mktemp.hpp"
#include "winapi/msvcrt/math/crt_inttypes.hpp"
#include "winapi/msvcrt/memory/crt_memory.hpp"
#include "winapi/msvcrt/runtime/crt_data.hpp"
#include "winapi/msvcrt/runtime/crt_init.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"

#include <cfenv>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <unistd.h>
#include <vector>

#ifndef VITREO_ORACLE_PROBE_DIR
#define VITREO_ORACLE_PROBE_DIR "tests/oracle_data"
#endif

using namespace vitreo;
using namespace vitreo::winapi;

namespace {

constexpr GuestAddr kArena = 0x20000000;
constexpr GuestAddr kStack = kArena + 0x40000;
constexpr GuestAddr kData = kArena + 0x50000;
constexpr GuestAddr kBuf = kArena + 0x60000;

std::vector<std::string> expected_lines(bool x64) {
    std::ifstream in(std::string(VITREO_ORACLE_PROBE_DIR) + "/crt_fenv_mktemp." + (x64 ? "x64" : "x86") +
                     ".expected");
    std::vector<std::string> out;
    std::string line;
    while (std::getline(in, line)) out.push_back(line);
    return out;
}

/// The first line beginning with @p prefix (exact through the end of the
/// prefix), or nullopt.
std::optional<std::string> line_with(const std::vector<std::string>& lines, const std::string& prefix, usize nth = 0) {
    for (const auto& l : lines) {
        if (l.rfind(prefix, 0) == 0 && nth-- == 0) return l;
    }
    return std::nullopt;
}

/// The value after " name=" (or at the start) in @p line, as a number.
std::optional<u64> field(const std::string& line, const std::string& name) {
    usize at = 0;
    for (;;) {
        at = line.find(name + "=", at);
        if (at == std::string::npos) return std::nullopt;
        if (at == 0 || line[at - 1] == ' ' || line[at - 1] == '.') break;
        ++at;
    }
    const char* start = line.c_str() + at + name.size() + 1;
    char* end = nullptr;
    const long long v = std::strtoll(start, &end, 0);
    if (end == start) return std::nullopt;
    return static_cast<u64>(v);
}

struct Rig {
    explicit Rig(bool is64) : x64(is64) {
        if (x64) cpu.init_long_mode(); else cpu.init_protected_mode();
        cpu.set_sp(kStack);
        m.attach_cpu(cpu);
        add_crt_fpenv_exports(exports);
        add_ucrt_fenv_exports(exports);
        add_ucrt_inttypes_exports(exports);
        EXPECT_TRUE(crt_data.initialize(memory, 0x6FF00000));
        for (auto& e : create_crt_mktemp_thunks(vfs, mm, crt_data).entries) exports.entries.push_back(std::move(e));
        mm.set_guest_caller([this](GuestAddr, const u64*, usize) -> u64 { ++handler_calls; return 0; });
        (void)mm.exchange_invalid_parameter_handler(0x4444);
    }
    u64 call(const std::string& name, const std::vector<u64>& args) {
        if (x64) {
            u64* regs[4] = {&cpu.gpr.rcx, &cpu.gpr.rdx, &cpu.gpr.r8, &cpu.gpr.r9};
            for (usize i = 0; i < args.size(); ++i) *regs[i] = args[i];
        } else {
            for (usize i = 0; i < args.size(); ++i) (void)memory.write_u32(kStack + 4 + i * 4, static_cast<u32>(args[i]));
        }
        const ExportEntry* found = nullptr;
        for (const auto& e : exports.entries) {
            if (e.name == name) found = &e;
        }
        if (found == nullptr) {
            ADD_FAILURE() << "no export " << name;
            return 0;
        }
        cpu.gpr.rax = 0xDEADBEEFull;
        found->handler(m);
        return cpu.gpr.rax;
    }
    i32 icall(const std::string& name, const std::vector<u64>& args) { return static_cast<i32>(call(name, args)); }
    /// Load the hardware state a ".hw" line printed (x87 status as its six flags).
    void load_hw(const std::string& line) {
        math::clear_host_fp_exceptions();
        math::discard_sse_exceptions();
        cpu.sse.mxcsr = static_cast<u32>(*field(line, "mxcsr"));
        if (!x64) {
            cpu.fpu.control_word = static_cast<u16>(*field(line, "x87cw"));
            cpu.fpu.status_word = static_cast<u16>(*field(line, "x87sw"));
        } else {
            cpu.fpu.control_word = 0x27F;
            cpu.fpu.status_word = 0;
        }
    }
    void expect_hw(const std::string& line, const std::string& what) {
        EXPECT_EQ(cpu.sse.mxcsr, *field(line, "mxcsr")) << what;
        if (!x64) {
            EXPECT_EQ(cpu.fpu.control_word, *field(line, "x87cw")) << what;
            EXPECT_EQ(cpu.fpu.status_word & 0x3Fu, *field(line, "x87sw")) << what;
        }
    }
    std::pair<u32, u32> env_at(GuestAddr a) {
        return {memory.read_u32(a).value_or(0), memory.read_u32(a + 4).value_or(0)};
    }
    GuestAddr put_env(u32 ctl, u32 stat) {
        (void)memory.write_u32(kData, ctl);
        (void)memory.write_u32(kData + 4, stat);
        return kData;
    }
    u32 errno_value() { return memory.read_u32(mm.errno_addr()).value_or(0); }

    bool x64;
    GuestMemory memory;
    CrtMemoryManager mm{memory, kArena, 0x100000};
    CrtDataBlock crt_data;
    capsule::Vfs vfs;
    cpu::CpuState cpu;
    Marshaler m{memory};
    DllExports exports;
    int handler_calls = 0;
};

/// Fill an fenv_t slot with a sentinel.
bool memory_fill(Rig& r, GuestAddr a) {
    return r.memory.write_u32(a, 0xdeadbeef).is_ok() && r.memory.write_u32(a + 4, 0xdeadbeef).is_ok();
}

/// The guest's rounding mode is the host thread's: put back what it was, or
/// the tests that follow round differently.
class CrtFenv : public ::testing::TestWithParam<bool> {
protected:
    void SetUp() override { ASSERT_EQ(std::fegetenv(&m_host), 0); }
    void TearDown() override { EXPECT_EQ(std::fesetenv(&m_host), 0); }

private:
    std::fenv_t m_host{};
};

TEST_P(CrtFenv, MatchesWindows) {
    const bool x64 = GetParam();
    const auto lines = expected_lines(x64);
    ASSERT_TRUE(line_with(lines, "probe=crt_fenv_mktemp")) << "missing .expected";
    Rig r(x64);
    const GuestAddr env = kData + 0x100;

    // Initial environment.
    r.load_hw(*line_with(lines, "initial.hw"));
    EXPECT_EQ(r.icall("fegetround", {}), static_cast<i32>(*field(*line_with(lines, "fegetround.initial"), "fegetround.initial")));
    (void)memory_fill(r, env);
    EXPECT_EQ(r.icall("fegetenv", {env}), 0);
    const auto initial = *line_with(lines, "fegetenv.initial");
    EXPECT_EQ(r.env_at(env), std::make_pair(static_cast<u32>(*field(initial, "ctl")), static_cast<u32>(*field(initial, "stat"))));

    // fesetround from the initial state.
    for (const char* round : {"0x0", "0x100", "0x200", "0x300", "0x400", "0xff", "0xffffffff", "0x301"}) {
        const std::string tag = std::string("fesetround.") + round;
        r.load_hw(*line_with(lines, "initial.hw"));
        const auto result = *line_with(lines, tag + " ");
        EXPECT_EQ(r.icall("fesetround", {std::strtoull(round, nullptr, 16)}), static_cast<i32>(*field(result, "ret"))) << tag;
        EXPECT_EQ(static_cast<u32>(r.icall("fegetround", {})), static_cast<u32>(*field(result, "fegetround"))) << tag;
        r.expect_hw(*line_with(lines, tag + ".hw"), tag);
        EXPECT_EQ(r.icall("fegetenv", {env}), 0);
        const auto e = *line_with(lines, tag + ".env");
        EXPECT_EQ(r.env_at(env), std::make_pair(static_cast<u32>(*field(e, "ctl")), static_cast<u32>(*field(e, "stat")))) << tag;
    }

    // fegetenv over the states _controlfp produced, and fesetenv back.
    for (const auto& l : lines) {
        if (l.rfind("controlfp.", 0) != 0 || l.find(".env ret=") == std::string::npos) continue;
        const std::string tag = l.substr(0, l.find(".env "));
        r.load_hw(*line_with(lines, tag + ".hw"));
        EXPECT_EQ(r.icall("fegetenv", {env}), 0);
        const auto words = std::make_pair(static_cast<u32>(*field(l, "ctl")), static_cast<u32>(*field(l, "stat")));
        EXPECT_EQ(r.env_at(env), words) << tag;
        EXPECT_EQ(static_cast<u32>(r.icall("fegetround", {})), static_cast<u32>(*field(l, "round"))) << tag;
        r.load_hw(*line_with(lines, "initial.hw"));
        EXPECT_EQ(r.icall("fesetenv", {env}), static_cast<i32>(*field(*line_with(lines, tag + ".fesetenv_back"), "ret")))
            << tag;
        r.expect_hw(*line_with(lines, tag + ".hw", 1), tag + " after fesetenv");
    }

    // Status flags: fetestexcept, fegetexceptflag, feclearexcept.
    for (const char* bit : {"0x01", "0x02", "0x04", "0x08", "0x10"}) {
        const std::string tag = std::string("raise.") + bit;
        r.load_hw(*line_with(lines, tag + ".hw"));
        const auto l = *line_with(lines, tag + " fetestexcept_all");
        const u64 b = std::strtoull(bit, nullptr, 16);
        EXPECT_EQ(r.icall("fetestexcept", {0x1f}), static_cast<i32>(*field(l, "fetestexcept_all"))) << tag;
        EXPECT_EQ(r.icall("fetestexcept", {b}), static_cast<i32>(*field(l, "fetestexcept_self"))) << tag;
        EXPECT_EQ(r.icall("fegetenv", {env}), 0);
        EXPECT_EQ(r.env_at(env).second, static_cast<u32>(*field(l, "env.stat"))) << tag;
        EXPECT_EQ(r.icall("fegetexceptflag", {env, 0x1f}), 0);
        EXPECT_EQ(r.memory.read_u32(env).value_or(0), static_cast<u32>(*field(l, "flag"))) << tag;
        EXPECT_EQ(r.icall("fegetexceptflag", {env, 0x01}), 0);
        EXPECT_EQ(r.memory.read_u32(env).value_or(0),
                  static_cast<u32>(*field(*line_with(lines, tag + " fegetexceptflag_inexact_only"), "flag")))
            << tag;
        EXPECT_EQ(r.icall("feclearexcept", {b}), 0);
        r.expect_hw(*line_with(lines, tag + ".hw", 1), tag + " after feclearexcept");
    }

    // fesetexceptflag from a clear state (first pass: ret and the state after).
    for (const char* f : {"0x1", "0x10", "0x1f", "0x3f", "0xffffffff"}) {
        const std::string tag = std::string("fesetexceptflag.") + f;
        r.load_hw(*line_with(lines, "initial.hw"));
        (void)r.memory.write_u32(env, static_cast<u32>(std::strtoull(f, nullptr, 16)));
        EXPECT_EQ(r.icall("fesetexceptflag", {env, 0x1f}), static_cast<i32>(*field(*line_with(lines, tag + " ret"), "ret")))
            << tag;
        r.expect_hw(*line_with(lines, tag + ".hw"), tag);
        r.load_hw(*line_with(lines, "initial.hw"));
        EXPECT_EQ(r.icall("fesetexceptflag", {env, 0x08}),
                  static_cast<i32>(*field(*line_with(lines, tag + ".only_divbyzero"), "ret")))
            << tag;
        EXPECT_EQ(r.icall("fetestexcept", {0x1f}),
                  static_cast<i32>(*field(*line_with(lines, tag + ".only_divbyzero"), "fetestexcept")))
            << tag;
    }

    // fesetenv with built values: the result is independent of the state before.
    for (const auto& l : lines) {
        if (l.rfind("fesetenv.0x", 0) != 0 || l.find(" ret=") == std::string::npos) continue;
        const std::string tag = l.substr(0, l.find(' '));
        const usize under = tag.find('_');
        const u32 ctl = static_cast<u32>(std::strtoull(tag.c_str() + 9, nullptr, 16));
        const u32 stat = static_cast<u32>(std::strtoull(tag.c_str() + under + 1, nullptr, 16));
        r.load_hw(*line_with(lines, "initial.hw"));
        EXPECT_EQ(r.icall("fesetenv", {r.put_env(ctl, stat)}), static_cast<i32>(*field(l, "ret"))) << tag;
        EXPECT_EQ(static_cast<u32>(r.icall("fegetround", {})), static_cast<u32>(*field(l, "round"))) << tag;
        EXPECT_EQ(r.icall("fetestexcept", {0x1f}), static_cast<i32>(*field(l, "test"))) << tag;
        r.expect_hw(*line_with(lines, tag + ".hw"), tag);
        EXPECT_EQ(r.icall("fegetenv", {env}), 0);
        const auto rb = *line_with(lines, tag + ".readback");
        EXPECT_EQ(r.env_at(env), std::make_pair(static_cast<u32>(*field(rb, "ctl")), static_cast<u32>(*field(rb, "stat"))))
            << tag;
    }

    // Sequenced pass. Its base state is the one feholdexcept.default printed
    // (the denormal mask had been cleared by an earlier fesetenv).
    const std::string base = *line_with(lines, "seq.feholdexcept.default.hw");
    struct Hold { const char* name; u32 flags; u32 mxcsr_clear; u32 mxcsr_set; u16 fcw_clear; u16 fcw_set; };
    const Hold holds[] = {
        {"default", 0, 0, 0, 0, 0},
        {"default_inexact", 0x01, 0, 0, 0, 0},
        {"default_all_flags", 0x1f, 0, 0, 0, 0},
        {"unmask_overflow", 0, 0x400, 0, 0x8, 0},
        {"round_up", 0, 0, 0x4000, 0, 0x800},
    };
    for (const Hold& h : holds) {
        const std::string tag = std::string("seq.feholdexcept.") + h.name;
        r.load_hw(base);
        // The flags raise_sse() leaves: MXCSR on x64, the x87 status on x86.
        const u32 hw_flags = (h.flags & 1 ? 0x20u : 0) | (h.flags & 2 ? 0x10u : 0) | (h.flags & 4 ? 0x08u : 0) |
                             (h.flags & 8 ? 0x04u : 0) | (h.flags & 0x10 ? 0x01u : 0);
        if (x64) r.cpu.sse.mxcsr |= hw_flags;
        else r.cpu.fpu.status_word = static_cast<u16>(r.cpu.fpu.status_word | hw_flags);
        r.cpu.sse.mxcsr = (r.cpu.sse.mxcsr & ~h.mxcsr_clear) | h.mxcsr_set;
        if (!x64) r.cpu.fpu.control_word = static_cast<u16>((r.cpu.fpu.control_word & ~h.fcw_clear) | h.fcw_set);
        const auto l = *line_with(lines, tag + " ret");
        EXPECT_EQ(r.icall("feholdexcept", {env}), static_cast<i32>(*field(l, "ret"))) << tag;
        const std::string saved = l.substr(l.find("saved=") + 6);
        EXPECT_EQ(r.env_at(env).first, static_cast<u32>(std::strtoull(saved.c_str(), nullptr, 16))) << tag;
        EXPECT_EQ(r.env_at(env).second, static_cast<u32>(std::strtoull(saved.c_str() + saved.find('/') + 1, nullptr, 16)))
            << tag;
        EXPECT_EQ(r.icall("fetestexcept", {0x1f}), static_cast<i32>(*field(l, "test"))) << tag;
        EXPECT_EQ(r.icall("fegetenv", {env}), 0);
        const std::string now = l.substr(l.find("now=") + 4);
        EXPECT_EQ(r.env_at(env).first, static_cast<u32>(std::strtoull(now.c_str(), nullptr, 16))) << tag;
    }
    struct Flag { const char* name; u32 raise; u32 value; u32 mask; };
    const u32 pk = x64 ? 0x01000001u : 0x01010001u;
    const Flag flags[] = {
        {"A_inexact_clear_inv_inex", 0x01, 0, 0x11},
        {"B_invalid_clear_inv", 0x10, 0, 0x10},
        {"C_inexact_set_inv", 0x01, 0x10 * pk, 0x10},
        {"D_inexact_set_inv_mask_both", 0x01, 0x10 * pk, 0x11},
        {"E_none_set_low_only", 0, 0x10, 0x10},
        {"F_none_set_sse_only", 0, 0x10000000, 0x10},
        {"G_none_set_x87_only", 0, 0x00100000, 0x10},
    };
    for (const Flag& f : flags) {
        const std::string tag = std::string("seq.fesetexceptflag.") + f.name;
        r.load_hw(base);
        const u32 hw_flags = (f.raise & 1 ? 0x20u : 0) | (f.raise & 0x10 ? 0x01u : 0);
        if (x64) r.cpu.sse.mxcsr |= hw_flags;
        else r.cpu.fpu.status_word = static_cast<u16>(r.cpu.fpu.status_word | hw_flags);
        (void)r.memory.write_u32(env + 8, f.value);
        const auto l = *line_with(lines, tag + " ");
        EXPECT_EQ(r.icall("fesetexceptflag", {env + 8, f.mask}), static_cast<i32>(*field(l, "ret"))) << tag;
        EXPECT_EQ(r.icall("fetestexcept", {0x1f}), static_cast<i32>(*field(l, "test"))) << tag;
        EXPECT_EQ(r.icall("fegetenv", {env}), 0);
        EXPECT_EQ(r.env_at(env).second, static_cast<u32>(*field(l, "stat"))) << tag;
    }
    for (const char* c : {"seq.feclearexcept(0x20)", "seq.feclearexcept(-1)", "seq.feclearexcept(0)"}) {
        r.load_hw(base);
        if (x64) r.cpu.sse.mxcsr |= 0x3Du;
        else r.cpu.fpu.status_word = static_cast<u16>(r.cpu.fpu.status_word | 0x3Du);
        const std::string arg(c + 18, std::strlen(c) - 19);
        const auto l = *line_with(lines, std::string(c) + " ");
        EXPECT_EQ(r.icall("feclearexcept", {static_cast<u64>(std::strtoll(arg.c_str(), nullptr, 0))}),
                  static_cast<i32>(*field(l, "ret"))) << c;
        EXPECT_EQ(r.icall("fetestexcept", {0x1f}), static_cast<i32>(*field(l, "test"))) << c;
    }
    if (!x64) {
        // The units disagree on rounding: fegetround reports -1.
        r.load_hw(*line_with(lines, "initial.hw"));
        r.cpu.sse.mxcsr |= 0x4000;
        EXPECT_EQ(static_cast<u32>(r.icall("fegetround", {})),
                  static_cast<u32>(*field(*line_with(lines, "seq.split.sse_round_up"), "fegetround")));
    }
}

TEST_P(CrtFenv, ImaxdivAndImaxabs) {
    const bool x64 = GetParam();
    const auto lines = expected_lines(x64);
    Rig r(x64);
    const long long cases[][2] = {{7, 2}, {-7, 2}, {7, -2}, {-7, -2}, {0x7fffffffffffffffLL, 3},
                                  {-0x7fffffffffffffffLL - 1, 7}};
    for (const auto& c : cases) {
        char prefix[96];
        std::snprintf(prefix, sizeof prefix, "imaxdiv(%lld,%lld)=", c[0], c[1]);
        const auto l = line_with(lines, prefix);
        ASSERT_TRUE(l) << prefix;
        const std::string v = l->substr(std::strlen(prefix));
        const long long quot = std::strtoll(v.c_str(), nullptr, 10);
        const long long rem = std::strtoll(v.c_str() + v.find(',') + 1, nullptr, 10);
        const u64 n = static_cast<u64>(c[0]), d = static_cast<u64>(c[1]);
        const u64 ret = x64 ? r.call("imaxdiv", {kBuf, n, d})
                            : r.call("imaxdiv", {kBuf, n & 0xffffffffu, n >> 32, d & 0xffffffffu, d >> 32});
        EXPECT_EQ(ret & (x64 ? ~u64{0} : 0xffffffffu), kBuf);
        EXPECT_EQ(static_cast<long long>(r.memory.read_u64(kBuf).value_or(0)), quot) << prefix;
        EXPECT_EQ(static_cast<long long>(r.memory.read_u64(kBuf + 8).value_or(0)), rem) << prefix;
    }
    const auto abs_line = *line_with(lines, "imaxabs(-5)");
    const auto abs64 = [&](long long v) -> long long {
        const u64 u = static_cast<u64>(v);
        (void)(x64 ? r.call("imaxabs", {u}) : r.call("imaxabs", {u & 0xffffffffu, u >> 32}));
        return static_cast<long long>(x64 ? r.cpu.gpr.rax
                                          : ((r.cpu.gpr.rdx & 0xffffffffu) << 32) | (r.cpu.gpr.rax & 0xffffffffu));
    };
    EXPECT_EQ(abs64(-5), std::strtoll(abs_line.c_str() + abs_line.find("imaxabs(-5)=") + 12, nullptr, 10));
    EXPECT_EQ(abs64(5), 5);
    EXPECT_EQ(abs64(-0x7fffffffffffffffLL - 1),
              std::strtoll(abs_line.c_str() + abs_line.find("imaxabs(min)=") + 13, nullptr, 10));
}

class CrtMktemp : public ::testing::TestWithParam<bool> {
protected:
    void SetUp() override {
        root = std::filesystem::temp_directory_path() / ("vitreo_mktemp_" + std::to_string(::getpid()));
        std::filesystem::remove_all(root);
        std::filesystem::create_directories(root);
    }
    void TearDown() override { std::filesystem::remove_all(root); }
    std::filesystem::path root;
};

TEST_P(CrtMktemp, MatchesWindows) {
    const bool x64 = GetParam();
    const auto lines = expected_lines(x64);
    Rig r(x64);
    ASSERT_TRUE(r.vfs.mount_drive('C', std::make_unique<capsule::HostFileSystem>(root.string())).is_ok());
    char tid[8];
    std::snprintf(tid, sizeof tid, "%05u", ThreadManager::get_current_thread_id_static() % 100000);
    const std::string probe_tid = [&] {
        const auto l = *line_with(lines, "ucrtbase.dll ids");
        return l.substr(l.find("tid_mod100000=") + 14, 5);
    }();
    // The probe's digits are its thread's identifier; this thread's differ.
    // A full five-digit run becomes ours; a partial run (digits written before
    // the scan failed) keeps its length with our identifier's low digits.
    const auto localize = [&](std::string s) {
        for (usize at = s.find(probe_tid); at != std::string::npos; at = s.find(probe_tid)) s.replace(at, 5, tid);
        usize end = s.size();
        usize start = end;
        while (start > 0 && std::isdigit(static_cast<unsigned char>(s[start - 1]))) --start;
        if (end - start > 0 && end - start < 5) s.replace(start, end - start, std::string(tid).substr(5 - (end - start)));
        return s;
    };
    const auto put_narrow = [&](const std::string& s) {
        for (usize i = 0; i < 64; ++i) (void)r.memory.write_u8(kBuf + i, '#');
        for (usize i = 0; i < s.size(); ++i) (void)r.memory.write_u8(kBuf + i, static_cast<u8>(s[i]));
        (void)r.memory.write_u8(kBuf + s.size(), 0);
    };
    const auto put_wide = [&](const std::string& s) {
        for (usize i = 0; i < 64; ++i) (void)r.memory.write_u16(kBuf + i * 2, '#');
        for (usize i = 0; i < s.size(); ++i) (void)r.memory.write_u16(kBuf + i * 2, static_cast<u8>(s[i]));
        (void)r.memory.write_u16(kBuf + s.size() * 2, 0);
    };
    const auto get = [&](bool wide) {
        std::string s;
        for (usize i = 0; i < 64; ++i) {
            const u16 c = wide ? r.memory.read_u16(kBuf + i * 2).value_or(0) : r.memory.read_u8(kBuf + i).value_or(0);
            if (c == 0) break;
            s.push_back(static_cast<char>(c));
        }
        return s;
    };
    const auto first_unit = [&](bool wide) {
        return wide ? r.memory.read_u16(kBuf).value_or(1) : r.memory.read_u8(kBuf).value_or(1);
    };

    for (const char* dll : {"ucrtbase.dll", "msvcrt.dll"}) {
        CrtDllFlavorScope flavor(std::string(dll) == "msvcrt.dll" ? CrtDllFlavor::Msvcrt : CrtDllFlavor::Ucrt);
        const bool msvcrt = std::string(dll) == "msvcrt.dll";
        for (const char* t : {"mtXXXXXX", "mtXXXXX", "mtXXXXXXX", "XXXXXX", "XXXXX", "", "ab", "mtXXXaXX", "mtxxxxxx"}) {
            for (bool wide : {false, true}) {
                const std::string tag = std::string(dll) + (wide ? " _wmktemp(\"" : " _mktemp(\"") + t + "\")";
                const auto l = line_with(lines, tag + " ");
                ASSERT_TRUE(l) << tag;
                wide ? put_wide(t) : put_narrow(t);
                r.mm.set_errno(1234);
                r.handler_calls = 0;
                const u64 ret = r.call(wide ? "_wmktemp" : "_mktemp", {kBuf}) & (x64 ? ~u64{0} : 0xffffffffu);
                const std::string want_ret = l->substr(l->find("ret=") + 4, l->find(' ', l->find("ret=")) - l->find("ret=") - 4);
                EXPECT_EQ(ret, want_ret == "buf" ? kBuf : 0u) << tag;
                const usize b = l->find("buf=\"") + 5;
                EXPECT_EQ(get(wide), localize(l->substr(b, l->find('"', b) - b))) << tag;
                EXPECT_EQ(r.errno_value(), *field(*l, "errno")) << tag;
                if (!msvcrt) EXPECT_EQ(r.handler_calls, static_cast<int>(*field(*l, "iph"))) << tag;
            }
        }
        // NULL template.
        r.mm.set_errno(1234);
        EXPECT_EQ(r.call("_mktemp", {0}) & 0xffffffffu, 0u);
        EXPECT_EQ(r.errno_value(), *field(*line_with(lines, std::string(dll) + " _mktemp(NULL)"), "errno"));

        // Existing names advance the letter; 26 of them fail with EEXIST.
        for (int existing : {0, 1, 2, 25, 26}) {
            std::filesystem::remove_all(root);
            std::filesystem::create_directories(root);
            for (int k = 0; k < existing; ++k) {
                std::ofstream(root / (std::string("mt") + static_cast<char>('a' + k) + tid)).put('x');
            }
            const std::string tag = std::string(dll) + " existing=" + std::to_string(existing);
            const auto l = *line_with(lines, tag + " _mktemp ret");
            put_narrow("C:\\mtXXXXXX");
            r.mm.set_errno(1234);
            const u64 ret = r.call("_mktemp", {kBuf}) & (x64 ? ~u64{0} : 0xffffffffu);
            const bool ok = l.find("ret=buf") != std::string::npos;
            EXPECT_EQ(ret, ok ? kBuf : 0u) << tag;
            EXPECT_EQ(r.errno_value(), *field(l, "errno")) << tag;
            if (ok) {
                const auto letter = *line_with(lines, tag + " letter=");
                EXPECT_EQ(get(false), std::string("C:\\mt") + letter.back() + tid) << tag;
            } else if (!msvcrt) {
                EXPECT_EQ(first_unit(false), 0u) << tag;
            } else {
                EXPECT_EQ(get(false), localize("C:\\" + l.substr(l.find("buf=\"") + 5, 8))) << tag;
            }
            const auto s = *line_with(lines, tag + " _mktemp_s ");
            put_narrow("C:\\mtXXXXXX");
            r.mm.set_errno(1234);
            EXPECT_EQ(r.call("_mktemp_s", {kBuf, 64}) & 0xffffffffu, *field(s, "ret")) << tag;
            EXPECT_EQ(r.errno_value(), *field(s, "errno")) << tag;
        }
        std::filesystem::remove_all(root);
        std::filesystem::create_directories(root);
        // A directory of the name counts as existing.
        std::filesystem::create_directories(root / (std::string("mta") + tid));
        put_narrow("C:\\mtXXXXXX");
        ASSERT_NE(r.call("_mktemp", {kBuf}) & 0xffffffffu, 0u);
        const auto dir_line = *line_with(lines, std::string(dll) + " existing_dir");
        EXPECT_EQ(get(false)[5], dir_line.back());
        std::filesystem::remove_all(root);
        std::filesystem::create_directories(root);

        // _mktemp_s / _wmktemp_s size and template checks.
        struct S { const char* t; u64 size; bool null; };
        const S cases[] = {{"mtXXXXXX", 64, false}, {"mtXXXXXX", 9, false}, {"mtXXXXXX", 8, false},
                           {"mtXXXXXX", 0, false},  {"mtXXXXX", 64, false}, {"XXXXXX", 7, false},
                           {"mtXXXXXX", 64, true},  {"mtXXXXXX", 3, false}};
        for (const S& c : cases) {
            for (bool wide : {false, true}) {
                char tag[96];
                std::snprintf(tag, sizeof tag, "%s %s(\"%s\",%u%s)", dll, wide ? "_wmktemp_s" : "_mktemp_s", c.t,
                              static_cast<unsigned>(c.size), c.null ? ",NULL" : "");
                const auto l = line_with(lines, std::string(tag) + " ");
                ASSERT_TRUE(l) << tag;
                wide ? put_wide(c.t) : put_narrow(c.t);
                r.mm.set_errno(1234);
                r.handler_calls = 0;
                const u64 ret = r.call(wide ? "_wmktemp_s" : "_mktemp_s", {c.null ? 0 : kBuf, c.size}) & 0xffffffffu;
                EXPECT_EQ(ret, *field(*l, "ret")) << tag;
                EXPECT_EQ(r.errno_value(), *field(*l, "errno")) << tag;
                if (!msvcrt) EXPECT_EQ(r.handler_calls, static_cast<int>(*field(*l, "iph"))) << tag;
                // buf= renders the first 12 units: '0' NUL, 'L' the letter, 'D' a digit, '#' untouched.
                const std::string shown = l->substr(l->find("buf=") + 4);
                for (usize i = 0; i < 12 && i < shown.size(); ++i) {
                    const u16 unit = wide ? r.memory.read_u16(kBuf + i * 2).value_or(0) : r.memory.read_u8(kBuf + i).value_or(0);
                    const char want = shown[i];
                    if (want == '0') EXPECT_EQ(unit, 0u) << tag << " unit " << i;
                    // 'D' and the literal digits the probe printed are thread-id digits.
                    else if (want == 'D' || (want >= '1' && want <= '9'))
                        EXPECT_TRUE(unit >= '0' && unit <= '9') << tag << " unit " << i;
                    else if (want == 'L') EXPECT_TRUE(unit >= 'a' && unit <= 'z') << tag << " unit " << i;
                    else EXPECT_EQ(unit, static_cast<u16>(want)) << tag << " unit " << i;
                }
            }
        }
    }
}

INSTANTIATE_TEST_SUITE_P(Bitness, CrtFenv, ::testing::Values(false, true),
                         [](const auto& info) { return info.param ? std::string("x64") : std::string("x86"); });
INSTANTIATE_TEST_SUITE_P(Bitness, CrtMktemp, ::testing::Values(false, true),
                         [](const auto& info) { return info.param ? std::string("x64") : std::string("x86"); });

}  // namespace
