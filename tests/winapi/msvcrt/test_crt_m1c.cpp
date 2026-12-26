/// @file test_crt_m1c.cpp
/// @brief CRT slice C against real-Windows msvcrt.dll AND ucrtbase.dll outputs,
///        both ABIs: the C-locale _l character functions, _free_locale,
///        __lconv_init, the ctime family and _strdate/_strtime, _utime /
///        _futime / _chsize_s, console input (_getch family), standard-stream
///        character I/O and perror, the error-string family, _ltoa_s and
///        friends, the case-insensitive _mbs compares, _tempnam, the spawn /
///        exec family and __unDNameEx. Expected values: oracle/crt_m1c_probe.c
///        run on winoracle (crt_m1c_oracle.inc is generated from its output).
///
/// Not compared, and why:
///  * __unDNameEx rows for decorated names: Vitreo has no complete MSVC
///    undecorator and fails those (UNIMPLEMENTED), counted below;
///  * msvcrt.dll _utime rows whose value's DST state differs from today's
///    when today is in DST: the probe ran in standard time, and msvcrt.dll
///    folds the CURRENT local offset into the stored time;
///  * _spawnv _P_NOWAITO's handle value (any process handle);
///  * the exit codes of spawned children come from a stand-in for
///    kernel32!CreateProcessW that "runs" `cmd /c exit N` and the probe's own
///    `c` child (exit 7): what is checked is the CRT's argument handling,
///    command line, environment block, search and result plumbing.

#include <gtest/gtest.h>
#include <vitreo/common.hpp>
#include "capsule/vfs/host_filesystem.hpp"
#include "capsule/vfs/vfs.hpp"
#include "core/cpu/state/cpu_state.hpp"
#include "core/memory/guest_memory.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/kernel32/console/console.hpp"
#include "winapi/kernel32/environment/environment.hpp"
#include "winapi/system/ntdll/io/file.hpp"
#include "winapi/system/ntdll/object/handle.hpp"
#include "winapi/kernel32/process/process.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "winapi/msvcrt/crt_ordinals.hpp"
#include "winapi/msvcrt/io/crt_stdio.hpp"
#include "winapi/msvcrt/memory/crt_memory.hpp"
#include "winapi/msvcrt/runtime/crt_data.hpp"
#include "winapi/msvcrt/runtime/crt_init.hpp"
#include "winapi/msvcrt/runtime/crt_spawn.hpp"
#include "winapi/msvcrt/system/crt_environment.hpp"
#include "winapi/msvcrt/system/crt_time.hpp"
#include "winapi/msvcrt/text/crt_ctype_l.hpp"
#include "winapi/msvcrt/text/crt_locale.hpp"
#include "winapi/msvcrt/text/crt_string.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <string>
#include <unistd.h>
#include <vector>

using namespace vitreo;
using namespace vitreo::winapi;

namespace {
#include "crt_m1c_oracle.inc"

constexpr GuestAddr kBase = 0x10000;
constexpr GuestAddr kStack = 0x1F000;
constexpr GuestAddr kBuf = 0x20000;    // output buffers
constexpr GuestAddr kStr = 0x21000;    // string inputs
constexpr GuestAddr kStr2 = 0x21800;
constexpr GuestAddr kArr = 0x22000;    // argv / envp arrays
constexpr GuestAddr kArrStr = 0x22400;
constexpr GuestAddr kCell = 0x23000;   // status / time cells
constexpr GuestAddr kHandler = 0x1234;
constexpr GuestAddr kAlloc = 0x4444;
constexpr GuestAddr kK32 = 0x7000;     // stand-in kernel32 exports: +0 CreateProcessW,
                                       // +1 WaitForSingleObject, +2 GetExitCodeProcess, +3 CloseHandle
constexpr u32 kUntouched = 0x1234;

/// A process-wide TZ for one block (CrtTimeManager uses the host zone).
struct ScopedTz {
    std::optional<std::string> saved;
    explicit ScopedTz(const char* tz) {
        if (const char* v = std::getenv("TZ")) saved = v;
        ::setenv("TZ", tz, 1);
        ::tzset();
    }
    ~ScopedTz() {
        if (saved) ::setenv("TZ", saved->c_str(), 1); else ::unsetenv("TZ");
        ::tzset();
    }
};

struct Harness {
    std::filesystem::path dir;
    GuestMemory memory;
    capsule::Vfs vfs;
    HandleTable handles;
    FileManager files{vfs, handles, memory};
    ConsoleManager console{handles, true};
    ConsoleManager detached{handles, false};
    CrtMemoryManager crt{memory, 0x20000000, 0x100000};
    CrtDataBlock crt_data;
    CrtStringManager strings;
    ThreadManager threads{handles};
    ProcessManager process;
    CrtLocaleManager locale{memory, crt};
    CrtTimeManager time{memory, crt, locale};
    EnvironmentManager env{"test.exe", memory};
    CrtEnvironmentManager crt_env{env, memory, crt};
    CrtStdioManager stdio;
    DllExports exports;
    cpu::CpuState cpu;
    Marshaler m{memory};
    bool x64;
    u32 dll = 1;
    unsigned iph_calls = 0;
    std::optional<u32> terminated;
    // Stand-in kernel32 state.
    struct Launch { std::u16string app, cmd, env; bool has_env; u32 flags; };
    std::vector<Launch> launches;
    std::map<u64, u32> exit_codes;  // process handle -> exit code
    std::vector<std::pair<std::string, std::string>> parent_env;

    explicit Harness(bool is64) : x64(is64) {
        char tmpl[] = "/tmp/vitreo_m1c_XXXXXX";
        const char* made = ::mkdtemp(tmpl);
        dir = made ? made : "/tmp/vitreo_m1c_fallback";
        std::filesystem::create_directories(dir / "vprobe" / "m1c_tmp");
        std::filesystem::create_directories(dir / "Windows" / "System32");
        std::ofstream(dir / "Windows" / "System32" / "cmd.exe") << "MZ";
        std::ofstream(dir / "vprobe" / "crt_m1c_32.exe") << "MZ";
        std::ofstream(dir / "vprobe" / "crt_m1c_64.exe") << "MZ";
        EXPECT_TRUE(vfs.mount_drive('C', std::make_unique<capsule::HostFileSystem>(dir)).is_ok());
        EXPECT_TRUE(memory.map_region(kBase, 0x20000, MemoryProtection::ReadWrite).is_ok());
        EXPECT_TRUE(crt_data.initialize(memory));
        handles.set_close_callback([this](Handle h, HandleType type, void* object) {
            return files.on_handle_close(h, type, object);
        });
        files.set_console_manager(console);
        stdio.set_file_manager(&files);
        stdio.set_console_manager(&console);
        console.set_input_ready_callback([] { return false; });
        detached.set_input_ready_callback([] { return false; });
        const auto add = [this](DllExports part) {
            for (auto& e : part.entries) exports.entries.push_back(std::move(e));
        };
        add(create_crt_string_thunks(strings, crt, vfs));
        add(create_crt_process_thunks(process, crt_data, threads, crt));
        add(create_crt_ctype_l_thunks(crt));
        add(create_crt_time_thunks(time));
        add(create_crt_memory_thunks(crt));
        add(create_crt_environment_thunks(crt_env, vfs));
        add(create_crt_stdio_thunks(stdio, vfs, crt, crt_data));
        add(create_crt_spawn_thunks(crt, crt_env, vfs, CrtSpawnServices{
            [](const char* name) -> GuestAddr {
                const std::string n = name;
                return n == "CreateProcessW" ? kK32 : n == "WaitForSingleObject" ? kK32 + 1
                     : n == "GetExitCodeProcess" ? kK32 + 2 : n == "CloseHandle" ? kK32 + 3 : 0;
            },
            [this] { return parent_env; }}));
        if (x64) cpu.init_long_mode(); else cpu.init_protected_mode();
        cpu.set_sp(kStack);
        m.attach_cpu(cpu);
        crt.exchange_invalid_parameter_handler(kHandler);
        crt.set_guest_caller([this](GuestAddr fn, const u64* args, usize count) -> u64 {
            return guest_call(fn, args, count);
        });
        crt.set_process_terminator([this](u32 status) { terminated = status; });
    }
    ~Harness() {
        // The handle table outlives the file manager (member order): drop the
        // callback into it before the table's destructor closes what is left.
        handles.set_close_callback({});
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }

