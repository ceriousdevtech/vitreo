#pragma once
/// @file nt_system_basic_info.hpp
/// @brief What NtQuerySystemInformation's SystemBasicInformation (class 0)
///        and SystemProcessorInformation (class 1) report.

#include <functional>

#include <vitreo/common.hpp>

namespace vitreo::winapi::inline ntdll {

/// The facts the two classes publish, as the Win32 APIs report them for a
/// process of the given bitness (tools/oracle_probe/nt_system_basic_info_probe:
/// every field agrees with GetSystemInfo, GetNativeSystemInfo,
/// GlobalMemoryStatusEx and KUSER_SHARED_DATA).
struct NtSystemBasicFacts {
    u32 page_size;
    u32 allocation_granularity;
    u64 minimum_user_address;
    u64 maximum_user_address;
    u64 active_processor_mask;
    u32 number_of_processors;
    u64 physical_pages;        ///< total physical memory / page size
    u16 processor_architecture;  ///< GetSystemInfo's, for this process
    u16 processor_level;
    u16 processor_revision;
};

/// Installed once by the DLL registry; the argument is the caller's bitness.
void set_system_basic_facts_source(std::function<NtSystemBasicFacts(bool is_64bit)> source);
[[nodiscard]] const std::function<NtSystemBasicFacts(bool)>& system_basic_facts_source();

/// The calling thread's effective token integrity RID (SECURITY_MANDATORY_*:
/// 0x1000 Low, 0x2000 Medium, 0x3000 High). Installed by the DLL registry;
/// unset means Medium, the integrity of a process started from Explorer.
void set_caller_integrity_source(std::function<u32()> source);
[[nodiscard]] u32 caller_integrity_rid();

}  // namespace vitreo::winapi::ntdll
