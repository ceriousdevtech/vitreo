/// @file test_sensapi.cpp
/// @brief sensapi.dll: IsDestinationReachableA/W as Windows 11 answers
///        (tests/oracle_data/wine_staples_misc_probe{32,64}.expected,
///        "-- IsDestinationReachable") and IsNetworkAlive.

#include "../wine_staples_test_support.hpp"

#include <winapi/networking/sensapi/sensapi.hpp>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::wine_staples_test;

namespace {

class SensapiTest : public ::testing::TestWithParam<bool> {
protected:
    void SetUp() override {
        g.setup(GetParam());
        exports = create_sensapi_thunks();
        oracle = OracleLines::load(GetParam() ? "wine_staples_misc_probe64.expected"
                                              : "wine_staples_misc_probe32.expected");
        ASSERT_TRUE(oracle.loaded());
    }
    GuestCall g;
    DllExports exports;
    OracleLines oracle;
};

TEST_P(SensapiTest, IsDestinationReachableIsNotImplementedSinceVista) {
    ExportEntry* w = find_export(exports, "IsDestinationReachableW");
    ExportEntry* a = find_export(exports, "IsDestinationReachableA");
    ASSERT_NE(w, nullptr);
    ASSERT_NE(a, nullptr);
    EXPECT_EQ(w->stdcall_bytes, 8);
    EXPECT_EQ(a->stdcall_bytes, 8);
    const std::string s = "IsDestinationReachable/";
    // QOCINFO {dwSize, dwFlags, dwInSpeed, dwOutSpeed} stays untouched.
    const GuestAddr qoc = g.alloc(16);
    const u32 fill[4] = {16, 0xCCCCCCCC, 0xCCCCCCCC, 0xCCCCCCCC};
    (void)g.memory.write_bytes(qoc, reinterpret_cast<const u8*>(fill), sizeof(fill));
    EXPECT_EQ(g.call(*w, {g.wstr(u"127.0.0.1"), qoc}), oracle.ret(s + "w_loopback_qoc"));
    EXPECT_EQ(get_last_error(), oracle.err(s + "w_loopback_qoc"));
    EXPECT_EQ(g.u32_at(qoc), oracle.field(s + "w_loopback_qoc", "size").value());
    EXPECT_EQ(g.u32_at(qoc + 4), oracle.field(s + "w_loopback_qoc", "flags").value());
    EXPECT_EQ(g.call(*w, {0, 0}), oracle.ret(s + "w_null_null"));
    EXPECT_EQ(get_last_error(), oracle.err(s + "w_null_null"));
    EXPECT_EQ(g.call(*w, {g.wstr(u"\\\\server"), 0}), oracle.ret(s + "w_unc_null"));
    EXPECT_EQ(get_last_error(), oracle.err(s + "w_unc_null"));
    EXPECT_EQ(g.call(*a, {g.str("127.0.0.1"), 0}), oracle.ret(s + "a_loopback_null"));
    EXPECT_EQ(get_last_error(), oracle.err(s + "a_loopback_null"));
    EXPECT_EQ(g.call(*a, {0, 0}), oracle.ret(s + "a_null_null"));
    EXPECT_EQ(get_last_error(), oracle.err(s + "a_null_null"));
}

TEST_P(SensapiTest, IsNetworkAliveReportsLan) {
    ExportEntry* e = find_export(exports, "IsNetworkAlive");
    ASSERT_NE(e, nullptr);
    const GuestAddr flags = g.alloc(4);
    EXPECT_EQ(g.call(*e, {flags}), 1u);
    EXPECT_EQ(g.u32_at(flags), 1u);  // NETWORK_ALIVE_LAN
}

INSTANTIATE_TEST_SUITE_P(Bitness, SensapiTest, ::testing::Values(false, true),
                         [](const auto& info) { return info.param ? "x64" : "x86"; });

}  // namespace
