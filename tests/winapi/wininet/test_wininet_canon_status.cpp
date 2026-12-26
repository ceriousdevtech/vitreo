// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_wininet_canon_status.cpp
/// @brief InternetCanonicalizeUrlA/W, InternetGetLastResponseInfoA/W, the
///        InternetSetStatusCallback family and the timeout options, against
///        tests/oracle_data/wininet_canon_status_probe{32,64}.expected
///        (tools/oracle_probe/wininet_canon_status_probe.c on Windows 11).

#include <gtest/gtest.h>

#include "core/cpu/state/cpu_state.hpp"
#include "core/memory/guest_memory.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/networking/wininet/wininet.hpp"
#include "winapi/system/ntdll/error/error.hpp"

#include <fstream>
#include <map>
#include <regex>
#include <sstream>
#include <string>
#include <vector>

using namespace vitreo;
using namespace vitreo::winapi;

namespace {

std::vector<std::string> expected_lines(int bits) {
    std::ifstream in(std::string(VITREO_ORACLE_PROBE_DIR) + "/wininet_canon_status_probe" + std::to_string(bits) +
                     ".expected");
    std::vector<std::string> lines;
    for (std::string line; std::getline(in, line);) lines.push_back(line);
    return lines;
}

/// The probe's "..." text: \xNN bytes and \uNNNN units as UTF-16.
std::u16string unquote(const std::string& quoted) {
    std::u16string out;
    for (usize i = 1; i + 1 < quoted.size(); ++i) {
        if (quoted[i] == '\\' && i + 1 < quoted.size() && (quoted[i + 1] == 'u' || quoted[i + 1] == 'x')) {
            const usize n = quoted[i + 1] == 'u' ? 4 : 2;
            out.push_back(static_cast<char16_t>(std::stoul(quoted.substr(i + 2, n), nullptr, 16)));
            i += 1 + n;
        } else {
            out.push_back(static_cast<unsigned char>(quoted[i]));
        }
    }
    return out;
}

// tools/oracle_probe/wininet_canon_status_probe.c kUrls, in order.
const char* const kUrls[] = {
    "http://www.example.com/a b/../c/./d.htm?x=1 2#frag",
    "http://Example.COM:80/%41%7e/x%2fy/%25",
    "http://host/path with spaces",
    "http://host/a/b/../../..",
    "http://host/\xfc",
    "file:///C:/dir/../file name.txt",
    "C:\\dir\\..\\file.txt",
    "http://host/%zz%4",
    "http://user:pw@host/p?q#f",
    "mailto:a b@c.com",
    "relative/path name",
    "",
    "http://host/a%20b%2520",
    "http://host/<>\"{}|\\^`",
    "HTTP://HOST/Dir/./Sub/../%7Efile",
    "http://host/a b?c d#e f",
    "ftp://host/a b/../c",
    "about:blank",
    "http://host",
    "http://host/a//b/",
};

class WinInetContract : public ::testing::TestWithParam<int> {
protected:
    static constexpr GuestAddr kBase = 0x10000;
    static constexpr GuestAddr kScratch = 0x30000;

    void SetUp() override {
        ASSERT_TRUE(memory.map_region(kBase, 0x40000, MemoryProtection::ReadWrite).is_ok());
        is64 = GetParam() == 64;
        if (is64) cpu.init_long_mode(); else cpu.init_protected_mode();
        marshaler.attach_cpu(cpu);
        manager.set_guest_allocator([this](u64 size) {
            const GuestAddr at = next;
            next += static_cast<GuestAddr>((size + 15) & ~u64{15});
            return at;
        });
        manager.set_guest_call([this](GuestAddr fn, const u64* args, usize n, bool) -> u64 {
            Call c;
            c.fn = fn;
            c.args.assign(args, args + n);
            const u32 len = static_cast<u32>(args[4]);
            if (args[3] != 0 && len != 0) {
                c.info.resize(len);
                (void)memory.read_bytes(static_cast<GuestAddr>(args[3]), c.info.data(), len);
            }
            calls.push_back(std::move(c));
            return 0;
        });
        exports = create_wininet_thunks(manager);
    }

