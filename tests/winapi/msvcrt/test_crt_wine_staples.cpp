/// @file test_crt_wine_staples.cpp
/// @brief msvcrt.dll exports that programs often import: the data exports
///        (_sys_errlist/_sys_nerr, _daylight/_timezone/_tzname, x64 __argv),
///        _swab, _lfind, _getmaxstdio/_setmaxstdio, _commit, _pipe, tmpnam,
///        _wstat/_stat, system, _popen and _pclose, both ABIs.
///
/// Expected values are Windows' own msvcrt.dll output, recorded by
/// tools/oracle_probe/msvcrt_staples_probe.c on winoracle
/// (tests/oracle_data/msvcrt_staples_probe{32,64}.expected). UCRT-only
/// bounds come from the UCRT source the Windows SDK ships.
///
/// Not compared, and why:
///  * the process-specific values (argv strings, pid-derived tmpnam names,
///    file times that depend on the zone the probe ran in): the test checks
///    the rule each row shows instead;
///  * spawned children's exit codes come from a stand-in for
///    kernel32!CreateProcessW that "runs" `cmd /c exit N` (as test_crt_m1c).

#include <gtest/gtest.h>
#include <vitreo/common.hpp>
#include "capsule/vfs/host_filesystem.hpp"
#include "capsule/vfs/vfs.hpp"
#include "core/cpu/state/cpu_state.hpp"
#include "core/memory/guest_memory.hpp"
#include "ipc/hwnd_registry.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/kernel32/console/console.hpp"
#include "winapi/kernel32/environment/environment.hpp"
#include "winapi/system/ntdll/io/file.hpp"
#include "winapi/system/ntdll/object/handle.hpp"
#include "winapi/msvcrt/io/crt_filesystem.hpp"
#include "winapi/msvcrt/io/crt_stdio.hpp"
#include "winapi/msvcrt/memory/crt_memory.hpp"
#include "winapi/msvcrt/runtime/crt_data.hpp"
#include "winapi/msvcrt/runtime/crt_init.hpp"
#include "winapi/msvcrt/runtime/crt_spawn.hpp"
#include "winapi/msvcrt/system/crt_environment.hpp"
#include "winapi/msvcrt/system/crt_time.hpp"
#include "winapi/msvcrt/text/crt_locale.hpp"
#include "winapi/msvcrt/text/crt_string.hpp"

#include <sys/time.h>

#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <string>
#include <vector>

using namespace vitreo;
using namespace vitreo::winapi;

namespace {

constexpr GuestAddr kBase = 0x10000;
constexpr GuestAddr kStack = 0x1F000;
constexpr GuestAddr kBuf = 0x20000;
constexpr GuestAddr kStr = 0x21000;
constexpr GuestAddr kStr2 = 0x21800;
constexpr GuestAddr kCell = 0x23000;
constexpr GuestAddr kCompare = 0x5555;  // stand-in int comparator
constexpr GuestAddr kK32 = 0x7000;      // +0 CreateProcessW, +1 Wait, +2 GetExitCode, +3 CloseHandle
constexpr u32 kUntouched = 1234;        // the probe's errno seed

using Rows = std::vector<std::vector<std::string>>;

Rows oracle(bool x64) {
    std::ifstream in(std::string(VITREO_ORACLE_PROBE_DIR) +
                     (x64 ? "/msvcrt_staples_probe64.expected" : "/msvcrt_staples_probe32.expected"));
    EXPECT_TRUE(in.good());
    Rows rows;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        std::vector<std::string> fields;
        usize start = 0;
        for (;;) {
            const auto tab = line.find('\t', start);
            fields.push_back(line.substr(start, tab - start));
            if (tab == std::string::npos) break;
            start = tab + 1;
        }
        rows.push_back(std::move(fields));
    }
    return rows;
}

/// Every row whose first field is @p key.
std::vector<std::vector<std::string>> rows_of(const Rows& rows, const std::string& key) {
    std::vector<std::vector<std::string>> out;
    for (const auto& r : rows) if (!r.empty() && r[0] == key) out.push_back(r);
    return out;
}
std::vector<std::string> row_of(const Rows& rows, const std::string& key) {
    auto all = rows_of(rows, key);
    EXPECT_FALSE(all.empty()) << key;
    return all.empty() ? std::vector<std::string>{} : all.front();
}
/// The probe prints strings as "text" or NULL.
std::string unquote(const std::string& s) {
    return s.size() >= 2 && s.front() == '"' ? s.substr(1, s.size() - 2) : s;
}
i64 num(const std::string& s) { return std::stoll(s); }

struct Harness {
    std::filesystem::path dir;
    GuestMemory memory;
    capsule::Vfs vfs;
    HandleTable handles;
    FileManager files{vfs, handles, memory};
    ConsoleManager console{handles, true};
    CrtMemoryManager crt{memory, 0x20000000, 0x100000};
    CrtDataBlock crt_data;
    CrtLocaleManager locale{memory, crt};
    CrtTimeManager time{memory, crt, locale};
    EnvironmentManager env{"test.exe", memory};
    CrtEnvironmentManager crt_env{env, memory, crt};
    CrtStdioManager stdio;
    CrtStringManager strings;
    DllExports exports;
    cpu::CpuState cpu;
    Marshaler m{memory};
    bool x64;
    bool msvcrt = true;
    std::vector<std::u16string> launches;
    std::map<u64, u32> exit_codes;
    /// Stand-in child: bytes it writes to its STARTUPINFO stdout, and a
    /// duplicate of its stdin it keeps (the "sink" child reads it later).
    std::string child_output;
    Handle child_stdin_copy = 0;
    u32 child_flags = 0;
    bool child_end_inheritable = false;
    bool parent_end_inheritable = true;

    explicit Harness(bool is64) : x64(is64) {
        char tmpl[] = "/tmp/vitreo_staples_XXXXXX";
        const char* made = ::mkdtemp(tmpl);
        dir = made ? made : "/tmp/vitreo_staples_fallback";
        std::filesystem::create_directories(dir / "Windows" / "System32");
        std::ofstream(dir / "Windows" / "System32" / "cmd.exe") << "MZ";
        EXPECT_TRUE(vfs.mount_drive('C', std::make_unique<capsule::HostFileSystem>(dir)).is_ok());
        EXPECT_TRUE(memory.map_region(kBase, 0x20000, MemoryProtection::ReadWrite).is_ok());
        crt_data.set_guest_64bit(x64);
        EXPECT_TRUE(crt_data.initialize(memory));
        handles.set_close_callback([this](Handle h, HandleType type, void* object) {
            return files.on_handle_close(h, type, object);
        });
        files.set_console_manager(console);
        stdio.set_file_manager(&files);
        stdio.set_console_manager(&console);
        stdio.set_process_services({
            [](const char* name) -> GuestAddr {
                const std::string n = name;
                return n == "CreateProcessW" ? kK32 : n == "WaitForSingleObject" ? kK32 + 1
                     : n == "GetExitCodeProcess" ? kK32 + 2 : n == "CloseHandle" ? kK32 + 3 : 0;
            },
            [this](const char* name) { return crt_env.value(name); }});
        time.set_tz_reader([this]() { return crt_env.value("TZ"); });
        const auto add = [this](DllExports part) {
            for (auto& e : part.entries) exports.entries.push_back(std::move(e));
        };
        add(create_crt_string_thunks(strings, crt, vfs));
        add(create_crt_time_thunks(time));
        add(create_crt_memory_thunks(crt));
        add(create_crt_environment_thunks(crt_env, vfs));
        add(create_crt_stdio_thunks(stdio, vfs, crt, crt_data));
        add(create_crt_filesystem_thunks(vfs, crt));
        add(create_crt_spawn_thunks(crt, crt_env, vfs, CrtSpawnServices{
            [](const char* name) -> GuestAddr {
                const std::string n = name;
                return n == "CreateProcessW" ? kK32 : n == "WaitForSingleObject" ? kK32 + 1
                     : n == "GetExitCodeProcess" ? kK32 + 2 : n == "CloseHandle" ? kK32 + 3 : 0;
            },
            [] { return std::vector<std::pair<std::string, std::string>>{}; }}));
        if (x64) cpu.init_long_mode(); else cpu.init_protected_mode();
        cpu.set_sp(kStack);
        m.attach_cpu(cpu);
        crt.set_guest_caller([this](GuestAddr fn, const u64* args, usize count) -> u64 {
            return guest_call(fn, args, count);
        });
    }
    ~Harness() {
        handles.set_close_callback({});
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }

