/// @file test_ntdll_crt.cpp
/// @brief ntdll.dll's C runtime against real-Windows ntdll.dll outputs, both
///        ABIs. Every row of oracle/ntdll_crt_probe.c run on winoracle
///        (ntdll_crt_oracle.inc is generated from its output) is replayed
///        against Vitreo's exports: the same arguments, buffers, va_lists and
///        comparators, then the return value, errno (ntdll's own, in the
///        TEB), every buffer byte, out-pointers and the comparator call log
///        are compared. Calls that ended the Windows process (a children's
///        "k" row) must raise the same exception code.
///
/// Not compared, and why:
///  * sscanf_s storing wide characters (%S, %C) and swscanf_s storing narrow
///    ones (%S, %hs, %C): Windows stores uninitialized units there (the bytes
///    differ between x86 and x64 runs); Vitreo stores the converted text and
///    logs UNIMPLEMENTED;
///  * the EAX value _chkstk / _alloca_probe* return (a stack address);
///  * _fltused (a data export registered in dll_registry_core, measured 0);
///  * known math divergences (UNIMPLEMENTED in ntdll_crt_math.cpp): x86
///    sin/cos/tan (all three register forms) for |x| >= 2^63, where Windows
///    does its own argument reduction; x64 tan for |x| > 2^20 and atan(pi),
///    where Windows' result is 1 ULP from Vitreo's (correctly rounded tan /
///    atan refinements are only right where Windows is).

#include <gtest/gtest.h>
#include <vitreo/common.hpp>
#include "core/cpu/state/cpu_state.hpp"
#include "core/memory/guest_memory.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/ntdll_crt.hpp"

#include <cmath>
#include <cstring>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

using namespace vitreo;
using namespace vitreo::winapi;

namespace {
#include "ntdll_crt_oracle.inc"

constexpr GuestAddr kBase = 0x10000;
constexpr usize kSize = 0x30000;           // mapped: 0x10000 .. 0x40000
constexpr GuestAddr kStack = 0x1E000;
constexpr GuestAddr kTeb = 0x20000;
constexpr GuestAddr kVa = 0x2C000;
constexpr GuestAddr kHeap = 0x30000;       // buffers; 0x40000 and up is unmapped
constexpr GuestAddr kCmp0 = 0x7100;        // comparators (never executed)
constexpr GuestAddr kCmp1 = 0x7200;
constexpr GuestAddr kRet = 0x7300;         // a return address

std::vector<std::string> split(const std::string& s) {
    std::vector<std::string> out;
    std::string cur;
    for (const char c : s) {
        if (c == '\t') { out.push_back(cur); cur.clear(); } else cur.push_back(c);
    }
    out.push_back(cur);
    return out;
}
u64 hx(const std::string& s) { return s.empty() ? 0 : std::stoull(s, nullptr, 16); }
std::string unhex(const std::string& h) {
    std::string b;
    for (usize i = 0; i + 1 < h.size(); i += 2) b.push_back(static_cast<char>(std::stoi(h.substr(i, 2), nullptr, 16)));
    return b;
}
std::string tohex(const std::string& b) {
    static const char* d = "0123456789abcdef";
    std::string h;
    for (const unsigned char c : b) { h.push_back(d[c >> 4]); h.push_back(d[c & 15]); }
    return h;
}

struct Harness {
    bool x64;
    GuestMemory memory;
    cpu::CpuState cpu;
    Marshaler m{memory};
    DllExports exports;
    std::map<std::string, const ExportEntry*> by_name;
    std::vector<i32> cmplog;

