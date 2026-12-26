/// @file test_m1e_kernel32.cpp
/// @brief API-completion slice E, kernel32.dll, both ABIs, against real
///        Windows: tests/winapi/kernel32/oracle/m1e_kernel32_probe.c run on
///        winoracle (tests/oracle_data/m1e_kernel32_probe{32,64}.expected).
///        Each block replays the probe's calls through Vitreo's exports and
///        compares the measured rows.
///
/// Not compared, and why:
///  * '~' rows hold machine- or time-dependent values (counters, sizes of
///    the console window, the page file); their invariants are checked;
///  * dlhook rows 2 and 3: kernelbase's per-DLL delay-load failure stubs
///    are not modelled (UNIMPLEMENTED; every pair raises);
///  * GetProcessIoCounters/K32QueryWorkingSet rows that need a second handle
///    to this process (OpenProcess with limited access);
///  * the last error after the FIRST WerSetFlags / EnumSystemLanguageGroups
///    call of a process (Windows' own lazy initialisation sets it to 0);
///  * getrestart "registered" rows: RegisterApplicationRestart is refused
///    (no restart manager), so nothing is ever registered;
///  * ccsb flags=2 (CONSOLE_GRAPHICS_BUFFER) was not probed (it faults).

#include <gtest/gtest.h>
#include <vitreo/common.hpp>
#include "capsule/vfs/host_filesystem.hpp"
#include "capsule/vfs/vfs.hpp"
#include "core/cpu/state/cpu_state.hpp"
#include "core/memory/guest_memory.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/kernel32/console/console.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/io/file.hpp"
#include "winapi/system/ntdll/object/handle.hpp"
#include "winapi/kernel32/kernel32_ext.hpp"
#include "winapi/kernel32/locale/locale_string.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <sstream>
#include <string>
#include <unistd.h>
#include <vector>

using namespace vitreo;
using namespace vitreo::winapi;

namespace {

using Row = std::vector<std::string>;

struct Oracle {
    std::vector<Row> rows;
    const Row* find(const std::string& tag, const std::string& key) const {
        for (const auto& r : rows) if (r.size() >= 2 && r[0] == tag && r[1] == key) return &r;
        return nullptr;
    }
    std::vector<const Row*> all(const std::string& tag) const {
        std::vector<const Row*> out;
        for (const auto& r : rows) if (!r.empty() && r[0] == tag) out.push_back(&r);
        return out;
    }
};

Oracle load(int bits) {
    Oracle o;
    std::ifstream in(std::string(VITREO_ORACLE_PROBE_DIR) + "/m1e_kernel32_probe" +
                     std::to_string(bits) + ".expected");
    EXPECT_TRUE(in.good());
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        Row r;
        std::stringstream ss(line);
        std::string f;
        while (std::getline(ss, f, '\t')) r.push_back(f);
        if (!r.empty()) o.rows.push_back(r);
    }
    return o;
}

u64 hx(const std::string& s) { return std::stoull(s, nullptr, 16); }
std::string h(u64 v) { std::ostringstream o; o << std::hex << v; return o.str(); }

constexpr GuestAddr kStack = 0x1F000;
constexpr GuestAddr kBuf = 0x20000;
constexpr GuestAddr kBuf2 = 0x24000;
constexpr GuestAddr kStr = 0x28000;
constexpr GuestAddr kStr2 = 0x29000;
constexpr GuestAddr kCell = 0x2A000;
constexpr GuestAddr kCallback = 0x7770;
constexpr u32 kPre = 0x5A5A;

struct Harness {
    std::filesystem::path dir;
    GuestMemory memory;
    capsule::Vfs vfs;
    HandleTable handles;
    FileManager files{vfs, handles, memory};
    ConsoleManager console{handles, true};
    Kernel32ExtManager k32{memory, vfs};
    LocaleStringManager locale;
    DllExports exports;
    cpu::CpuState cpu;
    Marshaler m{memory};
    bool x64;
    std::vector<std::vector<u64>> callbacks;
    /// What a callback saw, captured while its scratch strings are live.
    std::function<std::string(const u64*)> capture;
    std::vector<std::string> captured;
    usize stop_after = 0;

    explicit Harness(bool is64) : x64(is64) {
        char tmpl[] = "/tmp/vitreo_m1e_XXXXXX";
        const char* made = ::mkdtemp(tmpl);
        dir = made ? made : "/tmp/vitreo_m1e_fallback";
        std::filesystem::create_directories(dir / "vprobe" / "m1e_tmp");
        EXPECT_TRUE(vfs.mount_drive('C', std::make_unique<capsule::HostFileSystem>(dir)).is_ok());
        EXPECT_TRUE(memory.map_region(0x10000, 0x20000, MemoryProtection::ReadWrite).is_ok());
        handles.set_close_callback([this](Handle hd, HandleType type, void* object) {
            return files.on_handle_close(hd, type, object);
        });
        console.set_input_ready_callback([] { return false; });
        console.set_output_callback([](std::string_view) {});
        console.set_window_size_query([] { return std::pair<i16, i16>{80, 25}; });
        k32.set_handle_table(&handles);
        k32.set_file_manager(&files);
        k32.set_console_manager(&console);
        const auto guest = [this](GuestAddr fn, const u64* args, usize count, bool) -> u64 {
            EXPECT_EQ(fn, kCallback);
            callbacks.emplace_back(args, args + count);
            if (capture) captured.push_back(capture(args));
            return stop_after == 0 || callbacks.size() < stop_after ? 1 : 0;
        };
        k32.set_guest_call(guest);
        locale.set_guest_call(guest);
        const auto add = [this](DllExports part) {
            for (auto& e : part.entries) exports.entries.push_back(std::move(e));
        };
        add(create_kernel32_ext_thunks(k32));
        add(create_locale_string_thunks(locale));
        add(make_console_exports(console));
        if (x64) cpu.init_long_mode(); else cpu.init_protected_mode();
        cpu.set_sp(kStack);
        m.attach_cpu(cpu);
    }
    ~Harness() {
        handles.set_close_callback({});
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }

    bool has(const std::string& name) const {
        for (const auto& e : exports.entries) if (e.name == name) return true;
        return false;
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
        if (found) found->handler(m);
        return static_cast<u32>(cpu.gpr.rax);
    }
    u64 ptr_ret() const { return x64 ? cpu.gpr.rax : static_cast<u32>(cpu.gpr.rax); }
    void pre() { set_last_error(kPre); }
    u32 le() const { return get_last_error(); }
    void put_w(GuestAddr at, const std::u16string& s) {
        for (usize i = 0; i <= s.size(); ++i) (void)memory.write_u16(at + 2 * i, i < s.size() ? s[i] : 0);
    }
    void put_a(GuestAddr at, const std::string& s) {
        for (usize i = 0; i <= s.size(); ++i) (void)memory.write_u8(at + i, i < s.size() ? static_cast<u8>(s[i]) : 0);
    }
    std::u16string get_w(GuestAddr at) {
        std::u16string s;
        for (u64 i = 0; i < 4096; ++i) { const u16 u = memory.read_u16(at + 2 * i).value_or(0); if (!u) break; s.push_back(u); }
        return s;
    }
    std::string get_a(GuestAddr at) {
        std::string s;
        for (u64 i = 0; i < 4096; ++i) { const u8 b = memory.read_u8(at + i).value_or(0); if (!b) break; s.push_back(static_cast<char>(b)); }
        return s;
    }
    u32 rd32(GuestAddr at) { return memory.read_u32(at).value_or(0xDEADBEEF); }
    void wr32(GuestAddr at, u32 v) { (void)memory.write_u32(at, v); }
    u64 rdptr(GuestAddr at) { return x64 ? memory.read_u64(at).value_or(0) : memory.read_u32(at).value_or(0); }
};

