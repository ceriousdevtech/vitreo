/// @file test_uri_parse.cpp
/// @brief CreateUri's properties replayed from
///        tests/oracle_data/urlmon_download_probe{32,64}.expected ("uri" lines:
///        52 inputs under 11 Uri_CREATE_* flag sets, every IUri property).

#include <gtest/gtest.h>

#include <winapi/networking/urlmon/uri_parse.hpp>

#include <fstream>
#include <regex>
#include <sstream>
#include <string>
#include <vector>

using namespace vitreo;
using namespace vitreo::winapi;

namespace {

/// The probe's quoting: \" \\ and \uXXXX.
std::u16string unquote(const std::string& q) {
    std::u16string out;
    for (usize i = 1; i + 1 < q.size(); ++i) {
        if (q[i] == '\\' && i + 1 < q.size() - 1) {
            if (q[i + 1] == 'u') {
                out.push_back(static_cast<char16_t>(std::stoul(q.substr(i + 2, 4), nullptr, 16)));
                i += 5;
            } else {
                out.push_back(static_cast<char16_t>(q[i + 1]));
                i += 1;
            }
        } else {
            out.push_back(static_cast<char16_t>(static_cast<u8>(q[i])));
        }
    }
    return out;
}

std::string narrow(const std::u16string& s) {
    std::string out;
    for (char16_t c : s) {
        if (c < 0x80) out.push_back(static_cast<char>(c));
        else { char b[8]; std::snprintf(b, sizeof(b), "\\u%04x", c); out += b; }
    }
    return out;
}

struct Case {
    u32 flags = 0;
    std::u16string input;
    u32 hr = 0;
    u32 mask = 0;
    std::vector<std::pair<bool, std::u16string>> strings;   // has, value
    std::vector<std::pair<u32, u32>> dwords;                // hr, value
};

std::vector<Case> load(const char* name) {
    std::ifstream in(std::string(VITREO_SOURCE_DIR) + "/tests/oracle_data/" + name);
    std::vector<Case> cases;
    const std::regex head(R"(^uri flags=([0-9a-f]+) in=(".*") hr=([0-9a-f]+) out=\w+$)");
    const std::regex mask(R"(^  props hr=\w+ mask=([0-9a-f]+)$)");
    const std::regex str(R"(^  \w+ hr=(\w+) has=(\d) len_hr=\w+ len=\w+ v=(.*)$)");
    const std::regex dw(R"(^  \w+ hr=(\w+) has=\d v=([0-9a-f]+)$)");
    Case* cur = nullptr;
    for (std::string line; std::getline(in, line);) {
        std::smatch m;
        if (std::regex_match(line, m, head)) {
            cases.push_back({});
            cur = &cases.back();
            cur->flags = static_cast<u32>(std::stoul(m[1], nullptr, 16));
            cur->input = unquote(m[2]);
            cur->hr = static_cast<u32>(std::stoul(m[3], nullptr, 16));
        } else if (line.rfind("uri-", 0) == 0 || line.rfind("m ", 0) == 0 || line.rfind("==", 0) == 0) {
            cur = nullptr;
        } else if (cur && std::regex_match(line, m, mask)) {
            cur->mask = static_cast<u32>(std::stoul(m[1], nullptr, 16));
        } else if (cur && std::regex_match(line, m, str)) {
            cur->strings.emplace_back(m[2] == "1", unquote(m[3]));
        } else if (cur && std::regex_match(line, m, dw)) {
            cur->dwords.emplace_back(static_cast<u32>(std::stoul(m[1], nullptr, 16)),
                                     static_cast<u32>(std::stoul(m[2], nullptr, 16)));
        }
    }
    return cases;
}

TEST(IUriParse, ReplaysWindowsProperties) {
    for (const char* file : {"urlmon_download_probe64.expected", "urlmon_download_probe32.expected"}) {
        const auto cases = load(file);
        ASSERT_GT(cases.size(), 500u) << file;
        usize mismatches = 0;
        for (const auto& c : cases) {
            std::ostringstream why;
            const u32 flag_hr = uri::validate_flags(c.flags);
            const auto parsed = flag_hr ? std::nullopt : uri::parse(c.input, c.flags);
            const u32 hr = flag_hr ? flag_hr : parsed ? 0u : 0x80070057u;
            if (hr != c.hr) {
                why << " hr " << std::hex << hr << " want " << c.hr;
            } else if (parsed) {
                if (uri::property_mask(*parsed) != c.mask) why << " mask " << std::hex << uri::property_mask(*parsed) << " want " << c.mask;
                for (u32 p = 0; p < c.strings.size() && p <= uri::kStringLast; ++p) {
                    const auto& got = parsed->strings[p];
                    const bool has = got.has_value();
                    const std::u16string value = has ? *got : std::u16string{};
                    if (has != c.strings[p].first || value != c.strings[p].second) {
                        why << " prop" << p << "=" << (has ? narrow(value) : "-") << " want "
                            << (c.strings[p].first ? narrow(c.strings[p].second) : "-");
                    }
                }
                if (c.dwords.size() >= 3) {
                    if (parsed->host_type != c.dwords[0].second) why << " host_type " << parsed->host_type << " want " << c.dwords[0].second;
                    const u32 port_hr = parsed->port ? 0u : 1u;
                    const u32 port = parsed->port.value_or(0);
                    if (port_hr != c.dwords[1].first || port != c.dwords[1].second) why << " port " << port << " want " << c.dwords[1].second;
                    if (parsed->scheme != c.dwords[2].second) why << " scheme " << parsed->scheme << " want " << c.dwords[2].second;
                }
            }
            if (!why.str().empty()) {
                ++mismatches;
                ADD_FAILURE() << file << " flags=" << std::hex << c.flags << " in=" << narrow(c.input) << why.str();
            }
        }
        EXPECT_EQ(mismatches, 0u) << file;
    }
}

}  // namespace

