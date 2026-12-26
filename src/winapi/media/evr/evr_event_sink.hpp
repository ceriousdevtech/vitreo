// SPDX-License-Identifier: LGPL-2.1-only

/// @file evr_event_sink.hpp
/// @brief The EVR's IMediaEventSink: the object the EVR
/// media sink hands its presenter and mixer under MR_VIDEO_RENDER_SERVICE in
/// IMFTopologyServiceLookup::LookupService, and what the EVR does with each
/// IMediaEventSink::Notify.
///
/// Contract sources: IMediaEventSink (strmif.h: Notify(long EventCode,
/// LONG_PTR EventParam1, LONG_PTR EventParam2), slot 3); the event codes
/// (evcode.h, SDK 10.0.26100: EC_COMPLETE 0x01, EC_USERABORT 0x02,
/// EC_ERRORABORT 0x03, EC_DISPLAY_CHANGED 0x16, EC_PROCESSING_LATENCY 0x21,
/// EC_SAMPLE_LATENCY 0x22, EC_SCRUB_TIME 0x23, EC_STEP_COMPLETE 0x24); Learn
/// "How to Write an EVR Presenter", Sending Events to the EVR (the codes a
/// presenter sends and their parameters: the latencies point to a LONGLONG
/// in 100 ns units, EC_SCRUB_TIME carries the low and high 32 bits of the
/// frame's time stamp, EC_ERRORABORT an HRESULT); and the rows of
/// mf_m6_session_probe{64,32}.expected == EVR event sink (x86 == x64), the
/// EVR's side Learn does not give:
///  - the event sink is a separate object answering IUnknown and
///    IMediaEventSink only ("event sink interfaces: none", "identity: a
///    separate object");
///  - Notify returns S_OK for every code, in every state, after Shutdown too;
///  - EC_PROCESSING_LATENCY / EC_SAMPLE_LATENCY: MEQualityNotify on the media
///    sink, S_OK, value VT_I8 = *EventParam1, extended type
///    MF_QUALITY_NOTIFY_PROCESSING_LATENCY / MF_QUALITY_NOTIFY_SAMPLE_LAG
///    (with the clock stopped too);
///  - EC_DISPLAY_CHANGED: MEStreamSinkDeviceChanged (S_OK, no value) on the
///    stream sink, then MFVP_MESSAGE_INVALIDATEMEDIATYPE to the presenter;
///  - EC_SCRUB_TIME: MEStreamSinkScrubSampleComplete (S_OK, no value) on the
///    stream sink with MF_EVENT_SCRUBSAMPLE_TIME = VT_UI8 param1 | param2 << 32;
///  - EC_ERRORABORT: MEError on the media sink, status EventParam1, no value;
///  - EC_COMPLETE (S_OK or a failure, before or after the end-of-segment
///    marker, untyped), EC_STEP_COMPLETE, EC_USERABORT and unknown codes:
///    nothing observable.
/// Choices the rows do not fix: the stream events go to the reference stream
/// (stream 0, the one recorded); a latency Notify whose EventParam1 cannot be
/// read posts nothing (Notify still S_OK).
///
/// Threading: the hooks are copied under one mutex and called without it.

#pragma once

#include <vitreo/common.hpp>
#include "winapi/core/marshaler.hpp"
#include "winapi/media/mfplat/mf_attribute_store.hpp"
#include "winapi/media/mfplat/mf_object_table.hpp"

#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include "winapi/fwd.hpp"

namespace vitreo::winapi::inline evr {

class EvrEventSink final : public MfObject {
public:
    /// evcode.h.
    static constexpr u32 kEC_COMPLETE = 0x01, kEC_USERABORT = 0x02, kEC_ERRORABORT = 0x03,
                         kEC_DISPLAY_CHANGED = 0x16, kEC_PROCESSING_LATENCY = 0x21, kEC_SAMPLE_LATENCY = 0x22,
                         kEC_SCRUB_TIME = 0x23, kEC_STEP_COMPLETE = 0x24;

    /// One media event the EVR raises for a Notify.
    struct Event {
        u32 type{0};
        MfGuid ext{};
        u32 status{0};
        MfAttributeStore::Item value;                ///< vt 0 = none
        std::optional<MfAttributeStore::Item> attr;  ///< one attribute on the event
    };
    struct Hooks {
        /// An event for the media sink's queue.
        std::function<void(Marshaler&, const Event&)> sink_event;
        /// An event for the reference stream sink's queue.
        std::function<void(Marshaler&, const Event&)> stream_event;
        /// EC_DISPLAY_CHANGED, after its stream event: the presenter
        /// renegotiates (MFVP_MESSAGE_INVALIDATEMEDIATYPE).
        std::function<void(Marshaler&)> display_changed;
    };

    explicit EvrEventSink(MfRuntime& rt) : m_rt(rt) {}
    /// A new event sink and its IMediaEventSink cell (one reference).
    [[nodiscard]] static GuestAddr create(MfPlatManager& mgr, Marshaler& m, std::shared_ptr<EvrEventSink>& out);
    /// Queues @p e on the event queue @p queue_cell (IMFMediaEventQueue).
    static u32 queue(MfPlatManager& mgr, Marshaler& m, GuestAddr queue_cell, const Event& e);

    void set_hooks(Hooks hooks);
    /// What Notify(@p code, &value, 0) does for EC_PROCESSING_LATENCY /
    /// EC_SAMPLE_LATENCY, from the EVR's own presenting path (the stream sink
    /// that presents without hosted plug-ins).
    void notify_latency(Marshaler& m, u32 code, i64 value);
    /// After this Notify still answers S_OK but raises nothing (the EVR shut down).
    void detach();

    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override;
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) override;

private:
    [[nodiscard]] u32 notify(Marshaler& m);
    MfRuntime& m_rt;
    std::mutex m_mu;
    Hooks m_hooks;
};

}  // namespace vitreo::winapi::evr