    std::u16string read16(GuestAddr at) {
        std::u16string s;
        for (u64 i = 0;; ++i) {
            const u16 u = memory.read_u16(at + 2 * i).value_or(0);
            if (u == 0 || s.size() > 0x8000) break;
            s.push_back(u);
        }
        return s;
    }
    u64 guest_call(GuestAddr fn, const u64* args, usize count) {
        (void)count;
        if (fn == kCompare) {
            const i32 a = static_cast<i32>(memory.read_u32(args[0]).value_or(0));
            const i32 b = static_cast<i32>(memory.read_u32(args[1]).value_or(0));
            return static_cast<u32>(a - b);
        }
        if (fn == kK32) {  // CreateProcessW
            const std::u16string cmd = read16(static_cast<GuestAddr>(args[1]));
            launches.push_back(cmd);
            const std::string narrow(cmd.begin(), cmd.end());
            const u64 h = 0x1000 + 8 * launches.size();
            const usize at = narrow.find("exit ");
            exit_codes[h] = at == std::string::npos ? 0u
                : static_cast<u32>(std::atoi(narrow.c_str() + at + 5));
            // STARTUPINFOW: dwFlags at 60/44, hStdInput/Output/Error at
            // 80/88/96 (x64) or 56/60/64 (x86) (processthreadsapi.h).
            const u64 si = args[8];
            child_flags = memory.read_u32(si + (x64 ? 60 : 44)).value_or(0);
            const auto std_handle = [&](int i) -> Handle {
                return static_cast<Handle>(x64 ? memory.read_u64(si + 80 + 8 * i).value_or(0)
                                               : memory.read_u32(si + 56 + 4 * i).value_or(0));
            };
            const Handle out = std_handle(1);
            const Handle in = std_handle(0);
            const auto inheritable = [&](Handle h) {
                return (handles.get_flags(h) & HandleFlags::Inherit) != 0;
            };
            if (narrow.find(" emit") != std::string::npos) {
                child_end_inheritable = inheritable(out);
                (void)files.write_handle_bytes(out, child_output);
            } else if (narrow.find(" sink") != std::string::npos) {
                child_end_inheritable = inheritable(in);
                child_stdin_copy = files.duplicate_handle(in, 2 /*DUPLICATE_SAME_ACCESS*/, 0);
            }
            const u64 pi = args[9];
            if (x64) { (void)memory.write_u64(pi, h); (void)memory.write_u64(pi + 8, h + 4); }
            else { (void)memory.write_u32(pi, static_cast<u32>(h)); (void)memory.write_u32(pi + 4, static_cast<u32>(h + 4)); }
            return 1;
        }
        if (fn == kK32 + 1) return 0;
        if (fn == kK32 + 2) {
            auto it = exit_codes.find(args[0]);
            if (it == exit_codes.end()) return 0;
            (void)memory.write_u32(static_cast<GuestAddr>(args[1]), it->second);
            return 1;
        }
        if (fn == kK32 + 3) return 1;
        ADD_FAILURE() << "unexpected guest call " << std::hex << fn;
        return 0;
    }

    u64 call(const char* name, std::initializer_list<u64> args) {
        usize i = 0;
        for (u64 a : args) {
            if (x64) {
                switch (i) {
                    case 0: cpu.gpr.rcx = a; break;
                    case 1: cpu.gpr.rdx = a; break;
                    case 2: cpu.gpr.r8 = a; break;
                    case 3: cpu.gpr.r9 = a; break;
                    default: EXPECT_TRUE(memory.write_u64(kStack + 8 * (i + 1), a).is_ok());
                }
            } else {
                EXPECT_TRUE(memory.write_u32(kStack + 4 + 4 * i, static_cast<u32>(a)).is_ok());
            }
            ++i;
        }
        cpu.gpr.rax = 0xDEADBEEFDEADBEEFull;
        const ExportEntry* found = nullptr;
        for (const auto& e : exports.entries) if (e.name == name) found = &e;
        EXPECT_NE(found, nullptr) << name;
        if (found) {
            CrtDllFlavorScope scope(msvcrt ? CrtDllFlavor::Msvcrt : CrtDllFlavor::Ucrt);
            found->handler(m);
        }
        return x64 ? cpu.gpr.rax : static_cast<u32>(cpu.gpr.rax);
    }
    i64 ret(u64 v) const { return static_cast<i32>(static_cast<u32>(v)); }
    i64 err() { return static_cast<i32>(crt.get_errno()); }
    void reset() { crt.set_errno(kUntouched); }
    void put_str(GuestAddr at, const std::string& s) {
        (void)memory.write_bytes(at, reinterpret_cast<const u8*>(s.c_str()), s.size() + 1);
    }
    void put_wstr(GuestAddr at, const std::string& s) {
        for (usize k = 0; k <= s.size(); ++k)
            (void)memory.write_u16(at + 2 * k, k < s.size() ? static_cast<u8>(s[k]) : 0);
    }
    std::string str(GuestAddr at) { return m.read_ansi_string(at).value_or(""); }
    u64 ptr(GuestAddr at) {
        return x64 ? memory.read_u64(at).value_or(0) : memory.read_u32(at).value_or(0);
    }
    void fill(GuestAddr at, usize n, u8 v) { for (usize k = 0; k < n; ++k) (void)memory.write_u8(at + k, v); }
    std::string hex(GuestAddr at, usize n) {
        static const char d[] = "0123456789abcdef";
        std::string out;
        for (usize k = 0; k < n; ++k) {
            const u8 b = memory.read_u8(at + k).value_or(0);
            out += d[b >> 4]; out += d[b & 15];
        }
        return out;
    }
};

}  // namespace

TEST(CrtWineStaples, SysErrlistAndSysNerrAreMsvcrtTable) {
    for (bool x64 : {false, true}) {
        SCOPED_TRACE(x64 ? "x64" : "x86");
        Harness h(x64);
        const Rows rows = oracle(x64);
        const auto nerr = row_of(rows, "sys_nerr");
        const GuestAddr count = h.crt_data.resolve_data_import("_sys_nerr");
        ASSERT_NE(count, 0u);
        EXPECT_EQ(static_cast<i64>(h.memory.read_u32(count).value()), num(nerr[1]));
        const GuestAddr table = h.crt_data.resolve_data_import("_sys_errlist");
        ASSERT_NE(table, 0u);
        const auto entries = rows_of(rows, "sys_errlist");
        EXPECT_EQ(static_cast<i64>(entries.size()), num(nerr[1]) + 1);
        for (const auto& r : entries) {
            const u64 slot = table + static_cast<u64>(num(r[1])) * (x64 ? 8 : 4);
            EXPECT_EQ(h.str(h.ptr(slot)), unquote(r[2])) << "index " << r[1];
        }
    }
}

