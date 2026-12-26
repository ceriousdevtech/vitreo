/// @file nt_status_to_dos.cpp
/// @brief RtlNtStatusToDosError's NTSTATUS -> Win32 error mapping.

#include "winapi/system/ntdll/error/nt_status_to_dos.hpp"

#include <algorithm>
#include <iterator>

namespace vitreo::winapi::inline ntdll {
namespace {

enum class RunKind : u8 { Value, Low16, Identity };

struct StatusRun {
    u32 first;
    u32 last;
    RunKind kind;
    u32 value;
};

#include "winapi/system/ntdll/error/nt_status_to_dos_table.inc"

constexpr u32 kErrorMrMidNotFound = 317;

} // namespace

u32 rtl_nt_status_to_dos_error(u32 status) noexcept {
    const auto* run = std::lower_bound(
        std::begin(kStatusRuns), std::end(kStatusRuns), status,
        [](const StatusRun& r, u32 s) { return r.last < s; });
    if (run == std::end(kStatusRuns) || run->first > status) {
        return kErrorMrMidNotFound;
    }
    switch (run->kind) {
        case RunKind::Low16: return status & 0xFFFFu;
        case RunKind::Identity: return status;
        case RunKind::Value: break;
    }
    return run->value;
}

} // namespace vitreo::winapi::inline ntdll
