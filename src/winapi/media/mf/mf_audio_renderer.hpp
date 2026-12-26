// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_audio_renderer.hpp
/// @brief mf.dll's Streaming Audio Renderer (MFCreateAudioRenderer,
/// MFCreateAudioRendererActivate) over one audio::IAudioPushVoice.
///
/// Contract sources: Learn "Streaming Audio Renderer", "Audio Renderer
/// Attributes" (MF_AUDIO_RENDERER_ATTRIBUTE_ENDPOINT_ID / _ENDPOINT_ROLE /
/// _FLAGS / _SESSION_ID / _STREAM_CATEGORY), MFCreateAudioRenderer(Activate),
/// IMFSimpleAudioVolume, IMFAudioStreamVolume, IMFAudioPolicy,
/// IMFPresentationTimeSource, IMFMediaSinkPreroll, IMFRateSupport; mfidl.h
/// (vtables); and the recordings mf_m6_session_probe{64,32}.expected
/// == SAR (winoracle-gpu, an 8-channel 48 kHz endpoint; nothing played) and
/// == SAR no endpoint (winoracle):
///  - Creation: any role 0..2, every FLAGS value, SESSION_ID, the endpoint's
///    own id, ENDPOINT_ID of another type: S_OK. Another or empty id, role
///    > 2, no endpoint: MF_E_NO_AUDIO_PLAYBACK_DEVICE. Role and id together,
///    STREAM_CATEGORY past AudioCategory_VoiceTyping: E_INVALIDARG (the
///    category before the device).
///  - Sink: characteristics 0, one stream sink (id 0), fixed; QI sink =
///    IMFMediaSink, IMFClockStateSink, IMFPresentationTimeSource,
///    IMFGetService, IMFMediaSinkPreroll, IMFRateSupport,
///    IMFMediaEventGenerator; stream = the stream sink, its handler,
///    IMFClockStateSink, IMFGetService, IMFAttributes, IMFSimpleAudioVolume,
///    IMFAudioStreamVolume. IMFAudioPolicy only through
///    MR_AUDIO_POLICY_SERVICE once the clock has started the renderer.
///  - Types: listed from the endpoint's mix format; IsMediaTypeSupported
///    passes PCM / Float at the mix rate (more than two channels need a
///    channel mask); SetCurrentMediaType accepts any type and keeps the
///    caller's object.
///  - Time source: characteristics 0, properties {0, 10 MHz, 0, 50000, 1};
///    GetCorrelatedTime MF_E_NOT_INITIALIZED without a clock, else the
///    played position; GetState INVALID until the renderer plays, STOPPED
///    after a Stop.
///  - Rates: MF_E_NOT_INITIALIZED (only rate 0 S_OK) until a clock is set;
///    then 0.125 .. 8 in both directions.
///  - Events: SetPresentationClock posts MEExtendedType
///    {02e7187d-0087-437e-a27f-cf5adccd3112} carrying the endpoint id;
///    NotifyPreroll posts two requests; Start / Pause post nothing until the
///    renderer plays; Stop posts MEStreamSinkStopped; markers wait for a
///    running clock.
///
/// Host end (design decision 5): the voice is made when the clock starts
/// (recorded "running GetChannelCount 8": the stream volume then has the
/// endpoint's channels), fed on the stream sink's render queue a render lead
/// ahead of the clock, its engine passes driven by a renderer-owned host
/// thread every 10 ms while it plays. Volumes reach it as
/// set_channel_gains (master x channel, muted = 0; Learn "Controlling Volume
/// Levels"), the rate as set_rate_ratio.
///

#pragma once

#include <vitreo/common.hpp>
#include "winapi/media/mf/mf_stream_sink_base.hpp"
#include "winapi/media/mfplat/mf_services.hpp"

#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>
#include "winapi/fwd.hpp"

namespace vitreo::winapi::inline mf {

struct MfAudioSessionState;

class MfAudioStreamSinkObject final : public MfStreamSinkBase {
public:
    MfAudioStreamSinkObject(MfPlatManager& mgr, Policy p, MfPlatServices::AudioEndpoint ep, u32 flags,
                            std::shared_ptr<MfAudioSessionState> session);
    ~MfAudioStreamSinkObject() override;

    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override;
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) override;
    [[nodiscard]] u32 get_service(Marshaler& m, const MfGuid& svc, const MfGuid& iid, GuestAddr out) override;

