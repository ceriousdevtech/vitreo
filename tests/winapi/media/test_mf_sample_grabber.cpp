// The sample grabber sink and its activate, replaying
// mf_m6_session_probe{64,32}.expected section == Grabber (and the grabber
// rows of == Sink identity) in the probe's order
// (tools/oracle_probe/mf_m6_sink_sections.c section_grabber).
#include "mf_session_harness.hpp"
#include "mf_oracle_replay.hpp"

#include "winapi/media/mf/mf_clock.hpp"
#include "winapi/media/mf/mf_sample_grabber.hpp"
#include "winapi/media/mfplat/mf_attributes.hpp"
#include "winapi/media/mfplat/mf_buffers.hpp"
#include "winapi/media/mfplat/mf_events.hpp"
#include "winapi/media/mfplat/mf_samples.hpp"

#include <atomic>
#include <string>
#include <thread>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;

namespace {

namespace ms = vitreo::winapi::mfsession;
using namespace vitreo::winapi::mfguid;
constexpr u32 kNoWait = 1;
constexpr i64 kCurrentPos = static_cast<i64>(ms::kPRESENTATION_CURRENT_POSITION);
// IMFMediaSink slots (mfidl.h).
enum : u32 { GetCharacteristics = 3, AddStreamSink, RemoveStreamSink, GetStreamSinkCount, GetStreamSinkByIndex,
             GetStreamSinkById, SetPresentationClock, GetPresentationClock, SinkShutdown };
enum : u32 { SsGetEvent = 3, SsGetIdentifier = 8, SsGetMediaTypeHandler = 9, SsProcessSample = 10, SsPlaceMarker = 11,
             SsFlush = 12 };
enum : u32 { ActivateObject = 33, ShutdownObject = 34, DetachObject = 35 };

class MfSampleGrabberTest : public MfSessionFixture {
protected:
    void SetUp() override {
        MfSessionFixture::SetUp();
        rec = Recording::load("mf_m6_session_probe", is64 ? 64 : 32);
    }