// -----------------------------------------------------------------------------
// CoInternetParseUrl and the IUri object, through the exports.
// -----------------------------------------------------------------------------

#include <core/cpu/state/cpu_state.hpp>
#include <core/memory/guest_memory.hpp>
#include <winapi/core/marshaler.hpp>
#include <winapi/networking/urlmon/urlmon.hpp>

namespace {

class UrlmonExports : public ::testing::TestWithParam<bool> {
protected:
    static constexpr GuestAddr kData = 0x30000, kStack = 0x48000, kBstrs = 0x50000;
    void SetUp() override {
        ASSERT_TRUE(memory.map_region(kData, 0x20000, MemoryProtection::ReadWrite).is_ok());
        ASSERT_TRUE(memory.map_region(kBstrs, 0x10000, MemoryProtection::ReadWrite).is_ok());
        UrlmonManager::Services s;
        // SysAllocStringLen(NULL, n) from a bump area, as oleaut32 would.
        s.call = [this](GuestAddr fn, const u64* args, usize) -> u64 {
            if (fn != 0x7F100000) return 0;
            const u32 bytes = static_cast<u32>(args[1] * 2);
            const GuestAddr at = next_bstr + 4;
            (void)memory.write_u32(next_bstr, bytes);
            (void)memory.write_u16(at + bytes, 0);
            next_bstr += (bytes + 8 + 15) & ~15u;
            return at;
        };
        s.guest_export = [](std::string_view dll, std::string_view name) -> GuestAddr {
            return dll == "oleaut32.dll" && name == "SysAllocStringLen" ? 0x7F100000 : 0;
        };
        mgr.set_services(std::move(s));
        exports = create_urlmon_thunks(mgr);
    }
    bool x64() const { return GetParam(); }
    u32 call(const char* name, std::vector<u64> args) {
        cpu = cpu::CpuState{};
        if (x64()) cpu.init_long_mode(); else cpu.init_protected_mode();
        cpu.gpr.rsp = kStack;
        for (usize i = 0; i < args.size(); ++i) {
            if (x64()) {
                if (i == 0) cpu.gpr.rcx = args[i];
                else if (i == 1) cpu.gpr.rdx = args[i];
                else if (i == 2) cpu.gpr.r8 = args[i];
                else if (i == 3) cpu.gpr.r9 = args[i];
                else (void)memory.write_u64(kStack + 0x28 + (i - 4) * 8, args[i]);
            } else {
                (void)memory.write_u32(kStack + 4 + i * 4, static_cast<u32>(args[i]));
            }
        }
        marshaler.attach_cpu(cpu);
        for (auto& e : exports.entries) {
            if (e.name == name) { e.handler(marshaler); return static_cast<u32>(cpu.gpr.rax); }
        }
        ADD_FAILURE() << name;
        return ~0u;
    }
    GuestAddr wstr(GuestAddr at, const std::u16string& s) {
        for (usize i = 0; i < s.size(); ++i) (void)memory.write_u16(at + i * 2, s[i]);
        (void)memory.write_u16(at + s.size() * 2, 0);
        return at;
    }
    std::u16string rwstr(GuestAddr at) {
        std::u16string out;
        for (u32 i = 0; i < 2048; ++i) {
            const u16 c = memory.read_u16(at + i * 2).value_or(0);
            if (!c) break;
            out.push_back(static_cast<char16_t>(c));
        }
        return out;
    }
    u64 ptr(GuestAddr at) { return x64() ? memory.read_u64(at).value_or(0) : memory.read_u32(at).value_or(0); }

