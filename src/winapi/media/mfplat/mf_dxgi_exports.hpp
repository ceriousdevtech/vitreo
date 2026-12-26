// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_dxgi_exports.hpp
/// @brief The real handlers of mfplat.dll's exports
/// (MFCreateDXGIDeviceManager, MFLockDXGIDeviceManager,
/// MFUnlockDXGIDeviceManager, MFGetDXGIDeviceManageMode,
/// MFCreateDXGISurfaceBuffer, MFMapDX9FormatToDXGIFormat,
/// MFMapDXGIFormatToDX9Format, MFCreateVideoSampleAllocatorEx). Staged for
/// M7: create_mfplat_thunks keeps today's refusals; ctest reaches the M4
/// components through this table.
///
/// Contract sources: the SDK 10.0.26100 mfapi.h prototypes; every entry's x86
/// byte count is checked against mf_export_table.inc (the import library).

#pragma once

#include "winapi/core/thunk_registry.hpp"

namespace vitreo::winapi::inline mfplat {

class MfPlatManager;

[[nodiscard]] DllExports create_mfplat_dxgi_exports(MfPlatManager& mgr);

} // namespace vitreo::winapi::mfplat
