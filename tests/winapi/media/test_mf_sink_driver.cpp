// The stream-sink base (requests, rendering at presentation time, markers,
// flush, shutdown, the type handler) and the media / stream sink drivers over
// Vitreo and guest sinks. Expected values come from
// mf_m6_session_probe{64,32}.expected, == Grabber (the grabber is the one
// Vitreo stream sink the recording drives standalone; the base carries its
// rules) and from Learn IMFStreamSink / IMFMediaSink where the recording is
// silent (cited per test).
#include "mf_platform_fixture.hpp"
#include "mf_oracle_replay.hpp"

#include "winapi/media/mf/mf_clock.hpp"
#include "winapi/media/mf/mf_session_guids.hpp"
#include "winapi/media/mf/mf_sink_driver.hpp"
#include "winapi/media/mf/mf_stream_sink_base.hpp"
#include "winapi/media/mfplat/mf_attributes.hpp"
#include "winapi/media/mfplat/mf_events.hpp"
#include "winapi/media/mfplat/mf_guids.hpp"
#include "winapi/media/mfplat/mf_samples.hpp"

#include <algorithm>
#include <map>
#include <string>
#include <thread>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;

namespace {

namespace ms = vitreo::winapi::mfsession;
using namespace vitreo::winapi::mfguid;
constexpr i64 kCurrentPos = static_cast<i64>(ms::kPRESENTATION_CURRENT_POSITION);
constexpr u32 kNoWait = 1;  // MF_EVENT_FLAG_NO_WAIT
constexpr u32 E_ABORT_HR = 0x80004004u;
// IMFStreamSink slots (mfidl.h).
enum : u32 { GetEvent = 3, BeginGetEvent, EndGetEvent, QueueEvent, GetMediaSink, GetIdentifier, GetMediaTypeHandler,
             ProcessSample, PlaceMarker, Flush };
// IMFMediaTypeHandler slots.
enum : u32 { IsMediaTypeSupported = 3, GetMediaTypeCount, GetMediaTypeByIndex, SetCurrentMediaType,
             GetCurrentMediaType, GetMajorType };

class TestSink final : public MfStreamSinkBase {
public:
    using MfStreamSinkBase::MfStreamSinkBase;
    std::mutex mu;
    std::vector<i64> rendered;
    std::vector<std::thread::id> threads;
    std::vector<std::string> notes;

protected:
    void on_sample(Marshaler&, GuestAddr, i64 time) override {
        std::lock_guard<std::mutex> lock(mu);
        rendered.push_back(time);
        threads.push_back(std::this_thread::get_id());
    }
    void on_clock(Marshaler&, ClockNote note, i64, i64, float) override {
        std::lock_guard<std::mutex> lock(mu);
        notes.push_back(std::to_string(static_cast<u32>(note)));
    }
};

class MfSinkDriverTest : public MfPlatformFixture {
protected:
    void SetUp() override {
        MfPlatformFixture::SetUp();
        rec = Recording::load("mf_m6_session_probe", is64 ? 64 : 32);
    }
    void TearDown() override {
        for (auto& s : sinks) s->shutdown(marshaler);
        sinks.clear();
        MfPlatformFixture::TearDown();
    }

