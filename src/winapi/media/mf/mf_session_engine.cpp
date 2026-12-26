// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_session_engine.cpp
/// @brief The Media Session's streaming engine: one MfSessionPresentation per
/// resolved topology.
///
/// Rules (Learn "Media Session", "Stream Sink Events", "Basic MFT
/// Processing Model", "Handling Stream Changes"; mf_session_probe and
/// mf_m6_session_probe rows):
///  - Pull model: each MEStreamSinkRequestSample is one unit of demand on
///    its output node; demand pulls through the node's upstream branch
///    (IMFTransform::ProcessOutput, on MF_E_TRANSFORM_NEED_MORE_INPUT the
///    upstream node, at the source IMFMediaStream::RequestSample). A tee
///    hands every input sample to each of its outputs.
///  - End of stream: a stream's MEEndOfStream drains the transforms below
///    it (MFT_MESSAGE_NOTIFY_END_OF_STREAM, MFT_MESSAGE_COMMAND_DRAIN), then
///    PlaceMarker(MFSTREAMSINK_MARKER_ENDOFSEGMENT) on its stream sink; the
///    presentation ends when every sink has returned its marker
///    (MEStreamSinkMarker) and every source posted MEEndOfPresentation.
///  - A transform's MF_E_TRANSFORM_STREAM_CHANGE renegotiates its output
///    (GetOutputAvailableType, the same subtype as before) and the next
///    node's input; when the next node is an output node its stream sink
///    gets the new type and the session posts one
///    MESessionStreamSinkFormatChanged (recorded "event
///    MESessionStreamSinkFormatChanged (unordered) -> 00000000 count=1" for
///    each presentation with an H.264 stream, none for audio-only ones).
///  - Sample times handed to the sinks carry the presentation's offset (a
///    queued topology continues the time line: recorded "two t2 video
///    grabber: samples=24 first=9333331" = 8666665 + 666666 after t1's last
///    sample ended at 8666665).
///  - A component failure (ProcessSample, ProcessOutput, ProcessInput, an
///    MEError from a source or sink) is reported once as Note::Failed.
///
/// Threading: every method runs on the session's serial queue; source,
/// sink and transform events are re-posted there by their listeners.

#include "winapi/media/mf/mf_session.hpp"

#include "winapi/media/mf/mf_session_guids.hpp"
#include "winapi/media/mf/mf_sink_driver.hpp"
#include "winapi/media/mf/mf_topology.hpp"
#include "winapi/media/mf/mf_transform_protocol.hpp"
#include "winapi/media/mfplat/mf_attributes.hpp"
#include "winapi/media/mfplat/mf_events.hpp"
#include "winapi/media/mfplat/mf_guids.hpp"
#include "winapi/media/mfplat/mf_samples.hpp"
#include "winapi/media/mfplat/mf_transform_guids.hpp"
#include "winapi/media/mfplat/mf_video_sample_allocator.hpp"
#include "winapi/media/mfplat/mft_driver.hpp"
#include "winapi/media/mfreadwrite/mf_reader_source.hpp"
#include "winapi/media/mfsrc/mf_media_source.hpp"
#include "winapi/media/mfsrc/mf_source_guids.hpp"
#include "winapi/media/mft/mft_constants.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>

namespace vitreo::winapi::inline mf {

namespace {

using namespace mfsession;
using mfsession::IID_IMFGetService;
using mfsession::MF_RATE_CONTROL_SERVICE;
using mfsession::MFSampleExtension_Discontinuity;
using mfsession::MR_VIDEO_ACCELERATION_SERVICE;
using mfsrc::kMfENotAccepting;
using mfsrc::kMfETransformNeedMoreInput;
using mfsrc::kMfETransformStreamChange;
using Item = MfAttributeStore::Item;

constexpr u32 S_OK_HR = 0;
constexpr u32 E_FAIL_HR = 0x80004005u;
constexpr u32 E_POINTER_HR = 0x80004003u;
constexpr u32 E_NOINTERFACE_HR = 0x80004002u;
constexpr u32 E_OUTOFMEMORY_HR = 0x8007000Eu;

[[nodiscard]] bool failed(u32 hr) { return (hr & 0x80000000u) != 0; }

// mftransform.h: IMFTransform GetOutputStreamInfo 7, GetOutputAvailableType
// 14, SetInputType 15, SetOutputType 16, GetOutputCurrentType 18.
// mfobjects.h: IMFSample GetSampleTime 35, SetSampleTime 36,
// GetSampleDuration 37. mfidl.h: IMFStreamDescriptor GetStreamIdentifier
// 33; IMFMediaSink GetStreamSinkById 8; IMFRateSupport GetSlowestRate 3,
// GetFastestRate 4, IsRateSupported 5; IMFRateControl SetRate 3;
// IMFGetService GetService 3.
constexpr u32 kGetOutputStreamInfo = 7, kGetOutputAvailableType = 14, kSetInputType = 15, kSetOutputType = 16,
              kGetOutputCurrentType = 18;
constexpr u32 kGetSampleTime = 35, kSetSampleTime = 36, kGetSampleDuration = 37;
constexpr u32 kAttrGetUINT32 = 7, kAttrSetUINT32 = 21;  // IMFAttributes (mfobjects.h)
constexpr u32 kSdGetId = 33;
constexpr u32 kRsSlowest = 3, kRsFastest = 4;
constexpr u32 kRcSetRate = 3;
constexpr u32 kGsGetService = 3;
constexpr u32 kMftGetAttributes = 8, kMftGetOutputStreamAttributes = 10;

struct Tmp {
    MfRuntime& rt;
    GuestAddr at;
    Tmp(MfRuntime& r, u32 n) : rt(r), at(r.task_alloc(n)) {}
    ~Tmp() { rt.task_free(at); }
};

// mfidl.h IID_IMFMediaSourcePresentationProvider (the sequencer source).
constexpr MfGuid IID_IMFMediaSourcePresentationProvider_ = mfsrc::kIidIMFMediaSourcePresentationProvider;

u32 vcall(MfRuntime& rt, Marshaler& m, GuestAddr obj, u32 slot, std::initializer_list<u64> rest) {
    std::vector<u64> a{obj};
    a.insert(a.end(), rest.begin(), rest.end());
    return rt.call(m, obj, slot, a.data(), a.size());
}

GuestAddr qi(MfRuntime& rt, Marshaler& m, GuestAddr obj, const MfGuid& iid) {
    if (obj == 0) return 0;
    Tmp t(rt, 24);
    if (!t.at || !MfAttributeStore::write_guid(m, t.at, iid)) return 0;
    (void)m.write_ptr(t.at + 16, 0);
    if (failed(rt.query(m, obj, t.at, t.at + 16))) return 0;
    return static_cast<GuestAddr>(m.read_ptr(t.at + 16).value_or(0));
}

/// IMFGetService::GetService(@p svc, @p iid) on @p obj (one reference).
GuestAddr service_of(MfRuntime& rt, Marshaler& m, GuestAddr obj, const MfGuid& svc, const MfGuid& iid) {
    const GuestAddr gs = qi(rt, m, obj, IID_IMFGetService);
    if (!gs) return 0;
    Tmp t(rt, 48);
    GuestAddr out = 0;
    if (t.at && MfAttributeStore::write_guid(m, t.at, svc) && MfAttributeStore::write_guid(m, t.at + 16, iid)) {
        (void)m.write_ptr(t.at + 32, 0);
        if (!failed(vcall(rt, m, gs, kGsGetService, {t.at, t.at + 16, t.at + 32})))
            out = static_cast<GuestAddr>(m.read_ptr(t.at + 32).value_or(0));
    }
    (void)rt.release(m, gs);
    return out;
}

u32 float_bits(float f) {
    u32 b = 0;
    std::memcpy(&b, &f, 4);
    return b;
}

std::optional<Item> view_attr(const MfNodeView& n, const MfGuid& key) {
    for (const auto& it : n.attributes)
        if (it.key == key) return it;
    return std::nullopt;
}

void unimplemented(const char* what) {
    static std::mutex mu;
    static std::vector<std::string> seen;
    std::lock_guard<std::mutex> lock(mu);
    if (std::find(seen.begin(), seen.end(), what) != seen.end()) return;
    seen.emplace_back(what);
    std::fprintf(stderr, "[vitreo] UNIMPLEMENTED mf!IMFMediaSession: %s\n", what);
}

}  // namespace

// ---------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------

struct MfSessionPresentation::Impl {
    struct Source {
        GuestAddr cell{0};  ///< IMFMediaSource, one reference
        GuestAddr pd{0};    ///< the topology's presentation descriptor, one reference
        std::shared_ptr<MfReaderSource> rs;
        GuestAddr identity{0};  ///< the source's IUnknown (no reference)
        bool start_pending{false};
        bool ended{false};
        u32 chars{0};
    };
    enum class Pull { Sample, Pending, End, Error };
    struct Node {
        u32 type{0};
        GuestAddr cell{0};    ///< node cell (the view's reference)
        GuestAddr object{0};  ///< node object (the view's reference)
        i32 up{-1};
        u32 up_port{0};
        std::vector<i32> down;  ///< per output port
        // Source stream node.
        i32 src{-1};
        u32 sd_id{0};
        std::deque<GuestAddr> ready;  ///< samples received, one reference each
        u32 outstanding{0};
        bool eos{false};
        u64 id{0};                      ///< the node's TOPOID
        std::optional<i64> media_stop;  ///< MF_TOPONODE_MEDIASTOP (node attribute or the attribute editor)
        bool discarding{false};         ///< past media_stop: samples are read and dropped
        // Transform node.
        std::shared_ptr<MftDriver> mft;
        bool mft_started{false};  ///< NOTIFY_BEGIN_STREAMING sent (at build)
        bool sos_pending{true};   ///< NOTIFY_START_OF_STREAM owed before the next pull
        bool out_pending{false};  ///< the first output after Start not given yet (mf_transform_protocol.hpp)
        bool class_known{false};  ///< the node names its class (MF_TOPONODE_TRANSFORM_OBJECTID)
        /// MFPKEY_EXATTRIBUTE_SUPPORTED: the MFT copies sample attributes
        /// itself (Learn); false: the session's job.
        bool copies_attributes{false};
        /// When the session copies (a synchronous MFT, copies_attributes
        /// false): a Vitreo attribute store holding the last accepted input
        /// sample's attributes (one reference; 0: not made yet), and whether
        /// the next output is owed them (mf_transform_protocol.hpp
        /// copy_input_attributes, recorded == Session attribute copy).
        GuestAddr in_attrs{0};
        bool in_attrs_owed{false};
        GuestAddr qa{0};  ///< the transform's IMFQualityAdvise (one reference; 0: none)
        bool qa2{false};  ///< qa answers IMFQualityAdvise2
        GuestAddr tclock{0};  ///< the transform's IMFClock service (one reference; 0: none)
        bool in_eos{false};
        bool drained{false};
        GuestAddr stash{0};  ///< a sample the MFT did not accept yet (one reference)
        i64 in_duration{0};
        /// The downstream stream sink's IMFVideoSampleAllocator (one
        /// reference; 0: none), asked once; initialised for the current
        /// output type while alloc_ready.
        GuestAddr allocator{0};
        bool alloc_asked{false};
        bool alloc_ready{false};
        // Tee node.
        std::vector<std::deque<GuestAddr>> tee_q;
        bool tee_eos{false};
        // Output node.
        std::shared_ptr<MfStreamSinkDriver> ss;
        GuestAddr ss_identity{0};  ///< the stream sink's IUnknown (no reference)
        GuestAddr media_sink{0};   ///< its IMFMediaSink (no reference: d.sinks holds one)
        bool trimming{false};  ///< samples before trim_at are cut / dropped (a seek)
        bool trim_disc{false};  ///< a dropped sample carried MFSampleExtension_Discontinuity
        i64 trim_at{0};
        u32 demand{0};
        /// A sample pulled with no request outstanding while looking for the
        /// end of the stream (delivered at the next request; one reference).
        GuestAddr held{0};
        bool eos_placed{false};
        bool marker_back{false};
        bool failed{false};
        /// Samples or a marker went to the stream sink since its last Flush
        /// (recorded == Session custom sink streaming: a sink is flushed at a
        /// Start that flushes the pipeline only when it streamed since; none
        /// at the first Start, none at Stop: "ps controls after Stop calls:
        /// OnClockStop", then "Start after Stop" ... "Flush,...").
        bool sink_streamed{false};
        bool no_preroll{false};    ///< MF_TOPONODE_DISABLE_PREROLL set
        bool preroll_wait{false};  ///< NotifyPreroll given, MEStreamSinkPrerolled not yet
    };