    std::u16string read16(GuestAddr at, bool block = false) {
        std::u16string s;
        for (u64 i = 0;; ++i) {
            const u16 u = memory.read_u16(at + 2 * i).value_or(0);
            if (u == 0) {
                if (!block || (i > 0 && memory.read_u16(at + 2 * (i - 1)).value_or(0) == 0) ||
                    i == 0) break;
            }
            s.push_back(u);
            if (s.size() > 0x8000) break;
        }
        return s;
    }

    u64 guest_call(GuestAddr fn, const u64* args, usize count) {
        if (fn == kHandler) { EXPECT_EQ(count, 5u); ++iph_calls; return 0; }
        if (fn == kAlloc) return crt.crt_malloc(static_cast<usize>(args[0]));
        if (fn == kK32) {  // CreateProcessW
            Launch l;
            l.app = read16(static_cast<GuestAddr>(args[0]));
            l.cmd = read16(static_cast<GuestAddr>(args[1]));
            l.has_env = args[6] != 0;
            l.flags = static_cast<u32>(args[5]);
            if (l.has_env) {
                // Double-NUL-terminated block.
                for (u64 i = 0;; ++i) {
                    const u16 u = memory.read_u16(args[6] + 2 * i).value_or(0);
                    l.env.push_back(u);
                    if (u == 0 && i > 0 && l.env[l.env.size() - 2] == 0) break;
                    if (i > 0x8000) break;
                }
            }
            const u64 pi = args[9];
            const u64 h = 0x1000 + 8 * launches.size();
            std::string cmd(l.cmd.begin(), l.cmd.end());
            u32 code = 0;
            const usize at = cmd.find("exit ");
            if (at != std::string::npos) code = static_cast<u32>(std::atoi(cmd.c_str() + at + 5));
            else if (cmd.find("crt_m1c_") != std::string::npos) code = 7;
            exit_codes[h] = code;
            launches.push_back(l);
            if (x64) { (void)memory.write_u64(pi, h); (void)memory.write_u64(pi + 8, h + 4); }
            else { (void)memory.write_u32(pi, static_cast<u32>(h)); (void)memory.write_u32(pi + 4, static_cast<u32>(h + 4)); }
            return 1;
        }
        if (fn == kK32 + 1) return 0;  // WAIT_OBJECT_0
        if (fn == kK32 + 2) {          // GetExitCodeProcess
            auto it = exit_codes.find(args[0]);
            if (it == exit_codes.end()) return 0;
            (void)memory.write_u32(static_cast<GuestAddr>(args[1]), it->second);
            return 1;
        }
        if (fn == kK32 + 3) return 1;  // CloseHandle
        ADD_FAILURE() << "unexpected guest call " << std::hex << fn;
        return 0;
    }

    void reset() {
        iph_calls = 0;
        terminated.reset();
        crt.set_errno(kUntouched);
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
            CrtDllFlavorScope scope(dll == 0 ? CrtDllFlavor::Msvcrt : CrtDllFlavor::Ucrt);
            found->handler(m);
        }
        return x64 ? cpu.gpr.rax : static_cast<u32>(cpu.gpr.rax);
    }
    /// The result as the probe recorded it (u32 for int returns on x64).
    u64 ret_int(u64 v) const { return static_cast<u32>(v); }
    u64 ret_ptr(u64 v) const { return x64 ? v : static_cast<u32>(v); }

    void fill(GuestAddr at, usize n, u8 v) {
        for (usize i = 0; i < n; ++i) (void)memory.write_u8(at + i, v);
    }
    std::string bytes(GuestAddr at, usize n) {
        std::string s(n, '\0');
        for (usize i = 0; i < n; ++i) s[i] = static_cast<char>(memory.read_u8(at + i).value_or(0));
        return s;
    }
    std::string cstr_bytes(GuestAddr at, bool wide) {
        std::string s;
        for (u64 i = 0;; ++i) {
            if (wide) {
                const u16 u = memory.read_u16(at + 2 * i).value_or(0);
                s.push_back(static_cast<char>(u & 0xFF));
                s.push_back(static_cast<char>(u >> 8));
                if (u == 0) break;
            } else {
                const u8 b = memory.read_u8(at + i).value_or(0);
                s.push_back(static_cast<char>(b));
                if (b == 0) break;
            }
            if (s.size() > 4096) break;
        }
        return s;
    }
    void put(GuestAddr at, const void* data, usize n) {
        (void)memory.write_bytes(at, static_cast<const u8*>(data), n);
    }
    void put_str(GuestAddr at, const std::string& s) { put(at, s.c_str(), s.size() + 1); }
    void put_wstr(GuestAddr at, const std::string& ascii) {
        for (usize i = 0; i <= ascii.size(); ++i)
            (void)memory.write_u16(at + 2 * i, i < ascii.size() ? static_cast<u8>(ascii[i]) : 0);
    }
    void put_ptr(GuestAddr at, u64 v) {
        if (x64) (void)memory.write_u64(at, v); else (void)memory.write_u32(at, static_cast<u32>(v));
    }
    std::string host(const char* rel) const { return (dir / rel).string(); }
};

std::string where(bool x64, u32 dll, const char* what, u32 c) {
    return std::string(x64 ? "x64 " : "x86 ") + (dll ? "ucrtbase " : "msvcrt ") + what +
           " case " + std::to_string(c);
}
std::string ostr(const M1cRow& r) { return r.out ? std::string(r.out, r.out_len) : std::string(); }
std::string sstr(const M1cRow& r) { return r.s0 ? std::string(r.s0, r.s0_len) : std::string(); }
bool is(const M1cRow& r, const char* name) { return std::strcmp(kM1cNames[r.fn], name) == 0; }
const M1cRow* rows(bool x64, usize& n) {
    n = x64 ? sizeof(kM1cRows64) / sizeof(kM1cRows64[0]) : sizeof(kM1cRows32) / sizeof(kM1cRows32[0]);
    return x64 ? kM1cRows64 : kM1cRows32;
}
template <class F> void for_rows(bool x64, std::initializer_list<const char*> names, F&& f) {
    usize n = 0;
    const M1cRow* table = rows(x64, n);
    for (usize i = 0; i < n; ++i) {
        for (const char* name : names) {
            if (is(table[i], name)) { f(table[i]); break; }
        }
    }
}
std::string mask_digits(std::string s, usize unit) {
    for (usize i = 0; i < s.size(); i += unit)
        if (s[i] >= '0' && s[i] <= '9' && (unit == 1 || s[i + 1] == 0)) s[i] = '9';
    return s;
}

}  // namespace

// ---- export surface ----------------------------------------------------------------

TEST(CrtM1cTest, ExportSurfaceMatchesWindowsBothAbis) {
    for (bool x64 : {false, true}) {
        Harness h(x64);
        for (u32 dll : {0u, 1u}) {
            DllExports table = h.exports;
            if (dll == 0) apply_msvcrt_windows_ordinals(table, x64);
            else apply_ucrtbase_windows_ordinals(table, x64);
            for (const M1cExport& e : kM1cExports) {
                if (e.bits != (x64 ? 64u : 32u) || e.dll != dll) continue;
                const bool present = std::any_of(table.entries.begin(), table.entries.end(),
                    [&e](const ExportEntry& x) { return x.name == e.name; });
                EXPECT_EQ(present, e.exported) << where(x64, dll, e.name, 0);
            }
        }
    }
}

// ---- locale / ctype ----------------------------------------------------------------

