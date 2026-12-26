// SPDX-License-Identifier: LGPL-2.1-only
#pragma once
/// @file com_system_monikers.hpp
/// @brief MkParseDisplayName and its file / class / new / composite monikers
///        (com_system_monikers.cpp).

#include "winapi/core/thunk_registry.hpp"

namespace vitreo::winapi::inline ole32 {

class ComCoreManager;

/// MkParseDisplayName and the Vitreo_SysMoniker_* / Vitreo_SysMonikerEnum_*
/// vtable methods of the monikers it returns.
void append_system_moniker_thunks(DllExports& exports, ComCoreManager& mgr);

} // namespace vitreo::winapi::ole32