    // ---- objects ------------------------------------------------------------
    GuestAddr pcm_type(u32 rate) {
        auto t = std::make_shared<MfMediaTypeObject>(mgr.runtime());
        const GuestAddr cell = mgr.table().create(marshaler, t, MfIface::MediaType);
        t->attrs.set_guid(marshaler, MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        t->attrs.set_guid(marshaler, MF_MT_SUBTYPE, MFAudioFormat_PCM);
        t->attrs.set_u32(marshaler, MF_MT_AUDIO_SAMPLES_PER_SECOND, rate);
        t->attrs.set_u32(marshaler, MF_MT_AUDIO_NUM_CHANNELS, 2);
        t->attrs.set_u32(marshaler, MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        t->attrs.set_u32(marshaler, MF_MT_AUDIO_BLOCK_ALIGNMENT, 4);
        t->attrs.set_u32(marshaler, MF_MT_AUDIO_AVG_BYTES_PER_SECOND, rate * 4);
        t->attrs.set_u32(marshaler, MF_MT_ALL_SAMPLES_INDEPENDENT, 1);
        return cell;
    }
    /// A grabber-policy sink (the recorded rules) with @p current.
    std::shared_ptr<TestSink> make_sink(GuestAddr& cell, MfStreamSinkBase::Policy p = grabber_policy(),
                                        GuestAddr current = 0) {
        auto s = std::make_shared<TestSink>(mgr, 0, p);
        cell = mgr.table().create(marshaler, s, MfIface::StreamSink);
        EXPECT_EQ(s->init(marshaler, 0, current ? current : pcm_type(44100), {}), S_OK_HR);
        sinks.push_back(s);
        return s;
    }
    static MfStreamSinkBase::Policy grabber_policy() {
        MfStreamSinkBase::Policy p;
        p.abort_markers_on_flush = false;  // recorded "after Flush events: none"
        p.drop_unless_running = true;      // recorded "clock stopped order: none"
        return p;
    }
    GuestAddr sample(i64 time, bool with_time = true) {
        const GuestAddr out = out_ptr();
        EXPECT_EQ(mgr.samples().create(marshaler, out), S_OK_HR);
        const GuestAddr s = static_cast<GuestAddr>(rd_ptr(out));
        if (with_time) mgr.table().find_as<MfSampleObject>(s)->set_sample_time(time);
        return s;
    }
    /// A running presentation clock over the system time source.
    GuestAddr running_clock() {
        GuestAddr out = out_ptr();
        EXPECT_EQ(mf_create_presentation_clock(mgr, marshaler, out), S_OK_HR);
        const GuestAddr c = static_cast<GuestAddr>(rd_ptr(out));
        out = out_ptr();
        EXPECT_EQ(mf_create_system_time_source(mgr, marshaler, out), S_OK_HR);
        const GuestAddr ts = static_cast<GuestAddr>(rd_ptr(out));
        auto clock = mgr.table().find_as<MfPresentationClockObject>(c);
        EXPECT_EQ(clock->host_set_time_source(marshaler, ts), S_OK_HR);
        EXPECT_EQ(clock->host_start(marshaler, 0), S_OK_HR);
        clocks.push_back(c);
        return c;
    }
    i64 clock_now(GuestAddr c) {
        i64 t = 0;
        EXPECT_EQ(mgr.table().find_as<MfPresentationClockObject>(c)->host_time(marshaler, t), S_OK_HR);
        return t;
    }

    // ---- events --------------------------------------------------------------
    std::string event_text(GuestAddr ev) {
        auto e = mgr.table().find_as<MfMediaEventObject>(ev);
        if (!e) return "?";
        static const std::map<u32, std::string> names = {
            {ms::kMEStreamSinkStarted, "MEStreamSinkStarted"}, {ms::kMEStreamSinkStopped, "MEStreamSinkStopped"},
            {ms::kMEStreamSinkPaused, "MEStreamSinkPaused"}, {ms::kMEStreamSinkRateChanged, "MEStreamSinkRateChanged"},
            {ms::kMEStreamSinkRequestSample, "MEStreamSinkRequestSample"}, {ms::kMEStreamSinkMarker, "MEStreamSinkMarker"}};
        auto it = names.find(e->type());
        std::string s = it == names.end() ? std::to_string(e->type()) : it->second;
        char b[64];
        if (e->type() == ms::kMEStreamSinkMarker) {
            const auto& v = e->value();
            std::snprintf(b, sizeof b, "(%08x,%s=%u)", e->status(), v.vt == kVtUi4 ? "VT_UI4" : v.vt == kVtEmpty ? "VT_EMPTY" : "?",
                          v.vt == kVtUi4 ? v.u32v : 0u);
            s += b;
        } else if (e->status() != 0) {
            std::snprintf(b, sizeof b, "(%08x)", e->status());
            s += b;
        }
        return s;
    }
    /// The probe's stream_events_row: every event GetEvent(NO_WAIT) gives.
    std::string drain(GuestAddr ss) {
        std::string out;
        for (int i = 0; i < 64; ++i) {
            const GuestAddr p = out_ptr();
            if (hr(MfIface::StreamSink, ss, GetEvent, {kNoWait, p}) != S_OK_HR) break;
            const GuestAddr ev = static_cast<GuestAddr>(rd_ptr(p));
            if (!out.empty()) out += ",";
            out += event_text(ev);
            (void)mgr.table().release(marshaler, ev);
        }
        return out.empty() ? "none" : out;
    }
    int count_requests(GuestAddr ss) {
        int n = 0;
        const std::string all = drain(ss);
        for (usize p = all.find("MEStreamSinkRequestSample"); p != std::string::npos;
             p = all.find("MEStreamSinkRequestSample", p + 1))
            ++n;
        return n;
    }
    void settle(const std::shared_ptr<TestSink>& s) {
        EXPECT_TRUE(eventually([&] { return s->idle(); }));
    }
    std::string ev(const std::string& name) {
        const std::string key = name + " events: ";
        for (const auto& l : rec.section("Grabber"))
            if (l.rfind(key, 0) == 0) return l.substr(key.size());
        ADD_FAILURE() << "no recorded '" << key << "'";
        return {};
    }
    i64 recorded_count(const std::string& name) { return std::stoll(rec.row(name, "Grabber").rest); }

    Recording rec;
    std::vector<std::shared_ptr<TestSink>> sinks;
    std::vector<GuestAddr> clocks;
};

// ---------------------------------------------------------------------------

TEST_P(MfSinkDriverTest, RequestAccountingRowsReplay) {
    using N = MfStreamSinkBase::ClockNote;
    // tools/oracle_probe/mf_m6_sink_sections.c request_case(): pre 0..5.
    const char* tags[] = {"idle", "one rendered", "one queued", "one flushed", "five rendered", "paused sample"};
    for (int pre = 0; pre < 6; ++pre) {
        const std::string tag = tags[pre];
        GuestAddr ss = 0;
        auto s = make_sink(ss);
        const GuestAddr c = running_clock();
        s->set_clock(marshaler, c);
        s->clock_event(marshaler, N::Start, 0, 0, 1.0f);
        settle(s);
        const int at_start = count_requests(ss);
        if (pre == 0) EXPECT_EQ(at_start, recorded_count(tag + " requests at Start")) << tag;
        const i64 now = clock_now(c);
        switch (pre) {
            case 1: EXPECT_EQ(hr(MfIface::StreamSink, ss, ProcessSample, {sample(0)}), S_OK_HR); break;
            case 2: EXPECT_EQ(hr(MfIface::StreamSink, ss, ProcessSample, {sample(now + 50000000)}), S_OK_HR); break;
            case 3:
                EXPECT_EQ(hr(MfIface::StreamSink, ss, ProcessSample, {sample(now + 50000000)}), S_OK_HR);
                EXPECT_EQ(hr(MfIface::StreamSink, ss, Flush), S_OK_HR);
                break;
            case 4:
                // The probe's five samples arrived before the first rendered:
                // each lowers R first, then each render posts one while R < 4.
                for (int k = 0; k < 5; ++k)
                    EXPECT_EQ(hr(MfIface::StreamSink, ss, ProcessSample, {sample(now + 1000000)}), S_OK_HR);
                EXPECT_TRUE(eventually([&] {
                    std::lock_guard<std::mutex> lock(s->mu);
                    return s->rendered.size() == 5;
                }));
                break;
            default: break;
        }
        settle(s);
        const int before_pause = count_requests(ss);
        EXPECT_EQ(before_pause, recorded_count(tag + " requests before Pause")) << tag;
        s->clock_event(marshaler, N::Pause, 0, 0, 1.0f);
        settle(s);
        EXPECT_EQ(count_requests(ss), recorded_count(tag + " requests at Pause")) << tag;
        if (pre == 5) {
            EXPECT_EQ(hr(MfIface::StreamSink, ss, ProcessSample, {sample(0)}), S_OK_HR);
            settle(s);
            EXPECT_EQ(count_requests(ss), recorded_count(tag + " requests after a paused sample")) << tag;
        }
        s->clock_event(marshaler, N::Start, 0, kCurrentPos, 1.0f);
        settle(s);
        EXPECT_EQ(count_requests(ss), recorded_count(tag + " requests at restart")) << tag;
        s->clock_event(marshaler, N::Stop, 0, 0, 1.0f);
        settle(s);
        EXPECT_EQ(count_requests(ss), recorded_count(tag + " requests at Stop")) << tag;
        s->clock_event(marshaler, N::Start, 0, 0, 1.0f);
        settle(s);
        EXPECT_EQ(count_requests(ss), recorded_count(tag + " requests at Start after Stop")) << tag;
        s->clock_event(marshaler, N::Start, 0, 0, 1.0f);
        settle(s);
        EXPECT_EQ(count_requests(ss), recorded_count(tag + " requests at Start while running")) << tag;
    }
}

TEST_P(MfSinkDriverTest, StartEventsAndSampleRules) {
    using N = MfStreamSinkBase::ClockNote;
    GuestAddr ss = 0;
    auto s = make_sink(ss);
    EXPECT_EQ(drain(ss), ev("after create"));
    // mf_m6_session_probe: "no clock ProcessSample -> 00000000", "no clock order: none".
    EXPECT_EQ(hr(MfIface::StreamSink, ss, ProcessSample, {sample(0)}), rec.row("no clock ProcessSample", "Grabber").hr);
    settle(s);
    EXPECT_TRUE(s->rendered.empty());
    EXPECT_EQ(drain(ss), ev("after no-clock sample"));
    const GuestAddr c = running_clock();
    s->set_clock(marshaler, c);
    s->clock_event(marshaler, N::Start, 0, 0, 1.0f);
    EXPECT_EQ(drain(ss), ev("after Start"));
    EXPECT_EQ(hr(MfIface::StreamSink, ss, ProcessSample, {sample(0)}), rec.row("running t=0 ProcessSample", "Grabber").hr);
    settle(s);
    ASSERT_EQ(s->rendered.size(), 1u);
    // "callback thread: other" (a work-queue guest thread).
    EXPECT_NE(s->threads[0], std::this_thread::get_id());
    EXPECT_TRUE(is_guest_worker(s->threads[0]));
    EXPECT_EQ(count_requests(ss), recorded_count("requests after one sample"));
    // "no time ProcessSample -> c00d36c8"; "ProcessSample(NULL)" -> E_POINTER.
    EXPECT_EQ(hr(MfIface::StreamSink, ss, ProcessSample, {sample(0, false)}), rec.row("no time ProcessSample", "Grabber").hr);
    EXPECT_EQ(hr(MfIface::StreamSink, ss, ProcessSample, {0}), rec.row("stream sink ProcessSample after Shutdown", "Grabber").hr);
    // A future sample renders at its time ("future sample on time (within 10 ms): yes").
    const i64 due = clock_now(c) + 2000000;
    EXPECT_EQ(hr(MfIface::StreamSink, ss, ProcessSample, {sample(due)}), S_OK_HR);
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    EXPECT_EQ(s->rendered.size(), 1u);
    ASSERT_TRUE(eventually([&] {
        std::lock_guard<std::mutex> lock(s->mu);
        return s->rendered.size() == 2;
    }));
    EXPECT_GE(clock_now(c), due - 100000);
    settle(s);
    EXPECT_EQ(count_requests(ss), recorded_count("requests after future sample"));
    s->clock_event(marshaler, N::Pause, 0, 0, 1.0f);
    EXPECT_EQ(drain(ss), ev("after Pause"));
    EXPECT_EQ(hr(MfIface::StreamSink, ss, ProcessSample, {sample(0)}), S_OK_HR);
    EXPECT_EQ(drain(ss), ev("after paused sample"));
    s->clock_event(marshaler, N::Rate, 0, 0, 2.0f);
    EXPECT_EQ(drain(ss), ev("after SetRate"));
    s->clock_event(marshaler, N::Stop, 0, 0, 1.0f);
    EXPECT_EQ(drain(ss), ev("after Stop"));
    EXPECT_EQ(s->notes, (std::vector<std::string>{"3", "5", "7", "4"}));
}

TEST_P(MfSinkDriverTest, MarkersQueueBehindSamples) {
    using N = MfStreamSinkBase::ClockNote;
    GuestAddr ss = 0;
    auto s = make_sink(ss);
    const GuestAddr c = running_clock();
    s->set_clock(marshaler, c);
    s->clock_event(marshaler, N::Start, 0, 0, 1.0f);
    (void)drain(ss);
    const i64 due = clock_now(c) + 3000000;
    EXPECT_EQ(hr(MfIface::StreamSink, ss, ProcessSample, {sample(due)}), S_OK_HR);
    const GuestAddr ctx = alloc(24);
    auto put_ctx = [&](u32 v) {
        fill(ctx, 24, 0);
        EXPECT_TRUE(memory.write_u32(ctx, kVtUi4).is_ok());
        EXPECT_TRUE(memory.write_u32(ctx + 8, v).is_ok());
    };
    const GuestAddr tick = alloc(24);
    fill(tick, 24, 0);
    EXPECT_TRUE(memory.write_u32(tick, kVtI8).is_ok());
    EXPECT_TRUE(memory.write_u64(tick + 8, static_cast<u64>(due + 1000000)).is_ok());
    put_ctx(11);
    EXPECT_EQ(hr(MfIface::StreamSink, ss, PlaceMarker, {ms::kMFSTREAMSINK_MARKER_DEFAULT, 0, ctx}),
              rec.row("PlaceMarker(DEFAULT)", "Grabber").hr);
    EXPECT_EQ(drain(ss), ev("after DEFAULT marker with a pending sample"));
    put_ctx(12);
    EXPECT_EQ(hr(MfIface::StreamSink, ss, PlaceMarker, {ms::kMFSTREAMSINK_MARKER_ENDOFSEGMENT, 0, ctx}),
              rec.row("PlaceMarker(ENDOFSEGMENT)", "Grabber").hr);
    put_ctx(13);
    EXPECT_EQ(hr(MfIface::StreamSink, ss, PlaceMarker, {ms::kMFSTREAMSINK_MARKER_TICK, tick, ctx}),
              rec.row("PlaceMarker(TICK)", "Grabber").hr);
    put_ctx(14);
    EXPECT_EQ(hr(MfIface::StreamSink, ss, PlaceMarker, {ms::kMFSTREAMSINK_MARKER_EVENT, 0, ctx}),
              rec.row("PlaceMarker(EVENT, NULL value)", "Grabber").hr);
    EXPECT_EQ(hr(MfIface::StreamSink, ss, PlaceMarker, {99, 0, 0}), rec.row("PlaceMarker(99)", "Grabber").hr);
    EXPECT_EQ(drain(ss), ev("markers before the pending sample's time"));
    ASSERT_TRUE(eventually([&] {
        std::lock_guard<std::mutex> lock(s->mu);
        return s->rendered.size() == 1;
    }));
    settle(s);
    EXPECT_EQ(drain(ss), ev("markers after the pending sample's time"));
    // Flush drops the queued sample and marker; the grabber posts nothing
    // ("after Flush events: none", "pending B delivered after Flush: no").
    EXPECT_EQ(hr(MfIface::StreamSink, ss, ProcessSample, {sample(clock_now(c) + 30000000)}), S_OK_HR);
    put_ctx(21);
    EXPECT_EQ(hr(MfIface::StreamSink, ss, PlaceMarker, {ms::kMFSTREAMSINK_MARKER_DEFAULT, 0, ctx}), S_OK_HR);
    EXPECT_EQ(hr(MfIface::StreamSink, ss, Flush), rec.row("Flush with a pending sample and marker", "Grabber").hr);
    EXPECT_EQ(drain(ss), ev("after Flush"));
    EXPECT_EQ(s->rendered.size(), 1u);
}

TEST_P(MfSinkDriverTest, FlushAbortsMarkersByDefault) {
    // Learn IMFStreamSink::PlaceMarker: "If the stream sink is flushed ...
    // the stream sink sends the MEStreamSinkMarker event with the status
    // E_ABORT" - the default policy (the grabber's recorded rule is none).
    using N = MfStreamSinkBase::ClockNote;
    GuestAddr ss = 0;
    auto s = make_sink(ss, MfStreamSinkBase::Policy{});
    const GuestAddr c = running_clock();
    s->set_clock(marshaler, c);
    s->clock_event(marshaler, N::Start, 0, 0, 1.0f);
    (void)drain(ss);
    EXPECT_EQ(hr(MfIface::StreamSink, ss, ProcessSample, {sample(clock_now(c) + 30000000)}), S_OK_HR);
    const GuestAddr ctx = alloc(24);
    fill(ctx, 24, 0);
    EXPECT_TRUE(memory.write_u32(ctx, kVtUi4).is_ok());
    EXPECT_TRUE(memory.write_u32(ctx + 8, 7).is_ok());
    EXPECT_EQ(hr(MfIface::StreamSink, ss, PlaceMarker, {ms::kMFSTREAMSINK_MARKER_DEFAULT, 0, ctx}), S_OK_HR);
    EXPECT_EQ(hr(MfIface::StreamSink, ss, Flush), S_OK_HR);
    EXPECT_EQ(drain(ss), "MEStreamSinkMarker(80004004,VT_UI4=7)");
    (void)E_ABORT_HR;
}

TEST_P(MfSinkDriverTest, HandlerRowsReplay) {
    GuestAddr ss = 0;
    const GuestAddr t44 = pcm_type(44100);
    auto s = make_sink(ss, grabber_policy(), t44);
    const GuestAddr out = out_ptr();
    EXPECT_EQ(hr(MfIface::StreamSink, ss, GetMediaTypeHandler, {out}), S_OK_HR);
    const GuestAddr h = static_cast<GuestAddr>(rd_ptr(out));
    const GuestAddr n = out_ptr();
    EXPECT_EQ(hr(MfIface::MediaTypeHandler, h, GetMediaTypeCount, {n}), rec.row("handler GetMediaTypeCount", "Grabber").hr);
    EXPECT_EQ(std::to_string(rd32(n)), rec.row("handler GetMediaTypeCount", "Grabber").rest);
    EXPECT_EQ(hr(MfIface::MediaTypeHandler, h, GetMediaTypeByIndex, {0, out_ptr()}),
              rec.row("handler GetMediaTypeByIndex(0)", "Grabber").hr);
    const GuestAddr cur = out_ptr();
    EXPECT_EQ(hr(MfIface::MediaTypeHandler, h, GetCurrentMediaType, {cur}), rec.row("handler GetCurrentMediaType", "Grabber").hr);
    EXPECT_EQ(static_cast<GuestAddr>(rd_ptr(cur)), t44);
    const GuestAddr t48 = pcm_type(48000);
    const GuestAddr closest = out_ptr();
    EXPECT_EQ(hr(MfIface::MediaTypeHandler, h, IsMediaTypeSupported, {t48, closest}),
              rec.row("handler IsMediaTypeSupported(48000)", "Grabber").hr);
    EXPECT_EQ(rd_ptr(closest), 0u);  // "closest NULL"
    EXPECT_EQ(hr(MfIface::MediaTypeHandler, h, IsMediaTypeSupported, {t44, closest}),
              rec.row("handler IsMediaTypeSupported(current)", "Grabber").hr);
    EXPECT_EQ(hr(MfIface::MediaTypeHandler, h, IsMediaTypeSupported, {0, 0}),
              rec.row("handler IsMediaTypeSupported(NULL)", "Grabber").hr);
    EXPECT_EQ(hr(MfIface::MediaTypeHandler, h, SetCurrentMediaType, {t48}), rec.row("handler SetCurrentMediaType(48000)", "Grabber").hr);
    EXPECT_EQ(hr(MfIface::MediaTypeHandler, h, SetCurrentMediaType, {t44}), rec.row("handler SetCurrentMediaType(current)", "Grabber").hr);
    const GuestAddr major = alloc(16);
    EXPECT_EQ(hr(MfIface::MediaTypeHandler, h, GetMajorType, {major}), rec.row("handler GetMajorType", "Grabber").hr);
    EXPECT_EQ(marshaler.read_struct<MfGuid>(major).value(), MFMediaType_Audio);
    // A major + subtype type accepts any type with those two; the set
    // object becomes current ("partial current after set is the set object: same").
    {
        auto p = std::make_shared<MfMediaTypeObject>(mgr.runtime());
        const GuestAddr partial = mgr.table().create(marshaler, p, MfIface::MediaType);
        p->attrs.set_guid(marshaler, MF_MT_MAJOR_TYPE, MFMediaType_Video);
        p->attrs.set_guid(marshaler, MF_MT_SUBTYPE, MFVideoFormat_RGB32);
        GuestAddr ps = 0;
        auto s2 = make_sink(ps, grabber_policy(), partial);
        auto f = std::make_shared<MfMediaTypeObject>(mgr.runtime());
        const GuestAddr full = mgr.table().create(marshaler, f, MfIface::MediaType);
        f->attrs.set_guid(marshaler, MF_MT_MAJOR_TYPE, MFMediaType_Video);
        f->attrs.set_guid(marshaler, MF_MT_SUBTYPE, MFVideoFormat_RGB32);
        f->attrs.set_u64(marshaler, MF_MT_FRAME_SIZE, (176ull << 32) | 144);
        EXPECT_EQ(s2->is_type_supported(marshaler, full, 0), rec.row("partial IsMediaTypeSupported(RGB32 176x144)", "Grabber").hr);
        EXPECT_EQ(s2->set_type(marshaler, full), rec.row("partial SetCurrentMediaType(RGB32 176x144)", "Grabber").hr);
        GuestAddr now_cur = 0;
        EXPECT_EQ(s2->current_type(marshaler, now_cur), S_OK_HR);
        EXPECT_EQ(now_cur == full ? "same" : "other", rec.fact("partial current after set is the set object: "));
        (void)mgr.table().release(marshaler, now_cur);
        f->attrs.set_guid(marshaler, MF_MT_SUBTYPE, MFVideoFormat_NV12);
        EXPECT_EQ(s2->is_type_supported(marshaler, full, 0), rec.row("partial IsMediaTypeSupported(NV12 176x144)", "Grabber").hr);
    }
}

TEST_P(MfSinkDriverTest, ShutdownRowsAndReleasesWaiters) {
    GuestAddr ss = 0;
    auto s = make_sink(ss);
    // A guest thread blocked in GetEvent(0) is released by the shutdown.
    std::atomic<u32> waiter_hr{0xFFFFFFFFu};
    const GuestAddr p = out_ptr();
    std::thread t([&] {
        const u64 a[3] = {ss, 0, p};
        waiter_hr = call_own_cell(ss, GetEvent, a, 3, is64);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    s->shutdown(marshaler);
    t.join();
    EXPECT_EQ(waiter_hr.load(), ms::kMF_E_SHUTDOWN);
    EXPECT_EQ(hr(MfIface::StreamSink, ss, GetEvent, {kNoWait, out_ptr()}), rec.row("stream sink GetEvent after Shutdown", "Grabber").hr);
    EXPECT_EQ(hr(MfIface::StreamSink, ss, ProcessSample, {0}), rec.row("stream sink ProcessSample after Shutdown", "Grabber").hr);
    EXPECT_EQ(hr(MfIface::StreamSink, ss, GetIdentifier, {out_ptr()}),
              rec.row("grabber stream sink GetIdentifier after sink shutdown", "Sink identity").hr);
}

TEST_P(MfSinkDriverTest, HostStreamSinkThroughTheDriver) {
    using N = MfStreamSinkBase::ClockNote;
    GuestAddr ss = 0;
    auto s = make_sink(ss);
    u32 h = 0;
    auto d = MfStreamSinkDriver::attach(mgr, marshaler, ss, h);
    ASSERT_EQ(h, S_OK_HR);
    EXPECT_TRUE(d->is_host());
    std::mutex mu;
    std::vector<u32> types;
    d->set_listener(marshaler, [&](Marshaler&, const MfSinkEvent& e) {
        std::lock_guard<std::mutex> lock(mu);
        types.push_back(e.type);
    });
    const GuestAddr c = running_clock();
    s->set_clock(marshaler, c);
    s->clock_event(marshaler, N::Start, 0, 0, 1.0f);
    EXPECT_EQ(d->process_sample(marshaler, sample(0)), S_OK_HR);
    settle(s);
    std::lock_guard<std::mutex> lock(mu);
    // "after Start events" then one request after the rendered sample, in order.
    EXPECT_EQ(types, (std::vector<u32>{ms::kMEStreamSinkRequestSample, ms::kMEStreamSinkRequestSample,
                                       ms::kMEStreamSinkRequestSample, ms::kMEStreamSinkRequestSample,
                                       ms::kMEStreamSinkStarted, ms::kMEStreamSinkRequestSample}));
    d->detach(marshaler);
}

TEST_P(MfSinkDriverTest, GuestStreamSinkCallOrderAndEvents) {
    // A guest stream sink whose event generator is a Vitreo event queue.
    GuestAddr qout = out_ptr();
    ASSERT_EQ(mgr.events().create_queue(marshaler, qout), S_OK_HR);
    const GuestAddr q = static_cast<GuestAddr>(rd_ptr(qout));
    const GuestAddr handler = make_fake({ms::IID_IMFMediaTypeHandler});
    const GuestAddr ss = make_fake({ms::IID_IMFStreamSink});
    std::atomic<u32> processed{0};
    {
        FakeGuestObject& f = fake(ss);
        f.slots[BeginGetEvent] = [this, q](Marshaler&, const u64* a, usize n) {
            std::vector<u64> b(a, a + n);
            b[0] = q;
            return call_own_cell(q, 4, b.data(), b.size(), is64);
        };
        f.slots[EndGetEvent] = [this, q](Marshaler&, const u64* a, usize n) {
            std::vector<u64> b(a, a + n);
            b[0] = q;
            return call_own_cell(q, 5, b.data(), b.size(), is64);
        };
        f.slots[GetIdentifier] = [](Marshaler& m, const u64* a, usize) {
            return m.write_u32(static_cast<GuestAddr>(a[1]), 3).is_ok() ? S_OK_HR : E_POINTER_HR;
        };
        f.slots[GetMediaTypeHandler] = [this, handler](Marshaler& m, const u64* a, usize) {
            ++fake(handler).refs;
            return m.write_ptr(static_cast<GuestAddr>(a[1]), handler).is_ok() ? S_OK_HR : E_POINTER_HR;
        };
        f.slots[ProcessSample] = [&processed](Marshaler&, const u64*, usize) {
            ++processed;
            return S_OK_HR;
        };
        f.slots[PlaceMarker] = [](Marshaler&, const u64* a, usize n) {
            return n == 4 && a[1] == 0 ? S_OK_HR : E_INVALIDARG_HR;
        };
        f.slots[Flush] = [](Marshaler&, const u64*, usize) { return S_OK_HR; };
        fake(handler).slots[SetCurrentMediaType] = [](Marshaler&, const u64*, usize) { return S_OK_HR; };
    }
    u32 h = 0;
    auto d = MfStreamSinkDriver::attach(mgr, marshaler, ss, h);
    ASSERT_EQ(h, S_OK_HR);
    EXPECT_FALSE(d->is_host());
    EXPECT_EQ(d->identifier(), 3u);
    std::mutex mu;
    std::vector<u32> got;
    d->set_listener(marshaler, [&](Marshaler&, const MfSinkEvent& e) {
        std::lock_guard<std::mutex> lock(mu);
        got.push_back(e.type);
    });
    for (u32 t : {ms::kMEStreamSinkRequestSample, ms::kMEStreamSinkStarted, ms::kMEStreamSinkMarker})
        ASSERT_EQ(mgr.events().queue_event_param(marshaler, q, t, MfGuid{}, 0, {}), S_OK_HR);
    ASSERT_TRUE(eventually([&] {
        std::lock_guard<std::mutex> lock(mu);
        return got.size() == 3;
    }));
    EXPECT_EQ(got, (std::vector<u32>{ms::kMEStreamSinkRequestSample, ms::kMEStreamSinkStarted, ms::kMEStreamSinkMarker}));
    EXPECT_EQ(d->set_type(marshaler, pcm_type(44100)), S_OK_HR);
    EXPECT_EQ(d->process_sample(marshaler, sample(0)), S_OK_HR);
    EXPECT_EQ(d->place_marker(marshaler, 0, {}, {}), S_OK_HR);
    EXPECT_EQ(d->flush(marshaler), S_OK_HR);
    EXPECT_EQ(processed.load(), 1u);
    // Learn IMFStreamSink: the calls the driver makes, in order.
    std::vector<u32> calls = fake(ss).calls;
    calls.erase(std::remove_if(calls.begin(), calls.end(), [](u32 c) { return c == 1 || c == 2 || c == 4 || c == 5; }),
                calls.end());
    EXPECT_EQ(calls, (std::vector<u32>{GetIdentifier, GetMediaTypeHandler, ProcessSample, PlaceMarker, Flush}));
    EXPECT_EQ(fake(handler).calls.back(), static_cast<u32>(SetCurrentMediaType));
    d->detach(marshaler);
    (void)mgr.events().queue_event_param(marshaler, q, ms::kMEStreamSinkStarted, MfGuid{}, 0, {});
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    {
        std::lock_guard<std::mutex> lock(mu);
        EXPECT_EQ(got.size(), 3u);  // nothing after detach
    }
    EXPECT_EQ(fake_refs(ss), 1u);
    EXPECT_EQ(fake_refs(handler), 1u);
    auto qo = mgr.table().find_as<MfEventQueueObject>(q);
    (void)qo->shutdown(marshaler);
    (void)mgr.table().release(marshaler, q);
}

TEST_P(MfSinkDriverTest, MediaSinkDriverCalls) {
    const GuestAddr sink = make_fake({ms::IID_IMFMediaSink});
    FakeGuestObject& f = fake(sink);
    f.slots[3] = [](Marshaler& m, const u64* a, usize) {
        return m.write_u32(static_cast<GuestAddr>(a[1]), 0x18).is_ok() ? S_OK_HR : E_POINTER_HR;
    };
    f.slots[9] = [](Marshaler&, const u64*, usize) { return S_OK_HR; };
    f.slots[11] = [](Marshaler&, const u64*, usize) { return S_OK_HR; };
    u32 h = 0;
    auto d = MfSinkDriver::attach(mgr, marshaler, sink, h);
    ASSERT_EQ(h, S_OK_HR);
    u32 chars = 0;
    EXPECT_EQ(d->characteristics(marshaler, chars), S_OK_HR);
    EXPECT_EQ(chars, 0x18u);
    EXPECT_EQ(d->set_clock(marshaler, 0), S_OK_HR);
    // No IMFMediaSinkPreroll / IMFGetService / IMFPresentationTimeSource.
    EXPECT_EQ(d->preroll(marshaler, 0), E_NOINTERFACE_HR);
    GuestAddr ts = 0;
    EXPECT_EQ(d->time_source(marshaler, ts), E_NOINTERFACE_HR);
    EXPECT_EQ(d->get_service(marshaler, ms::MR_VIDEO_RENDER_SERVICE, kIID_IUnknown, out_ptr()), ms::kMF_E_UNSUPPORTED_SERVICE);
    EXPECT_EQ(d->shutdown(marshaler), S_OK_HR);
    d->detach(marshaler);
    EXPECT_EQ(fake_refs(sink), 1u);
}

INSTANTIATE_TEST_SUITE_P(Abi, MfSinkDriverTest, ::testing::Values(true, false),
                         [](const auto& i) { return i.param ? "x64" : "x86"; });

}  // namespace
