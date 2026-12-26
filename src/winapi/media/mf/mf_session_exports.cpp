// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mf/mf_session_exports.hpp"

#include "winapi/media/evr/dxva2_device_manager.hpp"
#include "winapi/media/evr/evr_d3d9_samples.hpp"
#include "winapi/media/evr/evr_media_sink.hpp"
#include "winapi/media/mf/mf_aggregate_source.hpp"
#include "winapi/media/mf/mf_audio_renderer.hpp"
#include "winapi/media/mf/mf_clock.hpp"
#include "winapi/media/mf/mf_format_yuv.hpp"
#include "winapi/media/mf/mf_property_stores.hpp"
#include "winapi/media/mf/mf_protected_environment.hpp"
#include "winapi/media/mf/mf_quality_manager.hpp"
#include "winapi/media/mf/mf_sample_copier.hpp"
#include "winapi/media/mf/mf_sample_grabber.hpp"
#include "winapi/media/mf/mf_session.hpp"
#include "winapi/media/mf/mf_simple_type_handler.hpp"
#include "winapi/media/mf/mf_topo_loader.hpp"
#include "winapi/media/mf/mf_topology.hpp"
#include "winapi/media/mfplat/mf_attributes.hpp"
#include "winapi/media/mfplat/mf_core_exports.hpp"
#include "winapi/media/mfplat/mf_export_args.hpp"
#include "winapi/media/mfplat/mf_image_layout.hpp"

