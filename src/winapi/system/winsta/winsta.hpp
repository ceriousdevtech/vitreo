#pragma once

/// @file winsta.hpp
/// @brief winsta.dll: the WinStation* Terminal Services client surface
///        (Process Explorer, qwinsta-style tools) over Vitreo's one
///        interactive console session.

#include <vitreo/common.hpp>
#include "winapi/core/thunk_registry.hpp"
#include "winapi/fwd.hpp"

#include <functional>
#include <optional>
#include <vector>

namespace vitreo::winapi::inline winsta {

/// One live guest process as winsta sees it: its Windows client ID and the
/// creation time GetProcessTimes reports for it (FILETIME, 100 ns units).
struct WinstaProcess {
    u32 pid{0};
    std::optional<u64> start_time;
};

struct WinstaHost {
    /// The capsule's live guest processes (all in the console session).
    std::function<std::vector<WinstaProcess>()> processes;
    /// The SID every capsule process runs as (TokenUser of its token).
    std::function<std::vector<u8>()> user_sid;
};

/// Build the winsta.dll exports. Server names other than this machine get
/// a handle every call with it rejects (measured: WinStationServerPing on a
/// name that resolves to no server is ERROR_INVALID_HANDLE).
[[nodiscard]] DllExports create_winsta_thunks(GlobalLocalManager& allocations,
                                              const EnvironmentManager& environment,
                                              WinstaHost host);

} // namespace vitreo::winapi::winsta