    struct Rig {
        std::shared_ptr<FakeGrabberCallback> g;
        GuestAddr act{0}, sink{0}, ss{0}, clock{0};
        std::shared_ptr<MfPresentationClockObject> clock_obj;
    };
    GuestAddr pcm_type() {
        auto t = std::make_shared<MfMediaTypeObject>(mgr.runtime());
        const GuestAddr cell = mgr.table().create(marshaler, t, MfIface::MediaType);
        t->attrs.set_u32(marshaler, MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 176400);
        t->attrs.set_u32(marshaler, MF_MT_AUDIO_BLOCK_ALIGNMENT, 4);
        t->attrs.set_u32(marshaler, MF_MT_AUDIO_NUM_CHANNELS, 2);
        t->attrs.set_guid(marshaler, MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        t->attrs.set_u32(marshaler, MF_MT_AUDIO_SAMPLES_PER_SECOND, 44100);
        t->attrs.set_u32(marshaler, MF_MT_ALL_SAMPLES_INDEPENDENT, 1);
        t->attrs.set_u32(marshaler, MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        t->attrs.set_guid(marshaler, MF_MT_SUBTYPE, MFAudioFormat_PCM);
        return cell;
    }
    /// The probe's rig_open: activate (with IGNORE_CLOCK / SAMPLE_TIME_OFFSET
    /// when given), its sink and stream sink, a clock over the system time source.
    Rig open(bool v2, std::optional<u32> ignore_clock = std::nullopt, std::optional<u64> offset = std::nullopt) {
        Rig r;
        r.g = make_grabber_callback(v2);
        GuestAddr out = out_ptr();
        EXPECT_EQ(mf_create_sample_grabber_sink_activate(mgr, marshaler, pcm_type(), r.g->cell, out), S_OK_HR);
        r.act = static_cast<GuestAddr>(rd_ptr(out));
        auto attrs = mgr.table().find_as<MfAttributeObject>(r.act);
        if (ignore_clock) attrs->attrs.set_u32(marshaler, ms::MF_SAMPLEGRABBERSINK_IGNORE_CLOCK, *ignore_clock);
        if (offset) attrs->attrs.set_u64(marshaler, ms::MF_SAMPLEGRABBERSINK_SAMPLE_TIME_OFFSET, *offset);
        out = out_ptr();
        EXPECT_EQ(hr(MfIface::Activate, r.act, ActivateObject, {put_guid(ms::IID_IMFMediaSink), out}), S_OK_HR);
        r.sink = static_cast<GuestAddr>(rd_ptr(out));
        out = out_ptr();
        EXPECT_EQ(hr(MfIface::MediaSink, r.sink, GetStreamSinkByIndex, {0, out}), S_OK_HR);
        r.ss = static_cast<GuestAddr>(rd_ptr(out));
        out = out_ptr();
        EXPECT_EQ(mf_create_presentation_clock(mgr, marshaler, out), S_OK_HR);
        r.clock = static_cast<GuestAddr>(rd_ptr(out));
        r.clock_obj = mgr.table().find_as<MfPresentationClockObject>(r.clock);
        out = out_ptr();
        EXPECT_EQ(mf_create_system_time_source(mgr, marshaler, out), S_OK_HR);
        EXPECT_EQ(r.clock_obj->host_set_time_source(marshaler, static_cast<GuestAddr>(rd_ptr(out))), S_OK_HR);
        return r;
    }
    void close(Rig& r) {
        (void)r.clock_obj->host_stop(marshaler);
        (void)hr(MfIface::MediaSink, r.sink, SinkShutdown);
        (void)hr(MfIface::Activate, r.act, ShutdownObject);
        r.clock_obj->host_shutdown(marshaler);
        settle_calls(*r.g);
    }
    GuestAddr sample(i64 time, bool with_time = true, int buffers = 1) {
        GuestAddr out = out_ptr();
        EXPECT_EQ(mgr.samples().create(marshaler, out), S_OK_HR);
        const GuestAddr s = static_cast<GuestAddr>(rd_ptr(out));
        auto so = mgr.table().find_as<MfSampleObject>(s);
        for (int i = 0; i < buffers; ++i) {
            out = out_ptr();
            EXPECT_EQ(mgr.buffers().create_memory(marshaler, 1764, out), S_OK_HR);
            const GuestAddr b = static_cast<GuestAddr>(rd_ptr(out));
            EXPECT_EQ(mgr.table().find_as<MfBufferObject>(b)->set_current_length(1764), S_OK_HR);
            so->add_buffer(marshaler, b);
            (void)mgr.table().release(marshaler, b);
        }
        if (with_time) {
            so->set_sample_time(time);
            so->set_sample_duration(100000);
        }
        so->attrs.set_u32(marshaler, kProbeAttr, 77);
        return s;
    }
    u32 send(Rig& r, i64 time, bool with_time = true, int buffers = 1) {
        return hr(MfIface::StreamSink, r.ss, SsProcessSample, {sample(time, with_time, buffers)});
    }
    i64 now(Rig& r) {
        i64 t = 0;
        EXPECT_EQ(r.clock_obj->host_time(marshaler, t), S_OK_HR);
        return t;
    }
    /// The probe's order_flush: settle, then the calls in order.
    void O(const std::string& name, Rig& r) {
        settle_calls(*r.g);
        F(name + " order", r.g->take());
    }
    std::string events(GuestAddr ss) {
        std::string out;
        for (int i = 0; i < 64; ++i) {
            const GuestAddr p = out_ptr();
            if (hr(MfIface::StreamSink, ss, SsGetEvent, {kNoWait, p}) != S_OK_HR) break;
            const GuestAddr ev = static_cast<GuestAddr>(rd_ptr(p));
            auto e = mgr.table().find_as<MfMediaEventObject>(ev);
            static const std::map<u32, std::string> n = {
                {ms::kMEStreamSinkStarted, "MEStreamSinkStarted"}, {ms::kMEStreamSinkStopped, "MEStreamSinkStopped"},
                {ms::kMEStreamSinkPaused, "MEStreamSinkPaused"}, {ms::kMEStreamSinkRateChanged, "MEStreamSinkRateChanged"},
                {ms::kMEStreamSinkRequestSample, "MEStreamSinkRequestSample"}, {ms::kMEStreamSinkMarker, "MEStreamSinkMarker"}};
            if (!out.empty()) out += ",";
            out += n.count(e->type()) ? n.at(e->type()) : std::to_string(e->type());
            if (e->status() != 0) {
                char b[16];
                std::snprintf(b, sizeof b, "(%08x)", e->status());
                out += b;
            }
            (void)mgr.table().release(marshaler, ev);
        }
        return out.empty() ? "none" : out;
    }
    void E(const std::string& name, GuestAddr ss) { F(name + " events", events(ss)); }
    int requests(GuestAddr ss) {
        const std::string e = events(ss);
        int n = 0;
        for (usize p = e.find("RequestSample"); p != std::string::npos; p = e.find("RequestSample", p + 1)) ++n;
        return n;
    }

    void T(const std::string& name, u32 got) {
        const Row r = rec.row(name, sec);
        EXPECT_EQ(got, r.hr) << r.line;
    }
    void T(const std::string& name, u32 got, const std::string& rest) {
        const Row r = rec.row(name, sec);
        EXPECT_EQ(got, r.hr) << r.line;
        EXPECT_EQ(rest, r.rest) << r.line;
    }
    void F(const std::string& name, const std::string& value) {
        for (const auto& l : rec.section(sec)) {
            if (l.rfind(name + ": ", 0) == 0) {
                EXPECT_EQ(value, l.substr(name.size() + 2)) << l;
                return;
            }
        }
        ADD_FAILURE() << "no recorded fact '" << name << "' in " << sec;
    }

    static constexpr MfGuid kProbeAttr = mf_guid(0x5e0ab6b0, 0x1a5b, 0x4e47, 0x9a, 0x3c, 0x1f, 0x22, 0x33, 0x44, 0x55, 0x66);
    Recording rec;
    std::string sec{"Grabber"};
};

TEST_P(MfSampleGrabberTest, GrabberRowsReplay) {
    Rig r = open(false);
    const GuestAddr chars = out_ptr();
    T("sink GetCharacteristics", hr(MfIface::MediaSink, r.sink, GetCharacteristics, {chars}));
    EXPECT_EQ(rd32(chars), 1u);  // "sink GetCharacteristics -> 00000000 0x1"
    T("AddStreamSink(1, NULL)", hr(MfIface::MediaSink, r.sink, AddStreamSink, {1, 0, out_ptr()}));
    T("RemoveStreamSink(0)", hr(MfIface::MediaSink, r.sink, RemoveStreamSink, {0}));
    T("GetStreamSinkByIndex(1)", hr(MfIface::MediaSink, r.sink, GetStreamSinkByIndex, {1, out_ptr()}));
    const GuestAddr by0 = out_ptr();
    T("GetStreamSinkById(0)", hr(MfIface::MediaSink, r.sink, GetStreamSinkById, {0, by0}));
    EXPECT_EQ(static_cast<GuestAddr>(rd_ptr(by0)), r.ss);
    T("GetStreamSinkById(1)", hr(MfIface::MediaSink, r.sink, GetStreamSinkById, {1, out_ptr()}));
    T("GetPresentationClock before set", hr(MfIface::MediaSink, r.sink, GetPresentationClock, {0}));
    T("GetPresentationClock(&) before set", hr(MfIface::MediaSink, r.sink, GetPresentationClock, {out_ptr()}));
    E("after create", r.ss);
    T("no clock ProcessSample", send(r, 0));
    O("no clock", r);
    E("after no-clock sample", r.ss);
    T("SetPresentationClock", hr(MfIface::MediaSink, r.sink, SetPresentationClock, {r.clock}));
    O("SetPresentationClock", r);
    const GuestAddr pc = out_ptr();
    T("GetPresentationClock after set", hr(MfIface::MediaSink, r.sink, GetPresentationClock, {pc}), "same");
    EXPECT_EQ(static_cast<GuestAddr>(rd_ptr(pc)), r.clock);
    T("clock stopped ProcessSample", send(r, 0));
    O("clock stopped", r);
    E("after stopped sample", r.ss);
    T("clock Start(0)", r.clock_obj->host_start(marshaler, 0));
    O("Start", r);
    E("after Start", r.ss);
    T("running t=0 ProcessSample", send(r, 0));
    O("running t=0", r);
    T("requests after one sample", 0, std::to_string(requests(r.ss)));
    {
        std::lock_guard<std::mutex> lock(r.g->mu);
        ASSERT_FALSE(r.g->sample_threads.empty());
        F("callback thread", r.g->sample_threads.back() == std::this_thread::get_id() ? "same" : "other");
        EXPECT_TRUE(is_guest_worker(r.g->sample_threads.back()));
    }
    T("two buffers ProcessSample", send(r, 0, true, 2));
    O("two buffers", r);
    T("no time ProcessSample", send(r, 0, false));
    O("no time", r);
    (void)requests(r.ss);
    T("clock Pause", r.clock_obj->host_pause(marshaler));
    O("Pause", r);
    E("after Pause", r.ss);
    T("paused ProcessSample", send(r, 0));
    O("paused", r);
    E("after paused sample", r.ss);
    T("rate control SetRate(2) paused", r.clock_obj->host_set_rate(marshaler, false, 2.0f));
    O("SetRate(2)", r);
    E("after SetRate", r.ss);
    (void)r.clock_obj->host_set_rate(marshaler, false, 1.0f);
    O("SetRate(1)", r);
    (void)requests(r.ss);
    T("clock Start(CURRENT) from paused", r.clock_obj->host_start(marshaler, kCurrentPos));
    O("Restart", r);
    (void)events(r.ss);  // the restart's request count follows the main sequence's earlier steps
    T("clock Stop", r.clock_obj->host_stop(marshaler));
    O("Stop", r);
    E("after Stop", r.ss);
    T("after stop ProcessSample", send(r, 0));
    O("after stop", r);
    T("clock Start(0) again", r.clock_obj->host_start(marshaler, 0));
    O("Start again", r);
    T("requests after Start again", 0, std::to_string(requests(r.ss)));
    r.g->sample_hr = 0x80004005u;
    T("callback E_FAIL ProcessSample", send(r, 0));
    O("callback E_FAIL", r);
    E("after callback E_FAIL", r.ss);
    T("after a failed callback ProcessSample", send(r, 0));
    O("after a failed callback", r);
    E("after the next sample", r.ss);
    r.g->sample_hr = 0;
    T("SetPresentationClock(NULL)", hr(MfIface::MediaSink, r.sink, SetPresentationClock, {0}));
    O("SetPresentationClock(NULL)", r);
    T("sink Shutdown", hr(MfIface::MediaSink, r.sink, SinkShutdown));
    O("Shutdown", r);
    T("stream sink ProcessSample after Shutdown", hr(MfIface::StreamSink, r.ss, SsProcessSample, {0}));
    T("stream sink GetEvent after Shutdown", hr(MfIface::StreamSink, r.ss, SsGetEvent, {kNoWait, out_ptr()}));
    T("sink Shutdown twice", hr(MfIface::MediaSink, r.sink, SinkShutdown));
    T("sink GetCharacteristics after Shutdown", hr(MfIface::MediaSink, r.sink, GetCharacteristics, {out_ptr()}));
    T("activate ShutdownObject after sink Shutdown", hr(MfIface::Activate, r.act, ShutdownObject));
    O("ShutdownObject", r);
    close(r);
}

TEST_P(MfSampleGrabberTest, ActivateRows) {
    Rig r = open(false);
    const GuestAddr again = out_ptr();
    T("ActivateObject twice", hr(MfIface::Activate, r.act, ActivateObject, {put_guid(ms::IID_IMFMediaSink), again}), "same");
    EXPECT_EQ(static_cast<GuestAddr>(rd_ptr(again)), r.sink);
    T("activate ShutdownObject", hr(MfIface::Activate, r.act, ShutdownObject));
    O("activate ShutdownObject", r);
    T("sink GetCharacteristics after activate ShutdownObject", hr(MfIface::MediaSink, r.sink, GetCharacteristics, {out_ptr()}));
    const GuestAddr o2 = out_ptr();
    T("ActivateObject after ShutdownObject", hr(MfIface::Activate, r.act, ActivateObject, {put_guid(ms::IID_IMFMediaSink), o2}), "-");
    T("DetachObject", hr(MfIface::Activate, r.act, DetachObject));
    T("MFCreateSampleGrabberSinkActivate(NULL type)", mf_create_sample_grabber_sink_activate(mgr, marshaler, 0, r.g->cell, out_ptr()));
    T("MFCreateSampleGrabberSinkActivate(NULL callback)", mf_create_sample_grabber_sink_activate(mgr, marshaler, pcm_type(), 0, out_ptr()));
    T("MFCreateSampleGrabberSinkActivate(NULL out)", mf_create_sample_grabber_sink_activate(mgr, marshaler, pcm_type(), r.g->cell, 0));
    // == Sink identity: the activate has no keys before or after ActivateObject.
    auto a = mgr.table().find_as<MfAttributeObject>(r.act);
    EXPECT_EQ(std::to_string(a->attrs.count()), rec.row("grabber activate GetCount", "Sink identity").rest);
    close(r);
}

TEST_P(MfSampleGrabberTest, RateSupportAndGeneratorRows) {
    Rig r = open(false);
    const auto [h, rs] = qi(MfIface::MediaSink, r.sink, ms::IID_IMFRateSupport);
    ASSERT_EQ(h, S_OK_HR);
    auto fmt = [](float v) {
        char b[32];
        std::snprintf(b, sizeof b, "%g", static_cast<double>(v));
        return std::string(b);
    };
    auto bits = [](float f) {
        u32 b = 0;
        std::memcpy(&b, &f, 4);
        return static_cast<u64>(b);
    };
    for (u32 dir = 0; dir < 2; ++dir)
        for (u32 thin = 0; thin < 2; ++thin) {
            const std::string tag = std::string(dir ? "reverse" : "forward") + ", thin=" + std::to_string(thin) + ")";
            const GuestAddr v = alloc(4);
            T("rate GetSlowestRate(" + tag, hr(MfIface::RateSupport, rs, 3, {dir, thin, v}), fmt(marshaler.read_struct<float>(v).value()));
            T("rate GetFastestRate(" + tag, hr(MfIface::RateSupport, rs, 4, {dir, thin, v}), fmt(marshaler.read_struct<float>(v).value()));
        }
    for (float rate : {0.0f, 0.5f, 1.0f, 2.0f, 128.0f, -1.0f})
        for (u32 thin = 0; thin < 2; ++thin) {
            const GuestAddr v = alloc(4);
            T("rate IsRateSupported(thin=" + std::to_string(thin) + ", " + fmt(rate) + ")",
              [&] {
                  // A float argument travels in XMM1 on x64 (call_own_cell mirrors it).
                  const u64 args[4] = {rs, thin, bits(rate), v};
                  return call_own_cell(rs, 5, args, 4, is64);
              }(),
              fmt(marshaler.read_struct<float>(v).value()));
        }
    // "rate GetSlowestRate(NULL): exception c0000005".
    (void)hr(MfIface::RateSupport, rs, 3, {0, 0, 0});
    EXPECT_TRUE(pending_av());
    clear_pending();
    const auto [hg, gen] = qi(MfIface::MediaSink, r.sink, ms::IID_IMFMediaEventGenerator);
    ASSERT_EQ(hg, S_OK_HR);
    T("sink generator GetEvent(NO_WAIT)", hr(MfIface::MediaEventGenerator, gen, 3, {kNoWait, out_ptr()}));
    T("sink generator QueueEvent(MEError)", hr(MfIface::MediaEventGenerator, gen, 6, {1, put_guid(MfGuid{}), 0x80004005u, 0}));
    const GuestAddr ev = out_ptr();
    T("sink generator GetEvent after QueueEvent", hr(MfIface::MediaEventGenerator, gen, 3, {kNoWait, ev}), "MEError");
    close(r);
}

TEST_P(MfSampleGrabberTest, IgnoreClockAndOffsetRows) {
    {
        Rig r = open(false, 1u);
        T("rig", 0);
        EXPECT_EQ(hr(MfIface::MediaSink, r.sink, SetPresentationClock, {r.clock}), S_OK_HR);
        EXPECT_EQ(r.clock_obj->host_start(marshaler, 0), S_OK_HR);
        settle_calls(*r.g);
        (void)r.g->take();
        (void)requests(r.ss);
        const i64 n = now(r);
        r.g->time_base = n;
        T("IGNORE_CLOCK future ProcessSample", send(r, n + 30000000));
        // Rendered inside ProcessSample: already in the order on return.
        F("IGNORE_CLOCK future sample delivered within 150 ms", r.g->count() >= 1 ? "yes" : "no");
        O("IGNORE_CLOCK", r);
        T("IGNORE_CLOCK requests after sample", 0, std::to_string(requests(r.ss)));
        close(r);
    }
    {
        Rig r = open(false, 1u);
        EXPECT_EQ(hr(MfIface::MediaSink, r.sink, SetPresentationClock, {r.clock}), S_OK_HR);
        settle_calls(*r.g);
        (void)r.g->take();
        T("IGNORE_CLOCK clock stopped ProcessSample", send(r, 0));
        O("IGNORE_CLOCK clock stopped", r);
        close(r);
    }
    {
        Rig r = open(false, 1u);
        T("IGNORE_CLOCK no clock ProcessSample", send(r, 0));
        O("IGNORE_CLOCK no clock", r);
        close(r);
    }
    {
        Rig r = open(false, 1u, 5000000ull);
        EXPECT_EQ(hr(MfIface::MediaSink, r.sink, SetPresentationClock, {r.clock}), S_OK_HR);
        EXPECT_EQ(r.clock_obj->host_start(marshaler, 0), S_OK_HR);
        settle_calls(*r.g);
        (void)r.g->take();
        T("SAMPLE_TIME_OFFSET 0.5 s ProcessSample", send(r, 1000));
        O("SAMPLE_TIME_OFFSET", r);  // the time is passed unchanged
        close(r);
    }
    {
        Rig r = open(false, std::nullopt, 9000000ull);
        EXPECT_EQ(hr(MfIface::MediaSink, r.sink, SetPresentationClock, {r.clock}), S_OK_HR);
        EXPECT_EQ(r.clock_obj->host_start(marshaler, 0), S_OK_HR);
        settle_calls(*r.g);
        (void)r.g->take();
        T("SAMPLE_TIME_OFFSET 0.9 s, sample 1 s ahead ProcessSample", send(r, now(r) + 10000000));
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        F("offset 0.9 s sample delivered within 400 ms", r.g->count() >= 1 ? "yes" : "no");
        close(r);
    }
}

TEST_P(MfSampleGrabberTest, Callback2GetsACopyOfTheAttributes) {
    Rig r = open(true, 1u);
    EXPECT_EQ(hr(MfIface::MediaSink, r.sink, SetPresentationClock, {r.clock}), S_OK_HR);
    EXPECT_EQ(r.clock_obj->host_start(marshaler, 0), S_OK_HR);
    settle_calls(*r.g);
    (void)r.g->take();
    GuestAddr attrs_seen = 0;
    u32 count_seen = 0, probe_value = 0;
    GuestAddr smp = sample(0);
    r.g->on_sample = [&](Marshaler&, const u64* a, usize) {
        attrs_seen = static_cast<GuestAddr>(a[is64 ? 7 : 9]);
        if (auto o = mgr.table().find_as<MfAttributeObject>(attrs_seen)) {
            count_seen = static_cast<u32>(o->attrs.count());
            probe_value = o->attrs.get_u32(kProbeAttr).value_or(0);
        }
    };
    T("Callback2 ProcessSample", hr(MfIface::StreamSink, r.ss, SsProcessSample, {smp}));
    O("Callback2", r);
    F("Callback2 attributes", attrs_seen == smp ? "the sample" : attrs_seen ? "other" : "NULL");
    F("Callback2 probe attribute copied", probe_value == 77 ? "yes" : "no");
    T("Callback2 attribute count", 0, std::to_string(count_seen));
    close(r);
}

TEST_P(MfSampleGrabberTest, CallbackArgumentsOnBothAbis) {
    Rig r = open(false, 1u);
    EXPECT_EQ(hr(MfIface::MediaSink, r.sink, SetPresentationClock, {r.clock}), S_OK_HR);
    EXPECT_EQ(r.clock_obj->host_start(marshaler, 0), S_OK_HR);
    settle_calls(*r.g);
    const i64 t = 0x123456789All;
    EXPECT_EQ(send(r, t), S_OK_HR);
    std::vector<u64> a;
    {
        std::lock_guard<std::mutex> lock(r.g->mu);
        if (!r.g->sample_args.empty()) a = r.g->sample_args[0];
    }
    // mfidl.h OnProcessSample(REFGUID, DWORD, LONGLONG, LONGLONG, const BYTE*, DWORD):
    // x86 this + 8 slots (each LONGLONG low, high); x64 this + 6.
    EXPECT_EQ(a.size(), is64 ? 7u : 9u);
    if (a.size() != (is64 ? 7u : 9u)) {
        close(r);
        return;
    }
    EXPECT_EQ(a[0], r.g->cell);
    EXPECT_EQ(marshaler.read_struct<MfGuid>(static_cast<GuestAddr>(a[1])).value(), MFMediaType_Audio);
    if (is64) {
        EXPECT_EQ(static_cast<i64>(a[3]), t);
        EXPECT_EQ(a[4], 100000u);
        EXPECT_EQ(a[6], 1764u);
    } else {
        EXPECT_EQ(a[3], static_cast<u64>(t) & 0xFFFFFFFFu);
        EXPECT_EQ(a[4], static_cast<u64>(t) >> 32);
        EXPECT_EQ(a[5], 100000u);
        EXPECT_EQ(a[6], 0u);
        EXPECT_EQ(a[8], 1764u);
    }
    close(r);
}

TEST_P(MfSampleGrabberTest, ShutdownDuringCallback) {
    // The probe's blocking_rows("IGNORE_CLOCK", 1) and ("clock", default).
    for (bool ignore : {true, false}) {
        const std::string tag = ignore ? "IGNORE_CLOCK" : "clock";
        Rig r = ignore ? open(false, 1u) : open(false);
        EXPECT_EQ(hr(MfIface::MediaSink, r.sink, SetPresentationClock, {r.clock}), S_OK_HR);
        EXPECT_EQ(r.clock_obj->host_start(marshaler, 0), S_OK_HR);
        settle_calls(*r.g);
        (void)r.g->take();
        std::atomic<bool> entered{false}, release{false};
        r.g->on_sample = [&](Marshaler&, const u64*, usize) {
            entered = true;
            for (int i = 0; i < 2000 && !release; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            r.g->add("g.return()");
        };
        std::thread releaser([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(600));
            release = true;
        });
        std::thread shut([&] {
            for (int i = 0; i < 2000 && !entered; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            r.g->add("Shutdown.call()");
            const u64 a[1] = {r.sink};
            (void)call_own_cell(r.sink, SinkShutdown, a, 1, is64);
            r.g->add("Shutdown.return()");
        });
        EXPECT_EQ(send(r, 0), S_OK_HR);
        r.g->add("ProcessSample.return()");
        releaser.join();
        shut.join();
        settle_calls(*r.g);
        const std::string got = r.g->take();
        const std::string want = rec.fact(tag + " blocking order: ");
        if (ignore) {
            // ProcessSample.return and OnShutdown race after g.return (the
            // recorded x64 / x86 rows differ there); the rest is exact.
            auto strip = [](std::string s) {
                const std::string k = ",ProcessSample.return()";
                if (auto p = s.find(k); p != std::string::npos) s.erase(p, k.size());
                return s;
            };
            EXPECT_EQ(strip(got), strip(want));
        } else {
            EXPECT_EQ(got, want);
        }
        r.g->on_sample = nullptr;
        close(r);
    }
}

INSTANTIATE_TEST_SUITE_P(Abi, MfSampleGrabberTest, ::testing::Values(true, false),
                         [](const auto& i) { return i.param ? "x64" : "x86"; });

}  // namespace
