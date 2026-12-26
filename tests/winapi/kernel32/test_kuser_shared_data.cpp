#include <gtest/gtest.h>

#include <vitreo/common.hpp>
#include <capsule/vfs/filesystem.hpp>
#include <core/cpu/state/cpu_state.hpp>
#include <core/memory/guest_memory.hpp>
#include <core/pe/loader/teb_setup.hpp>
#include <core/pe/os_version.hpp>
#include <winapi/core/marshaler.hpp>
#include <winapi/kernel32/system/kuser_shared_data.hpp>
#include <winapi/kernel32/system/sysinfo.hpp>
#include <winapi/system/ntdll/ntdll.hpp>
#include <winapi/kernel32/system/time.hpp>
#include <vitreo/virtual_tsc.hpp>

#include <algorithm>
#include <chrono>
#include <memory>
#include <thread>

using namespace vitreo;
using namespace vitreo::winapi;

TEST(KuserSharedDataTest, PrimaryTebIsNotSharedUserData) {
    EXPECT_NE(pe::PRIMARY_TEB_ADDRESS, pe::SHARED_USER_DATA_ADDRESS);
    EXPECT_EQ(pe::SHARED_USER_DATA_ADDRESS, 0x7FFE0000ull);
}

TEST(KuserSharedDataTest, InstallsClockAndQpcFrequency) {
    GuestMemory memory;
    ASSERT_TRUE(install_kuser_shared_data(memory));

    const u64 qpf =
        memory.read_u64(pe::SHARED_USER_DATA_ADDRESS + 0x300).value();
    EXPECT_EQ(qpf, kQpcHz);

    const u64 ticks =
        memory.read_u64(pe::SHARED_USER_DATA_ADDRESS + 0x320).value();
    EXPECT_GT(ticks, 0u);

    const u32 sys_low =
        memory.read_u32(pe::SHARED_USER_DATA_ADDRESS + 0x14).value();
    const u32 sys_high =
        memory.read_u32(pe::SHARED_USER_DATA_ADDRESS + 0x18).value();
    const u64 filetime =
        (static_cast<u64>(sys_high) << 32) | sys_low;
    // 2020-01-01 UTC as FILETIME is well below this; 1601 would be ~0.
    EXPECT_GT(filetime, 132000000000000000ull);

    const u32 teb_self_slot =
        memory.read_u32(pe::SHARED_USER_DATA_ADDRESS + 0x18).value();
    EXPECT_NE(teb_self_slot, static_cast<u32>(pe::SHARED_USER_DATA_ADDRESS));
}

// kuser_fields_probe "page": user mode sees PAGE_READONLY, so a guest store
// is refused, while the clock source keeps the page current.
TEST(KuserSharedDataTest, PageIsReadOnlyToTheGuestAndStillTicks) {
    GuestMemory memory;
    ASSERT_TRUE(install_kuser_shared_data(memory));
    GuestAddr base = 0;
    usize size = 0;
    MemoryProtection protection = MemoryProtection::None;
    ASSERT_TRUE(memory.query_region(pe::SHARED_USER_DATA_ADDRESS, base, size, protection));
    EXPECT_EQ(base, pe::SHARED_USER_DATA_ADDRESS);
    EXPECT_EQ(protection, MemoryProtection::Read);
    EXPECT_TRUE(memory.write_u32(pe::SHARED_USER_DATA_ADDRESS + 0x330, 1).is_err());
    const u64 before = memory.read_u64(pe::SHARED_USER_DATA_ADDRESS + 0x08).value();
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    refresh_kuser_shared_data();
    EXPECT_GT(memory.read_u64(pe::SHARED_USER_DATA_ADDRESS + 0x08).value(), before);
}

TEST(KuserSharedDataTest, RefreshAdvancesTickCount) {
    GuestMemory memory;
    ASSERT_TRUE(install_kuser_shared_data(memory));
    const u64 t1 =
        memory.read_u64(pe::SHARED_USER_DATA_ADDRESS + 0x320).value();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    refresh_kuser_shared_data();
    const u64 t2 =
        memory.read_u64(pe::SHARED_USER_DATA_ADDRESS + 0x320).value();
    EXPECT_GE(t2, t1);
    EXPECT_GT(t2, t1);
}