    MfTopologyView view;
    std::vector<Source> sources;
    std::vector<Node> nodes;
    std::vector<std::shared_ptr<MfSinkDriver>> sinks;
    std::vector<GuestAddr> activated;  ///< media sinks the session activated (one reference each)
    bool streaming{false};
    bool released{false};
    bool in_pump{false};
    bool repump{false};
    bool error_sent{false};
    bool ended_sent{false};
    bool sources_ended_sent{false};
    bool at_end_sent{false};  ///< Note::SinksAtEnd for this start
    bool segment_end{false};  ///< a source ended with MEEndOfPresentationSegment
    u32 start_hr{0};
    /// What runs once every prerolling stream sink posted
    /// MEStreamSinkPrerolled (MfSessionPresentation::preroll).
    std::function<void(Marshaler&)> preroll_done;
};

MfSessionPresentation::MfSessionPresentation(MfPlatManager& mgr, Hooks hooks)
    : m_mgr(mgr), m_hooks(std::move(hooks)), m_impl(std::make_unique<Impl>()) {}

MfSessionPresentation::~MfSessionPresentation() = default;

/// The engine's private helpers.
struct MfSessionEngineAccess {
    using Impl = MfSessionPresentation::Impl;
    using Pull = Impl::Pull;

    static void post(MfSessionPresentation& p, Marshaler& em, std::function<void(Marshaler&, MfSessionPresentation&)> f) {
        std::weak_ptr<MfSessionPresentation> w = p.weak_from_this();
        p.m_hooks.post(
            em,
            [w, f](Marshaler& m) {
                if (auto self = w.lock())
                    if (!self->m_impl->released) f(m, *self);
            },
            {});
    }
    static void note(MfSessionPresentation& p, Marshaler& m, MfSessionPresentation::Note n, u32 status,
                     GuestAddr node = 0) {
        if (p.m_hooks.note) p.m_hooks.note(m, n, status, node);
    }
    /// IMFQualityManager notification through the session (Learn: the
    /// session calls NotifyProcessInput before giving a sample to a
    /// transform or a stream sink, NotifyProcessOutput after a transform
    /// produced one, NotifyQualityEvent for a component's MEQualityNotify;
    /// recorded "NotifyQualityEvent(source, MENewStream)" for each new
    /// source stream).
    static void quality(MfSessionPresentation& p, Marshaler& m, MfSessionPresentation::Quality q, GuestAddr a,
                        GuestAddr b) {
        if (p.m_hooks.quality) p.m_hooks.quality(m, q, a, b);
    }
    /// MEError for one refused sample, the presentation going on. Not
    /// latched: recorded "ps fail two samples" raises one MEError per
    /// refused ProcessSample, and a later fatal error() still stops the
    /// presentation and notifies.
    static void report_error(MfSessionPresentation& p, Marshaler& m, u32 hr) {
        note(p, m, MfSessionPresentation::Note::Error, hr);
    }
    /// The end-of-segment marker a stream sink refused. Recorded "ps fail
    /// sample then marker" (x64 == x86): PlaceMarker(ENDOFSEGMENT) -> E_FAIL
    /// raises no MEError and the presentation ends as if the marker had come
    /// back (MEEndOfPresentation, MF_TOPOSTATUS_ENDED, MESessionEnded).
    static void marker_refused(MfSessionPresentation& p, Marshaler& m, Impl::Node& o) {
        if (o.marker_back) return;
        o.marker_back = true;
        check_ended(p, m);
    }
    static void error(MfSessionPresentation& p, Marshaler& m, u32 hr) {
        if (p.m_impl->error_sent) return;
        p.m_impl->error_sent = true;
        p.m_impl->streaming = false;
        note(p, m, MfSessionPresentation::Note::Failed, hr);
    }
    /// A pull for output @p o failed: that branch stops, the others go on
    /// streaming until the application stops the session. Recorded
    /// (mf_m7_probe "player grabbers av.mp4 RGB32"): the video branch fails
    /// (MEError c00d36b4, "video grabber: samples=0") while the audio grabber
    /// keeps receiving samples ("audio grabber: samples=10 first=0
    /// last=1920000" before the Stop). One MEError for the presentation; when
    /// every output has failed nothing streams any more.
    static void branch_error(MfSessionPresentation& p, Marshaler& m, Impl::Node& o, u32 hr) {
        Impl& d = *p.m_impl;
        o.failed = true;
        bool any_left = false;
        for (const auto& n : d.nodes)
            if (n.type == static_cast<u32>(MfNodeType::Output) && n.ss && !n.failed && !n.eos_placed) any_left = true;
        if (!any_left) d.streaming = false;
        if (d.error_sent) return;
        d.error_sent = true;
        note(p, m, MfSessionPresentation::Note::Failed, hr);
    }

    // ---- source events -----------------------------------------------------
    static void on_source_event(MfSessionPresentation& p, Marshaler& m, usize si, const MfReaderSourceEvent& e) {
        Impl& d = *p.m_impl;
        if (si >= d.sources.size()) return;
        Impl::Source& s = d.sources[si];
        if (!e.stream_event) {
            switch (e.type) {
                case mfsrc::kMeSourceStarted:
                case mfsrc::kMeSourceSeeked:
                    if (!s.start_pending) return;
                    s.start_pending = false;
                    if (failed(e.status) && !failed(d.start_hr)) d.start_hr = e.status;
                    for (const auto& o : d.sources)
                        if (o.start_pending) return;
                    if (!failed(d.start_hr)) d.streaming = true;
                    note(p, m, MfSessionPresentation::Note::SourcesStarted, d.start_hr);
                    if (!failed(d.start_hr)) pump(p, m);
                    return;
                case kMEEndOfPresentationSegment:
                case mfsrc::kMeEndOfPresentation:
                    // Learn "Sequencer Source Events": a segment's end
                    // (MEEndOfPresentationSegment) ends this presentation as
                    // MEEndOfPresentation does; the session forwards which one.
                    if (e.type == kMEEndOfPresentationSegment) d.segment_end = true;
                    s.ended = true;
                    for (const auto& o : d.sources)
                        if (!o.ended) return;
                    if (!d.sources_ended_sent) {
                        d.sources_ended_sent = true;
                        note(p, m, MfSessionPresentation::Note::SourcesEnded, S_OK_HR);
                    }
                    check_ended(p, m);
                    return;
                case mfsrc::kMeError:
                    error(p, m, e.status);
                    return;
                case kMENewPresentation:
                case kMESequencerSourceTopologyUpdated:
                case kMEExtendedType:
                    // The application's events (Learn "Using the Sequencer
                    // Source": it answers MENewPresentation from the session's
                    // event stream; recorded "sequencer event MENewPresentation",
                    // "MESequencerSourceTopologyUpdated", "MEExtendedType").
                    if (e.event && p.m_hooks.forward) p.m_hooks.forward(m, e.event);
                    return;
                case mfsrc::kMeNewStream:
                    if (p.m_hooks.quality) {
                        MfAttributeStore::Item v;
                        if (e.stream) {
                            v.vt = kVtUnknown;
                            v.punk = e.stream;
                        }
                        const GuestAddr ev = p.m_mgr.events().new_event(m, e.type, MfGuid{}, e.status, v);
                        if (ev) {
                            quality(p, m, MfSessionPresentation::Quality::Event, s.cell, ev);
                            (void)p.m_mgr.runtime().release(m, ev);
                        }
                    }
                    return;
                default:
                    return;
            }
        }
        // Stream events.
        for (auto& n : d.nodes) {
            if (n.type != static_cast<u32>(MfNodeType::SourceStream) || n.src != static_cast<i32>(si) ||
                n.sd_id != e.sd_id)
                continue;
            switch (e.type) {
                case mfsrc::kMeMediaSample:
                    if (n.outstanding) --n.outstanding;
                    // MF_TOPONODE_MEDIASTOP (Learn: the stop time for a source node):
                    // a sample starting at or after it ends the stream (recorded
                    // "stop source 0 audio grabber: samples=24 first=0 last=4906666"
                    // for a stop of 5000000: the 0.4907 s frame is the last).
                    // The rest of the stream is read and dropped so the source
                    // still reaches its MEEndOfStream / MEEndOfPresentation (the
                    // recorded session ends as usual: MEEndOfPresentation, ENDED).
                    if (!n.discarding && !n.eos && e.sample && n.media_stop &&
                        sample_time(p, m, e.sample).value_or(0) >= *n.media_stop) {
                        n.eos = true;
                        n.discarding = true;
                        pump(p, m);
                    }
                    if (n.discarding) {
                        if (d.streaming && n.outstanding == 0) {
                            Impl::Source& src = d.sources[static_cast<usize>(n.src)];
                            const u32 rh = src.rs->request_sample(m, n.sd_id, 0);
                            if (!failed(rh)) ++n.outstanding;
                            else if (rh != mfsrc::kMfEEndOfStream) error(p, m, rh);
                        }
                        break;
                    }
                    if (e.sample && d.streaming) {
                        m_add_ref(p, m, e.sample);
                        n.ready.push_back(e.sample);
                    }
                    pump(p, m);
                    break;
                case mfsrc::kMeEndOfStream:
                    n.eos = true;
                    n.discarding = false;
                    n.outstanding = 0;
                    pump(p, m);
                    break;
                case mfsrc::kMeStreamTick:
                    // Learn "Stream Sink Events" / MEStreamTick: a gap; the
                    // marker goes to the stream's sinks (MFSTREAMSINK_MARKER_TICK).
                    unimplemented("MEStreamTick (gap markers on the stream sinks)");
                    break;
                case mfsrc::kMeError:
                    error(p, m, e.status);
                    break;
                default:
                    break;
            }
        }
    }
    static std::optional<i64> sample_time(MfSessionPresentation& p, Marshaler& m, GuestAddr sample) {
        if (auto so = p.m_mgr.samples().find(sample)) return so->sample_time();
        MfRuntime& rt = p.m_mgr.runtime();
        Tmp tt(rt, 8);
        if (!tt.at || failed(vcall(rt, m, sample, kGetSampleTime, {tt.at}))) return std::nullopt;
        return static_cast<i64>(m.read_u64(tt.at).value_or(0));
    }
    static void m_add_ref(MfSessionPresentation& p, Marshaler& m, GuestAddr a) { p.m_mgr.runtime().add_ref(m, a); }
    /// The standard quality manager's forward (mf_transform_protocol.hpp
    /// notify_quality): a sink's MEQualityNotify @p ev to each transform
    /// answering IMFQualityAdvise2 upstream of output node @p out (every
    /// output node of @p media_sink when @p out < 0).
    static void forward_quality(MfSessionPresentation& p, Marshaler& m, i32 out, GuestAddr media_sink, GuestAddr ev) {
        Impl& d = *p.m_impl;
        MfRuntime& rt = p.m_mgr.runtime();
        std::vector<GuestAddr> seen;
        for (usize i = 0; i < d.nodes.size(); ++i) {
            const Impl::Node& o = d.nodes[i];
            if (o.type != static_cast<u32>(MfNodeType::Output)) continue;
            if (out >= 0 ? static_cast<i32>(i) != out : (!media_sink || o.media_sink != media_sink)) continue;
            for (i32 u = o.up, guard = 0; u >= 0 && static_cast<usize>(u) < d.nodes.size() && guard < 64; ++guard) {
                const Impl::Node& t = d.nodes[static_cast<usize>(u)];
                if (t.mft && t.qa && t.qa2 && std::find(seen.begin(), seen.end(), t.qa) == seen.end()) {
                    seen.push_back(t.qa);
                    mftproto::notify_quality(rt, m, t.qa, ev);
                }
                u = t.up;
            }
        }
    }
    /// A Vitreo media sink's own events (MfObject::host_event_queue: the
    /// EVR's MEQualityNotify, == EVR event sink): NotifyQualityEvent(the
    /// media sink, the event) and the forward, on the serial queue. A guest
    /// media sink's events are not read (unrecorded whether Windows'
    /// session subscribes to them).
    static void connect_media_sink(MfSessionPresentation& pr, Marshaler& m, const std::shared_ptr<MfSinkDriver>& k) {
        std::weak_ptr<MfSessionPresentation> w = pr.weak_from_this();
        const GuestAddr ms = k->iface();
        MfPlatManager* mgrp = &pr.m_mgr;
        k->set_listener(m, [w, ms, mgrp](Marshaler& em, GuestAddr ev) {
            auto self = w.lock();
            if (!self || !ev) return;
            auto own = mgrp->runtime().table.find_as<MfMediaEventObject>(ev);
            if (!own || own->type() != kMEQualityNotify) return;
            mgrp->runtime().add_ref(em, ev);
            std::weak_ptr<MfSessionPresentation> w2 = self;
            self->m_hooks.post(
                em,
                [w2, ms, ev, mgrp](Marshaler& pm) {
                    auto me = w2.lock();
                    if (me && !me->m_impl->released) {
                        quality(*me, pm, MfSessionPresentation::Quality::Event, ms, ev);
                        forward_quality(*me, pm, -1, ms, ev);
                    }
                    (void)mgrp->runtime().release(pm, ev);
                },
                [ev, mgrp](Marshaler& pm) { (void)mgrp->runtime().release(pm, ev); });
        });
    }
    /// Output node @p i's stream sink events to this presentation.
    static void connect_sink(MfSessionPresentation& pr, Marshaler& m, usize i) {
        std::shared_ptr<MfSessionPresentation> p = pr.shared_from_this();
        Impl& d = *pr.m_impl;
        std::weak_ptr<MfSessionPresentation> w = p;
        d.nodes[i].ss->set_listener(m, [w, i](Marshaler& em, const MfSinkEvent& e) {
            auto self = w.lock();
            if (!self) return;
            const u32 type = e.type, status = e.status;
            if (type == kMEQualityNotify && e.event && self->m_hooks.quality) {
                // NotifyQualityEvent(the stream sink, its event) on the serial queue.
                MfPlatManager* mgrp = &self->m_mgr;
                const GuestAddr ev = e.event;
                mgrp->runtime().add_ref(em, ev);
                std::weak_ptr<MfSessionPresentation> w2 = self;
                self->m_hooks.post(
                    em,
                    [w2, i, ev, mgrp](Marshaler& pm) {
                        auto me = w2.lock();
                        if (me && !me->m_impl->released && i < me->m_impl->nodes.size()) {
                            quality(*me, pm, MfSessionPresentation::Quality::Event, me->m_impl->nodes[i].object, ev);
                            forward_quality(*me, pm, static_cast<i32>(i), 0, ev);
                        }
                        (void)mgrp->runtime().release(pm, ev);
                    },
                    [ev, mgrp](Marshaler& pm) { (void)mgrp->runtime().release(pm, ev); });
                return;
            }
            if ((type == kMEExtendedType || type == kMEStreamSinkFormatInvalidated) && e.event && self->m_hooks.forward) {
                // The application's events, in the session's stream at the
                // point the sink posted them (recorded == SAR session "event
                // MEExtendedType ... {02e7187d-...} value=VT_LPWSTR" between
                // MF_TOPOSTATUS_STARTED_SOURCE and MESessionStarted: the
                // SAR's SetPresentationClock; again after the first rate
                // change, followed by "event MEStreamSinkFormatInvalidated").
                self->m_hooks.forward(em, e.event);
                if (type != kMEStreamSinkFormatInvalidated) return;
                // Learn MEStreamSinkFormatInvalidated: the pipeline sets the
                // sink's format again (the upstream output's type), which the
                // session reports as MESessionStreamSinkFormatChanged
                // (recorded == SAR session "count=1" after the SAR's
                // invalidation at the first rate change).
                post(*self, em, [i](Marshaler& pm, MfSessionPresentation& me) { renegotiate_sink(me, pm, i); });
                return;
            }
            post(*self, em, [i, type, status](Marshaler& pm, MfSessionPresentation& me) {
                on_sink_event(me, pm, i, type, status);
            });
        });
    }
    /// Source @p s's events to this presentation, re-posted to the serial
    /// queue (a borrowed sample, stream or event gets its own reference for
    /// the trip).
    static void connect(MfSessionPresentation& p, usize s) {
        std::weak_ptr<MfSessionPresentation> w = p.weak_from_this();
        p.m_impl->sources[s].rs->set_sink([w, s](Marshaler& em, const MfReaderSourceEvent& e) {
            auto self = w.lock();
            if (!self) return;
            MfRuntime& rt = self->m_mgr.runtime();
            for (GuestAddr a : {e.sample, e.stream, e.event})
                if (a) rt.add_ref(em, a);
            const MfReaderSourceEvent copy = e;
            std::weak_ptr<MfSessionPresentation> w2 = self;
            MfPlatManager* mgrp = &self->m_mgr;
            auto drop = [copy, mgrp](Marshaler& m) {
                for (GuestAddr a : {copy.sample, copy.stream, copy.event})
                    if (a) (void)mgrp->runtime().release(m, a);
            };
            self->m_hooks.post(
                em,
                [w2, s, copy, drop](Marshaler& m) {
                    auto me = w2.lock();
                    if (me && !me->m_impl->released) on_source_event(*me, m, s, copy);
                    drop(m);
                },
                drop);
        });
    }
    static void rel(MfSessionPresentation& p, Marshaler& m, GuestAddr a) {
        if (a) (void)p.m_mgr.runtime().release(m, a);
    }
    /// After a synchronous transform accepted @p in: its attributes are owed
    /// to the transform's next output when the session copies them (Learn
    /// MFPKEY_EXATTRIBUTE_SUPPORTED; recorded == Session attribute copy).
    static void input_attributes(MfSessionPresentation& p, Marshaler& m, Impl::Node& t, GuestAddr in) {
        if (t.copies_attributes || !t.mft || t.mft->is_async() || !in) return;
        MfRuntime& rt = p.m_mgr.runtime();
        if (!t.in_attrs) t.in_attrs = rt.table.create(m, std::make_shared<MfAttributeObject>(rt), MfIface::Attributes);
        t.in_attrs_owed = t.in_attrs && mftproto::snapshot_input_attributes(rt, m, in, t.in_attrs);
    }

