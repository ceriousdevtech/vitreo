// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_events.hpp
/// @brief IMFMediaEvent (MFCreateMediaEvent) and IMFMediaEventQueue
/// (MFCreateEventQueue), the building block of every media event generator.
///
/// Contract sources: Learn IMFMediaEvent::*, IMFMediaEventQueue::*,
/// MFCreateMediaEvent, MFCreateEventQueue, "Media Event Generators"
/// (one BeginGetEvent subscriber; GetEvent blocks unless
/// MF_EVENT_FLAG_NO_WAIT); SDK mferror.h values; recordings
/// mf_core_probe{64,32}.expected sections "IMFMediaEvent" and
/// "IMFMediaEventQueue".

#pragma once

#include <vitreo/common.hpp>
#include "winapi/media/mfplat/mf_attribute_store.hpp"
#include "winapi/media/mfplat/mf_work_queues.hpp"

#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>

namespace vitreo::winapi::inline mfplat {

class MfMediaEventObject final : public MfAttributeObject {
public:
    static constexpr MfKind kKind = MfKind::MediaEvent;
    MfMediaEventObject(MfRuntime& rt, u32 type, const MfGuid& ext, u32 status, MfAttributeStore::Item value)
        : MfAttributeObject(rt), m_type(type), m_ext(ext), m_status(status), m_value(std::move(value)) {}
    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind || MfAttributeObject::is_kind(k); }
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override;
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) override;
    void on_final_release(Marshaler& m) override;
    [[nodiscard]] u32 type() const { return m_type; }
    [[nodiscard]] u32 status() const { return m_status; }
    [[nodiscard]] const MfGuid& ext_type() const { return m_ext; }
    /// The event's value (a VT_UNKNOWN value is borrowed: the event holds it).
    [[nodiscard]] const MfAttributeStore::Item& value() const { return m_value; }

protected:
    [[nodiscard]] MfIface attribute_cell() const override { return MfIface::MediaEvent; }

private:
    u32 m_type;
    MfGuid m_ext;
    u32 m_status;
    MfAttributeStore::Item m_value;  // VT_UNKNOWN AddRef'd while held
};

class MfEventQueueObject final : public MfObject {
public:
    static constexpr MfKind kKind = MfKind::EventQueue;
    MfEventQueueObject(MfRuntime& rt, class MfEvents& events) : m_rt(rt), m_events(events) {}
    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind; }
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override {
        if (iid == MfObjectTable::iid(MfIface::MediaEventQueue)) return MfIface::MediaEventQueue;
        return std::nullopt;
    }
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) override;
    void on_final_release(Marshaler& m) override;

    /// Host-side generators (sources, sessions) queue their events here.
    [[nodiscard]] u32 queue_event(Marshaler& m, GuestAddr event);
    /// A host consumer of the queue (the Source Reader over a Vitreo source,
    /// design decision 5: no guest round trip per event). While set, every
    /// queued event, those already waiting first, goes to @p f, in order, on
    /// the thread that queues it, with no queue lock held; @p f borrows the
    /// event (the queue releases it after @p f returns). GetEvent and
    /// BeginGetEvent keep working on events queued with no listener set.
    /// An empty @p f removes the listener.
    using HostListener = std::function<void(Marshaler&, GuestAddr event)>;
    void set_host_listener(Marshaler& m, HostListener f);
    [[nodiscard]] u32 shutdown(Marshaler& m);

private:
    [[nodiscard]] u32 get_event(Marshaler& m, u32 flags, GuestAddr out);
    [[nodiscard]] u32 begin_get_event(Marshaler& m, GuestAddr cb, GuestAddr state);
    [[nodiscard]] u32 end_get_event(Marshaler& m, GuestAddr result, GuestAddr out);
    /// With a subscriber and an event: hand the event to the subscriber's
    /// callback through a result on the standard queue.
    void dispatch_locked(Marshaler& m, std::unique_lock<std::mutex>& lock);

    MfRuntime& m_rt;
    MfEvents& m_events;
    std::mutex m_mutex;
    std::condition_variable m_cv;
    std::deque<GuestAddr> m_queue;          // events (0 = a NULL event, recorded)
    GuestAddr m_sub_cb{0};
    GuestAddr m_sub_state{0};
    std::map<GuestAddr, GuestAddr> m_issued;  // result -> event, until EndGetEvent
    bool m_shutdown{false};
    std::shared_ptr<HostListener> m_listener;
    /// Serializes listener deliveries so events keep their order when two
    /// threads queue at once.
    std::mutex m_deliver_mutex;
};

class MfEvents {
public:
    MfEvents(MfRuntime& rt, MfAsync& async, MfWorkQueues& queues) : m_rt(rt), m_async(async), m_queues(queues) {}

    /// MFCreateMediaEvent(met, guidExtendedType, hrStatus, pvValue, ppEvent).
    [[nodiscard]] u32 create_event(Marshaler& m, u32 type, GuestAddr ext_guid, u32 status, GuestAddr pv,
                                   GuestAddr out);
    /// Host form: a new event's cell (one reference) or 0.
    [[nodiscard]] GuestAddr new_event(Marshaler& m, u32 type, const MfGuid& ext, u32 status,
                                      const MfAttributeStore::Item& value);
    /// MFCreateEventQueue(ppMediaEventQueue).
    [[nodiscard]] u32 create_queue(Marshaler& m, GuestAddr out);
    /// QueueEventParamVar for host generators (M5/M6).
    [[nodiscard]] u32 queue_event_param(Marshaler& m, GuestAddr queue, u32 type, const MfGuid& ext, u32 status,
                                        const MfAttributeStore::Item& value);

    MfAsync& async() { return m_async; }
    MfWorkQueues& queues() { return m_queues; }

private:
    MfRuntime& m_rt;
    MfAsync& m_async;
    MfWorkQueues& m_queues;
};

} // namespace vitreo::winapi::mfplat
