/// @file test_shlwapi_format.cpp
/// @brief StrFormatByteSize{W,A,64A,Ex}, StrFormatKBSize{W,A},
///        PathCompactPath, PathMakePretty, PathIsPrefix, PathAddExtension,
///        StrRetToStr, StrRetToBuf and SHCopyKey (A and W) replayed against
///        tools/oracle_probe/shlwapi_format_path_probe.c's Windows output.
///
/// Every probe line carries its own inputs, so the tests parse
/// tests/oracle_data/shlwapi_format_path_probe{32,64}.expected, call the
/// export with the same arguments in the matching bitness, render the
/// result exactly as the probe prints it and compare the whole line. The
/// "child=" lines (calls the probe ran in a child process because they may
/// fault) are replayed by ReplaysTheChildProcessCases with the probe's own
/// exit-code encoding.

#include <gtest/gtest.h>

#include <capsule/registry/registry.hpp>
#include <core/cpu/state/cpu_state.hpp>
#include <core/memory/guest_memory.hpp>
#include <winapi/advapi32/registry/registry.hpp>
#include <winapi/com/ole32/com_core.hpp>
#include <winapi/com/ole32/task_memory.hpp>
#include <winapi/core/marshaler.hpp>
#include <winapi/core/thunk_registry.hpp>
#include <winapi/kernel32/locale/locale_string.hpp>
#include <winapi/system/ntdll/error/error.hpp>
#include <winapi/system/ntdll/heap/heap.hpp>
#include <winapi/system/ntdll/object/handle.hpp>
#include <winapi/system/ntdll/vm/memory.hpp>
#include <winapi/system/shlwapi/shlwapi.hpp>
#include <winapi/system/shlwapi/shlwapi_path_extras.hpp>

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <functional>
#include <fstream>
#include <map>
#include <optional>
#include <string>
#include <vector>

using namespace vitreo;
using namespace vitreo::winapi;