TEST(CrtWineStaples, X64ArgvTableHoldsPointerWidthEntries) {
    CrtDataBlock data;
    data.set_guest_64bit(true);
    GuestMemory memory;
    ASSERT_TRUE(data.initialize(memory, CrtDataBlock::DEFAULT_BASE, "vlc.exe a \"b c\""));
    const u64 argv = memory.read_u64(data.resolve_data_import("__argv")).value();
    EXPECT_EQ(argv, data.argv_table_addr());
    EXPECT_EQ(memory.read_u32(data.resolve_data_import("__argc")).value(), 3u);
    Marshaler m(memory);
    EXPECT_EQ(m.read_ansi_string(memory.read_u64(argv).value()).value(), "vlc.exe");
    EXPECT_EQ(m.read_ansi_string(memory.read_u64(argv + 8).value()).value(), "a");
    EXPECT_EQ(m.read_ansi_string(memory.read_u64(argv + 16).value()).value(), "b c");
    EXPECT_EQ(memory.read_u64(argv + 24).value(), 0u);  // argv_terminator_null
    // _acmdln holds the command line (acmdln row: same text as GetCommandLineA).
    EXPECT_EQ(m.read_ansi_string(memory.read_u64(data.resolve_data_import("_acmdln")).value()).value(),
              "vlc.exe a \"b c\"");
}

TEST(CrtWineStaples, TimeZoneDataExportsAreTheTzsetCells) {
    for (bool x64 : {false, true}) {
        SCOPED_TRACE(x64 ? "x64" : "x86");
        Harness h(x64);
        const Rows rows = oracle(x64);
        h.time.bind_zone_cells(h.crt_data.daylight_addr(), h.crt_data.timezone_addr(),
                               h.crt_data.dstbias_addr(), h.crt_data.tzname_addr(), x64 ? 8 : 4);
        // tz_alias: __daylight() (both) and __p__daylight / __p__timezone /
        // __p__tzname (x86) return the data exports' addresses.
        EXPECT_EQ(h.call("__daylight", {}), h.crt_data.resolve_data_import("_daylight"));
        EXPECT_EQ(h.call("__p__timezone", {}), h.crt_data.resolve_data_import("_timezone"));
        EXPECT_EQ(h.call("__p__tzname", {}), h.crt_data.resolve_data_import("_tzname"));
        for (const auto& [tz, key] : {std::pair{"EST5EDT", "tz_est5edt"}, std::pair{"JST-9", "tz_jst9"}}) {
            SCOPED_TRACE(tz);
            const auto r = row_of(rows, key);
            h.env.set_variable("TZ", tz);
            (void)h.call("_tzset", {});
            EXPECT_EQ(static_cast<i32>(h.memory.read_u32(h.crt_data.daylight_addr()).value()), num(r[1]));
            EXPECT_EQ(static_cast<i32>(h.memory.read_u32(h.crt_data.timezone_addr()).value()), num(r[2]));
            const GuestAddr names = h.crt_data.tzname_addr();
            EXPECT_EQ(h.str(h.ptr(names)), unquote(r[3]));
            EXPECT_EQ(h.str(h.ptr(names + (x64 ? 8 : 4))), unquote(r[4]));
        }
    }
}

TEST(CrtWineStaples, SwabMatchesMsvcrt) {
    for (bool x64 : {false, true}) {
        SCOPED_TRACE(x64 ? "x64" : "x86");
        Harness h(x64);
        const Rows rows = oracle(x64);
        h.put_str(kStr, "abcdefg");
        for (const auto& r : rows_of(rows, "swab")) {
            h.fill(kBuf, 8, 'x');
            (void)h.memory.write_u8(kBuf + 8, 0);
            h.reset();
            (void)h.call("_swab", {kStr, kBuf, static_cast<u64>(num(r[1]))});
            EXPECT_EQ(h.str(kBuf), r[2]) << "n " << r[1];
            EXPECT_EQ(h.err(), num(r[3])) << "n " << r[1];
        }
        for (const char* key : {"swab_null_src", "swab_null_dst"}) {
            const auto r = row_of(rows, key);
            h.reset();
            if (std::string(key) == "swab_null_src") (void)h.call("_swab", {0, kBuf, 2});
            else (void)h.call("_swab", {kStr, 0, 2});
            EXPECT_EQ(h.err(), num(r[1])) << key;
        }
    }
}

TEST(CrtWineStaples, LfindMatchesMsvcrt) {
    for (bool x64 : {false, true}) {
        SCOPED_TRACE(x64 ? "x64" : "x86");
        Harness h(x64);
        const Rows rows = oracle(x64);
        const GuestAddr arr = kBuf, key = kCell, num_cell = kCell + 8;
        const u32 values[] = {5, 3, 9, 3};
        for (u32 k = 0; k < 4; ++k) (void)h.memory.write_u32(arr + 4 * k, values[k]);
        const auto index = [&](u64 r) -> i64 { return r == 0 ? -1 : static_cast<i64>((r - arr) / 4); };
        const auto lfind = [&](u32 k, u32 n, u64 key_p, u64 base_p, u64 num_p, u64 width, u64 cmp) {
            (void)h.memory.write_u32(key, k);
            (void)h.memory.write_u32(num_cell, n);
            h.reset();
            return h.call("_lfind", {key_p, base_p, num_p, width, cmp});
        };
        auto r = row_of(rows, "lfind_hit");
        EXPECT_EQ(index(lfind(3, 4, key, arr, num_cell, 4, kCompare)), num(r[1]));
        EXPECT_EQ(h.memory.read_u32(num_cell).value(), static_cast<u32>(num(r[3])));
        r = row_of(rows, "lfind_miss");
        EXPECT_EQ(index(lfind(4, 4, key, arr, num_cell, 4, kCompare)), num(r[1]));
        EXPECT_EQ(h.err(), num(r[4]));
        r = row_of(rows, "lfind_zero");
        EXPECT_EQ(lfind(5, 0, key, arr, num_cell, 4, kCompare) != 0, num(r[1]) != 0);
        EXPECT_EQ(h.err(), num(r[2]));
        const std::pair<const char*, std::array<u64, 5>> invalid[] = {
            {"lfind_null_key", {0, arr, num_cell, 4, kCompare}},
            {"lfind_null_base", {key, 0, num_cell, 4, kCompare}},
            {"lfind_null_num", {key, arr, 0, 4, kCompare}},
            {"lfind_null_cmp", {key, arr, num_cell, 4, 0}},
            {"lfind_width0", {key, arr, num_cell, 0, kCompare}},
        };
        for (const auto& [name, a] : invalid) {
            r = row_of(rows, name);
            EXPECT_EQ(lfind(5, 4, a[0], a[1], a[2], a[3], a[4]), 0u) << name;
            EXPECT_EQ(h.err(), num(r[2])) << name;
        }
        r = row_of(rows, "lfind_zero_null_base");
        EXPECT_EQ(lfind(5, 0, key, 0, num_cell, 4, kCompare), 0u);
        EXPECT_EQ(h.err(), num(r[2]));
    }
}

