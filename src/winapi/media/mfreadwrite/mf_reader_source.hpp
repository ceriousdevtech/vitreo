// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_reader_source.hpp
/// @brief the media source as the Source Reader drives it. MfReaderSource is
/// the reader's view (start, stop, shutdown, sample requests, and the source
/// / stream events as one stream of host events); HostReaderSource drives a
/// Vitreo MfMediaSourceObject through its host API with no guest vtable call
/// per sample (design decision 5), the events taken from its event queues
/// through MfEventQueueObject's host listener. GuestReaderSource drives a
/// guest IMFMediaSource through its vtable.
///
/// Contract sources: Learn IMFMediaSource (Start / Stop / Shutdown,
/// CreatePresentationDescriptor), IMFMediaStream::RequestSample, "Writing a
/// Custom Media Source" (event order: MENewStream / MEUpdatedStream,
/// MESourceStarted / MESourceSeeked, MEStreamStarted / MEStreamSeeked,
/// MEMediaSample, MEEndOfStream, MEEndOfPresentation), "Media Source
/// Events".
///
/// Threading: events arrive on the source's serial work queue thread; the
/// sink runs there with no source lock held and must not call back into
/// the source synchronously beyond request_sample (which only queues work).

#pragma once

#include <vitreo/common.hpp>
#include "winapi/media/mfplat/mf_attribute_store.hpp"
#include "winapi/media/mfplat/mf_services.hpp"

#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include "winapi/fwd.hpp"

namespace vitreo::winapi::inline mfreadwrite {

/// One source or stream event, as the reader consumes it.
struct MfReaderSourceEvent {
    u32 type{0};       ///< MediaEventType (mfobjects.h)
    u32 status{0};     ///< the event's HRESULT
    u32 sd_id{0};      ///< stream events: the stream descriptor id
    bool stream_event{false};
    GuestAddr sample{0};  ///< MEMediaSample: the sample (borrowed for the call)
    GuestAddr stream{0};  ///< MENewStream / MEUpdatedStream: the stream (borrowed for the call)
    GuestAddr event{0};   ///< source events: the IMFMediaEvent itself (borrowed for the call)
};

class MfReaderSource {
public:
    using Sink = std::function<void(Marshaler&, const MfReaderSourceEvent&)>;
    virtual ~MfReaderSource() = default;
    /// Set once, before start().
    void set_sink(Sink s) { m_sink = std::move(s); }

    [[nodiscard]] virtual u32 characteristics(Marshaler& m, u32& out) = 0;
    /// A new presentation descriptor (one reference) in @p pd.
    [[nodiscard]] virtual u32 presentation_descriptor(Marshaler& m, GuestAddr& pd) = 0;
    /// IMFMediaSource::Start(pd, GUID_NULL, @p at).
    [[nodiscard]] virtual u32 start(Marshaler& m, GuestAddr pd, const MfAttributeStore::Item& at) = 0;
    /// IMFMediaSource::Start(pd, @p format, @p at) for a time format other
    /// than GUID_NULL (the Media Session's MF_TIME_FORMAT_SEGMENT_OFFSET).
    /// A Vitreo M5 source refuses every other format (Learn
    /// IMFMediaSource::Start: MF_E_UNSUPPORTED_TIME_FORMAT).
    [[nodiscard]] virtual u32 start_format(Marshaler& m, GuestAddr pd, const MfGuid& format,
                                           const MfAttributeStore::Item& at) {
        if (format == MfGuid{}) return start(m, pd, at);
        return 0xc00d36c5u;  // MF_E_UNSUPPORTED_TIME_FORMAT
    }
    [[nodiscard]] virtual u32 stop(Marshaler& m) = 0;
    /// IMFMediaSource::Pause (the Media Session).
    [[nodiscard]] virtual u32 pause(Marshaler& m) = 0;
    [[nodiscard]] virtual u32 shutdown(Marshaler& m) = 0;
    /// IMFMediaStream::RequestSample(@p token) on the stream of @p sd_id
    /// (MF_E_INVALIDREQUEST before its MENewStream).
    [[nodiscard]] virtual u32 request_sample(Marshaler& m, u32 sd_id, GuestAddr token) = 0;
    /// The source's IUnknown (no reference): GetServiceForStream(MEDIASOURCE).
    [[nodiscard]] virtual GuestAddr source_iface() const = 0;
    /// Drops the sink and every listener (the reader is going away).
    virtual void detach(Marshaler& m) = 0;

protected:
    void deliver(Marshaler& m, const MfReaderSourceEvent& e) {
        Sink s;
        {
            std::lock_guard<std::mutex> lock(m_sink_mutex);
            s = m_sink;
        }
        if (s) s(m, e);
    }
    void drop_sink() {
        std::lock_guard<std::mutex> lock(m_sink_mutex);
        m_sink = nullptr;
    }

private:
    std::mutex m_sink_mutex;
    Sink m_sink;
};

/// A Vitreo media source through its host API.
class HostReaderSource final : public MfReaderSource, public std::enable_shared_from_this<HostReaderSource> {
public:
    /// Takes one reference on @p cell (released by detach()).
    [[nodiscard]] static std::shared_ptr<HostReaderSource> make(MfPlatManager& mgr, Marshaler& m,
                                                                std::shared_ptr<MfMediaSourceObject> src, GuestAddr cell);
    HostReaderSource(MfPlatManager& mgr, std::shared_ptr<MfMediaSourceObject> src, GuestAddr cell)
        : m_mgr(mgr), m_src(std::move(src)), m_cell(cell) {}