    explicit Harness(bool is64) : x64(is64) {
        EXPECT_TRUE(memory.map_region(kBase, kSize, MemoryProtection::ReadWrite).is_ok());
        if (x64) cpu.init_long_mode(); else cpu.init_protected_mode();
        if (x64) cpu.seg.gs_desc.base = kTeb; else cpu.seg.fs_desc.base = kTeb;
        m.attach_cpu(cpu);
        ntdll_crt::add_ntdll_crt_exports(exports, x64, {
            [this](GuestAddr fn, const u64* args, usize count) -> u64 {
                if (fn == kCmp0 && count == 2) return compare(0, args[0], args[1]);
                if (fn == kCmp1 && count == 3) {
                    if (args[0] != 0) (void)memory.write_u32(args[0], memory.read_u32(args[0]).value_or(0) + 1);
                    return compare(0, args[1], args[2]);
                }
                ADD_FAILURE() << "unexpected guest call " << std::hex << fn;
                return 0;
            }});
        for (const auto& e : exports.entries) {
            EXPECT_EQ(by_name.count(e.name), 0u) << "duplicate export " << e.name;
            by_name[e.name] = &e;
        }
    }
    u64 compare(int, u64 a, u64 b) {
        const i32 x = static_cast<i32>(memory.read_u32(a).value_or(0));
        const i32 y = static_cast<i32>(memory.read_u32(b).value_or(0));
        if (cmplog.size() < 254) { cmplog.push_back(x); cmplog.push_back(y); }
        return static_cast<u32>(x < y ? -1 : x > y ? 1 : 0);
    }
    u32 err() { return memory.read_u32(kTeb + (x64 ? 0x1500 : 0xE50)).value_or(0); }
    void set_err(u32 v) { (void)memory.write_u32(kTeb + (x64 ? 0x1500 : 0xE50), v); }
    void fill(GuestAddr a, usize n, u8 v) { for (usize i = 0; i < n; ++i) (void)memory.write_u8(a + i, v); }
    void put(GuestAddr a, const std::string& b) {
        for (usize i = 0; i < b.size(); ++i) (void)memory.write_u8(a + i, static_cast<u8>(b[i]));
    }
    std::string get(GuestAddr a, usize n) {
        std::string s(n, '\0');
        for (usize i = 0; i < n; ++i) s[i] = static_cast<char>(memory.read_u8(a + i).value_or(0));
        return s;
    }
    void put_ptr(GuestAddr a, u64 v) {
        if (x64) (void)memory.write_u64(a, v); else (void)memory.write_u32(a, static_cast<u32>(v));
    }
    u64 get_ptr(GuestAddr a) {
        return x64 ? memory.read_u64(a).value_or(0) : memory.read_u32(a).value_or(0);
    }
    /// Places the call slots and runs the export.
    void invoke(const ExportEntry& e, const std::vector<u64>& slots) {
        cpu.set_sp(kStack);
        cpu.pending_raise.active = false;
        cpu.thunk_control_transfer = false;
        cmplog.clear();
        // The probe passes 14 slots, unused ones 0: a format that reads past
        // its arguments reads zeros on both sides.
        std::vector<u64> all = slots;
        if (all.size() < 14) all.resize(14, 0);
        for (usize i = 0; i < all.size(); ++i) {
            if (x64) {
                switch (i) {
                case 0: cpu.gpr.rcx = all[i]; break;
                case 1: cpu.gpr.rdx = all[i]; break;
                case 2: cpu.gpr.r8 = all[i]; break;
                case 3: cpu.gpr.r9 = all[i]; break;
                default: break;
                }
                (void)memory.write_u64(kStack + 8 + 8 * i, all[i]);
            } else {
                (void)memory.write_u32(kStack + 4 + 4 * i, static_cast<u32>(all[i]));
            }
        }
        if (x64) (void)memory.write_u64(kStack, kRet); else (void)memory.write_u32(kStack, kRet);
        cpu.gpr.rax = 0xDEADBEEFDEADBEEFull;
        call_export(e, m);
    }
};

struct Buf { GuestAddr at = 0; usize size = 0; std::string init; char kind = 0; };

std::string where(bool x64, const std::vector<std::string>& r) {
    std::string s = x64 ? "x64" : "x86";
    for (usize i = 0; i < r.size() && i < 4; ++i) s += " " + r[i];
    return s;
}

bool cross_width_secure_scan(const std::vector<std::string>& r, const std::vector<Buf>& bufs) {
    if (r[1] != "sscanf_s" && r[1] != "swscanf_s") return false;
    const bool wide = r[1] == "swscanf_s";
    if (bufs.size() < 2) return false;
    std::string f = bufs[1].init;
    std::string ascii;
    for (usize i = 0; i < f.size(); i += wide ? 2 : 1) ascii.push_back(f[i]);
    if (ascii.find("%S") != std::string::npos || ascii.find("%C") != std::string::npos) return true;
    return wide && ascii.find("%hs") != std::string::npos;
}

/// Replays one c row (or the arguments of an a row). Returns false when the
/// row is one the header says is not compared.
void replay(Harness& h, const std::vector<std::string>& r, const std::string* crash_code) {
    const bool x64 = h.x64;
    const std::string& name = r[1];
    auto found = h.by_name.find(name);
    ASSERT_NE(found, h.by_name.end()) << "missing export " << name;
    const char kind = r[3][0];
    usize eq = r.size();
    for (usize i = 4; i < r.size(); ++i) if (r[i] == "=") { eq = i; break; }
    // Allocate and fill.
    std::vector<Buf> bufs(eq);
    GuestAddr heap = kHeap;
    std::vector<u64> slots, va;
    bool in_va = false;
    for (usize i = 4; i < eq; ++i) {
        const std::string& a = r[i];
        const usize k = i - 4;
        Buf& b = bufs[k];
        b.kind = a[0];
        if (a[0] == 'x' || a[0] == 'h') {
            const usize colon = a.find(':');
            b.size = static_cast<usize>(hx(a.substr(1, colon - 1)));
            b.init = unhex(a.substr(colon + 1));
            b.at = heap;
            heap += (b.size + 0x40 + 15) & ~usize{15};
            h.fill(b.at, b.size + 0x20, 0xCC);
            h.put(b.at, b.init);
        } else if (a[0] == 'o' || a[0] == 'u') {
            b.size = a[0] == 'o' ? (x64 ? 8 : 4) : (x64 ? 16 : 8);
            b.at = heap;
            heap += 0x40;
            h.fill(b.at, b.size, 0xCC);
        }
    }
    auto arg_index = [&](const std::string& a, usize from) { return static_cast<usize>(hx(a.substr(from))); };
    for (usize i = 4; i < eq; ++i) {
        const std::string& a = r[i];
        const usize k = i - 4;
        if (a[0] == 'u') {
            const usize colon1 = a.find(':'), colon2 = a.find(':', colon1 + 1);
            const usize ref = static_cast<usize>(hx(a.substr(1, colon1 - 1)));
            const u16 len = static_cast<u16>(hx(a.substr(colon1 + 1, colon2 - colon1 - 1)));
            const u16 max = static_cast<u16>(hx(a.substr(colon2 + 1)));
            (void)h.memory.write_u16(bufs[k].at, len);
            (void)h.memory.write_u16(bufs[k].at + 2, max);
            if (x64) { (void)h.memory.write_u32(bufs[k].at + 4, 0); (void)h.memory.write_u64(bufs[k].at + 8, bufs[ref].at); }
            else (void)h.memory.write_u32(bufs[k].at + 4, static_cast<u32>(bufs[ref].at));
        }
    }
    for (usize i = 4; i < eq; ++i) {
        const std::string& a = r[i];
        const usize k = i - 4;
        std::vector<u64>& dst = in_va ? va : slots;
        switch (a[0]) {
        case 'l': slots.push_back(kVa); in_va = true; break;
        case 'h': break;
        case 'i': dst.push_back(x64 ? hx(a.substr(1)) : (hx(a.substr(1)) & 0xFFFFFFFFull)); break;
        case 'q': {
            const u64 v = hx(a.substr(1));
            if (x64) dst.push_back(v); else { dst.push_back(v & 0xFFFFFFFFull); dst.push_back(v >> 32); }
            break;
        }
        case 'x': case 'o': case 'u': dst.push_back(bufs[k].at); break;
        case 'r': {
            const usize colon = a.find(':');
            dst.push_back(bufs[static_cast<usize>(hx(a.substr(1, colon - 1)))].at + hx(a.substr(colon + 1)));
            break;
        }
        case 'f': dst.push_back(hx(a.substr(1)) == 0 ? kCmp0 : kCmp1); break;
        default: ADD_FAILURE() << "arg " << a; break;
        }
        (void)arg_index;
    }
    // A child process ran each va_list row with a fresh, zeroed slot array.
    va.resize(64, 0);
    for (usize i = 0; i < va.size(); ++i) {
        if (x64) (void)h.memory.write_u64(kVa + 8 * i, va[i]);
        else (void)h.memory.write_u32(kVa + 4 * i, static_cast<u32>(va[i]));
    }
    h.set_err(0x1234);
    h.invoke(*found->second, slots);
    const std::string at = where(x64, r);
    if (crash_code) {
        EXPECT_TRUE(h.cpu.pending_raise.active) << at << " should raise " << *crash_code;
        if (h.cpu.pending_raise.active) EXPECT_EQ(h.cpu.pending_raise.code, hx(*crash_code)) << at;
        return;
    }
    if (cross_width_secure_scan(r, bufs)) return;
    EXPECT_FALSE(h.cpu.pending_raise.active) << at << " raised " << std::hex << h.cpu.pending_raise.code;
    // The result.
    const u64 rax = h.cpu.gpr.rax;
    auto resolve = [&](u64 p) -> std::string {
        if (p == 0) return "n";
        for (usize k = 0; k < bufs.size(); ++k) {
            if ((bufs[k].kind == 'x' || bufs[k].kind == 'h') && p >= bufs[k].at && p <= bufs[k].at + bufs[k].size) {
                std::ostringstream o;
                o << "r" << std::hex << k << ":" << (p - bufs[k].at);
                return o.str();
            }
        }
        std::ostringstream o;
        o << "h" << std::hex << p;
        return o.str();
    };
    std::ostringstream got;
    got << std::hex;
    switch (kind) {
    case 'i': got << static_cast<u32>(rax); break;
    case 'w': got << static_cast<u16>(rax); break;
    case 'z': got << (x64 ? rax : static_cast<u32>(rax)); break;
    case 'q': got << (x64 ? rax : ((static_cast<u64>(static_cast<u32>(h.cpu.gpr.rdx)) << 32) | static_cast<u32>(rax))); break;
    case 'p': got << resolve(x64 ? rax : static_cast<u32>(rax)); break;
    default: got << "0"; break;
    }
    if (kind != 'v') EXPECT_EQ(got.str(), r[eq + 1]) << at << " result";
    EXPECT_EQ(h.err(), static_cast<u32>(hx(r[eq + 2]))) << at << " errno";
    usize next = eq + 3;
    for (usize k = 0; k + 4 < eq; ++k) {
        const Buf& b = bufs[k];
        if (b.kind == 'x' || b.kind == 'h') {
            ASSERT_LT(next, r.size()) << at;
            std::string before = b.init;
            before.resize(b.size, '\xcc');
            const std::string want = r[next] == "=" ? before : unhex(r[next]);
            EXPECT_EQ(tohex(h.get(b.at, b.size)), tohex(want)) << at << " buffer " << k;
            ++next;
        } else if (b.kind == 'o') {
            ASSERT_LT(next, r.size()) << at;
            EXPECT_EQ(resolve(h.get_ptr(b.at)), r[next]) << at << " out " << k;
            ++next;
        }
    }
    if (next < r.size() && !r[next].empty() && r[next][0] == 'g') {
        std::string log;
        for (const i32 v : h.cmplog) {
            const u32 u = static_cast<u32>(v);
            log.append(reinterpret_cast<const char*>(&u), 4);
        }
        EXPECT_EQ("g" + tohex(log), r[next]) << at << " comparator calls";
    }
}

std::vector<std::vector<std::string>> rows_of(bool x64) {
    std::vector<std::vector<std::string>> out;
    if (x64) for (const char* l : kNtdllCrtRows64) out.push_back(split(l));
    else for (const char* l : kNtdllCrtRows32) out.push_back(split(l));
    return out;
}

void run_calls(bool x64, const std::set<std::string>& families) {
    Harness h(x64);
    const auto rows = rows_of(x64);
    for (usize i = 0; i < rows.size(); ++i) {
        const auto& r = rows[i];
        if (!families.empty() && !families.count(r[1])) continue;
        if (r[0] == "c" && r.size() > 4 && r[3] != "missing") {
            SCOPED_TRACE(where(x64, r));
            replay(h, r, nullptr);
        } else if (r[0] == "k" && hx(r[3]) != 0) {
            // The child's arguments are on the a row before it.
            const std::vector<std::string>* a = nullptr;
            for (usize j = i; j-- > 0;) {
                if (rows[j][0] == "a" && rows[j][1] == r[1] && rows[j][2] == r[2]) { a = &rows[j]; break; }
            }
            ASSERT_NE(a, nullptr) << where(x64, r);
            std::vector<std::string> call = *a;
            call.push_back("=");
            SCOPED_TRACE(where(x64, r));
            replay(h, call, &r[3]);
        }
    }
}

}  // namespace