    GuestMemory memory;
    cpu::CpuState cpu;
    Marshaler marshaler{memory};
    UrlmonManager mgr{memory};
    DllExports exports;
    GuestAddr next_bstr = kBstrs;
};

/// Every "parse" line of the probe (13 URLs x 21 actions, their short-buffer
/// retries, the flag lines and the argument checks).
TEST_P(UrlmonExports, CoInternetParseUrlReplaysWindows) {
    std::ifstream in(std::string(VITREO_SOURCE_DIR) + "/tests/oracle_data/urlmon_download_probe" +
                     (x64() ? "64" : "32") + ".expected");
    const std::regex line_re(R"(^parse a=(\d+) url=(".*") hr=([0-9a-f]+) cch=([0-9a-f]+)(?: out=(.*))?$)");
    const std::regex small_re(R"(^  small cchResult=(\d+) hr=([0-9a-f]+) cch=([0-9a-f]+) first=([0-9a-f]+)$)");
    const std::regex flags_re(R"(^parseflags a=(\d+) flags=([0-9a-f]+) hr=([0-9a-f]+) cch=([0-9a-f]+)(?: out=(.*))?$)");
    const GuestAddr url = kData + 0x100, out = kData + 0x2000, pcch = kData + 0x80;
    std::u16string last_url;
    u32 last_action = 0;
    usize checked = 0;
    const auto run = [&](const std::u16string& u, u32 action, u32 flags, u32 cch) {
        wstr(url, u);
        std::vector<u8> fill(0x800, 0xCC);
        (void)memory.write_bytes(out, fill.data(), fill.size());
        (void)memory.write_u32(pcch, 0xDEAD);
        return call("CoInternetParseUrl", {url, action, flags, out, cch, pcch, 0});
    };
    for (std::string line; std::getline(in, line);) {
        std::smatch m;
        if (std::regex_match(line, m, line_re)) {
            last_url = unquote(m[2]);
            last_action = static_cast<u32>(std::stoul(m[1]));
            const u32 hr = run(last_url, last_action, 0, 1024);
            EXPECT_EQ(hr, std::stoul(m[3], nullptr, 16)) << line;
            EXPECT_EQ(memory.read_u32(pcch).value_or(0), std::stoul(m[4], nullptr, 16)) << line;
            if (m[5].matched && m[5] != "untouched") EXPECT_EQ(narrow(rwstr(out)), narrow(unquote(m[5]))) << line;
            ++checked;
        } else if (std::regex_match(line, m, small_re)) {
            const u32 hr = run(last_url, last_action, 0, static_cast<u32>(std::stoul(m[1])));
            EXPECT_EQ(hr, std::stoul(m[2], nullptr, 16)) << narrow(last_url) << " a=" << last_action << " " << line;
            EXPECT_EQ(memory.read_u32(pcch).value_or(0), std::stoul(m[3], nullptr, 16)) << narrow(last_url) << " " << line;
            EXPECT_EQ(memory.read_u16(out).value_or(0), std::stoul(m[4], nullptr, 16)) << narrow(last_url) << " " << line;
            ++checked;
        } else if (std::regex_match(line, m, flags_re)) {
            const u32 action = static_cast<u32>(std::stoul(m[1]));
            const std::u16string input = action == 10 ? u"C:\\a b\\c#d.txt"
                                       : action == 9 ? u"file:///C:/a%20b/c.txt" : u"http://h/a b/./c%41?x y#z w";
            const u32 hr = run(input, action, static_cast<u32>(std::stoul(m[2], nullptr, 16)), 512);
            EXPECT_EQ(hr, std::stoul(m[3], nullptr, 16)) << line;
            EXPECT_EQ(memory.read_u32(pcch).value_or(0), std::stoul(m[4], nullptr, 16)) << line;
            if (m[5].matched) EXPECT_EQ(narrow(rwstr(out)), narrow(unquote(m[5]))) << line;
            ++checked;
        }
    }
    EXPECT_GT(checked, 300u);
    // Argument checks (probe parse null-out / null-pcch / zero-cch / reserved / action0 / action99).
    wstr(url, u"http://h/");
    (void)memory.write_u32(pcch, 0xDEAD);
    EXPECT_EQ(call("CoInternetParseUrl", {url, 1, 0, 0, 64, pcch, 0}), 0x80070057u);
    EXPECT_EQ(memory.read_u32(pcch).value_or(0), 0xDEADu);
    EXPECT_EQ(call("CoInternetParseUrl", {url, 1, 0, out, 64, 0, 0}), 0x80070057u);
    EXPECT_EQ(call("CoInternetParseUrl", {url, 1, 0, out, 0, pcch, 0}), 0x80070057u);
    EXPECT_EQ(memory.read_u32(pcch).value_or(1), 0u);
    EXPECT_EQ(call("CoInternetParseUrl", {url, 1, 0, out, 64, pcch, 1}), 0u);
    EXPECT_EQ(memory.read_u32(pcch).value_or(0), 9u);
    (void)memory.write_u32(pcch, 0xDEAD);
    EXPECT_EQ(call("CoInternetParseUrl", {url, 0, 0, out, 64, pcch, 0}), 0x80004005u);
    EXPECT_EQ(call("CoInternetParseUrl", {url, 99, 0, out, 64, pcch, 0}), 0x80004005u);
    EXPECT_EQ(memory.read_u32(pcch).value_or(0), 0xDEADu);
}

TEST_P(UrlmonExports, CreateUriAndIUriMethods) {
    const GuestAddr in = kData + 0x100, out = kData + 0x80;
    EXPECT_EQ(call("CreateUri", {0, 0, 0, out}), 0x80070057u);
    EXPECT_EQ(call("CreateUri", {wstr(in, u"http://example.com/"), 0, 0, 0}), 0x80070057u);
    EXPECT_EQ(call("CreateUri", {in, 0x110, 0, out}), 0x80070057u);
    EXPECT_EQ(ptr(out), 0u);
    EXPECT_EQ(call("CreateUri", {in, 0x80000000u, 0, out}), 0x8007000Eu);
    EXPECT_EQ(call("CreateUri", {wstr(in, u"relative"), 0, 0, out}), 0x80070057u);
    ASSERT_EQ(call("CreateUri", {wstr(in, u"http://u:p@www.example.com:81/a/b.c?d#e"), 0, 0, out}), 0u);
    const GuestAddr uri = ptr(out);
    ASSERT_NE(uri, 0u);
    const GuestAddr b = kData + 0x90;
    ASSERT_EQ(call("_UrlmonUri_GetAbsoluteUri", {uri, b}), 0u);
    EXPECT_EQ(rwstr(ptr(b)), u"http://u:p@www.example.com:81/a/b.c?d#e");
    EXPECT_EQ(call("_UrlmonUri_GetPropertyBSTR", {uri, 6, 0, 0}), 0x80004003u);
    (void)memory.write_u64(b, 1);
    if (!x64()) (void)memory.write_u32(b, 1);
    EXPECT_EQ(call("_UrlmonUri_GetPropertyBSTR", {uri, 16, b, 0}), 0x80070057u);
    EXPECT_EQ(ptr(b), 1u);
    EXPECT_EQ(call("_UrlmonUri_GetPropertyBSTR", {uri, 6, b, 1}), 0x80070057u);
    const GuestAddr d = kData + 0xA0;
    (void)memory.write_u32(d, 0xDEAD);
    EXPECT_EQ(call("_UrlmonUri_GetPropertyDWORD", {uri, 6, d, 0}), 0x80070057u);
    EXPECT_EQ(memory.read_u32(d).value_or(1), 0u);
    EXPECT_EQ(call("_UrlmonUri_GetPort", {uri, d}), 0u);
    EXPECT_EQ(memory.read_u32(d).value_or(0), 0x51u);
    EXPECT_EQ(call("_UrlmonUri_GetZone", {uri, d}), 0x80004001u);
    EXPECT_EQ(memory.read_u32(d).value_or(0), 0xFFFFFFFFu);
    EXPECT_EQ(call("_UrlmonUri_HasProperty", {uri, 99, d}), 0u);
    EXPECT_EQ(memory.read_u32(d).value_or(0), 1u);
    EXPECT_EQ(call("_UrlmonUri_GetHost", {uri, 0}), 0x80004003u);
    // An absent property: S_FALSE with an empty BSTR.
    ASSERT_EQ(call("CreateUri", {wstr(in, u"about:blank"), 0, 0, kData + 0xB0}), 0u);
    EXPECT_EQ(call("_UrlmonUri_GetHost", {ptr(kData + 0xB0), b}), 1u);
    EXPECT_EQ(rwstr(ptr(b)), u"");
    // IsEqual.
    ASSERT_EQ(call("CreateUri", {wstr(in, u"HTTP://u:p@WWW.example.com:81/a/./x/../b.c?d#e"), 0, 0, kData + 0xC0}), 0u);
    EXPECT_EQ(call("_UrlmonUri_IsEqual", {uri, ptr(kData + 0xC0), d}), 0u);
    EXPECT_EQ(memory.read_u32(d).value_or(0), 1u);
    EXPECT_EQ(call("_UrlmonUri_IsEqual", {uri, 0, d}), 0u);
    EXPECT_EQ(memory.read_u32(d).value_or(1), 0u);
    EXPECT_EQ(call("_UrlmonUri_IsEqual", {uri, uri, 0}), 0x80004003u);
    EXPECT_EQ(call("_UrlmonUri_GetProperties", {uri, d}), 0u);
    EXPECT_EQ(call("_UrlmonUri_Release", {uri}), 0u);
}

INSTANTIATE_TEST_SUITE_P(Bitness, UrlmonExports, ::testing::Values(false, true));

}  // namespace