    /// Output node @p ni's stream sink gets its upstream output's current
    /// type again (MEStreamSinkFormatInvalidated).
    static void renegotiate_sink(MfSessionPresentation& p, Marshaler& m, usize ni) {
        Impl& d = *p.m_impl;
        if (ni >= d.nodes.size()) return;
        Impl::Node& n = d.nodes[ni];
        if (!n.ss || n.up < 0) return;
        MfRuntime& rt = p.m_mgr.runtime();
        Tmp tt(rt, 8);
        if (!tt.at) return;
        (void)m.write_ptr(tt.at, 0);
        if (failed(mf_get_topo_node_current_type(p.m_mgr, m, d.nodes[static_cast<usize>(n.up)].cell, n.up_port, 1, tt.at)))
            return;
        const GuestAddr t = static_cast<GuestAddr>(m.read_ptr(tt.at).value_or(0));
        if (!t) return;
        const u32 hr = n.ss->set_type(m, t);
        (void)rt.release(m, t);
        if (failed(hr)) error(p, m, hr);
        else note(p, m, MfSessionPresentation::Note::FormatChanged, S_OK_HR, n.cell);
    }

    // ---- sink events -------------------------------------------------------
    static void on_sink_event(MfSessionPresentation& p, Marshaler& m, usize ni, u32 type, u32 status) {
        Impl& d = *p.m_impl;
        if (ni >= d.nodes.size()) return;
        Impl::Node& n = d.nodes[ni];
        switch (type) {
            case kMEStreamSinkRequestSample:
                ++n.demand;
                pump(p, m);
                break;
            case kMEStreamSinkPrerolled:
                if (n.preroll_wait) {
                    n.preroll_wait = false;
                    preroll_check(p, m);
                }
                break;
            case kMEStreamSinkMarker:
                if (n.eos_placed && !n.marker_back) {
                    n.marker_back = true;
                    check_ended(p, m);
                }
                break;
            case kMEError:
                error(p, m, status);
                break;
            case kMEStreamSinkScrubSampleComplete:
                // Learn MESessionScrubSampleComplete: the scrub request
                // completed (recorded == EVR scrub session: one per Start
                // at rate 0).
                note(p, m, MfSessionPresentation::Note::ScrubSampleComplete, status, n.cell);
                break;
            default:
                break;
        }
    }

    /// Runs the preroll continuation once no stream sink is still owed its
    /// MEStreamSinkPrerolled (a stream that reached its end before a sample
    /// is owed none).
    static void preroll_check(MfSessionPresentation& p, Marshaler& m) {
        Impl& d = *p.m_impl;
        if (!d.preroll_done) return;
        for (const auto& n : d.nodes)
            if (n.preroll_wait) return;
        auto done = std::move(d.preroll_done);
        d.preroll_done = nullptr;
        done(m);
    }

    /// Note::SinksAtEnd once the sources ended and every output's
    /// end-of-segment marker is placed (or refused).
    static void check_at_end(MfSessionPresentation& p, Marshaler& m) {
        Impl& d = *p.m_impl;
        if (d.at_end_sent || !d.sources_ended_sent) return;
        for (const auto& n : d.nodes)
            if (n.type == static_cast<u32>(MfNodeType::Output) && n.ss && !n.eos_placed && !n.marker_back &&
                !n.failed)
                return;
        d.at_end_sent = true;
        note(p, m, MfSessionPresentation::Note::SinksAtEnd, S_OK_HR);
    }
    static void check_ended(MfSessionPresentation& p, Marshaler& m) {
        Impl& d = *p.m_impl;
        check_at_end(p, m);
        if (d.ended_sent || !d.sources_ended_sent) return;
        for (const auto& n : d.nodes)
            if (n.type == static_cast<u32>(MfNodeType::Output) && n.ss && !n.marker_back) return;
        d.ended_sent = true;
        d.streaming = false;
        // Recorded == EVR quality values decoder session (x64 == x86): when
        // the presentation ends (MF_TOPOSTATUS_ENDED inside "rate 2"), each
        // transform that streamed is asked GetOutputStreamAttributes(0) and
        // flushed ("swq session rate 2 call: ... ProcessOutput ...,
        // GetOutputStreamAttributes(0) 00000000,
        // ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH) 00000000"); the Stop
        // after it neither flushes it again nor asks its clock ("swq session
        // stopped call:" holds only the rate support query).
        MfRuntime& rt = p.m_mgr.runtime();
        for (auto& n : d.nodes) {
            if (!n.mft || !n.mft_started || n.sos_pending) continue;
            Tmp t(rt, 8);
            if (t.at) {
                (void)m.write_ptr(t.at, 0);
                if (!failed(vcall(rt, m, n.object, kMftGetOutputStreamAttributes, {0, t.at})))
                    if (const GuestAddr a = static_cast<GuestAddr>(m.read_ptr(t.at).value_or(0))) (void)rt.release(m, a);
            }
            (void)n.mft->flush_only(m);
            n.sos_pending = true;
            n.out_pending = false;
            n.in_attrs_owed = false;
        }
        note(p, m, MfSessionPresentation::Note::Ended, S_OK_HR);
    }

    // ---- pulling -----------------------------------------------------------
    static void pump(MfSessionPresentation& p, Marshaler& m) {
        Impl& d = *p.m_impl;
        if (d.in_pump) {
            d.repump = true;
            return;
        }
        d.in_pump = true;
        do {
            d.repump = false;
            // Every source stream at its end: the rest upstream can be
            // pulled without requesting more from a source, so an output
            // with no request outstanding still gets its end-of-segment
            // marker once nothing is left for it (Learn "Stream Sink
            // Events": a marker needs no MEStreamSinkRequestSample; a sink
            // that holds its flushed requests back, the grabber restarted
            // while running, recorded "one flushed requests at Start while
            // running -> 0", would otherwise never end).
            bool all_eos = true;
            for (const auto& n : d.nodes)
                if (n.type == static_cast<u32>(MfNodeType::SourceStream) && !n.eos) all_eos = false;
            for (usize i = 0; i < d.nodes.size() && d.streaming; ++i) {
                Impl::Node& o = d.nodes[i];
                if (o.type != static_cast<u32>(MfNodeType::Output) || !o.ss || o.eos_placed || o.failed) continue;
                if (o.demand == 0 && all_eos && !o.held) {
                    GuestAddr sample = 0;
                    u32 hr = S_OK_HR;
                    const Pull r = pull(p, m, o.up, o.up_port, sample, hr);
                    if (r == Pull::Error) {
                        branch_error(p, m, o, hr);
                        continue;
                    }
                    if (r == Pull::End) {
                        o.eos_placed = true;
                        o.preroll_wait = false;
                        o.sink_streamed = true;
                        const u32 mh = o.ss->place_marker(m, kMFSTREAMSINK_MARKER_ENDOFSEGMENT, Item{}, Item{});
                        preroll_check(p, m);
                        if (failed(mh)) marker_refused(p, m, o);
                        else check_at_end(p, m);
                        continue;
                    }
                    if (r == Pull::Sample) o.held = sample;
                    continue;
                }
                while (o.demand > 0 && d.streaming) {
                    GuestAddr sample = 0;
                    u32 hr = S_OK_HR;
                    Pull r = Pull::Sample;
                    if (o.held) {
                        sample = o.held;
                        o.held = 0;
                    } else {
                        r = pull(p, m, o.up, o.up_port, sample, hr);
                    }
                    if (r == Pull::Pending) break;
                    if (r == Pull::Error) {
                        branch_error(p, m, o, hr);
                        break;
                    }
                    if (r == Pull::End) {
                        o.eos_placed = true;
                        o.preroll_wait = false;
                        o.sink_streamed = true;
                        const u32 mh = o.ss->place_marker(m, kMFSTREAMSINK_MARKER_ENDOFSEGMENT, Item{}, Item{});
                        preroll_check(p, m);
                        if (failed(mh)) marker_refused(p, m, o);
                        else check_at_end(p, m);
                        break;
                    }
                    if (trim(p, m, o, sample)) {
                        --o.demand;
                        deliver(p, m, o, sample);
                    }
                    rel(p, m, sample);
                }
            }
        } while (d.repump && d.streaming);
        d.in_pump = false;
    }