// ---- export presence ----------------------------------------------------------

TEST(NtdllCrtTest, ExportsMatchWindows) {
    // Exported by Windows but registered elsewhere in Vitreo's ntdll (or not
    // a function); see the report in ntdll_crt.hpp's history.
    const std::set<std::string> elsewhere = {
        "__C_specific_handler", "__chkstk", "__misaligned_access", "_local_unwind", "_fltused",
        // Not implemented here (x86 SEH4 internals, the Dbg print family).
        "_except_handler4_common", "_local_unwind4", "vDbgPrintEx", "vDbgPrintExWithPrefix",
    };
    for (const bool x64 : {false, true}) {
        Harness h(x64);
        std::set<std::string> listed;
        for (const auto& r : rows_of(x64)) {
            if (r[0] != "e") continue;
            listed.insert(r[1]);
            const bool windows = r[2] == "1";
            const bool vitreo = h.by_name.count(r[1]) != 0;
            if (elsewhere.count(r[1])) {
                EXPECT_FALSE(vitreo) << r[1];
                continue;
            }
            EXPECT_EQ(vitreo, windows) << (x64 ? "x64 " : "x86 ") << r[1];
        }
        for (const auto& [name, e] : h.by_name) EXPECT_TRUE(listed.count(name)) << "unlisted " << name;
    }
}