namespace vitreo::winapi::inline mf {

using mfx::Args;
using mfx::Builder;

DllExports create_mf_session_exports(MfPlatManager& mgr) {
    DllExports exports;
    Builder b{exports};
    MfPlatManager* g = &mgr;
    // HRESULT MFCreateMediaSession(IMFAttributes* pConfiguration, IMFMediaSession** ppMediaSession)
    b.hr("MFCreateMediaSession", "pp", [g](Marshaler& m, const Args& a) { return mf_create_media_session(*g, m, a.p(0), a.p(1)); });
    // HRESULT MFCreatePMPMediaSession(DWORD dwCreationFlags, IMFAttributes* pConfiguration,
    //     IMFMediaSession** ppMediaSession, IMFActivate** ppEnablerActivate)
    b.hr("MFCreatePMPMediaSession", "dppp", [g](Marshaler& m, const Args& a) {
        return mf_create_pmp_media_session(*g, m, a.d(0), a.p(1), a.p(2), a.p(3));
    });
    // HRESULT MFCreateTopology(IMFTopology** ppTopo)
    b.hr("MFCreateTopology", "p", [g](Marshaler& m, const Args& a) { return mf_create_topology(*g, m, a.p(0)); });
    // HRESULT MFCreateTopologyNode(MF_TOPOLOGY_TYPE NodeType, IMFTopologyNode** ppNode)
    b.hr("MFCreateTopologyNode", "dp", [g](Marshaler& m, const Args& a) { return mf_create_topology_node(*g, m, a.d(0), a.p(1)); });
    // HRESULT MFCreateTopoLoader(IMFTopoLoader** ppObj)
    b.hr("MFCreateTopoLoader", "p", [g](Marshaler& m, const Args& a) { return mf_create_topo_loader(*g, m, a.p(0)); });
    // HRESULT MFGetTopoNodeCurrentType(IMFTopologyNode* pNode, DWORD dwStreamIndex, BOOL fOutput, IMFMediaType** ppType)
    b.hr("MFGetTopoNodeCurrentType", "pddp", [g](Marshaler& m, const Args& a) {
        return mf_get_topo_node_current_type(*g, m, a.p(0), a.d(1), a.d(2), a.p(3));
    });
    // HRESULT MFCreatePresentationClock(IMFPresentationClock** ppPresentationClock)
    b.hr("MFCreatePresentationClock", "p", [g](Marshaler& m, const Args& a) { return mf_create_presentation_clock(*g, m, a.p(0)); });
    // HRESULT MFCreateAudioRenderer(IMFAttributes* pAudioAttributes, IMFMediaSink** ppSink)
    b.hr("MFCreateAudioRenderer", "pp", [g](Marshaler& m, const Args& a) { return mf_create_audio_renderer(*g, m, a.p(0), a.p(1)); });
    // HRESULT MFCreateAudioRendererActivate(IMFActivate** ppActivate)
    b.hr("MFCreateAudioRendererActivate", "p",
         [g](Marshaler& m, const Args& a) { return mf_create_audio_renderer_activate(*g, m, a.p(0)); });
    // HRESULT MFCreateVideoRenderer(REFIID riidRenderer, void** ppVideoRenderer)
    b.hr("MFCreateVideoRenderer", "pp", [g](Marshaler& m, const Args& a) { return mf_create_video_renderer(*g, m, a.p(0), a.p(1)); });
    // HRESULT MFCreateVideoRendererActivate(HWND hwndVideo, IMFActivate** ppActivate)
    b.hr("MFCreateVideoRendererActivate", "pp",
         [g](Marshaler& m, const Args& a) { return mf_create_video_renderer_activate(*g, m, a.p(0), a.p(1)); });
    // HRESULT MFCreateSampleGrabberSinkActivate(IMFMediaType* pIMFMediaType,
    //     IMFSampleGrabberSinkCallback* pIMFSampleGrabberSinkCallback, IMFActivate** ppIActivate)
    b.hr("MFCreateSampleGrabberSinkActivate", "ppp", [g](Marshaler& m, const Args& a) {
        return mf_create_sample_grabber_sink_activate(*g, m, a.p(0), a.p(1), a.p(2));
    });
    // HRESULT MFShutdownObject(IUnknown* pUnk)
    b.hr("MFShutdownObject", "p", [g](Marshaler& m, const Args& a) { return mf_shutdown_object(*g, m, a.p(0)); });
    // HRESULT MFGetService(IUnknown* punkObject, REFGUID guidService, REFIID riid, LPVOID* ppvObject)
    b.hr("MFGetService", "pppp", [g](Marshaler& m, const Args&) { return g->get_service(m); });
    // HRESULT MFCreateSimpleTypeHandler(IMFMediaTypeHandler** ppHandler)
    b.hr("MFCreateSimpleTypeHandler", "p", [g](Marshaler& m, const Args& a) { return mf_create_simple_type_handler(*g, m, a.p(0)); });
    // HRESULT MFCreateStandardQualityManager(IMFQualityManager** ppQualityManager)
    b.hr("MFCreateStandardQualityManager", "p",
         [g](Marshaler& m, const Args& a) { return mf_create_standard_quality_manager(*g, m, a.p(0)); });
    // HRESULT MFCreateSampleCopierMFT(IMFTransform** ppCopierMFT)
    b.hr("MFCreateSampleCopierMFT", "p", [g](Marshaler& m, const Args& a) { return mf_create_sample_copier(*g, m, a.p(0)); });
    // HRESULT MFCreateAggregateSource(IMFCollection* pSourceCollection, IMFMediaSource** ppAggSource)
    b.hr("MFCreateAggregateSource", "pp", [g](Marshaler& m, const Args& a) { return mf_create_aggregate_source(*g, m, a.p(0), a.p(1)); });
    // HRESULT MFCreateSequencerSource(IUnknown* pReserved, IMFSequencerSource** ppSequencerSource)
    b.hr("MFCreateSequencerSource", "pp", [g](Marshaler& m, const Args& a) { return mf_create_sequencer_source(*g, m, a.p(0), a.p(1)); });
    // HRESULT MFCreateSequencerSegmentOffset(MFSequencerElementId dwId, MFTIME hnsOffset, PROPVARIANT* pvarSegmentOffset)
    b.hr("MFCreateSequencerSegmentOffset", "dqp", [g](Marshaler& m, const Args& a) {
        return mf_create_sequencer_segment_offset(*g, m, a.d(0), static_cast<i64>(a.q(1)), a.p(2));
    });
    // HRESULT CreateNamedPropertyStore(INamedPropertyStore** ppStore)
    b.hr("CreateNamedPropertyStore", "p", [g](Marshaler& m, const Args& a) { return mf_create_named_property_store(*g, m, a.p(0)); });
    // HRESULT MFRequireProtectedEnvironment(IMFPresentationDescriptor* pPresentationDescriptor)
    b.hr("MFRequireProtectedEnvironment", "p",
         [g](Marshaler& m, const Args& a) { return mf_require_protected_environment(*g, m, a.p(0)); });
    return exports;
}

DllExports create_mfplat_session_exports(MfPlatManager& mgr) {
    DllExports exports;
    Builder b{exports};
    MfPlatManager* g = &mgr;
    // HRESULT MFCreateSystemTimeSource(IMFPresentationTimeSource** ppSystemTimeSource)
    b.hr("MFCreateSystemTimeSource", "p", [g](Marshaler& m, const Args& a) { return mf_create_system_time_source(*g, m, a.p(0)); });
    return exports;
}

DllExports create_evr_exports(MfPlatManager& mgr) {
    DllExports exports;
    Builder b{exports};
    MfPlatManager* g = &mgr;
    // HRESULT MFCreateVideoMixer(IUnknown* pOwner, REFIID riidDevice, REFIID riid, void** ppv)
    b.hr("MFCreateVideoMixer", "pppp",
         [g](Marshaler& m, const Args& a) { return mf_create_video_mixer(*g, m, a.p(0), a.p(1), a.p(2), a.p(3)); });
    // HRESULT MFCreateVideoPresenter(IUnknown* pOwner, REFIID riidDevice, REFIID riid, void** ppVideoPresenter)
    b.hr("MFCreateVideoPresenter", "pppp",
         [g](Marshaler& m, const Args& a) { return mf_create_video_presenter(*g, m, a.p(0), a.p(1), a.p(2), a.p(3)); });
    // HRESULT MFCreateVideoMixerAndPresenter(IUnknown* pMixerOwner, IUnknown* pPresenterOwner,
    //     REFIID riidMixer, void** ppvVideoMixer, REFIID riidPresenter, void** ppvVideoPresenter)
    b.hr("MFCreateVideoMixerAndPresenter", "pppppp", [g](Marshaler& m, const Args& a) {
        return mf_create_video_mixer_and_presenter(*g, m, a.p(0), a.p(1), a.p(2), a.p(3), a.p(4), a.p(5));
    });
    // HRESULT MFCreateVideoSampleAllocator(REFIID riid, void** ppSampleAllocator)
    b.hr("MFCreateVideoSampleAllocator", "pp",
         [g](Marshaler& m, const Args& a) { return mf_create_evr_video_sample_allocator(*g, m, a.p(0), a.p(1)); });
    // HRESULT MFCreateVideoSampleFromSurface(IUnknown* pUnkSurface, IMFSample** ppSample)
    b.hr("MFCreateVideoSampleFromSurface", "pp",
         [g](Marshaler& m, const Args& a) { return mf_create_video_sample_from_surface(*g, m, a.p(0), a.p(1)); });
    // BOOL MFIsFormatYUV(DWORD Format)
    b.hr("MFIsFormatYUV", "d", [](Marshaler&, const Args& a) { return mf_is_format_yuv(a.d(0)); });
    // HRESULT MFGetPlaneSize(DWORD format, DWORD dwWidth, DWORD dwHeight, DWORD* pdwPlaneSize)
    b.hr("MFGetPlaneSize", "dddp", mf_get_plane_size_export);
    return exports;
}

DllExports create_dxva2_exports(MfPlatManager& mgr) {
    DllExports exports;
    Builder b{exports};
    MfPlatManager* g = &mgr;
    // HRESULT DXVA2CreateDirect3DDeviceManager9(UINT* pResetToken, IDirect3DDeviceManager9** ppDeviceManager)
    b.hr("DXVA2CreateDirect3DDeviceManager9", "pp",
         [g](Marshaler& m, const Args& a) { return mf_dxva2_create_device_manager9(*g, m, a.p(0), a.p(1)); });
    return exports;
}

} // namespace vitreo::winapi::mf
