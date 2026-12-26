// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_shcore_feature_staging.cpp
/// @brief shcore's feature-staging exports against Windows:
///        tests/oracle_data/ui_staples_probe{32,64}.expected ("feat" lines;
///        x86 = x64), stdcall sizes from the SDK's x86 shcore.lib.

#include <gtest/gtest.h>
#include <vitreo/common.hpp>
#include <core/cpu/state/cpu_state.hpp>
#include <core/memory/guest_memory.hpp>
#include <winapi/core/marshaler.hpp>
#include <winapi/system/ntdll/error/error.hpp>
#include <winapi/system/shcore/feature_staging.hpp>

#include <string>

using namespace vitreo;
using namespace vitreo::winapi;

namespace {

const ExportEntry* find(const DllExports& e, const std::string& name) {
    for (const auto& x : e.entries) if (x.name == name) return &x;
    return nullptr;
}

TEST(ShcoreFeatureStaging, DefaultStateAndRealSubscriptions) {
    GuestMemory memory;
    ASSERT_TRUE(memory.map_region(0x10000, 0x1000, MemoryProtection::ReadWrite).is_ok());
    cpu::CpuState cpu;
    cpu.init_long_mode();
    cpu.set_sp(0x10F00);
    Marshaler m(memory);
    m.attach_cpu(cpu);
    const DllExports exports = create_shcore_feature_staging_exports();
    const auto* get = find(exports, "GetFeatureEnabledState");
    const auto* usage = find(exports, "RecordFeatureUsage");
    const auto* sub = find(exports, "SubscribeFeatureStateChangeNotification");
    const auto* unsub = find(exports, "UnsubscribeFeatureStateChangeNotification");
    ASSERT_TRUE(get && usage && sub && unsub);
    // shcore.lib x86: _GetFeatureEnabledState@8, _RecordFeatureUsage@16,
    // _SubscribeFeatureStateChangeNotification@12, _Unsubscribe...@4.
    EXPECT_EQ(get->stdcall_bytes, 8);
    EXPECT_EQ(usage->stdcall_bytes, 16);
    EXPECT_EQ(sub->stdcall_bytes, 12);
    EXPECT_EQ(unsub->stdcall_bytes, 4);
    // feat state: FEATURE_ENABLED_STATE_DEFAULT for any id and change time.
    for (const u64 id : {0ull, 1ull, 12345ull, 0x7FFFFFFFull, 0xFFFFFFFFull}) {
        for (const u64 when : {0ull, 1ull, 2ull, 3ull, 99ull}) {
            cpu.gpr.rcx = id;
            cpu.gpr.rdx = when;
            cpu.gpr.rax = 0x5555;
            set_last_error(0xDEAD);
            call_export(*get, m);
            EXPECT_EQ(static_cast<u32>(cpu.gpr.rax), 0u);
            EXPECT_EQ(get_last_error(), 0xDEADu);
        }
    }
    // feat usage: nothing observable.
    set_last_error(0xDEAD);
    cpu.gpr.rcx = 12345; cpu.gpr.rdx = 0; cpu.gpr.r8 = 1; cpu.gpr.r9 = 0x10800;
    call_export(*usage, m);
    EXPECT_EQ(get_last_error(), 0xDEADu);
    // feat sub / sub2: a distinct non-NULL subscription each time.
    ASSERT_TRUE(memory.write_u64(0x10000, 0x5555).is_ok());
    ASSERT_TRUE(memory.write_u64(0x10008, 0).is_ok());
    cpu.gpr.rcx = 0x10000; cpu.gpr.rdx = 0x4000; cpu.gpr.r8 = 0x99;
    call_export(*sub, m);
    cpu.gpr.rcx = 0x10008; cpu.gpr.rdx = 0x4000; cpu.gpr.r8 = 0;
    call_export(*sub, m);
    const u64 h1 = memory.read_u64(0x10000).value(), h2 = memory.read_u64(0x10008).value();
    EXPECT_NE(h1, 0u);
    EXPECT_NE(h1, 0x5555u);
    EXPECT_NE(h2, 0u);
    EXPECT_NE(h1, h2);
    EXPECT_EQ(get_last_error(), 0xDEADu);
    // feat unsub / unsub_null.
    for (const u64 h : {h1, h2, u64{0}}) {
        cpu.gpr.rcx = h;
        call_export(*unsub, m);
    }
    EXPECT_EQ(get_last_error(), 0xDEADu);
}

}  // namespace
