/// @file test_sysinfo.cpp
/// @brief Tests for SysInfoManager (WIN32-064, WIN32-088)

#include <gtest/gtest.h>
#include <winapi/kernel32/system/time.hpp>
#include <vitreo/common.hpp>
#include <vitreo/virtual_tsc.hpp>
#include <winapi/kernel32/system/sysinfo.hpp>
#include <capsule/vfs/host_filesystem.hpp>
#include <capsule/vfs/vfs.hpp>
#include <winapi/system/ntdll/error/error.hpp>
#include <winapi/core/marshaler.hpp>
#include <core/memory/guest_memory.hpp>
#include <core/cpu/state/cpu_state.hpp>
#include <core/pe/loader/teb_setup.hpp>
#include <winapi/kernel32/system/kuser_shared_data.hpp>

#include <algorithm>
#include <cctype>
#include <unistd.h>
#include <array>
#include <string>
#include <thread>
#include <chrono>

using namespace vitreo;
using namespace vitreo::winapi;

// =============================================================================
// Test Fixture
// =============================================================================

class SysInfoTest : public ::testing::Test {
protected:
    SysInfoManager mgr;
};

class OpticalTestFileSystem final : public capsule::HostFileSystem {
public:
    explicit OpticalTestFileSystem(std::string root)
        : HostFileSystem(std::move(root)) {}
    bool is_optical() const noexcept override { return true; }
};

TEST_F(SysInfoTest, DriveQueriesReflectMountedFilesystems) {
    capsule::Vfs vfs;
    ASSERT_TRUE(vfs.mount_drive('C',
        std::make_unique<capsule::HostFileSystem>("/tmp")).is_ok());
    ASSERT_TRUE(vfs.mount_drive('E',
        std::make_unique<OpticalTestFileSystem>("/tmp")).is_ok());
    mgr.set_vfs(&vfs);

    EXPECT_EQ(mgr.get_logical_drives(), (1u << 2) | (1u << 4));
    EXPECT_EQ(mgr.get_drive_type_w("C:\\"), 3u);
    EXPECT_EQ(mgr.get_drive_type_w("E:\\"), 5u);
}

TEST_F(SysInfoTest, GlobalMemoryStatusExReportsRemainingUserVirtual) {
    // Learn MEMORYSTATUSEX: ullTotalVirtual is this process's user-mode VA;
    // ullAvailVirtual is the unreserved remainder. The old path wrote
    // 0xFFFE0000 for both (a 4 GB empty window) regardless of mappings.
    GuestMemory memory;
    constexpr GuestAddr kCeiling = 0x7FFEFFFFu;
    constexpr GuestAddr kBuf = 0x1000;
    memory.set_maximum_user_address(kCeiling);
    ASSERT_TRUE(memory.map_region(
        kBuf, 0x10000, MemoryProtection::ReadWrite).is_ok());
    SysInfoManager local{&memory};
    cpu::CpuState cpu;
    cpu.init_protected_mode();
    Marshaler marshaler(memory);
    marshaler.attach_cpu(cpu);
    ASSERT_TRUE(memory.write_u32(kBuf, 64).is_ok());

    ASSERT_TRUE(local.global_memory_status_ex(kBuf, marshaler));
    // A size, not the top address: the user region runs from 0x10000 to the
    // ceiling inclusive (0x7FFE0000 for a non-LAA 32-bit process).
    constexpr u64 kTotal = u64{kCeiling} - 0x10000u + 1u;
    EXPECT_EQ(memory.read_u64(kBuf + 40).value_or(0), kTotal);
    EXPECT_EQ(memory.read_u64(kBuf + 48).value_or(0),
              kTotal - memory.total_mapped_size());
    EXPECT_EQ(memory.read_u64(kBuf + 56).value_or(1), 0u);
    EXPECT_NE(memory.read_u64(kBuf + 40).value_or(0), 0xFFFE0000ull);
    EXPECT_NE(memory.read_u64(kBuf + 48).value_or(0), 0xFFFE0000ull);
}

TEST_F(SysInfoTest, VolumeAdvertisesPersistentAclMetadata) {
    // A NULL root means the current drive's root, which must be mounted:
    // an unmounted letter fails ERROR_PATH_NOT_FOUND (files_ns_probe).
    capsule::Vfs vfs;
    ASSERT_TRUE(vfs.mount_drive('C',
        std::make_unique<capsule::HostFileSystem>("/tmp")).is_ok());
    mgr.set_vfs(&vfs);
    GuestMemory memory;
    ASSERT_TRUE(memory.map_region(
        0x1000, 0x1000, MemoryProtection::ReadWrite).is_ok());
    Marshaler marshaler(memory);

    ASSERT_TRUE(mgr.get_volume_information_w(
        0, 0, 0, 0, 0, 0x1000, 0, 0, marshaler));
    EXPECT_EQ(memory.read_u32(0x1000).value() & 0x8u, 0x8u);
}

// =============================================================================
// GetSystemInfo Tests
// =============================================================================

TEST_F(SysInfoTest, GetSystemInfo_PageSize4096) {
    const auto& info = mgr.get_system_info();
    EXPECT_EQ(info.page_size, 4096u);
}

TEST_F(SysInfoTest, GetSystemInfo_AMD64Architecture) {
    const auto& info = mgr.get_system_info();
    EXPECT_EQ(info.processor_architecture, 9u);  // PROCESSOR_ARCHITECTURE_AMD64
}

TEST_F(SysInfoTest, GetSystemInfo_UsesHostProcessorCount) {
    const auto& info = mgr.get_system_info();
    const u32 host_count = std::thread::hardware_concurrency();
    EXPECT_EQ(info.number_of_processors, host_count == 0 ? 1u : host_count);
}

