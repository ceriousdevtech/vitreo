/// @file test_wine_staples_kernel32.cpp
/// @brief GetCalendarInfoA/W, IsValidLanguageGroup, SetSystemTime and
///        GetLargestConsoleWindowSize against Windows 11. The probe's own
///        lines are rebuilt and must appear in its Windows transcript
///        (tests/oracle_data/wine_staples_misc_probe{32,64}.expected).

#include "../wine_staples_test_support.hpp"

#include <winapi/kernel32/console/console.hpp>
#include <winapi/kernel32/locale/locale_string.hpp>
#include <winapi/kernel32/system/time.hpp>
#include <winapi/system/ntdll/object/handle.hpp>

#include <algorithm>
#include <fstream>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::wine_staples_test;

namespace {

std::string hex(u64 v, int digits) {
    static const char* d = "0123456789abcdef";
    std::string s(static_cast<usize>(digits), '0');
    for (int i = digits - 1; i >= 0; --i, v >>= 4) s[static_cast<usize>(i)] = d[v & 15];
    return s;
}

std::vector<std::string> expected_lines(bool x64) {
    std::ifstream in(std::string(VITREO_ORACLE_PROBE_DIR) + "/wine_staples_misc_probe" + (x64 ? "64" : "32") +
                     ".expected");
    std::vector<std::string> out;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        out.push_back(line);
    }
    return out;
}

class WineStaplesKernel32Test : public ::testing::TestWithParam<bool> {
protected:
    void SetUp() override {
        g.setup(GetParam());
        expected = expected_lines(GetParam());
        ASSERT_GT(expected.size(), 100u);
    }
    void expect_line(const std::string& line) {
        EXPECT_NE(std::find(expected.begin(), expected.end(), line), expected.end())
            << "not in Windows' transcript: " << line;
    }
    /// "name ret=<8> err=<8>", as the probe's T() prints it.
    void expect_t(const std::string& name, u64 ret) {
        expect_line(name + " ret=" + hex(ret, 8) + " err=" + hex(get_last_error(), 8));
    }
    GuestCall g;
    std::vector<std::string> expected;
};

// ---- GetCalendarInfo ----

class CalendarTest : public WineStaplesKernel32Test {
protected:
    void SetUp() override {
        WineStaplesKernel32Test::SetUp();
        exports = create_locale_string_thunks(mgr);
        w = find_export(exports, "GetCalendarInfoW");
        a = find_export(exports, "GetCalendarInfoA");
        ASSERT_NE(w, nullptr);
        ASSERT_NE(a, nullptr);
        buf = g.alloc(320);
        val = g.alloc(4);
    }
    /// The probe's cal_line().
    void cal_line(const std::string& tag, u32 lcid, u32 cal, u32 type) {
        std::vector<u8> fill(320, 0xCC);
        (void)g.memory.write_bytes(buf, fill.data(), fill.size());
        const u64 r = g.call(*w, {lcid, cal, type, buf, 160, 0});
        std::string l = tag + " lcid=" + hex(lcid, 4) + " cal=" + hex(cal, 2) + " type=" + hex(type, 8) +
                        " ret=" + hex(r & 0xFFFFFFFFu, 4) + " err=" + hex(get_last_error(), 8);
        const u32 n = static_cast<u32>(r);
        if (static_cast<i32>(n) > 0) {
            l += " s=\"";
            for (u32 i = 0; i < n; ++i) {
                const u16 ch = g.memory.read_u16(buf + 2 * i).value();
                if (ch == 0) l += "\\0";
                else if (ch < 0x20 || ch >= 0x7F) l += "\\u" + hex(ch, 4);
                else l.push_back(static_cast<char>(ch));
            }
            l += "\"";
            const u64 need = g.call(*w, {lcid, cal, type, 0, 0, 0});
            l += " need=" + hex(need & 0xFFFFFFFFu, 4) + " need_err=" + hex(get_last_error(), 8);
        }
        (void)g.memory.write_u32(val, 0xCCCCCCCC);
        const u64 rn = g.call(*w, {lcid, cal, type | 0x20000000u, 0, 0, val});
        l += " num_ret=" + hex(rn & 0xFFFFFFFFu, 4) + " num_err=" + hex(get_last_error(), 8) +
             " num=" + hex(g.u32_at(val), 8);
        expect_line(l);
    }
    LocaleStringManager mgr;
    DllExports exports;
    ExportEntry* w = nullptr;
    ExportEntry* a = nullptr;
    GuestAddr buf = 0, val = 0;
};

