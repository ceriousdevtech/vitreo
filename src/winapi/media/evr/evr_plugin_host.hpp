// SPDX-License-Identifier: LGPL-2.1-only

/// @file evr_plugin_host.hpp
/// @brief The EVR media sink as the host of plug-ins it did not make (plan
/// step 1c b, c): IMFVideoRenderer::InitializeRenderer with a guest
/// IMFVideoPresenter over the EVR's default mixer or a guest IMFTransform
/// mixer under the default presenter, and every later phase driven by COM in
/// the recorded order.
///
/// Contract sources: Learn IMFVideoRenderer::InitializeRenderer (NULL =
/// the default plug-in; the mixer's and the presenter's IMFVideoDeviceID
/// must match, else E_INVALIDARG; MF_E_INVALIDREQUEST once a stream has a
/// media type or the clock is running or paused; MF_E_SHUTDOWN), Learn "How
/// to Write an EVR Presenter" (the messages: MFVP_MESSAGE_FLUSH 0,
/// INVALIDATEMEDIATYPE 1, PROCESSINPUTNOTIFY 2, BEGINSTREAMING 3,
/// ENDSTREAMING 4 (evr.h); the EVR passes samples straight to the mixer and
/// tells the presenter PROCESSINPUTNOTIFY; the presenter is the clock's
/// state sink through the EVR), mftransform.h (ProcessMessage
/// MFT_MESSAGE_COMMAND_FLUSH 0, SET_D3D_MANAGER 2, NOTIFY_BEGIN_STREAMING
/// 0x10000000, NOTIFY_END_STREAMING 0x10000001, NOTIFY_END_OF_STREAM
/// 0x10000002, NOTIFY_START_OF_STREAM 0x10000003), and the rows of
/// mf_m6_session_probe{64,32}.expected == EVR plugins ("plugins presenter
/// ...") and == EVR event sink ("events ..."), what the EVR calls on a probe
/// presenter, in order:
///  - initialize: QI IMFVideoDeviceID + GetDeviceID (not
///    IID_IDirect3DDevice9: E_INVALIDARG, nothing else called); a presenter
///    initialized before: QI IMFTopologyServiceLookupClient +
///    ReleaseServicePointers; MFGetService(RENDER, IDirect3DDeviceManager9)
///    (the manager handed to the mixer and answered for
///    MR_VIDEO_ACCELERATION_SERVICE); QI IMFQualityAdvise, IMFQualityAdvise2,
///    IQualProp; the event pass (MFGetService(RENDER, IMediaEventSink), QI
///    IMediaEventSink, QI IMFTopologyServiceLookupClient +
///    InitServicePointers); QI IMFVideoDeviceID + GetDeviceID again;
///  - SetPresentationClock (a clock or NULL): QI
///    IMFTopologyServiceLookupClient + ReleaseServicePointers, the event pass;
///  - stream 0 type set: INVALIDATEMEDIATYPE; clock Start: BEGINSTREAMING,
///    OnClockStart; a sample: the mixer's answer is ProcessSample's (memory
///    buffer E_NOINTERFACE, 2D buffer E_NOTIMPL, nothing sent to the
///    presenter), a taken one PROCESSINPUTNOTIFY; end of segment: nothing;
///    Pause: OnClockPause; Stop: OnClockStop, FLUSH, ENDSTREAMING; Flush:
///    FLUSH; Shutdown: FLUSH, QI IMFTopologyServiceLookupClient +
///    ReleaseServicePointers.
/// The default mixer gets the standard MFT messages for the same phases
/// (as the recorded probe mixer does: BEGIN_STREAMING at Start,
/// START_OF_STREAM before the first sample, GetInputStatus + ProcessInput
/// per sample, END_OF_STREAM at the end-of-segment marker, COMMAND_FLUSH +
/// END_STREAMING at Stop, COMMAND_FLUSH at Flush).
/// Choices the rows do not fix: the IMFQualityAdvise / IMFQualityAdvise2 /
/// IQualProp and IMediaEventSink answers are released again (the EVR's own
/// quality and events stay its own); Restart and SetRate forward as
/// OnClockRestart / OnClockSetRate (Learn's IMFClockStateSink).
/// A guest MIXER under the default presenter (InitializeRenderer(mixer,
/// NULL), the "plugins mixer ..." rows): the same phases with the default
/// presenter's cell as the presenter, plus what the EVR calls on the mixer
/// itself, in order: initialize = QI IMFVideoDeviceID + GetDeviceID (before
/// the presenter's), GetStreamCount, GetStreamIDs, QI IMFQualityAdvise,
/// QI IMFTopologyServiceLookupClient + InitServicePointers (the lookup open
/// for the mixer), QI IMFAttributes, SET_D3D_MANAGER(the presenter's
/// manager), the presenter's pass, then GetInputStreamInfo(0) and QI
/// IMFAttributes; IsMediaTypeSupported = GetInputStreamInfo +
/// SetInputType(TEST_ONLY) (the mixer's answer); a type set =
/// SetInputType, the presenter's renegotiation, GetInputStreamAttributes;
/// SetPresentationClock = ReleaseServicePointers, QI IMFAttributes,
/// SET_D3D_MANAGER(0), the initialize pass again, then the presenter's;
/// Shutdown = COMMAND_FLUSH, DeleteInputStream per stream twice,
/// ReleaseServicePointers, QI IMFAttributes, SET_D3D_MANAGER(0); the sink's
/// MR_VIDEO_MIXER_SERVICE is MFGetService on the mixer. The default mixer
/// under a guest presenter gets the same mixer calls (unrecorded there; the
/// probe presenter sees none of them).
///
/// Threading: the state is guarded by one mutex; guest calls are made
/// without it.

