// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_ntdll_ext.cpp
/// @brief Unit tests for ntdll extended functions (WIN32-086): NTSTATUS mapping, version, NtClose, delay, Rtl memory helpers, system information

#include "ntdll_ext_test_fixture.hpp"

// =============================================================================
// RtlNtStatusToDosError Tests
// =============================================================================

TEST_F(NtdllExtTest, StatusToDosError_Success) {
    EXPECT_EQ(mgr.nt_status_to_dos_error(nt_status::STATUS_SUCCESS), 0u);
}

TEST_F(NtdllExtTest, StatusToDosError_InvalidHandle) {
    EXPECT_EQ(mgr.nt_status_to_dos_error(nt_status::STATUS_INVALID_HANDLE), 6u);
}

TEST_F(NtdllExtTest, StatusToDosError_AccessDenied) {
    EXPECT_EQ(mgr.nt_status_to_dos_error(nt_status::STATUS_ACCESS_DENIED), 5u);
}

TEST_F(NtdllExtTest, StatusToDosError_Unknown) {
    EXPECT_EQ(mgr.nt_status_to_dos_error(0xDEADBEEF), 317u);
}

TEST_F(NtdllExtTest, StatusToDosError_BrokenPipe) {
    EXPECT_EQ(mgr.nt_status_to_dos_error(0xC000014Bu), 109u);
}

TEST_F(NtdllExtTest, StatusToDosError_UnwrapsWin32Facility) {
    EXPECT_EQ(mgr.nt_status_to_dos_error(0x8007006Du), 109u);
    EXPECT_EQ(mgr.nt_status_to_dos_error(0xC007006Du), 109u);
    EXPECT_EQ(mgr.nt_status_to_dos_error(0x800703E3u), 995u);
    EXPECT_EQ(mgr.nt_status_to_dos_error(0xC0070005u), 5u);
}

TEST_F(NtdllExtTest, StatusToDosError_Cancelled) {
    EXPECT_EQ(mgr.nt_status_to_dos_error(0xC0000120u), 995u);
}

TEST_F(NtdllExtTest, StatusToDosError_InvalidParameter) {
    EXPECT_EQ(mgr.nt_status_to_dos_error(nt_status::STATUS_INVALID_PARAMETER), 87u);
}

TEST_F(NtdllExtTest, StatusToDosError_ObjectNameNotFound) {
    EXPECT_EQ(mgr.nt_status_to_dos_error(nt_status::STATUS_OBJECT_NAME_NOT_FOUND), 2u);
}

TEST_F(NtdllExtTest, StatusToDosError_NoMemory) {
    EXPECT_EQ(mgr.nt_status_to_dos_error(nt_status::STATUS_NO_MEMORY), 8u);
}

// =============================================================================
// RtlGetVersion Tests
// =============================================================================

TEST_F(NtdllExtTest, GetVersion_Major) {
    auto ver = mgr.get_version();
    EXPECT_EQ(ver.major, 10u);
}

TEST_F(NtdllExtTest, GetVersion_Build) {
    auto ver = mgr.get_version();
    EXPECT_EQ(ver.build, 19041u);
}

TEST_F(NtdllExtTest, GetVersion_PlatformId) {
    auto ver = mgr.get_version();
    EXPECT_EQ(ver.platform_id, 2u);
}

TEST_F(NtdllExtTest, QueryElevationFlagsReportsUacBrokerEnabled) {
    GuestMemory memory;
    constexpr GuestAddr kData = 0x10000;
    constexpr GuestAddr kStack = 0x20000;
    ASSERT_TRUE(memory.map_region(
        kData, 0x1000, MemoryProtection::ReadWrite).is_ok());
    ASSERT_TRUE(memory.map_region(
        kStack, 0x1000, MemoryProtection::ReadWrite).is_ok());

    cpu::CpuState cpu;
    cpu.init_protected_mode();
    cpu.gpr.rsp = kStack + 0x800;
    ASSERT_TRUE(memory.write_u32(cpu.gpr.rsp + 4, kData).is_ok());

    Marshaler marshaler(memory);
    marshaler.attach_cpu(cpu);
    auto exports = make_ntdll_ext_exports(mgr);
    auto entry = std::find_if(
        exports.entries.begin(), exports.entries.end(),
        [](const ExportEntry& candidate) {
            return candidate.name == "RtlQueryElevationFlags";
        });
    ASSERT_NE(entry, exports.entries.end());

    entry->handler(marshaler);

    EXPECT_EQ(cpu.gpr.rax, nt_status::STATUS_SUCCESS);
    EXPECT_EQ(memory.read_u32(kData).value(), 0x1u);
}