    /// Learn "Presentation Clock" (Presentation Times): after a seek the
    /// samples before the start position are not presented. Recorded
    /// (mf_m6_session_probe "== Session seek"): a sample ending at or before
    /// the position is dropped; the one spanning it starts at the position
    /// ("seek 2500000 video grabber first sample: time=2500000
    /// duration=166666", the frame of 2333333..2666666), and an audio one
    /// loses the frames before it ("audio ... time=2500000 duration=59999
    /// size=2304": 736 of 1024 samples cut). False: the sample is dropped.
    static bool trim(MfSessionPresentation& p, Marshaler& m, Impl::Node& o, GuestAddr sample) {
        if (!o.trimming) return true;
        MfRuntime& rt = p.m_mgr.runtime();
        i64 t = 0, dur = 0;
        auto so = p.m_mgr.samples().find(sample);
        Tmp tt(rt, 32);
        if (!tt.at) return true;
        if (so) {
            t = so->sample_time().value_or(0);
            dur = so->sample_duration().value_or(0);
        } else {
            if (!failed(vcall(rt, m, sample, kGetSampleTime, {tt.at}))) t = static_cast<i64>(m.read_u64(tt.at).value_or(0));
            if (!failed(vcall(rt, m, sample, kGetSampleDuration, {tt.at + 8}))) dur = static_cast<i64>(m.read_u64(tt.at + 8).value_or(0));
        }
        const i64 at = o.trim_at;
        // The discontinuity of a dropped sample moves to the first one
        // delivered (recorded "ps controls after seek while running calls:
        // Flush,OnClockStart(2000000),ProcessSample(2000000 disc)": the
        // seek lands inside a group of pictures, the decoder's first output
        // after the flush is earlier than the position and dropped, the
        // sink still sees the discontinuity).
        auto keep = [&] {
            o.trimming = false;
            if (!o.trim_disc) return;
            o.trim_disc = false;
            if (so) {
                so->attrs.set_u32(m, MFSampleExtension_Discontinuity, 1);
            } else if (MfAttributeStore::write_guid(m, tt.at + 16, MFSampleExtension_Discontinuity)) {
                (void)vcall(rt, m, sample, kAttrSetUINT32, {tt.at + 16, 1});
            }
        };
        if (t >= at) {
            keep();
            return true;
        }
        if (t + dur <= at) {
            u32 disc = 0;
            if (so) {
                disc = so->attrs.get_u32(MFSampleExtension_Discontinuity).value_or(0);
            } else if (MfAttributeStore::write_guid(m, tt.at + 16, MFSampleExtension_Discontinuity) &&
                       !failed(vcall(rt, m, sample, kAttrGetUINT32, {tt.at + 16, tt.at}))) {
                disc = m.read_u32(tt.at).value_or(0);
            }
            if (disc) o.trim_disc = true;
            return false;
        }
        keep();
        const i64 cut = at - t;
        // The output node's type: video retimes, audio also drops bytes.
        Impl& d = *p.m_impl;
        GuestAddr type = 0;
        if (o.up >= 0) {
            (void)m.write_ptr(tt.at + 16, 0);
            if (!failed(mf_get_topo_node_current_type(p.m_mgr, m, d.nodes[static_cast<usize>(o.up)].cell, o.up_port, 1, tt.at + 16)))
                type = static_cast<GuestAddr>(m.read_ptr(tt.at + 16).value_or(0));
        }
        bool audio = false;
        u32 rate = 0, block = 0;
        if (type) {
            u32 h = 0;
            if (auto items = MfAttributeStore::read_any(rt, m, type, h))
                for (const auto& it : *items) {
                    if (it.key == mfguid::MF_MT_MAJOR_TYPE) audio = it.guid == mfguid::MFMediaType_Audio;
                    if (it.key == mfguid::MF_MT_AUDIO_SAMPLES_PER_SECOND) rate = it.u32v;
                    if (it.key == mfguid::MF_MT_AUDIO_BLOCK_ALIGNMENT) block = it.u32v;
                }
            (void)rt.release(m, type);
        }
        if (audio && rate && block) {
            const u64 frames = static_cast<u64>((static_cast<double>(cut) * rate) / 10000000.0 + 0.5);
            const u64 bytes = frames * block;
            // IMFSample::ConvertToContiguousBuffer 41; IMFMediaBuffer Lock 3,
            // Unlock 4, SetCurrentLength 6 (mfobjects.h).
            (void)m.write_ptr(tt.at + 16, 0);
            if (failed(vcall(rt, m, sample, 41, {tt.at + 16}))) return true;
            const GuestAddr buf = static_cast<GuestAddr>(m.read_ptr(tt.at + 16).value_or(0));
            (void)m.write_ptr(tt.at, 0);
            (void)m.write_u32(tt.at + 24, 0);
            if (buf && !failed(vcall(rt, m, buf, 3, {tt.at, 0, tt.at + 24}))) {
                const GuestAddr data = static_cast<GuestAddr>(m.read_ptr(tt.at).value_or(0));
                const u32 len = m.read_u32(tt.at + 24).value_or(0);
                const u32 drop = static_cast<u32>(std::min<u64>(bytes, len));
                std::vector<u8> keep(len - drop);
                if (!keep.empty() && m.memory().read_bytes(data + drop, reinterpret_cast<Byte*>(keep.data()), keep.size()).is_ok())
                    (void)m.memory().write_bytes(data, reinterpret_cast<const Byte*>(keep.data()), keep.size());
                (void)vcall(rt, m, buf, 4, {});
                (void)vcall(rt, m, buf, 6, {len - drop});
            }
            if (buf) (void)rt.release(m, buf);
        }
        const i64 nd = t + dur - at;
        if (so) {
            so->set_sample_time(at);
            so->set_sample_duration(nd);
        } else if (m.cpu_is_64bit()) {
            (void)vcall(rt, m, sample, kSetSampleTime, {static_cast<u64>(at)});
            (void)vcall(rt, m, sample, 38, {static_cast<u64>(nd)});  // SetSampleDuration
        } else {
            (void)vcall(rt, m, sample, kSetSampleTime, {static_cast<u64>(at) & 0xFFFFFFFFull, static_cast<u64>(at) >> 32});
            (void)vcall(rt, m, sample, 38, {static_cast<u64>(nd) & 0xFFFFFFFFull, static_cast<u64>(nd) >> 32});
        }
        return true;
    }

    static void deliver(MfSessionPresentation& p, Marshaler& m, Impl::Node& o, GuestAddr sample) {
        MfRuntime& rt = p.m_mgr.runtime();
        i64 t = 0, dur = 0;
        auto so = p.m_mgr.samples().find(sample);
        if (so) {
            t = so->sample_time().value_or(0);
            dur = so->sample_duration().value_or(0);
            if (p.m_offset) so->set_sample_time(t + p.m_offset);
        } else {
            Tmp tt(rt, 16);
            if (tt.at) {
                if (!failed(vcall(rt, m, sample, kGetSampleTime, {tt.at}))) t = static_cast<i64>(m.read_u64(tt.at).value_or(0));
                if (!failed(vcall(rt, m, sample, kGetSampleDuration, {tt.at + 8})))
                    dur = static_cast<i64>(m.read_u64(tt.at + 8).value_or(0));
                if (p.m_offset) {
                    const i64 nt = t + p.m_offset;
                    if (m.cpu_is_64bit()) (void)vcall(rt, m, sample, kSetSampleTime, {static_cast<u64>(nt)});
                    else (void)vcall(rt, m, sample, kSetSampleTime, {static_cast<u64>(nt) & 0xFFFFFFFFull, static_cast<u64>(nt) >> 32});
                }
            }
        }
        p.m_end_time = std::max(p.m_end_time, t + dur + p.m_offset);
        quality(p, m, MfSessionPresentation::Quality::ProcessInput, o.cell, sample);
        o.sink_streamed = true;
        const u32 hr = o.ss->process_sample(m, sample);
        // A refused sample is reported (one MEError per refusal) and the stream goes on
        // (recorded "ps fail sample": ProcessSample -> E_FAIL on the second
        // sample, MEError 80004005, the session keeps delivering to the sink's
        // further requests and ends normally with MEEndOfPresentation).
        if (failed(hr)) report_error(p, m, hr);
    }

    static Pull pull(MfSessionPresentation& p, Marshaler& m, i32 ni, u32 port, GuestAddr& out, u32& hr) {
        Impl& d = *p.m_impl;
        out = 0;
        if (ni < 0 || static_cast<usize>(ni) >= d.nodes.size()) {
            hr = kMF_E_TOPO_UNSUPPORTED;
            return Pull::Error;
        }
        Impl::Node& n = d.nodes[static_cast<usize>(ni)];
        switch (static_cast<MfNodeType>(n.type)) {
            case MfNodeType::SourceStream: return pull_source(p, m, n, out, hr);
            case MfNodeType::Transform: return pull_transform(p, m, n, out, hr);
            case MfNodeType::Tee: return pull_tee(p, m, n, port, out, hr);
            default:
                hr = kMF_E_TOPO_UNSUPPORTED;
                return Pull::Error;
        }
    }

    static Pull pull_source(MfSessionPresentation& p, Marshaler& m, Impl::Node& n, GuestAddr& out, u32& hr) {
        Impl& d = *p.m_impl;
        if (!n.ready.empty()) {
            out = n.ready.front();
            n.ready.pop_front();
            return Pull::Sample;
        }
        if (n.eos) return Pull::End;
        if (n.outstanding == 0) {
            Impl::Source& s = d.sources[static_cast<usize>(n.src)];
            hr = s.rs->request_sample(m, n.sd_id, 0);
            if (failed(hr)) {
                // MF_E_END_OF_STREAM: the stream ended before its MEEndOfStream arrived.
                if (hr == mfsrc::kMfEEndOfStream) return Pull::Pending;
                return Pull::Error;
            }
            ++n.outstanding;
        }
        return Pull::Pending;
    }

    static Pull pull_tee(MfSessionPresentation& p, Marshaler& m, Impl::Node& n, u32 port, GuestAddr& out, u32& hr) {
        if (n.tee_q.size() <= port) n.tee_q.resize(port + 1);
        if (!n.tee_q[port].empty()) {
            out = n.tee_q[port].front();
            n.tee_q[port].pop_front();
            return Pull::Sample;
        }
        if (n.tee_eos) return Pull::End;
        GuestAddr s = 0;
        const Pull r = pull(p, m, n.up, n.up_port, s, hr);
        if (r == Pull::End) {
            n.tee_eos = true;
            return Pull::End;
        }
        if (r != Pull::Sample) return r;
        // Every connected output gets the sample (one reference each).
        for (usize k = 0; k < n.down.size(); ++k) {
            if (n.down[k] < 0) continue;
            if (n.tee_q.size() <= k) n.tee_q.resize(k + 1);
            m_add_ref(p, m, s);
            n.tee_q[k].push_back(s);
        }
        rel(p, m, s);
        if (n.tee_q[port].empty()) return Pull::Pending;
        out = n.tee_q[port].front();
        n.tee_q[port].pop_front();
        return Pull::Sample;
    }

    static GuestAddr current_output(MfRuntime& rt, Marshaler& m, GuestAddr t) {
        Tmp o(rt, 8);
        if (!o.at) return 0;
        (void)m.write_ptr(o.at, 0);
        if (failed(vcall(rt, m, t, kGetOutputCurrentType, {0, o.at}))) return 0;
        return static_cast<GuestAddr>(m.read_ptr(o.at).value_or(0));
    }

    /// A sample from the downstream stream sink's allocator for @p n's
    /// output (one reference), 0 when there is none. Learn
    /// IMFVideoSampleAllocator: the EVR's stream sinks give it for
    /// MR_VIDEO_ACCELERATION_SERVICE; recorded == EVR software decoder
    /// session "ProcessOutput caller sample D3D9 surface" (a decoder that
    /// does not provide samples gets the EVR's surfaces) and == EVR stream
    /// sink allocator "ssa session resolved GetFreeSampleCount -> 0" /
    /// "stopped -> 4" (initialised once streaming, with four samples). The
    /// pool is initialised again after a stream change (the new type).
    /// When every sample of a Vitreo allocator is out (AllocateSample
    /// MF_E_SAMPLEALLOCATOR_EMPTY) the pull waits for one to come back
    /// (@p wait; Learn IMFVideoSampleAllocatorCallback /
    /// IMFVideoSampleAllocatorNotify::NotifyRelease) and pumps again then:
    /// the decoder keeps writing the EVR's surfaces (recorded: only
    /// "ProcessOutput caller sample D3D9 surface" in every EVR session). A
    /// guest allocator that runs empty gets a system-memory sample instead
    /// (the EVR accepts both).
    static GuestAddr allocator_sample(MfSessionPresentation& p, Marshaler& m, Impl::Node& n, bool& wait) {
        wait = false;
        constexpr u32 kPool = 4;
        constexpr u32 kInitializeSampleAllocator = 5, kAllocateSample = 6;
        Impl& d = *p.m_impl;
        MfRuntime& rt = p.m_mgr.runtime();
        if (!n.alloc_asked) {
            n.alloc_asked = true;
            const i32 di = n.down.empty() ? -1 : n.down[0];
            if (di >= 0) {
                const Impl::Node& dn = d.nodes[static_cast<usize>(di)];
                if (dn.type == static_cast<u32>(MfNodeType::Output) && dn.ss)
                    n.allocator = service_of(rt, m, dn.ss->iface(), MR_VIDEO_ACCELERATION_SERVICE, IID_IMFVideoSampleAllocator);
            }
        }
        if (!n.allocator) return 0;
        if (!n.alloc_ready) {
            const GuestAddr ot = current_output(rt, m, n.object);
            if (!ot) return 0;
            const u32 hr = vcall(rt, m, n.allocator, kInitializeSampleAllocator, {kPool, ot});
            (void)rt.release(m, ot);
            if (failed(hr)) return 0;
            n.alloc_ready = true;
        }
        auto host = rt.table.find_as<MfVideoSampleAllocator>(n.allocator);
        if (host) {
            // Armed before the call: a sample coming back between an empty
            // answer and the arming would otherwise be missed (a spare pump
            // is harmless).
            std::weak_ptr<MfSessionPresentation> w = p.weak_from_this();
            host->set_host_waiter([w](Marshaler& wm) {
                if (auto me = w.lock()) post(*me, wm, [](Marshaler& pm, MfSessionPresentation& q) { pump(q, pm); });
            });
        }
        Tmp o(rt, 8);
        if (!o.at) return 0;
        (void)m.write_ptr(o.at, 0);
        const u32 ah = vcall(rt, m, n.allocator, kAllocateSample, {o.at});
        if (host && ah != kMF_E_SAMPLEALLOCATOR_EMPTY) host->set_host_waiter(nullptr);
        if (failed(ah)) {
            wait = host != nullptr && ah == kMF_E_SAMPLEALLOCATOR_EMPTY;
            return 0;
        }
        return static_cast<GuestAddr>(m.read_ptr(o.at).value_or(0));
    }