/// The probe's printable form of a wide / narrow string.
std::string show_w(const std::u16string& s) {
    if (s.empty()) return "\"\"";
    std::string o;
    char b[8];
    for (char16_t c : s) {
        if (c > 0x20 && c < 0x7f && c != '\\') o.push_back(static_cast<char>(c));
        else { std::snprintf(b, sizeof b, "\\u%04x", static_cast<unsigned>(c)); o += b; }
    }
    return o;
}
std::string show_a(const std::string& s) {
    if (s.empty()) return "\"\"";
    std::string o;
    char b[8];
    for (unsigned char c : s) {
        if (c > 0x20 && c < 0x7f && c != '\\') o.push_back(static_cast<char>(c));
        else { std::snprintf(b, sizeof b, "\\x%02x", c); o += b; }
    }
    return o;
}

class M1eKernel32Test : public ::testing::TestWithParam<int> {
protected:
    bool x64() const { return GetParam() == 64; }
};

TEST_P(M1eKernel32Test, ExportsPresentWhereWindowsHasThem) {
    const Oracle o = load(GetParam());
    Harness hn(x64());
    ASSERT_FALSE(o.rows.empty());
    EXPECT_EQ(o.rows[0][1], x64() ? "8" : "4");
    int n = 0;
    for (const Row* r : o.all("p")) {
        ++n;
        EXPECT_EQ(hn.has((*r)[1]), (*r)[2] == "1") << (*r)[1];
    }
    EXPECT_EQ(n, 35);
}

TEST_P(M1eKernel32Test, DelayLoadFailureHookRaisesForUnknownPairs) {
    const Oracle o = load(GetParam());
    Harness hn(x64());
    hn.put_a(kStr, "m1e_nosuch.dll");
    hn.put_a(kStr2, "NoSuchProc");
    const std::map<int, std::pair<u64, u64>> cases = {
        {0, {kStr, kStr2}}, {1, {kStr, kStr2}}, {4, {0, kStr2}}, {5, {kStr, 0}}};
    for (const auto& [i, args] : cases) {
        const Row* r = o.find("dlhook_exc", std::to_string(i));
        ASSERT_NE(r, nullptr);
        hn.cpu.pending_raise = {};
        hn.call("DelayLoadFailureHook", {args.first, args.second});
        EXPECT_TRUE(hn.cpu.pending_raise.active);
        EXPECT_EQ(hn.cpu.pending_raise.code, hx((*r)[2]));
        EXPECT_EQ(hn.cpu.pending_raise.flags, hx((*r)[3]));
        EXPECT_EQ(hn.cpu.pending_raise.num_args, hx((*r)[4]));
        EXPECT_EQ(hn.cpu.pending_raise.args[0], args.first);
        EXPECT_EQ(hn.cpu.pending_raise.args[1], args.second);
    }
}

TEST_P(M1eKernel32Test, SystemTimeAdjustmentIsTheClockTick) {
    const Oracle o = load(GetParam());
    Harness hn(x64());
    const Row* r = o.find("~sta", "1");
    ASSERT_NE(r, nullptr);
    hn.pre();
    EXPECT_EQ(hn.call("GetSystemTimeAdjustment", {kCell, kCell + 4, kCell + 8}), 1u);
    EXPECT_EQ(hn.le(), hx((*r)[2]));
    EXPECT_EQ(hn.rd32(kCell), hx((*r)[3]));
    EXPECT_EQ(hn.rd32(kCell + 4), hx((*r)[4]));
    EXPECT_EQ(hn.rd32(kCell + 8), hx((*r)[5]));
}