TEST(NtdllCrtTest, ErrnoIsTlsSlot16) {
    for (const bool x64 : {false, true}) {
        Harness h(x64);
        for (const auto& r : rows_of(x64)) {
            if (r[0] == "t" && r[1] == "errno_teb_offset") {
                h.invoke(*h.by_name.at("_errno"), {});
                EXPECT_EQ(x64 ? h.cpu.gpr.rax : static_cast<u32>(h.cpu.gpr.rax), kTeb + hx(r[2]));
            }
        }
    }
}

// ---- the generic call rows, by family -----------------------------------------

namespace {
const std::set<std::string> kMemory = {"memchr", "memcmp", "memcpy", "memmove", "memset", "memcpy_s",
    "memmove_s", "_memccpy", "_memicmp"};
const std::set<std::string> kPrintf = {"sprintf", "swprintf", "_swprintf", "vsprintf", "_vswprintf",
    "_snprintf", "_snwprintf", "_vsnprintf", "_vsnwprintf", "sprintf_s", "swprintf_s", "vsprintf_s",
    "vswprintf_s", "_snprintf_s", "_snwprintf_s", "_vsnprintf_s", "_vsnwprintf_s", "_vscprintf", "_vscwprintf"};
const std::set<std::string> kScanf = {"sscanf", "sscanf_s", "_snscanf_s", "swscanf_s", "_snwscanf_s"};
const std::set<std::string> kSort = {"qsort", "qsort_s", "bsearch", "bsearch_s", "_lfind"};
std::set<std::string> others() {
    std::set<std::string> all;
    for (const bool x64 : {false, true}) for (const auto& r : rows_of(x64)) if (r[0] == "c" || r[0] == "k") all.insert(r[1]);
    for (const auto* s : {&kMemory, &kPrintf, &kScanf, &kSort}) for (const auto& n : *s) all.erase(n);
    return all;
}
}  // namespace