    /// transform_output's answer while the node waits for an allocator
    /// sample (an engine-internal code, never handed to the application).
    static constexpr u32 kAllocatorWait = 0xA0D40001u;

    /// One IMFTransform::ProcessOutput (the client allocates when the MFT
    /// does not provide samples: Learn "Basic MFT Processing Model").
    static u32 transform_output(MfSessionPresentation& p, Marshaler& m, Impl::Node& n, GuestAddr& sample) {
        MfRuntime& rt = p.m_mgr.runtime();
        sample = 0;
        const bool is64 = m.cpu_is_64bit();
        Tmp sc(rt, 64);
        if (!sc.at) return E_OUTOFMEMORY_HR;
        if (const u32 ih = vcall(rt, m, n.object, kGetOutputStreamInfo, {0, sc.at + 48}); failed(ih)) return ih;
        const u32 flags = m.read_u32(sc.at + 48).value_or(0);
        const u32 size = m.read_u32(sc.at + 52).value_or(0);
        const u32 align = m.read_u32(sc.at + 56).value_or(0);
        GuestAddr mine = 0;
        if (!(flags & (kMftOutputStreamProvidesSamples | kMftOutputStreamCanProvideSamples))) {
            bool wait = false;
            mine = allocator_sample(p, m, n, wait);
            if (wait) return kAllocatorWait;
        }
        if (!mine && !(flags & (kMftOutputStreamProvidesSamples | kMftOutputStreamCanProvideSamples))) {
            Tmp o(rt, 16);
            if (!o.at || failed(p.m_mgr.samples().create(m, o.at))) return E_OUTOFMEMORY_HR;
            mine = static_cast<GuestAddr>(m.read_ptr(o.at).value_or(0));
            u32 bhr = E_OUTOFMEMORY_HR;
            const GuestAddr ot = current_output(rt, m, n.object);
            if (ot) {
                bhr = p.m_mgr.buffers().create_from_media_type(m, ot, n.in_duration, size, align, o.at + 8);
                (void)rt.release(m, ot);
            }
            if (failed(bhr)) bhr = p.m_mgr.buffers().create_aligned(m, std::max<u32>(size, 1), align ? align - 1 : 0, o.at + 8);
            if (failed(bhr)) {
                rel(p, m, mine);
                return E_OUTOFMEMORY_HR;
            }
            const GuestAddr buf = static_cast<GuestAddr>(m.read_ptr(o.at + 8).value_or(0));
            if (auto so = p.m_mgr.samples().find(mine)) so->add_buffer(m, buf);
            rel(p, m, buf);
        }
        // MFT_OUTPUT_DATA_BUFFER {dwStreamID, pSample, dwStatus, pEvents}.
        const GuestAddr odb = sc.at;
        const u32 ps = is64 ? 8 : 4;
        (void)m.write_u32(odb, 0);
        (void)m.write_ptr(odb + ps, mine);
        (void)m.write_u32(odb + 2 * ps, 0);
        (void)m.write_ptr(odb + 3 * ps, 0);
        (void)m.write_u32(sc.at + 40, 0);
        const u32 hr = n.mft->process_output(m, 0, 1, odb, sc.at + 40);
        const GuestAddr got = static_cast<GuestAddr>(m.read_ptr(odb + ps).value_or(0));
        const GuestAddr events = static_cast<GuestAddr>(m.read_ptr(odb + 3 * ps).value_or(0));
        rel(p, m, events);
        if (failed(hr) || got == 0) {
            if (got && got != mine) rel(p, m, got);
            rel(p, m, mine);
            return failed(hr) ? hr : kMfETransformNeedMoreInput;
        }
        if (mine && got != mine) rel(p, m, mine);
        sample = got;
        return hr;
    }

    /// Learn "Handling Stream Changes": the new output type of the same
    /// subtype, then the next node's input (an output node: its stream sink).
    static u32 renegotiate(MfSessionPresentation& p, Marshaler& m, usize ni) {
        Impl& d = *p.m_impl;
        MfRuntime& rt = p.m_mgr.runtime();
        Impl::Node& n = d.nodes[ni];
        MfGuid want{};
        if (const GuestAddr before = current_output(rt, m, n.object)) {
            if (auto obj = rt.table.find_as<MfAttributeObject>(before)) want = obj->attrs.get_guid(MF_MT_SUBTYPE_KEY()).value_or(MfGuid{});
            else {
                u32 h = 0;
                if (auto items = MfAttributeStore::read_any(rt, m, before, h))
                    for (const auto& it : *items)
                        if (it.key == MF_MT_SUBTYPE_KEY()) want = it.guid;
            }
            rel(p, m, before);
        }
        GuestAddr chosen = 0;
        Tmp o(rt, 8);
        if (!o.at) return E_OUTOFMEMORY_HR;
        for (u32 i = 0; i < 256; ++i) {
            (void)m.write_ptr(o.at, 0);
            if (failed(vcall(rt, m, n.object, kGetOutputAvailableType, {0, i, o.at}))) break;
            const GuestAddr t = static_cast<GuestAddr>(m.read_ptr(o.at).value_or(0));
            if (!t) break;
            MfGuid sub{};
            u32 h = 0;
            if (auto items = MfAttributeStore::read_any(rt, m, t, h))
                for (const auto& it : *items)
                    if (it.key == MF_MT_SUBTYPE_KEY()) sub = it.guid;
            if (!chosen && (sub == want || want == MfGuid{})) {
                chosen = t;
            } else if (!chosen && i == 0) {
                chosen = t;  // fallback kept unless the subtype shows up later
            } else {
                rel(p, m, t);
            }
            if (chosen && sub == want) break;
        }
        if (!chosen) return kMF_E_INVALIDMEDIATYPE;
        u32 hr = vcall(rt, m, n.object, kSetOutputType, {0, chosen, 0});
        rel(p, m, chosen);
        if (failed(hr)) return hr;
        n.alloc_ready = false;  // the allocator's pool follows the new type
        const GuestAddr now = current_output(rt, m, n.object);
        if (!now) return kMF_E_INVALIDMEDIATYPE;
        for (usize k = 0; k < n.down.size(); ++k) {
            const i32 di = n.down[k];
            if (di < 0) continue;
            Impl::Node& dn = d.nodes[static_cast<usize>(di)];
            if (dn.type == static_cast<u32>(MfNodeType::Output) && dn.ss) {
                hr = dn.ss->set_type(m, now);
                if (!failed(hr)) note(p, m, MfSessionPresentation::Note::FormatChanged, S_OK_HR, dn.cell);
            } else if (dn.type == static_cast<u32>(MfNodeType::Transform)) {
                hr = vcall(rt, m, dn.object, kSetInputType, {0, now, 0});
            } else {
                unimplemented("stream change below a tee node");
                hr = kMF_E_INVALIDMEDIATYPE;
            }
            if (failed(hr)) break;
        }
        rel(p, m, now);
        return hr;
    }

    /// The session's IMFRateSupport query on a transform outside a rate
    /// question (recorded after the first output, at Pause, after Stop's
    /// flush and at Close: "GS GetService(MF_RATE_CONTROL_SERVICE,
    /// IID_IMFRateSupport) c00d36ba"; a refusing transform shows the QI
    /// IID_IMFGetService alone). An answer is released: the rates are asked
    /// when they are needed (rate_limit, is_rate_supported).
    static void rate_support_query(MfSessionPresentation& p, Marshaler& m, Impl::Node& n) {
        if (!n.mft) return;
        mftproto::ask_service(p.m_mgr.runtime(), m, n.object, MF_RATE_CONTROL_SERVICE, IID_IMFRateSupport, nullptr);
    }

    static Pull pull_transform(MfSessionPresentation& p, Marshaler& m, Impl::Node& n, GuestAddr& out, u32& hr) {
        Impl& d = *p.m_impl;
        const usize ni = static_cast<usize>(&n - d.nodes.data());
        if (n.sos_pending) {
            // mf_transform_protocol.hpp: the first pull after Start.
            n.sos_pending = false;
            n.out_pending = true;
            MfRuntime& rt = p.m_mgr.runtime();
            // No GetAttributes / QI IMFVideoProcessorControl here: the rows
            // recorded before pass 22 that showed them were the probe's own
            // node naming (recorded "swv session full topology call:
            // GetAttributes, QI IID_IMFVideoProcessorControl yes", flushed
            // apart; its started phase has neither).
            n.copies_attributes = mftproto::exattribute_supported(rt, m, n.object);
            (void)n.mft->start_of_stream(m);
            mftproto::query_recorded(rt, m, n.object, {mftproto::kIidStream6ef2a662});
        }
        for (int guard = 0; guard < 4096; ++guard) {
            Impl::Node& t = d.nodes[ni];
            if (t.stash) {
                const u32 ih = t.mft->process_input(m, 0, t.stash);
                if (ih == kMfENotAccepting) {
                    // Its output first (Learn "Basic MFT Processing Model").
                } else {
                    if (!failed(ih)) input_attributes(p, m, t, t.stash);
                    rel(p, m, t.stash);
                    t.stash = 0;
                    if (failed(ih)) {
                        hr = ih;
                        return Pull::Error;
                    }
                }
            }
            GuestAddr s = 0;
            const u32 oh = transform_output(p, m, t, s);
            if (!failed(oh) && s) {
                if (t.out_pending) {
                    // mf_transform_protocol.hpp: after the first output
                    // following Start (recorded "swa session started call:
                    // ... ProcessOutput ..., QA GetQualityLevel, QA
                    // GetDropMode, QI IID_IMFGetService yes, GS
                    // GetService(IID_IMFClock,IID_IMFClock), GS
                    // GetService(MF_RATE_CONTROL_SERVICE,IID_IMFRateSupport)").
                    t.out_pending = false;
                    MfRuntime& rt = p.m_mgr.runtime();
                    mftproto::read_quality(rt, m, t.qa);
                    if (t.tclock) (void)rt.release(m, t.tclock);
                    t.tclock = mftproto::transform_clock(rt, m, t.object, IID_IMFClock);
                    rate_support_query(p, m, t);
                }
                if (t.in_attrs_owed) {
                    t.in_attrs_owed = false;
                    mftproto::copy_input_attributes(p.m_mgr.runtime(), m, t.in_attrs, s);
                }
                quality(p, m, MfSessionPresentation::Quality::ProcessOutput, d.nodes[ni].cell, s);
                out = s;
                return Pull::Sample;
            }
            if (oh == kAllocatorWait) return Pull::Pending;  // pumped again when a sample is back
            if (oh == kMfETransformStreamChange) {
                hr = renegotiate(p, m, ni);
                if (failed(hr)) return Pull::Error;
                continue;
            }
            if (oh != kMfETransformNeedMoreInput) {
                hr = oh;
                return Pull::Error;
            }
            if (t.stash) {
                // Neither output nor input possible yet (an asynchronous MFT
                // waits for its next METransformNeedInput / HaveOutput).
                return Pull::Pending;
            }
            if (t.in_eos) {
                if (!t.drained) {
                    t.drained = true;
                    // A synchronous transform gets COMMAND_DRAIN alone (recorded
                    // "sw session playing call: ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN)"
                    // with no NOTIFY_END_OF_STREAM); an asynchronous one is told
                    // its input ended first (Learn "Asynchronous MFTs").
                    if (t.mft->is_async()) (void)t.mft->end_of_stream(m, 0);
                    (void)t.mft->drain(m, 5000);
                    continue;
                }
                return Pull::End;
            }
            GuestAddr in = 0;
            const Pull r = pull(p, m, t.up, t.up_port, in, hr);
            Impl::Node& t2 = d.nodes[ni];
            if (r == Pull::End) {
                t2.in_eos = true;
                continue;
            }
            if (r != Pull::Sample) return r;
            if (auto so = p.m_mgr.samples().find(in)) t2.in_duration = so->sample_duration().value_or(t2.in_duration);
            quality(p, m, MfSessionPresentation::Quality::ProcessInput, t2.cell, in);
            const u32 ih = d.nodes[ni].mft->process_input(m, 0, in);
            if (ih == kMfENotAccepting) {
                t2.stash = in;
                continue;
            }
            if (!failed(ih)) input_attributes(p, m, d.nodes[ni], in);
            rel(p, m, in);
            if (failed(ih)) {
                hr = ih;
                return Pull::Error;
            }
        }
        // 4096 rounds without an output, an input to take or a pending
        // request: a transform that keeps changing its stream (seen once in
        // many runs; plan open rows).
        hr = kMF_E_UNEXPECTED;
        return Pull::Error;
    }

