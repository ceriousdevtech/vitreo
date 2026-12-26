// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_oleaut32_date_frame.cpp
/// @brief oleaut32 #184 SystemTimeToVariantTime, #114 VarBstrFromDate and
///        #417 OleCreatePropertyFrame. Expected values:
///        tests/oracle_data/ole_moniker_storage_date_probe{32,64}.expected
///        (tools/oracle_probe/ole_moniker_storage_date_probe.c, Windows 11):
///        st2vt, bstrdate / nls / locale and xbstrdate / xnls / xlocale rows,
///        frame rows. The NLS answers VarBstrFromDate is built from come from
///        the same file (the probed short-date and time pictures).

#include <gtest/gtest.h>

#include "core/cpu/state/cpu_state.hpp"
#include "core/memory/guest_memory.hpp"
#include "winapi/com/oleaut32/oleaut32.hpp"
#include "winapi/com/oleaut32/oleaut32_date_frame.hpp"
#include "winapi/core/marshaler.hpp"

#include <cstring>
#include <fstream>
#include <map>
#include <regex>
#include <string>
#include <vector>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::oleaut_date;

namespace {

std::vector<std::string> expected_lines(int bits) {
    std::ifstream in(std::string(VITREO_ORACLE_PROBE_DIR) + "/ole_moniker_storage_date_probe" +
                     std::to_string(bits) + ".expected");
    std::vector<std::string> lines;
    for (std::string line; std::getline(in, line);) lines.push_back(line);
    return lines;
}

std::u16string unquote(const std::string& quoted) {
    std::u16string out;
    for (usize i = 1; i + 1 < quoted.size(); ++i) {
        if (quoted[i] == '\\' && quoted[i + 1] == 'u') {
            out.push_back(static_cast<char16_t>(std::stoul(quoted.substr(i + 2, 4), nullptr, 16)));
            i += 5;
        } else {
            out.push_back(static_cast<unsigned char>(quoted[i]));
        }
    }
    return out;
}

/// GetTimeFormatW with lpFormat NULL for a probed LOCALE_STIMEFORMAT
/// picture (h/hh/H/HH/m/mm/s/ss/tt, en-US designators).
std::u16string format_time(const std::u16string& picture, const Civil& c) {
    std::u16string out;
    const auto num = [&](u32 v, usize w) {
        std::u16string s;
        do { s.insert(s.begin(), static_cast<char16_t>(u'0' + v % 10)); v /= 10; } while (v);
        while (s.size() < w) s.insert(s.begin(), u'0');
        out += s;
    };
    for (usize i = 0; i < picture.size();) {
        const char16_t ch = picture[i];
        usize run = 1;
        while (i + run < picture.size() && picture[i + run] == ch) ++run;
        if (ch == u'h') num(c.hour % 12 == 0 ? 12 : c.hour % 12, run);
        else if (ch == u'H') num(c.hour, run);
        else if (ch == u'm') num(c.minute, run);
        else if (ch == u's') num(c.second, run);
        else if (ch == u't') out += c.hour < 12 ? (run == 1 ? u"A" : u"AM") : (run == 1 ? u"P" : u"PM");
        else out.append(run, ch);
        i += run;
    }
    return out;
}

// ole_moniker_storage_date_probe.c date_cases / date_extra inputs.
const double kDates[] = {0.0, 1.0, 2.5, -1.25, 36526.0, 45000.75, 45000.0000115740740, 0.5, 2958465.99999, 2958466.0,
                         -657434.0, -657434.5, -657435.0, 1e10, 10958.0, 47848.0, 11323.0, 0.999999, -0.5,
                         36526.5000057870};
const std::map<std::string, double> kExtraDates{{"1.00", 1.0}, {"36526.25", 36526.25}, {"10958.00", 10958.0},
                                                {"11323.00", 11323.0}, {"47848.00", 47848.0}, {"47483.00", 47483.0},
                                                {"2958465.00", 2958465.0}};

struct Locale {
    std::u16string short_date, time_format, calendar;
    std::map<std::string, std::u16string> nls_dates;  // date key -> GetDateFormatW(DATE_SHORTDATE)
};

class DateTest : public ::testing::TestWithParam<int> {
protected:
    void SetUp() override {
        lines = expected_lines(GetParam());
        ASSERT_FALSE(lines.empty());
        std::smatch mt;
        const std::regex loc409(R"(^locale 0x409 (sshortdate|stimeformat)=(".*"))");
        const std::regex xloc(R"(^xlocale 0x([0-9a-f]+) sshortdate=(".*") icalendartype=(".*") stimeformat=(".*"))");
        const std::regex nls(R"(^nls d=(\d+) lcid=0x409 date=(".*") time=)");
        const std::regex xnls(R"(^xnls v=(\S+) lcid=0x([0-9a-f]+) date=(".*"))");
        for (const auto& line : lines) {
            if (std::regex_search(line, mt, loc409)) {
                (mt[1] == "sshortdate" ? locales[0x409].short_date : locales[0x409].time_format) = unquote(mt[2]);
                locales[0x409].calendar = u"1";
            } else if (std::regex_search(line, mt, xloc)) {
                Locale& l = locales[static_cast<u32>(std::stoul(mt[1], nullptr, 16))];
                l.short_date = unquote(mt[2]);
                l.calendar = unquote(mt[3]);
                l.time_format = unquote(mt[4]);
            } else if (std::regex_search(line, mt, nls)) {
                locales[0x409].nls_dates[mt[1]] = unquote(mt[2]);
            } else if (std::regex_search(line, mt, xnls)) {
                locales[static_cast<u32>(std::stoul(mt[2], nullptr, 16))].nls_dates[mt[1]] = unquote(mt[3]);
            }
        }
        // LOCALE_USER_DEFAULT, LOCALE_SYSTEM_DEFAULT and 0 are en-US on the
        // probed machine ("user_default_lcid=0x409").
        for (const u32 alias : {0x400u, 0x800u, 0u}) locales[alias] = locales[0x409];
    }