#pragma once

#include <vitreo/common.hpp>
#include "winapi/core/marshaler.hpp"
#include "winapi/media/evr/evr_event_sink.hpp"
#include "winapi/media/evr/evr_service_lookup.hpp"

#include <memory>
#include <mutex>
#include <vector>
#include "winapi/fwd.hpp"

namespace vitreo::winapi::inline evr {

class EvrPluginHost {
public:
    enum class Clock : u8 { Start = 3, Stop = 4, Pause = 5, Restart = 6, Rate = 7 };

    EvrPluginHost(MfPlatManager& mgr, GuestAddr event_sink_cell, std::shared_ptr<EvrEventSink> events);
    EvrPluginHost(const EvrPluginHost&) = delete;
    EvrPluginHost& operator=(const EvrPluginHost&) = delete;

    /// InitializeRenderer(default mixer @p mixer (its IMFTransform cell),
    /// guest @p presenter); @p clock is the sink's clock (0 = none).
    [[nodiscard]] u32 initialize(Marshaler& m, GuestAddr mixer, GuestAddr presenter, GuestAddr clock);
    [[nodiscard]] bool active() const;
    /// The presenter's IDirect3DDeviceManager9 (borrowed), 0 without one.
    [[nodiscard]] GuestAddr manager() const;