TEST(CrtWineStaples, SetmaxstdioBoundsAndLimit) {
    for (bool x64 : {false, true}) {
        SCOPED_TRACE(x64 ? "x64" : "x86");
        Harness h(x64);
        const Rows rows = oracle(x64);
        EXPECT_EQ(h.ret(h.call("_getmaxstdio", {})), num(row_of(rows, "getmaxstdio")[1]));
        for (const auto& r : rows_of(rows, "setmaxstdio")) {
            h.reset();
            const i64 got = h.ret(h.call("_setmaxstdio", {static_cast<u64>(static_cast<u32>(num(r[1])))}));
            EXPECT_EQ(got, num(r[3])) << r[1];
            EXPECT_EQ(h.ret(h.call("_getmaxstdio", {})), num(r[2])) << r[1];
            EXPECT_EQ(h.err(), num(r[4])) << r[1];
        }
        // UCRT stdio/setmaxf.cpp: [_IOB_ENTRIES = 3, _NHANDLE_ = 8192].
        h.msvcrt = false;
        EXPECT_EQ(h.ret(h.call("_setmaxstdio", {3})), 3);
        EXPECT_EQ(h.ret(h.call("_setmaxstdio", {8192})), 8192);
        // The limit is enforced: with 20 slots and 3 standard streams, the
        // 18th fopen fails with EMFILE.
        h.msvcrt = true;
        ASSERT_EQ(h.ret(h.call("_setmaxstdio", {20})), 20);
        h.put_str(kStr, "C:\\f.txt");
        h.put_str(kStr2, "w");
        std::vector<u64> open;
        for (int k = 0; k < 17; ++k) {
            const u64 f = h.call("fopen", {kStr, kStr2});
            ASSERT_NE(f, 0u) << k;
            open.push_back(f);
        }
        h.reset();
        EXPECT_EQ(h.call("fopen", {kStr, kStr2}), 0u);
        EXPECT_EQ(h.err(), 24);
        EXPECT_EQ(h.ret(h.call("_setmaxstdio", {20})), 20);
        h.reset();
        EXPECT_EQ(h.ret(h.call("_setmaxstdio", {21})), 21);
        for (u64 f : open) (void)h.call("fclose", {f});
    }
}

TEST(CrtWineStaples, CommitMatchesMsvcrt) {
    for (bool x64 : {false, true}) {
        SCOPED_TRACE(x64 ? "x64" : "x86");
        Harness h(x64);
        const Rows rows = oracle(x64);
        for (const auto& r : rows_of(rows, "commit")) {
            h.reset();
            EXPECT_EQ(h.ret(h.call("_commit", {static_cast<u64>(static_cast<u32>(num(r[1])))})), num(r[2])) << r[1];
            EXPECT_EQ(h.err(), num(r[3])) << r[1];
        }
        h.put_str(kStr, "C:\\wsprobe.txt");
        const i64 fd = h.ret(h.call("_open", {kStr, 0x0302, 0x180}));
        EXPECT_EQ(fd, num(row_of(rows, "commit_open_fd")[1]));
        h.put_str(kStr2, "hello");
        (void)h.call("_write", {static_cast<u64>(fd), kStr2, 5});
        h.reset();
        auto r = row_of(rows, "commit_file");
        EXPECT_EQ(h.ret(h.call("_commit", {static_cast<u64>(fd)})), num(r[1]));
        EXPECT_EQ(h.err(), num(r[2]));
        (void)h.call("_close", {static_cast<u64>(fd)});
        h.reset();
        r = row_of(rows, "commit_closed");
        EXPECT_EQ(h.ret(h.call("_commit", {static_cast<u64>(fd)})), num(r[1]));
        EXPECT_EQ(h.err(), num(r[2]));
    }
}

TEST(CrtWineStaples, PipeMatchesMsvcrt) {
    for (bool x64 : {false, true}) {
        SCOPED_TRACE(x64 ? "x64" : "x86");
        Harness h(x64);
        const Rows rows = oracle(x64);
        h.reset();
        auto r = row_of(rows, "pipe_null");
        EXPECT_EQ(h.ret(h.call("_pipe", {0, 64, 0})), num(r[1]));
        EXPECT_EQ(h.err(), num(r[2]));
        const GuestAddr fds = kCell;
        std::map<std::string, std::vector<std::string>> by_mode;
        for (const auto& key : {"pipe_inherit", "pipe_write", "pipe_raw", "pipe_read", "pipe_eof"})
            for (const auto& row : rows_of(rows, key)) by_mode[std::string(key) + row[1]] = row;
        for (const auto& p : rows_of(rows, "pipe")) {
            const u32 mode = static_cast<u32>(std::stoul(p[1], nullptr, 16));
            SCOPED_TRACE("mode " + p[1]);
            (void)h.memory.write_u32(fds, 77);
            (void)h.memory.write_u32(fds + 4, 77);
            h.reset();
            const i64 rc = h.ret(h.call("_pipe", {fds, 64, mode}));
            EXPECT_EQ(rc, num(p[4]));
            EXPECT_EQ(static_cast<i32>(h.memory.read_u32(fds).value()), num(p[2]));
            EXPECT_EQ(static_cast<i32>(h.memory.read_u32(fds + 4).value()), num(p[3]));
            EXPECT_EQ(h.err(), num(p[5]));
            if (rc != 0) continue;
            const u64 rd = h.memory.read_u32(fds).value(), wr = h.memory.read_u32(fds + 4).value();
            const auto inherit = by_mode["pipe_inherit" + p[1]];
            for (int k = 0; k < 2; ++k) {
                const Handle os = static_cast<Handle>(h.call("_get_osfhandle", {k == 0 ? rd : wr}));
                EXPECT_EQ(static_cast<i64>(h.handles.get_flags(os) & HandleFlags::Inherit), num(inherit[2 + k])) << k;
            }
            h.put_str(kStr, std::string("a\nb\x1a") + "c");
            auto w = by_mode["pipe_write" + p[1]];
            EXPECT_EQ(h.ret(h.call("_write", {wr, kStr, 5})), num(w[2]));
            auto raw = by_mode["pipe_raw" + p[1]];
            const i64 prev = h.ret(h.call("_setmode", {rd, 0x8000}));
            EXPECT_EQ(prev, static_cast<i64>(std::stoul(raw[2], nullptr, 16)));
            const i64 got = h.ret(h.call("_read", {rd, kBuf, 32}));
            EXPECT_EQ(got, num(raw[4]));
            EXPECT_EQ(h.hex(kBuf, static_cast<usize>(got > 0 ? got : 0)), raw[3]);
            (void)h.call("_setmode", {rd, static_cast<u64>(prev)});
            h.put_str(kStr, "a\nb");
            (void)h.call("_write", {wr, kStr, 3});
            auto rr = by_mode["pipe_read" + p[1]];
            const i64 n = h.ret(h.call("_read", {rd, kBuf, 32}));
            EXPECT_EQ(n, num(rr[3]));
            EXPECT_EQ(h.hex(kBuf, static_cast<usize>(n > 0 ? n : 0)), rr[2]);
            (void)h.call("_close", {wr});
            auto eof = by_mode["pipe_eof" + p[1]];
            EXPECT_EQ(h.ret(h.call("_read", {rd, kBuf, 32})), num(eof[2]));
            (void)h.call("_close", {rd});
        }
    }
}