// =============================================================================
// NtClose Tests
// =============================================================================

TEST_F(NtdllExtTest, NtClose_ReturnsSuccess) {
    EXPECT_EQ(mgr.nt_close(0x1234), nt_status::STATUS_SUCCESS);
}

TEST_F(NtdllExtTest, NtClose_ZeroHandle) {
    EXPECT_EQ(mgr.nt_close(0), nt_status::STATUS_INVALID_HANDLE);
}

// =============================================================================
// NtDelayExecution Tests
// =============================================================================

// nt_alert_wait_probe.expected "delay_zero status=40000024": with no other
// thread ready, a zero delay reports STATUS_NO_YIELD_PERFORMED.
TEST_F(NtdllExtTest, DelayExecution_ZeroDelay) {
    u32 status = mgr.nt_delay_execution(false, 0);
    EXPECT_EQ(status, nt_status::STATUS_NO_YIELD_PERFORMED);
}

TEST_F(NtdllExtTest, DelayExecution_NegativeRelative) {
    // Negative = relative time, -10000 = 1ms
    u32 status = mgr.nt_delay_execution(false, -10000);
    EXPECT_EQ(status, nt_status::STATUS_SUCCESS);
}

// =============================================================================
// Rtl Memory Operation Tests
// =============================================================================

TEST_F(NtdllExtTest, RtlCopyMemory_CopiesCorrectly) {
    const u8 src[] = {0xDE, 0xAD, 0xBE, 0xEF};
    u8 dst[4] = {};

    NtdllExtManager::rtl_copy_memory(dst, src, sizeof(src));
    EXPECT_EQ(std::memcmp(dst, src, sizeof(src)), 0);
}