TEST_F(SysInfoTest, GetSystemInfo_AllocationGranularity65536) {
    const auto& info = mgr.get_system_info();
    EXPECT_EQ(info.allocation_granularity, 65536u);
}

TEST(SysInfoAddressLimitTest, GetSystemInfoHonorsGuestMemoryCeiling) {
    GuestMemory memory;
    constexpr GuestAddr kLinear64Ceiling = 0x0000007F'FFFFFFFFULL;
    memory.set_maximum_user_address(kLinear64Ceiling);
    SysInfoManager limited{&memory};

    EXPECT_EQ(limited.get_system_info().max_app_address, kLinear64Ceiling);

    constexpr GuestAddr kInfo = 0x1000;
    ASSERT_TRUE(memory.map_region(
        kInfo, 0x1000, MemoryProtection::ReadWrite).is_ok());
    cpu::CpuState cpu;
    cpu.init_long_mode();
    Marshaler marshaler{memory};
    marshaler.attach_cpu(cpu);
    limited.get_native_system_info(kInfo, marshaler);
    ASSERT_TRUE(memory.read_u64(kInfo + 16).is_ok());
    EXPECT_EQ(memory.read_u64(kInfo + 16).value(), kLinear64Ceiling);
}

// =============================================================================
// GetVersionEx Tests
// =============================================================================

TEST_F(SysInfoTest, GetVersionEx_UnmanifestedCallerReportsWindows8) {
    OsVersionInfo ver;
    bool ok = mgr.get_version_ex(148, ver);
    EXPECT_TRUE(ok);
    EXPECT_EQ(ver.major_version, 6u);
    EXPECT_EQ(ver.minor_version, 2u);
    EXPECT_EQ(ver.build_number, 9200u);
}

TEST_F(SysInfoTest, GetVersionEx_Windows10ManifestReportsWindows10) {
    mgr.set_windows_10_compatible(true);
    OsVersionInfo ver;
    bool ok = mgr.get_version_ex(148, ver);
    EXPECT_TRUE(ok);
    EXPECT_EQ(ver.major_version, 10u);
    EXPECT_EQ(ver.minor_version, 0u);
    EXPECT_EQ(ver.build_number, 19041u);
}

TEST_F(SysInfoTest, GetVersionExAInitializesExtendedVersionFields) {
    constexpr GuestAddr output = 0x1000;
    constexpr GuestAddr stack = 0x3000;
    constexpr u32 os_version_info_ex_a_size = 156;
    GuestMemory memory;
    ASSERT_TRUE(memory.map_region(
        output, 0x1000, MemoryProtection::ReadWrite).is_ok());
    ASSERT_TRUE(memory.map_region(
        stack, 0x1000, MemoryProtection::ReadWrite).is_ok());
    cpu::CpuState cpu;
    cpu.init_protected_mode();
    cpu.gpr.rsp = stack + 0x800;
    Marshaler marshaler(memory);
    marshaler.attach_cpu(cpu);

    std::array<Byte, os_version_info_ex_a_size> fill;
    fill.fill(static_cast<Byte>(0xCC));
    ASSERT_TRUE(memory.write_bytes(output, fill.data(), fill.size()).is_ok());
    ASSERT_TRUE(memory.write_u32(output, os_version_info_ex_a_size).is_ok());
    ASSERT_TRUE(memory.write_u32(cpu.gpr.rsp + 4, output).is_ok());

    auto exports = create_sysinfo_thunks(mgr);
    const auto entry = std::find_if(
        exports.entries.begin(), exports.entries.end(),
        [](const ExportEntry& candidate) {
            return candidate.name == "GetVersionExA";
        });
    ASSERT_NE(entry, exports.entries.end());
    entry->handler(marshaler);

    EXPECT_EQ(static_cast<u32>(cpu.gpr.rax), 1u);
    EXPECT_EQ(memory.read_u8(output + 20).value(), 0u);
    EXPECT_EQ(memory.read_u16(output + 148).value(), 0u);
    EXPECT_EQ(memory.read_u16(output + 150).value(), 0u);
    EXPECT_EQ(memory.read_u16(output + 152).value(), 0x0100u);
    EXPECT_EQ(memory.read_u8(output + 154).value(), 1u);
    EXPECT_EQ(memory.read_u8(output + 155).value(), 0u);
}

// =============================================================================
// GetSystemTimeAsFileTime Tests
// =============================================================================

TEST_F(SysInfoTest, GetSystemTimeAsFileTime_NonZero) {
    u64 ft = mgr.get_system_time_as_filetime();
    EXPECT_GT(ft, 0u);
}

TEST_F(SysInfoTest, GetSystemTimeAsFileTime_Advances) {
    u64 ft1 = mgr.get_system_time_as_filetime();
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    u64 ft2 = mgr.get_system_time_as_filetime();
    EXPECT_GE(ft2, ft1);
}

// =============================================================================
// QueryPerformanceFrequency / Counter Tests
// =============================================================================

TEST_F(SysInfoTest, QueryPerformanceFrequency_NonZero) {
    u64 freq = mgr.query_performance_frequency();
    EXPECT_GT(freq, 0u);
}

// 10 MHz is what modern Windows reports, and matching it is a compatibility
// requirement rather than a cosmetic choice: at the previous 1 GHz a QPC delta
// crossed INT32_MAX in ~2.1 seconds, so a 32-bit guest holding a delta (or an
// intermediate such as `delta * 1000`) in a 32-bit integer overflowed here and
// never would on Windows.
TEST_F(SysInfoTest, QueryPerformanceFrequency_MatchesWindowsTenMegahertz) {
    EXPECT_EQ(mgr.query_performance_frequency(), 10'000'000ULL);
    EXPECT_EQ(mgr.query_performance_frequency(), kQpcHz);
}

