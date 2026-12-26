// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_core_exports.hpp
/// @brief The real handlers of mfplat.dll's M1 platform-core exports (work
/// queues, async results, events, collections, samples, buffers, image and
/// attribute-blob helpers, media-type helpers, descriptors, byte streams):
/// each reads its arguments per ABI (x64 registers + stack, x86 stdcall
/// slots, 64-bit and GUID by-value arguments split over slots) and calls the
/// component. Staged for M7: create_mfplat_thunks never registers them; ctest
/// reaches them through this table.
///
/// Contract sources: the SDK prototypes of mfapi.h / mfidl.h (argument
/// order, by-value widths); every entry's x86 slot count is checked against
/// the generated import-library table mf_export_table.inc.

#pragma once

#include "winapi/core/thunk_registry.hpp"

namespace vitreo::winapi::inline mfplat {

class MfPlatManager;
namespace mfx {
class Args;
}

/// One staged handler per M1 export, with stdcall_bytes = 4 x the slots the
/// handler reads on x86.
[[nodiscard]] DllExports create_mfplat_core_exports(MfPlatManager& mgr);

/// HRESULT MFGetPlaneSize(DWORD format, DWORD dwWidth, DWORD dwHeight,
/// DWORD* pdwPlaneSize), signature "dddp": the one handler behind both
/// mfplat.dll's and evr.dll's export of the name.
[[nodiscard]] u32 mf_get_plane_size_export(Marshaler& m, const mfx::Args& a);

} // namespace vitreo::winapi::mfplat
