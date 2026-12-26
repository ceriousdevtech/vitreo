// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_transform_exports.hpp
/// @brief The real handlers of mfplat.dll's M2 transform-registration exports
/// (MFTRegister, MFTUnregister, MFTRegisterLocal*, MFTUnregisterLocal*,
/// MFTEnum, MFTEnumEx, MFTEnum2, MFTGetInfo, MFCreateTransformActivate,
/// MFGetPluginControl, MFGetMFTMerit). Staged for M7: create_mfplat_thunks
/// never registers them; ctest reaches them through this table.
///
/// Contract sources: the SDK prototypes of mfapi.h / mftransform.h (argument
/// order, by-value CLSID / GUID widths); every entry's x86 slot count is
/// checked against the generated import-library table mf_export_table.inc.

#pragma once

#include "winapi/core/thunk_registry.hpp"

namespace vitreo::winapi::inline mfplat {

class MfPlatManager;

[[nodiscard]] DllExports create_mfplat_transform_exports(MfPlatManager& mgr);

} // namespace vitreo::winapi::mfplat