TEST(CrtM1cTest, CLocaleCharacterFunctionsMatchWindowsBothAbis) {
    for (bool x64 : {false, true}) {
        Harness h(x64);
        const u64 loc = h.call("_create_locale", {0, (h.put_str(kStr, "C"), kStr)});
        ASSERT_NE(loc, 0u);
        for_rows(x64, {"_isctype_l", "_isleadbyte_l", "_toupper_l", "_tolower_l", "_towupper_l",
                       "_towlower_l", "isleadbyte", "_toupper", "_tolower"}, [&](const M1cRow& r) {
            SCOPED_TRACE(where(x64, r.dll, kM1cNames[r.fn], r.c) + " from " +
                         std::to_string(static_cast<i64>(r.a0)));
            h.dll = r.dll;
            const int kind = is(r, "_isctype_l") ? 3
                : (is(r, "isleadbyte") || is(r, "_toupper") || is(r, "_tolower")) ? 1 : 2;
            const u64 l = r.a2 ? loc : 0;
            std::string got;
            for (u32 i = 0; i < r.c; ++i) {
                const u64 c = static_cast<u64>(static_cast<i64>(r.a0) + i);
                const u64 v = kind == 1 ? h.call(kM1cNames[r.fn], {c})
                            : kind == 2 ? h.call(kM1cNames[r.fn], {c, l})
                                        : h.call(kM1cNames[r.fn], {c, r.a1, l});
                // The probe stores each value high byte first.
                got.push_back(static_cast<char>((v >> 8) & 0xFF));
                got.push_back(static_cast<char>(v & 0xFF));
            }
            EXPECT_EQ(got, ostr(r));
        });
        for_rows(x64, {"__lconv_init", "_free_locale"}, [&](const M1cRow& r) {
            SCOPED_TRACE(where(x64, r.dll, kM1cNames[r.fn], r.c));
            h.dll = r.dll;
            h.reset();
            const u64 v = is(r, "__lconv_init") ? h.call("__lconv_init", {})
                                                : h.call("_free_locale", {r.a0 ? loc : 0});
            if (is(r, "__lconv_init")) EXPECT_EQ(h.ret_int(v), r.ret);
            EXPECT_EQ(h.crt.get_errno(), r.err);
            EXPECT_EQ(h.iph_calls, r.iph);
        });
    }
}

// ---- mbs compares, _mbslen ------------------------------------------------------------

TEST(CrtM1cTest, MultibyteCompareMatchesWindowsBothAbis) {
    for (bool x64 : {false, true}) {
        Harness h(x64);
        for_rows(x64, {"_mbsicmp", "_mbsnicmp", "_mbsnbicmp", "_mbslen"}, [&](const M1cRow& r) {
            SCOPED_TRACE(where(x64, r.dll, kM1cNames[r.fn], r.c));
            h.dll = r.dll;
            const std::string s = sstr(r);
            GuestAddr a = kStr, b = kStr2;
            if (r.s0) {
                const usize split = s.find('\0');
                h.put_str(kStr, s.substr(0, split));
                if (split + 1 < s.size()) h.put_str(kStr2, s.substr(split + 1, s.find('\0', split + 1) - split - 1));
            } else {
                h.put_str(kStr2, "a");
                if (r.a1 == 1) a = 0;
                if (r.a1 == 2) { a = kStr2; b = 0; }
            }
            h.reset();
            u64 v = 0;
            if (is(r, "_mbsicmp")) v = h.ret_int(h.call("_mbsicmp", {a, b}));
            else if (is(r, "_mbslen")) v = h.ret_ptr(h.call("_mbslen", {a}));
            else v = h.ret_int(h.call(kM1cNames[r.fn], {a, b, r.a0}));
            EXPECT_EQ(v, r.ret);
            EXPECT_EQ(h.crt.get_errno(), r.err);
            EXPECT_EQ(h.iph_calls, r.iph);
        });
    }
}

// ---- _ltoa_s family, _ltow ---------------------------------------------------------------

TEST(CrtM1cTest, LongToStringMatchesWindowsBothAbis) {
    // The probe's case table (crt_m1c_probe.c run_strings): only null_buf is
    // not in the row itself.
    static const bool kNullBuf[18] = {false, false, false, false, false, false, false, false, false,
                                      false, false, false, false, false, false, true, false, false};
    for (bool x64 : {false, true}) {
        Harness h(x64);
        for_rows(x64, {"_ltoa_s", "_ultoa_s", "_ltow_s", "_ultow_s", "_ltow"}, [&](const M1cRow& r) {
            SCOPED_TRACE(where(x64, r.dll, kM1cNames[r.fn], r.c));
            h.dll = r.dll;
            h.fill(kBuf, 300, 0x5e);
            h.reset();
            if (is(r, "_ltow")) {
                const u64 v = h.call("_ltow", {r.a0, kBuf, r.a2});
                EXPECT_EQ(h.ret_ptr(v) == kBuf ? 1u : 0u, r.ret);
            } else {
                const bool null_buf = r.c < 18 && kNullBuf[r.c];
                const u64 v = h.call(kM1cNames[r.fn], {r.a0, null_buf ? 0 : kBuf, r.a1, r.a2});
                EXPECT_EQ(h.ret_int(v), r.ret);
            }
            EXPECT_EQ(h.bytes(kBuf, r.out_len), ostr(r));
            EXPECT_EQ(h.crt.get_errno(), r.err);
            EXPECT_EQ(h.iph_calls, r.iph);
        });
    }
}

// ---- error strings -----------------------------------------------------------------------------

TEST(CrtM1cTest, ErrorStringsMatchWindowsBothAbis) {
    for (bool x64 : {false, true}) {
        Harness h(x64);
        for_rows(x64, {"_strerror", "__wcserror", "_wcserror", "_wcserror_s", "__wcserror_s"},
                 [&](const M1cRow& r) {
            SCOPED_TRACE(where(x64, r.dll, kM1cNames[r.fn], r.c));
            h.dll = r.dll;
            h.reset();
            const auto errnum = static_cast<u32>(r.a0);
            if (is(r, "_wcserror")) {
                const u64 v = h.ret_ptr(h.call("_wcserror", {r.a0}));
                ASSERT_NE(v, 0u);
                EXPECT_EQ(h.cstr_bytes(static_cast<GuestAddr>(v), true), ostr(r));
            } else if (is(r, "_strerror") || is(r, "__wcserror")) {
                const bool wide = is(r, "__wcserror");
                h.crt.set_errno(errnum);
                GuestAddr prefix = 0;
                if (r.s0) {
                    const std::string p = sstr(r).substr(0, r.s0_len - 1);
                    if (wide) h.put_wstr(kStr, p); else h.put_str(kStr, p);
                    prefix = kStr;
                }
                const u64 v = h.ret_ptr(h.call(kM1cNames[r.fn], {prefix}));
                ASSERT_NE(v, 0u);
                EXPECT_EQ(h.cstr_bytes(static_cast<GuestAddr>(v), wide), ostr(r));
            } else if (is(r, "_wcserror_s")) {
                h.fill(kBuf, 300, 0x5e);
                const u64 v = h.call("_wcserror_s", {r.a2 ? 0 : kBuf, r.a1, r.a0});
                EXPECT_EQ(h.ret_int(v), r.ret);
                EXPECT_EQ(h.bytes(kBuf, r.out_len), ostr(r));
            } else {
                h.fill(kBuf, 300, 0x5e);
                h.crt.set_errno(errnum);
                GuestAddr prefix = 0;
                if (r.s0) { h.put_wstr(kStr, "ab"); prefix = kStr; }
                const u64 v = h.call("__wcserror_s", {r.a2 ? 0 : kBuf, r.a1, prefix});
                EXPECT_EQ(h.ret_int(v), r.ret);
                EXPECT_EQ(h.bytes(kBuf, r.out_len), ostr(r));
            }
            EXPECT_EQ(h.crt.get_errno(), r.err);
            EXPECT_EQ(h.iph_calls, r.iph);
        });
    }
}

// ---- time ---------------------------------------------------------------------------------------