// QPC and RDTSC must stay on one timebase while running at different rates,
// exactly as real hardware pairs a 10 MHz QPF with a GHz-class TSC.
TEST_F(SysInfoTest, VirtualTscRunsFasterThanQpcOnTheSameTimebase) {
    const u64 qpc_before = virtual_qpc_ticks();
    const u64 tsc_before = virtual_tsc_ticks();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const u64 qpc_elapsed = virtual_qpc_ticks() - qpc_before;
    const u64 tsc_elapsed = virtual_tsc_ticks() - tsc_before;
    ASSERT_GT(qpc_elapsed, 0u);

    const double qpc_seconds =
        static_cast<double>(qpc_elapsed) / static_cast<double>(kQpcHz);
    const double tsc_seconds =
        static_cast<double>(tsc_elapsed) / static_cast<double>(guest_tsc_hz());
    // Same elapsed wall time measured through both scalings.
    EXPECT_NEAR(qpc_seconds, tsc_seconds, 0.005);
}

TEST_F(SysInfoTest, QueryPerformanceCounter_Advances) {
    u64 c1 = mgr.query_performance_counter();
    // Small busy-wait to ensure counter advances
    std::this_thread::sleep_for(std::chrono::microseconds(10));
    u64 c2 = mgr.query_performance_counter();
    EXPECT_GT(c2, c1);
}

TEST_F(SysInfoTest, QueryPerformanceCounter_RateMatchesFrequency) {
    const u64 freq = mgr.query_performance_frequency();
    const u64 c1 = mgr.query_performance_counter();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const u64 c2 = mgr.query_performance_counter();
    ASSERT_GT(c2, c1);
    const double ms =
        static_cast<double>(c2 - c1) * 1000.0 / static_cast<double>(freq);
    EXPECT_GE(ms, 30.0);
    EXPECT_LE(ms, 200.0);
}