TEST(CrtWineStaples, TmpnamNamesAreBase32PidSequence) {
    for (bool x64 : {false, true}) {
        SCOPED_TRACE(x64 ? "x64" : "x86");
        Harness h(x64);
        const Rows rows = oracle(x64);
        // The probe's names: "\s" + pid32 + "." then ".1", ".2", ... ".v", ".10".
        const std::string probe_pid = row_of(rows, "tmpnam_pid32")[1];
        const auto rename = [&](std::string name) {
            return "\\s" + name.substr(2 + probe_pid.size());
        };
        std::string pid;
        for (u32 v = ipc::guest_process_id(); ; v /= 32) {
            pid.insert(pid.begin(), "0123456789abcdefghijklmnopqrstuv"[v % 32]);
            if (v < 32) break;
        }
        h.reset();
        const u64 a = h.call("tmpnam", {0});
        EXPECT_EQ(h.str(a), "\\s" + pid + rename(unquote(row_of(rows, "tmpnam_null")[1])).substr(2));
        EXPECT_EQ(h.err(), kUntouched);
        const u64 b = h.call("tmpnam", {0});
        EXPECT_EQ(a, b);  // tmpnam_null2: the same internal buffer
        EXPECT_EQ(h.str(b), "\\s" + pid + rename(unquote(row_of(rows, "tmpnam_null2")[1])).substr(2));
        EXPECT_EQ(h.call("tmpnam", {kBuf}), x64 ? kBuf : static_cast<u32>(kBuf));
        EXPECT_EQ(h.str(kBuf), "\\s" + pid + rename(unquote(row_of(rows, "tmpnam_buf")[1])).substr(2));
        for (const auto& r : rows_of(rows, "tmpnam_seq")) {
            EXPECT_EQ(h.str(h.call("tmpnam", {0})), "\\s" + pid + rename(unquote(r[2])).substr(2)) << r[1];
        }
        // A name that exists is skipped.
        // The sequence ended at 39 (".17"); 40 is ".18".
        std::ofstream(h.dir / ("s" + pid + ".18")) << "x";
        const std::string next = h.str(h.call("tmpnam", {0}));
        EXPECT_EQ(next, "\\s" + pid + ".19");
    }
}

TEST(CrtWineStaples, WstatLayoutAndErrorsMatchMsvcrt) {
    for (bool x64 : {false, true}) {
        SCOPED_TRACE(x64 ? "x64" : "x86");
        Harness h(x64);
        const Rows rows = oracle(x64);
        std::ofstream(h.dir / "wsprobe.txt") << "hello";
        const auto expected = [&](const char* key) {
            const auto r = row_of(rows, key);
            return std::make_pair(r[1], r);
        };
        const usize size = x64 ? 48 : 36;
        for (const auto& [api, key] : {std::pair{"_wstat", "wstat_file"}, std::pair{"_stat", "stat_file"}}) {
            SCOPED_TRACE(api);
            const auto [bytes, r] = expected(key);
            if (std::string(api) == "_wstat") h.put_wstr(kStr, "C:\\wsprobe.txt");
            else h.put_str(kStr, "C:\\wsprobe.txt");
            h.fill(kBuf, 96, 0xcc);
            h.reset();
            EXPECT_EQ(h.ret(h.call(api, {kStr, kBuf})), num(r[2]));
            EXPECT_EQ(h.err(), num(r[3]));
            // dev, ino, mode, nlink, uid, gid, padding, rdev, size: as Windows.
            EXPECT_EQ(h.hex(kBuf, 24), bytes.substr(0, 48));
            // Only sizeof(struct _stat) bytes are written.
            EXPECT_EQ(h.hex(kBuf + size, 96 - size), bytes.substr(size * 2));
        }
        // Read-only attribute: mode 0x8124 (wstat_readonly).
        std::filesystem::permissions(h.dir / "wsprobe.txt", std::filesystem::perms::owner_read |
                                     std::filesystem::perms::group_read | std::filesystem::perms::others_read);
        h.put_wstr(kStr, "C:\\wsprobe.txt");
        h.fill(kBuf, 96, 0xcc);
        (void)h.call("_wstat", {kStr, kBuf});
        EXPECT_EQ(h.hex(kBuf + 6, 2), row_of(rows, "wstat_readonly")[1].substr(12, 4));
        std::filesystem::permissions(h.dir / "wsprobe.txt", std::filesystem::perms::owner_all);
        h.put_wstr(kStr, "C:\\Windows");
        (void)h.call("_wstat", {kStr, kBuf});
        EXPECT_EQ(h.hex(kBuf + 6, 2), row_of(rows, "wstat_dir_mode")[1]);
        const std::pair<const char*, const char*> failures[] = {
            {"wstat_missing", "C:\\no_such_file.zz"}, {"wstat_wildcard", "C:\\wsprobe*.txt"},
            {"wstat_empty", ""}};
        for (const auto& [key, path] : failures) {
            const auto r = row_of(rows, key);
            h.put_wstr(kStr, path);
            h.fill(kBuf, 96, 0xcc);
            h.reset();
            EXPECT_EQ(h.ret(h.call("_wstat", {kStr, kBuf})), num(r[r.size() - 3])) << key;
            EXPECT_EQ(h.err(), num(r[r.size() - 2])) << key;
            EXPECT_EQ(h.hex(kBuf, 8), "cccccccccccccccc") << key;  // buffer untouched
        }
        h.reset();
        EXPECT_EQ(h.ret(h.call("_wstat", {0, kBuf})), num(row_of(rows, "wstat_null_path")[1]));
        EXPECT_EQ(h.err(), num(row_of(rows, "wstat_null_path")[2]));
        h.reset();
        EXPECT_EQ(h.ret(h.call("_wstat", {kStr, 0})), num(row_of(rows, "wstat_null_buf")[1]));
        EXPECT_EQ(h.err(), num(row_of(rows, "wstat_null_buf")[2]));
    }
}

TEST(CrtWineStaples, SystemRunsTheCommandInterpreterAsMsvcrt) {
    for (bool x64 : {false, true}) {
        SCOPED_TRACE(x64 ? "x64" : "x86");
        Harness h(x64);
        const Rows rows = oracle(x64);
        const auto check = [&](const char* key, u64 command) {
            const auto r = row_of(rows, key);
            h.reset();
            EXPECT_EQ(h.ret(h.call("system", {command})), num(r[1])) << key;
            EXPECT_EQ(h.err(), num(r[2])) << key;
        };
        h.put_str(kStr, "exit 3");
        h.env.set_variable("COMSPEC", "C:\\Windows\\System32\\cmd.exe");
        h.env.set_variable("PATH", "C:\\Windows\\System32");
        check("system_null", 0);
        check("system_exit3", kStr);
        ASSERT_FALSE(h.launches.empty());
        EXPECT_EQ(std::string(h.launches.back().begin(), h.launches.back().end()),
                  "C:\\Windows\\System32\\cmd.exe /c exit 3");
        h.env.set_variable("COMSPEC", "C:\\no_such_dir\\cmd.exe");
        check("badcomspec_system_null", 0);
        check("badcomspec_system_exit3", kStr);  // falls back to cmd.exe on PATH
        h.env.set_variable("PATH", "C:\\no_such_dir");
        check("nointerp_system_null", 0);
        check("nointerp_system_exit3", kStr);
        h.env.delete_variable("COMSPEC");
        check("nocomspec_system_null", 0);
        check("nocomspec_system_exit3", kStr);
        h.env.set_variable("PATH", "C:\\Windows\\System32");
        h.put_str(kStr, "exit 4");
        check("nocomspec_path_system_null", 0);
        check("nocomspec_path_system_exit4", kStr);
    }
}