TEST_P(M1eKernel32Test, WerRegistrations) {
    const Oracle o = load(GetParam());
    Harness hn(x64());
    static bool first_process_call = true;
    // Flags.
    if (first_process_call) {
        const Row* r = o.find("wergetflags", "initial");
        hn.wr32(kCell, 0xDEADBEEF);
        EXPECT_EQ(hn.call("WerGetFlags", {x64() ? ~0ull : 0xFFFFFFFFull, kCell}), hx((*r)[2]));
        EXPECT_EQ(hn.rd32(kCell), hx((*r)[3]));
    }
    first_process_call = false;
    for (const Row* r : o.all("wersetflags")) {
        hn.pre();
        EXPECT_EQ(hn.call("WerSetFlags", {hx((*r)[1])}), hx((*r)[2]));
        if ((*r)[1] != "1") EXPECT_EQ(hn.le(), hx((*r)[3]));
        hn.wr32(kCell, 0xDEADBEEF);
        EXPECT_EQ(hn.call("WerGetFlags", {x64() ? ~0ull : 0xFFFFFFFFull, kCell}), hx((*r)[4]));
        EXPECT_EQ(hn.rd32(kCell), hx((*r)[5]));
    }
    const u64 self = x64() ? ~0ull : 0xFFFFFFFFull;
    struct G { const char* key; u64 proc; GuestAddr out; };
    for (const G& g : {G{"nullproc", 0, kCell}, G{"badhandle", 0x1234, kCell}, G{"nullout", self, 0}}) {
        const Row* r = o.find("wergetflags", g.key);
        hn.wr32(kCell, 0xDEADBEEF);
        hn.pre();
        EXPECT_EQ(hn.call("WerGetFlags", {g.proc, g.out}), hx((*r)[2])) << g.key;
        if (g.out) EXPECT_EQ(hn.rd32(kCell), hx((*r)[3])) << g.key;
        EXPECT_EQ(hn.le(), hx((*r)[4])) << g.key;
    }

    // Files, in the probe's order.
    struct F { std::u16string path; bool null; u32 type, flags; };
    const std::vector<F> files = {
        {u"C:\\vprobe\\m1e_a.txt", false, 1, 0}, {u"C:\\vprobe\\m1e_a.txt", false, 1, 0},
        {u"C:\\vprobe\\m1e_A.TXT", false, 1, 0}, {u"C:\\vprobe\\m1e_b.txt", false, 2, 0},
        {u"C:\\vprobe\\m1e_c.txt", false, 0, 0}, {u"C:\\vprobe\\m1e_d.txt", false, 3, 0},
        {u"C:\\vprobe\\m1e_e.txt", false, 4, 0}, {u"C:\\vprobe\\m1e_f.txt", false, 1, 1},
        {u"C:\\vprobe\\m1e_g.txt", false, 1, 2}, {u"C:\\vprobe\\m1e_h.txt", false, 1, 3},
        {u"C:\\vprobe\\m1e_i.txt", false, 1, 4}, {u"C:\\vprobe\\m1e_j.txt", false, 1, 0x80000000u},
        {u"relative.txt", false, 1, 0}, {u"", false, 1, 0}, {u"", true, 1, 0}};
    for (usize i = 0; i < files.size(); ++i) {
        const Row* r = o.find("werregfile", std::to_string(i));
        hn.put_w(kStr, files[i].path);
        hn.pre();
        EXPECT_EQ(hn.call("WerRegisterFile", {files[i].null ? 0 : kStr, files[i].type, files[i].flags}),
                  hx((*r)[2])) << i;
        EXPECT_EQ(hn.le(), hx((*r)[3]));
    }
    std::u16string longp = u"C:\\vprobe\\";
    longp.resize(300, u'x');
    for (const auto& [key, len] : std::vector<std::pair<std::string, usize>>{
             {"long300", 300}, {"long259", 259}, {"long260", 260}}) {
        const Row* r = o.find("werregfile", key);
        hn.put_w(kStr, longp.substr(0, len));
        EXPECT_EQ(hn.call("WerRegisterFile", {kStr, 1, 0}), hx((*r)[2])) << key;
        hn.call("WerUnregisterFile", {kStr});
    }
    const std::vector<std::u16string> un = {u"C:\\vprobe\\m1e_a.txt", u"C:\\vprobe\\m1e_a.txt",
                                            u"C:\\vprobe\\m1e_A.TXT", u"C:\\vprobe\\never.txt", u""};
    for (usize i = 0; i <= un.size(); ++i) {
        const Row* r = o.find("werunregfile", std::to_string(i));
        if (i < un.size()) hn.put_w(kStr, un[i]);
        EXPECT_EQ(hn.call("WerUnregisterFile", {i < un.size() ? kStr : 0}), hx((*r)[2])) << i;
    }
    for (const auto& f : files) if (!f.null) { hn.put_w(kStr, f.path); hn.call("WerUnregisterFile", {kStr}); }
    {
        const Row* r = o.find("werregfile", "capacity");
        u32 n = 0;
        u64 last = 0;
        for (; n < 2000; ++n) {
            char nm[64];
            std::snprintf(nm, sizeof nm, "C:\\vprobe\\cap%04u.txt", n);
            hn.put_w(kStr, std::u16string(nm, nm + std::strlen(nm)));
            last = hn.call("WerRegisterFile", {kStr, 1, 0});
            if (last & 0x80000000u) break;
        }
        EXPECT_EQ(n, hx((*r)[2]));
        EXPECT_EQ(last, hx((*r)[3]));
        for (u32 i = 0; i < n; ++i) {
            char nm[64];
            std::snprintf(nm, sizeof nm, "C:\\vprobe\\cap%04u.txt", i);
            hn.put_w(kStr, std::u16string(nm, nm + std::strlen(nm)));
            hn.call("WerUnregisterFile", {kStr});
        }
    }

    // Memory blocks (blk = kBuf2).
    for (int which = 0; which < 2; ++which) {
        const std::string tag = which ? "werregexcl" : "werregmem";
        const std::string utag = which ? "werunregexcl" : "werunregmem";
        const char* reg = which ? "WerRegisterExcludedMemoryBlock" : "WerRegisterMemoryBlock";
        const char* unreg = which ? "WerUnregisterExcludedMemoryBlock" : "WerUnregisterMemoryBlock";
        const std::vector<std::pair<int, u32>> c = {{0, 0x10}, {0, 0x10}, {0, 0x20}, {0x10, 0x10}, {0x100, 0},
            {0x200, 0xffff}, {0x10200, 0x10000}, {0x20200, 0x10001}, {-1, 0x10}};
        for (usize i = 0; i < c.size(); ++i) {
            const Row* r = o.find(tag, std::to_string(i));
            EXPECT_EQ(hn.call(reg, {c[i].first < 0 ? 0 : kBuf2 + c[i].first, c[i].second}), hx((*r)[2])) << tag << i;
        }
        const std::vector<int> uo = {0, 0, 0x10, 0x100, 0x200, 0x10200, 0x20200, 0x5000, -1};
        for (usize i = 0; i < uo.size(); ++i) {
            const Row* r = o.find(utag, std::to_string(i));
            EXPECT_EQ(hn.call(unreg, {uo[i] < 0 ? 0 : kBuf2 + uo[i]}), hx((*r)[2])) << utag << i;
        }
        const Row* r = o.find(tag, "capacity");
        u32 n = 0;
        u64 last = 0;
        for (; n < 2000; ++n) { last = hn.call(reg, {kBuf2 + n * 4, 4}); if (last & 0x80000000u) break; }
        EXPECT_EQ(n, hx((*r)[2]));
        EXPECT_EQ(last, hx((*r)[3]));
        for (u32 i = 0; i < n; ++i) hn.call(unreg, {kBuf2 + i * 4});
    }
    {
        const Row* r = o.find("wermemcross", (*o.all("wermemcross")[0])[1]);
        const u64 a = hn.call("WerRegisterMemoryBlock", {kBuf2, 0x10});
        const u64 b = hn.call("WerRegisterExcludedMemoryBlock", {kBuf2, 0x10});
        const u64 c = hn.call("WerUnregisterMemoryBlock", {kBuf2});
        const u64 d = hn.call("WerUnregisterMemoryBlock", {kBuf2});
        const u64 e = hn.call("WerUnregisterExcludedMemoryBlock", {kBuf2});
        EXPECT_EQ(h(a) + "/" + h(b) + "/" + h(c) + "/" + h(d) + "/" + h(e),
                  (*r)[1] + "/" + (*r)[2] + "/" + (*r)[3] + "/" + (*r)[4] + "/" + (*r)[5]);
    }

    // App-local dumps.
    EXPECT_EQ(hn.call("WerUnregisterAppLocalDump", {}), hx((*o.find("werunreglocal", "none"))[2]));
    const std::vector<std::u16string> local = {u"m1e\\dumps", u"m1e\\dumps", u"other", u"",
                                               u"C:\\abs\\path", u"..\\up"};
    for (usize i = 0; i < local.size(); ++i) {
        const Row* r = o.find("werreglocal", std::to_string(i));
        hn.put_w(kStr, local[i]);
        const u64 hr = hn.call("WerRegisterAppLocalDump", {kStr});
        EXPECT_EQ(hr, hx((*r)[2])) << i;
        if (!(hr & 0x80000000u)) EXPECT_EQ(hn.call("WerUnregisterAppLocalDump", {}), hx((*r)[4]));
    }
    for (const Row* r : o.all("werreglocal")) {
        if ((*r)[1] == "len") {
            hn.put_w(kStr, std::u16string(hx((*r)[2]), u'a'));
            const u64 hr = hn.call("WerRegisterAppLocalDump", {kStr});
            EXPECT_EQ(hr, hx((*r)[3])) << (*r)[2];
            if (!(hr & 0x80000000u)) hn.call("WerUnregisterAppLocalDump", {});
        }
    }
    const std::vector<std::u16string> dots = {u"a..b", u"x\\..", u"x/../y", u"..", u".\\x", u"x\\.\\y",
                                              u"\\\\server\\share", u"x:y", u"a\\..b"};
    for (usize i = 0; i < dots.size(); ++i) {
        const Row* r = o.find("werreglocal", "path");
        for (const Row* q : o.all("werreglocal")) if ((*q)[1] == "path" && (*q)[2] == std::to_string(i)) r = q;
        hn.put_w(kStr, dots[i]);
        const u64 hr = hn.call("WerRegisterAppLocalDump", {kStr});
        EXPECT_EQ(hr, hx((*r)[3])) << i;
        if (!(hr & 0x80000000u)) hn.call("WerUnregisterAppLocalDump", {});
    }
}