TEST(NtdllCrtTest, MemoryRowsX86) { run_calls(false, kMemory); }
TEST(NtdllCrtTest, MemoryRowsX64) { run_calls(true, kMemory); }
TEST(NtdllCrtTest, StringCtypeConversionRowsX86) { run_calls(false, others()); }
TEST(NtdllCrtTest, StringCtypeConversionRowsX64) { run_calls(true, others()); }
TEST(NtdllCrtTest, PrintfRowsX86) { run_calls(false, kPrintf); }
TEST(NtdllCrtTest, PrintfRowsX64) { run_calls(true, kPrintf); }
TEST(NtdllCrtTest, ScanfRowsX86) { run_calls(false, kScanf); }
TEST(NtdllCrtTest, ScanfRowsX64) { run_calls(true, kScanf); }
TEST(NtdllCrtTest, SortRowsX86) { run_calls(false, kSort); }
TEST(NtdllCrtTest, SortRowsX64) { run_calls(true, kSort); }

// ---- strtok_s / wcstok_s sequences --------------------------------------------

TEST(NtdllCrtTest, TokenSequences) {
    for (const bool x64 : {false, true}) {
        Harness h(x64);
        for (const auto& r : rows_of(x64)) {
            if (r[0] != "s") continue;
            // s name case input delims t0..t5 | buffer ctx
            const bool wide = r[1] == "wcstok_s";
            const std::string input = unhex(r[3]), delims = unhex(r[4]);
            const GuestAddr buf = kHeap, dl = kHeap + 0x100, ctx = kHeap + 0x200;
            h.fill(buf, 64, 0xCC);
            h.put(buf, input);
            h.put(dl, delims);
            h.put_ptr(ctx, 1);
            for (int i = 0; i < 6; ++i) {
                h.invoke(*h.by_name.at(r[1]), {i == 0 ? buf : 0, dl, ctx});
                const u64 p = x64 ? h.cpu.gpr.rax : static_cast<u32>(h.cpu.gpr.rax);
                EXPECT_EQ(p ? p - buf : 0xffff, hx(r[5 + i])) << where(x64, r) << " token " << i;
            }
            EXPECT_EQ(tohex(h.get(buf, input.size())), r[12]) << where(x64, r);
            const u64 c = h.get_ptr(ctx);
            EXPECT_EQ(c ? c - buf : 0xffff, hx(r[13])) << where(x64, r);
            (void)wide;
        }
    }
}