TEST(CrtWineStaples, PopenValidationAndPcloseMatchMsvcrt) {
    for (bool x64 : {false, true}) {
        SCOPED_TRACE(x64 ? "x64" : "x86");
        Harness h(x64);
        const Rows rows = oracle(x64);
        std::map<std::string, std::vector<std::string>> popen;
        for (const auto& r : rows_of(rows, "popen")) popen[r[1]] = r;
        h.put_str(kStr, "echo hi");
        const std::pair<const char*, const char*> invalid[] = {
            {"mode_q", "q"}, {"mode_rw", "rw"}, {"mode_rx", "rx"}, {"mode_empty", ""}};
        for (const auto& [label, mode] : invalid) {
            h.put_str(kStr2, mode);
            h.reset();
            EXPECT_EQ(h.call("_popen", {kStr, kStr2}), 0u) << label;
            EXPECT_EQ(h.err(), num(popen[label][3])) << label;
        }
        h.put_str(kStr2, "r");
        h.reset();
        EXPECT_EQ(h.call("_popen", {0, kStr2}), 0u);
        EXPECT_EQ(h.err(), num(popen["null_cmd"][3]));
        h.reset();
        EXPECT_EQ(h.call("_popen", {kStr, 0}), 0u);
        EXPECT_EQ(h.err(), num(popen["null_mode"][3]));
        // No interpreter anywhere: NULL with errno 0 (nointerp_echo_r).
        h.env.set_variable("COMSPEC", "C:\\no_such_dir\\cmd.exe");
        h.env.set_variable("PATH", "C:\\no_such_dir");
        h.reset();
        EXPECT_EQ(h.call("_popen", {kStr, kStr2}), 0u);
        EXPECT_EQ(h.err(), num(popen["nointerp_echo_r"][3]));
        // An interpreter exists: the stream runs "<COMSPEC> /c <command>".
        h.env.set_variable("COMSPEC", "C:\\Windows\\System32\\cmd.exe");
        h.reset();
        const u64 stream = h.call("_popen", {kStr, kStr2});
        EXPECT_NE(stream, 0u);
        EXPECT_EQ(h.err(), num(popen["echo_r"][3]));
        ASSERT_FALSE(h.launches.empty());
        EXPECT_EQ(std::string(h.launches.back().begin(), h.launches.back().end()),
                  "C:\\Windows\\System32\\cmd.exe /c echo hi");
        h.reset();
        EXPECT_EQ(h.ret(h.call("_pclose", {stream})), num(row_of(rows, "pclose")[2]));
        EXPECT_EQ(h.err(), kUntouched);
        const auto null_row = row_of(rows, "pclose_null");
        h.reset();
        EXPECT_EQ(h.ret(h.call("_pclose", {0})), num(null_row[1]));
        EXPECT_EQ(h.err(), num(null_row[2]));
        const auto other = row_of(rows, "pclose_not_popen");
        h.put_str(kStr, "C:\\f.txt");
        h.put_str(kStr2, "w");
        const u64 f = h.call("fopen", {kStr, kStr2});
        ASSERT_NE(f, 0u);
        h.reset();
        EXPECT_EQ(h.ret(h.call("_pclose", {f})), num(other[1]));
        EXPECT_EQ(h.err(), num(other[2]));
        (void)h.call("fclose", {f});
    }
}

namespace {
/// batch_process_probe rows: "popen\t<label>..." and the indented lines
/// that follow it, keyed by label.
std::map<std::string, std::vector<std::string>> batch_popen_rows(bool x64) {
    std::ifstream in(std::string(VITREO_ORACLE_PROBE_DIR) +
                     (x64 ? "/batch_process_probe64.expected" : "/batch_process_probe32.expected"));
    EXPECT_TRUE(in.good());
    std::map<std::string, std::vector<std::string>> out;
    std::string line, label;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind("popen\t", 0) == 0 || line.rfind("wpopen\t", 0) == 0) {
            const auto start = line.find('\t') + 1;
            label = line.substr(0, start) + line.substr(start, line.find('\t', start) - start);
            out[label].push_back(line);
        } else if (line.rfind("  ", 0) == 0 && !label.empty()) {
            out[label].push_back(line.substr(2));
        } else {
            label.clear();
        }
    }
    return out;
}
/// The value after "<key>=" in @p line, up to the next space.
std::string field(const std::string& line, const std::string& key) {
    const auto at = line.find(key + "=");
    if (at == std::string::npos) return {};
    const auto start = at + key.size() + 1;
    return line.substr(start, line.find(' ', start) - start);
}
}  // namespace