TEST_P(CalendarTest, EnUsGregorianMatchesWindows) {
    EXPECT_EQ(w->stdcall_bytes, 24);
    EXPECT_EQ(a->stdcall_bytes, 24);
    // CAL_SERASTRING (4) is content: Windows' "A.D." against CLDR's "AD"
    // (tools/nls/cldr_windows_differences.txt era-names, GCI en-US 1 4).
    for (u32 t = 0; t <= 0x3F; ++t) {
        if (t != 4) cal_line("enus", 0x409, 1, t);
    }
    for (u32 t = 0x15; t <= 0x21; ++t) cal_line("enus_gen", 0x409, 1, t | 0x10000000u);
    const u32 some[] = {1, 2, 3, 5, 6, 0x2f, 0x30, 0x38, 0x39};
    // The defaults, the neutral English LCID and the invalid LCIDs (de-CH is
    // not in Vitreo's locale data: it fails loudly instead).
    for (u32 lcid : {0u, 0x400u, 0x800u, 0xC00u, 0x1000u, 0x1400u, 0x10409u, 0x9u, 0x12345u}) {
        for (u32 t : some) cal_line("lcid", lcid, 1, t);
    }
    // Every calendar ID but CAL_GREGORIAN_US (not in Vitreo's data).
    for (u32 c = 0; c <= 24; ++c) {
        if (c == 2) continue;
        cal_line("calid", 0x409, c, 1);
        cal_line("calid", 0x409, c, 2);
    }
    cal_line("calid", 0x409, 0xFFFFFFFFu, 1);
    for (u32 t : some) {
        cal_line("nouser", 0x409, 1, t | 0x80000000u);
        cal_line("cpacp", 0x409, 1, t | 0x40000000u);
    }
    cal_line("flag8", 0x409, 1, 0x08000000u | 1);
    cal_line("flag1000000", 0x409, 1, 0x01000000u | 2);
    cal_line("flag100", 0x409, 1, 0x100 | 2);
    cal_line("flag40", 0x409, 1, 0x40);
    cal_line("flag41", 0x409, 1, 0x41);
    cal_line("flag7f", 0x409, 1, 0x7F);
    cal_line("only_return_number", 0x409, 1, 0x20000000u);
    cal_line("only_genitive", 0x409, 1, 0x10000000u);
}

TEST_P(CalendarTest, BufferAndArgumentRulesMatchWindows) {
    const GuestAddr b = g.alloc(128);
    const GuestAddr v = g.alloc(4);
    expect_t("sz_null_buf_cch5", g.call(*w, {0x409, 1, 2, 0, 5, 0}));
    expect_t("sz_cch0_buf", g.call(*w, {0x409, 1, 2, b, 0, 0}));
    std::vector<u8> fill(128, 0xCC);
    (void)g.memory.write_bytes(b, fill.data(), fill.size());
    const u64 r = g.call(*w, {0x409, 1, 2, b, 3, 0});
    expect_line("sz_short ret=" + hex(r, 8) + " err=" + hex(get_last_error(), 8) + " b0=" +
                hex(g.memory.read_u16(b).value(), 4) + " b2=" + hex(g.memory.read_u16(b + 4).value(), 4));
    expect_t("sz_negative", g.call(*w, {0x409, 1, 2, b, 0xFFFFFFFFu, 0}));
    expect_t("sz_value_without_number", g.call(*w, {0x409, 1, 2, b, 64, v}));
    expect_t("sz_value_without_number_int", g.call(*w, {0x409, 1, 1, b, 64, v}));
    expect_t("num_with_buf", g.call(*w, {0x409, 1, 1 | 0x20000000u, b, 64, v}));
    expect_t("num_with_buf_cch0", g.call(*w, {0x409, 1, 1 | 0x20000000u, b, 0, v}));
    expect_t("num_null_value", g.call(*w, {0x409, 1, 1 | 0x20000000u, 0, 0, 0}));
    expect_t("num_cch4", g.call(*w, {0x409, 1, 1 | 0x20000000u, 0, 4, v}));
    expect_t("num_string_type", g.call(*w, {0x409, 1, 2 | 0x20000000u, 0, 0, v}));
    (void)g.memory.write_u32(v, 0xCCCCCCCC);
    const u64 ra = g.call(*a, {0x409, 1, 0x30 | 0x20000000u, 0, 0, v});
    expect_line("ansi_num ret=" + hex(ra, 8) + " err=" + hex(get_last_error(), 8) + " v=" + hex(g.u32_at(v), 8));
    // The ANSI strings are the same text, counted in bytes.
    EXPECT_EQ(g.call(*a, {0x409, 1, 2, b, 64, 0}), 19u);
    EXPECT_EQ(g.memory.read_u8(b + 18).value(), 0u);
}