TEST_P(M1eKernel32Test, DnsHostnameToComputerName) {
    const Oracle o = load(GetParam());
    Harness hn(x64());
    const std::vector<std::u16string> names = {
        u"my-host.example.com", u"averyveryverylonghostname", u"short", u"Mixed.Case", u"a_b", u"a b",
        u"x.", u".lead", u"", u"exactly15chars1", u"sixteen16chars16", u"\u00fcber.de", u"123", u"a*b?c",
        u"dots.in.many.parts"};
    const auto rows = o.all("dnsw");
    usize k = 0;
    for (usize i = 0; i < names.size(); ++i) {
        for (u32 size : {0x20u, 0x10u, 0u}) {
            const Row* r = rows[k++];
            ASSERT_EQ((*r)[1], std::to_string(i));
            hn.put_w(kStr, names[i]);
            for (u32 j = 0; j < 40; ++j) (void)hn.memory.write_u16(kBuf + 2 * j, u'#');
            hn.wr32(kCell, size);
            hn.pre();
            const u64 ok = hn.call("DnsHostnameToComputerNameW", {kStr, kBuf, kCell});
            EXPECT_EQ(ok, hx((*r)[3])) << i << "/" << size;
            EXPECT_EQ(hn.le(), hx((*r)[4])) << i << "/" << size;
            EXPECT_EQ(hn.rd32(kCell), hx((*r)[5])) << i << "/" << size;
            if (ok) EXPECT_EQ(show_w(hn.get_w(kBuf)), (*r)[6]);
            else EXPECT_EQ(hn.memory.read_u16(kBuf).value(), hx((*r)[6]));
        }
    }
    for (const Row* r : rows) {
        if ((*r)[1] != "tight") continue;
        const u32 size = static_cast<u32>(hx((*r)[2]));
        hn.put_w(kStr, u"my-host.example.com");
        for (u32 j = 0; j < 40; ++j) (void)hn.memory.write_u16(kBuf + 2 * j, u'#');
        hn.wr32(kCell, size);
        hn.pre();
        EXPECT_EQ(hn.call("DnsHostnameToComputerNameW", {kStr, kBuf, kCell}), hx((*r)[3]));
        EXPECT_EQ(hn.le(), hx((*r)[4]));
        EXPECT_EQ(hn.rd32(kCell), hx((*r)[5]));
        EXPECT_EQ(hn.memory.read_u16(kBuf).value(), hx((*r)[6]));
        EXPECT_EQ(hn.memory.read_u16(kBuf + 2 * (size - 1)).value(), hx((*r)[7]));
    }
    {
        const Row* r = o.find("dnsw", "nullname");
        hn.wr32(kCell, 0x20);
        hn.pre();
        EXPECT_EQ(hn.call("DnsHostnameToComputerNameW", {0, kBuf, kCell}), hx((*r)[2]));
        EXPECT_EQ(hn.le(), hx((*r)[3]));
        EXPECT_EQ(hn.rd32(kCell), hx((*r)[4]));
        r = o.find("dnsw", "nullbuf0");
        hn.put_w(kStr, u"abc");
        hn.wr32(kCell, 0);
        EXPECT_EQ(hn.call("DnsHostnameToComputerNameW", {kStr, 0, kCell}), hx((*r)[2]));
        EXPECT_EQ(hn.le(), hx((*r)[3]));
        EXPECT_EQ(hn.rd32(kCell), hx((*r)[4]));
    }
    const std::vector<std::string> anames = {"my-host.example.com", "averyveryverylonghostname",
                                             "Mixed.Case", "\xfc" "ber", ""};
    const auto arows = o.all("dnsa");
    k = 0;
    for (usize i = 0; i < anames.size(); ++i) {
        for (u32 size : {0x20u, 4u, 0u}) {
            const Row* r = arows[k++];
            hn.put_a(kStr, anames[i]);
            for (u32 j = 0; j < 40; ++j) (void)hn.memory.write_u8(kBuf + j, '#');
            hn.wr32(kCell, size);
            hn.pre();
            const u64 ok = hn.call("DnsHostnameToComputerNameA", {kStr, kBuf, kCell});
            EXPECT_EQ(ok, hx((*r)[3])) << i << "/" << size;
            EXPECT_EQ(hn.le(), hx((*r)[4]));
            EXPECT_EQ(hn.rd32(kCell), hx((*r)[5]));
            if (ok) {
                EXPECT_EQ(show_a(hn.get_a(kBuf)), (*r)[6]);
            } else {
                char b[16];
                std::snprintf(b, sizeof b, "%02x%02x%02x%02x%02x", hn.memory.read_u8(kBuf).value(),
                              hn.memory.read_u8(kBuf + 1).value(), hn.memory.read_u8(kBuf + 2).value(),
                              hn.memory.read_u8(kBuf + 3).value(), hn.memory.read_u8(kBuf + 4).value());
                EXPECT_EQ(b, (*r)[6]) << i << "/" << size;
            }
        }
    }
}

TEST_P(M1eKernel32Test, EnumSystemLanguageGroups) {
    const Oracle o = load(GetParam());
    Harness hn(x64());
    auto check = [&](bool wide, u32 flags, u64 lparam, usize stop, const std::string& ret_key) {
        hn.callbacks.clear();
        hn.captured.clear();
        hn.capture = [&](const u64* a) {
            return h(a[4] & 0xFFFFFFFFu) + "\t" + h(a[0]) + "\t" +
                   (wide ? show_w(hn.get_w(a[1])) : show_a(hn.get_a(a[1]))) + "\t" +
                   (wide ? show_w(hn.get_w(a[2])) : show_a(hn.get_a(a[2]))) + "\t" + h(a[3]);
        };
        hn.stop_after = stop;
        hn.pre();
        const u64 ok = hn.call(wide ? "EnumSystemLanguageGroupsW" : "EnumSystemLanguageGroupsA",
                               {kCallback, flags, lparam});
        const Row* r = o.find(wide ? "lgrpw_ret" : "lgrpa_ret", ret_key);
        ASSERT_NE(r, nullptr) << ret_key;
        EXPECT_EQ(ok, hx((*r)[2])) << ret_key;
        if (ret_key != "1" || !wide) EXPECT_EQ(hn.le(), hx((*r)[3])) << ret_key;
        if (r->size() > 4) EXPECT_EQ(hn.callbacks.size(), hx((*r)[4])) << ret_key;
        std::vector<std::string> got = hn.captured, want;
        for (const Row* q : o.all(wide ? "lgrpw" : "lgrpa")) {
            if (hx((*q)[1]) == lparam) want.push_back((*q)[1] + "\t" + (*q)[2] + "\t" + (*q)[3] + "\t" + (*q)[4] + "\t" + (*q)[5]);
        }
        EXPECT_EQ(got, want) << ret_key;
    };
    const u32 flags[] = {1, 2, 0, 3, 4, 0x80000000u};
    for (int i = 0; i < 6; ++i) check(true, flags[i], 0x100 + i, 0, h(flags[i]));
    check(true, 2, 0x200, 3, "stop3");
    check(false, 2, 0x300, 0, "2");
    check(false, 0, 0x301, 0, "0");
    hn.pre();
    EXPECT_EQ(hn.call("EnumSystemLanguageGroupsW", {0, 1, 0}), hx((*o.find("lgrpw_ret", "nullproc"))[2]));
    EXPECT_EQ(hn.le(), hx((*o.find("lgrpw_ret", "nullproc"))[3]));
    hn.pre();
    EXPECT_EQ(hn.call("EnumSystemLanguageGroupsA", {0, 1, 0}), hx((*o.find("lgrpa_ret", "nullproc"))[2]));
    EXPECT_EQ(hn.le(), hx((*o.find("lgrpa_ret", "nullproc"))[3]));
}

TEST_P(M1eKernel32Test, RestartSettingsWhenNothingRegistered) {
    const Oracle o = load(GetParam());
    Harness hn(x64());
    const u64 self = x64() ? ~0ull : 0xFFFFFFFFull;
    struct C { const char* key; u64 proc; GuestAddr buf, size, flags; u32 size_in; };
    for (const C& c : {C{"none", self, kBuf, kCell, kCell + 4, 64}, C{"none_null", self, 0, kCell, kCell + 4, 0},
                       C{"nullsize", self, kBuf, 0, kCell + 4, 64}, C{"nullproc", 0, kBuf, kCell, kCell + 4, 64},
                       C{"nullflags", self, kBuf, kCell, 0, 64}}) {
        const Row* r = o.find("getrestart", c.key);
        hn.wr32(kCell, c.size_in);
        hn.wr32(kCell + 4, 0x77);
        hn.pre();
        EXPECT_EQ(hn.call("GetApplicationRestartSettings", {c.proc, c.buf, c.size, c.flags}), hx((*r)[2])) << c.key;
        EXPECT_EQ(hn.le(), hx((*r)[3])) << c.key;
        if (c.size && r->size() > 4) EXPECT_EQ(hn.rd32(kCell), hx((*r)[4])) << c.key;
        if (c.flags && r->size() > 5) EXPECT_EQ(hn.rd32(kCell + 4), hx((*r)[5])) << c.key;
    }
    hn.pre();
    EXPECT_EQ(hn.call("UnregisterApplicationRestart", {}), hx((*o.find("unregrestart", "none"))[2]));
    EXPECT_EQ(hn.le(), hx((*o.find("unregrestart", "none"))[3]));
}