// The stream over the child's pipe: reads and writes through the descriptor's
// translation, and _pclose's exit code (batch_process_probe popen rows).
TEST(CrtWineStaples, PopenStreamsReadAndWriteThePipeAsMsvcrt) {
    for (bool x64 : {false, true}) {
        SCOPED_TRACE(x64 ? "x64" : "x86");
        Harness h(x64);
        const auto rows = batch_popen_rows(x64);
        h.env.set_variable("COMSPEC", "C:\\Windows\\System32\\cmd.exe");
        // The probe's "emit" child writes these bytes and exits 9.
        static const char kEmit[] = "a\r\nb\nc\x1a" "d\r" "\r\ne\r";
        for (const char* mode : {"rt", "rb", "r"}) {
            const std::string label = std::string("popen\temit_") + mode;
            SCOPED_TRACE(label);
            const auto& r = rows.at(label);
            h.child_output.assign(kEmit, sizeof kEmit - 1);
            h.child_end_inheritable = false;
            h.put_str(kStr, "child.exe emit exit 9");
            h.put_str(kStr2, mode);
            h.reset();
            const u64 f = h.call("_popen", {kStr, kStr2});
            ASSERT_NE(f, 0u);
            EXPECT_EQ(h.err(), 0);
            EXPECT_EQ(h.child_flags, 0x100u);      // STARTF_USESTDHANDLES
            EXPECT_TRUE(h.child_end_inheritable);  // only the child's end
            const u64 fd = h.call("_fileno", {f});
            // popen\tfd_and_handle\t<fd>\t<GetFileType>: descriptor 3, a pipe.
            const std::string& fd_row = rows.at("popen\tfd_and_handle")[0];
            const auto fd_at = fd_row.find('\t', 6) + 1;
            EXPECT_EQ(static_cast<i64>(fd), num(fd_row.substr(fd_at, fd_row.find('\t', fd_at) - fd_at)));
            const Handle parent = static_cast<Handle>(h.call("_get_osfhandle", {fd}));
            EXPECT_EQ(h.handles.get_flags(parent) & HandleFlags::Inherit, 0u);
            h.fill(kBuf, 128, 0);
            const u64 n = h.call("fread", {kBuf, 1, 128, f});
            EXPECT_EQ(h.hex(kBuf, static_cast<usize>(n)), field(r[1], "read"));
            EXPECT_EQ(std::to_string(h.call("feof", {f}) != 0), field(r[1], "eof"));
            EXPECT_EQ(std::to_string(h.ret(h.call("fgetc", {f}))), field(r[1], "next"));
            h.reset();
            EXPECT_EQ(std::to_string(h.ret(h.call("_pclose", {f}))), field(r[2], "pclose"));
            EXPECT_EQ(std::to_string(h.err()), field(r[2], "errno"));
        }
        for (const char* mode : {"wt", "wb", "w"}) {
            const std::string label = std::string("popen\tsink_") + mode;
            SCOPED_TRACE(label);
            const auto& r = rows.at(label);
            const std::string text = std::string(mode) == "w" ? "x\ny\n" : "x\ny\r\n\x1az\n";
            h.put_str(kStr, "child.exe sink exit 11");
            h.put_str(kStr2, mode);
            const u64 f = h.call("_popen", {kStr, kStr2});
            ASSERT_NE(f, 0u);
            EXPECT_TRUE(h.child_end_inheritable);
            h.put_str(kStr2 + 0x100, text);
            EXPECT_EQ(std::to_string(h.ret(h.call("fputs", {kStr2 + 0x100, f})) >= 0),
                      field(r[1], "fputs"));
            h.reset();
            EXPECT_EQ(std::to_string(h.ret(h.call("_pclose", {f}))), field(r[2], "pclose"));
            EXPECT_EQ(std::to_string(h.err()), field(r[2], "errno"));
            // What reached the child's stdin (sink.bin).
            std::string got;
            for (;;) {
                u32 count = 0;
                if (!h.files.read_file(h.child_stdin_copy, kBuf, 64, 0, &count) || count == 0) break;
                got += h.hex(kBuf, count);
            }
            (void)h.files.close_file(h.child_stdin_copy);
            EXPECT_EQ(got, field(r[3], "sink"));
        }
        // Exit codes reach _pclose unchanged (exit300_r, exitneg2_r).
        for (const auto& [label, command] : {std::pair{"exit300_r", "exit 300"},
                                             std::pair{"exitneg2_r", "exit -2"}}) {
            const auto& r = rows.at(std::string("popen\t") + label);
            h.put_str(kStr, command);
            h.put_str(kStr2, "r");
            const u64 f = h.call("_popen", {kStr, kStr2});
            ASSERT_NE(f, 0u) << label;
            EXPECT_EQ(std::to_string(h.ret(h.call("_pclose", {f}))), field(r[1], "pclose")) << label;
        }
        // A read stream refuses writes (write_on_read: -1, EBADF).
        {
            const auto& head = rows.at("popen\twrite_on_read")[0];
            h.child_output = "hi\r\n";
            h.put_str(kStr, "child.exe emit");
            h.put_str(kStr2, "r");
            const u64 f = h.call("_popen", {kStr, kStr2});
            ASSERT_NE(f, 0u);
            h.put_str(kStr2 + 0x100, "zz");
            h.reset();
            EXPECT_EQ(h.ret(h.call("fputs", {kStr2 + 0x100, f})), -1);
            EXPECT_EQ(h.err(), 9);
            EXPECT_NE(head.find("\t-1\t9\t"), std::string::npos);
            (void)h.call("_pclose", {f});
        }
        // _wpopen: the same contract with wchar_t arguments.
        {
            h.child_output = "wide\r\n";
            h.put_wstr(kStr, "child.exe emit");
            h.put_wstr(kStr2, "r");
            const u64 f = h.call("_wpopen", {kStr, kStr2});
            ASSERT_NE(f, 0u);
            ASSERT_EQ(h.call("fgets", {kBuf, 64, f}), static_cast<u64>(kBuf));
            EXPECT_EQ(h.str(kBuf), "wide\n");
            (void)h.call("_pclose", {f});
            h.put_wstr(kStr2, "x");
            h.reset();
            EXPECT_EQ(h.call("_wpopen", {kStr, kStr2}), 0u);
            EXPECT_EQ(std::to_string(h.err()), "22");
            EXPECT_NE(rows.at("wpopen\tmode_x")[0].find("\t0\t22"), std::string::npos);
        }
    }
}

// _fdopen of _pipe descriptors makes the same HANDLE streams: the stream
// mode's 'b' does not undo the descriptor's text translation (batch_process_
// probe "fdopen" rows: "p\nq\x1ar" written through "w" on a text pipe reads
// back through "rb" as 70 0a 71), and fseek / ftell on a pipe stream drop
// the buffer and count within it (ftell_after2, fseek_cur0_after2).
TEST(CrtWineStaples, FdopenOfPipeDescriptorsUsesTheDescriptorTranslation) {
    for (bool x64 : {false, true}) {
        SCOPED_TRACE(x64 ? "x64" : "x86");
        Harness h(x64);
        const auto rows = batch_popen_rows(x64);
        constexpr GuestAddr kFds = kCell;
        ASSERT_EQ(h.call("_pipe", {kFds, 256, 0x4000}), 0u);
        const u64 rfd = h.memory.read_u32(kFds).value();
        const u64 wfd = h.memory.read_u32(kFds + 4).value();
        h.put_str(kStr, "w");
        h.put_str(kStr2, "rb");
        const u64 wf = h.call("_fdopen", {wfd, kStr});
        const u64 rf = h.call("_fdopen", {rfd, kStr2});
        ASSERT_NE(wf, 0u);
        ASSERT_NE(rf, 0u);
        h.put_str(kStr2 + 0x100, "p\nq\x1ar");
        EXPECT_GE(h.ret(h.call("fputs", {kStr2 + 0x100, wf})), 0);
        EXPECT_EQ(h.call("fflush", {wf}), 0u);
        EXPECT_EQ(h.call("fclose", {wf}), 0u);
        h.fill(kBuf, 64, 0);
        const u64 n = h.call("fread", {kBuf, 1, 64, rf});
        std::ifstream in(std::string(VITREO_ORACLE_PROBE_DIR) +
                         (x64 ? "/batch_process_probe64.expected" : "/batch_process_probe32.expected"));
        std::string line, read_row;
        while (std::getline(in, line)) if (line.rfind("  read=", 0) == 0) read_row = line.substr(7);
        if (!read_row.empty() && read_row.back() == '\r') read_row.pop_back();
        EXPECT_EQ(h.hex(kBuf, static_cast<usize>(n)), read_row);  // the last read= row
        EXPECT_EQ(h.call("fclose", {rf}), 0u);

        // ftell after two characters of "abcdef\r\n", then fseek drops the rest.
        const auto& after2 = rows.at("popen\tftell_after2")[0];
        h.env.set_variable("COMSPEC", "C:\\Windows\\System32\\cmd.exe");
        h.child_output = "abcdef\r\n";
        h.put_str(kStr, "child.exe emit");
        h.put_str(kStr2, "rb");
        const u64 f = h.call("_popen", {kStr, kStr2});
        ASSERT_NE(f, 0u);
        const i64 c1 = h.ret(h.call("fgetc", {f}));
        const i64 c2 = h.ret(h.call("fgetc", {f}));
        h.reset();
        const i64 t = h.ret(h.call("ftell", {f}));
        EXPECT_EQ("popen\tftell_after2\t" + std::to_string(c1) + "\t" + std::to_string(c2) + "\t" +
                      std::to_string(t) + "\t" + std::to_string(h.err()), after2);
        EXPECT_EQ(h.ret(h.call("fseek", {f, 0, 1})), 0);
        EXPECT_EQ(h.call("fgets", {kBuf, 64, f}), 0u);  // the buffered rest is gone
        (void)h.call("_pclose", {f});
    }
}