TEST(CrtM1cTest, CtimeFamilyAndDateStringsMatchWindowsBothAbis) {
    ScopedTz tz("PST8PDT");
    for (bool x64 : {false, true}) {
        Harness h(x64);
        for_rows(x64, {"_ctime32", "_wctime32", "_ctime64", "_wctime64", "ctime", "_wctime"},
                 [&](const M1cRow& r) {
            SCOPED_TRACE(where(x64, r.dll, kM1cNames[r.fn], r.c));
            h.dll = r.dll;
            const bool wide = kM1cNames[r.fn][1] == 'w';
            (void)h.memory.write_u64(kCell, r.a0);
            h.reset();
            const u64 v = h.ret_ptr(h.call(kM1cNames[r.fn], {r.a1 ? 0 : kCell}));
            EXPECT_EQ(v != 0 ? 1u : 0u, r.ret);
            if (v != 0) EXPECT_EQ(h.cstr_bytes(static_cast<GuestAddr>(v), wide), ostr(r));
            EXPECT_EQ(h.crt.get_errno(), r.err);
            EXPECT_EQ(h.iph_calls, r.iph);
        });
        for_rows(x64, {"_ctime32_s", "_ctime64_s", "_wctime32_s", "_wctime64_s"}, [&](const M1cRow& r) {
            SCOPED_TRACE(where(x64, r.dll, kM1cNames[r.fn], r.c));
            h.dll = r.dll;
            const bool is64 = std::strstr(kM1cNames[r.fn], "64") != nullptr;
            const i64 t = (r.a0 & 4) ? -1 : 1700000000;
            if (is64) (void)h.memory.write_u64(kCell, static_cast<u64>(t));
            else (void)h.memory.write_u32(kCell, static_cast<u32>(t));
            h.fill(kBuf, 64, 0x5e);
            h.reset();
            const u64 v = h.call(kM1cNames[r.fn], {(r.a0 & 1) ? 0 : kBuf, r.a1, (r.a0 & 2) ? 0 : kCell});
            EXPECT_EQ(h.ret_int(v), r.ret);
            EXPECT_EQ(h.bytes(kBuf, r.out_len), ostr(r));
            EXPECT_EQ(h.crt.get_errno(), r.err);
            EXPECT_EQ(h.iph_calls, r.iph);
        });
        for_rows(x64, {"_strdate", "_strtime", "_wstrdate", "_wstrtime", "_strdate_s", "_strtime_s",
                       "_wstrdate_s", "_wstrtime_s"}, [&](const M1cRow& r) {
            SCOPED_TRACE(where(x64, r.dll, kM1cNames[r.fn], r.c));
            h.dll = r.dll;
            const usize unit = kM1cNames[r.fn][1] == 'w' ? 2 : 1;
            const bool secure = std::strstr(kM1cNames[r.fn], "_s") != nullptr &&
                                kM1cNames[r.fn][std::strlen(kM1cNames[r.fn]) - 1] == 's' &&
                                kM1cNames[r.fn][std::strlen(kM1cNames[r.fn]) - 2] == '_';
            h.fill(kBuf, 64, 0x5e);
            h.reset();
            if (secure) {
                EXPECT_EQ(h.ret_int(h.call(kM1cNames[r.fn], {r.a0 ? 0 : kBuf, r.a1})), r.ret);
            } else {
                const u64 v = h.ret_ptr(h.call(kM1cNames[r.fn], {r.a0 ? kBuf : 0}));
                EXPECT_EQ(r.a0 ? (v == kBuf ? 1u : 0u) : v, r.ret);
            }
            if (r.out) EXPECT_EQ(mask_digits(h.bytes(kBuf, r.out_len), unit), ostr(r));
            EXPECT_EQ(h.crt.get_errno(), r.err);
            EXPECT_EQ(h.iph_calls, r.iph);
        });
    }
}

// ---- _utime / _futime / _chsize_s -----------------------------------------------------------------

namespace {
i64 file_unix(Harness& h, const char* path, bool access) {
    auto st = h.vfs.stat(path);
    if (st.is_err()) return -1;
    const u64 ft = access ? st.value().last_access_time : st.value().last_write_time;
    return static_cast<i64>(ft / 10000000ULL) - 11644473600LL;
}
void make_file(Harness& h, const char* rel, const char* text, bool read_only) {
    const std::string p = h.host(rel);
    std::filesystem::permissions(p, std::filesystem::perms::owner_all,
                                 std::filesystem::perm_options::add, *new std::error_code);
    { std::ofstream(p, std::ios::trunc) << text; }
    if (read_only) {
        const std::string win = std::string("C:\\") + rel;
        std::string w = win;
        std::replace(w.begin(), w.end(), '/', '\\');
        (void)h.vfs.set_attributes(w, 0x1);
    }
}
}  // namespace

TEST(CrtM1cTest, UtimeFutimeChsizeMatchWindowsBothAbis) {
    ScopedTz tz("MST7MDT");  // winoracle's zone (Mountain)
    const std::time_t now = std::time(nullptr);
    std::tm now_tm{};
    localtime_r(&now, &now_tm);
    const bool probe_season = now_tm.tm_isdst == 0;  // the probe ran in standard time
    unsigned skipped = 0;
    for (bool x64 : {false, true}) {
        Harness h(x64);
        const auto check_times = [&](const M1cRow& r, const char* path) {
            const std::string o = ostr(r);
            i64 want_a = 0, want_m = 0;
            std::memcpy(&want_a, o.data(), 8);
            std::memcpy(&want_m, o.data() + 8, 8);
            const bool want_now = o[16] != 0;
            const i64 got_a = file_unix(h, path, true), got_m = file_unix(h, path, false);
            if (want_now) {
                EXPECT_LE(std::llabs(got_m - static_cast<i64>(std::time(nullptr))), 120);
                return;
            }
            if (r.dll == 0 && !probe_season) { ++skipped; return; }
            EXPECT_EQ(got_a, want_a);
            EXPECT_EQ(got_m, want_m);
        };
        const auto reset_files = [&](bool known_time) {
            make_file(h, "vprobe/m1c_tmp/u.txt", "utime", false);
            make_file(h, "vprobe/m1c_tmp/ro.txt", "ro", true);
            if (!known_time) return;  // the probe's _futime pass starts from "now"
            auto opened = h.vfs.open("C:\\vprobe\\m1c_tmp\\u.txt", capsule::AccessMode::Write,
                                     capsule::ShareMode::ReadWrite, capsule::CreationDisposition::OpenExisting);
            ASSERT_TRUE(opened.is_ok());
            (void)h.vfs.set_file_times(opened.value(), 946684800, 946684800);
            (void)h.vfs.close(opened.value());
        };
        for_rows(x64, {"_utime32", "_utime64", "_wutime32", "_wutime64", "_utime", "_wutime", "utime"},
                 [&](const M1cRow& r) {
            SCOPED_TRACE(where(x64, r.dll, kM1cNames[r.fn], r.c));
            h.dll = r.dll;
            reset_files(true);
            const u32 pc = static_cast<u32>(r.a0), tc = static_cast<u32>(r.a1);
            const bool wide = kM1cNames[r.fn][1] == 'w';
            const char* name = kM1cNames[r.fn];
            const bool is64 = std::strstr(name, "64") != nullptr ||
                              (std::strstr(name, "32") == nullptr && x64);
            h.fill(kCell, 16, 0);
            if (tc == 6) {
                (void)h.memory.write_u32(kCell, 1000000000);
                (void)h.memory.write_u32(kCell + 8, 1100000000);
            } else if (is64) {
                const i64 t[6][2] = {{0, 0}, {1000000000, 1100000000}, {-1, 1100000000},
                                     {1000000000, -1}, {0, 0}, {0x80000000LL, 4102444800LL}};
                (void)h.memory.write_u64(kCell, static_cast<u64>(t[tc][0]));
                (void)h.memory.write_u64(kCell + 8, static_cast<u64>(t[tc][1]));
            } else {
                const i32 t[5][2] = {{0, 0}, {1000000000, 1100000000}, {-1, 1100000000},
                                     {1000000000, -1}, {0, 0}};
                (void)h.memory.write_u32(kCell, static_cast<u32>(t[tc][0]));
                (void)h.memory.write_u32(kCell + 4, static_cast<u32>(t[tc][1]));
            }
            GuestAddr path = 0;
            if (r.s0) {
                const std::string p = sstr(r).substr(0, r.s0_len - 1);
                if (wide) h.put_wstr(kStr, p); else h.put_str(kStr, p);
                path = kStr;
            }
            h.reset();
            EXPECT_EQ(h.ret_int(h.call(name, {path, tc == 0 ? 0 : kCell})), r.ret);
            EXPECT_EQ(h.crt.get_errno(), r.err);
            EXPECT_EQ(h.iph_calls, r.iph);
            check_times(r, pc == 3 ? "C:\\vprobe\\m1c_tmp\\ro.txt" : "C:\\vprobe\\m1c_tmp\\u.txt");
        });
        for_rows(x64, {"_futime32", "_futime64", "_futime"}, [&](const M1cRow& r) {
            SCOPED_TRACE(where(x64, r.dll, kM1cNames[r.fn], r.c));
            h.dll = r.dll;
            reset_files(false);
            const u32 pc = static_cast<u32>(r.a0), tc = static_cast<u32>(r.a1);
            const char* name = kM1cNames[r.fn];
            h.fill(kCell, 16, 0);
            if (std::strcmp(name, "_futime64") == 0) {
                (void)h.memory.write_u64(kCell, 1000000000);
                (void)h.memory.write_u64(kCell + 8, 1100000000);
            } else if (std::strcmp(name, "_futime32") == 0) {
                (void)h.memory.write_u32(kCell, 1000000000);
                (void)h.memory.write_u32(kCell + 4, 1100000000);
            } else {
                (void)h.memory.write_u32(kCell, 1000000000);
                (void)h.memory.write_u32(kCell + 8, 1100000000);
            }
            h.put_str(kStr, "C:\\vprobe\\m1c_tmp\\u.txt");
            u64 fd = pc == 2 ? 0xFFFFFFFFu : 999;
            if (pc < 2) fd = h.ret_int(h.call("_open", {kStr, pc == 0 ? 2u : 0u, 0}));
            h.reset();
            EXPECT_EQ(h.ret_int(h.call(name, {fd, tc == 0 ? 0 : kCell})), r.ret);
            EXPECT_EQ(h.crt.get_errno(), r.err);
            EXPECT_EQ(h.iph_calls, r.iph);
            if (pc < 2) (void)h.call("_close", {fd});
            check_times(r, "C:\\vprobe\\m1c_tmp\\u.txt");
        });
        for_rows(x64, {"_chsize_s"}, [&](const M1cRow& r) {
            SCOPED_TRACE(where(x64, r.dll, "_chsize_s", r.c));
            h.dll = r.dll;
            make_file(h, "vprobe/m1c_tmp/cs.txt", "abcdef", false);
            h.put_str(kStr, "C:\\vprobe\\m1c_tmp\\cs.txt");
            const u32 fdc = static_cast<u32>(r.a0);
            u64 fd = fdc == 2 ? 0xFFFFFFFFu : 999;
            if (fdc < 2) fd = h.ret_int(h.call("_open", {kStr, fdc == 0 ? 0x8002u : 0x8000u, 0}));
            h.reset();
            u64 v = x64 ? h.call("_chsize_s", {fd, r.a1})
                        : h.call("_chsize_s", {fd, r.a1 & 0xFFFFFFFFu, r.a1 >> 32});
            EXPECT_EQ(h.ret_int(v), r.ret);
            EXPECT_EQ(h.crt.get_errno(), r.err);
            EXPECT_EQ(h.iph_calls, r.iph);
            if (fdc < 2) (void)h.call("_close", {fd});
            std::ifstream in(h.host("vprobe/m1c_tmp/cs.txt"), std::ios::binary);
            const std::string content((std::istreambuf_iterator<char>(in)), {});
            EXPECT_EQ(content, ostr(r));
        });
    }
    if (skipped) std::printf("[ m1c ] %u msvcrt _utime time fields skipped (DST season)\n", skipped);
}

