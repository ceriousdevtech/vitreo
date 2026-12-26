// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_session_exports.hpp
/// @brief The staged export tables: every mf.dll / evr.dll / mfplat.dll
/// export the plan's disposition table marks "implemented", over the M6
/// components, with the x86 stdcall bytes of the SDK import libraries
/// (mf_export_table.inc, checked by MfM6Exports). No live create_*_thunks
/// registers them while the gate is off (MfM6GateSource checks there is no
/// production caller).
///
/// Not here (they need the D3D9 bridge): evr MFCreateVideoMixer,
/// MFCreateVideoPresenter, MFCreateVideoMixerAndPresenter,
/// MFCreateVideoSampleAllocator, MFCreateVideoSampleFromSurface and dxva2
/// DXVA2CreateDirect3DDeviceManager9 join these tables with their objects.

#pragma once

#include <vitreo/common.hpp>
#include "winapi/core/thunk_registry.hpp"
#include "winapi/fwd.hpp"

namespace vitreo::winapi::inline mf {

/// mf.dll: the session, topology, loader, clock, renderers, grabber,
/// MFShutdownObject, MFGetService, the small exports.
[[nodiscard]] DllExports create_mf_session_exports(MfPlatManager& mgr);
/// mfplat.dll: MFCreateSystemTimeSource.
[[nodiscard]] DllExports create_mfplat_session_exports(MfPlatManager& mgr);
/// evr.dll: MFIsFormatYUV, MFGetPlaneSize.
[[nodiscard]] DllExports create_evr_exports(MfPlatManager& mgr);
/// dxva2.dll: DXVA2CreateDirect3DDeviceManager9.
[[nodiscard]] DllExports create_dxva2_exports(MfPlatManager& mgr);

} // namespace vitreo::winapi::mf