namespace {
Rows ioinfo_oracle(bool x64) {
    std::ifstream in(std::string(VITREO_ORACLE_PROBE_DIR) +
                     (x64 ? "/msvcrt_ioinfo_probe64.expected" : "/msvcrt_ioinfo_probe32.expected"));
    EXPECT_TRUE(in.good());
    Rows rows;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        std::vector<std::string> fields;
        usize start = 0;
        for (;;) {
            const auto tab = line.find('\t', start);
            fields.push_back(line.substr(start, tab - start));
            if (tab == std::string::npos) break;
            start = tab + 1;
        }
        rows.push_back(std::move(fields));
    }
    return rows;
}
/// The probe's "fd" row for @p label: [fd, label, fd, osfhandle, entry bytes].
std::vector<std::string> fd_row(const Rows& rows, const std::string& label) {
    for (const auto& r : rows) if (r.size() >= 5 && r[0] == "fd" && r[1] == label) return r;
    ADD_FAILURE() << label;
    return {"", "", "0", "0", ""};
}
}  // namespace

TEST(CrtWineStaples, PioinfoMirrorsTheDescriptorTable) {
    for (bool x64 : {false, true}) {
        SCOPED_TRACE(x64 ? "x64" : "x86");
        Harness h(x64);
        const Rows rows = ioinfo_oracle(x64);
        const usize size = CrtDataBlock::ioinfo_size(x64);
        EXPECT_EQ(static_cast<i64>(size), num(row_of(rows, "stride")[1]));
        EXPECT_EQ(h.hex(h.crt_data.badioinfo_addr(), size), row_of(rows, "badioinfo")[1]);
        ASSERT_EQ(h.crt_data.ioinfo_owner() != nullptr, true);
        // Array 0 only, at start-up (pioinfo_array rows 0..63).
        for (const auto& r : rows_of(rows, "pioinfo_array")) {
            const i64 index = num(r[1]);
            if (index >= 64) continue;
            EXPECT_EQ(h.ptr(h.crt_data.pioinfo_addr() + index * (x64 ? 8 : 4)) != 0, num(r[2]) != 0) << index;
        }
        const auto entry = [&](i32 fd) {
            const u64 array = h.ptr(h.crt_data.pioinfo_addr() + (fd >> 5) * (x64 ? 8 : 4));
            return array + static_cast<u64>(fd & 31) * size;
        };
        const usize slot = x64 ? 8 : 4;
        // Everything after osfhnd is Windows' bytes; osfhnd is the HANDLE.
        const auto check = [&](const std::string& label, i32 fd) {
            const auto r = fd_row(rows, label);
            const u64 at = entry(fd);
            EXPECT_EQ(h.hex(at + slot, size - slot), r[4].substr(slot * 2)) << label;
            const u64 handle = h.call("_get_osfhandle", {static_cast<u64>(fd)});
            EXPECT_EQ(h.ptr(at), x64 ? handle : (handle & 0xFFFFFFFFu)) << label;
        };
        h.put_str(kStr, "C:\\ioprobe.txt");
        i64 fd = h.ret(h.call("_open", {kStr, 0x0302, 0x180}));
        ASSERT_EQ(fd, 3);
        check("rdwr_text", 3);
        (void)h.call("_close", {3});
        // A closed slot: osfhnd -1, osfile 0, the template behind them.
        EXPECT_EQ(h.hex(entry(3), size), row_of(rows, "closed_fd_after")[1]);
        fd = h.ret(h.call("_open", {kStr, 0x8001, 0}));
        check("wronly_binary", 3);
        (void)h.call("_close", {3});
        fd = h.ret(h.call("_open", {kStr, 0x000A, 0}));
        check("append", 3);
        (void)h.call("_close", {3});
        fd = h.ret(h.call("_open", {kStr, 0x0080, 0}));
        check("noinherit", 3);
        (void)h.call("_close", {3});
        ASSERT_EQ(h.ret(h.call("_pipe", {kCell, 64, 0})), 0);
        check("pipe_read_text", 3);
        check("pipe_write_text", 4);
        (void)h.call("_close", {3});
        (void)h.call("_close", {4});
        ASSERT_EQ(h.ret(h.call("_pipe", {kCell, 64, 0x8080})), 0);
        check("pipe_read_bin_noinherit", 3);
        (void)h.call("_close", {3});
        (void)h.call("_close", {4});
        fd = h.ret(h.call("_open", {kStr, 0x8002, 0}));
        ASSERT_EQ(h.ret(h.call("_dup2", {static_cast<u64>(fd), 40})), 0);
        check("dup2_40", 40);  // a later array: pipech2 0, FNOINHERIT dropped
        (void)h.call("_close", {40});
        ASSERT_EQ(h.ret(h.call("_dup2", {static_cast<u64>(fd), 100})), 0);
        const std::string present = row_of(rows, "after_dup2_100")[1];
        for (usize a = 0; a < present.size(); ++a) {
            EXPECT_EQ(h.ptr(h.crt_data.pioinfo_addr() + a * slot) != 0, present[a] == '1') << a;
        }
        (void)h.call("_close", {100});
        (void)h.call("_close", {static_cast<u64>(fd)});
    }
}

TEST(CrtWineStaples, MbsdecMatchesMsvcrt) {
    for (bool x64 : {false, true}) {
        SCOPED_TRACE(x64 ? "x64" : "x86");
        Harness h(x64);
        const Rows rows = ioinfo_oracle(x64);
        h.put_str(kStr, "abc");
        const auto index = [&](u64 r) -> i64 { return r == 0 ? -99 : static_cast<i64>(r - kStr); };
        const std::pair<const char*, std::pair<u64, u64>> cases[] = {
            {"mbsdec_mid", {kStr, kStr + 2}}, {"mbsdec_end", {kStr, kStr + 3}},
            {"mbsdec_start", {kStr, kStr}}, {"mbsdec_before", {kStr + 2, kStr}},
            {"mbsdec_null_start", {0, kStr + 1}}};
        for (const auto& [key, args] : cases) {
            const auto r = row_of(rows, key);
            h.reset();
            EXPECT_EQ(index(h.call("_mbsdec", {args.first, args.second})), num(r[1])) << key;
            EXPECT_EQ(h.err(), num(r[2])) << key;
        }
        const auto r = row_of(rows, "mbsdec_null_cur");
        h.reset();
        EXPECT_EQ(h.call("_mbsdec", {kStr, 0}) != 0, num(r[1]) != 0);
        EXPECT_EQ(h.err(), num(r[2]));
    }
}

TEST(CrtWineStaples, GetsReadsStdinLinesAsMsvcrt) {
    for (bool x64 : {false, true}) {
        SCOPED_TRACE(x64 ? "x64" : "x86");
        Harness h(x64);
        const Rows rows = ioinfo_oracle(x64);
        Handle read_end = 0, write_end = 0;
        ASSERT_TRUE(h.files.create_anonymous_pipe(read_end, write_end, false));
        ASSERT_TRUE(h.console.set_std_handle(STD_INPUT_HANDLE, read_end));
        ASSERT_TRUE(h.files.write_handle_bytes(write_end, "line one\r\nline two"));
        ASSERT_TRUE(h.files.close_file(write_end));
        for (const auto& r : rows_of(rows, "gets")) {
            h.fill(kBuf, 64, 'x');
            h.reset();
            const u64 got = h.call("gets", {kBuf});
            const i64 kind = got == (x64 ? kBuf : static_cast<u32>(kBuf)) ? 1 : got == 0 ? 0 : -1;
            EXPECT_EQ(kind, num(r[2])) << r[1];
            EXPECT_EQ(h.hex(kBuf, 12), r[3]) << r[1];
            EXPECT_EQ(h.err(), num(r[4])) << r[1];
        }
        h.reset();
        EXPECT_EQ(h.call("gets", {0}), 0u);
        EXPECT_EQ(h.err(), 22);
    }
}