TEST_P(M1eKernel32Test, UserDefaultGeoName) {
    const Oracle o = load(GetParam());
    Harness hn(x64());
    const Row* full = o.find("~geoname", "full");
    hn.pre();
    const u64 need = hn.call("GetUserDefaultGeoName", {kBuf, 16});
    EXPECT_EQ(need, hx((*full)[2]));
    EXPECT_EQ(show_w(hn.get_w(kBuf)), (*full)[4]);
    EXPECT_EQ(hn.call("GetUserDefaultGeoName", {0, 0}) == need ? "1" : "0", (*o.find("geoname", "query"))[2]);
    for (const Row* r : o.all("geoname")) {
        if ((*r)[1] != "small") continue;
        const u64 size = need - hx((*r)[2]);
        (void)hn.memory.write_u16(kBuf, u'#');
        hn.pre();
        EXPECT_EQ(hn.call("GetUserDefaultGeoName", {kBuf, size}), hx((*r)[3]));
        EXPECT_EQ(hn.le(), hx((*r)[4]));
        EXPECT_EQ(hn.memory.read_u16(kBuf).value(), hx((*r)[5]));
    }
    hn.pre();
    EXPECT_EQ(hn.call("GetUserDefaultGeoName", {0, 16}), hx((*o.find("geoname", "nullbuf"))[2]));
    EXPECT_EQ(hn.le(), hx((*o.find("geoname", "nullbuf"))[3]));
    hn.pre();
    EXPECT_EQ(hn.call("GetUserDefaultGeoName", {kBuf, 0xFFFFFFFFull}), hx((*o.find("geoname", "negative"))[2]));
    EXPECT_EQ(hn.le(), hx((*o.find("geoname", "negative"))[3]));
}

TEST_P(M1eKernel32Test, ProcessCountersAndPageFiles) {
    const Oracle o = load(GetParam());
    Harness hn(x64());
    const u64 self = x64() ? ~0ull : 0xFFFFFFFFull;
    // Page files: the callback gets the context, cb, Reserved 0 and the name.
    const Row* pw = o.all("~pagefilew")[0];
    hn.callbacks.clear();
    hn.captured.clear();
    hn.capture = [&](const u64* a) {
        const u64 total = hn.rdptr(a[1] + 8), used = hn.rdptr(a[1] + 8 + (x64() ? 8 : 4)),
                  peak = hn.rdptr(a[1] + 8 + (x64() ? 16 : 8));
        return h(a[0]) + "\t" + h(hn.rd32(a[1])) + "\t" + h(hn.rd32(a[1] + 4)) + "\t" +
               (total >= used ? "1" : "0") + "\t" + (peak >= used ? "1" : "0") + "\t" + show_w(hn.get_w(a[2]));
    };
    EXPECT_EQ(hn.call("K32EnumPageFilesW", {kCallback, 0x1234}), 1u);
    for (const auto& c : hn.captured) {
        EXPECT_EQ(c, (*pw)[1] + "\t" + (*pw)[2] + "\t" + (*pw)[3] + "\t" + (*pw)[4] + "\t" + (*pw)[5] + "\t" + (*pw)[6]);
    }
    hn.captured.clear();
    hn.capture = [&](const u64* a) { return show_a(hn.get_a(a[2])); };
    EXPECT_EQ(hn.call("K32EnumPageFilesA", {kCallback, 0x4321}), 1u);
    for (const auto& c : hn.captured) EXPECT_EQ(c, (*o.all("~pagefilea")[0])[4]);
    hn.capture = nullptr;

    // Working set: length errors, then a page this test touched.
    const u32 ptr = x64() ? 8 : 4;
    for (const auto& [key, pv, cb] : std::vector<std::tuple<std::string, GuestAddr, u32>>{
             {"toosmall", kBuf, ptr - 1}, {"null0", 0, 0}}) {
        const Row* r = o.find("qws", key);
        hn.wr32(kBuf, 0x04030201);
        hn.pre();
        EXPECT_EQ(hn.call("K32QueryWorkingSet", {self, pv, cb}), hx((*r)[2])) << key;
        EXPECT_EQ(hn.le(), hx((*r)[3])) << key;
    }
    {
        const Row* r = o.find("qws", "nullproc");
        hn.pre();
        EXPECT_EQ(hn.call("K32QueryWorkingSet", {0, kBuf, 32}), hx((*r)[2]));
        EXPECT_EQ(hn.le(), hx((*r)[3]));
        r = o.find("~qws", "small");
        hn.pre();
        EXPECT_EQ(hn.call("K32QueryWorkingSet", {self, kBuf, 4 * ptr}), hx((*r)[2]));
        EXPECT_EQ(hn.le(), hx((*r)[3]));
    }
    // IO counters: one operation per request, bytes moved.
    std::filesystem::create_directories(hn.dir / "vprobe" / "m1e_tmp");
    const Handle f = hn.files.create_file("C:\\vprobe\\m1e_tmp\\io2.bin", 0xC0000000u, 0, 2, 0);
    ASSERT_NE(f, INVALID_HANDLE);
    auto counters = [&] {
        EXPECT_EQ(hn.call("GetProcessIoCounters", {self, kCell}), 1u);
        std::vector<u64> v;
        for (u32 i = 0; i < 6; ++i) v.push_back(hn.memory.read_u64(kCell + 8 * i).value());
        return v;
    };
    auto delta = [&](const char* key, auto&& op, usize skip) {
        const auto a = counters();
        op();
        const auto b = counters();
        const Row* r = o.find("io", key);
        for (usize i = 0; i < 6; ++i) EXPECT_EQ(b[i] - a[i], hx((*r)[2 + skip + i])) << key << i;
    };
    u32 n = 0;
    delta("write100", [&] { EXPECT_TRUE(hn.files.write_file(f, kBuf, 100, 0, &n)); }, 0);
    (void)hn.files.set_file_pointer64(f, 0, 0);
    delta("read60", [&] { EXPECT_TRUE(hn.files.read_file(f, kBuf, 60, 0, &n)); }, 0);
    delta("read_eof_partial", [&] { EXPECT_TRUE(hn.files.read_file(f, kBuf, 60, 0, &n)); }, 1);
    delta("read_at_eof", [&] { EXPECT_TRUE(hn.files.read_file(f, kBuf, 60, 0, &n)); }, 1);
    delta("write0", [&] { EXPECT_TRUE(hn.files.write_file(f, kBuf, 0, 0, &n)); }, 0);
    for (const auto& [key, proc] : std::vector<std::pair<std::string, u64>>{{"nullproc", 0}, {"badhandle", 0x1234}}) {
        const Row* r = o.find("io", key);
        hn.pre();
        EXPECT_EQ(hn.call("GetProcessIoCounters", {proc, kCell}), hx((*r)[2])) << key;
        EXPECT_EQ(hn.le(), hx((*r)[3])) << key;
    }
    (void)hn.handles.close(f);

    // Idle cycle time: sizes and errors.
    const u32 need = static_cast<u32>(hn.memory.read_u32(kCell).value_or(0) * 0);
    (void)need;
    hn.wr32(kCell, 0);
    EXPECT_EQ(hn.call("QueryIdleProcessorCycleTime", {kCell, 0}), hx((*o.find("idle", "query"))[2]));
    const u32 full = hn.rd32(kCell);
    EXPECT_GT(full, 0u);
    EXPECT_EQ(full % 8, 0u);
    struct I { const char* key; u32 len; };
    for (const I& c : {I{"one", 8}, I{"zero_withbuf", 0}, I{"oversize", full + 5}, I{"unaligned12", 12}}) {
        const Row* r = o.find("idle", c.key);
        hn.wr32(kCell, c.len);
        hn.pre();
        const u64 ok = hn.call("QueryIdleProcessorCycleTime", {kCell, kBuf});
        if (full > c.len || std::string(c.key) == "oversize") {
            EXPECT_EQ(ok, hx((*r)[2])) << c.key;
            EXPECT_EQ(hn.le(), hx((*r)[3])) << c.key;
        }
        EXPECT_EQ(hn.rd32(kCell), full) << c.key;
    }
    hn.wr32(kCell, 0x800);
    hn.pre();
    EXPECT_EQ(hn.call("QueryIdleProcessorCycleTimeEx", {1, kCell, kBuf}), hx((*o.find("idleex", "group1"))[2]));
    EXPECT_EQ(hn.le(), hx((*o.find("idleex", "group1"))[3]));
    EXPECT_EQ(hn.rd32(kCell), hx((*o.find("idleex", "group1"))[4]));
}