TEST_F(SysInfoTest, QueryUnbiasedInterruptTimePreciseUses100nsAndAdvances) {
    const u64 t1 = mgr.query_unbiased_interrupt_time_precise();
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    const u64 t2 = mgr.query_unbiased_interrupt_time_precise();
    EXPECT_GT(t2, t1);
    EXPECT_GE(t2 - t1, 1'000u);
}

TEST_F(SysInfoTest, QueryUnbiasedInterruptTimePreciseThunkWritesOutput) {
    constexpr GuestAddr output = 0x1000;
    constexpr GuestAddr stack = 0x3000;
    GuestMemory memory;
    ASSERT_TRUE(memory.map_region(
        output, 0x1000, MemoryProtection::ReadWrite).is_ok());
    ASSERT_TRUE(memory.map_region(
        stack, 0x1000, MemoryProtection::ReadWrite).is_ok());
    cpu::CpuState cpu;
    cpu.init_protected_mode();
    cpu.gpr.rsp = stack + 0x800;
    ASSERT_TRUE(memory.write_u32(cpu.gpr.rsp + 4,
                                 static_cast<u32>(output)).is_ok());
    Marshaler marshaler(memory);
    marshaler.attach_cpu(cpu);

    auto exports = create_sysinfo_thunks(mgr);
    const auto entry = std::find_if(
        exports.entries.begin(), exports.entries.end(),
        [](const ExportEntry& candidate) {
            return candidate.name == "QueryUnbiasedInterruptTimePrecise";
        });
    ASSERT_NE(entry, exports.entries.end());
    entry->handler(marshaler);
    EXPECT_GT(memory.read_u64(output).value(), 0u);
}

// QueryInterruptTime / QueryInterruptTimePrecise were missing KernelBase
// exports (Media Foundation imports them). Measured on Windows 11
// (s4_interrupt_time_probe): VOID fn(PULONGLONG) in 100 ns units; the coarse
// value / 10000 tracks GetTickCount64; precise - coarse stays under a tick;
// interrupt time >= unbiased interrupt time; precise advances across Sleep.
TEST_F(SysInfoTest, QueryInterruptTimeAndPreciseWrite100nsInterruptTime) {
    constexpr GuestAddr output = 0x1000;
    constexpr GuestAddr stack = 0x3000;
    GuestMemory memory;
    ASSERT_TRUE(memory.map_region(output, 0x1000, MemoryProtection::ReadWrite).is_ok());
    ASSERT_TRUE(memory.map_region(stack, 0x1000, MemoryProtection::ReadWrite).is_ok());
    cpu::CpuState cpu;
    cpu.init_protected_mode();
    cpu.gpr.rsp = stack + 0x800;
    ASSERT_TRUE(memory.write_u32(cpu.gpr.rsp + 4, static_cast<u32>(output)).is_ok());
    Marshaler marshaler(memory);
    marshaler.attach_cpu(cpu);
    auto exports = create_sysinfo_thunks(mgr);
    const auto find = [&](std::string_view name) {
        auto it = std::find_if(exports.entries.begin(), exports.entries.end(),
                               [&](const ExportEntry& e) { return e.name == name; });
        EXPECT_NE(it, exports.entries.end()) << name;
        return it;
    };
    const auto coarse = find("QueryInterruptTime");
    const auto precise = find("QueryInterruptTimePrecise");
    ASSERT_NE(coarse, exports.entries.end());
    ASSERT_NE(precise, exports.entries.end());
    EXPECT_EQ(coarse->stdcall_bytes, 4u);
    EXPECT_EQ(precise->stdcall_bytes, 4u);

    const u64 tick_before = tick_count_ms();
    coarse->handler(marshaler);
    const u64 c = memory.read_u64(output).value();
    precise->handler(marshaler);
    const u64 p1 = memory.read_u64(output).value();
    const u64 unbiased = mgr.query_unbiased_interrupt_time_precise();
    EXPECT_GE(c / 10000, tick_before);
    EXPECT_LE(c / 10000, tick_count_ms());
    EXPECT_GE(p1, c);
    EXPECT_LT(p1 - c, 200'000u);   // under one 15.6 ms tick (and 1 ms here)
    EXPECT_GE(p1 + 10, unbiased);  // interrupt time also counts sleep
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    precise->handler(marshaler);
    const u64 p2 = memory.read_u64(output).value();
    EXPECT_GE(p2 - p1, 290'000u);
}

TEST_F(SysInfoTest, QueryUnbiasedInterruptTimeThunkWritesOutputAndReturnsTrue) {
    constexpr GuestAddr output = 0x1000;
    constexpr GuestAddr stack = 0x3000;
    GuestMemory memory;
    ASSERT_TRUE(memory.map_region(
        output, 0x1000, MemoryProtection::ReadWrite).is_ok());
    ASSERT_TRUE(memory.map_region(
        stack, 0x1000, MemoryProtection::ReadWrite).is_ok());
    cpu::CpuState cpu;
    cpu.init_protected_mode();
    cpu.gpr.rsp = stack + 0x800;
    ASSERT_TRUE(memory.write_u32(cpu.gpr.rsp + 4,
                                 static_cast<u32>(output)).is_ok());
    ASSERT_TRUE(memory.write_u64(output, 0).is_ok());
    Marshaler marshaler(memory);
    marshaler.attach_cpu(cpu);

    auto exports = create_sysinfo_thunks(mgr);
    const auto entry = std::find_if(
        exports.entries.begin(), exports.entries.end(),
        [](const ExportEntry& candidate) {
            return candidate.name == "QueryUnbiasedInterruptTime";
        });
    ASSERT_NE(entry, exports.entries.end());
    entry->handler(marshaler);
    EXPECT_EQ(static_cast<u32>(cpu.gpr.rax), 1u);
    EXPECT_GT(memory.read_u64(output).value(), 0u);
}

TEST_F(SysInfoTest, GetSystemFirmwareTableExposesRawVirtualSmbios) {
    constexpr GuestAddr output = 0x1000;
    constexpr GuestAddr stack = 0x3000;
    constexpr u32 rsmb = 0x52534D42;  // 'RSMB'
    GuestMemory memory;
    ASSERT_TRUE(memory.map_region(
        output, 0x1000, MemoryProtection::ReadWrite).is_ok());
    ASSERT_TRUE(memory.map_region(
        stack, 0x1000, MemoryProtection::ReadWrite).is_ok());
    cpu::CpuState cpu;
    cpu.init_protected_mode();
    cpu.gpr.rsp = stack + 0x800;
    Marshaler marshaler(memory);
    marshaler.attach_cpu(cpu);

    auto exports = create_sysinfo_thunks(mgr);
    const auto entry = std::find_if(
        exports.entries.begin(), exports.entries.end(),
        [](const ExportEntry& candidate) {
            return candidate.name == "GetSystemFirmwareTable";
        });
    ASSERT_NE(entry, exports.entries.end());

    ASSERT_TRUE(memory.write_u32(cpu.gpr.rsp + 4, rsmb).is_ok());
    ASSERT_TRUE(memory.write_u32(cpu.gpr.rsp + 8, 0).is_ok());
    ASSERT_TRUE(memory.write_u32(cpu.gpr.rsp + 12, 0).is_ok());
    ASSERT_TRUE(memory.write_u32(cpu.gpr.rsp + 16, 0).is_ok());
    entry->handler(marshaler);
    const u32 required = static_cast<u32>(cpu.gpr.rax);
    ASSERT_GT(required, 8u);

    ASSERT_TRUE(memory.write_u32(
        cpu.gpr.rsp + 12, static_cast<u32>(output)).is_ok());
    ASSERT_TRUE(memory.write_u32(cpu.gpr.rsp + 16, required).is_ok());
    entry->handler(marshaler);
    EXPECT_EQ(static_cast<u32>(cpu.gpr.rax), required);

    std::array<u8, 8> header{};
    ASSERT_TRUE(memory.read_bytes(
        output, header.data(), header.size()).is_ok());
    EXPECT_EQ(header[0], 0u);
    EXPECT_EQ(header[1], 3u);   // SMBIOS 3.6
    EXPECT_EQ(header[2], 6u);
    EXPECT_EQ(header[3], 0u);   // DmiRevision, as Windows reports it
    const u32 table_length =
        static_cast<u32>(header[4]) |
        (static_cast<u32>(header[5]) << 8) |
        (static_cast<u32>(header[6]) << 16) |
        (static_cast<u32>(header[7]) << 24);
    EXPECT_EQ(table_length + header.size(), required);

    std::array<char, 4096> table{};
    ASSERT_LE(table_length, table.size());
    ASSERT_TRUE(memory.read_bytes(
        output + header.size(), reinterpret_cast<u8*>(table.data()),
        table_length).is_ok());
    const std::string table_bytes(table.data(), table_length);
    EXPECT_TRUE(
        table_bytes.find("Apple Inc.") != std::string::npos ||
        table_bytes.find("Vitreo") != std::string::npos);
    EXPECT_EQ(table_bytes.find("VITREO-0001"), std::string::npos);
    EXPECT_EQ(table_bytes.find("VITREO-MB-0001"), std::string::npos);
}

TEST_F(SysInfoTest, GetSystemFirmwareTableReportsShortBuffer) {
    constexpr GuestAddr output = 0x1000;
    constexpr GuestAddr stack = 0x3000;
    GuestMemory memory;
    ASSERT_TRUE(memory.map_region(
        output, 0x1000, MemoryProtection::ReadWrite).is_ok());
    ASSERT_TRUE(memory.map_region(
        stack, 0x1000, MemoryProtection::ReadWrite).is_ok());
    cpu::CpuState cpu;
    cpu.init_protected_mode();
    cpu.gpr.rsp = stack + 0x800;
    ASSERT_TRUE(memory.write_u32(
        cpu.gpr.rsp + 4, 0x52534D42).is_ok());
    ASSERT_TRUE(memory.write_u32(cpu.gpr.rsp + 8, 0).is_ok());
    ASSERT_TRUE(memory.write_u32(
        cpu.gpr.rsp + 12, static_cast<u32>(output)).is_ok());
    ASSERT_TRUE(memory.write_u32(cpu.gpr.rsp + 16, 4).is_ok());
    Marshaler marshaler(memory);
    marshaler.attach_cpu(cpu);

    auto exports = create_sysinfo_thunks(mgr);
    const auto entry = std::find_if(
        exports.entries.begin(), exports.entries.end(),
        [](const ExportEntry& candidate) {
            return candidate.name == "GetSystemFirmwareTable";
        });
    ASSERT_NE(entry, exports.entries.end());
    entry->handler(marshaler);
    EXPECT_GT(static_cast<u32>(cpu.gpr.rax), 4u);
    EXPECT_EQ(get_last_error(), error_codes::ERROR_INSUFFICIENT_BUFFER);
}

// =============================================================================
// IsProcessorFeaturePresent Tests
// =============================================================================

TEST_F(SysInfoTest, IsProcessorFeaturePresent_SSE_True) {
    EXPECT_TRUE(mgr.is_processor_feature_present(pf::PF_XMMI_INSTRUCTIONS_AVAILABLE));
}

TEST_F(SysInfoTest, IsProcessorFeaturePresent_SSE2_True) {
    EXPECT_TRUE(mgr.is_processor_feature_present(pf::PF_XMMI64_INSTRUCTIONS_AVAILABLE));
}

TEST_F(SysInfoTest, IsProcessorFeaturePresent_Unknown_False) {
    EXPECT_FALSE(mgr.is_processor_feature_present(9999));
}

TEST_F(SysInfoTest, IsProcessorFeaturePresent_Fastfail_True) {
    EXPECT_TRUE(mgr.is_processor_feature_present(pf::PF_FASTFAIL_AVAILABLE));
}

TEST_F(SysInfoTest, IsProcessorFeaturePresent_RdtscAndPae_True) {
    EXPECT_TRUE(mgr.is_processor_feature_present(pf::PF_RDTSC_INSTRUCTION_AVAILABLE));
    EXPECT_TRUE(mgr.is_processor_feature_present(pf::PF_PAE_ENABLED));
}

// Audit 01 IsProcessorFeaturePresent #1-#3. Windows derives each PF from
// CPUID (tools/oracle_probe/processor_features_probe.expected: every rule
// line reads eq-cpuid on x64 and WOW64). Vitreo's virtual CPU advertises
// XSAVE/OSXSAVE, SSSE3, SSE4.1, SSE4.2, AVX, BMI2 in both modes and AVX2 in
// long mode only (core/cpu/cpuid_synth.hpp), and no FSGSBASE / VMX.
TEST_F(SysInfoTest, IsProcessorFeaturePresent_FollowsVirtualCpuid) {
    for (const bool long_mode : {true, false}) {
        SCOPED_TRACE(long_mode ? "x64" : "x86");
        for (const u32 f : {pf::PF_XSAVE_ENABLED, pf::PF_SSSE3_INSTRUCTIONS_AVAILABLE,
                            pf::PF_SSE4_1_INSTRUCTIONS_AVAILABLE,
                            pf::PF_SSE4_2_INSTRUCTIONS_AVAILABLE,
                            pf::PF_AVX_INSTRUCTIONS_AVAILABLE,
                            pf::PF_BMI2_INSTRUCTIONS_AVAILABLE,
                            pf::PF_COMPARE_EXCHANGE128, pf::PF_SSE3_INSTRUCTIONS_AVAILABLE,
                            pf::PF_MMX_INSTRUCTIONS_AVAILABLE}) {
            EXPECT_TRUE(mgr.is_processor_feature_present(f, long_mode)) << f;
        }
        EXPECT_EQ(mgr.is_processor_feature_present(
                      pf::PF_AVX2_INSTRUCTIONS_AVAILABLE, long_mode),
                  long_mode);
        // Not advertised by CPUID: FSGSBASE (7.EBX[0]), VMX (1.ECX[5]),
        // RDRAND, RDTSCP, ERMS, AVX-512F, 3DNow!.
        for (const u32 f : {pf::PF_RDWRFSGSBASE_AVAILABLE,
                            pf::PF_SECOND_LEVEL_ADDRESS_TRANSLATION,
                            pf::PF_VIRT_FIRMWARE_ENABLED,
                            pf::PF_RDRAND_INSTRUCTION_AVAILABLE,
                            pf::PF_RDTSCP_INSTRUCTION_AVAILABLE,
                            pf::PF_ERMS_AVAILABLE,
                            pf::PF_AVX512F_INSTRUCTIONS_AVAILABLE,
                            pf::PF_3DNOW_INSTRUCTIONS_AVAILABLE}) {
            EXPECT_FALSE(mgr.is_processor_feature_present(f, long_mode)) << f;
        }
        // Constant on Windows 10/11 (probe: PF 9/12/23 value=1, PF 11 value=0,
        // every ARM/PPC/Alpha index value=0).
        EXPECT_TRUE(mgr.is_processor_feature_present(pf::PF_NX_ENABLED, long_mode));
        EXPECT_TRUE(mgr.is_processor_feature_present(pf::PF_FASTFAIL_AVAILABLE, long_mode));
        EXPECT_FALSE(mgr.is_processor_feature_present(pf::PF_SSE_DAZ_MODE_AVAILABLE, long_mode));
        for (const u32 f : {0u, 1u, 4u, 5u, 15u, 16u, 18u, 19u, 24u, 29u, 34u, 43u,
                            59u, 62u, 63u, 64u, 88u, 127u}) {
            EXPECT_FALSE(mgr.is_processor_feature_present(f, long_mode)) << f;
        }
    }
}

// KUSER_SHARED_DATA.ProcessorFeatures[64] must equal the API for every index
// (probe .expected: "ksd-eq" on every line below 64).
TEST(KuserSharedDataTest, ProcessorFeaturesMatchIsProcessorFeaturePresent) {
    for (const bool long_mode : {true, false}) {
        GuestMemory mem;
        ASSERT_TRUE(install_kuser_shared_data(mem, long_mode));
        for (u32 f = 0; f < pf::PROCESSOR_FEATURE_MAX; ++f) {
            const u8 v = mem.read_u8(pe::SHARED_USER_DATA_ADDRESS + 0x274 + f).value_or(0xFF);
            EXPECT_EQ(v, processor_feature_present_for_cpu(f, long_mode) ? 1 : 0)
                << "PF " << f << (long_mode ? " x64" : " x86");
        }
    }
}

// =============================================================================
// GetComputerName / GetComputerNameEx
// =============================================================================
//
// Expected names come from the host directly (gethostname(3), what macOS
// `hostname` prints), derived here by the Microsoft Learn "Computer Names"
// rule, not through platform/host_computer_name. Sizes, errors and buffer
// contents are the rows of tools/oracle_probe/computer_name_probe.expected
// (Windows 11 x64; the .x86.expected is identical).

namespace {

std::string host_dns_label() {
    char buf[257] = {};
    EXPECT_EQ(::gethostname(buf, 256), 0);
    std::string s(buf);
    s = s.substr(0, s.find('.'));
    if (s.size() > 63) s.resize(63);
    for (char& c : s) {
        if (!std::isalnum(static_cast<unsigned char>(c)) && c != '-') c = '-';
    }
    return s.empty() ? std::string("localhost") : s;
}

std::string host_netbios() {
    std::string s = host_dns_label().substr(0, 15);
    for (char& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

}  // namespace

class ComputerNameTest : public ::testing::Test {
protected:
    static constexpr GuestAddr BUF_ADDR  = 0x1000;
    static constexpr GuestAddr SIZE_ADDR = 0x2000;
    static constexpr GuestAddr STACK     = 0x3000;

    void SetUp() override {
        ASSERT_TRUE(mem.map_region(BUF_ADDR, 0x1000, MemoryProtection::ReadWrite).is_ok());
        ASSERT_TRUE(mem.map_region(SIZE_ADDR, 0x1000, MemoryProtection::ReadWrite).is_ok());
        ASSERT_TRUE(mem.map_region(STACK, 0x1000, MemoryProtection::ReadWrite).is_ok());
        cpu.init_protected_mode();
        cpu.gpr.rsp = STACK + 0x800;
        m.attach_cpu(cpu);
        fill();
    }

    // The probe fills buffers with '#' to see what a failed call writes.
    void fill() {
        for (u32 i = 0; i < 0x200; ++i) (void)mem.write_u16(BUF_ADDR + i * 2, u'#');
    }
    u32 size() { return m.read_u32(SIZE_ADDR).value(); }
    u16 wide_at(u32 i) { return mem.read_u16(BUF_ADDR + i * 2).value(); }
    u8 byte_at(u32 i) { return mem.read_u8(BUF_ADDR + i).value(); }

    // Calls GetComputerNameEx(W or A) with *nSize = n; returns the BOOL.
    u32 ex(u32 type, u32 n, bool wide, GuestAddr buf = BUF_ADDR) {
        (void)m.write_u32(SIZE_ADDR, n);
        set_last_error(0xDEAD);
        get_computer_name_ex(m, type, buf, SIZE_ADDR, wide);
        return static_cast<u32>(m.return_value());
    }

    SysInfoManager mgr;
    GuestMemory mem;
    cpu::CpuState cpu;
    Marshaler m{mem};
};

TEST_F(ComputerNameTest, NamesFollowTheHost) {
    EXPECT_EQ(mgr.get_computer_name(), host_netbios());
    EXPECT_EQ(mgr.get_dns_host_name(), host_dns_label());
}

// "W buf/len+1" / "A buf/len+1": NetBIOS name, size = len, last error 203.
TEST_F(ComputerNameTest, GetComputerNameWAndA_Success) {
    const std::string nb = host_netbios();
    const u32 len = static_cast<u32>(nb.size());
    (void)m.write_u32(SIZE_ADDR, len + 1);
    set_last_error(0xDEAD);
    ASSERT_TRUE(mgr.get_computer_name_w(BUF_ADDR, SIZE_ADDR, m));
    EXPECT_EQ(m.read_wide_string(BUF_ADDR).value(), nb);
    EXPECT_EQ(size(), len);
    EXPECT_EQ(get_last_error(), error_codes::ERROR_ENVVAR_NOT_FOUND);

    (void)m.write_u32(SIZE_ADDR, len + 1);
    set_last_error(0xDEAD);
    ASSERT_TRUE(mgr.get_computer_name_a(BUF_ADDR, SIZE_ADDR, m));
    EXPECT_EQ(m.read_ansi_string(BUF_ADDR).value(), nb);
    EXPECT_EQ(size(), len);
    EXPECT_EQ(get_last_error(), error_codes::ERROR_ENVVAR_NOT_FOUND);
}

// "W null/0", "W buf/len", "A null/0", "A buf/len": ERROR_BUFFER_OVERFLOW,
// size = len+1, buffer untouched; a NULL buffer is the same failure.
TEST_F(ComputerNameTest, GetComputerNameWAndA_TooSmallOrNull) {
    const u32 len = static_cast<u32>(host_netbios().size());
    for (const bool wide : {true, false}) {
        for (const GuestAddr buf : {GuestAddr{0}, BUF_ADDR}) {
            const u32 n_in = buf == 0 ? 0 : len;
            fill();
            (void)m.write_u32(SIZE_ADDR, n_in);
            const bool ok = wide ? mgr.get_computer_name_w(buf, SIZE_ADDR, m)
                                 : mgr.get_computer_name_a(buf, SIZE_ADDR, m);
            EXPECT_FALSE(ok);
            EXPECT_EQ(get_last_error(), error_codes::ERROR_BUFFER_OVERFLOW);
            EXPECT_EQ(size(), len + 1);
            EXPECT_EQ(wide_at(0), u'#');
        }
    }
}

// "ExW/ExA t=0..7 buf/len+1": the name per type, size = len; last error 203
// for 0..3 and untouched (0xDEAD) for the Physical types 4..7. The DNS
// domain is empty, so DnsFullyQualified is the host name and W needs len+2.
TEST_F(ComputerNameTest, GetComputerNameEx_EveryType) {
    const std::string nb = host_netbios();
    const std::string dns = host_dns_label();
    for (u32 type = 0; type < 8; ++type) {
        const std::string want = (type & 3) == 0 ? nb : (type & 3) == 2 ? "" : dns;
        for (const bool wide : {true, false}) {
            const u32 fits = static_cast<u32>(want.size()) + ((wide && (type & 3) == 3) ? 2 : 1);
            fill();
            ASSERT_EQ(ex(type, fits, wide), 1u) << type << wide;
            EXPECT_EQ(wide ? m.read_wide_string(BUF_ADDR).value()
                           : m.read_ansi_string(BUF_ADDR).value(), want) << type;
            EXPECT_EQ(size(), want.size()) << type;
            EXPECT_EQ(get_last_error(), type < 4 ? error_codes::ERROR_ENVVAR_NOT_FOUND : 0xDEADu)
                << type;
        }
    }
}

// "null/0" rows: ERROR_MORE_DATA and the required size with the NUL; W
// DnsFullyQualified asks len+2, A len+1; the empty domain asks 1.
TEST_F(ComputerNameTest, GetComputerNameEx_SizeQuery) {
    const u32 nb = static_cast<u32>(host_netbios().size());
    const u32 dns = static_cast<u32>(host_dns_label().size());
    for (u32 type = 0; type < 8; ++type) {
        const u32 len = (type & 3) == 0 ? nb : (type & 3) == 2 ? 0 : dns;
        for (const bool wide : {true, false}) {
            EXPECT_EQ(ex(type, 0, wide, 0), 0u);
            EXPECT_EQ(get_last_error(), error_codes::ERROR_MORE_DATA);
            EXPECT_EQ(size(), len + ((wide && (type & 3) == 3) ? 2u : 1u)) << type << wide;
        }
    }
}

// "partial" rows: what a failed W call leaves. NetBIOS: untouched. DNS host
// name: a NUL at [0] for 1..len units, untouched for 0. DnsFullyQualified
// with len+1 units: the host and a '.', no NUL. A never writes on failure.
TEST_F(ComputerNameTest, GetComputerNameEx_FailedCallBuffer) {
    const std::string dns = host_dns_label();
    const u32 len = static_cast<u32>(dns.size());
    for (const u32 type : {0u, 4u}) {
        fill();
        EXPECT_EQ(ex(type, 1, true), 0u);
        EXPECT_EQ(wide_at(0), u'#');
    }
    for (const u32 type : {1u, 3u, 5u, 7u}) {
        fill();
        EXPECT_EQ(ex(type, 0, true), 0u);
        EXPECT_EQ(wide_at(0), u'#') << type;
        for (const u32 n : {1u, len}) {
            fill();
            EXPECT_EQ(ex(type, n, true), 0u);
            EXPECT_EQ(get_last_error(), error_codes::ERROR_MORE_DATA);
            EXPECT_EQ(wide_at(0), 0u) << type << " n=" << n;
            EXPECT_EQ(wide_at(1), u'#');
        }
    }
    for (const u32 type : {3u, 7u}) {
        fill();
        EXPECT_EQ(ex(type, len + 1, true), 0u);
        EXPECT_EQ(size(), len + 2);
        for (u32 i = 0; i < len; ++i) EXPECT_EQ(wide_at(i), static_cast<u16>(dns[i]));
        EXPECT_EQ(wide_at(len), u'.');
        EXPECT_EQ(wide_at(len + 1), u'#');
    }
    // A: one unit short of the NUL for each form ("ExA t=0/1/3 buf/len").
    const u32 nb_len = static_cast<u32>(host_netbios().size());
    for (const u32 type : {0u, 1u, 3u}) {
        fill();
        EXPECT_EQ(ex(type, type == 0 ? nb_len : len, false), 0u);
        EXPECT_EQ(byte_at(0), '#') << type;
    }
}

// "t=8", "t=9", "t=2147483647": ERROR_INVALID_PARAMETER, *nSize and the
// buffer untouched.
TEST_F(ComputerNameTest, GetComputerNameEx_InvalidType) {
    for (const u32 type : {8u, 9u, 0x7FFFFFFFu}) {
        for (const bool wide : {true, false}) {
            fill();
            EXPECT_EQ(ex(type, 7, wide), 0u);
            EXPECT_EQ(get_last_error(), error_codes::ERROR_INVALID_PARAMETER);
            EXPECT_EQ(size(), 7u);
            EXPECT_EQ(wide_at(0), u'#');
        }
    }
}

namespace {

const ExportEntry* find_export(const DllExports& exports, const char* name) {
    const auto it = std::find_if(
        exports.entries.begin(), exports.entries.end(),
        [name](const ExportEntry& candidate) {
            return candidate.name == name;
        });
    return it == exports.entries.end() ? nullptr : &*it;
}

} // namespace

TEST_F(SysInfoTest, Wow64ProcessReportsTrueFor32BitOnAmd64) {
    constexpr GuestAddr out = 0x1000;
    constexpr GuestAddr stack = 0x3000;
    GuestMemory memory;
    ASSERT_TRUE(memory.map_region(
        out, 0x1000, MemoryProtection::ReadWrite).is_ok());
    ASSERT_TRUE(memory.map_region(
        stack, 0x1000, MemoryProtection::ReadWrite).is_ok());
    cpu::CpuState cpu;
    cpu.init_protected_mode();
    cpu.gpr.rsp = stack + 0x800;
    Marshaler marshaler(memory);
    marshaler.attach_cpu(cpu);
    ASSERT_TRUE(memory.write_u32(cpu.gpr.rsp + 4, 0xFFFFFFFFu).is_ok());
    ASSERT_TRUE(memory.write_u32(cpu.gpr.rsp + 8, out).is_ok());

    const auto exports = create_sysinfo_thunks(mgr);
    const auto* entry = find_export(exports, "IsWow64Process");
    ASSERT_NE(entry, nullptr);
    entry->handler(marshaler);
    EXPECT_EQ(static_cast<u32>(cpu.gpr.rax), 1u);
    EXPECT_EQ(memory.read_u32(out).value(), 1u);
}

TEST_F(SysInfoTest, Wow64ProcessReportsFalseFor64Bit) {
    constexpr GuestAddr out = 0x1000;
    constexpr GuestAddr stack = 0x3000;
    GuestMemory memory;
    ASSERT_TRUE(memory.map_region(
        out, 0x1000, MemoryProtection::ReadWrite).is_ok());
    ASSERT_TRUE(memory.map_region(
        stack, 0x1000, MemoryProtection::ReadWrite).is_ok());
    cpu::CpuState cpu;
    cpu.init_long_mode();
    cpu.gpr.rsp = stack + 0x800;
    cpu.gpr.rcx = 0xFFFFFFFFFFFFFFFFull;
    cpu.gpr.rdx = out;
    Marshaler marshaler(memory);
    marshaler.attach_cpu(cpu);

    const auto exports = create_sysinfo_thunks(mgr);
    const auto* entry = find_export(exports, "IsWow64Process");
    ASSERT_NE(entry, nullptr);
    entry->handler(marshaler);
    EXPECT_EQ(cpu.gpr.rax, 1u);
    EXPECT_EQ(memory.read_u32(out).value(), 0u);
}

TEST_F(SysInfoTest, Wow64Process2ReportsI386GuestOnAmd64Host) {
    constexpr GuestAddr proc = 0x1000;
    constexpr GuestAddr native = 0x1004;
    constexpr GuestAddr stack = 0x3000;
    GuestMemory memory;
    ASSERT_TRUE(memory.map_region(
        proc, 0x1000, MemoryProtection::ReadWrite).is_ok());
    ASSERT_TRUE(memory.map_region(
        stack, 0x1000, MemoryProtection::ReadWrite).is_ok());
    cpu::CpuState cpu;
    cpu.init_protected_mode();
    cpu.gpr.rsp = stack + 0x800;
    Marshaler marshaler(memory);
    marshaler.attach_cpu(cpu);
    ASSERT_TRUE(memory.write_u32(cpu.gpr.rsp + 4, 0xFFFFFFFFu).is_ok());
    ASSERT_TRUE(memory.write_u32(cpu.gpr.rsp + 8, proc).is_ok());
    ASSERT_TRUE(memory.write_u32(cpu.gpr.rsp + 12, native).is_ok());

    const auto exports = create_sysinfo_thunks(mgr);
    const auto* entry = find_export(exports, "IsWow64Process2");
    ASSERT_NE(entry, nullptr);
    entry->handler(marshaler);
    EXPECT_EQ(static_cast<u32>(cpu.gpr.rax), 1u);
    EXPECT_EQ(memory.read_u16(proc).value(), 0x014cu);
    EXPECT_EQ(memory.read_u16(native).value(), 0x8664u);
}

TEST_F(SysInfoTest, GetSystemInfoWow64ViewIsIntelNativeIsAmd64) {
    constexpr GuestAddr wow_info = 0x1000;
    constexpr GuestAddr native_info = 0x1100;
    constexpr GuestAddr stack = 0x3000;
    GuestMemory memory;
    ASSERT_TRUE(memory.map_region(
        wow_info, 0x1000, MemoryProtection::ReadWrite).is_ok());
    ASSERT_TRUE(memory.map_region(
        stack, 0x1000, MemoryProtection::ReadWrite).is_ok());
    cpu::CpuState cpu;
    cpu.init_protected_mode();
    cpu.gpr.rsp = stack + 0x800;
    Marshaler marshaler(memory);
    marshaler.attach_cpu(cpu);
    ASSERT_TRUE(memory.write_u32(cpu.gpr.rsp + 4, wow_info).is_ok());

    const auto exports = create_sysinfo_thunks(mgr);
    const auto* get_si = find_export(exports, "GetSystemInfo");
    ASSERT_NE(get_si, nullptr);
    get_si->handler(marshaler);
    EXPECT_EQ(memory.read_u16(wow_info).value(), 0u);

    ASSERT_TRUE(memory.write_u32(cpu.gpr.rsp + 4, native_info).is_ok());
    const auto* get_native = find_export(exports, "GetNativeSystemInfo");
    ASSERT_NE(get_native, nullptr);
    get_native->handler(marshaler);
    EXPECT_EQ(memory.read_u16(native_info).value(), 9u);
}