namespace {

u64 read_ksystem_time(const GuestMemory& memory, u32 offset) {
    // KSYSTEM_TIME reader protocol: High1Time, LowPart, High2Time; retry
    // until the two high halves agree.
    for (;;) {
        const u32 high1 =
            memory.read_u32(pe::SHARED_USER_DATA_ADDRESS + offset + 4).value();
        const u32 low =
            memory.read_u32(pe::SHARED_USER_DATA_ADDRESS + offset).value();
        const u32 high2 =
            memory.read_u32(pe::SHARED_USER_DATA_ADDRESS + offset + 8).value();
        if (high1 == high2) return (static_cast<u64>(high1) << 32) | low;
    }
}

u64 kuser_tick_count_ms(const GuestMemory& memory) {
    const u64 ticks =
        memory.read_u64(pe::SHARED_USER_DATA_ADDRESS + 0x320).value();
    const u32 multiplier =
        memory.read_u32(pe::SHARED_USER_DATA_ADDRESS + 0x004).value();
    return (ticks * multiplier) >> 24;
}

}  // namespace

// filetime_tick_probe{32,64}: both APIs return KUSER_SHARED_DATA.SystemTime.
TEST(KuserSharedDataTest, CoarseTimeReadersUseThePublishedSystemTime) {
    constexpr GuestAddr kStack = 0x1000;
    constexpr GuestAddr kOutput = 0x2000;
    constexpr u32 kSystemTimeOffset = 0x014;
    for (bool long_mode : {false, true}) {
        SCOPED_TRACE(long_mode ? "x64" : "x86");
        GuestMemory memory;
        ASSERT_TRUE(install_kuser_shared_data(memory, long_mode));
        ASSERT_TRUE(memory.map_region(kStack, 0x2000, MemoryProtection::ReadWrite).is_ok());
        cpu::CpuState cpu;
        if (long_mode) {
            cpu.init_long_mode();
            cpu.gpr.rcx = 3;  // SystemTimeOfDayInformation
            cpu.gpr.rdx = kOutput;
            cpu.gpr.r8 = 48;
            cpu.gpr.r9 = 0;
        } else {
            cpu.init_protected_mode();
            ASSERT_TRUE(memory.write_u32(kStack + 4, 3).is_ok());
            ASSERT_TRUE(memory.write_u32(kStack + 8, kOutput).is_ok());
            ASSERT_TRUE(memory.write_u32(kStack + 12, 48).is_ok());
            ASSERT_TRUE(memory.write_u32(kStack + 16, 0).is_ok());
        }
        cpu.set_sp(kStack);
        Marshaler m(memory);
        m.attach_cpu(cpu);
        SysInfoManager sysinfo;
        ntdll::NtdllManager ntdll;
        unsigned stable = 0;
        for (unsigned i = 0; i < 100; ++i) {
            const u64 before = read_ksystem_time(memory, kSystemTimeOffset);
            const u64 win32 = sysinfo.get_system_time_as_filetime();
            ntdll::impl_NtQuerySystemInformation(m, ntdll);
            ASSERT_EQ(static_cast<u32>(cpu.gpr.rax), 0u);
            const u64 native = memory.read_u64(kOutput + 8).value();
            const u64 vfs = capsule::current_file_time();
            const u64 after = read_ksystem_time(memory, kSystemTimeOffset);
            for (u64 value : {win32, native, vfs}) {
                EXPECT_GE(value, before);
                EXPECT_LE(value, after);
            }
            if (before == after) ++stable;
            if (i % 20 == 0) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        EXPECT_GT(stable, 0u);
    }
}

TEST(KuserSharedDataTest, CoarseTimeFallsBackAfterTheGuestPageIsDestroyed) {
    u64 last_snapshot = 0;
    {
        GuestMemory memory;
        ASSERT_TRUE(install_kuser_shared_data(memory));
        last_snapshot = capsule::current_file_time();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(12));
    EXPECT_GT(capsule::current_file_time(), last_snapshot);
}

// Field encoding measured on Windows 11 x86 and x64
// (tools/oracle_probe/kuser_clock_probe.expected): TickCount counts 15.625 ms
// clock ticks, TickCountMultiplier is 15.625 * 2^24, the deprecated 32-bit
// TickCountLow is zero, and (TickCount * multiplier) >> 24 is GetTickCount64.
TEST(KuserSharedDataTest, TickCountUsesTheWindowsTickEncoding) {
    GuestMemory memory;
    ASSERT_TRUE(install_kuser_shared_data(memory));
    EXPECT_EQ(memory.read_u32(pe::SHARED_USER_DATA_ADDRESS + 0x004).value(),
              0x0FA00000u);
    EXPECT_EQ(memory.read_u32(pe::SHARED_USER_DATA_ADDRESS + 0x000).value(),
              0u);
    const u64 kuser_ms = kuser_tick_count_ms(memory);
    const u64 host_ms = tick_count_ms();
    EXPECT_LT(kuser_ms > host_ms ? kuser_ms - host_ms : host_ms - kuser_ms,
              32u);
}

// The kernel advances the clocks from its own timer: a reader that never
// calls into the system still sees them move, in steps of at most ~16 ms
// (kuser_clock_probe.expected: interrupt_time_advances_without_api_calls,
// interrupt_time_step_at_most_16ms, interrupt_time_advances_across_sleep100).
// Nothing here calls refresh_kuser_shared_data().
TEST(KuserSharedDataTest, ClocksAdvanceWithoutAnyRefreshCall) {
    GuestMemory memory;
    ASSERT_TRUE(install_kuser_shared_data(memory));
    const u64 i0 = read_ksystem_time(memory, 0x008);
    const u64 s0 = read_ksystem_time(memory, 0x014);
    const u64 k0 = kuser_tick_count_ms(memory);

    u64 last = i0, max_step = 0, changes = 0;
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
    while (std::chrono::steady_clock::now() < deadline) {
        const u64 now = read_ksystem_time(memory, 0x008);
        if (now != last) {
            max_step = std::max(max_step, now - last);
            last = now;
            ++changes;
        }
    }
    const u64 i1 = read_ksystem_time(memory, 0x008);
    const u64 s1 = read_ksystem_time(memory, 0x014);
    const u64 k1 = kuser_tick_count_ms(memory);

    EXPECT_GE(i1 - i0, 2'300'000u) << "InterruptTime froze";
    EXPECT_GT(changes, 0u);
    EXPECT_LE(max_step, 160'000u) << "InterruptTime stepped more than 16 ms";
    const u64 di = i1 - i0, ds = s1 - s0, dk = (k1 - k0) * 10000;
    EXPECT_LT(di > ds ? di - ds : ds - di, 200'000u)
        << "SystemTime does not track InterruptTime";
    EXPECT_LT(di > dk ? di - dk : dk - di, 200'000u)
        << "TickCount does not track InterruptTime";
}

// Address spaces come and go in tests; the clock source must never write
// into one that has been destroyed.
TEST(KuserSharedDataTest, ClockSourceOutlivesItsAddressSpaces) {
    for (int round = 0; round < 8; ++round) {
        auto memory = std::make_unique<GuestMemory>();
        ASSERT_TRUE(install_kuser_shared_data(*memory));
        std::this_thread::sleep_for(std::chrono::milliseconds(7));
        memory.reset();
        std::this_thread::sleep_for(std::chrono::milliseconds(7));
    }
    GuestMemory last;
    ASSERT_TRUE(install_kuser_shared_data(last));
    const u64 before = read_ksystem_time(last, 0x008);
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    EXPECT_GT(read_ksystem_time(last, 0x008), before);
}

// Each field is the fact its API reports (tools/oracle_probe/
// kuser_fields_probe.expected: every line "agrees" on Windows): the same
// constants the APIs return, at the offsets that probe establishes.
TEST(KuserSharedDataTest, SystemFactsMatchTheirApis) {
    for (const bool long_mode : {true, false}) {
        SCOPED_TRACE(long_mode ? "x64" : "x86");
        GuestMemory memory;
        ASSERT_TRUE(install_kuser_shared_data(memory, long_mode));
        const GuestAddr k = pe::SHARED_USER_DATA_ADDRESS;
        // ImageNumberLow / High: the native machine at both ends.
        EXPECT_EQ(memory.read_u16(k + 0x02C).value(), kNativeImageFileMachine);
        EXPECT_EQ(memory.read_u16(k + 0x02E).value(), kNativeImageFileMachine);
        // TimeZoneBias (KSYSTEM_TIME, 100 ns) and TimeZoneId.
        const ActiveTimeZone zone = active_time_zone();
        EXPECT_EQ(static_cast<i64>(memory.read_u64(k + 0x020).value()),
                  static_cast<i64>(zone.bias_minutes) * 600000000ll);
        EXPECT_EQ(memory.read_u32(k + 0x028).value(),
                  memory.read_u32(k + 0x024).value());
        EXPECT_EQ(memory.read_u32(k + 0x240).value(), zone.id);
        EXPECT_EQ(memory.read_u32(k + 0x264).value(), pe::kOsProductType);
        EXPECT_EQ(memory.read_u8(k + 0x268).value(), 1u);
        EXPECT_EQ(memory.read_u16(k + 0x26A).value(), kNativeProcessorArchitecture);
        // SuiteMask: RtlGetVersion's mask plus VER_SUITE_TERMINAL.
        EXPECT_EQ(memory.read_u32(k + 0x2D0).value(), pe::kOsSuiteMask | 0x10u);
        EXPECT_EQ(memory.read_u8(k + 0x2D4).value(), 0u);  // KdDebuggerEnabled
        EXPECT_EQ(memory.read_u8(k + 0x2D5).value() & 3u, kSystemDepPolicy);
        EXPECT_EQ(memory.read_u32(k + 0x2D8).value(), kActiveConsoleSessionId);
        EXPECT_EQ(memory.read_u8(k + 0x2EC).value(), 0u);  // SafeBootMode
        EXPECT_EQ((memory.read_u32(k + 0x2F0).value() >> 1) & 7u,
                  kElevationFlagsEnabled);
        EXPECT_EQ(memory.read_u64(k + 0x2F8).value(), 0xC3u);
        // FullNumberOfPhysicalPages, and the 32-bit count clamped from it.
        const u64 pages = memory.read_u64(k + 0x310).value();
        EXPECT_GT(pages, 0u);
        EXPECT_EQ(memory.read_u32(k + 0x2E8).value(),
                  static_cast<u32>(std::min<u64>(pages, 0xFFFFFFFFu)));
        // XSTATE_CONFIGURATION: the enabled features (Vitreo's XCR0, x87 |
        // SSE | AVX, as xstate_context_probe.expected's VM reports:
        // EnabledFeatures=7, Features[2] off=240 size=100) and their areas.
        EXPECT_EQ(memory.read_u64(k + 0x3D8).value(), 0x7u);
        EXPECT_EQ(memory.read_u64(k + 0x3E0).value(), 0x7u);
        EXPECT_EQ(memory.read_u32(k + 0x3F0).value(), 0u);
        EXPECT_EQ(memory.read_u32(k + 0x3F4).value(), 160u);
        EXPECT_EQ(memory.read_u32(k + 0x3F8).value(), 160u);
        EXPECT_EQ(memory.read_u32(k + 0x3FC).value(), 256u);
        EXPECT_EQ(memory.read_u32(k + 0x400).value(), 0x240u);
        EXPECT_EQ(memory.read_u32(k + 0x404).value(), 0x100u);
        for (u32 i = 3; i < 64; ++i) {
            EXPECT_EQ(memory.read_u64(k + 0x3F0 + i * 8).value(), 0u) << i;
        }
    }
}
