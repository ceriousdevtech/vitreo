// SPDX-License-Identifier: LGPL-2.1-only

/// @file mft_companions.hpp
/// @brief The video decoders' companion interfaces: IMFQualityAdvise /
/// IMFQualityAdvise2, IMFRealTimeClient / IMFRealTimeClientEx and
/// IMFGetService, and what MFT_MESSAGE_SET_D3D_MANAGER does with a manager
/// before D3D mode exists (M4).
///
/// Contract sources: Learn IMFQualityAdvise, IMFQualityAdvise2,
/// IMFRealTimeClient, IMFRealTimeClientEx, IMFGetService,
/// MFT_MESSAGE_SET_D3D_MANAGER; mfidl.h (vtables); mferror.h
/// (MF_E_UNSUPPORTED_SERVICE, MF_E_DROPTIME_NOT_SUPPORTED); recordings
/// mf_m3_decoder_probe "== Companions" and "== D3D manager calls",
/// mf_video_mft_probe "<C> d3d11" (every value below cites them):
///   - H.264 IMFQualityAdvise: every method E_FAIL, NULL out E_INVALIDARG;
///     HEVC IMFQualityAdvise2 (no IMFQualityAdvise): GetDropMode /
///     GetQualityLevel S_OK 0, SetDropMode / SetQualityLevel E_POINTER (the
///     recorded value, for any mode), DropTime MF_E_DROPTIME_NOT_SUPPORTED;
///     NotifyQualityEvent S_OK, *pdwFlags 0 (both).
///   - RegisterThreads(0, ...) / RegisterThreadsEx(*task 0, ...) and a NULL
///     class: E_INVALIDARG; a non-zero task index: S_OK, *task unchanged;
///     UnregisterThreads S_OK; SetWorkQueue S_OK (H.264) / E_NOTIMPL (HEVC);
///     SetWorkQueueEx E_NOTIMPL.
///   - GetService: MF_E_UNSUPPORTED_SERVICE with *ppv NULL for every service;
///     NULL ppv E_POINTER.
/// Deviations from Windows: NotifyQualityEvent
/// with a NULL event and RegisterThreadsEx with a NULL task pointer fault
/// on Windows; Vitreo returns E_POINTER.

#pragma once

#include <vitreo/common.hpp>
#include "winapi/core/marshaler.hpp"
#include "winapi/media/mfplat/mf_services.hpp"
#include "winapi/media/mft/mft_video_profile.hpp"

namespace vitreo::winapi::inline mft {

[[nodiscard]] u32 mft_quality_advise_call(const MftVideoProfile& p, u32 slot, Marshaler& m);
[[nodiscard]] u32 mft_realtime_call(const MftVideoProfile& p, MfIface iface, u32 slot, Marshaler& m);
/// IMFGetService::GetService on a built-in transform, as
/// mf_m6_mft_service_probe{64,32} "== MFT GetService" records it (identical
/// on x86 and x64; ppv NULL is E_POINTER for all of them):
///  - RateControlByQuery (H.264 decoder, colour converter):
///    MF_RATE_CONTROL_SERVICE is QueryInterface on the transform itself
///    ("CC GetService(MF_RATE_CONTROL_SERVICE, IUnknown) -> 00000000 set",
///    identity same; IMFRateSupport on the CC "-> 80004002 NULL"); every
///    other service MF_E_UNSUPPORTED_SERVICE with *ppv NULL.
///  - NoServices (video processor): MF_E_UNSUPPORTED_SERVICE for every
///    service, *ppv untouched ("VP GetService(...) -> c00d36ba untouched").
enum class MftServices { RateControlByQuery, NoServices };
[[nodiscard]] u32 mft_get_service_call(MftServices kind, MfObjectTable& table, u32 slot, Marshaler& m);

/// MFT_MESSAGE_SET_D3D_MANAGER(@p manager != 0) before D3D mode: the
/// recorded probing of the manager (H.264: QI(IMFDXGIDeviceManager) then
/// OpenDeviceHandle, twice, then QI(IDirect3DDeviceManager9) and
/// OpenDeviceHandle; HEVC: four QI(IMFDXGIDeviceManager) rounds with 1, 4,
/// 1, 4 OpenDeviceHandle calls, E_FAIL without one). A failing
/// OpenDeviceHandle's HRESULT is returned; a manager that opens a device is
/// closed again and refused as the WARP recording shows ("H264 d3d11
/// SET_D3D_MANAGER(dxgi manager) -> 80004002"), with one UNIMPLEMENTED line,
/// until M4. On H.264 the manager is AddRef'd into @p kept (released by the
/// caller on SET_D3D_MANAGER(0) and at final release).
///
/// (ctest only while the gate is off): with @p attach non-null and a D3D11 owner in the
/// services, a manager whose GetVideoService(ID3D11Device) is one of Vitreo's
/// devices is accepted instead (Learn-only until mf_m4_d3d_video_probe):
/// S_OK, @p attach receives its IMFDXGIDeviceManager interface (one
/// reference) and the open handle, and nothing is kept in @p kept. A device
/// the owner does not know is closed and refused with E_NOINTERFACE as
/// before.
struct MftD3DAttach {
    GuestAddr manager{0};
    u64 handle{0};
};
[[nodiscard]] u32 mft_probe_d3d_manager(const MftVideoProfile& p, MfRuntime& rt, Marshaler& m, GuestAddr manager,
                                        GuestAddr& kept, MftD3DAttach* attach = nullptr);

}  // namespace vitreo::winapi::mft