TEST_F(NtdllExtTest, RtlZeroMemory_Zeros) {
    u8 buf[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    NtdllExtManager::rtl_zero_memory(buf, sizeof(buf));

    for (auto b : buf) {
        EXPECT_EQ(b, 0u);
    }
}

TEST_F(NtdllExtTest, RtlMoveMemory_HandlesOverlap) {
    u8 buf[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    // Overlapping move: copy buf[0..4] to buf[2..6]
    NtdllExtManager::rtl_move_memory(buf + 2, buf, 4);

    EXPECT_EQ(buf[2], 1u);
    EXPECT_EQ(buf[3], 2u);
    EXPECT_EQ(buf[4], 3u);
    EXPECT_EQ(buf[5], 4u);
}

TEST_F(NtdllExtTest, RtlFillMemory_Fills) {
    u8 buf[6] = {};
    NtdllExtManager::rtl_fill_memory(buf, sizeof(buf), 0xAB);

    for (auto b : buf) {
        EXPECT_EQ(b, 0xABu);
    }
}

// =============================================================================
// NtQuerySystemInformation Tests
// =============================================================================

TEST_F(NtdllExtTest, QuerySystemInfo_BasicInformation) {
    NtdllExtManager::SystemBasicInfo info{};
    u32 return_len = 0;

    u32 status = mgr.query_system_info(0, &info, sizeof(info), &return_len);

    EXPECT_EQ(status, nt_status::STATUS_SUCCESS);
    EXPECT_EQ(info.page_size, 4096u);
    EXPECT_EQ(info.allocation_granularity, 65536u);
    EXPECT_EQ(info.number_of_processors, 4u);
    EXPECT_GT(return_len, 0u);
}

TEST_F(NtdllExtTest, QuerySystemInfo_BasicInformation_BufferTooSmall) {
    u8 buf[4] = {};
    u32 return_len = 0;

    u32 status = mgr.query_system_info(0, buf, sizeof(buf), &return_len);
    EXPECT_EQ(status, nt_status::STATUS_INFO_LENGTH_MISMATCH);
}

TEST_F(NtdllExtTest, QuerySystemInfo_InvalidClass) {
    u8 buf[256] = {};
    u32 return_len = 0;

    u32 status = mgr.query_system_info(9999, buf, sizeof(buf), &return_len);
    EXPECT_EQ(status, nt_status::STATUS_INVALID_INFO_CLASS);
}

// =============================================================================
// NTSTATUS Extended Constants Tests
// =============================================================================

TEST_F(NtdllExtTest, NtStatusExtConstants) {
    EXPECT_EQ(nt_status::STATUS_INVALID_PARAMETER,     0xC000000Du);
    EXPECT_EQ(nt_status::STATUS_ACCESS_DENIED,          0xC0000022u);
    EXPECT_EQ(nt_status::STATUS_OBJECT_NAME_NOT_FOUND,  0xC0000034u);
    EXPECT_EQ(nt_status::STATUS_NO_MEMORY,              0xC0000017u);
    EXPECT_EQ(nt_status::STATUS_NOT_IMPLEMENTED,        0xC0000002u);
}

// =============================================================================
// NtQuerySystemInformation(SystemModuleInformation = 11)
// Expected values: tools/oracle_probe/system_module_information_probe.expected
// (x64) and .x86.expected, Windows 11 at Medium / Low integrity.
// =============================================================================

#include <winapi/system/ntdll/ntdll_internal.hpp>
#include <winapi/system/ntdll/nt_system_basic_info.hpp>
#include <filesystem>
#include <fstream>

namespace {
struct SystemModuleRig {
    static constexpr GuestAddr kStack = 0x8000;
    static constexpr GuestAddr kRetLen = 0x9000;
    static constexpr GuestAddr kBuf = 0x10000;
    GuestMemory memory;
    cpu::CpuState cpu;
    Marshaler marshaler{memory};
    NtdllExtManager& mgr;
    bool x64;

    SystemModuleRig(NtdllExtManager& manager, bool is_64bit)
        : mgr(manager), x64(is_64bit) {
        EXPECT_TRUE(memory.map_region(
            0x1000, 0x30000, MemoryProtection::ReadWrite).is_ok());
        if (x64) cpu.init_long_mode(); else cpu.init_protected_mode();
        cpu.set_sp(kStack);
        marshaler.attach_cpu(cpu);
    }
    u32 call(GuestAddr buf, u32 len, GuestAddr ret_len, u32 info_class = 11) {
        EXPECT_TRUE(memory.write_u32(kRetLen, 0xDEADBEEF).is_ok());
        if (x64) {
            cpu.gpr.rcx = info_class; cpu.gpr.rdx = buf; cpu.gpr.r8 = len; cpu.gpr.r9 = ret_len;
        } else {
            EXPECT_TRUE(memory.write_u32(kStack + 4, info_class).is_ok());
            EXPECT_TRUE(memory.write_u32(kStack + 8, static_cast<u32>(buf)).is_ok());
            EXPECT_TRUE(memory.write_u32(kStack + 12, len).is_ok());
            EXPECT_TRUE(memory.write_u32(kStack + 16, static_cast<u32>(ret_len)).is_ok());
        }
        ntdll::impl_NtQuerySystemInformation(marshaler, mgr);
        return static_cast<u32>(cpu.gpr.rax);
    }
    void fill(GuestAddr at, u32 len) {
        for (u32 i = 0; i < len; ++i)
            EXPECT_TRUE(memory.write_u8(at + i, 0x5A).is_ok());
    }
};

void check_system_module_information(NtdllExtManager& mgr, bool x64) {
    SystemModuleRig rig(mgr, x64);
    const u32 header = x64 ? 8 : 4;
    const u32 entry = x64 ? 0x128 : 0x11C;
    const u32 ptr = x64 ? 8 : 4;
    ntdll::set_caller_integrity_source([] { return 0x2000u; });

    // null_len0: LENGTH_MISMATCH, ReturnLength = the whole list.
    EXPECT_EQ(rig.call(0, 0, SystemModuleRig::kRetLen), 0xC0000004u);
    const u32 total = rig.memory.read_u32(SystemModuleRig::kRetLen).value();
    ASSERT_GT(total, header);
    ASSERT_EQ((total - header) % entry, 0u);
    const u32 count = (total - header) / entry;

    // len8: still LENGTH_MISMATCH, NumberOfModules written.
    rig.fill(SystemModuleRig::kBuf, 8);
    EXPECT_EQ(rig.call(SystemModuleRig::kBuf, 8, SystemModuleRig::kRetLen),
              0xC0000004u);
    EXPECT_EQ(rig.memory.read_u32(SystemModuleRig::kBuf).value(), count);
    EXPECT_EQ(rig.memory.read_u32(SystemModuleRig::kRetLen).value(), total);

    // unaligned: x64 DATATYPE_MISALIGNMENT, ReturnLength untouched;
    // WoW64 succeeds.
    EXPECT_EQ(rig.call(SystemModuleRig::kBuf + 1, total, SystemModuleRig::kRetLen),
              x64 ? 0x80000002u : 0u);
    if (x64) {
        EXPECT_EQ(rig.memory.read_u32(SystemModuleRig::kRetLen).value(), 0xDEADBEEFu);
    }

    // full, with a NULL ReturnLength.
    rig.fill(SystemModuleRig::kBuf, total + 0x100);
    EXPECT_EQ(rig.call(SystemModuleRig::kBuf, total + 0x100, 0), 0u);
    EXPECT_EQ(rig.memory.read_u32(SystemModuleRig::kBuf).value(), count);
    const GuestAddr e0 = SystemModuleRig::kBuf + header;
    // mod 0: \SystemRoot\system32\ntoskrnl.exe, size 0x1450000, flags
    // 0x8804080, load 0, init 0, count 115, off 21, ImageBase 0.
    const GuestAddr image_base = e0 + 2 * ptr;
    EXPECT_EQ(x64 ? rig.memory.read_u64(image_base).value()
                  : rig.memory.read_u32(image_base).value(), 0u);
    EXPECT_EQ(rig.memory.read_u32(image_base + ptr).value(), 0x1450000u);
    EXPECT_EQ(rig.memory.read_u32(image_base + ptr + 4).value(), 0x8804080u);
    EXPECT_EQ(rig.memory.read_u16(image_base + ptr + 8).value(), 0u);
    EXPECT_EQ(rig.memory.read_u16(image_base + ptr + 12).value(), 115u);
    EXPECT_EQ(rig.memory.read_u16(image_base + ptr + 14).value(), 21u);
    const GuestAddr name = image_base + ptr + 16;
    const char kNtoskrnl[] = "\\SystemRoot\\system32\\ntoskrnl.exe";
    for (u32 i = 0; i < sizeof(kNtoskrnl); ++i) {
        EXPECT_EQ(rig.memory.read_u8(name + i).value(),
                  static_cast<u8>(kNtoskrnl[i])) << i;
    }
    // x64 leaves Section / MappedBase and the name tail as they were; WoW64
    // zeroes them.
    const u8 untouched = x64 ? 0x5A : 0x00;
    EXPECT_EQ(rig.memory.read_u8(e0).value(), untouched);
    EXPECT_EQ(rig.memory.read_u8(e0 + ptr).value(), untouched);
    EXPECT_EQ(rig.memory.read_u8(name + sizeof(kNtoskrnl)).value(), untouched);
    // mod 1: hal.dll, load order 1, count 40.
    const GuestAddr hal = e0 + entry + 2 * ptr;
    EXPECT_EQ(rig.memory.read_u16(hal + ptr + 8).value(), 1u);
    EXPECT_EQ(rig.memory.read_u16(hal + ptr + 12).value(), 40u);

    // low: ACCESS_DENIED, nothing written.
    ntdll::set_caller_integrity_source([] { return 0x1000u; });
    rig.fill(SystemModuleRig::kBuf, 8);
    EXPECT_EQ(rig.call(SystemModuleRig::kBuf, total, SystemModuleRig::kRetLen),
              0xC0000022u);
    EXPECT_EQ(rig.memory.read_u32(SystemModuleRig::kBuf).value(), 0x5A5A5A5Au);
    EXPECT_EQ(rig.memory.read_u32(SystemModuleRig::kRetLen).value(), 0xDEADBEEFu);
    ntdll::set_caller_integrity_source(nullptr);
}
} // namespace

TEST_F(NtdllExtTest, SystemModuleInformationMatchesWindowsX64) {
    check_system_module_information(mgr, true);
}

TEST_F(NtdllExtTest, SystemModuleInformationMatchesWindowsX86) {
    check_system_module_information(mgr, false);
}

namespace {
// system_basic_information_probe{,.x86}.expected: which bytes of
// SYSTEM_BASIC_INFORMATION Windows writes. It fills the buffer with 0xAA
// first; the bytes still 0xAA afterwards are padding Windows never touches.
void check_basic_information_padding(NtdllExtManager& mgr, bool x64) {
    std::ifstream in(std::filesystem::path(VITREO_ORACLE_PROBE_DIR) /
                     (x64 ? "system_basic_information_probe.expected"
                          : "system_basic_information_probe.x86.expected"));
    std::string line, bytes;
    const std::string size_line = x64 ? "len=0x40 status=00000000" : "len=0x2c status=00000000";
    while (std::getline(in, line)) {
        if (line.rfind(size_line, 0) == 0 && std::getline(in, bytes)) break;
    }
    bytes = bytes.substr(0, bytes.find('|'));
    std::vector<bool> untouched;
    std::string hex;
    for (char c : bytes) if (c != ' ') hex.push_back(c);
    for (usize i = 0; i + 1 < hex.size(); i += 2) untouched.push_back(hex.substr(i, 2) == "aa");
    const u32 size = x64 ? 64u : 44u;
    ASSERT_EQ(untouched.size(), size);

    vitreo::winapi::ntdll::set_system_basic_facts_source([](bool) {
        vitreo::winapi::ntdll::NtSystemBasicFacts f{};
        f.page_size = 4096;
        f.allocation_granularity = 0x10000;
        f.physical_pages = 0x600000;
        f.minimum_user_address = 0x10000;
        f.maximum_user_address = 0x7FFFFFFEFFFFull;
        f.active_processor_mask = 0xFFFF;
        f.number_of_processors = 16;
        return f;
    });
    SystemModuleRig rig(mgr, x64);
    for (u32 i = 0; i < 0x80; ++i) {
        ASSERT_TRUE(rig.memory.write_u8(SystemModuleRig::kBuf + i, 0xAA).is_ok());
    }
    ASSERT_EQ(rig.call(SystemModuleRig::kBuf, size, SystemModuleRig::kRetLen, 0), 0u);
    for (u32 i = 0; i < size; ++i) {
        const u8 b = rig.memory.read_u8(SystemModuleRig::kBuf + i).value_or(0);
        if (untouched[i]) EXPECT_EQ(b, 0xAA) << "offset " << i;
    }
    EXPECT_EQ(rig.memory.read_u8(SystemModuleRig::kBuf + size).value_or(0), 0xAA);
    vitreo::winapi::ntdll::set_system_basic_facts_source(nullptr);
}
} // namespace

TEST_F(NtdllExtTest, SystemBasicInformationLeavesPaddingX64) { check_basic_information_padding(mgr, true); }
TEST_F(NtdllExtTest, SystemBasicInformationLeavesPaddingX86) { check_basic_information_padding(mgr, false); }

// NtQuerySystemInformation(SystemSecureBootInformation = 0x91)
// (tests/oracle_data/perflib_v2_consumer_probe64.expected "NtQSI(0x91",
// x64 = x86): the same buffer rules as SystemKernelDebuggerInformation.
namespace {
void check_secure_boot_information(NtdllExtManager& mgr, bool x64) {
    SystemModuleRig rig(mgr, x64);
    const GuestAddr buf = SystemModuleRig::kBuf;
    for (const u32 len : {0u, 1u}) {
        rig.fill(buf, 4);
        EXPECT_EQ(rig.call(buf, len, SystemModuleRig::kRetLen, 0x91), 0xC0000004u);
        EXPECT_EQ(rig.memory.read_u32(SystemModuleRig::kRetLen).value(), 2u);
        EXPECT_EQ(rig.memory.read_u8(buf).value(), 0x5Au);
    }
    for (const u32 len : {2u, 3u, 4u}) {
        rig.fill(buf, 4);
        EXPECT_EQ(rig.call(buf, len, SystemModuleRig::kRetLen, 0x91), 0u);
        EXPECT_EQ(rig.memory.read_u32(SystemModuleRig::kRetLen).value(), 2u);
        EXPECT_LE(rig.memory.read_u8(buf).value(), 1u);
        EXPECT_LE(rig.memory.read_u8(buf + 1).value(), 1u);
        EXPECT_EQ(rig.memory.read_u8(buf + 2).value(), 0x5Au);
    }
    EXPECT_EQ(rig.call(0, 2, SystemModuleRig::kRetLen, 0x91), 0xC0000005u);
    EXPECT_EQ(rig.memory.read_u32(SystemModuleRig::kRetLen).value(), 0xDEADBEEFu);
    EXPECT_EQ(rig.call(buf, 2, 0, 0x91), 0u);
}
}  // namespace

TEST_F(NtdllExtTest, SecureBootInformationMatchesWindowsX64) {
    check_secure_boot_information(mgr, true);
}

TEST_F(NtdllExtTest, SecureBootInformationMatchesWindowsX86) {
    check_secure_boot_information(mgr, false);
}
