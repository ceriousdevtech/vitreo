/// @file test_imm_escape.cpp
/// @brief imm32!ImmEscapeA/W with no IME, replaying every escape Windows 11
///        answered (tests/oracle_data/wine_staples_misc_probe{32,64}.expected,
///        "-- ImmEscape": layouts cur = 0x04090409, null = 0, imehkl =
///        0xE0010411).

#include "../wine_staples_test_support.hpp"

#include <winapi/ui/imm32/imm32.hpp>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::wine_staples_test;

namespace {

class ImmEscapeTest : public ::testing::TestWithParam<bool> {};

TEST_P(ImmEscapeTest, EveryEscapeMatchesWindows) {
    GuestCall g;
    g.setup(GetParam());
    Imm32Manager mgr;
    DllExports exports = create_imm32_thunks(mgr);
    ExportEntry* w = find_export(exports, "ImmEscapeW");
    ExportEntry* a = find_export(exports, "ImmEscapeA");
    ASSERT_NE(w, nullptr);
    ASSERT_NE(a, nullptr);
    EXPECT_EQ(w->stdcall_bytes, 16);
    EXPECT_EQ(a->stdcall_bytes, 16);
    const OracleLines oracle = OracleLines::load(GetParam() ? "wine_staples_misc_probe64.expected"
                                                            : "wine_staples_misc_probe32.expected");
    ASSERT_TRUE(oracle.loaded());
    const GuestAddr buf = g.alloc(512);
    usize checked = 0;
    for (const auto& row : oracle.rows()) {
        if (row.section != "ImmEscape" || row.name.rfind("esc", 0) != 0 || !row.fields.count("esc")) continue;
        const bool wide = row.name[3] == 'W';
        const std::string layout = row.name.substr(5);
        const u64 hkl = layout == "cur" ? 0x04090409u : layout == "null" ? 0u : 0xE0010411u;
        const u32 esc = static_cast<u32>(row.hex("esc"));
        std::vector<u8> fill(512, 0xCC);
        if (esc == 3) { fill[0] = 0x0B; fill[1] = 0x10; fill[2] = 0; fill[3] = 0; }
        (void)g.memory.write_bytes(buf, fill.data(), fill.size());
        EXPECT_EQ(g.call(wide ? *w : *a, {hkl, 0, esc, buf}), row.hex("ret")) << row.name << " " << esc;
        EXPECT_EQ(get_last_error(), static_cast<u32>(row.hex("err"))) << row.name << " " << esc;
        EXPECT_EQ(g.u32_at(buf), static_cast<u32>(row.hex("buf0"))) << row.name << " " << esc;
        ++checked;
    }
    EXPECT_EQ(checked, 126u);  // 21 escapes x 3 layouts x A/W
}

INSTANTIATE_TEST_SUITE_P(Bitness, ImmEscapeTest, ::testing::Values(false, true),
                         [](const auto& info) { return info.param ? "x64" : "x86"; });

}  // namespace