TEST_P(CalendarTest, OtherLocalesAnswerAndGregorianUsIsNotOffered) {
    // Windows answers de-CH and the invariant locale (wine_staples_misc_probe
    // lcid=0807 / inv lcid=007f): so does the locale database. CAL_GREGORIAN_US
    // is a Windows-only calendar CLDR has no data for; Vitreo does not offer
    // it (cldr_windows_differences.txt calendar-set, GCI en-US 2 *).
    for (u32 lcid : {0x807u, 0x7Fu}) {
        EXPECT_GT(g.call(*w, {lcid, 1, 2, buf, 160, 0}), 1u) << std::hex << lcid;
    }
    EXPECT_EQ(g.call(*w, {0x409, 2, 2, buf, 160, 0}), 0u);
    EXPECT_EQ(get_last_error(), error_codes::ERROR_INVALID_PARAMETER);
}

// ---- IsValidLanguageGroup ----

class LanguageGroupTest : public WineStaplesKernel32Test {};

TEST_P(LanguageGroupTest, MatchesWindows) {
    LocaleStringManager mgr;
    DllExports exports = create_locale_string_thunks(mgr);
    ExportEntry* e = find_export(exports, "IsValidLanguageGroup");
    ASSERT_NE(e, nullptr);
    EXPECT_EQ(e->stdcall_bytes, 8);
    const u32 flags[] = {0, 1, 2, 3, 4, 0x80000000u};
    for (u32 grp = 0; grp <= 0x12; ++grp) {
        std::string l = "lgrp id=" + hex(grp, 2);
        for (u32 f : flags) {
            const u64 r = g.call(*e, {grp, f});
            l += " f" + hex(f, 8) + "=" + hex(r, 1) + "/" + hex(get_last_error(), 8);
        }
        expect_line(l);
    }
    expect_t("lgrp_ffff_supported", g.call(*e, {0xFFFF, 2}));
    expect_t("lgrp_10001_supported", g.call(*e, {0x10001, 2}));
}

// ---- SetSystemTime ----

class SetSystemTimeTest : public WineStaplesKernel32Test {};