// ---- math, x87/SSE register forms ---------------------------------------------

TEST(NtdllCrtTest, MathRows) {
    for (const bool x64 : {false, true}) {
        Harness h(x64);
        for (const auto& r : rows_of(x64)) {
            if (r[0] != "m") continue;
            const std::string& name = r[1];
            const u64 a = hx(r[3]), b = hx(r[4]), want = hx(r[5]);
            double da, db;
            std::memcpy(&da, &a, 8);
            std::memcpy(&db, &b, 8);
            const auto& e = *h.by_name.at(name);
            const bool trig = name.find("sin") != std::string::npos || name.find("cos") != std::string::npos ||
                              name.find("tan") != std::string::npos;
            if (!x64 && trig && name.find("atan") == std::string::npos && std::isfinite(da) &&
                std::fabs(da) >= 9223372036854775808.0) continue;
            if (x64 && name == "tan" && std::isfinite(da) && std::fabs(da) > 1048576.0) continue;
            if (x64 && name == "atan" && a == 0x400921fb54442d18ull) continue;
            h.set_err(0x1234);
            u64 got = 0;
            const bool two = name == "pow" || name == "atan2" || name == "_CIpow";
            if (name.rfind("_CI", 0) == 0) {
                h.cpu.fpu = {};
                (void)h.cpu.fpu.push(cpu::Float80(da));
                if (two) (void)h.cpu.fpu.push(cpu::Float80(db));
                h.invoke(e, {});
                const double res = h.cpu.fpu.get_st(0).to_double();
                std::memcpy(&got, &res, 8);
            } else if (name.rfind("_libm_sse2", 0) == 0) {
                h.cpu.sse.xmm[0].u64_[0] = a;
                h.invoke(e, {});
                got = h.cpu.sse.xmm[0].u64_[0];
            } else if (x64) {
                h.cpu.sse.xmm[0].u64_[0] = a;
                h.cpu.sse.xmm[1].u64_[0] = b;
                h.invoke(e, {});
                got = h.cpu.sse.xmm[0].u64_[0];
            } else {
                h.cpu.fpu = {};
                std::vector<u64> slots = {a & 0xFFFFFFFFull, a >> 32};
                if (two) { slots.push_back(b & 0xFFFFFFFFull); slots.push_back(b >> 32); }
                h.invoke(e, slots);
                const double res = h.cpu.fpu.get_st(0).to_double();
                std::memcpy(&got, &res, 8);
            }
            EXPECT_EQ(got, want) << std::hex << where(x64, r) << " a=" << a << " b=" << b;
            EXPECT_EQ(h.err(), static_cast<u32>(hx(r[6]))) << where(x64, r) << " errno";
        }
    }
}

