// SPDX-License-Identifier: LGPL-2.1-only

/// @file evr_d3d9_samples.hpp
/// @brief evr.dll's video sample factories: MFCreateVideoSampleFromSurface
/// (samples over mfplat/mf_d3d9_samples.hpp's surface buffer) and
/// MFCreateVideoSampleAllocator (MfVideoSampleAllocator in its D3D9 mode,
/// mfplat/mf_video_sample_allocator.hpp has its rules). Staged for M7:
/// reached from ctest through create_evr_exports only.
///
/// Contract sources: Learn MFCreateVideoSampleFromSurface,
/// MFCreateVideoSampleAllocator, IMFDesiredSample, IMFTrackedSample; evr.h;
/// rows of mf_m6_session_probe{64,32}.expected "== DXVA2 manager".

#pragma once

#include <vitreo/common.hpp>
#include "winapi/core/marshaler.hpp"
#include "winapi/fwd.hpp"

namespace vitreo::winapi::inline evr {

/// MFCreateVideoSampleFromSurface(IUnknown* pUnkSurface, IMFSample** ppSample):
/// (x, NULL) E_INVALIDARG; a tracked sample answering IMFDesiredSample, with
/// one surface buffer over @p surface when it is not NULL (any IUnknown,
/// recorded "(memory buffer) -> 00000000").
[[nodiscard]] u32 mf_create_video_sample_from_surface(MfPlatManager& mgr, Marshaler& m, GuestAddr surface, GuestAddr out);
/// MFCreateVideoSampleAllocator(REFIID riid, void** ppSampleAllocator).
[[nodiscard]] u32 mf_create_evr_video_sample_allocator(MfPlatManager& mgr, Marshaler& m, GuestAddr riid, GuestAddr out);

}  // namespace vitreo::winapi::evr