TEST_P(M1eKernel32Test, OpenFileEraHfileCalls) {
    const Oracle o = load(GetParam());
    Harness hn(x64());
    const std::string p = "C:\\vprobe\\m1e_tmp\\lf.bin";
    hn.put_a(kStr, p);
    hn.pre();
    const u64 hf = hn.call("_lcreat", {kStr, 0});
    EXPECT_NE(hf, 0xFFFFFFFFu);
    hn.put_a(kStr2, "hello world");
    hn.pre();
    EXPECT_EQ(hn.call("_lwrite", {hf, kStr2, 11}), hx((*o.find("lwrite", "11"))[2]));
    EXPECT_EQ(hn.le(), hx((*o.find("lwrite", "11"))[3]));
    hn.put_a(kStr2, "ABCDEF");
    EXPECT_EQ(hn.call("_hwrite", {hf, kStr2, 6}), hx((*o.find("hwrite", "6"))[2]));
    hn.call("_llseek", {hf, 4, 0});
    hn.pre();
    EXPECT_EQ(hn.call("_lwrite", {hf, kStr2, 0}), hx((*o.find("lwrite", "truncate0"))[2]));
    EXPECT_EQ(*hn.files.get_file_size64(static_cast<Handle>(hf)), hx((*o.find("lwrite", "truncate0"))[4]));
    hn.call("_llseek", {hf, 2, 0});
    EXPECT_EQ(hn.call("_hwrite", {hf, kStr2, 0}), hx((*o.find("hwrite", "truncate0"))[2]));
    EXPECT_EQ(*hn.files.get_file_size64(static_cast<Handle>(hf)), hx((*o.find("hwrite", "truncate0"))[4]));
    hn.pre();
    EXPECT_EQ(hn.call("_lwrite", {hf, 0, 3}), hx((*o.find("lwrite", "nullbuf"))[2]));
    EXPECT_EQ(hn.le(), hx((*o.find("lwrite", "nullbuf"))[3]));
    // The HFILE is a Win32 handle.
    hn.put_a(kStr2, "zz");
    u32 w = 0;
    EXPECT_TRUE(hn.files.write_file(static_cast<Handle>(hf), kStr2, 2, 0, &w));
    EXPECT_EQ(hn.call("_lclose", {hf}), 0u);
    std::ifstream in(hn.dir / "vprobe" / "m1e_tmp" / "lf.bin");
    std::string content((std::istreambuf_iterator<char>(in)), {});
    EXPECT_EQ(show_a(content), (*o.find("lfile", "content"))[3]);

    // _lopen modes, _lread, _llseek, _hread, _lclose.
    {
        std::ofstream(hn.dir / "vprobe" / "m1e_tmp" / "lf.bin") << "0123456789";
    }
    for (const Row* r : o.all("lopen")) {
        if ((*r)[1] == "missing") continue;
        const u32 mode = static_cast<u32>(hx((*r)[1]));
        hn.pre();
        const u64 lh = hn.call("_lopen", {kStr, mode});
        EXPECT_EQ(lh != 0xFFFFFFFFu ? "1" : "0", (*r)[2]) << mode;
        hn.pre();
        EXPECT_EQ(hn.call("_lread", {lh, kBuf, 3}), hx((*r)[4])) << mode;
        EXPECT_EQ(hn.le(), hx((*r)[5])) << mode;
        hn.put_a(kStr2, "w");
        hn.pre();
        EXPECT_EQ(hn.call("_lwrite", {lh, kStr2, 1}), hx((*r)[6])) << mode;
        EXPECT_EQ(hn.le(), hx((*r)[7])) << mode;
        const Handle o1 = hn.files.create_file(p, 0x80000000u, 3, 3, 0);
        const Handle o2 = hn.files.create_file(p, 0x40000000u, 3, 3, 0);
        EXPECT_EQ(o1 != INVALID_HANDLE ? "1" : "0", (*r)[8]) << mode;
        EXPECT_EQ(o2 != INVALID_HANDLE ? "1" : "0", (*r)[9]) << mode;
        if (o1 != INVALID_HANDLE) (void)hn.handles.close(o1);
        if (o2 != INVALID_HANDLE) (void)hn.handles.close(o2);
        hn.call("_lclose", {lh});
    }
    const u64 lh = hn.call("_lopen", {kStr, 2});
    struct S { const char* key; i32 off; u32 origin; };
    for (const S& s : {S{"begin3", 3, 0}, S{"cur2", 2, 1}, S{"endm1", -1, 2}, S{"negative", -20, 0},
                       S{"origin3", 0, 3}, S{"past_end", 100, 0}}) {
        const Row* r = o.find("llseek", s.key);
        hn.pre();
        EXPECT_EQ(hn.call("_llseek", {lh, static_cast<u32>(s.off), s.origin}), hx((*r)[2])) << s.key;
        EXPECT_EQ(hn.le(), hx((*r)[3])) << s.key;
    }
    hn.pre();
    EXPECT_EQ(hn.call("_lread", {lh, kBuf, 4}), hx((*o.find("lread", "at_past_end"))[2]));
    hn.call("_llseek", {lh, 0, 0});
    EXPECT_EQ(hn.call("_lread", {lh, kBuf, 0}), hx((*o.find("lread", "zero"))[2]));
    hn.pre();
    EXPECT_EQ(hn.call("_lread", {lh, 0, 3}), hx((*o.find("lread", "nullbuf"))[2]));
    EXPECT_EQ(hn.le(), hx((*o.find("lread", "nullbuf"))[3]));
    for (u32 i = 0; i < 16; ++i) (void)hn.memory.write_u8(kBuf + i, 0);
    EXPECT_EQ(hn.call("_hread", {lh, kBuf, 15}), hx((*o.find("hread", "15"))[2]));
    hn.pre();
    EXPECT_EQ(hn.call("_lclose", {lh}), hx((*o.find("lclose", "open"))[2]));
    hn.pre();
    EXPECT_EQ(hn.call("_lclose", {lh}), hx((*o.find("lclose", "again"))[2]));
    EXPECT_EQ(hn.le(), hx((*o.find("lclose", "again"))[3]));
    hn.pre();
    EXPECT_EQ(hn.call("_lclose", {0xFFFFFFFFu}), hx((*o.find("lclose", "bad"))[2]));
    hn.put_a(kStr, "C:\\vprobe\\m1e_tmp\\nosuch.bin");
    hn.pre();
    EXPECT_EQ(hn.call("_lopen", {kStr, 0}), hx((*o.find("lopen", "missing"))[2]));
    EXPECT_EQ(hn.le(), hx((*o.find("lopen", "missing"))[3]));
    // _lcreat attributes.
    for (const Row* r : o.all("lcreat")) {
        if ((*r)[1] != "attr") continue;
        const u32 attr = static_cast<u32>(hx((*r)[2]));
        hn.put_a(kStr, "C:\\vprobe\\m1e_tmp\\la.bin");
        std::filesystem::remove(hn.dir / "vprobe" / "m1e_tmp" / "la.bin");
        const u64 c = hn.call("_lcreat", {kStr, attr});
        EXPECT_EQ(c != 0xFFFFFFFFu ? "1" : "0", (*r)[3]) << attr;
        hn.put_a(kStr2, "x");
        EXPECT_EQ(hn.call("_lwrite", {c, kStr2, 1}), hx((*r)[6])) << attr;
        hn.call("_lclose", {c});
        std::filesystem::permissions(hn.dir / "vprobe" / "m1e_tmp" / "la.bin",
                                     std::filesystem::perms::owner_all, std::filesystem::perm_options::add);
    }
    hn.put_a(kStr, "C:\\vprobe\\nodir\\x.bin");
    hn.pre();
    EXPECT_EQ(hn.call("_lcreat", {kStr, 0}), hx((*o.find("lcreat", "nodir"))[2]));
    EXPECT_EQ(hn.le(), hx((*o.find("lcreat", "nodir"))[3]));
    hn.pre();
    EXPECT_EQ(hn.call("_lcreat", {0, 0}), hx((*o.find("lcreat", "null"))[2]));
    EXPECT_EQ(hn.le(), hx((*o.find("lcreat", "null"))[3]));
    hn.pre();
    EXPECT_EQ(hn.call("_lwrite", {0, kStr2, 1}), hx((*o.find("lwrite", "nullhandle"))[2]));
    EXPECT_EQ(hn.le(), hx((*o.find("lwrite", "nullhandle"))[3]));
}