// ---- _tempnam ------------------------------------------------------------------------------------

TEST(CrtM1cTest, TempnamMatchesWindowsBothAbis) {
    for (bool x64 : {false, true}) {
        for (u32 dll : {0u, 1u}) {
            Harness h(x64);  // each DLL has its own counter
            h.dll = dll;
            for_rows(x64, {"_tempnam", "_wtempnam"}, [&](const M1cRow& r) {
                if (r.dll != dll) return;
                SCOPED_TRACE(where(x64, r.dll, kM1cNames[r.fn], r.c));
                const bool wide = is(r, "_wtempnam");
                static const char* const tmps[] = {nullptr, "C:\\vprobe\\m1c_tmp", "C:\\m1c_missing",
                                                   "C:\\vprobe\\m1c_tmp\\"};
                static const char* const dirs[] = {nullptr, "C:\\vprobe\\m1c_tmp", "C:\\m1c_missing",
                                                   "C:\\vprobe"};
                if (tmps[r.a0]) h.env.set_variable("TMP", tmps[r.a0]);
                else h.env.delete_variable("TMP");
                GuestAddr d = 0, p = 0;
                if (dirs[r.a1]) { if (wide) h.put_wstr(kStr, dirs[r.a1]); else h.put_str(kStr, dirs[r.a1]); d = kStr; }
                if (r.s0) {
                    const std::string px = sstr(r).substr(0, r.s0_len - 1);
                    if (wide) h.put_wstr(kStr2, px); else h.put_str(kStr2, px);
                    p = kStr2;
                }
                h.reset();
                const u64 v = h.ret_ptr(h.call(kM1cNames[r.fn], {d, p}));
                EXPECT_EQ(v != 0 ? 1u : 0u, r.ret);
                if (v) EXPECT_EQ(h.cstr_bytes(static_cast<GuestAddr>(v), wide), ostr(r));
                EXPECT_EQ(h.crt.get_errno(), r.err);
                EXPECT_EQ(h.iph_calls, r.iph);
            });
        }
    }
}

// ---- __unDNameEx / _abnormal_termination ------------------------------------------------------------

TEST(CrtM1cTest, UndnameExAndAbnormalTerminationMatchWindowsBothAbis) {
    unsigned skipped = 0;
    for (bool x64 : {false, true}) {
        Harness h(x64);
        for_rows(x64, {"__unDNameEx", "_abnormal_termination"}, [&](const M1cRow& r) {
            SCOPED_TRACE(where(x64, r.dll, kM1cNames[r.fn], r.c));
            h.dll = r.dll;
            h.reset();
            if (is(r, "_abnormal_termination")) {
                EXPECT_EQ(h.ret_int(h.call("_abnormal_termination", {})), r.ret);
                return;
            }
            const std::string name = sstr(r).substr(0, r.s0_len - 1);
            if (!name.empty() && name[0] == '?') { ++skipped; return; }  // UNIMPLEMENTED
            h.put_str(kStr, name);
            h.fill(kBuf, 64, 0x5e);
            if (r.c == 200) {
                EXPECT_EQ(h.call("__unDNameEx", {0, kStr, 0, 0, 0, 0, 0}) != 0 ? 1u : 0u, r.ret);
                return;
            }
            const bool buffer = r.a0 == 1;
            const u64 v = h.ret_ptr(h.call("__unDNameEx", {buffer ? kBuf : 0, kStr, buffer ? 4u : 0u,
                                                           kAlloc, 0x5555, 0, r.a2}));
            if (buffer) {
                EXPECT_EQ(v == kBuf ? 1u : (v ? 2u : 0u), r.ret);
                EXPECT_EQ(h.bytes(kBuf, r.out_len), ostr(r));
            } else {
                EXPECT_EQ(v != 0 ? 1u : 0u, r.ret);
                if (v) EXPECT_EQ(h.cstr_bytes(static_cast<GuestAddr>(v), false), ostr(r));
            }
        });
    }
    std::printf("[ m1c ] %u decorated __unDNameEx rows not compared (UNIMPLEMENTED)\n", skipped);
}

// ---- console input -----------------------------------------------------------------------------

namespace {
void inject(Harness& h, u16 vk, u16 ch, u32 state, bool down, u16 repeat = 1) {
    ConsoleManager::InputRecord r;
    r.key_down = down;
    r.virtual_key = vk;
    r.unicode_char = ch;
    r.control_key_state = state;
    r.repeat = repeat;
    h.console.write_input({r});
}
void inject_focus(Harness& h) {
    ConsoleManager::InputRecord r;
    r.event_type = 0x10;  // FOCUS_EVENT
    h.console.write_input({r});
}
}  // namespace

