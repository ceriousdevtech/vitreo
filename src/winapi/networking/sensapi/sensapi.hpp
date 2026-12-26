#pragma once

/// @file sensapi.hpp
/// @brief System Event Notification Service API (sensapi.dll).

#include "winapi/core/thunk_registry.hpp"

namespace vitreo::winapi::inline sensapi {

/// IsNetworkAlive, IsDestinationReachableA/W.
DllExports create_sensapi_thunks();

}  // namespace vitreo::winapi::sensapi
