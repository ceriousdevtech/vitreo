// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_vbscript_conformance.cpp
/// @brief Runs every VBScript probe in tools/oracle_probe/vbscript/scripts
/// through Vitreo's script host (wsh_host + the VBScript engine) and compares
/// stdout, stderr and the exit code byte for byte with what the real
/// cscript.exe printed on Windows 11 (tests/oracle_data/vbscript/<name>
/// .expected; <name>.x86.expected where SysWOW64 cscript differs).
///
/// The host here is a test double for the process (files, console, the
/// system message table); CreateObject has no COM, so the probes that need
/// COM classes (objects.vbs) run under `vitreo run` instead
/// (tools/oracle_probe/vbscript/oracle.py vitreo).

#include <gtest/gtest.h>

#include "winapi/script/vbscript/vbs_engine.hpp"
#include "winapi/script/wsh/wsh_host.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/nls/codepage_convert.hpp"

#include <filesystem>
#include <fstream>
#include <sstream>

using namespace vitreo;
using namespace vitreo::winapi;
namespace fs = std::filesystem;

namespace {

const fs::path kRepo = fs::path(__FILE__).parent_path().parent_path().parent_path().parent_path();
const fs::path kScripts = kRepo / "tests" / "oracle_data" / "vbscript" / "scripts";
const fs::path kExpected = kRepo / "tests" / "oracle_data" / "vbscript";

/// Probes that create COM objects (no COM in this host).
const char* const kNeedsCom[] = {"objects"};

std::string read_bytes(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

std::string oem(std::u16string_view s) {
    std::string out(s.size() * 2 + 4, '\0');
    const u8 def = '?';
    auto r = codepage::wide_to_multi_byte(codepage::kOemCodePage, 0, reinterpret_cast<const u16*>(s.data()), s.size(),
                                          reinterpret_cast<u8*>(out.data()), out.size(), &def, false);
    out.resize(r.count);
    return out;
}

class NoComHost final : public vbscript::EngineHost {
public:
    vbscript::HRESULT create_object(const std::u16string&, const std::u16string&, vbscript::Value&) override {
        return vbscript::hr::REGDB_E_CLASSNOTREG;
    }
    vbscript::HRESULT get_object(const std::u16string*, const std::u16string*, vbscript::Value&) override {
        return vbscript::hr::MK_E_UNAVAILABLE;
    }
    vbscript::HRESULT message_box(const std::u16string&, i32, const std::u16string&, i32&) override {
        return vbscript::hr::E_FAIL;
    }
    vbscript::HRESULT input_box(const std::u16string&, const std::u16string&, const std::u16string&,
                                std::optional<std::u16string>&) override {
        return vbscript::hr::E_FAIL;
    }
    u32 user_lcid() override { return 0x0409; }
    vbscript::LocaleInfo locale(u32 lcid) override {
        // The oracle machine's en-US (Windows 11 defaults).
        vbscript::LocaleInfo l = vbscript::LocaleInfo::en_us();
        l.lcid = lcid;
        return l;
    }
};

class TestHost final : public wsh::WshHost {
public:
    std::string out, err;
    NoComHost com;

    void write_stdout(std::u16string_view t) override { out += oem(t); }
    void write_stderr(std::u16string_view t) override { err += oem(t); }
    std::optional<std::u16string> read_stdin_line() override { return std::nullopt; }
    bool stdin_at_end() override { return true; }
    std::optional<std::vector<u8>> read_file(const std::u16string& path) override {
        // C:\vvbsprobe\scripts\<name>.vbs, deployed with CRLF.
        const std::string p = vbscript::to_utf8(path);
        const usize slash = p.find_last_of('\\');
        const fs::path file = kScripts / p.substr(slash + 1);
        if (!fs::exists(file)) return std::nullopt;
        std::string data = read_bytes(file);
        std::string crlf;
        for (char c : data) {
            if (c == '\r') continue;
            if (c == '\n') crlf += "\r\n";
            else crlf.push_back(c);
        }
        return std::vector<u8>(crlf.begin(), crlf.end());
    }
    std::u16string full_path(const std::u16string& p) override { return p; }
    std::u16string system_message(vbscript::HRESULT h) override {
        const u32 u = static_cast<u32>(h);
        const char* m = (u & 0xFFFF0000u) == 0x80070000u ? lookup_error_message(u & 0xFFFFu) : lookup_error_message(u);
        return m != nullptr ? vbscript::to_u16(std::string(m) + "\r\n") : u"";
    }
    std::u16string executable_path() override { return u"C:\\Windows\\System32\\cscript.exe"; }
    void sleep(u32) override {}
    vbscript::EngineHost& engine_host() override { return com; }
    void message_window(const std::u16string&, const std::u16string&) override {}
};

std::string compose(const std::string& out, const std::string& err, u32 code) {
    return "#stdout " + std::to_string(out.size()) + "\n" + out + "\n#stderr " + std::to_string(err.size()) + "\n" +
           err + "\n#exit " + std::to_string(code) + "\n";
}

std::vector<std::string> probe_names() {
    std::vector<std::string> names;
    for (const auto& e : fs::directory_iterator(kScripts)) {
        if (e.path().extension() != ".vbs") continue;
        const std::string n = e.path().stem().string();
        bool skip = false;
        for (const char* s : kNeedsCom) skip = skip || n == s;
        if (!skip && fs::exists(kExpected / (n + ".expected"))) names.push_back(n);
    }
    std::sort(names.begin(), names.end());
    return names;
}

/// The first differing line of two outputs, for the failure message.
std::string first_difference(const std::string& want, const std::string& got) {
    std::istringstream a(want), b(got);
    std::string la, lb;
    int line = 0;
    auto next = [](std::istringstream& in, std::string& l) {
        while (std::getline(in, l))
            if (l.rfind("#stdout", 0) != 0 && l.rfind("#stderr", 0) != 0) return true;
        return false;
    };
    while (true) {
        const bool ha = next(a, la);
        const bool hb = next(b, lb);
        ++line;
        if (!ha && !hb) return "(identical)";
        if (la != lb || ha != hb)
            return "line " + std::to_string(line) + "\n  want: " + (ha ? la : "<end>") + "\n  got:  " + (hb ? lb : "<end>");
    }
}

class VbscriptConformance : public ::testing::TestWithParam<std::string> {};

TEST_P(VbscriptConformance, MatchesCscript) {
    const std::string name = GetParam();
    TestHost host;
    const std::u16string script = vbscript::to_u16("C:\\vvbsprobe\\scripts\\" + name + ".vbs");
    const u32 code = wsh::run_script_host(host, {u"//nologo", script}, false);
    const std::string got = compose(host.out, host.err, code);
    // The x64 cscript run (System32): this host is the 64-bit one.
    const std::string want = read_bytes(kExpected / (name + ".expected"));
    if (const char* dump = std::getenv("VBS_DUMP"); dump != nullptr && name == dump) std::fprintf(stderr, "%s", got.c_str());
    EXPECT_TRUE(want == got) << name << ": " << first_difference(want, got);
}

INSTANTIATE_TEST_SUITE_P(Probes, VbscriptConformance, ::testing::ValuesIn(probe_names()),
                         [](const ::testing::TestParamInfo<std::string>& info) { return info.param; });

}  // namespace
