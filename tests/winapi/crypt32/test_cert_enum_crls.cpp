/// @file test_cert_enum_crls.cpp
/// @brief crypt32!CertEnumCRLsInStore over the certificate-only store model:
///        an empty memory store answers as Windows 11 does
///        (tests/oracle_data/wine_staples_misc_probe{32,64}.expected,
///        "-- CertEnumCRLsInStore"); Learn for the other errors.

#include "../wine_staples_test_support.hpp"

#include <winapi/system/crypt32/crypt32.hpp>

#include <memory>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::wine_staples_test;

namespace {

class CertEnumCrlsTest : public ::testing::TestWithParam<bool> {};

TEST_P(CertEnumCrlsTest, StoresHoldNoCrls) {
    GuestCall g;
    g.setup(GetParam());
    auto mgr = std::make_unique<Crypt32Manager>();
    DllExports exports = create_crypt32_thunks(*mgr, GetParam());
    ExportEntry* e = find_export(exports, "CertEnumCRLsInStore");
    ASSERT_NE(e, nullptr);
    EXPECT_EQ(e->stdcall_bytes, 8);
    const OracleLines oracle = OracleLines::load(GetParam() ? "wine_staples_misc_probe64.expected"
                                                            : "wine_staples_misc_probe32.expected");
    ASSERT_TRUE(oracle.loaded());
    const u32 store = mgr->cert_open_store();
    EXPECT_EQ(g.call(*e, {store, 0}), oracle.ret("CertEnumCRLsInStore/memory_first"));
    EXPECT_EQ(get_last_error(), oracle.err("CertEnumCRLsInStore/memory_first"));
    // Learn: a pPrevCrlContext this store did not hand out -> E_INVALIDARG.
    EXPECT_EQ(g.call(*e, {store, g.alloc(64)}), 0u);
    EXPECT_EQ(get_last_error(), 0x80070057u);
    // Not a store.
    EXPECT_EQ(g.call(*e, {0x1234, 0}), 0u);
    EXPECT_EQ(get_last_error(), error_codes::ERROR_INVALID_HANDLE);
}

INSTANTIATE_TEST_SUITE_P(Bitness, CertEnumCrlsTest, ::testing::Values(false, true),
                         [](const auto& info) { return info.param ? "x64" : "x86"; });

}  // namespace