    [[nodiscard]] u32 characteristics(Marshaler& m, u32& out) override;
    [[nodiscard]] u32 presentation_descriptor(Marshaler& m, GuestAddr& pd) override;
    [[nodiscard]] u32 start(Marshaler& m, GuestAddr pd, const MfAttributeStore::Item& at) override;
    [[nodiscard]] u32 stop(Marshaler& m) override;
    [[nodiscard]] u32 pause(Marshaler& m) override;
    [[nodiscard]] u32 shutdown(Marshaler& m) override;
    [[nodiscard]] u32 request_sample(Marshaler& m, u32 sd_id, GuestAddr token) override;
    [[nodiscard]] GuestAddr source_iface() const override { return m_cell; }
    void detach(Marshaler& m) override;

private:
    void attach_listener(Marshaler& m);
    void on_source_event(Marshaler& m, GuestAddr event);
    void on_stream_event(Marshaler& m, u32 sd_id, GuestAddr event);

    MfPlatManager& m_mgr;
    std::shared_ptr<MfMediaSourceObject> m_src;
    GuestAddr m_cell;
    std::mutex m_mutex;
    struct StreamRef {
        std::shared_ptr<MfMediaStreamObject> stream;
        GuestAddr cell{0};  ///< one reference
    };
    std::map<u32, StreamRef> m_streams;  ///< by stream descriptor id
    bool m_detached{false};
};

/// A guest-implemented IMFMediaSource through its vtable (the recorded "==
/// Reader custom source" R3 call sequence): at creation QI(IMFMediaSourceEx),
/// QI(IMFAttributes), CreatePresentationDescriptor, QI(IMFMediaSource2),
/// QI(IMFRealTimeClient), QI(IMFRealTimeClientEx), BeginGetEvent (the
/// undocumented QI({7f02a37e-...}) Windows makes is not made); while reading
/// GetCharacteristics, Start(clone of the descriptor, GUID_NULL, VT_I8), per
/// stream GetStreamDescriptor, BeginGetEvent and RequestSample with a
/// reader-owned token. Events are taken with BeginGetEvent / EndGetEvent on
/// host callbacks, re-armed after each one.
class GuestReaderSource final : public MfReaderSource, public std::enable_shared_from_this<GuestReaderSource> {
public:
    /// AddRefs @p source and makes the creation calls; @p hr the failure.
    [[nodiscard]] static std::shared_ptr<GuestReaderSource> make(MfPlatManager& mgr, Marshaler& m, GuestAddr source, u32& hr);
    GuestReaderSource(MfPlatManager& mgr, GuestAddr source) : m_mgr(mgr), m_source(source) {}

    [[nodiscard]] u32 characteristics(Marshaler& m, u32& out) override;
    [[nodiscard]] u32 presentation_descriptor(Marshaler& m, GuestAddr& pd) override;
    [[nodiscard]] u32 start(Marshaler& m, GuestAddr pd, const MfAttributeStore::Item& at) override;
    [[nodiscard]] u32 start_format(Marshaler& m, GuestAddr pd, const MfGuid& format,
                                   const MfAttributeStore::Item& at) override;
    [[nodiscard]] u32 stop(Marshaler& m) override;
    [[nodiscard]] u32 pause(Marshaler& m) override;
    [[nodiscard]] u32 shutdown(Marshaler& m) override;
    [[nodiscard]] u32 request_sample(Marshaler& m, u32 sd_id, GuestAddr token) override;
    [[nodiscard]] GuestAddr source_iface() const override { return m_source; }
    void detach(Marshaler& m) override;

private:
    [[nodiscard]] u32 init(Marshaler& m);
    /// BeginGetEvent on @p generator with the callback of @p stream_id
    /// (kSourceId: the source's).
    [[nodiscard]] u32 arm(Marshaler& m, GuestAddr generator, u32 stream_id);
    void on_invoke(Marshaler& m, GuestAddr generator, u32 stream_id, GuestAddr result);
    static constexpr u32 kSourceId = 0xFFFFFFFFu;

    MfPlatManager& m_mgr;
    GuestAddr m_source;   ///< IMFMediaSource, one reference
    GuestAddr m_pd{0};    ///< the descriptor CreatePresentationDescriptor gave (one reference)
    bool m_pd_handed{false};
    GuestAddr m_token{0}; ///< the reader's request token (one reference)
    std::mutex m_mutex;
    struct StreamRef {
        GuestAddr stream{0};  ///< IMFMediaStream, one reference
        GuestAddr callback{0};
    };
    std::map<u32, StreamRef> m_streams;
    GuestAddr m_source_callback{0};
    bool m_detached{false};
};

}  // namespace vitreo::winapi::mfreadwrite
