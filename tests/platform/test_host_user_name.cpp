// SPDX-License-Identifier: LGPL-2.1-only
#include "platform/host_user_name.hpp"

#include <gtest/gtest.h>

#include <pwd.h>
#include <unistd.h>

namespace vitreo::platform {
namespace {

// Learn USER_INFO_0 / USER_INFO_1 Remarks: account names are limited to 20
// characters, cannot be terminated by a period, and cannot include commas,
// " / \ [ ] : | < > + = ; ? *, or characters 1-31.
TEST(HostUserName, KeepsAValidMacShortName) {
    EXPECT_EQ(windows_account_name_from_host("owner"), "owner");
    EXPECT_EQ(windows_account_name_from_host("Jane.Doe-2_x"), "Jane.Doe-2_x");
}

TEST(HostUserName, ReplacesEveryDisallowedCharacter) {
    EXPECT_EQ(windows_account_name_from_host("a\"b/c\\d[e]f:g|h<i>j"), "a_b_c_d_e_f_g_h_i_j");
    EXPECT_EQ(windows_account_name_from_host("k+l=m;n?o*p,q"), "k_l_m_n_o_p_q");
    EXPECT_EQ(windows_account_name_from_host(std::string_view("a\x01" "b\x1f" "c", 5)), "a_b_c");
    EXPECT_EQ(windows_account_name_from_host("j\xC3\xA9r"), "j__r");  // non-ASCII bytes
}

TEST(HostUserName, CutsToTwentyCharactersThenDropsTrailingPeriods) {
    EXPECT_EQ(windows_account_name_from_host("abcdefghijklmnopqrstuvwxyz"), "abcdefghijklmnopqrst");
    EXPECT_EQ(windows_account_name_from_host("name."), "name");
    EXPECT_EQ(windows_account_name_from_host("name..."), "name");
    // The 20-character cut can leave a period at the end.
    EXPECT_EQ(windows_account_name_from_host("abcdefghijklmnopqrs.tuv"), "abcdefghijklmnopqrs");
    EXPECT_EQ(windows_account_name_from_host(""), "User");
    EXPECT_EQ(windows_account_name_from_host("..."), "User");
}

// The guest account is the Mac user this process runs as.
TEST(HostUserName, IsTheProcessUser) {
    const passwd* pw = ::getpwuid(::getuid());
    ASSERT_NE(pw, nullptr);
    EXPECT_EQ(host_user_name(), windows_account_name_from_host(pw->pw_name));
}

}  // namespace
}  // namespace vitreo::platform
