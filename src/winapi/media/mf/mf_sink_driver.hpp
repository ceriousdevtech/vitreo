// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_sink_driver.hpp
/// @brief The media and stream sinks as the Media Session and the topology
/// loader drive them: MfStreamSinkDriver over one IMFStreamSink and
/// MfSinkDriver over one IMFMediaSink. A Vitreo stream sink
/// (MfStreamSinkBase) is driven through its host API with no guest vtable
/// call per sample and its events taken through the event queue's host
/// listener (design decision 5); a guest sink through its vtables, events
/// with BeginGetEvent / EndGetEvent on host callbacks, re-armed after each
/// one (the M5 GuestReaderSource pattern).
///
/// Contract sources: Learn IMFMediaSink (GetCharacteristics,
/// GetStreamSinkCount / ByIndex, SetPresentationClock, Shutdown),
/// IMFStreamSink, IMFMediaTypeHandler, IMFMediaSinkPreroll::NotifyPreroll,
/// IMFGetService, IMFMediaEventGenerator, "Media Sinks", "Stream Sink
/// Events"; mfidl.h / mfobjects.h for every slot.
///
/// Threading: no lock is held across a guest call; events reach the
/// listener on the thread that queued them (Vitreo sinks) or on a work-queue
/// thread (guest sinks), in queue order.

#pragma once

#include <vitreo/common.hpp>
#include "winapi/media/mfplat/mf_attribute_store.hpp"

#include <functional>
#include <memory>
#include <mutex>
#include "winapi/fwd.hpp"

namespace vitreo::winapi::inline mf {

class MfStreamSinkBase;

/// One stream-sink event, as the session consumes it.
struct MfSinkEvent {
    u32 type{0};
    u32 status{0};
    u32 stream_id{0};
    MfAttributeStore::Item value;  ///< VT_UNKNOWN borrowed for the call
    GuestAddr event{0};            ///< the IMFMediaEvent, borrowed for the call
};

class MfStreamSinkDriver : public std::enable_shared_from_this<MfStreamSinkDriver> {
public:
    using Sink = std::function<void(Marshaler&, const MfSinkEvent&)>;
    /// AddRefs @p stream_sink, reads its identifier and takes its type
    /// handler (GetIdentifier, GetMediaTypeHandler); @p hr the failure.
    [[nodiscard]] static std::shared_ptr<MfStreamSinkDriver> attach(MfPlatManager& mgr, Marshaler& m,
                                                                    GuestAddr stream_sink, u32& hr);
    MfStreamSinkDriver(MfPlatManager& mgr, GuestAddr ss) : m_mgr(mgr), m_ss(ss) {}

    /// Starts taking events (guest sinks: the first BeginGetEvent).
    void set_listener(Marshaler& m, Sink s);
    [[nodiscard]] u32 is_type_supported(Marshaler& m, GuestAddr type, GuestAddr* closest);
    [[nodiscard]] u32 type_count(Marshaler& m, u32& n);
    [[nodiscard]] u32 type_at(Marshaler& m, u32 i, GuestAddr& type);
    [[nodiscard]] u32 set_type(Marshaler& m, GuestAddr type);
    [[nodiscard]] u32 current_type(Marshaler& m, GuestAddr& type);
    [[nodiscard]] u32 process_sample(Marshaler& m, GuestAddr sample);
    [[nodiscard]] u32 place_marker(Marshaler& m, u32 kind, const MfAttributeStore::Item& value,
                                   const MfAttributeStore::Item& context);
    [[nodiscard]] u32 flush(Marshaler& m);
    [[nodiscard]] u32 identifier() const { return m_id; }
    /// IMFGetService::GetService (MF_E_UNSUPPORTED_SERVICE without
    /// IMFGetService, as MFGetService reports E_NOINTERFACE to a caller).
    [[nodiscard]] u32 get_service(Marshaler& m, const MfGuid& svc, const MfGuid& iid, GuestAddr out);
    [[nodiscard]] GuestAddr iface() const { return m_ss; }
    [[nodiscard]] bool is_host() const { return m_host != nullptr; }
    /// Stops the events and drops every reference.
    void detach(Marshaler& m);

private:
    [[nodiscard]] u32 init(Marshaler& m);
    [[nodiscard]] u32 arm(Marshaler& m);
    void on_invoke(Marshaler& m, GuestAddr result);
    void deliver(Marshaler& m, GuestAddr event);
    [[nodiscard]] u32 handler_call(Marshaler& m, u32 slot, std::initializer_list<u64> rest);

    MfPlatManager& m_mgr;
    GuestAddr m_ss;                          ///< IMFStreamSink, one reference
    std::shared_ptr<MfStreamSinkBase> m_host;
    GuestAddr m_handler{0};                  ///< guest IMFMediaTypeHandler, one reference
    GuestAddr m_callback{0};                 ///< host IMFAsyncCallback (guest sinks)
    u32 m_id{0};
    std::mutex m_mutex;
    Sink m_sink;
    bool m_detached{false};
};

class MfSinkDriver : public std::enable_shared_from_this<MfSinkDriver> {
public:
    /// AddRefs @p media_sink.
    [[nodiscard]] static std::shared_ptr<MfSinkDriver> attach(MfPlatManager& mgr, Marshaler& m, GuestAddr media_sink,
                                                              u32& hr);
    MfSinkDriver(MfPlatManager& mgr, GuestAddr sink) : m_mgr(mgr), m_sink(sink) {}

    [[nodiscard]] u32 characteristics(Marshaler& m, u32& out);
    [[nodiscard]] u32 stream_count(Marshaler& m, u32& out);
    /// One reference in @p out.
    [[nodiscard]] u32 stream_at(Marshaler& m, u32 i, GuestAddr& out);
    [[nodiscard]] u32 set_clock(Marshaler& m, GuestAddr clock);
    /// IMFMediaSinkPreroll::NotifyPreroll; E_NOINTERFACE without it.
    [[nodiscard]] u32 preroll(Marshaler& m, i64 start);
    /// QueryInterface IMFPresentationTimeSource (one reference in @p ts).
    [[nodiscard]] u32 time_source(Marshaler& m, GuestAddr& ts);
    [[nodiscard]] u32 shutdown(Marshaler& m);
    [[nodiscard]] u32 get_service(Marshaler& m, const MfGuid& svc, const MfGuid& iid, GuestAddr out);
    [[nodiscard]] GuestAddr iface() const { return m_sink; }
    /// Takes a Vitreo media sink's own events (MfObject::host_event_queue)
    /// on the thread that queues them, each borrowed for the call; false
    /// (nothing taken) for a guest media sink or one without a queue. An
    /// empty @p f stops it; the latest caller wins (one per sink).
    using Listener = std::function<void(Marshaler&, GuestAddr event)>;
    bool set_listener(Marshaler& m, Listener f);
    void detach(Marshaler& m);

private:
    MfPlatManager& m_mgr;
    GuestAddr m_sink;  ///< IMFMediaSink, one reference
    std::shared_ptr<MfEventQueueObject> m_events;  ///< the queue listened to (null: none)
};

} // namespace vitreo::winapi::mf