TEST_P(M1eKernel32Test, ConsoleScreenBuffers) {
    const Oracle o = load(GetParam());
    Harness hn(x64());
    const u64 out = hn.console.console_output_handle(false);
    const u64 in = hn.console.console_input_handle();
    hn.console.set_text_attributes(0x1e);
    hn.console.set_cursor_position(3, 4);
    const u64 invalid = x64() ? ~0ull : 0xFFFFFFFFull;
    auto create = [&](u32 access, u32 share, u32 flags) {
        hn.call("CreateConsoleScreenBuffer", {access, share, 0, flags, 0});
        return hn.ptr_ret();
    };
    struct C { u32 access, share, flags; };
    const std::vector<C> cc = {{0xC0000000u, 0, 1}, {0xC0000000u, 3, 1}, {0x40000000u, 0, 1},
                               {0x80000000u, 0, 1}, {0, 0, 1}, {0xC0000000u, 0, 0}, {0xC0000000u, 0, 4},
                               {0x10000000u, 0, 1}, {0x12345678u, 0, 1}, {0xC0000000u, 0x10, 1}};
    for (usize i = 0; i < cc.size(); ++i) {
        const Row* r = o.find("ccsb", std::to_string(i));
        hn.pre();
        const u64 b = create(cc[i].access, cc[i].share, cc[i].flags);
        EXPECT_EQ(b != invalid ? "1" : "0", (*r)[2]) << i;
        EXPECT_EQ(hn.le(), hx((*r)[3])) << i;
        if (b != invalid) {
            hn.wr32(kCell, 0xDEADBEEF);
            const u64 ok = hn.call("GetConsoleMode", {b, kCell});
            EXPECT_EQ(ok, hx((*r)[4])) << i;
            if (ok) EXPECT_EQ(hn.rd32(kCell), hx((*r)[5])) << i;
            (void)hn.handles.close(static_cast<Handle>(b));
        }
    }
    const u64 nb = create(0xC0000000u, 3, 1);
    ASSERT_NE(nb, invalid);
    {
        const Row* r = o.all("~sbi_new")[0];
        EXPECT_EQ(hn.call("GetConsoleScreenBufferInfo", {nb, kBuf}), 1u);
        for (u32 i = 0; i < 11; ++i) EXPECT_EQ(hn.memory.read_u16(kBuf + 2 * i).value(), hx((*r)[3 + i])) << i;
        r = o.all("cursorinfo_new")[0];
        EXPECT_EQ(hn.call("GetConsoleCursorInfo", {nb, kCell}), hx((*r)[1]));
        EXPECT_EQ(hn.rd32(kCell), hx((*r)[3]));
        EXPECT_EQ(hn.rd32(kCell + 4), hx((*r)[4]));
    }
    hn.call("SetConsoleCursorPosition", {nb, 5u | (6u << 16)});
    hn.put_w(kStr, u"ab");
    hn.pre();
    EXPECT_EQ(hn.call("WriteConsoleW", {nb, kStr, 2, kCell, 0}), hx((*o.all("writeconsole_new")[0])[1]));
    EXPECT_EQ(hn.rd32(kCell), hx((*o.all("writeconsole_new")[0])[3]));
    {
        const Row* r = o.all("~sbi_new_after")[0];
        EXPECT_EQ(hn.call("GetConsoleScreenBufferInfo", {nb, kBuf}), 1u);
        EXPECT_EQ(hn.memory.read_u16(kBuf + 4).value(), hx((*r)[5]));
        EXPECT_EQ(hn.memory.read_u16(kBuf + 6).value(), hx((*r)[6]));
    }
    const std::vector<std::pair<std::string, u64>> ac = {{"new", nb}, {"same", nb}, {"conout", out}, {"conin", in},
                                                         {"null", 0}, {"invalid", invalid}, {"bogus", 0x1234}};
    for (const auto& [key, hd] : ac) {
        const Row* r = o.find("scasb", key);
        hn.pre();
        EXPECT_EQ(hn.call("SetConsoleActiveScreenBuffer", {hd}), hx((*r)[2])) << key;
        EXPECT_EQ(hn.le(), hx((*r)[3])) << key;
    }
    // CONOUT$ names the active buffer.
    hn.call("SetConsoleActiveScreenBuffer", {nb});
    EXPECT_EQ(hn.console.active_screen_buffer_handle(), static_cast<Handle>(nb));
    hn.call("SetConsoleActiveScreenBuffer", {out});

    // WriteConsoleOutputW cases, then the 6x5 read-back.
    for (u32 i = 0; i < 12; ++i) {
        (void)hn.memory.write_u16(kBuf2 + 4 * i, static_cast<u16>(u'A' + i));
        (void)hn.memory.write_u16(kBuf2 + 4 * i + 2, static_cast<u16>(0x10 + i));
    }
    struct W { i16 bx, by, cx, cy, l, t, r, b; };
    const std::vector<W> wc = {{4, 3, 0, 0, 1, 1, 4, 3}, {4, 3, 1, 1, 10, 10, 12, 11}, {4, 3, 0, 0, 78, 0, 81, 2},
                               {4, 3, 0, 0, -2, -1, 1, 1}, {4, 3, 3, 2, 0, 0, 3, 2}, {4, 3, 4, 0, 0, 0, 3, 2},
                               {4, 3, 0, 0, 5, 5, 4, 5}, {4, 3, 0, 0, 5, 5, 5, 4}, {4, 3, 0, 0, 100, 0, 103, 2},
                               {0, 0, 0, 0, 0, 0, 3, 2}, {4, 3, 0, 0, 0, 299, 3, 301}};
    auto pack = [](i16 x, i16 y) { return static_cast<u64>(static_cast<u16>(x)) | (static_cast<u64>(static_cast<u16>(y)) << 16); };
    auto put_rect = [&](i16 l, i16 t, i16 r, i16 b) {
        (void)hn.memory.write_u16(kCell, static_cast<u16>(l)); (void)hn.memory.write_u16(kCell + 2, static_cast<u16>(t));
        (void)hn.memory.write_u16(kCell + 4, static_cast<u16>(r)); (void)hn.memory.write_u16(kCell + 6, static_cast<u16>(b));
    };
    auto rect = [&] {
        std::string s;
        for (u32 i = 0; i < 4; ++i) s += std::to_string(static_cast<i16>(hn.memory.read_u16(kCell + 2 * i).value())) + (i < 3 ? "," : "");
        return s;
    };
    auto want_rect = [](const Row& r, usize at) { return r[at] + "," + r[at + 1] + "," + r[at + 2] + "," + r[at + 3]; };
    for (usize i = 0; i < wc.size(); ++i) {
        const Row* r = o.find("wcow", std::to_string(i));
        put_rect(wc[i].l, wc[i].t, wc[i].r, wc[i].b);
        hn.pre();
        EXPECT_EQ(hn.call("WriteConsoleOutputW", {nb, kBuf2, pack(wc[i].bx, wc[i].by), pack(wc[i].cx, wc[i].cy), kCell}),
                  hx((*r)[2])) << i;
        EXPECT_EQ(hn.le(), hx((*r)[3])) << i;
        EXPECT_EQ(rect(), want_rect(*r, 4)) << i;
    }
    {
        const Row* r = o.find("rcow", "grid");
        for (u32 i = 0; i < 30; ++i) hn.wr32(kBuf + 4 * i, 0xEEEEEEEE);
        put_rect(0, 0, 5, 4);
        EXPECT_EQ(hn.call("ReadConsoleOutputW", {nb, kBuf, pack(6, 5), pack(0, 0), kCell}), hx((*r)[2]));
        EXPECT_EQ(rect(), want_rect(*r, 4));
        for (u32 i = 0; i < 30; ++i) {
            char b[16];
            std::snprintf(b, sizeof b, "%04x:%04x", hn.memory.read_u16(kBuf + 4 * i).value(),
                          hn.memory.read_u16(kBuf + 4 * i + 2).value());
            EXPECT_EQ(b, (*r)[8 + i]) << i;
        }
        r = o.find("rcow", "clip");
        for (u32 i = 0; i < 6; ++i) hn.wr32(kBuf + 4 * i, 0xEEEEEEEE);
        put_rect(77, 0, 82, 0);
        EXPECT_EQ(hn.call("ReadConsoleOutputW", {nb, kBuf, pack(6, 1), pack(0, 0), kCell}), hx((*r)[2]));
        EXPECT_EQ(rect(), want_rect(*r, 4));
        for (u32 i = 0; i < 6; ++i) {
            char b[16];
            std::snprintf(b, sizeof b, "%04x:%04x", hn.memory.read_u16(kBuf + 4 * i).value(),
                          hn.memory.read_u16(kBuf + 4 * i + 2).value());
            EXPECT_EQ(b, (*r)[8 + i]) << i;
        }
        r = o.find("rcow", "inverted");
        put_rect(5, 5, 4, 5);
        hn.pre();
        EXPECT_EQ(hn.call("ReadConsoleOutputW", {nb, kBuf, pack(6, 1), pack(0, 0), kCell}), hx((*r)[2]));
        EXPECT_EQ(hn.le(), hx((*r)[3]));
        EXPECT_EQ(rect(), want_rect(*r, 4));
        r = o.find("rcow", "conin");
        put_rect(0, 0, 1, 0);
        hn.pre();
        EXPECT_EQ(hn.call("ReadConsoleOutputW", {in, kBuf, pack(6, 1), pack(0, 0), kCell}), hx((*r)[2]));
        EXPECT_EQ(hn.le(), hx((*r)[3]));
    }
    {
        // A / W through code page 437.
        const u8 ach[4] = {'x', 0x82, 0xdb, 0};
        for (u32 i = 0; i < 4; ++i) { (void)hn.memory.write_u16(kBuf2 + 4 * i, ach[i]); (void)hn.memory.write_u16(kBuf2 + 4 * i + 2, 7); }
        const Row* r = o.find("wcoa", "437");
        put_rect(0, 20, 3, 20);
        EXPECT_EQ(hn.call("WriteConsoleOutputA", {nb, kBuf2, pack(4, 1), pack(0, 0), kCell}), hx((*r)[2]));
        EXPECT_EQ(rect(), want_rect(*r, 4));
        put_rect(0, 20, 3, 20);
        hn.call("ReadConsoleOutputW", {nb, kBuf, pack(4, 1), pack(0, 0), kCell});
        r = o.find("rcow", "after_wcoa");
        for (u32 i = 0; i < 4; ++i) EXPECT_EQ(hn.memory.read_u16(kBuf + 4 * i).value(), hx((*r)[2 + i])) << i;
        const u16 wch[3] = {0x00e9, 0x4e2d, 0x2588};
        for (u32 i = 0; i < 3; ++i) { (void)hn.memory.write_u16(kBuf2 + 4 * i, wch[i]); (void)hn.memory.write_u16(kBuf2 + 4 * i + 2, 7); }
        put_rect(0, 21, 2, 21);
        hn.call("WriteConsoleOutputW", {nb, kBuf2, pack(3, 1), pack(0, 0), kCell});
        for (u32 i = 0; i < 3; ++i) hn.wr32(kBuf + 4 * i, 0xEEEEEEEE);
        put_rect(0, 21, 2, 21);
        r = o.find("rcoa", "437");
        EXPECT_EQ(hn.call("ReadConsoleOutputA", {nb, kBuf, pack(3, 1), pack(0, 0), kCell}), hx((*r)[2]));
        for (u32 i = 0; i < 3; ++i) EXPECT_EQ(hn.memory.read_u16(kBuf + 4 * i).value(), hx((*r)[4 + i])) << i;
    }
    {
        put_rect(0, 0, 0, 0);
        for (const auto& [key, hd] : std::vector<std::pair<std::string, u64>>{{"conin", in}, {"null", 0}}) {
            const Row* r = o.find("wcow", key);
            hn.pre();
            EXPECT_EQ(hn.call("WriteConsoleOutputW", {hd, kBuf2, pack(1, 1), pack(0, 0), kCell}), hx((*r)[2])) << key;
            EXPECT_EQ(hn.le(), hx((*r)[3])) << key;
        }
        const u64 ro = create(0x80000000u, 3, 1);
        const Row* r = o.find("wcow", "readonly");
        hn.pre();
        EXPECT_EQ(hn.call("WriteConsoleOutputW", {ro, kBuf2, pack(1, 1), pack(0, 0), kCell}), hx((*r)[2]));
        EXPECT_EQ(hn.le(), hx((*r)[3]));
        r = o.find("rcow", "readonly");
        hn.pre();
        EXPECT_EQ(hn.call("ReadConsoleOutputW", {ro, kBuf, pack(1, 1), pack(0, 0), kCell}), hx((*r)[2]));
        EXPECT_EQ(hn.le(), hx((*r)[3]));
        (void)hn.handles.close(static_cast<Handle>(ro));
        const u64 wo = create(0x40000000u, 3, 1);
        r = o.find("rcow", "writeonly");
        hn.pre();
        EXPECT_EQ(hn.call("ReadConsoleOutputW", {wo, kBuf, pack(1, 1), pack(0, 0), kCell}), hx((*r)[2]));
        EXPECT_EQ(hn.le(), hx((*r)[3]));
        (void)hn.handles.close(static_cast<Handle>(wo));
    }
    // Closing the active buffer's last handle makes the original active.
    hn.call("SetConsoleActiveScreenBuffer", {nb});
    EXPECT_TRUE(hn.handles.close(static_cast<Handle>(nb)));
    EXPECT_EQ(hn.console.active_screen_buffer_handle(), static_cast<Handle>(out));
}

INSTANTIATE_TEST_SUITE_P(BothAbis, M1eKernel32Test, ::testing::Values(32, 64),
                         [](const auto& info) { return "x" + std::to_string(info.param); });

}  // namespace