    Nls nls_for(u32 lcid, const std::string& key) {
        Nls n;
        n.locale_info = [this, lcid](u32 lctype) -> std::optional<std::u16string> {
            auto it = locales.find(lcid);
            if (it == locales.end()) return std::nullopt;
            if (lctype == 0x1F) return it->second.short_date;
            if (lctype == 0x1009) return it->second.calendar;
            ADD_FAILURE() << "unexpected LCTYPE 0x" << std::hex << lctype;
            return std::nullopt;
        };
        n.date = [this, lcid, key](const Civil&, const std::u16string*) -> std::optional<std::u16string> {
            auto it = locales.find(lcid);
            if (it == locales.end()) return std::nullopt;
            auto d = it->second.nls_dates.find(key);
            if (d == it->second.nls_dates.end() || d->second.empty()) return std::nullopt;
            return d->second;
        };
        n.time = [this, lcid](const Civil& c) -> std::optional<std::u16string> {
            auto it = locales.find(lcid);
            if (it == locales.end()) return std::nullopt;
            return format_time(it->second.time_format, c);
        };
        return n;
    }

    std::vector<std::string> lines;
    std::map<u32, Locale> locales;
};

TEST_P(DateTest, SystemTimeToVariantTimeMatchesEveryProbedCase) {
    struct Case { const char* tag; Civil st; };
    const auto c = [](u16 y, u16 mo, u16 dow, u16 d, u16 h, u16 mi, u16 s) { return Civil{y, mo, dow, d, h, mi, s}; };
    const std::vector<Case> cases{
        {"2000-01-01", c(2000, 1, 0, 1, 0, 0, 0)},   {"1899-12-30", c(1899, 12, 0, 30, 0, 0, 0)},
        {"1899-12-29-06h", c(1899, 12, 0, 29, 6, 0, 0)}, {"ms500", c(2000, 1, 0, 1, 12, 0, 0)},
        {"ms999", c(2000, 1, 0, 1, 12, 0, 0)},       {"ms1000", c(2000, 1, 0, 1, 12, 0, 0)},
        {"dow9", c(2000, 1, 9, 1, 0, 0, 0)},         {"y0", c(0, 1, 0, 1, 0, 0, 0)},
        {"y29", c(29, 1, 0, 1, 0, 0, 0)},            {"y30", c(30, 1, 0, 1, 0, 0, 0)},
        {"y99", c(99, 1, 0, 1, 0, 0, 0)},            {"y31", c(31, 1, 0, 1, 0, 0, 0)},
        {"y49", c(49, 1, 0, 1, 0, 0, 0)},            {"y50", c(50, 1, 0, 1, 0, 0, 0)},
        {"y51", c(51, 1, 0, 1, 0, 0, 0)},            {"y100", c(100, 1, 0, 1, 0, 0, 0)},
        {"y1600", c(1600, 2, 0, 29, 0, 0, 0)},       {"y9999", c(9999, 12, 0, 31, 23, 59, 59)},
        {"y10000", c(10000, 1, 0, 1, 0, 0, 0)},      {"m0", c(2000, 0, 0, 1, 0, 0, 0)},
        {"m13", c(2000, 13, 0, 1, 0, 0, 0)},         {"d0", c(2000, 1, 0, 0, 0, 0, 0)},
        {"feb30", c(2001, 2, 0, 30, 0, 0, 0)},       {"feb29-leap", c(2000, 2, 0, 29, 0, 0, 0)},
        {"feb29-nonleap", c(1900, 2, 0, 29, 0, 0, 0)}, {"d32", c(2000, 1, 0, 32, 0, 0, 0)},
        {"h24", c(2000, 1, 0, 1, 24, 0, 0)},         {"h23", c(2000, 1, 0, 1, 23, 59, 59)},
        {"mi60", c(2000, 1, 0, 1, 0, 60, 0)},        {"s60", c(2000, 1, 0, 1, 0, 0, 60)},
        {"1800-06-15-18h", c(1800, 6, 0, 15, 18, 0, 0)}, {"1899-12-30-12h", c(1899, 12, 0, 30, 12, 0, 0)},
        {"1899-12-29-12h", c(1899, 12, 0, 29, 12, 0, 0)}, {"2024-07-04-13:14:15", c(2024, 7, 0, 4, 13, 14, 15)}};
    std::map<std::string, std::pair<int, std::string>> rows;
    const std::regex row(R"(^st2vt (\S+) ret=(\d) v=\S+ bits=0x([0-9a-f]+))");
    for (const auto& line : lines) {
        std::smatch mt;
        if (std::regex_search(line, mt, row)) rows[mt[1]] = {std::stoi(mt[2]), mt[3]};
    }
    for (const auto& k : cases) {
        const auto& [ret, bits_text] = rows.at(k.tag);
        const auto v = system_time_to_variant(k.st);
        EXPECT_EQ(v.has_value(), ret == 1) << k.tag;
        if (v) {
            u64 bits = 0;
            std::memcpy(&bits, &*v, 8);
            EXPECT_EQ(bits, std::stoull(bits_text, nullptr, 16)) << k.tag;
        }
    }
}

TEST_P(DateTest, VarBstrFromDateMatchesProbedLocalesAndFlags) {
    const std::regex row(R"(^bstrdate d=(\d+) lcid=0x([0-9a-f]+) f=0x([0-9a-f]+) hr=0x([0-9a-f]+) out=(.*)$)");
    const std::regex xrow(R"(^xbstrdate v=(\S+) lcid=0x([0-9a-f]+) f=0x([0-9a-f]+) hr=0x([0-9a-f]+) out=(.*)$)");
    usize checked = 0;
    for (const auto& line : lines) {
        std::smatch mt;
        double date = 0;
        std::string key;
        if (std::regex_search(line, mt, row)) {
            key = mt[1];
            date = kDates[std::stoul(mt[1])];
        } else if (std::regex_search(line, mt, xrow)) {
            key = mt[1];
            date = kExtraDates.at(mt[1]);
        } else {
            continue;
        }
        const u32 lcid = static_cast<u32>(std::stoul(mt[2], nullptr, 16));
        const u32 flags = static_cast<u32>(std::stoul(mt[3], nullptr, 16));
        const u32 hr = static_cast<u32>(std::stoul(mt[4], nullptr, 16));
        // Locales whose pictures the probe did not record, and Arabic
        // (Saudi), whose time designators it did not record either.
        if (lcid != 0x9999 && (!locales.contains(lcid) || lcid == 0x401)) continue;
        const oleaut_date::Result r = bstr_from_date(date, flags, nls_for(lcid, key));
        EXPECT_EQ(r.hr, hr) << line;
        if (hr == 0) EXPECT_EQ(r.text, unquote(mt[5])) << line;
        ++checked;
    }
    EXPECT_GE(checked, 400u);
}

TEST(OleAut32DateFrameExports, OrdinalsNamesAndArgumentDecoding) {
    OleAut32Manager mgr;
    DllExports exports = create_oleaut32_thunks(mgr);
    std::map<std::string, ExportEntry*> by_name;
    for (auto& e : exports.entries) by_name[e.name] = &e;
    // oleaut32.lib 10.0.26100.0 (x86 _SystemTimeToVariantTime@8,
    // _VarBstrFromDate@20, _OleCreatePropertyFrame@44; x64 same ordinals).
    ASSERT_TRUE(by_name.contains("SystemTimeToVariantTime"));
    ASSERT_TRUE(by_name.contains("VarBstrFromDate"));
    ASSERT_TRUE(by_name.contains("OleCreatePropertyFrame"));
    EXPECT_EQ(by_name["SystemTimeToVariantTime"]->ordinal, 184);
    EXPECT_EQ(by_name["VarBstrFromDate"]->ordinal, 114);
    EXPECT_EQ(by_name["OleCreatePropertyFrame"]->ordinal, 417);
    EXPECT_EQ(by_name["SystemTimeToVariantTime"]->stdcall_bytes, 8);
    EXPECT_EQ(by_name["VarBstrFromDate"]->stdcall_bytes, 20);
    EXPECT_EQ(by_name["OleCreatePropertyFrame"]->stdcall_bytes, 44);

    GuestMemory memory;
    ASSERT_TRUE(memory.map_region(0x10000, 0x20000, MemoryProtection::ReadWrite).is_ok());
    cpu::CpuState cpu;
    Marshaler m{memory};
    m.attach_cpu(cpu);
    for (const bool is64 : {false, true}) {
        const auto call = [&](const char* name, std::initializer_list<u64> args, double xmm0 = 0) {
            if (is64) cpu.init_long_mode(); else cpu.init_protected_mode();
            cpu.gpr.rsp = 0x2F000;
            u64* regs[] = {&cpu.gpr.rcx, &cpu.gpr.rdx, &cpu.gpr.r8, &cpu.gpr.r9};
            unsigned i = 0;
            for (u64 v : args) {
                if (is64 && i < 4) *regs[i] = v;
                else if (is64) (void)memory.write_u64(cpu.gpr.rsp + 0x28 + (i - 4) * 8, v);
                else (void)memory.write_u32(cpu.gpr.rsp + 4 + i * 4, static_cast<u32>(v));
                ++i;
            }
            std::memcpy(&cpu.sse.xmm[0].u64_[0], &xmm0, 8);
            by_name[name]->handler(m);
            return static_cast<u32>(cpu.gpr.rax);
        };
        // SystemTimeToVariantTime: st2vt 2024-07-04-13:14:15 and y10000.
        const u16 st[8] = {2024, 7, 0, 4, 13, 14, 15, 0};
        (void)memory.write_bytes(0x10000, reinterpret_cast<const u8*>(st), 16);
        (void)memory.write_u64(0x10100, 0);
        EXPECT_EQ(call("SystemTimeToVariantTime", {0x10000, 0x10100}), 1u);
        EXPECT_EQ(memory.read_u64(0x10100).value_or(0), 0x40e634b1a6666666ull);
        const u16 bad[8] = {10000, 1, 0, 1, 0, 0, 0, 0};
        (void)memory.write_bytes(0x10000, reinterpret_cast<const u8*>(bad), 16);
        (void)memory.write_u64(0x10100, 0x1234);
        EXPECT_EQ(call("SystemTimeToVariantTime", {0x10000, 0x10100}), 0u);
        EXPECT_EQ(memory.read_u64(0x10100).value_or(0), 0x1234u);
        // VarBstrFromDate: pbstrOut is the fourth argument on x64 (the DATE
        // is XMM0) and the fifth stack slot on x86; NULL is refused.
        EXPECT_EQ(is64 ? call("VarBstrFromDate", {0, 0x409, 0, 0}, 1.0)
                       : call("VarBstrFromDate", {0, 0x3FF00000u, 0x409, 0, 0}),
                  0x80070057u);
        // OleCreatePropertyFrame frame null-objs / null-pages / zero-pages.
        (void)memory.write_u32(0x10300, 0x10400);
        EXPECT_EQ(call("OleCreatePropertyFrame", {0, 10, 20, 0, 1, 0, 1, 0x10500, 0x409, 0, 0}), 0x80070057u);
        EXPECT_EQ(call("OleCreatePropertyFrame", {0, 10, 20, 0, 1, 0x10300, 1, 0, 0x409, 0, 0}), 0x80070057u);
        EXPECT_EQ(call("OleCreatePropertyFrame", {0, 10, 20, 0, 1, 0x10300, 0, 0x10500, 0x409, 0, 0}), 0x80004005u);
    }
}

TEST(OleAut32Hijri, TabularCalendarMatchesProbedDates) {
    // bstrdate VAR_CALENDAR_HIJRI under en-US (M/d/yyyy).
    const struct { i64 day; u16 y, m, d; } rows[] = {
        {1, 1317, 8, 28}, {2, 1317, 8, 29}, {-1, 1317, 8, 26}, {36526, 1420, 9, 25}, {45000, 1444, 8, 23},
        {10958, 1348, 7, 30}, {47848, 1452, 9, 7}, {11323, 1349, 8, 11}, {2958465, 9666, 4, 3}, {-657434, 1, 1, 1}};
    for (const auto& r : rows) {
        const Civil c = hijri_from_day(r.day);
        EXPECT_EQ(c.year, r.y) << r.day;
        EXPECT_EQ(c.month, r.m) << r.day;
        EXPECT_EQ(c.day, r.d) << r.day;
    }
}

INSTANTIATE_TEST_SUITE_P(Bitness, DateTest, ::testing::Values(32, 64),
                         [](const auto& info) { return info.param == 32 ? "x86" : "x64"; });

} // namespace