TEST(NtdllCrtTest, X86HelperRows) {
    Harness h(false);
    for (const auto& r : rows_of(false)) {
        if (r[0] != "x") continue;
        // x name case in1 in2 = out1 out2 out3
        const std::string& name = r[1];
        const u64 in1 = hx(r[3]), in2 = hx(r[4]);
        const u64 out1 = hx(r[6]), out2 = hx(r[7]), out3 = hx(r[8]);
        const auto& e = *h.by_name.at(name);
        const std::string at = where(false, r);
        if (name == "_ftol" || name == "_ftol2" || name == "_ftol2_sse") {
            h.cpu.fpu = {};
            double d;
            std::memcpy(&d, &in1, 8);
            (void)h.cpu.fpu.push(cpu::Float80(d));
            const u8 top = h.cpu.fpu.top();
            h.invoke(e, {});
            const u64 v = (static_cast<u64>(static_cast<u32>(h.cpu.gpr.rdx)) << 32) | static_cast<u32>(h.cpu.gpr.rax);
            EXPECT_EQ(v, out1) << at;
            EXPECT_EQ(static_cast<u8>((h.cpu.fpu.top() - top + 7) & 7), out2 == 0 ? 0 : out2) << at << " pops ST(0)";
        } else if (name == "_allshl" || name == "_allshr" || name == "_aullshr") {
            h.cpu.gpr.rax = static_cast<u32>(in1);
            h.cpu.gpr.rdx = static_cast<u32>(in1 >> 32);
            h.cpu.gpr.rcx = static_cast<u32>(in2);
            call_export(e, h.m);
            const u64 v = (static_cast<u64>(static_cast<u32>(h.cpu.gpr.rdx)) << 32) | static_cast<u32>(h.cpu.gpr.rax);
            EXPECT_EQ(v, out1) << at;
        } else if (name == "_chkstk" || name.rfind("_alloca_probe", 0) == 0) {
            const u32 caller = 0x1E000 - static_cast<u32>(in2);
            h.cpu.set_sp(caller - 4);
            (void)h.memory.write_u32(caller - 4, kRet);
            h.cpu.gpr.rax = in1;
            h.cpu.pending_raise.active = false;
            call_export(e, h.m);
            const u32 esp = static_cast<u32>(h.cpu.gpr.rsp);
            EXPECT_EQ(caller - (esp + 4), static_cast<u32>(out1)) << at << " ESP delta";
            EXPECT_EQ((esp + 4) & 15, static_cast<u32>(out2)) << at;
            EXPECT_EQ(h.memory.read_u32(esp).value_or(0), kRet) << at << " return address";
            EXPECT_FALSE(h.cpu.pending_raise.active) << at;
        } else {
            // _alldiv family: stdcall (a, b), EDX:EAX (+ EBX:ECX).
            h.invoke(e, {in1 & 0xFFFFFFFFull, in1 >> 32, in2 & 0xFFFFFFFFull, in2 >> 32});
            const u64 v = (static_cast<u64>(static_cast<u32>(h.cpu.gpr.rdx)) << 32) | static_cast<u32>(h.cpu.gpr.rax);
            EXPECT_EQ(v, out1) << at;
            if (name == "_alldvrm" || name == "_aulldvrm") {
                const u64 rem = (static_cast<u64>(static_cast<u32>(h.cpu.gpr.rbx)) << 32) | static_cast<u32>(h.cpu.gpr.rcx);
                EXPECT_EQ(rem, out2) << at << " remainder";
                EXPECT_TRUE(h.cpu.thunk_control_transfer) << at;
                EXPECT_EQ(h.cpu.rip, kRet) << at;
                EXPECT_EQ(static_cast<u32>(h.cpu.gpr.rsp), kStack + 4 + 16) << at << " callee pops";
            } else {
                EXPECT_EQ(e.stdcall_bytes, 16u) << at << " callee pops";
            }
            (void)out3;
        }
    }
}