TEST(CrtM1cTest, ConsoleInputMatchesWindowsBothAbis) {
    constexpr u32 SHIFT = 0x10, LCTRL = 0x08, LALT = 0x02, ENH = 0x100;
    static const u32 kStates[8] = {0, SHIFT, LCTRL, LALT, ENH, ENH | SHIFT, ENH | LCTRL, ENH | LALT};
    for (bool x64 : {false, true}) {
        // Key translation ("k" rows).
        const M1cKeyRow* keys = x64 ? kM1cKeys64 : kM1cKeys32;
        const usize nkeys = x64 ? sizeof(kM1cKeys64) / sizeof(kM1cKeys64[0])
                                : sizeof(kM1cKeys32) / sizeof(kM1cKeys32[0]);
        for (usize k = 0; k < nkeys; ++k) {
            Harness h(x64);
            h.dll = keys[k].dll;
            const char* fn = keys[k].wide ? "_getwch" : "_getch";
            for (u16 vk = 1; vk < 255; ++vk) {
                const u16 want = keys[k].codes[vk - 1];
                if (want == 0xffff) continue;  // the console host held VK_PAUSE
                SCOPED_TRACE(where(x64, keys[k].dll, fn, vk) + " state " + std::to_string(keys[k].state));
                h.console.flush_input();
                inject(h, vk, 0, kStates[keys[k].state], true);
                inject(h, '0', '~', 0, true);
                u32 b1 = static_cast<u32>(h.call(fn, {})) & 0xffff, b2 = 0;
                if (b1 == '~') { b1 = 0x7e; b2 = 0x7e; }
                else if (b1 == 0 || b1 == 0xe0) b2 = static_cast<u32>(h.call(fn, {})) & 0xffff;
                EXPECT_EQ((b1 << 8) | b2, want);
            }
        }
        // Sequences, _kbhit, push-back, _putwch.
        Harness h(x64);
        for_rows(x64, {"_getch", "_getwch", "_getche", "_getwche", "_kbhit", "_ungetch", "_ungetwch",
                       "_putwch"}, [&](const M1cRow& r) {
            SCOPED_TRACE(where(x64, r.dll, kM1cNames[r.fn], r.c));
            h.dll = r.dll;
            const char* fn = kM1cNames[r.fn];
            if (r.c >= 100) {  // the probe's child with no console at all
                Harness d(x64);
                d.dll = r.dll;
                d.stdio.set_console_manager(&d.detached);
                d.reset();
                u64 v = 0;
                if (r.c == 101) { (void)d.call("_ungetch", {'u'}); v = d.call("_getch", {}); }
                else v = d.call(fn, {r.a0});
                EXPECT_EQ(d.ret_int(v), r.ret);
                EXPECT_EQ(d.crt.get_errno(), r.err);
                return;
            }
            std::vector<u32> got;
            const auto get = [&] { got.push_back(static_cast<u32>(h.call(fn, {}))); };
            h.console.flush_input();
            h.reset();
            if (is(r, "_kbhit")) {
                if (r.c == 1) inject(h, 'A', 'a', 0, true);
                if (r.c == 2) inject(h, 'A', 'a', 0, false);
                if (r.c == 3) inject_focus(h);
                if (r.c == 4) inject(h, 0x10, 0, SHIFT, true);
                if (r.c == 5) inject(h, 0x70, 0, 0, true);
                EXPECT_EQ(h.ret_int(h.call("_kbhit", {})), r.ret);
                const u32 pending = h.console.pending_input_events();
                EXPECT_EQ(std::string(reinterpret_cast<const char*>(&pending), 4), ostr(r));
                return;
            }
            if (is(r, "_putwch")) {
                EXPECT_EQ(h.ret_int(h.call("_putwch", {r.a0})), r.ret);
                return;
            }
            if (is(r, "_ungetch") || is(r, "_ungetwch")) {
                const char* g = is(r, "_ungetch") ? "_getch" : "_getwch";
                std::vector<u32> v;
                if (r.c == 32) {
                    inject(h, '0', '~', 0, true); inject(h, '0', '~', 0, true); inject(h, '0', '~', 0, true);
                    for (u64 c : {u64{'x'}, u64{'y'}, u64{'z'}}) v.push_back(static_cast<u32>(h.call(fn, {c})));
                    for (int i = 0; i < 3; ++i) v.push_back(static_cast<u32>(h.call(g, {})));
                } else if (r.c < 16) {
                    inject(h, 'B', 'b', 0, true);
                    v.push_back(static_cast<u32>(h.call(fn, {r.a0})));
                    v.push_back(static_cast<u32>(h.call(fn, {'y'})));
                    v.push_back(static_cast<u32>(h.call("_kbhit", {})));
                    v.push_back(static_cast<u32>(h.call(g, {})));
                } else {
                    inject(h, 'C', 'c', 0, true);
                    v.push_back(static_cast<u32>(h.call(g, {})));
                }
                EXPECT_EQ(v.front(), static_cast<u32>(r.ret));
                EXPECT_EQ(std::string(reinterpret_cast<const char*>(v.data()), v.size() * 4), ostr(r));
                if (r.c >= 16 && r.c < 32) h.console.flush_input();
                return;
            }
            switch (r.c) {
            case 0: inject(h, 'A', 'a', 0, true); get(); break;
            case 1: inject(h, 'A', 'a', 0, false); inject_focus(h); inject(h, 'B', 'b', 0, true); get(); break;
            case 2: inject(h, 'A', 0xe9, 0, true); inject(h, '0', '~', 0, true); get(); break;
            case 3: inject(h, 'A', 0x3a9, 0, true); inject(h, 'B', 'b', 0, true); inject(h, '0', '~', 0, true); get(); get(); break;
            case 4: inject(h, 'A', 'a', LALT, true); inject(h, 'B', 'b', 0, true); inject(h, '0', '~', 0, true); get(); get(); break;
            case 5: inject(h, 'A', 0x01, LCTRL, true); inject(h, '0', '~', 0, true); get(); break;
            case 6: inject(h, 'A', 'a', 0, true, 3); inject(h, 'B', 'b', 0, true); inject(h, '0', '~', 0, true); get(); get(); break;
            case 7: inject(h, 0x25, 0, ENH, true); inject(h, 0x25, 0, 0, true);
                    inject(h, '0', '~', 0, true); inject(h, '0', '~', 0, true); inject(h, '0', '~', 0, true);
                    get(); get(); get(); get(); break;
            }
            EXPECT_EQ(got.size(), static_cast<usize>(r.ret));
            EXPECT_EQ(std::string(reinterpret_cast<const char*>(got.data()), got.size() * 4), ostr(r));
            // A pending extended byte or push-back must not leak into the next row.
            h.console.flush_input();
            inject(h, '0', '~', 0, true); inject(h, '0', '~', 0, true);
            while (static_cast<u32>(h.call("_kbhit", {})) != 0 &&
                   (static_cast<u32>(h.call("_getch", {})) & 0xff) != '~') {}
            h.console.flush_input();
        });
    }
}

// ---- standard streams -------------------------------------------------------------------------------

namespace {
struct StdRig {
    Harness h;
    Handle read_end = 0, write_end = 0;
    explicit StdRig(bool x64) : h(x64) {}
    void redirect_output() {
        EXPECT_TRUE(h.files.create_anonymous_pipe(read_end, write_end, false));
        EXPECT_TRUE(h.console.set_std_handle(STD_OUTPUT_HANDLE, write_end));
        EXPECT_TRUE(h.console.set_std_handle(STD_ERROR_HANDLE, write_end));
    }
    void redirect_input(const std::string& bytes) {
        EXPECT_TRUE(h.files.create_anonymous_pipe(read_end, write_end, false));
        EXPECT_TRUE(h.console.set_std_handle(STD_INPUT_HANDLE, read_end));
        EXPECT_TRUE(h.files.write_handle_bytes(write_end, bytes));
        EXPECT_TRUE(h.files.close_file(write_end));
    }
    std::string drain() {
        std::string out;
        (void)h.files.close_file(write_end);
        for (;;) {
            u32 got = 0;
            if (!h.files.read_file(read_end, kBuf + 0x800, 0x400, 0, &got) || got == 0) break;
            out += h.bytes(kBuf + 0x800, got);
        }
        return out;
    }
};
}  // namespace

