/// @file test_compare_string_ordinal.cpp
/// @brief CompareStringOrdinal replayed against the Windows probes, x86 and x64.
///
/// Inputs mirror tools/oracle_probe/compare_ordinal_edges_probe.c and the
/// bIgnoreCase loop of case_domains_probe.c; result and last error come from
/// their .expected files (0xDEAD = 57005 means the call left it untouched).

#include <gtest/gtest.h>
#include "winapi/kernel32/locale/locale_string.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/core/marshaler.hpp"
#include "core/cpu/state/cpu_state.hpp"
#include "core/memory/guest_memory.hpp"

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>

using namespace vitreo;
using namespace vitreo::winapi;

namespace {

struct Input {
    std::u16string a;
    bool a_null;
    i32 ca;
    std::u16string b;
    bool b_null;
    i32 cb;
    i32 ignore_case;
};

const std::u16string kNulB(u"a\0b", 3);
const std::u16string kNulC(u"a\0c", 3);

// compare_ordinal_edges_probe.c main(), row by row.
const std::map<std::string, Input> kEdgeInputs = {
    {"null1_m1", {u"", true, -1, u"a", false, -1, 0}},
    {"null1_0", {u"", true, 0, u"a", false, -1, 0}},
    {"null1_0_vs_empty", {u"", true, 0, u"", false, -1, 0}},
    {"null2_0", {u"a", false, -1, u"", true, 0, 0}},
    {"null_both_0", {u"", true, 0, u"", true, 0, 0}},
    {"null1_1", {u"", true, 1, u"a", false, -1, 0}},
    {"count_m2", {u"a", false, -2, u"a", false, -1, 0}},
    {"count2_m2", {u"a", false, -1, u"a", false, -2, 0}},
    {"count_min", {u"a", false, INT32_MIN, u"a", false, -1, 0}},
    {"explicit_prefix", {u"ab", false, 1, u"a", false, -1, 0}},
    {"embedded_nul", {kNulB, false, 3, kNulC, false, 3, 0}},
    {"embedded_nul_eq", {kNulB, false, 3, kNulB, false, 3, 0}},
    {"empty_both", {u"", false, -1, u"", false, 0, 0}},
    {"prefix_less", {u"a", false, -1, u"ab", false, -1, 0}},
    {"null1_ic2", {u"", true, -1, u"a", false, -1, 2}},
    {"count_m2_ic2", {u"a", false, -2, u"a", false, -1, 2}},
    {"surrogate_vs_ffff", {u"\xD800\xDC00", false, -1, u"\xFFFF", false, -1, 1}},
    {"upper_vs_lower_ic0", {u"a", false, -1, u"A", false, -1, 0}},
};

std::filesystem::path probe_file(const std::string& name) {
    return std::filesystem::path(__FILE__).parent_path() / "../../oracle_data" / name;
}

class CompareStringOrdinalReplay : public ::testing::TestWithParam<bool> {
protected:
    static constexpr GuestAddr kFirst = 0x11000, kSecond = 0x12000, kStack = 0x14000;
    GuestMemory memory;
    LocaleStringManager manager;
    DllExports exports;

    bool is64() const { return GetParam(); }
    std::string bits() const { return is64() ? "64" : "32"; }

    void SetUp() override {
        ASSERT_TRUE(memory.map_region(0x10000, 0x6000, MemoryProtection::ReadWrite).is_ok());
        exports = create_locale_string_thunks(manager);
    }

    void text(GuestAddr address, const std::u16string& value) {
        for (usize i = 0; i <= value.size(); ++i) {
            (void)memory.write_u16(address + i * 2, i == value.size() ? 0 : static_cast<u16>(value[i]));
        }
    }

