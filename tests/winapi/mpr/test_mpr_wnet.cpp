/// @file test_mpr_wnet.cpp
/// @brief mpr.dll WNet enumeration / query / connection entry points with no
///        network provider. Argument errors come from Windows 11
///        (tests/oracle_data/wine_staples_misc_probe{32,64}.expected, "-- mpr");
///        the no-provider results from Learn (ERROR_NO_NETWORK, and for
///        WNetEnumResource / WNetCloseEnum "tested before hEnum").

#include "../wine_staples_test_support.hpp"

#include <winapi/networking/mpr/mpr.hpp>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::wine_staples_test;

namespace {

constexpr u32 ERROR_NO_NETWORK = 1222;

class MprWnetTest : public ::testing::TestWithParam<bool> {
protected:
    void SetUp() override {
        g.setup(GetParam());
        exports = create_mpr_thunks();
        oracle = OracleLines::load(GetParam() ? "wine_staples_misc_probe64.expected"
                                              : "wine_staples_misc_probe32.expected");
        ASSERT_TRUE(oracle.loaded());
    }
    ExportEntry& e(const char* name) {
        ExportEntry* p = find_export(exports, name);
        EXPECT_NE(p, nullptr) << name;
        return *p;
    }
    /// NETRESOURCEW with the given members.
    GuestAddr netres(u32 usage, GuestAddr remote, GuestAddr provider, u32 type = 0) {
        const u32 ps = g.is64 ? 8 : 4;
        const GuestAddr r = g.alloc(16 + 4 * ps);
        (void)g.memory.write_u32(r + 4, type);
        (void)g.memory.write_u32(r + 12, usage);
        g.put_ptr(r + 16 + ps, remote);
        g.put_ptr(r + 16 + 3 * ps, provider);
        return r;
    }
    void expect_oracle(u64 ret, const char* line) {
        const std::string key = std::string("mpr/") + line;
        EXPECT_EQ(ret, oracle.ret(key)) << line;
        EXPECT_EQ(get_last_error(), oracle.err(key)) << line;
    }
    GuestCall g;
    DllExports exports;
    OracleLines oracle;
};

TEST_P(MprWnetTest, OpenEnumValidatesLikeWindowsThenHasNoNetwork) {
    auto& open = e("WNetOpenEnumW");
    EXPECT_EQ(open.stdcall_bytes, 20);
    const GuestAddr h = g.alloc(8);
    expect_oracle(g.call(open, {0, 0, 0, 0, h}), "open_scope0");
    expect_oracle(g.call(open, {0xFF, 0, 0, 0, h}), "open_scope_ff");
    expect_oracle(g.call(open, {1, 4, 0, 0, h}), "open_connected_type4");
    expect_oracle(g.call(open, {1, 8, 0, 0, h}), "open_connected_type8");
    expect_oracle(g.call(open, {2, 0, 0x100, 0, 0}), "open_globalnet_usage_bad");
    expect_oracle(g.call(open, {2, 8, 0, 0, 0}), "open_globalnet_type_bad");
    expect_oracle(g.call(open, {1, 0, 0, 0, 0}), "open_connected_null_handle");
    // Scope 6 is served by no provider on Windows either.
    expect_oracle(g.call(open, {6, 0, 0, 0, h}), "open_scope6");
    // Valid requests: no provider serves them; *lphEnum is not written.
    (void)g.memory.write_u32(h, 0xCCCCCCCC);
    for (u32 scope : {1u, 2u, 3u, 4u, 5u}) {
        EXPECT_EQ(g.call(open, {scope, 3, 0x13, 0, h}), ERROR_NO_NETWORK) << scope;
        EXPECT_EQ(get_last_error(), ERROR_NO_NETWORK);
    }
    EXPECT_EQ(g.u32_at(h), 0xCCCCCCCCu);
}

TEST_P(MprWnetTest, EnumAndCloseReportNoNetworkBeforeTheHandle) {
    auto& en = e("WNetEnumResourceW");
    auto& close = e("WNetCloseEnum");
    EXPECT_EQ(en.stdcall_bytes, 16);
    EXPECT_EQ(close.stdcall_bytes, 4);
    const GuestAddr count = g.alloc(4), buf = g.alloc(64), size = g.alloc(4);
    EXPECT_EQ(g.call(en, {0x1234, count, buf, size}), ERROR_NO_NETWORK);
    EXPECT_EQ(get_last_error(), ERROR_NO_NETWORK);
    EXPECT_EQ(g.call(close, {0}), ERROR_NO_NETWORK);
    EXPECT_EQ(get_last_error(), ERROR_NO_NETWORK);
}

TEST_P(MprWnetTest, ResourceInformationAndParent) {
    auto& info = e("WNetGetResourceInformationW");
    auto& parent = e("WNetGetResourceParentW");
    EXPECT_EQ(info.stdcall_bytes, 16);
    EXPECT_EQ(parent.stdcall_bytes, 12);
    const GuestAddr buf = g.alloc(512), size = g.alloc(4), sys = g.alloc(8);
    (void)g.memory.write_u32(size, 512);
    expect_oracle(g.call(info, {0, buf, size, sys}), "info_null_res");
    expect_oracle(g.call(info, {netres(0, 0, 0), buf, size, sys}), "info_null_remote");
    expect_oracle(g.call(info, {netres(0, g.wstr(u""), 0), buf, size, sys}), "info_empty_remote");
    const GuestAddr local = g.wstr(u"C:\\Windows");
    expect_oracle(g.call(info, {netres(0, local, 0), buf, size, sys}), "info_local_path");
    expect_oracle(g.call(info, {netres(0, local, 0), buf, 0, sys}), "info_null_size");
    expect_oracle(g.call(info, {netres(0, local, 0), buf, size, 0}), "info_null_sys");
    const GuestAddr provider = g.wstr(u"No Such Provider");
    expect_oracle(g.call(info, {netres(0, local, provider), buf, size, sys}), "info_bad_provider");
    EXPECT_EQ(g.u32_at(size), 512u);  // not written on failure
    expect_oracle(g.call(parent, {0, buf, size}), "parent_null_res");
    expect_oracle(g.call(parent, {netres(0, 0, 0), buf, size}), "parent_null_remote");
    expect_oracle(g.call(parent, {netres(0, local, 0), buf, size}), "parent_local_path");
    expect_oracle(g.call(parent, {netres(0, local, provider), buf, size}), "parent_bad_provider");
}

TEST_P(MprWnetTest, AddConnection2) {
    auto& w = e("WNetAddConnection2W");
    auto& a = e("WNetAddConnection2A");
    EXPECT_EQ(w.stdcall_bytes, 16);
    EXPECT_EQ(a.stdcall_bytes, 16);
    expect_oracle(g.call(w, {0, 0, 0, 0}), "add2w_null");
    expect_oracle(g.call(a, {0, 0, 0, 0}), "add2a_null");
    // Learn: dwType other than ANY/DISK/PRINT, an unknown dwFlags bit.
    const GuestAddr remote = g.wstr(u"\\\\server\\share");
    EXPECT_EQ(g.call(w, {netres(0, remote, 0, 3), 0, 0, 0}), error_codes::ERROR_INVALID_PARAMETER);
    EXPECT_EQ(g.call(w, {netres(0, remote, 0, 1), 0, 0, 0x00020000}), error_codes::ERROR_INVALID_PARAMETER);
    EXPECT_EQ(g.call(w, {netres(0, remote, g.wstr(u"X"), 1), 0, 0, 0}), 1204u);  // ERROR_BAD_PROVIDER
    EXPECT_EQ(g.call(w, {netres(0, remote, 0, 1), 0, 0, 0x1}), ERROR_NO_NETWORK);
    EXPECT_EQ(get_last_error(), ERROR_NO_NETWORK);
}

INSTANTIATE_TEST_SUITE_P(Bitness, MprWnetTest, ::testing::Values(false, true),
                         [](const auto& info) { return info.param ? "x64" : "x86"; });

}  // namespace