    static const MfGuid& MF_MT_SUBTYPE_KEY() {
        static const MfGuid k = mf_guid(0xf7e34c9a, 0x42e8, 0x4714, 0xb7, 0x4b, 0xcb, 0x29, 0xd7, 0x2c, 0x35, 0xe5);
        return k;
    }

    /// Drops every queued sample and resets the stream state (stop, seek).
    static void flush_queues(MfSessionPresentation& p, Marshaler& m, bool flush_sinks) {
        Impl& d = *p.m_impl;
        for (auto& n : d.nodes) {
            for (GuestAddr s : n.ready) rel(p, m, s);
            n.ready.clear();
            n.outstanding = 0;
            n.eos = false;
            n.discarding = false;
            for (auto& q : n.tee_q) {
                for (GuestAddr s : q) rel(p, m, s);
                q.clear();
            }
            n.tee_eos = false;
            rel(p, m, n.stash);
            n.stash = 0;
            // COMMAND_FLUSH alone; START_OF_STREAM before the next pull
            // (recorded "sw session closed call: ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH)",
            // no START_OF_STREAM after Stop; none at the first Start either:
            // only a transform that streamed since its last flush gets one).
            if (n.mft && n.mft_started && !n.sos_pending) (void)n.mft->flush_only(m);
            n.sos_pending = true;
            n.out_pending = false;
            // A flushed input feeds no output.
            n.in_attrs_owed = false;
            n.in_eos = n.drained = false;
            rel(p, m, n.held);
            n.held = 0;
            if (n.ss) {
                if (flush_sinks && n.sink_streamed) (void)n.ss->flush(m);
                if (flush_sinks) n.sink_streamed = false;
                n.eos_placed = n.marker_back = false;
                n.failed = false;
            }
        }
        for (auto& s : d.sources) s.ended = false;
        d.sources_ended_sent = false;
        d.at_end_sent = false;
        d.ended_sent = false;
        d.error_sent = false;
        d.segment_end = false;
    }
};

using A = MfSessionEngineAccess;

// ---------------------------------------------------------------------------
// Building
// ---------------------------------------------------------------------------

u32 MfSessionPresentation::build(MfPlatManager& mgr, Marshaler& m, GuestAddr full, Hooks hooks,
                                 std::shared_ptr<MfSessionPresentation>& out) {
    out = nullptr;
    MfRuntime& rt = mgr.runtime();
    auto hooks_shared = hooks.shared_source;
    auto hooks_sink = hooks.shared_stream_sink;
    auto hooks_media_sink = hooks.shared_media_sink;
    auto p = std::make_shared<MfSessionPresentation>(mgr, std::move(hooks));
    Impl& d = *p->m_impl;
    if (const u32 hr = mf_read_topology(rt, m, full, d.view); failed(hr)) return hr;
    rt.add_ref(m, full);
    p->m_full = full;
    auto fail = [&](u32 hr) {
        p->release(m);
        return hr;
    };
    d.nodes.resize(d.view.nodes.size());
    for (usize i = 0; i < d.view.nodes.size(); ++i) {
        const MfNodeView& v = d.view.nodes[i];
        Impl::Node& n = d.nodes[i];
        n.type = v.type;
        n.cell = v.cell;
        n.object = v.object;
        n.id = v.id;
        if (const auto stop = view_attr(v, MF_TOPONODE_MEDIASTOP); stop && stop->vt == kVtUi8)
            n.media_stop = static_cast<i64>(stop->u64v);
        if (const auto np = view_attr(v, MF_TOPONODE_DISABLE_PREROLL); np && np->vt == kVtUi4)
            n.no_preroll = np->u32v != 0;
        if (!v.inputs.empty() && v.inputs[0].node >= 0) {
            n.up = v.inputs[0].node;
            n.up_port = v.inputs[0].port;
        }
        if (v.inputs.size() > 1 && v.type != static_cast<u32>(MfNodeType::Output)) {
            unimplemented("transform nodes with more than one input stream");
            return fail(kMF_E_TOPO_UNSUPPORTED);
        }
        for (const auto& l : v.outputs) n.down.push_back(l.node);
        switch (static_cast<MfNodeType>(v.type)) {
            case MfNodeType::SourceStream: {
                const auto src = view_attr(v, MF_TOPONODE_SOURCE);
                const auto pd = view_attr(v, MF_TOPONODE_PRESENTATION_DESCRIPTOR);
                const auto sd = view_attr(v, MF_TOPONODE_STREAM_DESCRIPTOR);
                if (!src || src->vt != kVtUnknown || !src->punk) return fail(kMF_E_TOPO_MISSING_SOURCE);
                if (!pd || pd->vt != kVtUnknown || !pd->punk) return fail(kMF_E_TOPO_MISSING_PRESENTATION_DESCRIPTOR);
                if (!sd || sd->vt != kVtUnknown || !sd->punk) return fail(kMF_E_TOPO_MISSING_STREAM_DESCRIPTOR);
                {
                    Tmp t(rt, 8);
                    if (!t.at || failed(vcall(rt, m, sd->punk, kSdGetId, {t.at}))) return fail(kMF_E_TOPO_MISSING_STREAM_DESCRIPTOR);
                    n.sd_id = m.read_u32(t.at).value_or(0);
                }
                // One driver per source (identity: the IUnknown).
                const GuestAddr unk = qi(rt, m, src->punk, kIID_IUnknown);
                i32 found = -1;
                for (usize s = 0; s < d.sources.size(); ++s) {
                    const GuestAddr u2 = qi(rt, m, d.sources[s].cell, kIID_IUnknown);
                    if (u2 == unk) found = static_cast<i32>(s);
                    if (u2) (void)rt.release(m, u2);
                }
                if (unk) (void)rt.release(m, unk);
                if (found < 0) {
                    Impl::Source s;
                    rt.add_ref(m, src->punk);
                    s.cell = src->punk;
                    rt.add_ref(m, pd->punk);
                    s.pd = pd->punk;
                    s.identity = unk;
                    // A source another presentation of the session drives
                    // already (the sequencer's next segment) keeps its reader:
                    // one event subscription per source.
                    if (hooks_shared && unk) s.rs = hooks_shared(m, unk);
                    if (s.rs) {
                        // the reader is connected when this presentation is current
                    } else if (auto host = rt.table.find_as<MfMediaSourceObject>(src->punk)) {
                        s.rs = HostReaderSource::make(mgr, m, host, src->punk);
                    } else {
                        u32 hr = 0;
                        s.rs = GuestReaderSource::make(mgr, m, src->punk, hr);
                        if (!s.rs) {
                            d.sources.push_back(s);
                            return fail(hr);
                        }
                    }
                    (void)s.rs->characteristics(m, s.chars);
                    if (const GuestAddr pp = qi(rt, m, src->punk, IID_IMFMediaSourcePresentationProvider_)) {
                        p->m_sequenced = true;
                        (void)rt.release(m, pp);
                    }
                    p->m_source_chars |= s.chars;
                    found = static_cast<i32>(d.sources.size());
                    d.sources.push_back(std::move(s));
                }
                n.src = found;
                break;
            }
            case MfNodeType::Transform: {
                const GuestAddr t = qi(rt, m, v.object, mft::IID_IMFTransform);
                if (!t) return fail(kMF_E_TOPO_UNSUPPORTED);
                u32 hr = 0;
                n.mft = MftDriver::attach(rt, m, t, hr);
                if (!n.mft) {
                    (void)rt.release(m, t);
                    return fail(hr);
                }
                // mf_transform_protocol.hpp: the resolved topology's calls.
                {
                    Tmp si(rt, 16);
                    if (si.at) (void)vcall(rt, m, t, kGetOutputStreamInfo, {0, si.at});
                }
                (void)rt.release(m, t);
                mftproto::lock_activate(rt, m, v.object);
                mftproto::query_recorded(rt, m, v.object,
                                         {mftproto::kIidResolve0b5e1c7e, mftproto::kIidPipeline506d9f5c,
                                          mftproto::kIidResolve13bc074b});
                (void)n.mft->begin_streaming(m);
                n.mft_started = true;
                n.copies_attributes = mftproto::exattribute_supported(rt, m, v.object);
                n.class_known = view_attr(v, MF_TOPONODE_TRANSFORM_OBJECTID).has_value();
                break;
            }
            case MfNodeType::Tee:
                n.tee_q.resize(v.outputs.size());
                break;
            case MfNodeType::Output: {
                const GuestAddr ss = qi(rt, m, v.object, IID_IMFStreamSink);
                if (!ss) return fail(E_FAIL_HR);  // recorded "SetTopology(output nodes without sinks)" -> E_FAIL
                u32 hr = 0;
                // A stream sink another presentation of the session drives
                // (the same sink in two queued topologies: recorded "sequencer
                // t1 audio grabber order: ...,OnSetPresentationClock(NULL),
                // OnSetPresentationClock(clock),OnClockStart(0),...") keeps its
                // driver; it is connected when this presentation is current.
                n.ss_identity = qi(rt, m, ss, kIID_IUnknown);
                if (n.ss_identity) (void)rt.release(m, n.ss_identity);
                if (hooks_sink && n.ss_identity) n.ss = hooks_sink(m, n.ss_identity);
                if (!n.ss) n.ss = MfStreamSinkDriver::attach(mgr, m, ss, hr);
                // The media sink behind it (one driver per sink).
                GuestAddr ms = 0;
                if (n.ss) {
                    Tmp tt(rt, 8);
                    if (tt.at) {
                        (void)m.write_ptr(tt.at, 0);
                        if (!failed(vcall(rt, m, ss, 7, {tt.at}))) ms = static_cast<GuestAddr>(m.read_ptr(tt.at).value_or(0));
                    }
                }
                (void)rt.release(m, ss);
                if (!n.ss) return fail(hr);
                n.media_sink = ms;
                if (ms) {
                    bool have = false;
                    for (const auto& k : d.sinks) have = have || k->iface() == ms;
                    if (!have) {
                        u32 sh = 0;
                        std::shared_ptr<MfSinkDriver> drv;
                        if (hooks_media_sink) drv = hooks_media_sink(m, ms);
                        if (!drv) drv = MfSinkDriver::attach(mgr, m, ms, sh);
                        if (drv) {
                            d.sinks.push_back(drv);
                            const GuestAddr rs = service_of(rt, m, ms, MF_RATE_CONTROL_SERVICE, IID_IMFRateSupport);
                            if (!rs) p->m_sinks_rate = false;
                            else (void)rt.release(m, rs);
                        }
                    }
                    (void)rt.release(m, ms);
                }
                break;
            }
            default:
                return fail(kMF_E_TOPO_UNSUPPORTED);
        }
    }
    // A stream sink with no current type gets its upstream output's type
    // (the loader never sets one, recorded "cs ... current after Load:
    // NULL"; the session does before the topology is ready: recorded
    // == SAR session / == EVR session "renderer input type" in the full
    // topology before Start, the resampler's / decoder's output type). A
    // sink that has one (a grabber's own) keeps it.
    for (usize i = 0; i < d.nodes.size(); ++i) {
        Impl::Node& n = d.nodes[i];
        if (n.type != static_cast<u32>(MfNodeType::Output) || !n.ss || n.up < 0) continue;
        GuestAddr cur = 0;
        if (!failed(n.ss->current_type(m, cur)) && cur != 0) {
            (void)rt.release(m, cur);
            continue;
        }
        Tmp tt(rt, 8);
        if (!tt.at) return fail(E_OUTOFMEMORY_HR);
        (void)m.write_ptr(tt.at, 0);
        const GuestAddr up_cell = d.nodes[static_cast<usize>(n.up)].cell;
        if (failed(mf_get_topo_node_current_type(mgr, m, up_cell, n.up_port, 1, tt.at))) continue;
        const GuestAddr t = static_cast<GuestAddr>(m.read_ptr(tt.at).value_or(0));
        if (!t) continue;
        const u32 sh = n.ss->set_type(m, t);
        (void)rt.release(m, t);
        if (failed(sh)) return fail(sh);
    }
    // Listeners: every event is re-posted to the serial queue (a borrowed
    // sample gets its own reference for the trip).
    for (usize s = 0; s < d.sources.size(); ++s)
        if (d.sources[s].rs.use_count() == 1) A::connect(*p, s);
    for (usize i = 0; i < d.nodes.size(); ++i)
        if (d.nodes[i].ss && d.nodes[i].ss.use_count() == 1) A::connect_sink(*p, m, i);
    for (usize i = 0; i < d.nodes.size(); ++i) {
        if (!d.nodes[i].mft || !d.nodes[i].mft->is_async()) continue;
        std::weak_ptr<MfSessionPresentation> w = p;
        d.nodes[i].mft->set_listener([w](Marshaler& em, const MftDriverEvent& ev) {
            auto self = w.lock();
            if (!self) return;
            const u32 status = ev.status;
            const bool err = ev.kind == MftDriverEvent::Error;
            A::post(*self, em, [err, status](Marshaler& pm, MfSessionPresentation& me) {
                if (err) A::error(me, pm, status);
                else A::pump(me, pm);
            });
        });
    }
    out = p;
    return S_OK_HR;
}

// ---------------------------------------------------------------------------
// Control
// ---------------------------------------------------------------------------

void MfSessionPresentation::set_clock(Marshaler& m, GuestAddr clock) {
    for (auto& k : m_impl->sinks) (void)k->set_clock(m, clock);
}

GuestAddr MfSessionPresentation::sink_time_source(Marshaler& m) {
    for (auto& k : m_impl->sinks) {
        GuestAddr ts = 0;
        if (!failed(k->time_source(m, ts)) && ts != 0) return ts;
    }
    return 0;
}

void MfSessionPresentation::preroll(Marshaler& m, i64 start, std::function<void(Marshaler&)> done) {
    // Learn IMFMediaSinkPreroll / NotifyPreroll: a media sink whose
    // GetCharacteristics has MEDIASINK_CAN_PREROLL is told the upcoming start
    // time before the clock starts; it requests samples until it has enough
    // and posts MEStreamSinkPrerolled per stream, which "signals that the
    // client can start the presentation clock". MF_TOPONODE_DISABLE_PREROLL
    // on an output node turns it off for that node's sink. (Recorded ==
    // EVR quality values decoder session "qval 1: latency value 0 | clock
    // 0": the EVR, CAN_PREROLL "EVR sink GetCharacteristics -> 0x18", mixes
    // its first frame before the clock runs; the SAR, characteristics 0, is
    // not prerolled.)
    constexpr u32 kMEDIASINK_CAN_PREROLL = 0x10;
    Impl& d = *m_impl;
    d.preroll_done = nullptr;
    for (auto& n : d.nodes) n.preroll_wait = false;
    for (auto& k : d.sinks) {
        u32 chars = 0;
        if (failed(k->characteristics(m, chars)) || !(chars & kMEDIASINK_CAN_PREROLL)) continue;
        bool disabled = false, any = false;
        for (const auto& n : d.nodes)
            if (n.ss && n.media_sink == k->iface()) {
                disabled = disabled || n.no_preroll;
                any = any || !n.eos_placed;
            }
        if (disabled || !any) continue;
        // Marked before the call: the sink's events reach this presentation
        // through its serial queue, after this returns.
        for (auto& n : d.nodes)
            if (n.ss && n.media_sink == k->iface() && !n.eos_placed) n.preroll_wait = true;
        if (failed(k->preroll(m, start)))
            for (auto& n : d.nodes)
                if (n.ss && n.media_sink == k->iface()) n.preroll_wait = false;
    }
    d.preroll_done = std::move(done);
    A::preroll_check(*this, m);
}

u32 MfSessionPresentation::start(Marshaler& m, const Item& position) {
    Impl& d = *m_impl;
    // A restart or seek drops what is queued (Learn IMFMediaSession::Start:
    // a new position flushes the pipeline).
    if (position.vt != kVtEmpty || d.ended_sent) A::flush_queues(*this, m, position.vt != kVtEmpty);
    if (position.vt == kVtI8) {
        i64 at = 0;
        std::memcpy(&at, position.raw.data(), 8);
        for (auto& n : d.nodes) {
            n.trimming = n.ss != nullptr && at > 0;
            n.trim_disc = false;
            n.trim_at = at;
        }
    }
    d.streaming = false;
    d.start_hr = S_OK_HR;
    u32 first = S_OK_HR;
    for (auto& s : d.sources) s.start_pending = true;
    for (auto& s : d.sources) {
        const u32 hr = s.rs->start(m, s.pd, position);
        if (failed(hr)) {
            s.start_pending = false;
            if (!failed(first)) first = hr;
        }
    }
    if (failed(first)) {
        for (auto& s : d.sources) s.start_pending = false;
        return first;
    }
    return S_OK_HR;
}

u32 MfSessionPresentation::start_format(Marshaler& m, const MfGuid& format, const Item& position, i64 trim_at) {
    Impl& d = *m_impl;
    A::flush_queues(*this, m, true);
    for (auto& n : d.nodes) {
        n.trimming = n.ss != nullptr && trim_at > 0;
        n.trim_disc = false;
        n.trim_at = trim_at;
    }
    d.streaming = false;
    d.start_hr = S_OK_HR;
    for (auto& s : d.sources) s.start_pending = true;
    u32 first = S_OK_HR;
    for (auto& s : d.sources) {
        const u32 hr = s.rs->start_format(m, s.pd, format, position);
        if (failed(hr)) {
            s.start_pending = false;
            if (!failed(first)) first = hr;
        }
    }
    if (failed(first)) {
        for (auto& s : d.sources) s.start_pending = false;
        return first;
    }
    return S_OK_HR;
}

void MfSessionPresentation::connect_sources(Marshaler& m) {
    for (usize s = 0; s < m_impl->sources.size(); ++s) A::connect(*this, s);
    for (usize i = 0; i < m_impl->nodes.size(); ++i)
        if (m_impl->nodes[i].ss) A::connect_sink(*this, m, i);
    for (const auto& k : m_impl->sinks) A::connect_media_sink(*this, m, k);
}

std::shared_ptr<MfStreamSinkDriver> MfSessionPresentation::stream_sink_for(GuestAddr identity) const {
    for (const auto& n : m_impl->nodes)
        if (n.ss && n.ss_identity == identity) return n.ss;
    return nullptr;
}

std::shared_ptr<MfSinkDriver> MfSessionPresentation::media_sink_for(GuestAddr media_sink) const {
    for (const auto& k : m_impl->sinks)
        if (k->iface() == media_sink) return k;
    return nullptr;
}

void MfSessionPresentation::take_demand_from(MfSessionPresentation& other) {
    // The sink's requests the other presentation did not answer are this
    // one's now (Learn "Stream Sink Events": each MEStreamSinkRequestSample
    // asks for one sample, whoever feeds the sink).
    if (&other == this) return;
    for (auto& n : m_impl->nodes) {
        if (!n.ss) continue;
        for (auto& o : other.m_impl->nodes)
            if (o.ss == n.ss) {
                n.demand += o.demand;
                o.demand = 0;
            }
    }
}

bool MfSessionPresentation::shares_sink_with(const MfSessionPresentation& other) const {
    for (const auto& a : m_impl->sinks)
        for (const auto& b : other.m_impl->sinks)
            if (a == b) return true;
    return false;
}

std::shared_ptr<MfReaderSource> MfSessionPresentation::reader_for(Marshaler& m, GuestAddr identity) {
    (void)m;
    for (const auto& s : m_impl->sources)
        if (s.identity == identity && s.rs) return s.rs;
    return nullptr;
}

bool MfSessionPresentation::shares_source_with(const MfSessionPresentation& other) const {
    for (const auto& a : m_impl->sources)
        for (const auto& b : other.m_impl->sources)
            if (a.rs && a.rs == b.rs) return true;
    return false;
}

bool MfSessionPresentation::ended_by_segment() const { return m_impl->segment_end; }

std::vector<GuestAddr> MfSessionPresentation::source_cells() const {
    std::vector<GuestAddr> out;
    for (const auto& s : m_impl->sources) out.push_back(s.cell);
    return out;
}

u32 MfSessionPresentation::pause(Marshaler& m) {
    Impl& d = *m_impl;
    u32 first = S_OK_HR;
    for (auto& s : d.sources) {
        const u32 hr = s.rs->pause(m);
        if (failed(hr) && !failed(first)) first = hr;
    }
    for (auto& n : d.nodes) A::rate_support_query(*this, m, n);  // recorded "swa session paused call"
    return first;
}

u32 MfSessionPresentation::stop(Marshaler& m) {
    Impl& d = *m_impl;
    d.streaming = false;
    d.preroll_done = nullptr;
    for (auto& n : d.nodes) n.preroll_wait = false;
    u32 first = S_OK_HR;
    for (auto& s : d.sources) {
        const u32 hr = s.rs->stop(m);
        if (failed(hr) && !failed(first)) first = hr;
    }
    // Before the transforms' flush (mf_transform_protocol.hpp clock_at_stop).
    for (auto& n : d.nodes)
        if (!n.sos_pending) mftproto::clock_at_stop(m_mgr.runtime(), m, n.tclock);  // none after the end's flush
    // The stream sinks are not flushed at Stop (recorded "ps controls after
    // Stop calls: OnClockStop"); the next Start flushes those that streamed.
    A::flush_queues(*this, m, false);
    for (auto& n : d.nodes) n.demand = 0;
    for (auto& n : d.nodes) A::rate_support_query(*this, m, n);  // recorded "swa session stopped call: FLUSH, ... IMFRateSupport"
    return first;
}

void MfSessionPresentation::query_transform_rate_support(Marshaler& m) {
    for (auto& n : m_impl->nodes) A::rate_support_query(*this, m, n);
}

u32 MfSessionPresentation::set_rate(Marshaler& m, bool thin, float rate) {
    MfRuntime& rt = m_mgr.runtime();
    for (auto& s : m_impl->sources) {
        const GuestAddr rc = service_of(rt, m, s.cell, MF_RATE_CONTROL_SERVICE, IID_IMFRateControl);
        if (!rc) continue;
        const u32 hr = vcall(rt, m, rc, kRcSetRate, {thin ? 1u : 0u, float_bits(rate)});
        (void)rt.release(m, rc);
        if (failed(hr)) return hr;
    }
    // Recorded "== EVR quality values decoder session" (x64 == x86): each
    // session rate change reaches the transform's IMFRateControl ("swq
    // session rate 2 call: GS GetService(MF_RATE_CONTROL_SERVICE,
    // IID_IMFRateControl) 00000000, RC SetRate(0,2)"; "rate thin 2": SetRate(1,2);
    // "rate 1": SetRate(0,1)), asked again each time (mf_transform_protocol.hpp
    // set_transform_rate; its answer changes nothing).
    for (auto& n : m_impl->nodes)
        if (n.mft) mftproto::set_transform_rate(rt, m, n.object, MF_RATE_CONTROL_SERVICE, IID_IMFRateControl, thin, rate);
    return S_OK_HR;
}

bool MfSessionPresentation::sources_ended() const { return m_impl->sources_ended_sent; }

std::string MfSessionPresentation::debug_state() const {
    const Impl& d = *m_impl;
    std::string out = "streaming=" + std::to_string(d.streaming) + " ended=" + std::to_string(d.ended_sent) +
                      " sources_ended=" + std::to_string(d.sources_ended_sent);
    for (usize i = 0; i < d.nodes.size(); ++i) {
        const auto& n = d.nodes[i];
        out += "\n node " + std::to_string(i) + " type " + std::to_string(n.type) + " ready=" + std::to_string(n.ready.size()) +
               " outstanding=" + std::to_string(n.outstanding) + " eos=" + std::to_string(n.eos) + " in_eos=" +
               std::to_string(n.in_eos) + " drained=" + std::to_string(n.drained) + " demand=" + std::to_string(n.demand) +
               " eos_placed=" + std::to_string(n.eos_placed) + " marker_back=" + std::to_string(n.marker_back) +
               " stash=" + std::to_string(n.stash != 0);
    }
    return out;
}

u32 MfSessionPresentation::validate_types(Marshaler& m) {
    // A topology given as full (NORESOLUTION) must already connect: each
    // stream sink accepts what its upstream node outputs (Learn
    // MFSESSION_SETTOPOLOGY_NORESOLUTION: the topology must be fully
    // resolved; recorded "noresolution partial ... MF_TOPOSTATUS_READY
    // 80004005").
    Impl& d = *m_impl;
    MfRuntime& rt = m_mgr.runtime();
    for (auto& n : d.nodes) {
        if (n.type != static_cast<u32>(MfNodeType::Output) || !n.ss) continue;
        if (n.up < 0) return E_FAIL_HR;
        const Impl::Node& up = d.nodes[static_cast<usize>(n.up)];
        Tmp t(rt, 8);
        if (!t.at) return E_OUTOFMEMORY_HR;
        (void)m.write_ptr(t.at, 0);
        if (failed(mf_get_topo_node_current_type(m_mgr, m, up.cell, n.up_port, 1, t.at))) return E_FAIL_HR;
        const GuestAddr type = static_cast<GuestAddr>(m.read_ptr(t.at).value_or(0));
        const u32 hr = n.ss->is_type_supported(m, type, nullptr);
        if (type) (void)rt.release(m, type);
        if (failed(hr)) return E_FAIL_HR;
    }
    return S_OK_HR;
}

/// One component's limit: IMFRateSupport::GetSlowestRate / GetFastestRate.
static u32 component_limit(MfRuntime& rt, Marshaler& m, GuestAddr rs, u32 direction, bool thin, bool fastest, float& out) {
    // A direction a component cannot play has no slowest rate either
    // (recorded "v.mp4 running rate reverse thin=0: slowest -> c00d36d2"
    // although the H.264 decoder's own GetSlowestRate answers S_OK there).
    if (!fastest) {
        float f = 0.0f;
        if (const u32 hr = component_limit(rt, m, rs, direction, thin, true, f); failed(hr)) return hr;
    }
    Tmp t(rt, 8);
    if (!t.at) return E_OUTOFMEMORY_HR;
    (void)m.write_u32(t.at, 0);
    const u32 hr = vcall(rt, m, rs, fastest ? kRsFastest : kRsSlowest, {direction, thin ? 1u : 0u, t.at});
    if (failed(hr)) return hr;
    const u32 bits = m.read_u32(t.at).value_or(0);
    std::memcpy(&out, &bits, 4);
    return S_OK_HR;
}

void MfSessionPresentation::query_quality(Marshaler& m) {
    // mf_transform_protocol.hpp, after the rate caps: GetService(
    // MF_RATE_CONTROL_SERVICE, IMFRateControl), then the quality protocol.
    MfRuntime& rt = m_mgr.runtime();
    for (auto& n : m_impl->nodes) {
        if (!n.mft) continue;
        mftproto::set_transform_rate(rt, m, n.object, MF_RATE_CONTROL_SERVICE, IID_IMFRateControl, false, 1.0f);
        if (n.qa) (void)rt.release(m, n.qa);
        n.qa = mftproto::quality_advise(rt, m, n.object, &n.qa2);
    }
}

u32 MfSessionPresentation::rate_limit(Marshaler& m, u32 direction, bool thin, bool fastest, float& out, bool with_sinks) {
    // Learn "How to Determine Supported Rates": the session's range is the
    // intersection of the source's, each transform's and each sink's.
    // Recorded (mf_m6_session_probe "== Session rate components" and
    // "== Session rates"): the H.264 decoder answers IMFRateSupport (3.0 /
    // 128 / -128, no reverse unthinned) and its limits are the session's
    // with a video stream; the AAC / MP3 decoders, the converters and the
    // video processor answer none, and a session over them alone takes the
    // source's limits forward and thinned reverse, but refuses unthinned
    // reverse (MF_E_REVERSE_UNSUPPORTED, "a.m4a running rate reverse
    // thin=0: ... c00d36d2"). The sinks without IMFRateSupport leave the
    // range alone here and take RATE_FORWARD / RATE_REVERSE out of the
    // capabilities (recorded custom sink caps).
    MfRuntime& rt = m_mgr.runtime();
    Impl& d = *m_impl;
    float best = 0.0f;
    bool have = false;
    auto take = [&](float v) {
        if (!have) {
            best = v;
            have = true;
            return;
        }
        if (fastest) best = std::fabs(v) < std::fabs(best) ? v : best;
        else best = std::fabs(v) > std::fabs(best) ? v : best;
    };
    for (auto& s : d.sources) {
        const GuestAddr rs = service_of(rt, m, s.cell, MF_RATE_CONTROL_SERVICE, IID_IMFRateSupport);
        if (!rs) return kMF_E_REVERSE_UNSUPPORTED;
        float v = 0.0f;
        const u32 hr = component_limit(rt, m, rs, direction, thin, fastest, v);
        (void)rt.release(m, rs);
        if (failed(hr)) return hr;
        take(v);
    }
    for (auto& n : d.nodes) {
        if (!n.mft) continue;
        const GuestAddr rs = service_of(rt, m, n.object, MF_RATE_CONTROL_SERVICE, IID_IMFRateSupport);
        if (!rs) {
            if (direction == 1 && !thin) return kMF_E_REVERSE_UNSUPPORTED;
            continue;
        }
        float v = 0.0f;
        const u32 hr = component_limit(rt, m, rs, direction, thin, fastest, v);
        (void)rt.release(m, rs);
        if (failed(hr)) return hr;
        take(v);
    }
    for (auto& k : d.sinks) {
        if (!with_sinks) break;
        const GuestAddr rs = service_of(rt, m, k->iface(), MF_RATE_CONTROL_SERVICE, IID_IMFRateSupport);
        if (!rs) continue;
        float v = 0.0f;
        const u32 hr = component_limit(rt, m, rs, direction, thin, fastest, v);
        (void)rt.release(m, rs);
        if (failed(hr)) return hr;
        take(v);
    }
    if (!have) return with_sinks ? kMF_E_UNSUPPORTED_RATE : S_OK_HR;
    out = best;
    return S_OK_HR;
}

void MfSessionPresentation::sink_rate_pair(Marshaler& m, bool& forward, bool& reverse) {
    // Recorded == EVR rate phases: every evaluation is this pair, thinned,
    // never GetSlowestRate / IsRateSupported or unthinned.
    MfRuntime& rt = m_mgr.runtime();
    forward = reverse = true;
    for (auto& k : m_impl->sinks) {
        const GuestAddr rs = service_of(rt, m, k->iface(), MF_RATE_CONTROL_SERVICE, IID_IMFRateSupport);
        if (!rs) continue;
        Tmp t(rt, 8);
        for (u32 dir = 0; dir < 2; ++dir) {
            if (t.at) (void)m.write_u32(t.at, 0);
            const u32 hr = t.at ? vcall(rt, m, rs, kRsFastest, {dir, 1u, t.at}) : E_OUTOFMEMORY_HR;
            if (failed(hr)) (dir == 0 ? forward : reverse) = false;
        }
        (void)rt.release(m, rs);
    }
}

u32 MfSessionPresentation::is_rate_supported(Marshaler& m, bool thin, float rate, bool sink_nearest) {
    // Each component's IMFRateSupport::IsRateSupported, the first refusal
    // wins (recorded "v.mp4 running IsRateSupported(0, -1.000) -> c00d36d0":
    // the H.264 decoder's answer, where av.mp4's AAC decoder, which answers
    // no IMFRateSupport, gives c00d36d2 first).
    MfRuntime& rt = m_mgr.runtime();
    Impl& d = *m_impl;
    auto ask = [&](GuestAddr rs) -> u32 {
        Tmp t(rt, 8);
        if (!t.at) return E_OUTOFMEMORY_HR;
        (void)m.write_u32(t.at, float_bits(rate));
        return vcall(rt, m, rs, 5, {thin ? 1u : 0u, float_bits(rate), t.at});
    };
    for (auto& s : d.sources) {
        const GuestAddr rs = service_of(rt, m, s.cell, MF_RATE_CONTROL_SERVICE, IID_IMFRateSupport);
        if (!rs) return kMF_E_UNSUPPORTED_RATE;
        const u32 hr = ask(rs);
        (void)rt.release(m, rs);
        if (failed(hr)) return hr;
    }
    for (auto& n : d.nodes) {
        if (!n.mft) continue;
        const GuestAddr rs = service_of(rt, m, n.object, MF_RATE_CONTROL_SERVICE, IID_IMFRateSupport);
        if (!rs) {
            if (rate < 0.0f && !thin) return kMF_E_REVERSE_UNSUPPORTED;
            continue;
        }
        const u32 hr = ask(rs);
        (void)rt.release(m, rs);
        if (failed(hr)) return hr;
    }
    for (auto& k : d.sinks) {
        // The session's SetRate(1) asks no sink (recorded == EVR rate
        // phases "after stopped SetRate(1)": the rate evaluation alone).
        if (!sink_nearest && rate == 1.0f) break;
        const GuestAddr rs = service_of(rt, m, k->iface(), MF_RATE_CONTROL_SERVICE, IID_IMFRateSupport);
        if (!rs) continue;
        const u32 hr = sink_nearest ? ask(rs) : vcall(rt, m, rs, 5, {thin ? 1u : 0u, float_bits(rate), 0u});
        (void)rt.release(m, rs);
        if (failed(hr)) return hr;
    }
    return S_OK_HR;
}

bool MfSessionPresentation::update_node_attribute(u64 node_id, const MfAttributeStore::Item& item) {
    for (auto& n : m_impl->nodes) {
        if (n.id != node_id) continue;
        if (item.key == MF_TOPONODE_MEDIASTOP && item.vt == kVtUi8 &&
            n.type == static_cast<u32>(MfNodeType::SourceStream))
            n.media_stop = static_cast<i64>(item.u64v);
        return true;
    }
    return false;
}

bool MfSessionPresentation::names_work_queue(u32 id) const {
    for (const auto& v : m_impl->view.nodes) {
        const auto w = view_attr(v, MF_TOPONODE_WORKQUEUE_ID);
        if (w && w->vt == kVtUi4 && w->u32v == id) return true;
    }
    return false;
}

u32 MfSessionPresentation::get_service(Marshaler& m, const MfGuid& svc, const MfGuid& iid, GuestAddr out) {
    // The transforms are asked before the sinks (recorded "swa session
    // display control call: QI IID_IMFGetService yes, GS
    // GetService(MR_VIDEO_RENDER_SERVICE,IID_IMFVideoDisplayControl)
    // c00d36ba", then the EVR answered). Transforms against sources: no
    // recorded case answers both.
    for (auto& n : m_impl->nodes) {
        if (!n.mft) continue;
        if (const GuestAddr x = service_of(m_mgr.runtime(), m, n.object, svc, iid))
            return m.write_ptr(out, x).is_ok() ? S_OK_HR : E_POINTER_HR;
    }
    for (auto& k : m_impl->sinks) {
        const u32 hr = k->get_service(m, svc, iid, out);
        if (!failed(hr)) return hr;
    }
    MfRuntime& rt = m_mgr.runtime();
    for (auto& s : m_impl->sources) {
        const GuestAddr x = service_of(rt, m, s.cell, svc, iid);
        if (x) return m.write_ptr(out, x).is_ok() ? S_OK_HR : E_POINTER_HR;
    }
    return kMF_E_UNSUPPORTED_SERVICE;
}

void MfSessionPresentation::add_activated_sink(Marshaler& m, GuestAddr media_sink) {
    m_mgr.runtime().add_ref(m, media_sink);
    m_impl->activated.push_back(media_sink);
}

void MfSessionPresentation::shutdown_activated_sinks(Marshaler& m) {
    std::vector<GuestAddr> list;
    list.swap(m_impl->activated);
    MfRuntime& rt = m_mgr.runtime();
    for (GuestAddr ms : list) {
        (void)vcall(rt, m, ms, 11, {});  // IMFMediaSink::Shutdown
        (void)rt.release(m, ms);
    }
}

void MfSessionPresentation::shutdown_sinks(Marshaler& m) {
    for (auto& k : m_impl->sinks) (void)k->shutdown(m);
    // The activated ones are among them; nothing is shut down twice.
    MfRuntime& rt = m_mgr.runtime();
    for (GuestAddr ms : m_impl->activated) (void)rt.release(m, ms);
    m_impl->activated.clear();
}

void MfSessionPresentation::release(Marshaler& m) {
    Impl& d = *m_impl;
    if (d.released) return;
    d.released = true;
    d.preroll_done = nullptr;
    d.streaming = false;
    MfRuntime& rt = m_mgr.runtime();
    for (auto& n : d.nodes) {
        for (GuestAddr s : n.ready) (void)rt.release(m, s);
        n.ready.clear();
        for (auto& q : n.tee_q) {
            for (GuestAddr s : q) (void)rt.release(m, s);
            q.clear();
        }
        if (n.stash) (void)rt.release(m, n.stash);
        n.stash = 0;
        if (n.held) (void)rt.release(m, n.held);
        n.held = 0;
        if (n.allocator) (void)rt.release(m, n.allocator);
        n.allocator = 0;
        if (n.in_attrs) (void)rt.release(m, n.in_attrs);
        n.in_attrs = 0;
        n.in_attrs_owed = false;
        if (n.ss && n.ss.use_count() == 1) n.ss->detach(m);  // the last holder detaches a shared driver
        n.ss.reset();
        if (n.mft) {
            // No NOTIFY_END_STREAMING (mf_transform_protocol.hpp: the
            // recorded close calls are these).
            A::rate_support_query(*this, m, n);
            mftproto::query_recorded(rt, m, n.object, {mftproto::kIidPipeline506d9f5c});
            if (n.qa) (void)rt.release(m, n.qa);
            n.qa = 0;
            n.qa2 = false;
            if (n.tclock) (void)rt.release(m, n.tclock);
            n.tclock = 0;
            {
                Tmp a(rt, 8);
                if (a.at) {
                    (void)m.write_ptr(a.at, 0);
                    if (!failed(vcall(rt, m, n.object, kMftGetAttributes, {a.at})))
                        if (const GuestAddr at = static_cast<GuestAddr>(m.read_ptr(a.at).value_or(0))) (void)rt.release(m, at);
                }
            }
            n.mft->shutdown(m);
        }
        n.mft.reset();
    }
    for (auto& k : d.sinks)
        if (k.use_count() == 1) k->detach(m);
    d.sinks.clear();
    for (auto& s : d.sources) {
        // A reader another presentation still plays (the sequencer's next
        // segment) stays attached; the last holder detaches it.
        if (s.rs && s.rs.use_count() == 1) s.rs->detach(m);
        s.rs.reset();
        if (s.pd) (void)rt.release(m, s.pd);
        if (s.cell) (void)rt.release(m, s.cell);
    }
    d.sources.clear();
    for (GuestAddr ms : d.activated) (void)rt.release(m, ms);
    d.activated.clear();
    d.view.release(rt, m);
    d.nodes.clear();
    if (m_full) (void)rt.release(m, m_full);
    m_full = 0;
}

}  // namespace vitreo::winapi::mf
