// SPDX-License-Identifier: LGPL-2.1-only
#pragma once
/// @file atlthunk.hpp
/// @brief atlthunk.dll, the system DLL ATL's window thunks come from.

#include "winapi/core/export_table.hpp"

namespace vitreo::winapi::inline atlthunk {

/// The four exports (Windows 8+): AtlThunk_AllocateData, AtlThunk_InitData,
/// AtlThunk_DataToCode, AtlThunk_FreeData, all __stdcall.
[[nodiscard]] DllExports create_atlthunk_thunks();

} // namespace vitreo::winapi::atlthunk