    u64 call(const char* name, std::initializer_list<u64> args) {
        if (is64) cpu.init_long_mode(); else cpu.init_protected_mode();
        cpu.gpr.rsp = 0x2F000;
        u64* registers[] = {&cpu.gpr.rcx, &cpu.gpr.rdx, &cpu.gpr.r8, &cpu.gpr.r9};
        unsigned index = 0;
        for (u64 value : args) {
            if (is64 && index < 4) *registers[index] = value;
            else if (is64) (void)memory.write_u64(cpu.gpr.rsp + 0x28 + (index - 4) * 8, value);
            else (void)memory.write_u32(cpu.gpr.rsp + 4 + index * 4, static_cast<u32>(value));
            ++index;
        }
        for (auto& e : exports.entries) {
            if (e.name == name) {
                e.handler(marshaler);
                return is64 ? cpu.gpr.rax : (cpu.gpr.rax & 0xFFFFFFFFu);
            }
        }
        ADD_FAILURE() << "no export " << name;
        return 0;
    }

    struct Call {
        GuestAddr fn = 0;
        std::vector<u64> args;
        std::vector<u8> info;
    };

    bool is64 = false;
    GuestAddr next = kScratch;
    GuestMemory memory;
    cpu::CpuState cpu;
    Marshaler marshaler{memory};
    WinInetManager manager;
    DllExports exports;
    std::vector<Call> calls;
};

TEST_P(WinInetContract, CanonicalizeMatchesEveryProbedUrlAndFlag) {
    const std::regex row(R"(^canonW u=(\d+) f=0x([0-9a-f]+) ok=(\d) err=(\d+) len=(\d+) out=(.*) shlwapi)");
    usize checked = 0;
    for (const auto& line : expected_lines(GetParam())) {
        std::smatch mt;
        if (!std::regex_search(line, mt, row)) continue;
        const usize u = std::stoul(mt[1]);
        const u32 flags = static_cast<u32>(std::stoul(mt[2], nullptr, 16));
        ASSERT_LT(u, std::size(kUrls));
        ASSERT_EQ(mt[3], "1") << line;
        std::u16string url;
        for (const unsigned char c : std::string(kUrls[u])) url.push_back(c);  // Windows-1252 = Latin-1 here
        const auto r = wininet_url::canonicalize(url, flags);
        std::string expected_text = mt[6];
        while (!expected_text.empty() && expected_text.back() == ' ') expected_text.pop_back();
        EXPECT_EQ(r.text, unquote(expected_text)) << line;
        ++checked;
    }
    EXPECT_EQ(checked, std::size(kUrls) * 14);
}

TEST_P(WinInetContract, CanonicalizeBufferSizingAndNullArguments) {
    const GuestAddr url = kBase + 0x100, wurl = kBase + 0x200, buf = kBase + 0x400, len = kBase + 0x80;
    (void)marshaler.write_ansi_string(url, "http://host/a b");
    (void)marshaler.write_wide_string(wurl, "http://host/a b");
    const std::regex size_row(R"(^size([AW]) in=(\d+) ok=(\d) err=(\d+) len=(\d+))");
    usize checked = 0;
    for (const auto& line : expected_lines(GetParam())) {
        std::smatch mt;
        if (!std::regex_search(line, mt, size_row)) continue;
        const bool wide = mt[1] == "W";
        std::vector<u8> fill(256, 0x5a);
        (void)memory.write_bytes(buf, fill.data(), fill.size());
        (void)memory.write_u32(len, static_cast<u32>(std::stoul(mt[2])));
        set_last_error(0xdead);
        const u64 ok = call(wide ? "InternetCanonicalizeUrlW" : "InternetCanonicalizeUrlA",
                            {wide ? wurl : url, buf, len, 0});
        EXPECT_EQ(ok, std::stoul(mt[3])) << line;
        if (ok == 0) {
            EXPECT_EQ(get_last_error(), std::stoul(mt[4])) << line;
            EXPECT_EQ(memory.read_u8(buf).value_or(0), 0x5a) << line;
        } else {
            const u16 term = wide ? memory.read_u16(buf + 34).value_or(1) : memory.read_u8(buf + 17).value_or(1);
            EXPECT_EQ(term, 0) << line;
        }
        EXPECT_EQ(memory.read_u32(len).value_or(0), std::stoul(mt[5])) << line;
        ++checked;
    }
    EXPECT_EQ(checked, 12u);
    // nullbufA/nullbufW/nulllen*/nullurl*: ERROR_INVALID_PARAMETER, length untouched.
    for (const char* name : {"InternetCanonicalizeUrlA", "InternetCanonicalizeUrlW"}) {
        const GuestAddr u = name[23] == 'W' ? wurl : url;
        (void)memory.write_u32(len, 10);
        EXPECT_EQ(call(name, {u, 0, len, 0}), 0u);
        EXPECT_EQ(get_last_error(), 87u);
        EXPECT_EQ(memory.read_u32(len).value_or(0), 10u);
        EXPECT_EQ(call(name, {u, buf, 0, 0}), 0u);
        EXPECT_EQ(get_last_error(), 87u);
        (void)memory.write_u32(len, 16);
        EXPECT_EQ(call(name, {0, buf, len, 0}), 0u);
        EXPECT_EQ(get_last_error(), 87u);
        EXPECT_EQ(memory.read_u32(len).value_or(0), 16u);
    }
}

TEST_P(WinInetContract, LastResponseInfoIsEmptyForEveryThread) {
    // respA/respW fresh and after-http: TRUE, error 0, length 0, an empty string.
    const GuestAddr err = kBase + 0x80, buf = kBase + 0x400, len = kBase + 0x90;
    for (const char* name : {"InternetGetLastResponseInfoA", "InternetGetLastResponseInfoW"}) {
        (void)memory.write_u32(err, 0x77);
        (void)memory.write_u32(len, 16);
        (void)memory.write_u32(buf, 0x5a5a5a5a);
        set_last_error(0xdead);
        EXPECT_EQ(call(name, {err, buf, len}), 1u);
        EXPECT_EQ(get_last_error(), 0u);
        EXPECT_EQ(memory.read_u32(err).value_or(1), 0u);
        EXPECT_EQ(memory.read_u32(len).value_or(1), 0u);
        EXPECT_EQ(name[27] == 'W' ? memory.read_u16(buf).value_or(1) : memory.read_u8(buf).value_or(1), 0);
        (void)memory.write_u32(len, 0);
        EXPECT_EQ(call(name, {err, 0, len}), 1u);
        EXPECT_EQ(memory.read_u32(len).value_or(1), 0u);
    }
}

TEST_P(WinInetContract, SetStatusCallbackReturnsAndErrors) {
    const u64 invalid = is64 ? ~0ull : 0xFFFFFFFFull;
    const u64 cb = 0x401000, other = 0x402000;
    std::map<std::string, std::pair<std::string, u32>> rows;
    const std::regex row(R"(^setcb (\S+) ret=(\S+) gle=(\d+))");
    for (const auto& line : expected_lines(GetParam())) {
        std::smatch mt;
        if (std::regex_search(line, mt, row)) rows[mt[1]] = {mt[2], static_cast<u32>(std::stoul(mt[3]))};
    }
    ASSERT_EQ(rows.size(), 10u);
    const auto check = [&](const char* tag, u64 ret, u64 expected_value) {
        const auto& [text, gle] = rows.at(tag);
        const u64 want = text == "INVALID" ? invalid : text == "NULL" ? 0 : expected_value;
        EXPECT_EQ(ret, want) << tag;
        if (gle != 0) EXPECT_EQ(get_last_error(), gle) << tag;
    };
    check("null-handle", call("InternetSetStatusCallback", {0, cb}), 0);
    check("bogus-handle", call("InternetSetStatusCallback", {0x1234, cb}), 0);
    const u64 s = call("InternetOpenA", {0, 1, 0, 0, 0});
    check("first", call("InternetSetStatusCallback", {s, cb}), 0);
    check("second", call("InternetSetStatusCallbackW", {s, other}), cb);
    check("clear", call("InternetSetStatusCallbackA", {s, 0}), other);
    check("clear-again", call("InternetSetStatusCallbackA", {s, 0}), 0);
    check("set-invalid", call("InternetSetStatusCallbackA", {s, invalid}), 0);
    check("after-invalid", call("InternetSetStatusCallbackA", {s, 0}), invalid);
    (void)call("InternetCloseHandle", {s});
    check("closed-handle", call("InternetSetStatusCallback", {s, cb}), 0);
    const u64 s2 = call("InternetOpenA", {0, 1, 0, 0, 0});
    (void)call("InternetSetStatusCallbackA", {s2, cb});
    const u64 c = call("InternetConnectA", {s2, 0, 80, 0, 0, 3, 0, 0});
    check("child-inherits", call("InternetSetStatusCallbackA", {c, other}), cb);
}

TEST_P(WinInetContract, HandleCreatedAndClosingNotifications) {
    // seq ansi-ctx / ansi-reqctx-only: HANDLE_CREATED (60) goes to the parent
    // with the new handle's context and the new handle as a pointer-sized
    // value; HANDLE_CLOSING (70) to the closing handle; nothing for a zero
    // context.
    const u64 cb = 0x401000;
    const u32 ptr = is64 ? 8u : 4u;
    const auto handle_of = [&](const std::vector<u8>& info) {
        u64 v = 0;
        for (usize i = 0; i < info.size(); ++i) v |= static_cast<u64>(info[i]) << (8 * i);
        return v;
    };
    for (const bool connect_ctx : {true, false}) {
        calls.clear();
        const u64 s = call("InternetOpenA", {0, 1, 0, 0, 0});
        (void)call("InternetSetStatusCallbackA", {s, cb});
        const u64 c = call("InternetConnectA", {s, 0, 80, 0, 0, 3, 0, connect_ctx ? 0x11u : 0u});
        const u64 r = call("HttpOpenRequestA", {c, 0, 0, 0, 0, 0, 0, 0x22});
        (void)call("InternetCloseHandle", {r});
        (void)call("InternetCloseHandle", {c});
        (void)call("InternetCloseHandle", {s});
        std::vector<std::tuple<u64, u64, u64, u64>> seen;  // h, ctx, status, info handle
        for (const auto& k : calls) {
            EXPECT_EQ(k.fn, cb);
            EXPECT_EQ(k.info.size(), ptr);
            seen.emplace_back(k.args[0], k.args[1], k.args[2], handle_of(k.info));
        }
        std::vector<std::tuple<u64, u64, u64, u64>> want;
        if (connect_ctx) want.emplace_back(s, 0x11, 60, c);
        want.emplace_back(c, 0x22, 60, r);
        want.emplace_back(r, 0x22, 70, r);
        if (connect_ctx) want.emplace_back(c, 0x11, 70, c);
        EXPECT_EQ(seen, want) << (connect_ctx ? "ansi-ctx" : "ansi-reqctx-only");
    }
}

TEST_P(WinInetContract, TimeoutOptionsDefaultsInheritanceAndValidation) {
    struct Row { u32 ok, gle, v; };
    std::map<std::string, Row> rows;  // "<kind> <tag> opt=<n>"
    const std::regex q(R"(^(query|set) (\S+) opt=(\d+) .*ok=(\d) gle=(\d+)(?: v=(\d+))?)");
    for (const auto& line : expected_lines(GetParam())) {
        std::smatch mt;
        if (!std::regex_search(line, mt, q)) continue;
        rows[std::string(mt[1]) + " " + std::string(mt[2]) + " opt=" + std::string(mt[3])] =
            Row{static_cast<u32>(std::stoul(mt[4])), static_cast<u32>(std::stoul(mt[5])),
                mt[6].matched ? static_cast<u32>(std::stoul(mt[6])) : 0u};
    }
    const GuestAddr value = kBase + 0x80, len = kBase + 0x84;
    const auto query = [&](const char* tag, u64 h, u32 opt) {
        (void)memory.write_u32(value, 0xabcdabcd);
        (void)memory.write_u32(len, 4);
        const u64 ok = call("InternetQueryOptionA", {h, opt, value, len});
        const Row& want = rows.at(std::string("query ") + tag + " opt=" + std::to_string(opt));
        EXPECT_EQ(ok, want.ok) << tag << " " << opt;
        if (ok) EXPECT_EQ(memory.read_u32(value).value_or(0), want.v) << tag << " " << opt;
        else EXPECT_EQ(get_last_error(), want.gle) << tag << " " << opt;
    };
    const auto set = [&](const char* tag, u64 h, u32 opt, u32 v, u32 length) {
        (void)memory.write_u32(value, v);
        const u64 ok = call("InternetSetOptionA", {h, opt, value, length});
        const Row& want = rows.at(std::string("set ") + tag + " opt=" + std::to_string(opt));
        EXPECT_EQ(ok, want.ok) << tag << " " << opt;
        if (!ok) EXPECT_EQ(get_last_error(), want.gle) << tag << " " << opt;
    };
    for (const u32 o : {2u, 3u, 5u, 6u, 7u, 8u}) {
        query("null-default", 0, o);
        const u64 s = call("InternetOpenA", {0, 1, 0, 0, 0});
        query("session-default", s, o);
        set("session", s, o, 1234, 4);
        query("session-after", s, o);
        const u64 c = call("InternetConnectA", {s, 0, 80, 0, 0, 3, 0, 0});
        query("connect-inherited", c, o);
        const u64 r = call("HttpOpenRequestA", {c, 0, 0, 0, 0, 0, 0, 0});
        query("request-inherited", r, o);
        set("request", r, o, 777, 4);
        query("request-after", r, o);
        query("connect-after-request-set", c, o);
        set("session-later", s, o, 999, 4);
        query("connect-after-session-later", c, o);
        query("request-after-session-later", r, o);
        set("len2", s, o, 5, 2);
        set("len8", s, o, 5, 8);
        EXPECT_EQ(call("InternetSetOptionA", {s, o, 0, 4}), 0u);
        EXPECT_EQ(get_last_error(), 87u);
        set("zero", s, o, 0, 4);
        query("session-zero", s, o);
        set("max", s, o, 0xFFFFFFFFu, 4);
        query("session-max", s, o);
        (void)memory.write_u32(len, 2);
        EXPECT_EQ(call("InternetQueryOptionA", {s, o, value, len}), 0u);
        EXPECT_EQ(get_last_error(), 122u);
        EXPECT_EQ(memory.read_u32(len).value_or(0), 4u);
        (void)memory.write_u32(len, 4);
        EXPECT_EQ(call("InternetQueryOptionW", {s, o, 0, len}), 0u);
        EXPECT_EQ(get_last_error(), 122u);
        (void)call("InternetCloseHandle", {r});
        (void)call("InternetCloseHandle", {c});
        (void)call("InternetCloseHandle", {s});
        set("null-handle", 0, o, 4321, 4);
        query("null-after", 0, o);
        const u64 s2 = call("InternetOpenA", {0, 1, 0, 0, 0});
        query("new-session-after-null-set", s2, o);
        (void)call("InternetCloseHandle", {s2});
    }
}

INSTANTIATE_TEST_SUITE_P(Bitness, WinInetContract, ::testing::Values(32, 64),
                         [](const auto& info) { return "x" + std::to_string(info.param == 32 ? 86 : 64); });

} // namespace
