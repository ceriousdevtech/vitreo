// SPDX-License-Identifier: LGPL-2.1-only

/// @file evr_event_sink.cpp
/// @brief The EVR's IMediaEventSink; contract in the header.

#include "winapi/media/evr/evr_event_sink.hpp"

#include "winapi/media/mf/mf_session_guids.hpp"
#include "winapi/media/mfplat/mf_attributes.hpp"
#include "winapi/media/mfplat/mf_events.hpp"

#include <cstring>

namespace vitreo::winapi::inline evr {

using namespace mfsession;

namespace {

constexpr u32 kSOk = 0, kENotImpl = 0x80004001u, kEOutOfMemory = 0x8007000Eu;
constexpr u32 kNotify = 3;

}  // namespace

GuestAddr EvrEventSink::create(MfPlatManager& mgr, Marshaler& m, std::shared_ptr<EvrEventSink>& out) {
    out = std::make_shared<EvrEventSink>(mgr.runtime());
    return mgr.table().create(m, out, MfIface::MediaEventSink);
}

u32 EvrEventSink::queue(MfPlatManager& mgr, Marshaler& m, GuestAddr queue_cell, const Event& e) {
    auto q = mgr.table().find_as<MfEventQueueObject>(queue_cell);
    if (!q) return 0x80070057u;  // E_INVALIDARG
    const GuestAddr ev = mgr.events().new_event(m, e.type, e.ext, e.status, e.value);
    if (ev == 0) return kEOutOfMemory;
    if (e.attr)
        if (auto obj = mgr.table().find_as<MfMediaEventObject>(ev)) obj->attrs.set(m, *e.attr);
    const u32 hr = q->queue_event(m, ev);
    (void)mgr.table().release(m, ev);
    return hr;
}

void EvrEventSink::set_hooks(Hooks hooks) {
    std::lock_guard<std::mutex> lock(m_mu);
    m_hooks = std::move(hooks);
}

void EvrEventSink::detach() { set_hooks({}); }

std::optional<MfIface> EvrEventSink::query(const MfGuid& iid) const {
    // Recorded "event sink interfaces: none" (of the listed IIDs).
    if (iid == IID_IMediaEventSink) return MfIface::MediaEventSink;
    return std::nullopt;
}

u64 EvrEventSink::call(MfIface iface, u32 slot, Marshaler& m) {
    if (iface != MfIface::MediaEventSink || slot != kNotify) return kENotImpl;
    return notify(m);
}

void EvrEventSink::notify_latency(Marshaler& m, u32 code, i64 value) {
    if (code != kEC_PROCESSING_LATENCY && code != kEC_SAMPLE_LATENCY) return;
    Hooks h;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        h = m_hooks;
    }
    if (!h.sink_event) return;
    Event e;
    e.type = kMEQualityNotify;
    e.ext = code == kEC_PROCESSING_LATENCY ? MF_QUALITY_NOTIFY_PROCESSING_LATENCY : MF_QUALITY_NOTIFY_SAMPLE_LAG;
    e.value.vt = kVtI8;
    const u64 raw = static_cast<u64>(value);
    std::memcpy(e.value.raw.data(), &raw, sizeof raw);
    h.sink_event(m, e);
}

u32 EvrEventSink::notify(Marshaler& m) {
    // Notify(long EventCode, LONG_PTR EventParam1, LONG_PTR EventParam2).
    const u32 code = m.arg32(1);
    const u64 p1 = m.cpu_is_64bit() ? m.arg(2) : static_cast<u32>(m.arg(2));
    const u64 p2 = m.cpu_is_64bit() ? m.arg(3) : static_cast<u32>(m.arg(3));
    Hooks h;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        h = m_hooks;
    }
    Event e;
    switch (code) {
        case kEC_PROCESSING_LATENCY:
        case kEC_SAMPLE_LATENCY: {
            // EventParam1 points to a LONGLONG (Learn).
            const auto v = m.read_u64(static_cast<GuestAddr>(p1));
            if (p1 == 0 || v.is_err() || !h.sink_event) break;
            e.type = kMEQualityNotify;
            e.ext = code == kEC_PROCESSING_LATENCY ? MF_QUALITY_NOTIFY_PROCESSING_LATENCY : MF_QUALITY_NOTIFY_SAMPLE_LAG;
            e.value.vt = kVtI8;
            const u64 raw = v.value();
            std::memcpy(e.value.raw.data(), &raw, sizeof raw);
            h.sink_event(m, e);
            break;
        }
        case kEC_DISPLAY_CHANGED:
            if (h.stream_event) {
                e.type = kMEStreamSinkDeviceChanged;
                h.stream_event(m, e);
            }
            if (h.display_changed) h.display_changed(m);
            break;
        case kEC_SCRUB_TIME:
            if (h.stream_event) {
                e.type = kMEStreamSinkScrubSampleComplete;
                MfAttributeStore::Item t;
                t.key = MF_EVENT_SCRUBSAMPLE_TIME;
                t.vt = kVtUi8;
                t.u64v = (p1 & 0xFFFFFFFFull) | ((p2 & 0xFFFFFFFFull) << 32);
                e.attr = t;
                h.stream_event(m, e);
            }
            break;
        case kEC_ERRORABORT:
            if (h.sink_event) {
                e.type = kMEError;
                e.status = static_cast<u32>(p1);
                h.sink_event(m, e);
            }
            break;
        default:
            // EC_COMPLETE, EC_STEP_COMPLETE, EC_USERABORT, unknown codes:
            // recorded "stream events: none", "sink events: none".
            break;
    }
    return kSOk;
}

}  // namespace vitreo::winapi::evr