TEST_P(SetSystemTimeTest, ValidatesThenLacksThePrivilege) {
    TimeManager mgr;
    DllExports exports = create_time_thunks(mgr);
    ExportEntry* e = find_export(exports, "SetSystemTime");
    ASSERT_NE(e, nullptr);
    EXPECT_EQ(e->stdcall_bytes, 4);
    // The restricted child of wine_staples_misc_probe (no
    // SeSystemtimePrivilege, as Vitreo's token): "now" is any valid time.
    const u16 y = 2026;
    struct Case {
        const char* name;
        u16 f[8];  // wYear, wMonth, wDayOfWeek, wDay, wHour, wMinute, wSecond, wMilliseconds
    };
    const Case cases[] = {
        {"bad_month13", {y, 13, 0, 1, 0, 0, 0, 0}},     {"bad_month0", {y, 0, 0, 1, 0, 0, 0, 0}},
        {"bad_day0", {y, 1, 0, 0, 0, 0, 0, 0}},         {"bad_day32", {y, 1, 0, 32, 0, 0, 0, 0}},
        {"bad_apr31", {y, 4, 0, 31, 0, 0, 0, 0}},       {"bad_feb29_2023", {2023, 2, 0, 29, 0, 0, 0, 0}},
        {"ok_feb29_2024", {2024, 2, 0, 29, 0, 0, 0, 0}}, {"bad_hour24", {y, 1, 0, 1, 24, 0, 0, 0}},
        {"bad_min60", {y, 1, 0, 1, 0, 60, 0, 0}},       {"bad_sec60", {y, 1, 0, 1, 0, 0, 60, 0}},
        {"bad_ms1000", {y, 1, 0, 1, 0, 0, 0, 1000}},    {"year1600", {1600, 12, 0, 31, 0, 0, 0, 0}},
        {"year1601", {1601, 1, 0, 1, 0, 0, 0, 0}},      {"year30827", {30827, 12, 0, 31, 23, 59, 59, 999}},
        {"year30828", {30828, 1, 0, 1, 0, 0, 0, 0}},    {"year60000", {60000, 1, 0, 1, 0, 0, 0, 0}},
        {"dow_ignored_7", {y, 11, 7, 27, 12, 0, 0, 0}}, {"current_time", {y, 11, 5, 27, 12, 0, 0, 0}},
    };
    for (const Case& c : cases) {
        const GuestAddr st = g.bytes(c.f, sizeof(c.f));
        expect_t(c.name, g.call(*e, {st}));
    }
}

// ---- GetLargestConsoleWindowSize ----

class LargestConsoleWindowTest : public WineStaplesKernel32Test {};

TEST_P(LargestConsoleWindowTest, InvalidHandlesMatchWindowsAndABufferHasTheHostSize) {
    HandleTable handles;
    ConsoleManager console(handles);
    DllExports exports = make_console_exports(console);
    ExportEntry* e = find_export(exports, "GetLargestConsoleWindowSize");
    ASSERT_NE(e, nullptr);
    EXPECT_EQ(e->stdcall_bytes, 4);
    auto coord = [&](const char* name, u64 h) {
        const u64 r = g.call(*e, {h});
        expect_line(std::string(name) + " x=" + hex(r & 0xFFFF, 4) + " y=" + hex((r >> 16) & 0xFFFF, 4) +
                    " err=" + hex(get_last_error(), 8));
    };
    coord("null", 0);
    coord("invalid", g.is64 ? ~0ull : 0xFFFFFFFFull);
    coord("bogus", 0x1234);
    const Handle buffer = console.create_screen_buffer(0xC0000000u, 3, false, 1);
    ASSERT_NE(buffer, 0u);
    const auto [cols, rows] = console.largest_window_size();
    const u64 r = g.call(*e, {buffer});
    EXPECT_EQ(r & 0xFFFF, static_cast<u16>(cols));
    EXPECT_EQ((r >> 16) & 0xFFFF, static_cast<u16>(rows));
    EXPECT_NE(r & 0xFFFF, 0u);
    EXPECT_EQ(get_last_error(), 0xDEADu);
}

auto bitness_name = [](const auto& info) { return info.param ? "x64" : "x86"; };
INSTANTIATE_TEST_SUITE_P(Bitness, CalendarTest, ::testing::Values(false, true), bitness_name);
INSTANTIATE_TEST_SUITE_P(Bitness, LanguageGroupTest, ::testing::Values(false, true), bitness_name);
INSTANTIATE_TEST_SUITE_P(Bitness, SetSystemTimeTest, ::testing::Values(false, true), bitness_name);
INSTANTIATE_TEST_SUITE_P(Bitness, LargestConsoleWindowTest, ::testing::Values(false, true), bitness_name);

}  // namespace