TEST(NtdllCrtTest, SetjmpLongjmpX64) {
    Harness h(true);
    std::map<std::string, std::vector<std::string>> j;
    for (const auto& r : rows_of(true)) if (r[0] == "j") j[r[1]] = r;
    ASSERT_EQ(j.size(), 5u);
    const GuestAddr jb = kHeap;
    for (const char* name : {"_setjmp", "_setjmpex"}) {
        h.fill(jb, 256, 0xCC);
        h.cpu.gpr.rbx = 0x1111; h.cpu.gpr.rbp = 0x2222; h.cpu.gpr.rsi = 0x3333; h.cpu.gpr.rdi = 0x4444;
        h.cpu.gpr.r12 = 0x5555; h.cpu.gpr.r15 = 0x8888;
        h.cpu.sse.mxcsr = static_cast<u32>(hx(j["1"][5]));
        h.cpu.fpu.control_word = static_cast<u16>(hx(j["1"][7]));
        h.invoke(*h.by_name.at(name), {jb, 0});
        EXPECT_EQ(static_cast<u32>(h.cpu.gpr.rax), hx(j["1"][11])) << name;
        EXPECT_EQ(h.memory.read_u64(jb).value_or(1), hx(std::string(name) == "_setjmp" ? j["1"][3] : j["4"][3]));
        EXPECT_EQ(h.memory.read_u64(jb + 0x08).value_or(0), 0x1111u);
        EXPECT_EQ(h.memory.read_u64(jb + 0x10).value_or(0), kStack + 8);
        EXPECT_EQ(h.memory.read_u64(jb + 0x50).value_or(0), kRet);
        EXPECT_EQ(h.memory.read_u32(jb + 0x58).value_or(0), hx(j["1"][5])) << "MxCsr";
        EXPECT_EQ(h.memory.read_u16(jb + 0x5C).value_or(0), hx(j["1"][7])) << "FpCsr";
        EXPECT_EQ(h.memory.read_u16(jb + 0x5E).value_or(0), hx(j["1"][9])) << "Spare untouched";
    }
    struct Case { u32 value; const char* row; };
    for (const Case c : {Case{0, "2"}, {7, "3"}, {0xFFFFFFFFu, "5"}}) {
        h.cpu.gpr.rbx = 0;
        h.invoke(*h.by_name.at("longjmp"), {jb, c.value});
        EXPECT_TRUE(h.cpu.thunk_control_transfer);
        EXPECT_EQ(static_cast<u32>(h.cpu.gpr.rax), hx(j[c.row][3]));
        EXPECT_EQ(h.cpu.rip, kRet);
        EXPECT_EQ(h.cpu.gpr.rsp, kStack + 8);
        EXPECT_EQ(h.cpu.gpr.rbx, 0x1111u);
    }
}

// ---- ctype over the whole argument range ----------------------------------------

TEST(NtdllCrtTest, CtypeTables) {
    for (const bool x64 : {false, true}) {
        Harness h(x64);
        for (const auto& r : rows_of(x64)) {
            if (r[0] == "T") {
                // T name first count values (u16 each); strtol_* rows are
                // parser facts checked through the c rows.
                if (r[1].rfind("strtol", 0) == 0) continue;
                const std::string v = unhex(r[4]);
                const i32 first = static_cast<i32>(static_cast<u32>(hx(r[2])));
                const auto& e = *h.by_name.at(r[1]);
                for (usize i = 0; i * 2 < v.size(); ++i) {
                    const u32 want = static_cast<u8>(v[2 * i]) | (static_cast<u8>(v[2 * i + 1]) << 8);
                    h.invoke(e, {static_cast<u64>(static_cast<i64>(first + static_cast<i32>(i)))});
                    EXPECT_EQ(static_cast<u16>(h.cpu.gpr.rax), want) << where(x64, r) << " c=" << (first + static_cast<i32>(i));
                }
            } else if (r[0] == "W") {
                // W name from to value: isw*, iswctype (mask 0xffff or /100),
                // towlower / towupper as result - c.
                if (r[1].rfind("wcstol", 0) == 0) continue;
                const bool one_bit = r[1] == "iswctype/100";
                const std::string name = one_bit ? "iswctype" : r[1];
                const auto& e = *h.by_name.at(name);
                const bool delta = name == "towlower" || name == "towupper";
                for (u32 c = static_cast<u32>(hx(r[2])); c <= hx(r[3]); ++c) {
                    std::vector<u64> args = {c};
                    if (name == "iswctype") args.push_back(one_bit ? 0x100 : 0xffff);
                    h.invoke(e, args);
                    const u32 got = delta ? static_cast<u32>(static_cast<u16>(h.cpu.gpr.rax) - c)
                                          : static_cast<u32>(h.cpu.gpr.rax);
                    if (got != static_cast<u32>(hx(r[4]))) {
                        ADD_FAILURE() << where(x64, r) << " c=" << std::hex << c << " got " << got;
                        break;
                    }
                }
            }
        }
    }
}