TEST(CrtM1cTest, StandardStreamWritersMatchWindowsBothAbis) {
    for (bool x64 : {false, true}) {
        const M1cOutRow* out = x64 ? kM1cOut64 : kM1cOut32;
        const usize n = x64 ? sizeof(kM1cOut64) / sizeof(kM1cOut64[0]) : sizeof(kM1cOut32) / sizeof(kM1cOut32[0]);
        for (usize i = 0; i < n; ++i) {
            const M1cOutRow& r = out[i];
            SCOPED_TRACE(where(x64, r.dll, "stdout/stderr writer", r.c));
            StdRig rig(x64);
            Harness& h = rig.h;
            h.dll = r.dll;
            rig.redirect_output();
            const u64 so = h.call(r.dll == 0 ? "__iob_func" : "__acrt_iob_func", {r.dll == 0 ? 0u : 1u}) +
                           (r.dll == 0 ? (x64 ? 48 : 32) : 0);
            h.reset();
            u64 v = 0;
            const auto ws = [&](const std::u16string& s) {
                for (usize k = 0; k <= s.size(); ++k) (void)h.memory.write_u16(kStr + 2 * k, k < s.size() ? s[k] : 0);
                return kStr;
            };
            switch (r.c) {
            case 0: v = h.call("putc", {'A', so}); (void)h.call("putc", {'\n', so}); break;
            case 1: v = h.call("putc", {0x1e9, so}); break;
            case 2: v = h.call("putwchar", {'W'}); (void)h.call("putwchar", {'\n'}); break;
            case 3: v = h.call("putwchar", {0xe9}); break;
            case 4: v = h.call("putwchar", {0x3a9}); break;
            case 5: v = h.call("_fputwchar", {'F'}); break;
            case 6: v = h.call("_putws", {ws(u"put\u00e9ws")}); break;
            case 7: v = h.call("_putws", {ws(u"om\u03a9ga")}); break;
            case 8: v = h.call("fputws", {ws(u"a\nb\u00e9"), so}); break;
            case 9: v = h.call("fputws", {ws(u"x\u03a9y"), so}); break;
            case 10: h.crt.set_errno(2); (void)h.call("perror", {(h.put_str(kStr, "msg"), kStr)}); break;
            case 11: h.crt.set_errno(2); (void)h.call("perror", {0}); break;
            case 12: h.crt.set_errno(2); (void)h.call("perror", {(h.put_str(kStr, ""), kStr)}); break;
            case 13: h.crt.set_errno(999); (void)h.call("perror", {(h.put_str(kStr, "u"), kStr)}); break;
            case 14: h.crt.set_errno(0); (void)h.call("perror", {(h.put_str(kStr, "z"), kStr)}); break;
            case 15: h.crt.set_errno(22); (void)h.call("perror", {(h.put_str(kStr, "m\xe9"), kStr)}); break;
            case 16: h.crt.set_errno(13); (void)h.call("_wperror", {ws(u"wm")}); break;
            case 17: h.crt.set_errno(13); (void)h.call("_wperror", {0}); break;
            case 18: h.crt.set_errno(13); (void)h.call("_wperror", {ws(u"\u00e9\u03a9")}); break;
            case 19: v = h.call("putc", {'B', 0}); break;
            case 20: v = h.call("fputws", {0, so}); break;
            case 21: v = h.call("fputws", {ws(u"q"), 0}); break;
            }
            const u32 code = (static_cast<u32>(v) & 0xffff) | ((h.crt.get_errno() & 0xff) << 16) |
                             ((h.iph_calls & 0x7f) << 24);
            EXPECT_EQ(code, r.code);
            EXPECT_EQ(rig.drain(), r.bytes ? std::string(r.bytes, r.len) : std::string());
        }
    }
}

TEST(CrtM1cTest, StandardInputReadersMatchWindowsBothAbis) {
    static const std::string kInput("A\xe9\r\nB\r\rC\0", 9);
    for (bool x64 : {false, true}) {
        for_rows(x64, {"getchar", "getwchar", "_fgetwchar", "fgetws"}, [&](const M1cRow& r) {
            SCOPED_TRACE(where(x64, r.dll, kM1cNames[r.fn], r.c));
            StdRig rig(x64);
            Harness& h = rig.h;
            h.dll = r.dll;
            rig.redirect_input(kInput);
            const u64 si = h.call(r.dll == 0 ? "__iob_func" : "__acrt_iob_func", {0});
            h.fill(kBuf, 32, 0x5e);
            h.reset();
            std::vector<u32> v;
            if (r.c <= 2) {
                for (int i = 0; i < 8; ++i) v.push_back(static_cast<u32>(h.call(kM1cNames[r.fn], {})));
            } else if (r.c == 3) {
                v.push_back(h.ret_ptr(h.call("fgetws", {kBuf, 4, si})) == kBuf);
                v.push_back(h.ret_ptr(h.call("fgetws", {kBuf + 8, 8, si})) == kBuf + 8);
                v.push_back(h.ret_ptr(h.call("fgetws", {kBuf + 24, 4, si})) == kBuf + 24);
            } else {
                v.push_back(static_cast<u32>(h.call("fgetws", {0, 4, si})));
                v.push_back(static_cast<u32>(h.call("fgetws", {kBuf, 0, si})));
                v.push_back(static_cast<u32>(h.call("fgetws", {kBuf, 4, 0})));
            }
            std::string got(reinterpret_cast<const char*>(v.data()), v.size() * 4);
            if (r.c >= 3) got += h.bytes(kBuf, 32);
            EXPECT_EQ(v.size(), static_cast<usize>(r.ret));
            EXPECT_EQ(got, ostr(r));
            EXPECT_EQ(h.crt.get_errno(), r.err);
            EXPECT_EQ(h.iph_calls, r.iph);
        });
    }
}

// ---- spawn / exec ---------------------------------------------------------------------------------

namespace {
/// The parent environment the probe's children saw ("=C:" and SystemRoot),
/// from the inherited block a spawned probe printed (row with no envp).
std::vector<std::pair<std::string, std::string>> probe_parent_env(bool x64) {
    std::vector<std::pair<std::string, std::string>> out;
    usize n = 0;
    const M1cRow* table = rows(x64, n);
    for (usize i = 0; i < n; ++i) {
        const M1cRow& r = table[i];
        if (!is(r, "_spawnv") || r.c != 9 || !r.env) continue;
        const std::string block(r.env, r.env_len);
        for (usize at = 0; at < block.size();) {
            const usize end = block.find('\0', at);
            const std::string e = block.substr(at, end - at);
            at = end == std::string::npos ? block.size() : end + 1;
            const usize eq = e.find('=', 1);
            if (eq == std::string::npos) continue;
            const std::string name = e.substr(0, eq);
            if (name[0] == '=' || name == "SystemRoot")
                out.push_back({name, e.substr(eq + 1)});
        }
        break;
    }
    out.push_back({"PATH", "C:\\Windows\\System32"});
    return out;
}
std::string narrow(const std::u16string& s) { return std::string(s.begin(), s.end()); }
}  // namespace