    /// IMFPresentationTimeSource::GetCorrelatedTime / GetState.
    [[nodiscard]] u32 time_source_time(i64& clock, i64& system) const;
    [[nodiscard]] u32 time_source_state() const;
    /// The media sink's clock was set (true) or dropped (false).
    void clock_attached(Marshaler& m, bool attached);
    /// IMFMediaSinkPreroll::NotifyPreroll.
    void notify_preroll(Marshaler& m);
    /// The voice exists (the clock started the renderer).
    [[nodiscard]] bool has_voice() const;
    /// Stops the engine thread and drops the voice (sink Shutdown).
    void drop_voice();
    /// The host voice (tests).
    [[nodiscard]] audio::IAudioPushVoice* voice() const;
    /// The endpoint's channel count as IMFAudioStreamVolume reports it.
    [[nodiscard]] u32 stream_channels() const;
    /// Re-applies the gains (the session's master volume / mute changed).
    void apply_gains();

protected:
    void on_sample(Marshaler& m, GuestAddr sample, i64 time) override;
    void on_clock(Marshaler& m, ClockNote note, i64 system, i64 offset, float rate) override;
    [[nodiscard]] u32 supports(Marshaler& m, GuestAddr type) override;
    [[nodiscard]] u32 accepts_current(Marshaler& m, GuestAddr type) override;

private:
    friend class MfAudioRendererObject;  // posts the stream's MEExtendedType
    [[nodiscard]] u64 call_simple_volume(u32 slot, Marshaler& m);
    [[nodiscard]] u64 call_stream_volume(u32 slot, Marshaler& m);
    /// Makes the voice for the current type (on the clock's Start).
    void make_voice(Marshaler& m);
    /// The voice for @p f (dropped for nullopt; kept when it already plays @p f).
    void make_voice_for(Marshaler& m, const std::optional<audio::PcmFormat>& f);
    void start_engine();
    void stop_engine();
    void engine_loop();
    void apply_gains_locked();

    MfPlatServices::AudioEndpoint m_ep;
    const u32 m_flags;
    std::shared_ptr<MfAudioSessionState> m_session;
    mutable std::mutex m_audio_mutex;
    std::condition_variable m_engine_cv;
    std::unique_ptr<audio::IAudioPushVoice> m_voice;
    audio::PcmFormat m_format{};
    std::vector<float> m_channel_volumes;  ///< IMFAudioStreamVolume, per endpoint channel
    float m_rate{1.0f};
    bool m_voice_started{false};  ///< the voice was given its first frames since the clock started
    bool m_clocked{false};
    bool m_rate_adjusted{false};  ///< the voice was re-opened for a rate other than 1
    bool m_stopped{false};        ///< a Stop was the last transition (GetState STOPPED)
    bool m_running{false};
    i64 m_ts_offset{0};           ///< presentation time at m_ts_base
    u64 m_ts_base{0};             ///< played_frames() at m_ts_offset
    u32 m_preroll_left{0};        ///< samples still owed before MEStreamSinkPrerolled
    bool m_engine_stop{false};
    std::thread m_engine;
};

class MfAudioRendererObject final : public MfObject, public std::enable_shared_from_this<MfAudioRendererObject> {
public:
    static constexpr MfKind kKind = MfKind::AudioRenderer;
    explicit MfAudioRendererObject(MfPlatManager& mgr);
    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind || k == MfKind::MediaSink; }
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override;
    /// Recorded answering IMarshal: the free-threaded marshaler (MfMarshalHooks).
    [[nodiscard]] bool answers_marshal() const override { return true; }
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) override;
    void on_final_release(Marshaler& m) override;

    /// Builds the stream sink and its listed types from @p ep's mix format.
    [[nodiscard]] u32 init(Marshaler& m, GuestAddr self_cell, const MfPlatServices::AudioEndpoint& ep, u32 flags,
                           const MfGuid& session_id);
    [[nodiscard]] u32 shutdown(Marshaler& m);
    [[nodiscard]] u32 set_clock(Marshaler& m, GuestAddr clock);
    [[nodiscard]] bool is_shut_down() const;
    [[nodiscard]] std::shared_ptr<MfAudioStreamSinkObject> stream() const { return m_stream; }

private:
    [[nodiscard]] u64 call_sink(u32 slot, Marshaler& m);
    [[nodiscard]] u64 call_rate(u32 slot, Marshaler& m);
    [[nodiscard]] u64 call_time_source(u32 slot, Marshaler& m);
    [[nodiscard]] u64 call_clock_sink(u32 slot, Marshaler& m);
    void clock_sink_add(Marshaler& m, GuestAddr clock, bool add);

    MfPlatManager& m_mgr;
    MfRuntime& m_rt;
    mutable std::mutex m_mutex;
    bool m_shutdown{false};
    GuestAddr m_self{0};
    std::shared_ptr<MfAudioStreamSinkObject> m_stream;
    GuestAddr m_stream_cell{0};       ///< one reference
    std::shared_ptr<MfEventQueueObject> m_queue;
    GuestAddr m_queue_cell{0};        ///< one reference
    GuestAddr m_clock{0};             ///< one reference
    GuestAddr m_state_sink{0};
    std::u16string m_endpoint_id;
    struct LastNote { u32 note{0}; i64 system{0}, offset{0}; float rate{0}; bool valid{false}; } m_last;
};

/// MFCreateAudioRenderer(IMFAttributes* pAudioAttributes, IMFMediaSink** ppSink).
[[nodiscard]] u32 mf_create_audio_renderer(MfPlatManager& mgr, Marshaler& m, GuestAddr attrs, GuestAddr out);
/// MFCreateAudioRendererActivate(IMFActivate** ppActivate).
[[nodiscard]] u32 mf_create_audio_renderer_activate(MfPlatManager& mgr, Marshaler& m, GuestAddr out);

} // namespace vitreo::winapi::mf