    /// SetPresentationClock(@p clock).
    void set_clock(Marshaler& m, GuestAddr clock);
    /// Stream @p id took @p type: the mixer's input type, then the
    /// presenter renegotiates. Returns the mixer's SetInputType answer.
    [[nodiscard]] u32 stream_typed(Marshaler& m, u32 id, GuestAddr type);
    /// ProcessSample on stream @p id: the mixer's ProcessInput answer.
    [[nodiscard]] u32 sample(Marshaler& m, u32 id, GuestAddr sample, bool gate_on_status = false);
    /// The end-of-segment marker of stream @p id.
    void end_of_segment(Marshaler& m, u32 id);
    /// A clock state change of the sink's clock.
    void clock(Marshaler& m, Clock note, i64 system, i64 offset, float rate);
    /// IMFRateSupport slot @p slot (GetSlowestRate 3, GetFastestRate 4,
    /// IsRateSupported 5) with its two value arguments and its out pointer:
    /// the presenter's IMFRateSupport answers when it has one (true, its
    /// HRESULT in @p hr); false leaves the answer to the EVR.
    [[nodiscard]] bool rate_support(Marshaler& m, u32 slot, u64 a1, u64 a2, GuestAddr out, u32& hr);
    /// IMFStreamSink::Flush.
    void flush(Marshaler& m);
    /// EC_DISPLAY_CHANGED: the presenter renegotiates, then the
    /// trusted-video check runs again.
    void display_changed(Marshaler& m);
    /// The EVR's check of its plug-ins' IEVRTrustedVideoPlugin (end of
    /// InitializeRenderer and after EC_DISPLAY_CHANGED).
    void trusted_check(Marshaler& m);
    /// MFGetService on the presenter (MR_VIDEO_RENDER_SERVICE).
    [[nodiscard]] u32 presenter_service(Marshaler& m, const MfGuid& svc, GuestAddr riid, GuestAddr out);
    /// MFGetService on the mixer (MR_VIDEO_MIXER_SERVICE).
    [[nodiscard]] u32 mixer_service(Marshaler& m, const MfGuid& svc, GuestAddr riid, GuestAddr out);
    /// IMFMediaTypeHandler::IsMediaTypeSupported on stream @p id: the
    /// mixer's SetInputType(TEST_ONLY) answer.
    [[nodiscard]] u32 type_supported(Marshaler& m, u32 id, GuestAddr type);
    /// InitializeRenderer(NULL, NULL) after a hosted presenter (not
    /// recorded): its ReleaseServicePointers, its references dropped.
    void reset(Marshaler& m);
    /// IMFMediaSink::Shutdown with the sink's @p streams: FLUSH,
    /// COMMAND_FLUSH, DeleteInputStream, ReleaseServicePointers, every
    /// reference dropped.
    void shutdown(Marshaler& m, const std::vector<u32>& streams);

private:
    [[nodiscard]] u32 device_id(Marshaler& m, GuestAddr obj, MfGuid& id);
    [[nodiscard]] GuestAddr qi(Marshaler& m, GuestAddr obj, const MfGuid& iid);
    [[nodiscard]] u32 get_service(Marshaler& m, GuestAddr obj, const MfGuid& svc, const MfGuid& iid, GuestAddr& out);
    void release_pointers(Marshaler& m, GuestAddr presenter);
    void mixer_release(Marshaler& m, GuestAddr mixer);
    void mixer_init(Marshaler& m, GuestAddr mixer);
    [[nodiscard]] GuestAddr mixer_ref(Marshaler& m);
    void event_pass(Marshaler& m, GuestAddr presenter);
    void message(Marshaler& m, u32 msg, u64 param = 0);
    void mixer_message(Marshaler& m, u32 msg, u64 param);

    MfPlatManager& m_mgr;
    MfRuntime& m_rt;
    std::shared_ptr<EvrEventSink> m_events;
    GuestAddr m_event_cell{0};  ///< borrowed (the sink owns it)
    std::shared_ptr<EvrServiceLookup> m_lookup;
    GuestAddr m_lookup_cell{0};  ///< one reference
    mutable std::mutex m_mu;
    GuestAddr m_presenter{0};  ///< IMFVideoPresenter, one reference
    GuestAddr m_mixer{0};      ///< the mixer's IMFTransform, one reference
    GuestAddr m_manager{0};    ///< the presenter's IDirect3DDeviceManager9, one reference
    GuestAddr m_clock{0};      ///< borrowed (the sink holds it)
    bool m_streaming{false};
    float m_rate{1.0f};  ///< the clock's rate (OnClockSetRate)
    bool m_started_stream{false};  ///< NOTIFY_START_OF_STREAM sent since BEGIN_STREAMING
};

}  // namespace vitreo::winapi::evr