TEST(CrtM1cTest, SpawnFamilyMatchesWindowsBothAbis) {
    for (bool x64 : {false, true}) {
        const std::string self = x64 ? "C:\\vprobe\\crt_m1c_64.exe" : "C:\\vprobe\\crt_m1c_32.exe";
        const std::string cmd = "C:\\Windows\\System32\\cmd.exe";
        for_rows(x64, {"_spawnv"}, [&](const M1cRow& r) {
            SCOPED_TRACE(where(x64, r.dll, "_spawnv", r.c));
            Harness h(x64);
            h.dll = r.dll;
            h.parent_env = probe_parent_env(x64);
            h.env.set_variable("PATH", "C:\\Windows\\System32");
            // The probe's in.txt is written by the msvcrt pass's children, so it
            // existed for the ucrtbase pass only (msvcrt case 23: ENOENT).
            if (r.dll == 1) std::ofstream(h.host("vprobe/m1c_tmp/in.txt")) << "A";
            // argv / cargv / envp in guest memory.
            GuestAddr strings = kArrStr;
            const auto gstr = [&](const std::string& s) { const GuestAddr at = strings; h.put_str(at, s); strings += s.size() + 1; return at; };
            const auto array = [&](GuestAddr at, std::initializer_list<std::string> items) {
                usize i = 0;
                for (const auto& s : items) h.put_ptr(at + i++ * (x64 ? 8 : 4), gstr(s));
                h.put_ptr(at + i * (x64 ? 8 : 4), 0);
                return at;
            };
            const GuestAddr argv = array(kArr, {"cmd", "/c", "exit", "7"});
            const GuestAddr cargv = array(kArr + 0x80, {self, "c", "a b", "q\"t", "", "tail\\"});
            const GuestAddr envp = array(kArr + 0x100, {"M1C=spawn", "PATH=C:\\Windows\\System32"});
            const GuestAddr empty = kArr + 0x180;
            h.put_ptr(empty, 0);
            const GuestAddr a2 = array(kArr + 0x200, {"notcmd", "/c", "exit", "4"});
            const auto S = [&](const std::string& s) { return gstr(s); };
            (void)h.memory.write_u32(kCell, 0x5e5e);
            h.reset();
            u64 v = 0;
            switch (r.c) {
            case 0: v = h.call("_spawnv", {0, S(cmd), argv}); break;
            case 1: v = h.call("_spawnvp", {0, S("cmd"), argv}); break;
            case 2: v = h.call("_spawnvp", {0, S("cmd.exe"), argv}); break;
            case 3: v = h.call("_spawnv", {0, S("cmd"), argv}); break;
            case 4: v = h.call("_spawnvp", {0, S("m1c_nope"), argv}); break;
            case 5: v = h.call("_spawnv", {99, S(cmd), argv}); break;
            case 6: v = h.call("_spawnv", {0, 0, argv}); break;
            case 7: v = h.call("_spawnv", {0, S(cmd), 0}); break;
            case 8: v = h.call("_spawnv", {0, S(cmd), empty}); break;
            case 9: v = h.call("_spawnv", {0, S(self), cargv}); break;
            case 10: v = h.call("_spawnve", {0, S(self), cargv, envp}); break;
            case 11: {
                v = h.call("_spawnv", {1, S(cmd), argv});
                if (h.ret_ptr(v) != h.ret_ptr(~u64{0})) {
                    const u64 w = h.call("_cwait", {kCell, v, 0});
                    v = h.ret_ptr(w) == h.ret_ptr(v) ? 0x600d : w;
                }
                break;
            }
            case 12: v = h.call("_spawnv", {4, S(cmd), argv}); break;
            case 13: v = h.call("_spawnv", {3, S(cmd), argv}); break;
            case 14: v = h.call("_spawnl", {0, S(cmd), S("cmd"), S("/c"), S("exit"), S("8"), 0}); break;
            case 15: v = h.call("_spawnlp", {0, S("cmd"), S("cmd"), S("/c"), S("exit"), S("8"), 0}); break;
            case 16: v = h.call("_spawnle", {0, S(cmd), S("cmd"), S("/c"), S("exit"), S("9"), 0, envp}); break;
            case 17: v = h.call("_spawnlpe", {0, S("cmd"), S("cmd"), S("/c"), S("exit"), S("9"), 0, envp}); break;
            case 18: v = h.call("_spawnvpe", {0, S("cmd"), argv, envp}); break;
            case 19: v = h.call("_cwait", {kCell, 0, 0}); break;
            case 20: v = h.call("_cwait", {kCell, x64 ? ~u64{1} : 0xFFFFFFFEu, 0}); break;
            case 21: v = h.call("_spawnv", {102, S(cmd), argv}); break;
            case 22: v = h.call("_spawnv", {0, S("C:\\vprobe\\m1c_tmp"), argv}); break;
            case 23: v = h.call("_spawnv", {0, S("C:\\vprobe\\m1c_tmp\\in.txt"), argv}); break;
            case 24: v = h.call("_spawnvp", {0, S("cmd"), a2}); break;
            case 25: v = h.call("_spawnv", {0, S("C:\\Windows\\System32\\cmd"), argv}); break;
            }
            if (r.c == 13) {
                EXPECT_NE(h.ret_ptr(v), 0u);
                EXPECT_NE(h.ret_ptr(v), h.ret_ptr(~u64{0}));
            } else {
                EXPECT_EQ(h.ret_ptr(v), x64 ? r.ret : (r.ret & 0xFFFFFFFFu));
            }
            EXPECT_EQ(h.crt.get_errno(), r.err);
            EXPECT_EQ(h.iph_calls, r.iph);
            EXPECT_EQ(h.bytes(kCell, 4), ostr(r));
            if (r.cmdline) {
                ASSERT_FALSE(h.launches.empty());
                EXPECT_EQ(narrow(h.launches.back().cmd), std::string(r.cmdline, r.cmdline_len));
                EXPECT_EQ(h.launches.back().has_env, r.c == 10);
                if (r.c == 10) {
                    std::string block = narrow(h.launches.back().env);
                    while (!block.empty() && block.back() == '\0') block.pop_back();
                    block.push_back('\0');
                    EXPECT_EQ(block, std::string(r.env, r.env_len));
                }
            }
        });
        // exec in a child: success ends the caller with 0; failures return.
        const M1cExecRow* ex = x64 ? kM1cExec64 : kM1cExec32;
        const usize nex = x64 ? sizeof(kM1cExec64) / sizeof(kM1cExec64[0]) : sizeof(kM1cExec32) / sizeof(kM1cExec32[0]);
        for (usize i = 0; i < nex; ++i) {
            const M1cExecRow& r = ex[i];
            SCOPED_TRACE(where(x64, r.dll, "_exec", r.c));
            Harness h(x64);
            h.dll = r.dll;
            h.parent_env = probe_parent_env(x64);
            h.env.set_variable("PATH", "C:\\Windows\\System32");
            GuestAddr strings = kArrStr;
            const auto S = [&](const std::string& s) { const GuestAddr at = strings; h.put_str(at, s); strings += s.size() + 1; return at; };
            const auto array = [&](GuestAddr at, std::initializer_list<std::string> items) {
                usize k = 0;
                for (const auto& s : items) h.put_ptr(at + k++ * (x64 ? 8 : 4), S(s));
                h.put_ptr(at + k * (x64 ? 8 : 4), 0);
                return at;
            };
            const GuestAddr argv = array(kArr, {"cmd", "/c", "exit", "5"});
            const GuestAddr envp = array(kArr + 0x100, {"M1C=exec", "PATH=C:\\Windows\\System32"});
            h.reset();
            u64 v = 0;
            switch (r.c) {
            case 0: v = h.call("_execv", {S(cmd), argv}); break;
            case 1: v = h.call("_execvp", {S("cmd"), argv}); break;
            case 2: v = h.call("_execve", {S(cmd), argv, envp}); break;
            case 3: v = h.call("_execvpe", {S("cmd.exe"), argv, envp}); break;
            case 4: v = h.call("_execl", {S(cmd), S("cmd"), S("/c"), S("exit"), S("6"), 0}); break;
            case 5: v = h.call("_execlp", {S("cmd"), S("cmd"), S("/c"), S("exit"), S("6"), 0}); break;
            case 6: v = h.call("_execle", {S(cmd), S("cmd"), S("/c"), S("exit"), S("6"), 0, envp}); break;
            case 7: v = h.call("_execlpe", {S("cmd"), S("cmd"), S("/c"), S("exit"), S("6"), 0, envp}); break;
            case 8: v = h.call("_execv", {S("C:\\vprobe\\m1c_tmp\\nope.exe"), argv}); break;
            case 9: v = h.call("_execvp", {S("m1c_nope"), argv}); break;
            case 10: v = h.call("_execv", {0, argv}); break;
            case 11: v = h.call("_execv", {S(cmd), 0}); break;
            case 12: { h.put_ptr(kArr + 0x180, 0); v = h.call("_execv", {S(cmd), kArr + 0x180}); break; }
            case 13: v = h.call("_execv", {S(cmd), array(kArr + 0x200, {""})}); break;
            case 14: v = h.call("_execv", {S(""), argv}); break;
            }
            if (!r.returned) {
                ASSERT_TRUE(h.terminated.has_value());
                EXPECT_EQ(*h.terminated, r.code);
            } else {
                EXPECT_FALSE(h.terminated.has_value());
                EXPECT_EQ(h.ret_ptr(v), x64 ? r.ret : (r.ret & 0xFFFFFFFFu));
                EXPECT_EQ(h.crt.get_errno(), r.err);
                EXPECT_EQ(h.iph_calls, r.iph);
            }
        }
    }
}