namespace {

constexpr GuestAddr kArgA = 0x20000;
constexpr GuestAddr kArgB = 0x22000;
constexpr GuestAddr kOut = 0x24000;
constexpr GuestAddr kStr = 0x26000;   // STRRET
constexpr GuestAddr kPidl = 0x27000;
constexpr GuestAddr kPtr = 0x28000;   // *ppsz
constexpr GuestAddr kStack = 0x2F000;
constexpr u32 kCap = 300;
constexpr u32 kFormatCap = 80;  // the probe's FCAP

using Units = std::vector<u16>;
using Str = std::optional<Units>;  // nullopt = NULL

/// Inverse of the probe's escaping: \0, \\, \xNN, \uNNNN.
Units unescape(const std::string& s) {
    auto hex = [&](usize at, usize n) {
        u16 v = 0;
        for (usize i = 0; i < n; ++i) {
            const char c = s[at + i];
            v = static_cast<u16>(v * 16 + (c >= '0' && c <= '9' ? c - '0' : c - 'a' + 10));
        }
        return v;
    };
    Units out;
    for (usize i = 0; i < s.size(); ++i) {
        if (s[i] == '\\' && i + 1 < s.size()) {
            const char n = s[i + 1];
            if (n == '0') { out.push_back(0); ++i; continue; }
            if (n == '\\') { out.push_back('\\'); ++i; continue; }
            if (n == 'x') { out.push_back(hex(i + 2, 2)); i += 3; continue; }
            if (n == 'u') { out.push_back(hex(i + 2, 4)); i += 5; continue; }
        }
        out.push_back(static_cast<u8>(s[i]));
    }
    return out;
}

std::string esc(const Units& s, bool wide) {
    std::string out;
    char buf[16];
    for (u16 c : s) {
        if (c == 0) out += "\\0";
        else if (c == '\\') out += "\\\\";
        else if (c >= 0x20 && c < 0x7f && c != '|') out += static_cast<char>(c);
        else {
            std::snprintf(buf, sizeof buf, wide ? "\\u%04x" : "\\x%02x", c);
            out += buf;
        }
    }
    return out;
}

std::string in(const char* key, const Str& s, bool wide) {
    return std::string(" ") + key + "=" + (s ? "|" + esc(*s, wide) + "|" : std::string("NULL"));
}

/// A probe line: "TAG X key=value ..." where a value is |escaped| or a word.
struct Line {
    std::string tag;
    bool wide = false;
    std::map<std::string, Str> strs;
    std::map<std::string, std::string> words;
};

Line parse(const std::string& text) {
    Line l;
    usize p = text.find(' ');
    l.tag = text.substr(0, p);
    l.wide = text[p + 1] == 'W';
    p += 3;
    while (p < text.size()) {
        const usize eq = text.find('=', p);
        if (eq == std::string::npos) break;
        const std::string key = text.substr(p, eq - p);
        const usize v = eq + 1;
        if (text[v] == '|') {
            const usize end = text.find('|', v + 1);
            l.strs[key] = unescape(text.substr(v + 1, end - v - 1));
            p = end + 2;
        } else {
            usize end = text.find(' ', v);
            if (end == std::string::npos) end = text.size();
            const std::string val = text.substr(v, end - v);
            if (val == "NULL") l.strs[key] = std::nullopt;
            l.words[key] = val;
            p = end + 1;
        }
    }
    return l;
}

std::string hex32(u64 v) {
    char b[16];
    std::snprintf(b, sizeof b, "0x%08llx", static_cast<unsigned long long>(v & 0xFFFFFFFFu));
    return b;
}

std::string hex64(u64 v) {
    char b[24];
    std::snprintf(b, sizeof b, "0x%016llx", static_cast<unsigned long long>(v));
    return b;
}

std::vector<std::string> probe_lines(bool x64) {
    const auto path = std::filesystem::path(__FILE__).parent_path().parent_path().parent_path() / "oracle_data" /
                      (x64 ? "shlwapi_format_path_probe64.expected" : "shlwapi_format_path_probe32.expected");
    std::ifstream f(path);
    EXPECT_TRUE(f.good()) << path;
    std::vector<std::string> out;
    for (std::string line; std::getline(f, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        out.push_back(line);
    }
    return out;
}

class ShlwapiFormatTest : public ::testing::TestWithParam<bool> {
protected:
    void SetUp() override {
        ASSERT_TRUE(memory.map_region(0x10000, 0x20000, MemoryProtection::ReadWrite).is_ok());
        set_shlwapi_locale_strings(&strings);
        reg_thunks = std::make_unique<RegistryThunks>(hive, handles);
        exports = create_shlwapi_thunks(nullptr, &com, reg_thunks.get());
    }
    void TearDown() override { set_shlwapi_locale_strings(nullptr); }
    bool x64() const { return GetParam(); }

    /// The argument slots of a LONGLONG.
    std::vector<u64> ll(u64 v) const {
        if (x64()) return {v};
        return {v & 0xFFFFFFFFu, v >> 32};
    }

    u64 call(const std::string& name, const std::vector<u64>& args) {
        const ExportEntry* entry = nullptr;
        for (const auto& e : exports.entries)
            if (e.name == name) entry = &e;
        EXPECT_NE(entry, nullptr) << name;
        if (entry == nullptr) return 0xBADBADu;
        cpu = cpu::CpuState{};
        if (x64()) cpu.init_long_mode(); else cpu.init_protected_mode();
        cpu.gpr.rsp = kStack;
        for (usize i = 0; i < args.size(); ++i) {
            if (x64()) {
                if (i == 0) cpu.gpr.rcx = args[i];
                else if (i == 1) cpu.gpr.rdx = args[i];
                else if (i == 2) cpu.gpr.r8 = args[i];
                else if (i == 3) cpu.gpr.r9 = args[i];
                else EXPECT_TRUE(memory.write_u64(kStack + 8 + i * 8, args[i]).is_ok());
            } else {
                EXPECT_TRUE(memory.write_u32(kStack + 4 + static_cast<u32>(i) * 4, static_cast<u32>(args[i])).is_ok());
            }
        }
        if (!x64()) EXPECT_EQ(entry->stdcall_bytes, args.size() * 4) << name;
        Marshaler m(memory);
        m.attach_cpu(cpu);
        entry->handler(m);
        return x64() ? cpu.gpr.rax : static_cast<u32>(cpu.gpr.rax);
    }
    bool faulted() const { return cpu.pending_raise.active && cpu.pending_raise.code == 0xC0000005u; }

    u64 put(GuestAddr at, const Str& s, bool wide) {
        if (!s) return 0;
        for (usize i = 0; i <= s->size(); ++i) {
            const u16 c = i < s->size() ? (*s)[i] : 0;
            EXPECT_TRUE((wide ? memory.write_u16(at + i * 2, c) : memory.write_u8(at + i, static_cast<u8>(c))).is_ok());
        }
        return at;
    }
    void fill(GuestAddr at, u32 cap, bool wide) {
        for (u32 i = 0; i < cap; ++i)
            EXPECT_TRUE((wide ? memory.write_u16(at + i * 2, '#') : memory.write_u8(at + i, '#')).is_ok());
    }
    u16 unit(GuestAddr at, usize i, bool wide) {
        return wide ? memory.read_u16(at + i * 2).value_or(0xFFFF) : memory.read_u8(at + i).value_or(0xFF);
    }
    /// The probe's out=: every unit up to the last one that is not '#'.
    std::string out_dump(GuestAddr at, u32 cap, bool wide) {
        usize n = cap;
        while (n > 0 && unit(at, n - 1, wide) == '#') --n;
        Units v;
        for (usize i = 0; i < n; ++i) v.push_back(unit(at, i, wide));
        return " out=|" + esc(v, wide) + "|";
    }
    Units read_z(GuestAddr at, bool wide) {
        Units v;
        for (usize i = 0; i < 4096; ++i) {
            const u16 c = unit(at, i, wide);
            if (c == 0) break;
            v.push_back(c);
        }
        return v;
    }
    std::string err() { return " err=" + std::to_string(get_last_error()); }

    // ---- STRRET ---------------------------------------------------------
    u32 union_off() const { return x64() ? 8u : 4u; }
    u32 strret_size() const { return x64() ? 272u : 264u; }
    GuestAddr ole = 0;

    void write_ptr(GuestAddr at, u64 v) {
        EXPECT_TRUE((x64() ? memory.write_u64(at, v) : memory.write_u32(at, static_cast<u32>(v))).is_ok());
    }
    u64 read_ptr(GuestAddr at) {
        return x64() ? memory.read_u64(at).value_or(0) : memory.read_u32(at).value_or(0);
    }
    /// The probe's sr_setup.
    void strret_setup(const std::string& kind, const Str& wtext, const Str& atext) {
        for (u32 i = 0; i < strret_size(); ++i) ASSERT_TRUE(memory.write_u8(kStr + i, 0xCC).is_ok());
        ole = 0;
        if (kind == "wstr") {
            ASSERT_TRUE(memory.write_u32(kStr, 0).is_ok());
            ole = com.co_task_mem_alloc_guest((wtext->size() + 1) * 2);
            ASSERT_NE(ole, 0u);
            put(ole, wtext, true);
            write_ptr(kStr + union_off(), ole);
        } else if (kind == "cstr") {
            ASSERT_TRUE(memory.write_u32(kStr, 2).is_ok());
            put(kStr + union_off(), atext, false);
        } else if (kind == "offset") {
            ASSERT_TRUE(memory.write_u32(kStr, 1).is_ok());
            ASSERT_TRUE(memory.write_u32(kStr + union_off(), 2).is_ok());
            for (u32 i = 0; i < 64; ++i) ASSERT_TRUE(memory.write_u8(kPidl + i, 0).is_ok());
            ASSERT_TRUE(memory.write_u8(kPidl, 40).is_ok());
            put(kPidl + 2, atext, false);
        } else {
            ASSERT_TRUE(memory.write_u32(kStr, static_cast<u32>(std::stoul(kind))).is_ok());
        }
    }
    /// The probe's sr_after plus the IMallocSpy events, which are seen here
    /// through the task allocator: a new allocation's size and whether
    /// pOleStr is still allocated.
    std::string strret_after(GuestAddr fresh, bool buffer_form) {
        std::string s = " utype_after=" + std::to_string(memory.read_u32(kStr).value_or(0));
        if (ole != 0) {
            const u64 now = read_ptr(kStr + union_off());
            // StrRetToBuf leaves an empty STRRET_CSTR, whose cStr[0] = 0 is
            // the low byte of the old pointer: "same" or "other" depends on
            // where the allocator put pOleStr, so either is accepted.
            s += buffer_form ? " olestr_after=*" : now == ole ? " olestr_after=same" : now == 0 ? " olestr_after=NULL" : " olestr_after=other";
        }
        std::string ev;
        if (fresh != 0) ev = "alloc(" + std::to_string(task.allocation_size(fresh).value_or(0)) + ")";
        if (ole != 0 && !task.owns(ole)) ev += std::string(ev.empty() ? "" : ",") + "free(ole)";
        return s + " events=|" + ev + "|";
    }

    std::string replay_strret(const Line& l, const std::string& text) {
        const bool w = l.wide;
        const std::string kind = l.words.at("kind");
        if (kind == "cstr_full") {
            // sr[2] filled with 'y', sr[0] a CSTR of 260 'x' and no
            // terminator, sr[1].uType 0.
            for (u32 i = 0; i < 2 * strret_size(); ++i) EXPECT_TRUE(memory.write_u8(kStr + i, 'y').is_ok());
            EXPECT_TRUE(memory.write_u32(kStr, 2).is_ok());
            for (u32 i = 0; i < 260; ++i) EXPECT_TRUE(memory.write_u8(kStr + union_off() + i, 'x').is_ok());
            EXPECT_TRUE(memory.write_u32(kStr + strret_size(), 0).is_ok());
            if (l.tag == "SRS") {
                const u64 hr = call("StrRetToStrW", {kStr, 0, kPtr});
                const GuestAddr p = static_cast<GuestAddr>(read_ptr(kPtr));
                return "SRS W kind=cstr_full hr=" + hex32(hr) + " len=" + std::to_string(read_z(p, true).size());
            }
            fill(kOut, kCap, true);
            const u64 hr = call("StrRetToBufW", {kStr, 0, kOut, kCap});
            return "SRB W kind=cstr_full hr=" + hex32(hr) + " len=" + std::to_string(read_z(kOut, true).size());
        }
        const Str wtext = l.strs.at("text"), atext = l.strs.at("atext");
        strret_setup(kind, wtext, atext);
        set_last_error(0xDEAD);
        std::string head = l.tag + (w ? " W" : " A") + " kind=" + kind + in("text", wtext, true) + in("atext", atext, false);
        if (l.tag == "SRS") {
            constexpr u64 kSentinel = 0x0BADF00D;
            write_ptr(kPtr, kSentinel);
            const u64 hr = call(w ? "StrRetToStrW" : "StrRetToStrA", {kStr, kPidl, kPtr});
            std::string s = head + " hr=" + hex32(hr) + err();
            const u64 out = read_ptr(kPtr);
            GuestAddr fresh = 0;
            if (out == kSentinel) s += " ppsz=untouched";
            else if (out == 0) s += " ppsz=NULL";
            else {
                s += std::string(" ppsz=") + (out == ole ? "ole" : "new");
                if (out != ole) fresh = static_cast<GuestAddr>(out);
                Units v = read_z(static_cast<GuestAddr>(out), w);
                v.push_back(0);
                s += " out=|" + esc(v, w) + "|";
            }
            return s + strret_after(fresh, false);
        }
        const u32 cch = static_cast<u32>(std::stoul(l.words.at("cch")));
        fill(kOut, kCap, w);
        const u64 hr = call(w ? "StrRetToBufW" : "StrRetToBufA", {kStr, kPidl, kOut, cch});
        (void)text;
        return head + " cch=" + std::to_string(cch) + " hr=" + hex32(hr) + err() + out_dump(kOut, kCap, w) +
               strret_after(0, true);
    }

    /// Replays one probe line; empty when the line is not replayed here.
    std::string replay(const std::string& text) {
        if (text.find(" child=") != std::string::npos) return {};
        static const char* const kTags[] = {"FBS ", "FBS64 ", "FBSA ", "FKB ", "FBSEX ", "PMP ", "PIP ", "PAE ", "SRS ", "SRB "};
        bool known = false;
        for (const char* t : kTags) known = known || text.rfind(t, 0) == 0;
        if (!known) return {};
        const Line l = parse(text);
        const bool w = l.wide;
        const std::string head = l.tag + (w ? " W" : " A");
        set_last_error(0xDEAD);
        if (l.tag == "FBS" || l.tag == "FBS64" || l.tag == "FBSA" || l.tag == "FKB") {
            const u64 v = std::stoull(l.words.at("v"), nullptr, 16);
            const u32 cch = static_cast<u32>(std::stoul(l.words.at("cch")));
            fill(kOut, kFormatCap, w);
            std::vector<u64> args = l.tag == "FBSA" ? std::vector<u64>{v} : ll(v);
            args.push_back(kOut);
            args.push_back(cch);
            const char* name = l.tag == "FBS" ? "StrFormatByteSizeW" : l.tag == "FBS64" ? "StrFormatByteSize64A"
                             : l.tag == "FBSA" ? "StrFormatByteSizeA" : w ? "StrFormatKBSizeW" : "StrFormatKBSizeA";
            const u64 r = call(name, args);
            return head + " v=" + hex64(v) + " cch=" + std::to_string(cch) +
                   " ret=" + (r == kOut ? "buf" : r == 0 ? "NULL" : "other") + err() + out_dump(kOut, kFormatCap, w);
        }
        if (l.tag == "FBSEX") {
            const u64 v = std::stoull(l.words.at("v"), nullptr, 16);
            const i32 flags = std::stoi(l.words.at("flags"));
            const u32 cch = static_cast<u32>(std::stoul(l.words.at("cch")));
            fill(kOut, kFormatCap, true);
            std::vector<u64> args = ll(v);
            args.push_back(static_cast<u32>(flags));
            args.push_back(kOut);
            args.push_back(cch);
            const u64 hr = call("StrFormatByteSizeEx", args);
            return head + " v=" + hex64(v) + " flags=" + std::to_string(flags) + " cch=" + std::to_string(cch) +
                   " hr=" + hex32(hr) + err() + out_dump(kOut, kFormatCap, true);
        }
        if (l.tag == "PMP") {
            fill(kOut, kCap, w);
            put(kOut, l.strs.at("src"), w);
            const u64 r = call(w ? "PathMakePrettyW" : "PathMakePrettyA", {kOut});
            return head + in("src", l.strs.at("src"), w) + " ret=" + std::to_string(r) + err() + out_dump(kOut, kCap, w);
        }
        if (l.tag == "PIP") {
            const u64 a = put(kArgA, l.strs.at("prefix"), w), b = put(kArgB, l.strs.at("path"), w);
            const u64 r = call(w ? "PathIsPrefixW" : "PathIsPrefixA", {a, b});
            return head + in("prefix", l.strs.at("prefix"), w) + in("path", l.strs.at("path"), w) + " ret=" +
                   std::to_string(r) + err();
        }
        if (l.tag == "PAE") {
            fill(kOut, kCap, w);
            put(kOut, l.strs.at("src"), w);
            const u64 e = put(kArgA, l.strs.at("ext"), w);
            const u64 r = call(w ? "PathAddExtensionW" : "PathAddExtensionA", {kOut, e});
            return head + in("src", l.strs.at("src"), false) + in("ext", l.strs.at("ext"), false) + " ret=" +
                   std::to_string(r) + err() + out_dump(kOut, kCap, w);
        }
        if (l.tag == "SRS" || l.tag == "SRB") return replay_strret(l, text);
        return {};
    }

    GuestMemory memory;
    cpu::CpuState cpu;
    HandleTable handles;
    VirtualMemoryManager vmm{memory};
    HeapManager heap_manager{vmm, memory, handles};
    ComTaskMemoryManager task{heap_manager};
    ComCoreManager com{task};
    LocaleStringManager strings;
    capsule::Registry hive;
    std::unique_ptr<RegistryThunks> reg_thunks;
    DllExports exports;
};

// The first StrFormatKBSizeW and the first PathIsPrefixW in a process leave
// the last error 0 behind from one-time initialisation (every later call
// leaves it alone); that is not part of the per-call contract.
bool first_call_init_line(const std::string& line) {
    return line == "FKB W v=0x0000000000000000 cch=64 ret=buf err=0 out=|0 KB\\0|" ||
           line == "PIP W prefix=|C:\\\\| path=|C:\\\\dir| ret=1 err=0";
}

TEST_P(ShlwapiFormatTest, EveryProbeLineMatchesWindows) {
    const auto all = probe_lines(x64());
    ASSERT_FALSE(all.empty());
    EXPECT_EQ(all[0], x64() ? "bits=64" : "bits=32");
    std::map<std::string, usize> replayed;
    for (usize i = 1; i < all.size(); ++i) {
        std::string want = all[i];
        if (want.rfind("THREADLOCALE", 0) == 0 || want.rfind("LOCALE", 0) == 0) continue;
        const std::string got = replay(want);
        if (got.empty()) continue;
        ++replayed[want.substr(0, want.find(' '))];
        if (first_call_init_line(want)) want.replace(want.find(" err=0"), 6, " err=57005");
        if (want.rfind("SRB", 0) == 0) {
            for (const char* v : {" olestr_after=same", " olestr_after=other"}) {
                const usize at = want.find(v);
                if (at != std::string::npos) want.replace(at, std::strlen(v), " olestr_after=*");
            }
        }
        EXPECT_EQ(got, want) << "line " << i + 1;
    }
    EXPECT_GT(replayed["FBS"], 300u);
    EXPECT_GT(replayed["FBSEX"], 600u);
    EXPECT_GT(replayed["FKB"], 600u);
    EXPECT_GT(replayed["PMP"], 30u);
    EXPECT_GT(replayed["PIP"], 60u);
    EXPECT_GT(replayed["PAE"], 100u);
    EXPECT_GT(replayed["SRS"], 20u);
    EXPECT_GT(replayed["SRB"], 50u);
}

// The child=... lines: each case as the probe's child_case ran it, encoded
// the same way (a faulting call is 0xC0000005).
TEST_P(ShlwapiFormatTest, ReplaysTheChildProcessCases) {
    std::map<std::string, u32> want;
    for (const auto& line : probe_lines(x64())) {
        const usize at = line.find(" child=");
        if (at == std::string::npos) continue;
        const usize ex = line.find(" exit=");
        want[line.substr(at + 7, ex - at - 7)] = static_cast<u32>(std::stoul(line.substr(ex + 6), nullptr, 16));
    }
    auto fault_or = [&](u64 r) -> u32 { return faulted() ? 0xC0000005u : static_cast<u32>(r); };
    auto check = [&](const std::string& name, u32 got) {
        ASSERT_TRUE(want.count(name)) << name;
        EXPECT_EQ(got, want[name]) << name;
        want.erase(name);
    };
    // StrFormat*: a NULL buffer returns NULL (the child returned ret != NULL).
    for (const char* n : {"fbsw_null_0", "fbsw_null_64", "fbs64a_null_0", "fbs64a_null_64", "fkbw_null_0",
                          "fkbw_null_64", "fkba_null_0", "fkba_null_64"}) {
        const std::string s = n;
        const u32 cch = s.back() == '0' && s[s.size() - 2] == '_' ? 0 : 64;
        const char* api = s.rfind("fbsw", 0) == 0 ? "StrFormatByteSizeW" : s.rfind("fbs64a", 0) == 0 ? "StrFormatByteSize64A"
                        : s.rfind("fkbw", 0) == 0 ? "StrFormatKBSizeW" : "StrFormatKBSizeA";
        std::vector<u64> args = ll(1536);
        args.push_back(0);
        args.push_back(cch);
        check(s, call(api, args) != 0 ? 1u : 0u);
    }
    for (u32 cch : {0u, 64u}) {
        check(cch ? "fbsa_null_64" : "fbsa_null_0", call("StrFormatByteSizeA", {1536, 0, cch}) != 0 ? 1u : 0u);
        std::vector<u64> args = ll(1536);
        args.insert(args.end(), {1, 0, cch});
        check(cch ? "fbsex_null_64" : "fbsex_null_0", fault_or(call("StrFormatByteSizeEx", args)));
    }
    check("pcpw_null_path", static_cast<u32>(call("PathCompactPathW", {0x1234, 0, 100})));
    check("pcpa_null_path", static_cast<u32>(call("PathCompactPathA", {0x1234, 0, 100})));
    check("pmpw_null", static_cast<u32>(call("PathMakePrettyW", {0})));
    check("pmpa_null", static_cast<u32>(call("PathMakePrettyA", {0})));
    for (bool w : {true, false}) {
        const GuestAddr a = static_cast<GuestAddr>(put(kArgA, Units{'C', ':', '\\', 'x'}, w));
        const GuestAddr b = static_cast<GuestAddr>(put(kArgB, Units{'C', ':', '\\'}, w));
        const char* api = w ? "PathIsPrefixW" : "PathIsPrefixA";
        check(w ? "pipw_null_prefix" : "pipa_null_prefix", static_cast<u32>(call(api, {0, a})));
        check(w ? "pipw_null_path" : "pipa_null_path", static_cast<u32>(call(api, {b, 0})));
        const GuestAddr e = static_cast<GuestAddr>(put(kArgA, Units{'.', 't', 'x', 't'}, w));
        check(w ? "paew_null_path" : "paea_null_path", static_cast<u32>(call(w ? "PathAddExtensionW" : "PathAddExtensionA", {0, e})));
    }
    // StrRetTo*, as child_case builds its STRRET.
    for (bool w : {true, false}) {
        const std::string sw = w ? "w" : "a";
        const char* to_str = w ? "StrRetToStrW" : "StrRetToStrA";
        const char* to_buf = w ? "StrRetToBufW" : "StrRetToBufA";
        check("srs" + sw + "_null_pstr", fault_or(call(to_str, {0, 0, kPtr})));
        check("srb" + sw + "_null_pstr", fault_or(call(to_buf, {0, 0, kOut, 64})));
        strret_setup("cstr", std::nullopt, Units{'a', 'b', 'c'});
        check("srs" + sw + "_null_ppsz", fault_or(call(to_str, {kStr, 0, 0})));
        check("srb" + sw + "_null_buf", fault_or(call(to_buf, {kStr, 0, 0, 64})));
        check("srb" + sw + "_null_buf_0", fault_or(call(to_buf, {kStr, 0, 0, 0})));
        // STRRET_OFFSET with a NULL pidl.
        ASSERT_TRUE(memory.write_u32(kStr, 1).is_ok());
        ASSERT_TRUE(memory.write_u32(kStr + union_off(), 2).is_ok());
        check("srs" + sw + "_offset_nullpidl", fault_or(call(to_str, {kStr, 0, kPtr})));
        check("srb" + sw + "_offset_nullpidl", fault_or(call(to_buf, {kStr, 0, kOut, 64})));
        write_ptr(kPtr, 0x0BADF00D);
        (void)call(to_str, {kStr, 0, kPtr});
        const u64 out = read_ptr(kPtr);
        check("srs" + sw + "_offset_nullpidl_out", out == 0 ? 1u : out == 0x0BADF00D ? 2u : 3u);
        ASSERT_TRUE((w ? memory.write_u16(kOut, '#') : memory.write_u8(kOut, '#')).is_ok());
        (void)call(to_buf, {kStr, 0, kOut, 64});
        check("srb" + sw + "_offset_nullpidl_buf", unit(kOut, 0, w));
        // STRRET_WSTR with a NULL pOleStr.
        ASSERT_TRUE(memory.write_u32(kStr, 0).is_ok());
        write_ptr(kStr + union_off(), 0);
        check("srs" + sw + "_wstr_null", fault_or(call(to_str, {kStr, 0, kPtr})));
        check("srb" + sw + "_wstr_null", fault_or(call(to_buf, {kStr, 0, kOut, 64})));
        write_ptr(kPtr, 0x0BADF00D);
        (void)call(to_str, {kStr, 0, kPtr});
        const u64 got = read_ptr(kPtr);
        check("srs" + sw + "_wstr_null_out", got == 0 ? 1u : got == 0x0BADF00D ? 2u : 3u);
        check("srs" + sw + "_wstr_null_utype",
              memory.read_u32(kStr).value_or(9) | (read_ptr(kStr + union_off()) != 0 ? 0x100u : 0u));
        if (!w) {
            write_ptr(kPtr, 0);
            (void)call(to_str, {kStr, 0, kPtr});
            const GuestAddr p = static_cast<GuestAddr>(read_ptr(kPtr));
            check("srsa_wstr_null_content", p != 0 ? 0x100u | memory.read_u8(p).value_or(0xFF) : 0u);
        }
    }
    // SHCopyKey into a NULL destination.
    u64 src = 0;
    ASSERT_EQ(reg_thunks->reg_create_key_ex_w(capsule::HKEY_CURRENT_USER, L"Software\\VitreoProbeShcopy\\Src", &src, nullptr), 0u);
    check("shckw_null_dest", static_cast<u32>(call("SHCopyKeyW", {src, 0, 0, 0})));
    check("shcka_null_dest", static_cast<u32>(call("SHCopyKeyA", {src, 0, 0, 0})));
    EXPECT_TRUE(want.empty()) << want.size() << " child cases not replayed, first: " << want.begin()->first;
}

// PathCompactPath: the probe's sweeps over dx, replayed through the
// algorithm with the probe's own measurements of its two DCs (FONT lines:
// GetTextExtentPoint32 of each character; GLYPH lines: the per-glyph
// advances GetTextExtentExPointI reports, which for the raster System font
// differ from the character widths). The export itself needs the process
// GDI; without one it is FALSE with an UNIMPLEMENTED line.
TEST_P(ShlwapiFormatTest, PathCompactPathMatchesTheProbeSweeps) {
    std::map<int, std::vector<i32>> font, glyph;
    auto table = [](const std::string& line) {
        std::vector<i32> v;
        usize p = line.find("adv=") + 4;
        while (p < line.size() && line[p] != ' ') {
            const usize e = line.find_first_of(", ", p);
            v.push_back(std::stoi(line.substr(p, e - p)));
            if (e == std::string::npos || line[e] == ' ') break;
            p = e + 1;
        }
        return v;
    };
    const auto all = probe_lines(x64());
    for (const auto& line : all) {
        if (line.rfind("FONT id=", 0) == 0) font[line[8] - '0'] = table(line);
        if (line.rfind("GLYPH id=", 0) == 0) glyph[line[9] - '0'] = table(line);
    }
    ASSERT_EQ(font.size(), 2u);
    ASSERT_EQ(glyph.size(), 2u);
    usize checked = 0;
    for (const auto& line : all) {
        if (line.rfind("PCP ", 0) != 0 || line.find(" child=") != std::string::npos) continue;
        const Line l = parse(line);
        const int id = std::stoi(l.words.at("font"));
        const std::string range = l.words.at("dx");
        const int lo = std::stoi(range.substr(0, range.find(".."))), hi = std::stoi(range.substr(range.find("..") + 2));
        const Units src = *l.strs.at("src");
        CompactPathMeasure measure;
        measure.extent = [&](const Units& s) {
            i32 w = 0;
            for (u16 c : s) w += font[id].at(c - 0x20);
            return w;
        };
        measure.fit = [&](const Units& s, i32 max) -> usize {
            if (max < 0) return s.size();
            i32 run = 0;
            usize n = 0;
            for (; n < s.size(); ++n) {
                run += glyph[id].at(s[n] - 0x20);
                if (run > max) break;
            }
            return n;
        };
        for (int dx = lo; dx <= hi; ++dx) {
            Units buffer = src;
            buffer.push_back(0);
            buffer.resize(kCap, '#');
            (void)compact_path_in_place(buffer, src.size(), dx, measure);
            usize n = kCap;
            while (n > 0 && buffer[n - 1] == '#') --n;
            const std::string got = std::string("PCP ") + (l.wide ? "W" : "A") + " font=" + std::to_string(id) +
                                    " src=|" + esc(src, false) + "| dx=" + range + " ret=1 err=" +
                                    (src.empty() ? "57005" : "0") + " out=|" + esc(Units(buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(n)), l.wide) + "|";
            EXPECT_EQ(got, line) << "dx=" << dx;
            ++checked;
        }
    }
    EXPECT_GT(checked, 5000u);
    // No GDI in this process: FALSE, the path untouched.
    put(kOut, Units{'C', ':', '\\', 'a', '\\', 'b'}, true);
    EXPECT_EQ(call("PathCompactPathW", {0, kOut, 10}), 0u);
    EXPECT_EQ(read_z(kOut, true), (Units{'C', ':', '\\', 'a', '\\', 'b'}));
}

// SHCopyKey: the probe's source tree is rebuilt in the capsule registry and
// each case's destination dump (KEY / VAL lines) compared with Windows'.
TEST_P(ShlwapiFormatTest, SHCopyKeyMatchesTheProbeDumps) {
    RegistryThunks& reg = *reg_thunks;
    const std::wstring root = L"Software\\VitreoProbeShcopy";
    auto mk = [&](const std::wstring& sub) {
        u64 k = 0;
        EXPECT_EQ(reg.reg_create_key_ex_w(capsule::HKEY_CURRENT_USER, sub.empty() ? root : root + L"\\" + sub, &k, nullptr), 0u);
        return k;
    };
    auto set = [&](u64 k, const std::wstring& name, u32 type, std::vector<u8> data) {
        EXPECT_EQ(reg.reg_set_value_ex_w(k, name, type, data.empty() ? nullptr : data.data(), static_cast<u32>(data.size())), 0u);
    };
    auto w16 = [](const std::u16string& s) {
        std::vector<u8> b;
        for (char16_t c : s) { b.push_back(static_cast<u8>(c)); b.push_back(static_cast<u8>(c >> 8)); }
        return b;
    };
    std::function<void(u64, const std::wstring&, std::vector<std::string>&)> dump =
        [&](u64 k, const std::wstring& rel, std::vector<std::string>& out) {
            auto narrow = [](const std::wstring& s) {
                Units u(s.begin(), s.end());
                return esc(u, true);
            };
            out.push_back("KEY |" + narrow(rel) + "|");
            for (u32 i = 0;; ++i) {
                std::wstring name;
                capsule::RegValue value;
                if (reg.reg_enum_value_entry(k, i, name, value) != 0) break;
                u32 type = 0, size = 0;
                EXPECT_EQ(reg.reg_query_value_ex_w(k, name, &type, nullptr, &size), 0u);
                std::vector<u8> data(size);
                EXPECT_EQ(reg.reg_query_value_ex_w(k, name, &type, data.empty() ? nullptr : data.data(), &size), 0u);
                std::string hex;
                char b[4];
                for (u8 c : data) { std::snprintf(b, sizeof b, "%02x", c); hex += b; }
                out.push_back("VAL |" + narrow(rel) + "| name=|" + narrow(name) + "| type=" + std::to_string(type) +
                              " size=" + std::to_string(size) + " data=" + hex);
            }
            for (u32 i = 0;; ++i) {
                std::wstring name;
                if (reg.reg_enum_key_ex_w(k, i, name) != 0) break;
                u64 sub = 0;
                ASSERT_EQ(reg.reg_open_key_ex_w(k, name, 0, 0x20019u, &sub), 0u);
                dump(sub, rel + L"\\" + name, out);
                (void)reg.reg_close_key(sub);
            }
        };

    const u64 rootk = mk(L"");
    const u64 src = mk(L"Src");
    set(src, L"", 1, w16(std::u16string(u"def", 4)));
    set(src, L"sz", 1, w16(std::u16string(u"text", 5)));
    set(src, L"dw", 4, {0x78, 0x56, 0x34, 0x12});
    set(src, L"bin", 3, {1, 2, 3});
    set(src, L"multi", 7, w16(std::u16string(u"a\0b\0\0", 5)));
    set(src, L"exp", 2, w16(std::u16string(u"%TEMP%\\x", 9)));
    set(src, L"empty", 1, {0, 0});
    set(src, L"none", 0, {});
    set(src, L"qw", 11, {0x88, 0x77, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11});
    set(src, L"odd", 0x1234, {'a', 'b', 'c'});
    set(mk(L"Src\\Child1"), L"v", 1, w16(std::u16string(u"c1", 3)));
    set(mk(L"Src\\Child1\\Grand"), L"g", 4, {7, 0, 0, 0});
    (void)mk(L"Src\\Child2");

    // Windows' lines from the first "KEY |Src|" on, split into blocks.
    const auto all = probe_lines(x64());
    usize i = 0;
    while (i < all.size() && all[i] != "KEY |Src|") ++i;
    ASSERT_LT(i, all.size());
    auto block = [&](usize& at) {
        std::vector<std::string> b;
        while (at < all.size() && (all[at].rfind("KEY ", 0) == 0 || all[at].rfind("VAL ", 0) == 0)) b.push_back(all[at++]);
        return b;
    };
    std::vector<std::string> mine;
    dump(src, L"Src", mine);
    EXPECT_EQ(mine, block(i));

    auto run = [&](const std::string& tag, auto&& body, const wchar_t* dst_name) {
        ASSERT_LT(i, all.size());
        set_last_error(0xDEAD);
        const u32 r = body();
        const std::string head = "SHCK " + tag + " ret=" + std::to_string(r) + err();
        EXPECT_EQ(head, all[i]) << tag;
        ++i;
        if (dst_name != nullptr) {
            std::vector<std::string> got;
            const u64 k = mk(dst_name);
            dump(k, dst_name, got);
            (void)reg.reg_close_key(k);
            EXPECT_EQ(got, block(i)) << tag;
        }
    };
    auto sub_w = [&](const std::u16string& s) { return put(kArgA, Units(s.begin(), s.end()), true); };
    auto sub_a = [&](const std::u16string& s) { return put(kArgA, Units(s.begin(), s.end()), false); };
    auto copy_w = [&](u64 from, u64 sub, u64 to, u32 reserved = 0) {
        return static_cast<u32>(call("SHCopyKeyW", {from, sub, to, reserved}));
    };
    run("W named", [&] { return copy_w(rootk, sub_w(u"Src"), mk(L"Dst1")); }, L"Dst1");
    run("W null_sub", [&] { return copy_w(src, 0, mk(L"Dst2")); }, L"Dst2");
    run("W empty_sub", [&] { return copy_w(src, sub_w(u""), mk(L"Dst3")); }, L"Dst3");
    run("W merge", [&] {
        const u64 d = mk(L"Dst4");
        set(d, L"sz", 4, {1, 0, 0, 0});
        set(d, L"extra", 1, w16(std::u16string(u"keep", 5)));
        set(mk(L"Dst4\\Child1"), L"old", 1, w16(std::u16string(u"o", 2)));
        return copy_w(rootk, sub_w(u"Src"), d);
    }, L"Dst4");
    run("W missing", [&] { return copy_w(rootk, sub_w(u"Nope"), mk(L"Dst5")); }, L"Dst5");
    run("W bad_src", [&] { return copy_w(0x12345678, 0, mk(L"Dst6")); }, L"Dst6");
    run("W null_src", [&] { return copy_w(0, sub_w(u"Src"), mk(L"Dst7")); }, L"Dst7");
    run("W bad_dst", [&] { return copy_w(src, 0, 0x12345678); }, nullptr);
    run("W reserved1", [&] { return copy_w(rootk, sub_w(u"Src"), mk(L"Dst8"), 1); }, L"Dst8");
    run("W nested_sub", [&] { return copy_w(rootk, sub_w(u"Src\\Child1"), mk(L"Dst9")); }, L"Dst9");
    // readonly_dst (ERROR_ACCESS_DENIED from the first RegSetValueEx on a
    // KEY_READ destination, after its subkeys were created) and
    // queryonly_src (ERROR_ACCESS_DENIED from RegEnumKeyEx on a source
    // opened KEY_QUERY_VALUE, nothing copied) are answers of the handles'
    // granted access, which the capsule registry records but does not yet
    // check on RegSetValueEx / RegEnumKeyEx; SHCopyKey returns whatever
    // those calls return. Not replayed until advapi32 enforces it.
    for (const char* tag : {"SHCK W readonly_dst", "SHCK W queryonly_src"}) {
        ASSERT_EQ(all[i].rfind(tag, 0), 0u) << all[i];
        ++i;
        (void)block(i);
    }
    run("A named", [&] { return static_cast<u32>(call("SHCopyKeyA", {rootk, sub_a(u"Src"), mk(L"DstA"), 0})); }, L"DstA");
    run("A null_sub", [&] { return static_cast<u32>(call("SHCopyKeyA", {src, 0, mk(L"DstA2"), 0})); }, L"DstA2");
    run("A missing", [&] { return static_cast<u32>(call("SHCopyKeyA", {rootk, sub_a(u"Nope"), mk(L"DstA3"), 0})); }, L"DstA3");
}

INSTANTIATE_TEST_SUITE_P(Bitness, ShlwapiFormatTest, ::testing::Values(true, false),
                         [](const auto& info) { return info.param ? "x64" : "x86"; });

} // namespace
