#pragma once

/// @file wtsapi32.hpp
/// @brief Remote Desktop Services session-information contracts.

#include <vitreo/common.hpp>
#include "winapi/core/thunk_registry.hpp"
#include "winapi/fwd.hpp"

#include <functional>
#include <string>

namespace vitreo::winapi::inline wtsapi32 {

/// Shows a WTSSendMessage box on the session's desktop and returns the
/// button the user chose, or IDTIMEOUT (32000) once `timeout_seconds`
/// (0: no limit) elapse. Returns 0 with the last error set when the box
/// cannot be shown (an invalid MessageBox style).
using SessionMessagePresenter = std::function<i32(
    const std::string& title, const std::string& text, u32 style, u32 timeout_seconds)>;

/// Build wtsapi32 exports backed by the current Vitreo process session.
/// Without a presenter WTSSendMessage to the session fails loudly.
[[nodiscard]] DllExports create_wtsapi32_thunks(
    GlobalLocalManager& allocations,
    const EnvironmentManager& environment,
    SessionMessagePresenter presenter = {});

} // namespace vitreo::winapi::wtsapi32