    u32 call(const Input& in) {
        text(kFirst, in.a);
        text(kSecond, in.b);
        const auto entry = std::find_if(exports.entries.begin(), exports.entries.end(),
                                        [](const auto& e) { return e.name == "CompareStringOrdinal"; });
        EXPECT_NE(entry, exports.entries.end());
        if (entry == exports.entries.end()) return ~0u;
        const std::array<u64, 5> args{in.a_null ? 0 : kFirst, static_cast<u64>(static_cast<i64>(in.ca)),
                                      in.b_null ? 0 : kSecond, static_cast<u64>(static_cast<i64>(in.cb)),
                                      static_cast<u64>(static_cast<i64>(in.ignore_case))};
        cpu::CpuState state;
        if (is64()) {
            state.init_long_mode();
            state.gpr.rsp = kStack;
            const std::array<u64*, 4> regs{&state.gpr.rcx, &state.gpr.rdx, &state.gpr.r8, &state.gpr.r9};
            for (usize i = 0; i < 4; ++i) *regs[i] = args[i];
            (void)memory.write_u64(kStack + 0x28, args[4]);
        } else {
            state.init_protected_mode();
            state.set_sp(kStack);
            for (usize i = 0; i < args.size(); ++i) (void)memory.write_u32(kStack + (i + 1) * 4, static_cast<u32>(args[i]));
        }
        Marshaler m(memory);
        m.attach_cpu(state);
        set_last_error(0xDEAD);
        entry->handler(m);
        return static_cast<u32>(state.gpr.rax);
    }
};

TEST_P(CompareStringOrdinalReplay, ArgumentEdges) {
    std::ifstream in(probe_file("compare_ordinal_edges_probe" + bits() + ".expected"));
    ASSERT_TRUE(in.is_open());
    usize rows = 0;
    for (std::string line; std::getline(in, line);) {
        std::istringstream fields(line);
        std::string label, result, gle;
        if (!(fields >> label >> result >> gle) || result.rfind("result=", 0) != 0) continue;
        const auto input = kEdgeInputs.find(label);
        ASSERT_NE(input, kEdgeInputs.end()) << label;
        EXPECT_EQ(call(input->second), std::stoul(result.substr(7))) << line;
        EXPECT_EQ(get_last_error(), std::stoul(gle.substr(4))) << line;
        ++rows;
    }
    EXPECT_EQ(rows, kEdgeInputs.size());
}

// case_domains_probe: CompareStringOrdinal(L"\u00e4", -1, L"\u00c4", -1, flag).
TEST_P(CompareStringOrdinalReplay, IgnoreCaseAcceptsOnlyZeroAndOne) {
    std::ifstream in(probe_file("case_domains_probe" + bits() + ".expected"));
    ASSERT_TRUE(in.is_open());
    usize rows = 0;
    for (std::string line; std::getline(in, line);) {
        if (line.rfind("CompareStringOrdinal bIgnoreCase=", 0) != 0) continue;
        int flag = 0;
        unsigned result = 0, gle = 0;
        ASSERT_EQ(std::sscanf(line.c_str(), "CompareStringOrdinal bIgnoreCase=%d result=%u gle=%u", &flag, &result,
                              &gle), 3);
        EXPECT_EQ(call({u"\u00e4", false, -1, u"\u00c4", false, -1, flag}), result) << line;
        EXPECT_EQ(get_last_error(), gle) << line;
        ++rows;
    }
    EXPECT_EQ(rows, 5u);
}

// case_domains_probe "ordinal1" column, one row per kind of outcome.
TEST_P(CompareStringOrdinalReplay, IgnoreCaseFoldsThroughTheNlsUpcaseTable) {
    EXPECT_EQ(call({u"\u00e4x", false, -1, u"\u00c4X", false, -1, 1}), 2u);  // u00e4_u00c4 a->b ordinal1=2
    EXPECT_EQ(call({u"\u00b5x", false, -1, u"\u039cX", false, -1, 1}), 1u);  // u00b5_u039c a->b ordinal1=1
    EXPECT_EQ(call({u"\u0131x", false, -1, u"IX", false, -1, 1}), 3u);       // u0131_I a->b ordinal1=3
    EXPECT_EQ(call({u"\u2c65x", false, -1, u"\u023aX", false, -1, 1}), 2u);  // u2c65_u023a a->b ordinal1=2
    EXPECT_EQ(get_last_error(), 0xDEADu);
}

INSTANTIATE_TEST_SUITE_P(Bitness, CompareStringOrdinalReplay, ::testing::Values(false, true),
                         [](const auto& info) { return info.param ? "x64" : "x86"; });

}  // namespace
