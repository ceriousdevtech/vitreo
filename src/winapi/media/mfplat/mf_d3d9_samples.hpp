// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_d3d9_samples.hpp
/// @brief evr.dll's video samples over Direct3D 9 surfaces: the media buffer that holds the surface
/// (MFCreateVideoSampleFromSurface itself is evr/evr_d3d9_samples.hpp). The D3D9 sample allocator
/// (MFCreateVideoSampleAllocator) is MfVideoSampleAllocator in its evr mode
/// (mf_video_sample_allocator.hpp). Staged for M7 (create_evr_exports).
///
/// Contract sources: Learn MFCreateVideoSampleFromSurface ("If pUnkSurface
/// is not NULL, the sample contains a single media buffer, which holds a
/// pointer to the Direct3D surface"; the surface is reached with
/// MFGetService(MR_BUFFER_SERVICE)), IMFDesiredSample, IMFTrackedSample;
/// evr.h; and the rows of mf_m6_session_probe{64,32}.expected "== DXVA2
/// manager" (winoracle-gpu):
///  - MFCreateVideoSampleFromSurface(x, NULL) E_INVALIDARG; (NULL, &s) S_OK
///    with no buffer; the sample answers IMFAttributes, IMFSample,
///    IMFTrackedSample and IMFDesiredSample;
///  - any IUnknown is accepted (a memory buffer too: S_OK): the buffer holds
///    it as given (one reference) and MR_BUFFER_SERVICE answers its
///    QueryInterface ("same surface");
///  - the surface buffer: GetCurrentLength 0, GetMaxLength E_NOTIMPL (out
///    untouched), Lock E_NOTIMPL, no IMF2DBuffer; other services
///    MF_E_UNSUPPORTED_SERVICE (Learn IMFGetService::GetService).

#pragma once

#include <vitreo/common.hpp>
#include "winapi/media/mfplat/mf_buffers.hpp"

namespace vitreo::winapi::inline mfplat {

class MfPlatManager;

class MfD3D9SurfaceBuffer final : public MfBufferObject {
public:
    static constexpr MfKind kKind = MfKind::D3D9SurfaceBuffer;
    /// Takes over one reference on @p surface.
    MfD3D9SurfaceBuffer(MfRuntime& rt, GuestAddr surface) : MfBufferObject(rt), m_surface(surface) {}

    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind || MfBufferObject::is_kind(k); }
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override;
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) override;
    void on_final_release(Marshaler& m) override;
    [[nodiscard]] u32 lock(Marshaler& m, GuestAddr& data) override;

    /// The object the buffer holds (no reference).
    [[nodiscard]] GuestAddr surface() const { return m_surface; }

private:
    GuestAddr m_surface;
};

/// A new surface buffer over @p surface (the buffer AddRefs it); its
/// IMFMediaBuffer cell (one reference) in @p cell.
[[nodiscard]] u32 mf_create_d3d9_surface_buffer_host(MfRuntime& rt, Marshaler& m, GuestAddr surface, GuestAddr& cell);

}  // namespace vitreo::winapi::mfplat
