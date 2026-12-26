/// @file test_image_nt_header.cpp
/// @brief dbghelp!ImageNtHeader against Windows 11
///        (tests/oracle_data/wine_staples_misc_probe{32,64}.expected,
///        "-- ImageNtHeader").

#include "../wine_staples_test_support.hpp"

#include <winapi/system/dbghelp/dbghelp.hpp>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::wine_staples_test;

namespace {

class ImageNtHeaderTest : public ::testing::TestWithParam<bool> {
protected:
    void SetUp() override {
        g.setup(GetParam());
        exports = create_dbghelp_thunks();
        e = find_export(exports, "ImageNtHeader");
        ASSERT_NE(e, nullptr);
        oracle = OracleLines::load(GetParam() ? "wine_staples_misc_probe64.expected"
                                              : "wine_staples_misc_probe32.expected");
        ASSERT_TRUE(oracle.loaded());
        // The probe's page: 0x2000 committed bytes.
        page = g.alloc(0x2000);
    }
    void expect_failure(GuestAddr base, const char* line) {
        const std::string key = std::string("ImageNtHeader/") + line;
        EXPECT_EQ(g.call(*e, {base}), oracle.ret(key)) << line;
        EXPECT_EQ(get_last_error(), oracle.err(key)) << line;
    }
    GuestCall g;
    DllExports exports;
    ExportEntry* e = nullptr;
    OracleLines oracle;
    GuestAddr page = 0;
};

TEST_P(ImageNtHeaderTest, MatchesWindows) {
    EXPECT_EQ(e->stdcall_bytes, 4);
    expect_failure(0, "null");
    expect_failure(page, "zeros");
    (void)g.memory.write_u16(page, 0x5A4D);
    expect_failure(page, "mz_lfanew0");
    (void)g.memory.write_u32(page + 0x3C, 0x80);
    (void)g.memory.write_u16(page + 0x80, 0x4550);
    EXPECT_EQ(g.call(*e, {page}) - page, oracle.field("ImageNtHeader/mz_pe", "off").value());
    EXPECT_EQ(get_last_error(), oracle.err("ImageNtHeader/mz_pe"));
    (void)g.memory.write_u8(page + 0x80, 'X');
    expect_failure(page, "mz_bad_sig");
    (void)g.memory.write_u8(page + 0x80, 'P');
    (void)g.memory.write_u32(page + 0x3C, 0x7FFFFFFF);
    expect_failure(page, "lfanew_huge");
    (void)g.memory.write_u32(page + 0x3C, 0x10000000);
    expect_failure(page, "lfanew_256m");
    (void)g.memory.write_u32(page + 0x3C, 0x80000000u);
    expect_failure(page, "lfanew_neg");
    // A signature running off the end of the guest data region.
    const GuestAddr end = GuestCall::kData + GuestCall::kDataSize;
    const GuestAddr tail = end - 0x40;
    (void)g.memory.write_u16(tail, 0x5A4D);
    (void)g.memory.write_u32(tail + 0x3C, 0x3E);
    (void)g.memory.write_u16(end - 2, 0x4550);
    expect_failure(tail, "lfanew_page_end");
    expect_failure(0x00F00000, "noaccess");  // unmapped
    (void)g.memory.write_u32(page + 0x3C, 0x80);
    (void)g.memory.write_u8(page, 'm');
    expect_failure(page, "lower_mz");
}

INSTANTIATE_TEST_SUITE_P(Bitness, ImageNtHeaderTest, ::testing::Values(false, true),
                         [](const auto& info) { return info.param ? "x64" : "x86"; });

}  // namespace
