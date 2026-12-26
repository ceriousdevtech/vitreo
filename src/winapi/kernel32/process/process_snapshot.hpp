// SPDX-License-Identifier: LGPL-2.1-only
#pragma once
/// @file process_snapshot.hpp
/// @brief PssCaptureSnapshot / PssQuerySnapshot / PssFreeSnapshot
///        (process_snapshot.cpp).

#include "winapi/core/thunk_registry.hpp"

namespace vitreo::winapi::inline kernel32 {

class Kernel32ExtManager;

/// Append the three Pss* exports (kernel32 and kernelbase both export them).
void add_process_snapshot_exports(DllExports& exports, Kernel32ExtManager& k32);

} // namespace vitreo::winapi::kernel32
