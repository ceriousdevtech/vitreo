#pragma once

/// @file kuser_shared_data.hpp
/// @brief User-mapped KUSER_SHARED_DATA at 0x7FFE0000.

#include <vitreo/common.hpp>

namespace vitreo {
class GuestMemory;
}

namespace vitreo::winapi::inline kernel32 {

/// System facts the page publishes and an API also reports; each API returns
/// the same constant, so a guest reading either sees one answer
/// (tools/oracle_probe/kuser_fields_probe).
/// GetSystemDEPPolicy: DEPPolicyOptIn, the Windows client default (Learn).
inline constexpr u32 kSystemDepPolicy = 2;
/// WTSGetActiveConsoleSessionId and KUSER_SHARED_DATA.ActiveConsoleId.
inline constexpr u32 kActiveConsoleSessionId = 1;
/// GetNativeSystemInfo: PROCESSOR_ARCHITECTURE_AMD64.
inline constexpr u16 kNativeProcessorArchitecture = 9;
/// IsWow64Process2's native machine: IMAGE_FILE_MACHINE_AMD64.
inline constexpr u16 kNativeImageFileMachine = 0x8664;

/// RtlQueryElevationFlags: ELEVATION_ENABLED only.
inline constexpr u32 kElevationFlagsEnabled = 0x1;
/// The clock interrupt period, in 100 ns units: KUSER_SHARED_DATA advances
/// TickCount/InterruptTime by one 15.625 ms tick (kuser_clock_probe), and
/// GetSystemTimeAdjustment reports it as lpTimeIncrement (m1e_kernel32_probe:
/// 0x2625a, equal to NtQueryTimerResolution's MaximumTime).
inline constexpr u32 kClockTickInterval100ns = 156250;

/// The active time-zone bias GetTimeZoneInformation reports (Bias plus the
/// standard or daylight bias, in minutes) and its TIME_ZONE_ID_* result.
struct ActiveTimeZone {
    i32 bias_minutes;
    u32 id;
};
[[nodiscard]] ActiveTimeZone active_time_zone();

/// Map the 4 KiB SharedUserData page and write the static fields plus the
/// first clock snapshot. Safe to call once per process GuestMemory.
/// @p long_mode selects the virtual CPUID ProcessorFeatures[] is derived from.
[[nodiscard]] bool install_kuser_shared_data(GuestMemory& memory,
                                             bool long_mode = true);

/// Refresh TickCount / InterruptTime / SystemTime. Cheap; call from the
/// guest run-loop pump so lock-free ntdll readers see wall time advance.
void refresh_kuser_shared_data();

}  // namespace vitreo::winapi::kernel32
