/// @file test_powrprof_suspend.cpp
/// @brief powrprof!SetSuspendState never suspends the host: Learn's failure
///        for a caller without SE_SHUTDOWN_NAME (FALSE, GetLastError).

#include "../wine_staples_test_support.hpp"

#include <winapi/kernel32/system/sysinfo.hpp>
#include <winapi/system/powrprof/powrprof.hpp>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::wine_staples_test;

namespace {

class SetSuspendStateTest : public ::testing::TestWithParam<bool> {};

TEST_P(SetSuspendStateTest, RefusesWithPrivilegeNotHeld) {
    GuestCall g;
    g.setup(GetParam());
    SysInfoManager sysinfo;
    DllExports exports = create_powrprof_thunks(sysinfo);
    ExportEntry* e = find_export(exports, "SetSuspendState");
    ASSERT_NE(e, nullptr);
    EXPECT_EQ(e->stdcall_bytes, 12);  // three BOOLEANs, each a stack slot
    for (u64 hibernate : {0u, 1u}) {
        EXPECT_EQ(g.call(*e, {hibernate, 0, 0}) & 0xFFu, 0u);
        EXPECT_EQ(get_last_error(), error_codes::ERROR_PRIVILEGE_NOT_HELD);
    }
}

INSTANTIATE_TEST_SUITE_P(Bitness, SetSuspendStateTest, ::testing::Values(false, true),
                         [](const auto& info) { return info.param ? "x64" : "x86"; });

}  // namespace
